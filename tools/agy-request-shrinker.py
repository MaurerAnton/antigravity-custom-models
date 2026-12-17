#!/usr/bin/env python3
"""
agy-request-shrinker (v3 RAM-optimized): Fast HTTP/1.1 proxy in front of agy-custom-models.

When Antigravity sends a large CloudCode/Gemini JSON request (for example in long sessions
with many embedded screenshots/images) that exceeds MAX_BODY (default 16 MiB, safely under
Google Cloud Code Assist's request payload cap), this proxy strips the oldest base64 image
blobs first while keeping the newest images, all text, and all tool calls intact.

Key RAM optimizations (v3):
- Uses bytearray / list-join instead of O(N^2) immutable bytes concatenation.
- Streams rewritten headers + memoryview(new_body) directly without allocating a combined copy.
- Releases `body` and `new_body` IMMEDIATELY after upstream send, BEFORE waiting on long SSE streams.
- Bounds concurrent large-JSON shrinks with Semaphore(2) and triggers gc.collect() + glibc malloc_trim(0)
  after any >= 1 MiB request so RSS stays ~40-80 MiB instead of hoarding >1.5 GiB in Python/glibc arenas.

Optional environment overrides:
  AGY_SHRINKER_LISTEN_HOST    (default: 127.0.0.1)
  AGY_SHRINKER_LISTEN_PORT    (default: 24190)
  AGY_SHRINKER_UPSTREAM_HOST  (default: 127.0.0.1)
  AGY_SHRINKER_UPSTREAM_PORT  (default: 24191)
  AGY_SHRINKER_MAX_MB         (default: 16)
  AGY_SHRINKER_LOG            (default: /tmp/agy_shrinker.log)
"""
import ctypes
import datetime
import gc
import json
import os
import re
import socket
import socketserver
import threading

LISTEN_HOST = os.environ.get("AGY_SHRINKER_LISTEN_HOST", "127.0.0.1")
LISTEN_PORT = int(os.environ.get("AGY_SHRINKER_LISTEN_PORT", "24190"))
UPSTREAM_HOST = os.environ.get("AGY_SHRINKER_UPSTREAM_HOST", "127.0.0.1")
UPSTREAM_PORT = int(os.environ.get("AGY_SHRINKER_UPSTREAM_PORT", "24191"))
MAX_BODY = int(float(os.environ.get("AGY_SHRINKER_MAX_MB", "16")) * 1024 * 1024)
TRIM_THRESHOLD = 1 * 1024 * 1024  # trim glibc/python heap after >= 1 MiB bodies
LOG_PATH = os.environ.get("AGY_SHRINKER_LOG", "/tmp/agy_shrinker.log")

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
    with _log_lock:
        with open(LOG_PATH, "a", encoding="utf-8") as fh:
            fh.write(msg + "\n")


B64_RE = re.compile(r"^[A-Za-z0-9+/=\r\n]{40000,}$")


def contains_b64(node):
    if isinstance(node, str):
        return len(node) > 40000 and bool(B64_RE.match(node))
    if isinstance(node, dict):
        return any(contains_b64(v) for v in node.values())
    if isinstance(node, list):
        return any(contains_b64(v) for v in node)
    return False


def find_removable(node, path=()):
    """Document-order paths of list elements holding large base64 image blobs."""
    if isinstance(node, dict):
        for key, value in node.items():
            yield from find_removable(value, path + (key,))
    elif isinstance(node, list):
        for i, value in enumerate(node):
            if isinstance(value, dict) and "role" not in value and contains_b64(value):
                yield path + (i,)
            else:
                yield from find_removable(value, path + (i,))


def _approx_node_bytes(node):
    if isinstance(node, str):
        return len(node) + 2
    if isinstance(node, dict):
        return sum(len(k) + 4 + _approx_node_bytes(v) for k, v in node.items()) + 2
    if isinstance(node, list):
        return sum(_approx_node_bytes(v) + 1 for v in node) + 2
    return 8


