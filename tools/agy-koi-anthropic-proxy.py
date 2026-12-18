#!/usr/bin/env python3
"""
Локальный Anthropic-прокси для koicompute (127.0.0.1:24193).

Зачем нужен:
- Переводит провайдера koicompute на Anthropic Messages API (/v1/messages), у которого
  нет лимита 2 MiB на тело запроса (в отличие от /v1/chat/completions) и который
  сохраняет полный контекст длинных агентских чатов без обрезания.
- Выносит image-блоки из tool_result.content на верхний уровень user-сообщения:
  koicompute Anthropic API видит изображения только как top-level блоки content,
  а gateway кладёт их внутрь tool_result.content.

Никаких перезапусков gateway/shrinker не требуется: достаточно переключить
провайдера koicompute на api=anthropic-messages и baseUrl=http://127.0.0.1:24193/koi/v1
через PUT /api/v1/config.
"""
import ctypes
import datetime
import gc
import http.client
import json
import socket
import socketserver
import ssl
import threading

LISTEN_HOST, LISTEN_PORT = "127.0.0.1", 24193
UPSTREAM_HOST, UPSTREAM_PORT = "api.koicompute.co", 443

LOG_PATH = "/tmp/agy_koi_anthropic_proxy.log"

# Лимиты на изображения в одном запросе к koicompute Anthropic API:
# провайдер возвращает HTTP 400 "This request has more images than the model can take right now",
# если в диалоге накопилось слишком много изображений. Оставляем только самые свежие
# и адаптивно снижаем лимит при повторе (6 -> 4 -> 2 -> 1).
IMAGE_LIMIT_STEPS = (6, 4, 2, 1)
MAX_TOTAL_IMAGE_B64_BYTES = 3_000_000
OMIT_IMAGE_TEXT = "[earlier image omitted to stay within provider image limit]"

_log_lock = threading.Lock()
_trim_lock = threading.Lock()

try:
    _libc = ctypes.CDLL("libc.so.6")
    _libc.malloc_trim.argtypes = [ctypes.c_size_t]
    _libc.malloc_trim.restype = ctypes.c_int
except Exception:
    _libc = None


def maybe_trim_heap():
    if _libc is None:
        return
    if not _trim_lock.acquire(blocking=False):
        return
    try:
        gc.collect()
        _libc.malloc_trim(0)
    except Exception:
        pass
    finally:
        _trim_lock.release()


def time_str():
    return datetime.datetime.now().strftime("%H:%M:%S")


def log(msg):
    try:
        with _log_lock:
            with open(LOG_PATH, "a", encoding="utf-8") as fh:
                fh.write(f"[{time_str()}] {msg}\n")
    except Exception:
        pass


# ---------------------------------------------------------------------------
# Перенос image-блоков из tool_result.content на верхний уровень user message
# ---------------------------------------------------------------------------

def _collect_image_slots(doc):
    """Собирает ссылки на все image-блоки в messages в порядке документа.

    Каждый слот: (parent_obj, container_list_or_None, index_or_key, size_bytes).
    Поддерживает как top-level content-list, так и image внутри tool_result.content.
    """
    slots = []
    msgs = doc.get("messages")
    if not isinstance(msgs, list):
        return slots
    for m in msgs:
        if not isinstance(m, dict):
            continue
        content = m.get("content")
        if not isinstance(content, list):
            continue
        for i, blk in enumerate(content):
            if not isinstance(blk, dict):
                continue
            if blk.get("type") == "image":
                src = blk.get("source")
                data_len = len(src.get("data", "")) if isinstance(src, dict) and isinstance(src.get("data"), str) else 0
                slots.append((m, content, i, data_len))
            elif blk.get("type") == "tool_result":
                tc = blk.get("content")
                if isinstance(tc, list):
                    for j, sub in enumerate(tc):
                        if isinstance(sub, dict) and sub.get("type") == "image":
                            src = sub.get("source")
                            data_len = len(src.get("data", "")) if isinstance(src, dict) and isinstance(src.get("data"), str) else 0
                            slots.append((blk, tc, j, data_len))
    return slots


