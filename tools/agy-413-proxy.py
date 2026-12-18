#!/usr/bin/env python3
"""
Локальный прокси-шим между agy-custom-models и провайдерами koicompute/refuseless.

Зачем нужен:
- Провайдеры отклоняют запросы с телом больше 2 MiB (HTTP 413 payload_too_large).
- Прокси слушает 127.0.0.1:24192, принимает OpenAI-совместимые запросы от шлюза,
  заранее (или по факту 413) аккуратно сжимает `messages`, сохраняя валидность
  структуры диалога (system, первый user, tool_call/tool пары, непустой
  reasoning_content у assistant-сообщений) и прозрачно стримит SSE-ответ обратно.
- Позволяет включить защиту без перезапуска агентов: достаточно обновить baseUrl
  провайдеров в живом конфиге шлюза через PUT /api/v1/config.
"""
import ctypes
import datetime
import gc
import gzip
import http.client
import json
import os
import re
import socket
import socketserver
import ssl
import threading

LISTEN_HOST, LISTEN_PORT = "127.0.0.1", 24192

# Жёсткий лимит провайдера: 2 MiB = 2,097,152 байта. Оставляем запас ~100 КБ.
PROACTIVE_LIMIT = 1_980_000
PROACTIVE_TARGET = 1_900_000
RETRY_TARGETS = (1_600_000, 1_000_000, 500_000)

TRIM_THRESHOLD = 1 * 1024 * 1024
LOG_PATH = "/tmp/agy_413_proxy.log"

ROUTES = {
    "koi": ("https", "api.koicompute.co", 443),
    "refuseless": ("https", "api.refuseless.com", 443),
}
DEFAULT_ROUTE = ("https", "api.koicompute.co", 443)

_log_lock = threading.Lock()
_shrink_sem = threading.Semaphore(2)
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
# Сжатие JSON-полезной нагрузки OpenAI Chat Completions
# ---------------------------------------------------------------------------