def shrink(body_bytes):
    """Single-pass O(N) shrink returning (new_body_bytes, removed_count, note)."""
    if len(body_bytes) <= MAX_BODY:
        return body_bytes, 0, "under limit"
    with _shrink_sem:
        try:
            doc = json.loads(body_bytes.decode("utf-8"))
        except Exception as exc:
            return body_bytes, 0, f"not json: {exc}"

        candidates = list(find_removable(doc))
        if not candidates:
            del doc
            return body_bytes, 0, "no removable images"

        est_bytes = len(body_bytes)
        to_drop = []
        for path in candidates:
            if est_bytes <= MAX_BODY:
                break
            parent = doc
            for k in path[:-1]:
                parent = parent[k]
            elem = parent[path[-1]]
            est_bytes -= _approx_node_bytes(elem)
            to_drop.append(path)

        by_parent = {}
        for path in to_drop:
            by_parent.setdefault(path[:-1], []).append(path[-1])
        removed = 0
        for ppath, idxs in by_parent.items():
            parent = doc
            for k in ppath:
                parent = parent[k]
            for idx in sorted(idxs, reverse=True):
                del parent[idx]
                removed += 1

        contents = doc.get("request", {}).get("contents") if isinstance(doc, dict) else None
        if isinstance(contents, list):
            before = len(contents)
            doc["request"]["contents"] = [
                m for m in contents
                if not (isinstance(m, dict) and isinstance(m.get("parts"), list) and not m["parts"])
            ]
            removed += before - len(doc["request"]["contents"])

        out = json.dumps(doc, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        if len(out) > MAX_BODY:
            extra = list(find_removable(doc))
            for path in extra:
                if len(out) <= MAX_BODY:
                    break
                parent = doc
                for k in path[:-1]:
                    parent = parent[k]
                del parent[path[-1]]
                removed += 1
                out = json.dumps(doc, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        del doc
        if len(out) > MAX_BODY:
            return body_bytes, 0, "could not shrink enough"
        return out, removed, "shrunk"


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
    """Read one HTTP/1.1 request without O(N^2) byte reallocations."""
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


def rewrite_headers(head_bytes, new_len):
    lines = head_bytes.decode("latin-1", "replace").split("\r\n")
    out = []
    seen_cl = False
    for line in lines:
        low = line.lower()
        if low.startswith("content-length:"):
            out.append(f"Content-Length: {new_len}")
            seen_cl = True
        elif low.startswith("transfer-encoding:") or low.startswith("expect:"):
            continue
        elif low.startswith("connection:"):
            out.append("Connection: close")
        else:
            out.append(line)
    if not seen_cl and len(lines) > 1:
        out.insert(1, f"Content-Length: {new_len}")
    if not any(l.lower().startswith("connection:") for l in out[1:]):
        out.append("Connection: close")
    return "\r\n".join(out).encode("latin-1")


def handle(client, client_address=None, server=None):
    upstream = None
    had_large_body = False
    try:
        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        client.settimeout(300)
        head, headers, body = read_request(client)
        if head is None:
            return
        parts = headers.split(" ") if headers else []
        method = parts[0] if len(parts) > 0 else "GET"
        path = parts[1] if len(parts) > 1 else "/"
        orig_len = len(body) if body else 0
        had_large_body = orig_len >= TRIM_THRESHOLD

        if body and orig_len > MAX_BODY:
            new_body, removed, note = shrink(body)
        else:
            new_body, removed, note = body, 0, "under limit"

        new_len = len(new_body) if new_body else 0
        if removed:
            log(f"[{time_str()}] {method} {path}: {orig_len} -> {new_len} bytes, "
                f"removed {removed} image part(s) ({note})")

        wire_head = rewrite_headers(head, new_len) + b"\r\n\r\n"
        head = None
        headers = None
        if new_body is not body:
            body = None

        upstream = socket.create_connection((UPSTREAM_HOST, UPSTREAM_PORT), timeout=300)
        upstream.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        upstream.settimeout(300)
        upstream.sendall(wire_head)
        wire_head = None
        if new_body:
            upstream.sendall(memoryview(new_body))
        # CRITICAL: release multi-MB request buffer IMMEDIATELY before slow SSE streaming!
        body = None
        new_body = None
        if had_large_body:
            maybe_trim_heap()

        resp_buf = bytearray()
        while b"\r\n\r\n" not in resp_buf:
            chunk = upstream.recv(65536)
            if not chunk:
                break
            resp_buf.extend(chunk)
        sep = resp_buf.find(b"\r\n\r\n")
        if sep != -1:
            r_head = bytes(resp_buf[:sep])
            r_rest = bytes(resp_buf[sep + 4:])
            del resp_buf
            lines = r_head.decode("latin-1", "replace").split("\r\n")
            lines = ["Connection: close" if l.lower().startswith("connection:") else l
                     for l in lines]
            if not any(l.lower().startswith("connection:") for l in lines[1:]):
                lines.append("Connection: close")
            client.sendall("\r\n".join(lines).encode("latin-1") + b"\r\n\r\n")
            if r_rest:
                client.sendall(r_rest)
        elif resp_buf:
            client.sendall(memoryview(resp_buf))
            del resp_buf

        while True:
            chunk = upstream.recv(65536)
            if not chunk:
                break
            client.sendall(chunk)
    except Exception as exc:
        log(f"[{time_str()}] error: {type(exc).__name__}: {exc}")
    finally:
        if upstream is not None:
            try:
                upstream.close()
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
    log(f"[{time_str()}] shrinker v3 listening on {LISTEN_HOST}:{LISTEN_PORT} "
        f"-> {UPSTREAM_HOST}:{UPSTREAM_PORT}, max body {MAX_BODY}")
    with Server((LISTEN_HOST, LISTEN_PORT), handle) as srv:
        srv.serve_forever()