def limit_images_in_doc(doc, max_images=IMAGE_LIMIT_STEPS[0], max_total_b64=MAX_TOTAL_IMAGE_B64_BYTES):
    """Оставляет только последние (самые свежие) изображения в пределах лимитов.

    Возвращает (kept, omitted).
    """
    slots = _collect_image_slots(doc)
    if not slots:
        return 0, 0
    keep = [False] * len(slots)
    kept = 0
    total = 0
    for idx in range(len(slots) - 1, -1, -1):
        size = slots[idx][3]
        if idx == len(slots) - 1 and kept == 0:
            # Всегда сохраняем хотя бы самое свежее изображение.
            keep[idx] = True
            kept += 1
            total += size
            continue
        if kept < max_images and (total + size) <= max_total_b64:
            keep[idx] = True
            kept += 1
            total += size
    omitted = 0
    for idx, is_kept in enumerate(keep):
        if is_kept:
            continue
        _, container, pos, _ = slots[idx]
        orig = container[pos]
        repl = {"type": "text", "text": OMIT_IMAGE_TEXT}
        if isinstance(orig, dict) and "cache_control" in orig:
            repl["cache_control"] = orig["cache_control"]
        container[pos] = repl
        omitted += 1
    return kept, omitted


def hoist_tool_result_images(doc):
    """Мутирует doc (Anthropic Messages JSON). Возвращает число вынесенных изображений."""
    if not isinstance(doc, dict):
        return 0
    msgs = doc.get("messages")
    if not isinstance(msgs, list):
        return 0
    hoisted = 0
    for m in msgs:
        if not isinstance(m, dict):
            continue
        content = m.get("content")
        if not isinstance(content, list):
            continue
        new_content = []
        changed = False
        for blk in content:
            if isinstance(blk, dict) and blk.get("type") == "tool_result":
                tc = blk.get("content")
                if isinstance(tc, list):
                    images = []
                    keep = []
                    for sub in tc:
                        if isinstance(sub, dict) and sub.get("type") == "image":
                            images.append(sub)
                        else:
                            keep.append(sub)
                    if images:
                        if keep:
                            blk["content"] = keep
                        else:
                            blk["content"] = [{"type": "text", "text": "[image returned by tool]"}]
                        new_content.append(blk)
                        new_content.extend(images)
                        hoisted += len(images)
                        changed = True
                        continue
            new_content.append(blk)
        if changed:
            m["content"] = new_content
    return hoisted


