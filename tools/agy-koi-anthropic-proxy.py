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
import base64
import ctypes
import datetime
import gc
import http.client
import io
import json
import os
import pathlib
import socket
import socketserver
import ssl
import sys
import threading
import time

# Pillow is vendored in ~/.local/lib/agy-koi-proxy so the system python can
# downscale oversized images without depending on the drivesim virtualenv.
_VENDOR_DIR = pathlib.Path.home() / ".local/lib/agy-koi-proxy"
if _VENDOR_DIR.is_dir() and str(_VENDOR_DIR) not in sys.path:
    sys.path.insert(0, str(_VENDOR_DIR))
try:
    from PIL import Image
except Exception:  # pragma: no cover - proxy still works, just drops oversized images
    Image = None

LISTEN_HOST = os.environ.get("AGY_KOI_PROXY_HOST", "127.0.0.1")
LISTEN_PORT = int(os.environ.get("AGY_KOI_PROXY_PORT", "24193"))
UPSTREAM_HOST, UPSTREAM_PORT = "api.koicompute.co", 443

LOG_PATH = os.environ.get("AGY_KOI_PROXY_LOG", "/tmp/agy_koi_anthropic_proxy.log")

# Лимиты koicompute Anthropic API (замерены прямыми запросами):
# - одно изображение: <= ~1 MiB в декодированном виде, иначе HTTP 400
#   "The model can't take an attachment in this request";
# - тело запроса: ~4 MiB (5 MB -> HTTP 413, 4.7 MB -> HTTP 503/413);
# - число изображений: при переполнении HTTP 400 "... more images ...".
# Оставляем только самые свежие изображения, ужимаем слишком большие и
# адаптивно снижаем лимит при повторе (6 -> 4 -> 2 -> 1 -> 0).
IMAGE_LIMIT_STEPS = (6, 4, 2, 1, 0)
MAX_IMAGE_DECODED_BYTES = 950_000
MAX_IMAGE_B64_BYTES = 1_280_000
# Мульти-картиночные запросы ограничены бюджетом пикселей (image tokens):
# 4x256 (~262k px) ещё проходят, 5x256 (~328k px) уже дают 400 "more images",
# 8x128 (~131k px) проходят. Поэтому при >1 изображении держим суммарно
# не более 250k пикселей; одно самое свежее изображение разрешено всегда.
MAX_TOTAL_IMAGE_B64_BYTES = 1_000_000
MAX_TOTAL_IMAGE_PIXELS = 250_000
MAX_IMAGE_DIMENSION = 1568
MAX_BODY_BYTES = 3_800_000
IMAGE_HINT_TTL_SEC = 60
OMIT_IMAGE_TEXT = "[earlier image omitted to stay within provider image limit]"
IMAGE_HINT = {}

# Ограничение числа одновременно обрабатываемых тяжёлых запросов (чтение тела +
# JSON-разбор/сжатие + ожидание заголовков ответа). Стриминг SSE сюда не входит
# и после получения заголовков слот освобождается.
HEAVY_CONCURRENCY = int(os.environ.get("AGY_KOI_PROXY_HEAVY_CONCURRENCY", "4"))

_SSL_CTX = ssl.create_default_context()
_heavy_sem = threading.Semaphore(HEAVY_CONCURRENCY)
_log_lock = threading.Lock()
_trim_lock = threading.Lock()
_hint_lock = threading.Lock()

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


