# antigravity-custom-models

[![License: AGPL v3](https://img.shields.io/badge/License-AGPL_v3-blue.svg)](LICENSE)
[![C++26](https://img.shields.io/badge/C%2B%2B-26-00599C.svg)](#build-from-source)

A lightweight, native **modern C++26** local gateway and Antigravity Sidecar plugin that adds support for **any OpenAI-compatible and Anthropic-compatible LLM API** to Google Antigravity (App 2.0, IDE, and `agy` CLI) **without modifying application binaries or `app.asar`**.

Its primary focus is **first-class subagent routing**: with a single option (**Force All Subagents to Custom Model**), every Antigravity subagent (`research`, `browser`, `self`, `swarm`, `run-workflow`, `boost`, `teamwork`, `find-skills`, `image-generator`, and custom subagents) automatically runs on your chosen custom model — **even when the parent conversation runs on a native Google CloudCode model** (such as Gemini or Claude).

---

## Features

- **Universal OpenAI & Anthropic API Compatibility**
  - **OpenAI Chat Completions** (`/v1/chat/completions`, unary & live SSE streaming, `reasoning_effort`, tool calls, multimodal vision, DeepSeek/OpenRouter/Groq/Together/Fireworks/Mistral/xAI/Qwen/Ollama/LM Studio/vLLM/llama.cpp).
  - **OpenAI Responses API** (`/v1/responses`, unary & SSE streaming, `instructions`, `reasoning.effort`, function calls).
  - **Anthropic Messages API** (`/v1/messages`, unary & SSE streaming, sliding `ephemeral` prompt-cache breakpoints, adaptive & budgeted `thinking`, official Claude vs. non-Claude unsigned thinking boundary, strict alternating-role & tool-pair sanitization, server-side in-memory `ReplayCache`).
- **Force All Subagents to Custom Model (Dual-Wire)**
  - Works on **both** the Gemini wire (`/v1beta/models/*`) **and** native CloudCode envelopes (`/v1internal:generateContent` & `/v1internal:streamGenerateContent`).
  - Combines **two complementary layers**:
    1. **Heuristic Subagent Classifier** recognizing all 10 Antigravity subagent modes while stripping parent `<user_rules>`, `<skills>`, `<subagents>`, and `<slash_commands>` blocks to avoid false positives.
    2. **Deterministic `invoke_subagent` Bridge** that relaxes the `invoke_subagent` `Model` schema enum so parent agents can request custom models directly by name, and tracks spawned child conversations with short-lived opaque markers stripped before hitting any upstream LLM.
  - Supports optional per-mode overrides (e.g., route `research` to one model and `browser` or `swarm` to another) on top of the global **Force All Subagents** default.
- **Native Model Picker & Orchestrator Integration (Zero Binary Patching)**
  - Augments `/v1internal:fetchAvailableModels`, `/v1internal:listExperiments`, and `/v1alpha:fetchConfig` so your custom models appear side-by-side with native models in Antigravity's model dropdown, Orchestrator/Executor slots, and `/swarm`.
  - Never patches `Antigravity`, `app.asar`, or `language_server`; official Antigravity updates continue working cleanly.
  - Never reads, stores, or exports Google OAuth tokens — native parent requests pass straight through with your session headers untouched.
  - Always emits valid base64 placeholder `thoughtSignature` values so switching between custom and native Gemini models mid-conversation never triggers `INVALID_THOUGHT_SIGNATURE`.
- **Single-Port Multiplexed HTTP/1.1 + Local TLS + HTTP/2 Server**
  - Binds strictly to loopback (`127.0.0.1:24190` by default).
  - Peeks the first byte on each socket to multiplex plain HTTP/1.1, TLS 1.2/1.3 (auto-generated local ECDSA P-256 CA + combined `ca-bundle.pem`), and HTTP/2 (`libnghttp2`).
- **In-App Antigravity Sidecar UI, Browser UI, CLI & Read-Only MCP Server**
  - Manage providers, models, and the **Force All Subagents** toggle inside Antigravity's Auxiliary Pane (`Custom Models`), in any browser at `http://127.0.0.1:24190/ui`, or via the `agy-custom-models` CLI.
  - The **Activity & Status** tab includes a live chat monitor: aggregate output tokens/sec, average TTFT (all chats and selected chat), images sent/min, hidden streamed reasoning, and the selected vs. actually working model/provider for each chat.
  - Includes a strictly read-only stdio MCP server (`agy-custom-models mcp`) exposing `cm_status`, `cm_models`, and `cm_subagent_routes`.

---

## Architecture

```mermaid
flowchart LR
    A["Antigravity App 2.0 / IDE / agy CLI"] -->|"Gemini wire + CloudCode/AICode"| B["agy-custom-models (C++26, 127.0.0.1:24190)"]
    B -->|"Subagent detected or Custom Model selected"| C["Subagent Bridge + Smart Router + Circuit Breaker"]
    C --> D["Protocol Translators + ReplayCache\n(OpenAI Chat / OpenAI Responses / Anthropic Messages)"]
    D -->|"HTTPS / Local HTTP"| E["OpenAI / Anthropic / OpenRouter / DeepSeek / Ollama / vLLM"]
    B -.->|"Native parent passthrough + Catalog injection"| F["Google CloudCode / AICode"]
    B --- G["Aux Pane Sidecar UI + /ui + Read-Only MCP"]
```

---

## Build from Source

### Requirements

- C++26 compiler (**GCC 14+**)
- CMake 3.25+, Ninja (or Make), `pkg-config`
- Development headers for **OpenSSL 3**, **zlib**, and **libnghttp2**

On Debian / Ubuntu:

```bash
sudo apt-get install g++-14 cmake ninja-build pkg-config libssl-dev zlib1g-dev libnghttp2-dev
```

### Build & Test

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

---

## Installation & Quick Start

### 1. Install binary, Antigravity plugin, systemd user service & fail-safe env hook

```bash
install -Dm755 build/agy-custom-models ~/.local/bin/agy-custom-models
agy-custom-models install
systemctl --user daemon-reload
systemctl --user enable --now antigravity-custom-models.service
```

Restart Antigravity App / IDE once so the fail-safe environment hook activates (`CLOUD_CODE_URL`, `GOOGLE_GEMINI_BASE_URL`, `AICODE_ENDPOINT_URL`, `SSL_CERT_FILE` are injected **only** during Antigravity environment resolution while `/healthz` responds, and are scrubbed from interactive child terminals).

### 2. Add an OpenAI-compatible or Anthropic-compatible provider

Via CLI (using an environment variable so keys stay out of shell history):

```bash
agy-custom-models add-provider \
  --id openrouter \
  --api openai-compatible \
  --base-url https://openrouter.ai/api/v1 \
  --api-key-env OPENROUTER_API_KEY \
  --model anthropic/claude-sonnet-4.5 \
  --name "Claude Sonnet 4.5 (OpenRouter)" \
  --reasoning --images --sync
```

Or add an Anthropic-compatible endpoint directly:

```bash
agy-custom-models add-provider \
  --id anthropic \
  --api anthropic-messages \
  --base-url https://api.anthropic.com/v1 \
  --api-key-env ANTHROPIC_API_KEY \
  --model claude-sonnet-4-5 \
  --reasoning --images --sync
```

Or a local Ollama / vLLM / llama.cpp server:

```bash
agy-custom-models add-provider \
  --id ollama \
  --api openai-compatible \
  --base-url http://127.0.0.1:11434/v1 \
  --model qwen3-coder \
  --sync
```

### 3. Force ALL subagents to use your custom model

```bash
agy-custom-models subagents \
  --force-all on \
  --model openrouter/anthropic/claude-sonnet-4.5 \
  --cloudcode on \
  --bridge on
```

Optional per-mode override (e.g., use a fast local model for `research` while all other subagents use your default):

```bash
agy-custom-models subagents --mode research --mode-model ollama/qwen3-coder
```

You can also toggle **Route ALL subagents to custom model** at any time from the **Custom Models** Auxiliary Pane inside Antigravity or in a browser at `http://127.0.0.1:24190/ui`.

---

## CLI Reference

| Command | Description |
| --- | --- |
| `agy-custom-models serve [--config PATH] [--host ADDR] [--port PORT]` | Run the loopback HTTP/TLS/HTTP2 gateway |
| `agy-custom-models install [--no-plugin] [--no-service]` | Install plugin, systemd user service, local CA, and shell env hook |
| `agy-custom-models uninstall` | Remove env hooks, plugin, and systemd user unit |
| `agy-custom-models sync [--remove] [--json]` | Apply or revert Antigravity App / IDE / CLI integration |
| `agy-custom-models presets [--json]` | List built-in OpenAI/Anthropic provider presets |
| `agy-custom-models add-provider ...` | Add or update a provider and model non-interactively |
| `agy-custom-models subagents ...` | Configure `forceAllSubagents`, default model, effort, and per-mode overrides |
| `agy-custom-models status [--json]` / `doctor [--json]` | Show gateway health, plugin status, and active subagent routing |
| `agy-custom-models mcp` | Run read-only stdio MCP server (`cm_status`, `cm_models`, `cm_subagent_routes`) |

---

## Request Shrinker Workaround (Large Multi-Image Gemini Requests)

In long Antigravity sessions with many embedded screenshots or images, outbound `/v1internal:streamGenerateContent` payloads can exceed Google Cloud Code Assist's request-size limit (~20–32 MiB) and fail with HTTP `400`/`413`.

This repository includes a lightweight, RAM-optimized loopback proxy ([`tools/agy-request-shrinker.py`](tools/agy-request-shrinker.py)) that sits in front of `agy-custom-models` (`127.0.0.1:24190 -> 127.0.0.1:24191`) and automatically strips only the **oldest** embedded base64 images when a request exceeds `16 MiB` while keeping recent images, text, and tool calls intact.

See the step-by-step Linux/systemd installation guide in [**`docs/REQUEST_SHRINKER.md`**](docs/REQUEST_SHRINKER.md).

---

## Security & Privacy

- **Loopback-only binding:** Non-loopback listen hosts (such as `0.0.0.0`) are rejected at both config load and save time.
- **Admin API protections:** Validates loopback `Host` (DNS rebinding defense), blocks `Sec-Fetch-Site: cross-site`, and validates loopback `Origin`.
- **SSRF & credential hygiene:** Remote upstream URLs require `https://` unless `allowInsecureLan` is explicitly enabled; cloud metadata endpoints (`169.254.169.254`, `metadata.google.internal`) are blocked; cross-host redirects strip auth headers and cannot pivot into loopback/private networks; API keys are stored locally in `0600` config files and redacted in API output.
- **No prompt logging:** Prompts and responses are never written to disk. Live monitor and reasoning data are bounded in memory only and are cleared on metrics reset or process restart.

---

## License

Licensed under the **GNU Affero General Public License v3.0 only** (`AGPL-3.0-only`). See [LICENSE](LICENSE) for the full text.