def transform_request_body(path_only, body, max_images=IMAGE_LIMIT_STEPS[0]):
    """Возвращает (new_body_bytes, note, image_count). """
    if not body or path_only != "/v1/messages":
        return body, "", 0
    try:
        doc = json.loads(body.decode("utf-8"))
    except Exception:
        return body, "", 0
    kept, omitted = limit_images_in_doc(doc, max_images=max_images)
    hoisted = hoist_tool_result_images(doc)
    total_imgs = kept + omitted
    if omitted <= 0 and hoisted <= 0:
        return body, "", total_imgs
    out = json.dumps(doc, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    parts = []
    if omitted:
        parts.append(f"omitted {omitted} old image(s)")
    if kept:
        parts.append(f"kept {kept} image(s)")
    if hoisted:
        parts.append(f"hoisted {hoisted}")
    return out, ", ".join(parts), total_imgs


# ---------------------------------------------------------------------------
# HTTP/1.1 чтение запроса и передача ответа
# ---------------------------------------------------------------------------

def _read_chunked(conn, buf):
    out = bytearray()
    work = bytearray(buf)
    while True:
        while b"\r\n" not in work:
            chunk = conn.recv(65536)
            if not chunk:
                return out
            work.extend(chunk)
        crlf = work.find(b"\r\n")
        line = bytes(work[:crlf])
        del work[:crlf + 2]
        size_hex = line.split(b";", 1)[0].strip()
        if not size_hex:
            continue
        size = int(size_hex, 16)
        if size == 0:
            while b"\r\n" not in work:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                work.extend(chunk)
            return out
        while len(work) < size + 2:
            chunk = conn.recv(min(1 << 20, max(65536, size + 2 - len(work))))
            if not chunk:
                out.extend(work[:size])
                return out
            work.extend(chunk)
        out.extend(work[:size])
        del work[:size + 2]


def read_request(conn):
    hdr_buf = bytearray()
    while b"\r\n\r\n" not in hdr_buf:
        chunk = conn.recv(65536)
        if not chunk:
            return None, None, None
        hdr_buf.extend(chunk)
        if len(hdr_buf) > 1 << 20:
            return None, None, None
    sep = hdr_buf.find(b"\r\n\r\n")
    head = bytes(hdr_buf[:sep])
    rest = bytearray(hdr_buf[sep + 4:])
    del hdr_buf
    headers = head.decode("latin-1", "replace")

    length = 0
    is_chunked = False
    expect_100 = False
    for line in headers.split("\r\n")[1:]:
        low = line.lower()
        if low.startswith("content-length:"):
            length = int(line.split(":", 1)[1].strip())
        elif low.startswith("transfer-encoding:") and "chunked" in low:
            is_chunked = True
        elif low.startswith("expect:") and "100-continue" in low:
            expect_100 = True

    if expect_100:
        conn.sendall(b"HTTP/1.1 100 Continue\r\n\r\n")

    if is_chunked:
        body = _read_chunked(conn, rest)
        del rest
        return head, headers, body

    if length == 0:
        return head, headers, b""

    while len(rest) < length:
        need = length - len(rest)
        chunk = conn.recv(min(1 << 20, max(65536, need)))
        if not chunk:
            break
        rest.extend(chunk)
    if len(rest) > length:
        del rest[length:]
    return head, headers, rest


def parse_header_lines(head_bytes):
    lines = head_bytes.decode("latin-1", "replace").split("\r\n")
    req_line = lines[0] if lines else ""
    parts = req_line.split(" ")
    method = parts[0] if len(parts) > 0 else "GET"
    target = parts[1] if len(parts) > 1 else "/"
    headers = []
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            headers.append((k.strip(), v.strip()))
    return method, target, headers


def resolve_upstream_path(target):
    """ /koi/v1/messages -> /v1/messages; прочие пути уходят как есть. """
    path_only, sep, query = target.partition("?")
    suffix = (sep + query) if sep else ""
    if path_only.startswith("/koi/"):
        return path_only[len("/koi"):] + suffix
    if path_only == "/koi":
        return "/" + suffix
    return path_only + suffix


def _send_healthz(client):
    body = b'{"ok":true,"service":"agy-koi-anthropic-proxy"}'
    resp = (
        b"HTTP/1.1 200 OK\r\n"
        b"Content-Type: application/json\r\n"
        b"Content-Length: " + str(len(body)).encode() + b"\r\n"
        b"Connection: close\r\n\r\n" + body
    )
    client.sendall(resp)


def _connect_upstream():
    ctx = ssl.create_default_context()
    conn = http.client.HTTPSConnection(UPSTREAM_HOST, UPSTREAM_PORT, timeout=300, context=ctx)
    conn.connect()
    try:
        conn.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    except Exception:
        pass
    return conn


def handle(client, client_address=None, server=None):
    conn = None
    had_large_body = False
    try:
        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        client.settimeout(300)
        head, headers_raw, body = read_request(client)
        if head is None:
            return
        method, target, req_headers = parse_header_lines(head)

        path_only = target.partition("?")[0]
        if method == "GET" and path_only == "/healthz":
            _send_healthz(client)
            return

        if body and len(body) >= (1 << 20):
            had_large_body = True

        up_path = resolve_upstream_path(target)
        up_path_only = up_path.partition("?")[0]

        skip = {
            "host", "connection", "content-length", "transfer-encoding",
            "expect", "accept-encoding", "keep-alive", "proxy-connection",
            "te", "trailer", "upgrade",
        }
        up_headers = {}
        has_ua = False
        for k, v in req_headers:
            lk = k.lower()
            if lk in skip:
                continue
            if lk == "user-agent":
                has_ua = True
            up_headers[k] = v
        if not has_ua:
            up_headers["User-Agent"] = "agy-koi-anthropic-proxy/1.0"
        up_headers["Accept-Encoding"] = "identity"

        base_body = body
        new_body = body
        note = ""
        resp = None
        status = 0
        first_err = b""

        for attempt, max_imgs in enumerate(IMAGE_LIMIT_STEPS):
            if method == "POST" and base_body:
                new_body, note, _ = transform_request_body(up_path_only, base_body, max_images=max_imgs)
                if note:
                    log(f"{method} {path_only}: {note} ({len(base_body)} -> {len(new_body)} bytes)")
            else:
                new_body = base_body
            conn = _connect_upstream()
            body_to_send = new_body if method in ("POST", "PUT", "PATCH") or new_body else None
            conn.request(method, up_path, body=body_to_send, headers=up_headers)
            resp = conn.getresponse()
            status = resp.status
            first_err = b""
            if status >= 400:
                try:
                    first_err = resp.read(1024 * 1024)
                except Exception:
                    first_err = b""
            err_low = first_err.decode("utf-8", "replace").lower()
            too_many_images = (
                status == 400
                and "more images" in err_low
                and "model can take" in err_low
            )
            if too_many_images and attempt + 1 < len(IMAGE_LIMIT_STEPS):
                try:
                    conn.close()
                except Exception:
                    pass
                conn = None
                log(
                    f"{method} {path_only}: HTTP 400 too many images -> retry with max_images="
                    f"{IMAGE_LIMIT_STEPS[attempt + 1]}"
                )
                continue
            break

        skip_resp = {
            "connection", "transfer-encoding", "content-length",
            "keep-alive", "proxy-authenticate", "proxy-authorization",
            "te", "trailer", "upgrade",
        }
        resp_lines = [f"HTTP/1.1 {resp.status} {resp.reason or ''}".strip()]
        for k, v in resp.getheaders():
            if k.lower() in skip_resp:
                continue
            resp_lines.append(f"{k}: {v}")

        # Освобождаем буферы запроса до долгого SSE-стрима.
        body = None
        new_body = None
        if had_large_body:
            maybe_trim_heap()

        if status >= 400:
            resp_lines.append(f"Content-Length: {len(first_err)}")
            resp_lines.append("Connection: close")
            header_block = ("\r\n".join(resp_lines) + "\r\n\r\n").encode("latin-1")
            client.sendall(header_block + first_err)
            return

        resp_lines.append("Transfer-Encoding: chunked")
        resp_lines.append("Connection: close")
        header_block = ("\r\n".join(resp_lines) + "\r\n\r\n").encode("latin-1")
        client.sendall(header_block)
        while True:
            chunk = resp.read1(65536)
            if not chunk:
                break
            client.sendall(f"{len(chunk):x}\r\n".encode("ascii") + chunk + b"\r\n")
        client.sendall(b"0\r\n\r\n")
    except Exception as exc:
        log(f"error: {type(exc).__name__}: {exc}")
    finally:
        if conn is not None:
            try:
                conn.close()
            except Exception:
                pass
        try:
            client.close()
        except Exception:
            pass
        if had_large_body:
            maybe_trim_heap()


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True
    request_queue_size = 128


if __name__ == "__main__":
    log(f"agy-koi-anthropic-proxy listening on {LISTEN_HOST}:{LISTEN_PORT} -> https://{UPSTREAM_HOST}:{UPSTREAM_PORT}")
    with Server((LISTEN_HOST, LISTEN_PORT), handle) as srv:
        srv.serve_forever()