def _serialize(doc):
    return json.dumps(doc, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def _reencode_image(block, raw, max_b64=MAX_IMAGE_B64_BYTES):
    """Пережимает изображение в JPEG до лимитов. Возвращает (b64, w, h) или None."""
    src = block.get("source")
    if not isinstance(src, dict) or src.get("type") != "base64":
        return None
    if Image is None:
        return None
    try:
        with Image.open(io.BytesIO(raw)) as im:
            im.load()
            img = im.copy()
    except Exception:
        return None
    try:
        if img.mode == "P" and "transparency" in img.info:
            img = img.convert("RGBA")
        if img.mode in ("RGBA", "LA"):
            rgba = img.convert("RGBA")
            bg = Image.new("RGB", rgba.size, (255, 255, 255))
            bg.paste(rgba, mask=rgba.split()[-1])
            rgb = bg
        elif img.mode != "RGB":
            rgb = img.convert("RGB")
        else:
            rgb = img
        for max_dim in (
            MAX_IMAGE_DIMENSION, 1400, 1200, 1024, 896, 768, 640, 512, 384, 256,
        ):
            frame = rgb.copy()
            if max(frame.size) > max_dim:
                frame.thumbnail((max_dim, max_dim), Image.Resampling.LANCZOS)
            for quality in (86, 78, 70, 62, 54, 46, 38, 30):
                buf = io.BytesIO()
                frame.save(buf, format="JPEG", quality=quality, optimize=True, progressive=True)
                raw_out = buf.getvalue()
                if len(raw_out) <= MAX_IMAGE_DECODED_BYTES - 4096:
                    b64 = base64.b64encode(raw_out).decode("ascii")
                    if len(b64) <= max_b64:
                        src["type"] = "base64"
                        src["media_type"] = "image/jpeg"
                        src["data"] = b64
                        return b64, frame.size[0], frame.size[1]
    except Exception:
        return None
    return None


def _prepare_image(block):
    """Возвращает (b64_len, pixels, resized) либо None, если изображение не готово к отправке."""
    src = block.get("source")
    if not isinstance(src, dict) or src.get("type") != "base64":
        return None
    data = src.get("data")
    if not isinstance(data, str):
        return None
    try:
        raw = base64.b64decode(data, validate=False)
    except Exception:
        return None
    w = h = None
    if Image is not None:
        try:
            with Image.open(io.BytesIO(raw)) as im:
                w, h = im.size
        except Exception:
            w = h = None
    too_big = (
        len(raw) > MAX_IMAGE_DECODED_BYTES
        or len(data) > MAX_IMAGE_B64_BYTES
        or (w is not None and h is not None and max(w, h) > MAX_IMAGE_DIMENSION)
    )
    if not too_big:
        if w is not None and h is not None:
            return len(data), w * h, False
        # Не смогли определить размеры — считаем изображение крупным.
        return len(data), MAX_TOTAL_IMAGE_PIXELS, False
    res = _reencode_image(block, raw)
    if res is None:
        # Если проблема была только в размерах, а байты в лимите — оставляем как есть.
        if len(raw) <= MAX_IMAGE_DECODED_BYTES and len(data) <= MAX_IMAGE_B64_BYTES:
            return len(data), (w or 1024) * (h or 1024), False
        return None
    b64, nw, nh = res
    return len(b64), nw * nh, True


def limit_images_in_doc(doc, max_images=IMAGE_LIMIT_STEPS[0], max_total_b64=MAX_TOTAL_IMAGE_B64_BYTES):
    """Оставляет только последние (самые свежие) изображения в пределах лимитов.

    Возвращает (kept, omitted, resized).
    """
    slots = _collect_image_slots(doc)
    if not slots:
        return 0, 0, 0
    keep = [False] * len(slots)
    kept = 0
    total_b64 = 0
    total_px = 0
    resized = 0
    # Идём от самых свежих к старым.
    for idx in range(len(slots) - 1, -1, -1):
        if max_images <= 0 or kept >= max_images:
            break
        if kept > 0 and (
            total_px >= MAX_TOTAL_IMAGE_PIXELS or total_b64 >= max_total_b64
        ):
            # Бюджет уже исчерпан: остальные (более старые) изображения не декодируем.
            break
        _, container, pos, _ = slots[idx]
        block = container[pos]
        if not isinstance(block, dict):
            continue
        src = block.get("source")
        if not isinstance(src, dict) or src.get("type") != "base64":
            # URL/иной источник: оставляем только если это первое (самое свежее) изображение.
            if kept == 0:
                keep[idx] = True
                kept += 1
                total_px += MAX_TOTAL_IMAGE_PIXELS
            continue
        prepared = _prepare_image(block)
        if prepared is None:
            continue
        size, pixels, was_resized = prepared
        if kept > 0 and (
            total_b64 + size > max_total_b64
            or total_px + pixels > MAX_TOTAL_IMAGE_PIXELS
        ):
            continue
        keep[idx] = True
        kept += 1
        total_b64 += size
        total_px += pixels
        if was_resized:
            resized += 1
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
    return kept, omitted, resized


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


def _clip_text(s, cap):
    if not isinstance(s, str) or len(s) <= cap:
        return s
    omitted = len(s) - cap
    head = (cap * 2) // 3
    tail = cap - head
    return s[:head] + f"\n...[agy-koi-proxy: усечено {omitted} симв. для лимита запроса]...\n" + s[-tail:]


def _truncate_text_blocks(msg, cap):
    """Укорачивает только текст, не трогая tool_use.input и base64-изображения."""
    if not isinstance(msg, dict):
        return 0
    changed = 0
    content = msg.get("content")
    if isinstance(content, str):
        new = _clip_text(content, cap)
        if new != content:
            msg["content"] = new
            changed += 1
        return changed
    if not isinstance(content, list):
        return 0
    for blk in content:
        if not isinstance(blk, dict):
            continue
        btype = blk.get("type")
        if btype == "text" and isinstance(blk.get("text"), str):
            new = _clip_text(blk["text"], cap)
            if new != blk["text"]:
                blk["text"] = new
                changed += 1
        elif btype == "tool_result":
            tc = blk.get("content")
            if isinstance(tc, str):
                new = _clip_text(tc, cap)
                if new != tc:
                    blk["content"] = new
                    changed += 1
            elif isinstance(tc, list):
                for sub in tc:
                    if isinstance(sub, dict) and sub.get("type") == "text" and isinstance(sub.get("text"), str):
                        new = _clip_text(sub["text"], cap)
                        if new != sub["text"]:
                            sub["text"] = new
                            changed += 1
    return changed


def _msg_has_tool_result(msg):
    if not isinstance(msg, dict):
        return False
    content = msg.get("content")
    if not isinstance(content, list):
        return False
    return any(isinstance(b, dict) and b.get("type") == "tool_result" for b in content)


def shrink_doc_to_body_limit(doc, target_bytes):
    """Ужимает doc до target_bytes: старые тексты, затем окно сообщений.

    Возвращает (body_bytes, note).
    """
    out = _serialize(doc)
    if len(out) <= target_bytes:
        return out, ""
    notes = []
    msgs = doc.get("messages")
    if not isinstance(msgs, list) or not msgs:
        return out, ""

    # Проход 1: подрезаем длинные тексты в старых сообщениях.
    if len(msgs) > 7:
        for cap in (12000, 4000, 1200, 400):
            changed = 0
            for m in msgs[:-6]:
                changed += _truncate_text_blocks(m, cap)
            if changed:
                notes.append(f"old_text_cap={cap}")
                out = _serialize(doc)
                if len(out) <= target_bytes:
                    return out, "; ".join(notes)

    # Проход 2: удаляем самые старые ходы, оставляя системный префикс (первый user)
    # и суффикс, начинающийся с assistant или с user без tool_result.
    first_user = next(
        (i for i, m in enumerate(msgs) if isinstance(m, dict) and m.get("role") == "user"),
        None,
    )
    prefix_end = (first_user + 1) if first_user is not None else 0
    prefix = list(msgs[:prefix_end])
    n = len(msgs)
    sizes = [len(_serialize(m)) + 1 for m in msgs]
    base_doc = dict(doc)
    base_doc["messages"] = []
    overhead = len(_serialize(base_doc))
    prefix_size = sum(sizes[:prefix_end])
    bridge = {
        "role": "assistant",
        "content": "[agy-koi-proxy: старые ходы опущены, чтобы уложиться в лимит запроса. Продолжай с последних сообщений ниже.]",
    }
    bridge_size = len(_serialize(bridge)) + 1
    suffix = [0] * (n + 1)
    for i in range(n - 1, -1, -1):
        suffix[i] = suffix[i + 1] + sizes[i]

    start_cut = prefix_end if prefix_end > 0 else 0
    for cut in range(max(1, start_cut), n):
        m = msgs[cut]
        if not isinstance(m, dict):
            continue
        role = m.get("role")
        if role == "assistant":
            add_bridge = False
        elif role == "user" and not _msg_has_tool_result(m):
            add_bridge = True
        else:
            continue
        est = overhead + prefix_size + suffix[cut] + (bridge_size if add_bridge else 0) + 64
        if est > target_bytes:
            continue
        cand = prefix + ([bridge] if add_bridge else []) + msgs[cut:]
        doc["messages"] = cand
        out = _serialize(doc)
        if len(out) <= target_bytes:
            notes.append(f"windowed(dropped={cut - start_cut},kept={len(cand)})")
            return out, "; ".join(notes)
        doc["messages"] = msgs

    # Проход 3: если даже минимальное окно не влезло — снимаем оставшиеся
    # изображения и агрессивно режем тексты.
    removed = limit_images_in_doc(doc, max_images=0)
    if removed[1]:
        notes.append(f"stripped_images={removed[1]}")
        out = _serialize(doc)
        if len(out) <= target_bytes:
            return out, "; ".join(notes)
    for cap in (16000, 4000, 1000, 300, 100):
        changed = 0
        for m in msg_list(doc):
            changed += _truncate_text_blocks(m, cap)
        if changed:
            notes.append(f"all_text_cap={cap}")
            out = _serialize(doc)
            if len(out) <= target_bytes:
                return out, "; ".join(notes)
    return _serialize(doc), "; ".join(notes)


def msg_list(doc):
    msgs = doc.get("messages")
    return msgs if isinstance(msgs, list) else []


def _hint_key(doc):
    model = doc.get("model") if isinstance(doc, dict) else None
    return model if isinstance(model, str) and model else "*"


def get_image_hint(model):
    now = time.monotonic()
    with _hint_lock:
        entry = IMAGE_HINT.get(model)
        if entry and entry[1] > now:
            return entry[0]
        IMAGE_HINT.pop(model, None)
    return IMAGE_LIMIT_STEPS[0]


def set_image_hint(model, limit, ttl=IMAGE_HINT_TTL_SEC):
    with _hint_lock:
        IMAGE_HINT[model] = (limit, time.monotonic() + ttl)


def steps_at_or_below(limit):
    steps = [s for s in IMAGE_LIMIT_STEPS if s <= limit]
    return tuple(steps) if steps else (IMAGE_LIMIT_STEPS[-1],)


def transform_request_body(path_only, body, max_images=IMAGE_LIMIT_STEPS[0], body_limit=MAX_BODY_BYTES):
    """Возвращает (new_body_bytes, note, kept_images)."""
    if not body or path_only != "/v1/messages":
        return body, "", 0
    try:
        doc = json.loads(body.decode("utf-8"))
    except Exception:
        return body, "", 0
    kept, omitted, resized = limit_images_in_doc(doc, max_images=max_images)
    hoisted = hoist_tool_result_images(doc)
    notes = []
    if omitted:
        notes.append(f"omitted {omitted} old image(s)")
    if kept:
        notes.append(f"kept {kept} image(s)")
    if resized:
        notes.append(f"resized {resized} image(s)")
    if hoisted:
        notes.append(f"hoisted {hoisted}")
    out = _serialize(doc)
    if len(out) > body_limit:
        out, shrink_note = shrink_doc_to_body_limit(doc, body_limit)
        if shrink_note:
            notes.append(shrink_note)
    if not notes:
        return body, "", kept
    return out, ", ".join(notes), kept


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


def _read_head(conn):
    """Читает только заголовки запроса. Возвращает (head, headers, rest)."""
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
    return head, head.decode("latin-1", "replace"), rest


def _read_body(conn, headers, rest):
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
        return body

    if length == 0:
        return b""

    while len(rest) < length:
        need = length - len(rest)
        chunk = conn.recv(min(1 << 20, max(65536, need)))
        if not chunk:
            break
        rest.extend(chunk)
    if len(rest) > length:
        del rest[length:]
    return rest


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
    conn = http.client.HTTPSConnection(UPSTREAM_HOST, UPSTREAM_PORT, timeout=300, context=_SSL_CTX)
    conn.connect()
    try:
        conn.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    except Exception:
        pass
    return conn


def _build_up_headers(req_headers):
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
    return up_headers


def handle(client, client_address=None, server=None):
    conn = None
    acquired = False
    had_large_body = False
    try:
        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        client.settimeout(300)
        head, headers, rest = _read_head(client)
        if head is None:
            return
        method, target, req_headers = parse_header_lines(head)
        path_only = target.partition("?")[0]
        if method == "GET" and path_only == "/healthz":
            _send_healthz(client)
            return

        # Сначала принимаем тело целиком, чтобы шлюз не блокировался на записи
        # (иначе его POLLOUT-таймаут даёт 503 socket write timed out).
        body = _read_body(client, headers, rest)
        rest = None

        if body and len(body) >= (1 << 20):
            had_large_body = True

        up_path = resolve_upstream_path(target)
        up_path_only = up_path.partition("?")[0]
        up_headers = _build_up_headers(req_headers)

        base_body = body
        new_body = body
        note = ""
        resp = None
        status = 0
        first_err = b""
        attempts = 0
        model = "*"
        kept = 0
        if method == "POST" and base_body:
            try:
                _doc = json.loads(base_body.decode("utf-8"))
                if isinstance(_doc, dict) and isinstance(_doc.get("model"), str) and _doc["model"]:
                    model = _doc["model"]
            except Exception:
                pass
        start_limit = get_image_hint(model) if method == "POST" else IMAGE_LIMIT_STEPS[0]
        steps = steps_at_or_below(start_limit)
        step_pos = 0
        force_zero = False
        body_limit = MAX_BODY_BYTES
        body_limit_retried = False
        max_imgs = steps[0]

        while True:
            max_imgs = 0 if force_zero else steps[min(step_pos, len(steps) - 1)]
            attempts += 1
            if method == "POST" and base_body:
                # Тяжёлая фаза (JSON-разбор/сжатие) ограничена семафором.
                _heavy_sem.acquire()
                acquired = True
                try:
                    new_body, note, kept = transform_request_body(
                        up_path_only, base_body, max_images=max_imgs, body_limit=body_limit
                    )
                finally:
                    _heavy_sem.release()
                    acquired = False
                if note:
                    log(
                        f"{method} {path_only} [{model}] try#{attempts} max_imgs={max_imgs}: "
                        f"{note} ({len(base_body)} -> {len(new_body)} bytes)"
                    )
            else:
                new_body = base_body
                kept = 0
            conn = _connect_upstream()
            body_to_send = new_body if method in ("POST", "PUT", "PATCH") or new_body else None
            try:
                conn.request(method, up_path, body=body_to_send, headers=up_headers)
                resp = conn.getresponse()
            except Exception as exc:
                log(
                    f"{method} {path_only} [{model}] try#{attempts}: upstream request failed: "
                    f"{type(exc).__name__}: {exc}"
                )
                try:
                    conn.close()
                except Exception:
                    pass
                conn = None
                resp = None
                status = 0
                break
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
            too_big_attachment = (
                status == 400
                and ("take an attachment" in err_low or "smaller one" in err_low)
            )
            too_big_body = (
                status == 413
                or (status == 503 and ("prompt this long" in err_low or "too large" in err_low))
            )
            if too_many_images and not force_zero and (
                step_pos + 1 < len(steps) or steps[-1] != 0
            ):
                next_pos = step_pos + 1
                next_limit = steps[next_pos] if next_pos < len(steps) else 0
                step_pos = next_pos
                if step_pos >= len(steps):
                    force_zero = True
                set_image_hint(model, next_limit)
                log(
                    f"{method} {path_only} [{model}] try#{attempts}: HTTP 400 too many images "
                    f"-> retry with max_images={next_limit}"
                )
                try:
                    conn.close()
                except Exception:
                    pass
                conn = None
                continue
            if too_big_attachment and kept > 0 and not force_zero:
                log(
                    f"{method} {path_only} [{model}] try#{attempts}: HTTP 400 oversized attachment "
                    f"(kept={kept}) -> retry with max_images=0"
                )
                try:
                    conn.close()
                except Exception:
                    pass
                conn = None
                force_zero = True
                continue
            if too_big_body and not body_limit_retried:
                body_limit_retried = True
                body_limit = max(1_200_000, min(body_limit * 3 // 4, 2_600_000))
                log(
                    f"{method} {path_only} [{model}] try#{attempts}: HTTP {status} body too large "
                    f"-> retry with body_limit={body_limit}"
                )
                try:
                    conn.close()
                except Exception:
                    pass
                conn = None
                continue
            break

        if resp is not None and 200 <= status < 300 and attempts > 1:
            log(
                f"{method} {path_only} [{model}]: succeeded after {attempts} attempts "
                f"(max_imgs={max_imgs}, body={len(new_body)} bytes)"
            )
        elif resp is not None and status >= 400:
            log(
                f"{method} {path_only} [{model}]: final HTTP {status} after {attempts} attempt(s): "
                f"{first_err[:220]!r}"
            )

        if resp is None:
            err_body = b'{"type":"error","error":{"type":"api_error","message":"koi proxy upstream connection failed"}}'
            hdr = (
                b"HTTP/1.1 502 Bad Gateway\r\nContent-Type: application/json\r\n"
                + f"Content-Length: {len(err_body)}\r\nConnection: close\r\n\r\n".encode("ascii")
            )
            try:
                client.sendall(hdr + err_body)
            except Exception:
                pass
            return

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
            if acquired:
                _heavy_sem.release()
                acquired = False
            client.sendall(header_block + first_err)
            return

        resp_lines.append("Transfer-Encoding: chunked")
        resp_lines.append("Connection: close")
        header_block = ("\r\n".join(resp_lines) + "\r\n\r\n").encode("latin-1")
        # Тяжёлая фаза завершена (заголовки ответа получены) — освобождаем слот.
        if acquired:
            _heavy_sem.release()
            acquired = False
        client.sendall(header_block)
        while True:
            try:
                chunk = resp.read1(65536)
            except Exception as exc:
                log(
                    f"{method} {path_only} [{model}]: upstream stream error: "
                    f"{type(exc).__name__}: {exc}"
                )
                # Сообщаем gateway/Anthropic-транслятору об обрыве апстрима, чтобы
                # он зафиксировал ошибку, а не молча оборвал SSE без причины.
                err_frame = (
                    b'event: error\n'
                    b'data: {"type":"error","error":{"type":"api_error","message":"upstream stream interrupted"}}\n\n'
                )
                try:
                    client.sendall(f"{len(err_frame):x}\r\n".encode("ascii") + err_frame + b"\r\n")
                except Exception:
                    pass
                break
            if not chunk:
                break
            try:
                client.sendall(f"{len(chunk):x}\r\n".encode("ascii") + chunk + b"\r\n")
            except Exception:
                break
        try:
            client.sendall(b"0\r\n\r\n")
        except Exception:
            pass
    except Exception as exc:
        log(f"error: {type(exc).__name__}: {exc}")
    finally:
        if acquired:
            try:
                _heavy_sem.release()
            except Exception:
                pass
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
