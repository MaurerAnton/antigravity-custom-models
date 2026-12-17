# Antigravity Gemini Request Shrinker Workaround

## Why this workaround exists

In long Antigravity sessions with many screenshots or inspected images (via `read_file`, browser captures, or user image annotations), Antigravity resends embedded base64 images inside every CloudCode / Gemini request envelope (`/v1internal:streamGenerateContent`). Once the HTTP JSON payload exceeds Google Cloud Code Assist's request-size cap (~20–32 MiB), requests start failing with transport / HTTP `400` or `413` errors until the conversation is restarted or compacted.

`tools/agy-request-shrinker.py` is a zero-dependency Python 3 loopback proxy placed directly in front of `antigravity-custom-models`:

```text
Antigravity (already configured via env.sh to talk to 127.0.0.1:24190)
   └──► agy-request-shrinker.py   (127.0.0.1:24190, strips oldest base64 images > 16 MiB)
           └──► agy-custom-models (127.0.0.1:24191, via config-24191.json + systemd drop-in)
                   └──► Google CloudCode / Gemini (and custom OpenAI/Anthropic subagents)
```

### What it does
- Passes all requests `<= 16 MiB` straight through untouched (including `/healthz`, `/ui`, admin API, and subagent traffic).
- When a JSON request body exceeds `16 MiB` (`AGY_SHRINKER_MAX_MB`, safely below Google's payload cap), it scans the JSON in document order and removes the **oldest** list elements containing large base64 blobs (`> 40,000` chars) until the payload fits under `16 MiB`.
- Keeps **all newest images**, all prose, all tool calls, and all text context intact, and prunes any message whose `parts` array became empty.
- RAM-optimized (`v3`): uses `bytearray` + `memoryview`, frees multi-MB request buffers immediately after forwarding upstream (before long SSE streaming finishes), bounds concurrent shrinks with `Semaphore(2)`, and calls `gc.collect()` + glibc `malloc_trim(0)` so RSS stays around `40–80 MiB`.

---

## Step-by-step setup on another Linux PC (systemd user services)

**Prerequisite:** `antigravity-custom-models` is already installed and working on `127.0.0.1:24190` (`agy-custom-models install`, `antigravity-custom-models.service` enabled, and Antigravity restarted once so `~/.config/antigravity-custom-models/env.sh` is active).

### 1. Install the shrinker script

From the root of this repository (or download `tools/agy-request-shrinker.py` directly):

```bash
install -Dm755 tools/agy-request-shrinker.py ~/.local/bin/agy-request-shrinker.py
```

### 2. Create a port-24191 config for `agy-custom-models`

Keep `~/.config/antigravity-custom-models/config.json` on port `24190` so `env.sh` and `agy-custom-models sync` continue pointing Antigravity to `127.0.0.1:24190`, and generate a `0600` backend config `config-24191.json` bound to port `24191`:

```bash
python3 - <<'EOF'
import json, os, pathlib

cfg_dir = pathlib.Path.home() / ".config" / "antigravity-custom-models"
src = cfg_dir / "config.json"
dst = cfg_dir / "config-24191.json"

data = json.loads(src.read_text(encoding="utf-8"))
data.setdefault("server", {})["port"] = 24191

fd = os.open(dst, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
with os.fdopen(fd, "w", encoding="utf-8") as fh:
    json.dump(data, fh, indent=2)
    fh.write("\n")
print(f"Wrote {dst} with server.port=24191 (mode 0600)")
EOF
```

### 3. Move `antigravity-custom-models.service` to port `24191` via a systemd drop-in

```bash
mkdir -p ~/.config/systemd/user/antigravity-custom-models.service.d
cat > ~/.config/systemd/user/antigravity-custom-models.service.d/port.conf <<'EOF'
[Service]
Environment=MALLOC_ARENA_MAX=2
Environment=MALLOC_MMAP_THRESHOLD_=131072
Environment=MALLOC_TRIM_THRESHOLD_=131072
OOMScoreAdjust=550
MemoryHigh=640M
MemoryMax=1280M
ExecStart=
ExecStart=%h/.local/bin/agy-custom-models serve --config %h/.config/antigravity-custom-models/config-24191.json
EOF
```

### 4. Create the `agy-request-shrinker.service` systemd user unit

```bash
cat > ~/.config/systemd/user/agy-request-shrinker.service <<'EOF'
[Unit]
Description=Antigravity request shrinker (v3 RAM-optimized, strips oldest embedded images above 16 MiB)
After=antigravity-custom-models.service

[Service]
Type=simple
Environment=MALLOC_ARENA_MAX=2
Environment=MALLOC_MMAP_THRESHOLD_=131072
Environment=MALLOC_TRIM_THRESHOLD_=131072
Environment=PYTHONUNBUFFERED=1
OOMScoreAdjust=600
MemoryHigh=384M
MemoryMax=768M
ExecStart=/usr/bin/python3 %h/.local/bin/agy-request-shrinker.py
Restart=on-failure
RestartSec=2

[Install]
WantedBy=default.target
EOF
```

### 5. Reload systemd and start both services

```bash
systemctl --user daemon-reload
systemctl --user restart antigravity-custom-models.service
systemctl --user enable --now agy-request-shrinker.service
```

No Antigravity binary patch is needed, and if Antigravity was already routed to `127.0.0.1:24190`, you usually do **not** even need to restart Antigravity (restart it once only if `env.sh` was not yet active).

---

## Verification

1. **Check both services are active:**
   ```bash
   systemctl --user status antigravity-custom-models.service agy-request-shrinker.service --no-pager
   ```

2. **Verify ports `24190` (shrinker) and `24191` (gateway) are listening on loopback only:**
   ```bash
   ss -tlnp | grep -E '24190|24191'
   ```

3. **Verify `/healthz` works end-to-end through the shrinker (`24190 -> 24191`):**
   ```bash
   curl -fsS http://127.0.0.1:24190/healthz && echo
   ```

4. **Watch the shrinker log when large requests are trimmed:**
   ```bash
   tail -f /tmp/agy_shrinker.log
   ```
   Example output during a heavy multi-image session:
   ```text
   [08:12:52] POST /v1internal:streamGenerateContent?alt=sse: 29420334 -> 16658085 bytes, removed 35 image part(s) (shrunk)
   ```

---

## Important notes & tuning

- **Editing providers/models after enabling the shrinker:**
  - Using the Antigravity Sidecar UI or browser UI at `http://127.0.0.1:24190/ui` talks through the shrinker directly to the running gateway and persists changes to `config-24191.json` automatically.
  - If you use CLI commands like `agy-custom-models add-provider ...` or `agy-custom-models subagents ...`, pass `--config ~/.config/antigravity-custom-models/config-24191.json` (or re-run step 2 to re-sync `config.json` → `config-24191.json` and restart `antigravity-custom-models.service`).
- **Tuning the size cap or log path:** Add `Environment=` lines to `agy-request-shrinker.service`:
  - `AGY_SHRINKER_MAX_MB=16` (lower to `12` if you still see upstream payload-too-large errors)
  - `AGY_SHRINKER_LISTEN_PORT=24190`
  - `AGY_SHRINKER_UPSTREAM_PORT=24191`
  - `AGY_SHRINKER_LOG=/tmp/agy_shrinker.log`
- **Only affects plain HTTP on `24190`:** `agy-request-shrinker.py` parses HTTP/1.1 bodies before forwarding. This matches Antigravity's default `env.sh` hook (`http://127.0.0.1:24190`).

---

## Clean rollback / uninstall

To remove the shrinker and put `antigravity-custom-models` directly back on port `24190`:

```bash
systemctl --user disable --now agy-request-shrinker.service
rm -f ~/.config/systemd/user/agy-request-shrinker.service
rm -f ~/.config/systemd/user/antigravity-custom-models.service.d/port.conf
rm -f ~/.local/bin/agy-request-shrinker.py
systemctl --user daemon-reload
systemctl --user restart antigravity-custom-models.service
```