def _serialize(doc):
    return json.dumps(doc, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def _decode_request_body(body_bytes):
    """Возвращает (uncompressed_bytes, was_gzip)."""
    raw = bytes(body_bytes)
    if len(raw) >= 2 and raw[0] == 0x1F and raw[1] == 0x8B:
        try:
            return gzip.decompress(raw), True
        except Exception:
            return raw, False
    return raw, False


_B64_DATA_URL_RE = re.compile(r"^data:[^;,]+;base64,", re.IGNORECASE)


def _is_base64_image_str(s):
    if not isinstance(s, str):
        return False
    if len(s) < 2000:
        return False
    head = s[:64].lower()
    return head.startswith("data:image/") or bool(_B64_DATA_URL_RE.match(head))


def _clip_text(s, max_chars):
    """Сжимает длинную строку, оставляя начало и конец."""
    if not isinstance(s, str) or len(s) <= max_chars:
        return s
    omitted = len(s) - max_chars
    marker = f"\n...[сжато {omitted} симв. для соблюдения лимита 2 MiB]...\n"
    if max_chars <= 80:
        cut = max_chars // 2
        return (s[:cut] + marker + s[-cut:]).strip() if cut > 0 else s[:max_chars]
    head = (max_chars * 2) // 3
    tail = max_chars - head
    return s[:head] + marker + s[-tail:]


def _shrink_json_strings(node, cap):
    if isinstance(node, str):
        return _clip_text(node, cap) if len(node) > cap else node
    if isinstance(node, list):
        return [_shrink_json_strings(v, cap) for v in node]
    if isinstance(node, dict):
        return {k: _shrink_json_strings(v, cap) for k, v in node.items()}
    return node


def _shrink_tool_args(args_str, max_args):
    if not isinstance(args_str, str) or len(args_str) <= max_args:
        return args_str
    try:
        parsed = json.loads(args_str)
    except Exception:
        return "{}"
    inner_cap = max(80, max_args // 4)
    shrunk = _shrink_json_strings(parsed, inner_cap)
    dumped = json.dumps(shrunk, ensure_ascii=False, separators=(",", ":"))
    if len(dumped) <= max_args:
        return dumped
    fallback = {
        "_truncated": True,
        "preview": _clip_text(args_str, min(400, max(100, max_args // 4))),
    }
    return json.dumps(fallback, ensure_ascii=False, separators=(",", ":"))


def _strip_images_in_msg(msg, strip_all=False):
    """Заменяет base64-image части на текстовые заглушки. Возвращает число замен."""
    removed = 0
    content = msg.get("content")
    if isinstance(content, str):
        if _is_base64_image_str(content):
            msg["content"] = "[изображение опущено для соблюдения лимита 2 MiB]"
            removed += 1
        return removed
    if isinstance(content, list):
        new_parts = []
        changed = False
        for part in content:
            if isinstance(part, dict):
                ptype = part.get("type")
                if ptype == "image_url" or "image_url" in part:
                    removed += 1
                    changed = True
                    new_parts.append({"type": "text", "text": "[изображение опущено для соблюдения лимита 2 MiB]"})
                    continue
                if isinstance(part.get("text"), str) and _is_base64_image_str(part["text"]):
                    removed += 1
                    changed = True
                    new_parts.append({"type": "text", "text": "[изображение опущено для соблюдения лимита 2 MiB]"})
                    continue
            new_parts.append(part)
        if changed:
            msg["content"] = new_parts or [{"type": "text", "text": "[изображение опущено]"}]
    return removed


def _truncate_message(msg, text_cap, rc_cap, args_cap, strip_images=False):
    if not isinstance(msg, dict):
        return 0
    changed = 0
    if strip_images:
        changed += _strip_images_in_msg(msg, strip_all=True)
    content = msg.get("content")
    if isinstance(content, str):
        clipped = _clip_text(content, text_cap)
        if clipped != content:
            msg["content"] = clipped
            changed += 1
    elif isinstance(content, list):
        for part in content:
            if not isinstance(part, dict):
                continue
            t = part.get("text")
            if isinstance(t, str):
                clipped = _clip_text(t, text_cap)
                if clipped != t:
                    part["text"] = clipped
                    changed += 1
    rc = msg.get("reasoning_content")
    if isinstance(rc, str) and len(rc) > rc_cap:
        clipped = _clip_text(rc, rc_cap)
        if not clipped.strip():
            clipped = "Continuing task."
        msg["reasoning_content"] = clipped
        changed += 1
    tool_calls = msg.get("tool_calls")
    if isinstance(tool_calls, list):
        for tc in tool_calls:
            if not isinstance(tc, dict):
                continue
            fn = tc.get("function")
            if isinstance(fn, dict):
                args = fn.get("arguments")
                if isinstance(args, str) and len(args) > args_cap:
                    new_args = _shrink_tool_args(args, args_cap)
                    if new_args != args:
                        fn["arguments"] = new_args
                        changed += 1
    return changed


def _clip_tool_descriptions(doc, cap):
    """Аккуратно сокращает только описания функций, не ломая JSON Schema."""
    changed = 0
    tools = doc.get("tools")
    if not isinstance(tools, list):
        return changed

    def walk(node):
        nonlocal changed
        if isinstance(node, dict):
            for k, v in list(node.items()):
                if k == "description" and isinstance(v, str) and len(v) > cap:
                    clipped = _clip_text(v, cap)
                    if clipped != v:
                        node[k] = clipped
                        changed += 1
                else:
                    walk(v)
        elif isinstance(node, list):
            for item in node:
                walk(item)

    walk(tools)
    return changed


def _shrink_doc(doc, target_bytes):
    """
    Мутирует doc так, чтобы сериализованный JSON уложился в target_bytes.
    Возвращает (out_bytes, note) либо (None, reason).
    """
    if not isinstance(doc, dict):
        return None, "корень не объект"
    messages = doc.get("messages")
    if not isinstance(messages, list) or not messages:
        return None, "нет messages"

    notes = []

    def finish(tag):
        out = _serialize(doc)
        if len(out) <= target_bytes:
            return out, f"{tag} ({' ; '.join(notes) if notes else 'ok'})"
        return None, None

    # Определяем защищённый префикс: system-сообщения + первый user.
    protected = 0
    while protected < len(messages) and isinstance(messages[protected], dict) and messages[protected].get("role") == "system":
        protected += 1
    if protected < len(messages) and isinstance(messages[protected], dict) and messages[protected].get("role") == "user":
        protected += 1

    # Проход 1: убираем старые base64-изображения (вне последних 4 сообщений).
    n = len(messages)
    old_end = max(0, n - 4)
    removed_imgs = 0
    for i in range(0, old_end):
        if isinstance(messages[i], dict):
            removed_imgs += _strip_images_in_msg(messages[i], strip_all=True)
    if removed_imgs:
        notes.append(f"old_imgs={removed_imgs}")
        res = finish("pass1-old-images")
        if res[0] is not None:
            return res

    # Проход 2: постепенно подрезаем длинные строки в старых сообщениях
    # (не трогая system и первый user, чтобы не ломать стабильный префикс кэша).
    for keep_tail, cap in (
        (12, 8000),
        (12, 2000),
        (8, 800),
        (8, 300),
        (6, 150),
    ):
        end = max(protected, len(messages) - keep_tail)
        changed = 0
        for idx in range(protected, end):
            changed += _truncate_message(
                messages[idx],
                text_cap=cap,
                rc_cap=max(80, cap // 4),
                args_cap=cap,
                strip_images=False,
            )
        if changed:
            notes.append(f"old_trunc(cap={cap},tail={keep_tail})={changed}")
            res = finish("pass2-old-truncate")
            if res[0] is not None:
                return res

    # Проход 3: удаляем самые старые средние ходы, разрезая только на допустимых
    # границах (не на role="tool", чтобы не оставить «осиротевшие» tool-сообщения
    # и не разорвать пару assistant(tool_calls) -> tool).
    sys_msgs = [m for m in messages if isinstance(m, dict) and m.get("role") == "system"]
    non_sys = [m for m in messages if not (isinstance(m, dict) and m.get("role") == "system")]
    if len(non_sys) > 2:
        first_user_idx = next(
            (i for i, m in enumerate(non_sys) if isinstance(m, dict) and m.get("role") == "user"),
            None,
        )
        first_prefix = [non_sys[first_user_idx]] if first_user_idx is not None else []
        first_size = (len(_serialize(first_prefix[0])) + 1) if first_prefix else 0
        bridge = {
            "role": "assistant",
            "content": "[agy-413-proxy: опущены промежуточные ходы, чтобы уложиться в лимит 2 MiB. Продолжай с последних сообщений ниже.]",
            "reasoning_content": "Continuing compacted conversation.",
        }
        bridge_size = len(_serialize(bridge)) + 1
        base_doc = dict(doc)
        base_doc["messages"] = []
        overhead = len(_serialize(base_doc))
        sys_sizes = sum(len(_serialize(m)) + 1 for m in sys_msgs)
        msg_sizes = [len(_serialize(m)) + 1 for m in non_sys]
        suf = [0] * (len(msg_sizes) + 1)
        for i in range(len(msg_sizes) - 1, -1, -1):
            suf[i] = suf[i + 1] + msg_sizes[i]

        start_k = (first_user_idx + 1) if first_user_idx is not None else 1
        for k in range(start_k, len(non_sys)):
            m = non_sys[k]
            if not isinstance(m, dict) or m.get("role") == "tool":
                continue
            role = m.get("role")
            use_bridge = role == "user"
            est = overhead + sys_sizes + first_size + (bridge_size if use_bridge else 0) + suf[k] + 64
            if est > target_bytes:
                continue
            cand = list(sys_msgs) + list(first_prefix)
            if use_bridge:
                cand.append(bridge)
            cand.extend(non_sys[k:])
            doc["messages"] = cand
            out = _serialize(doc)
            if len(out) <= target_bytes:
                dropped = k - start_k
                notes.append(f"windowed(dropped={dropped},kept={len(cand)})")
                return out, f"pass3-window ({' ; '.join(notes)})"

        # Если даже максимальный разрез не уложился в цель, оставляем сокращённый
        # хвост, чтобы проход 4 ужимал уже меньшее число сообщений.
        last_k = None
        for k in range(len(non_sys) - 1, start_k - 1, -1):
            if isinstance(non_sys[k], dict) and non_sys[k].get("role") != "tool":
                last_k = k
                break
        if last_k is not None:
            cand = list(sys_msgs) + list(first_prefix)
            if isinstance(non_sys[last_k], dict) and non_sys[last_k].get("role") == "user":
                cand.append(bridge)
            cand.extend(non_sys[last_k:])
            doc["messages"] = cand
            notes.append(f"windowed_max(dropped={last_k - start_k},kept={len(cand)})")
            messages = doc["messages"]

    # Проход 4: агрессивно ужимаем ВСЕ сообщения (включая недавние) и все изображения.
    if isinstance(doc.get("messages"), list):
        messages = doc["messages"]
        removed_imgs = 0
        for m in messages:
            if isinstance(m, dict):
                removed_imgs += _strip_images_in_msg(m, strip_all=True)
        if removed_imgs:
            notes.append(f"all_imgs={removed_imgs}")
            res = finish("pass4-strip-all-images")
            if res[0] is not None:
                return res

        for text_cap, rc_cap in ((20000, 4000), (6000, 1500), (1500, 400), (400, 100), (120, 40)):
            changed = 0
            for m in messages:
                if not isinstance(m, dict):
                    continue
                if m.get("role") == "system":
                    continue
                changed += _truncate_message(
                    m,
                    text_cap=text_cap,
                    rc_cap=rc_cap,
                    args_cap=text_cap,
                    strip_images=True,
                )
            if changed:
                notes.append(f"all_trunc(cap={text_cap})={changed}")
                res = finish("pass4-aggressive-truncate")
                if res[0] is not None:
                    return res

        # Ужимаем system-сообщения (крайняя мера).
        for sys_cap in (20000, 5000, 1000):
            changed = 0
            for m in messages:
                if isinstance(m, dict) and m.get("role") == "system":
                    changed += _truncate_message(
                        m, text_cap=sys_cap, rc_cap=sys_cap, args_cap=sys_cap, strip_images=True
                    )
            if changed:
                notes.append(f"sys_trunc(cap={sys_cap})={changed}")
                res = finish("pass4b-system-truncate")
                if res[0] is not None:
                    return res

        # Ужимаем описания инструментов (не ломая схему параметров).
        for tool_cap in (500, 150, 50):
            changed = _clip_tool_descriptions(doc, tool_cap)
            if changed:
                notes.append(f"tool_desc(cap={tool_cap})={changed}")
                res = finish("pass4c-tools-desc")
                if res[0] is not None:
                    return res

        # Аварийное урезание: оставляем system + последний user
        # (+ последнюю завершённую пару assistant/tool, если она помещается).
        has_user = any(isinstance(m, dict) and m.get("role") == "user" for m in messages)
        if has_user:
            keep_sys = [m for m in messages if isinstance(m, dict) and m.get("role") == "system"]
            non_sys_all = [m for m in messages if not (isinstance(m, dict) and m.get("role") == "system")]
            user_idxs_all = [i for i, m in enumerate(non_sys_all) if isinstance(m, dict) and m.get("role") == "user"]
            lu = user_idxs_all[-1]
            candidates = [keep_sys + non_sys_all[lu:]]
            # Последняя завершённая группа assistant(tool_calls) + соответствующие tool-ответы.
            last_group = [non_sys_all[lu]]
            for j in range(len(non_sys_all) - 1, lu, -1):
                m = non_sys_all[j]
                if isinstance(m, dict) and m.get("role") == "assistant":
                    grp = [m]
                    await_ids = {
                        tc.get("id")
                        for tc in (m.get("tool_calls") or [])
                        if isinstance(tc, dict) and tc.get("id")
                    }
                    if await_ids:
                        for k in range(j + 1, len(non_sys_all)):
                            mk = non_sys_all[k]
                            if isinstance(mk, dict) and mk.get("role") == "tool" and mk.get("tool_call_id") in await_ids:
                                grp.append(mk)
                                await_ids.discard(mk.get("tool_call_id"))
                            else:
                                break
                    if not await_ids:
                        last_group = [non_sys_all[lu]] + grp
                    break
            if len(last_group) > 1:
                candidates.append(keep_sys + last_group)
            for cand in candidates:
                doc["messages"] = cand
                out = _serialize(doc)
                if len(out) <= target_bytes:
                    notes.append(f"emergency_tail(msgs={len(cand)})")
                    return out, f"pass4d-emergency-tail ({' ; '.join(notes)})"
            # Последний шанс: system + последний user (укороченный).
            doc["messages"] = keep_sys + [non_sys_all[lu]]
            if isinstance(doc["messages"][-1].get("content"), str):
                doc["messages"][-1]["content"] = _clip_text(doc["messages"][-1]["content"], 40)
            out = _serialize(doc)
            if len(out) <= target_bytes:
                notes.append("emergency_user_only")
                return out, f"pass4d-emergency-user-only ({' ; '.join(notes)})"

    return None, "не удалось ужать до цели: " + "; ".join(notes)


def shrink_openai_body(body_bytes, target_bytes):
    """
    Парсит тело запроса (при необходимости распаковывает gzip), ужимает messages.
    Возвращает (new_bytes, note, was_gzip) либо (None, reason, was_gzip).
    """
    raw, was_gzip = _decode_request_body(body_bytes)
    if len(raw) <= target_bytes:
        return None, "уже меньше цели", was_gzip
    try:
        doc = json.loads(raw.decode("utf-8"))
    except Exception as exc:
        return None, f"не JSON: {exc}", was_gzip
    with _shrink_sem:
        out, note = _shrink_doc(doc, target_bytes)
    del doc
    if out is None:
        return None, note, was_gzip
    return out, note, was_gzip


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
    """Читает один HTTP/1.1 запрос. Возвращает (head, headers, body)."""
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


def resolve_route(path):
    """Возвращает ((scheme, host, port), upstream_path)."""
    path_only, sep, query = path.partition("?")
    rebuilt_suffix = (sep + query) if sep else ""
    if path_only.startswith("/koi/"):
        return ROUTES["koi"], path_only[len("/koi"):] + rebuilt_suffix
    if path_only.startswith("/refuseless/"):
        return ROUTES["refuseless"], path_only[len("/refuseless"):] + rebuilt_suffix
    return DEFAULT_ROUTE, path_only + rebuilt_suffix


def _send_healthz(client):
    body = b'{"ok":true,"service":"agy-413-proxy"}'
    resp = (
        b"HTTP/1.1 200 OK\r\n"
        b"Content-Type: application/json\r\n"
        b"Content-Length: " + str(len(body)).encode() + b"\r\n"
        b"Connection: close\r\n\r\n" + body
    )
    client.sendall(resp)


def _forward_to_upstream(route, method, upstream_target, req_headers, payload_bytes):
    """
    Отправляет запрос во внешний провайдер, возвращает (conn, resp, first_err_body, status).
    При статусе 413 возвращает прочитанное тело ошибки в first_err_body.
    """
    scheme, host, port = route
    # Фильтруем hop-by-hop и пересчитываемые заголовки.
    skip = {
        "host", "connection", "content-length", "transfer-encoding",
        "expect", "content-encoding", "accept-encoding", "keep-alive",
        "proxy-connection", "te", "trailer", "upgrade",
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
        up_headers["User-Agent"] = "agy-413-proxy/1.0"
    up_headers["Accept-Encoding"] = "identity"

    timeout = 300
    if scheme == "https":
        ctx = ssl.create_default_context()
        conn = http.client.HTTPSConnection(host, port, timeout=timeout, context=ctx)
    else:
        conn = http.client.HTTPConnection(host, port, timeout=timeout)
    try:
        conn.connect()
        try:
            conn.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except Exception:
            pass
        body_to_send = payload_bytes if method in ("POST", "PUT", "PATCH") or payload_bytes else None
        conn.request(method, upstream_target, body=body_to_send, headers=up_headers)
        resp = conn.getresponse()
        status = resp.status
        first_err = b""
        if status == 413:
            try:
                first_err = resp.read(65536)
            except Exception:
                first_err = b""
        return conn, resp, first_err, status
    except Exception:
        try:
            conn.close()
        except Exception:
            pass
        raise


def _send_chunked_response(client, resp, header_block):
    client.sendall(header_block)
    while True:
        chunk = resp.read1(65536)
        if not chunk:
            break
        client.sendall(f"{len(chunk):x}\r\n".encode("ascii") + chunk + b"\r\n")
    client.sendall(b"0\r\n\r\n")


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

        if method == "GET" and target.partition("?")[0] == "/healthz":
            _send_healthz(client)
            return

        orig_len = len(body) if body else 0
        had_large_body = orig_len >= TRIM_THRESHOLD

        # Декомпрессия gzip для проверки размера и сжатия JSON (gateway обычно шлёт identity).
        raw_body, was_gzip = _decode_request_body(body) if body else (b"", False)
        if len(raw_body) > orig_len:
            had_large_body = had_large_body or len(raw_body) >= TRIM_THRESHOLD

        payload_bytes = raw_body
        is_json_chat = (
            method == "POST"
            and payload_bytes
            and payload_bytes[:1] in (b"{", b" ")
        )

        # Проактивное сжатие, если тело уже близко к лимиту 2 MiB.
        if is_json_chat and len(payload_bytes) > PROACTIVE_LIMIT:
            shrunk, note, _ = shrink_openai_body(payload_bytes, PROACTIVE_TARGET)
            if shrunk is not None:
                log(f"{method} {target}: proactive shrink {len(payload_bytes)} -> {len(shrunk)} bytes ({note})")
                payload_bytes = shrunk
            else:
                log(f"{method} {target}: proactive shrink skipped ({note}), len={len(payload_bytes)}")

        route, upstream_target = resolve_route(target)

        # Первая отправка + до len(RETRY_TARGETS) повторов на HTTP 413.
        attempt = 0
        first_err_body = b""

        while True:
            conn, resp, err_prefix, status = _forward_to_upstream(
                route, method, upstream_target, req_headers, payload_bytes
            )
            if status == 413 and attempt < len(RETRY_TARGETS):
                target_bytes = RETRY_TARGETS[attempt]
                attempt += 1
                try:
                    conn.close()
                except Exception:
                    pass
                conn = None
                if is_json_chat:
                    shrunk, note, _ = shrink_openai_body(raw_body, target_bytes)
                    if shrunk is not None and len(shrunk) < len(payload_bytes):
                        log(
                            f"{method} {target}: HTTP 413 -> retry #{attempt}, "
                            f"{len(payload_bytes)} -> {len(shrunk)} bytes ({note})"
                        )
                        payload_bytes = shrunk
                        continue
                    log(f"{method} {target}: HTTP 413 -> shrink failed ({note})")
                else:
                    log(f"{method} {target}: HTTP 413 on non-JSON body, pass-through")
                # Не смогли ужать — возвращаем исходный 413.
                first_err_body = err_prefix
                # Пересоздаём conn/resp нельзя: выше мы закрыли conn, поэтому сохраним тело
                # и отправим синтетический ответ чуть ниже.
                conn = None
                resp = None
                break
            first_err_body = err_prefix
            break

        if conn is None and resp is None:
            # Финализируем 413-ответ, который не удалось ужать.
            body_err = first_err_body or b'{"error":{"message":"payload too large"}}'
            hdr = (
                f"HTTP/1.1 413 Payload Too Large\r\n"
                f"Content-Type: application/json; charset=utf-8\r\n"
                f"Content-Length: {len(body_err)}\r\n"
                f"Connection: close\r\n\r\n"
            ).encode("latin-1") + body_err
            client.sendall(hdr)
            return

        if status == 413:
            pass  # обработано в ветке выше; сюда не попадаем

        # Собираем заголовки ответа, исключая hop-by-hop и framing.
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

        if status >= 400:
            # Ошибочные ответы обычно короткие: дочитываем целиком для Content-Length.
            rest = b""
            try:
                rest = resp.read(1024 * 1024)
            except Exception:
                pass
            full_err = first_err_body + rest
            resp_lines.append(f"Content-Length: {len(full_err)}")
            resp_lines.append("Connection: close")
            header_block = ("\r\n".join(resp_lines) + "\r\n\r\n").encode("latin-1")
            # Освобождаем крупные буферы до отправки.
            payload_bytes = None
            raw_body = None
            body = None
            if conn is not None:
                try:
                    conn.close()
                except Exception:
                    pass
                conn = None
            client.sendall(header_block + full_err)
            return

        # Успешный ответ: стримим chunked-кодированием с немедленным flush.
        resp_lines.append("Transfer-Encoding: chunked")
        resp_lines.append("Connection: close")
        header_block = ("\r\n".join(resp_lines) + "\r\n\r\n").encode("latin-1")

        # КРИТИЧНО: освобождаем большие буферы запроса ДО ожидания долгого SSE-стрима.
        payload_bytes = None
        raw_body = None
        body = None
        if had_large_body:
            maybe_trim_heap()

        _send_chunked_response(client, resp, header_block)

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
    log(
        f"agy-413-proxy listening on {LISTEN_HOST}:{LISTEN_PORT}, "
        f"proactive_limit={PROACTIVE_LIMIT}, proactive_target={PROACTIVE_TARGET}, "
        f"retry_targets={RETRY_TARGETS}"
    )
    with Server((LISTEN_HOST, LISTEN_PORT), handle) as srv:
        srv.serve_forever()
