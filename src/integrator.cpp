// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/integrator.hpp"

#include "agycm/crypto_tls.hpp"
#include "agycm/http_types.hpp"
#include "agycm/web_ui.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <sys/stat.h>

namespace agycm {

namespace {

constexpr std::string_view kHookBegin = "# >>> antigravity-custom-models (Antigravity integration) >>>";
constexpr std::string_view kHookEnd = "# <<< antigravity-custom-models <<<";

std::filesystem::path user_home_dir() {
    if (const char* h = std::getenv("HOME"); h && *h) return std::filesystem::path(h);
    return "/tmp";
}

std::string read_file_str(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

std::expected<bool, std::string> write_if_changed(const std::filesystem::path& p, std::string_view content, mode_t mode) {
    std::error_code ec;
    if (std::filesystem::exists(p, ec) && read_file_str(p) == content) {
        return false;
    }
    std::filesystem::create_directories(p.parent_path(), ec);
    auto tmp = p;
    tmp += ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return std::unexpected("failed to open temp file: " + tmp.string());
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!ofs) return std::unexpected("failed to write file: " + tmp.string());
    }
    ::chmod(tmp.c_str(), mode);
    std::filesystem::rename(tmp, p, ec);
    if (ec) return std::unexpected("failed to rename " + p.string() + ": " + ec.message());
    ::chmod(p.c_str(), mode);
    return true;
}

std::expected<bool, std::string> upsert_marker_block(const std::filesystem::path& rc_path, std::string_view block) {
    std::error_code ec;
    std::string cur = std::filesystem::exists(rc_path, ec) ? read_file_str(rc_path) : "";
    std::string next;
    auto bpos = cur.find(kHookBegin);
    auto epos = (bpos != std::string::npos) ? cur.find(kHookEnd, bpos) : std::string::npos;
    if (bpos != std::string::npos && epos != std::string::npos) {
        std::size_t after_end = epos + kHookEnd.size();
        if (after_end < cur.size() && cur[after_end] == '\n') ++after_end;
        next = cur.substr(0, bpos) + std::string(block) + cur.substr(after_end);
    } else {
        next = cur;
        if (!next.empty() && next.back() != '\n') next.push_back('\n');
        next += block;
    }
    return write_if_changed(rc_path, next, 0644);
}

bool remove_marker_block(const std::filesystem::path& rc_path) {
    std::error_code ec;
    if (!std::filesystem::exists(rc_path, ec)) return false;
    std::string cur = read_file_str(rc_path);
    auto bpos = cur.find(kHookBegin);
    auto epos = (bpos != std::string::npos) ? cur.find(kHookEnd, bpos) : std::string::npos;
    if (bpos == std::string::npos || epos == std::string::npos) return false;
    std::size_t after_end = epos + kHookEnd.size();
    if (after_end < cur.size() && cur[after_end] == '\n') ++after_end;
    std::string next = cur.substr(0, bpos) + cur.substr(after_end);
    auto r = write_if_changed(rc_path, next, 0644);
    return r && *r;
}

std::vector<std::filesystem::path> detect_shell_rc_files() {
    auto home = user_home_dir();
    std::string shell_env = std::getenv("SHELL") ? std::getenv("SHELL") : "";
    std::string shell = std::filesystem::path(shell_env).filename().string();
    std::vector<std::filesystem::path> targets;
    std::error_code ec;

    if (shell == "zsh") {
        std::filesystem::path zdot = std::getenv("ZDOTDIR") ? std::filesystem::path(std::getenv("ZDOTDIR")) : home;
        targets.push_back(zdot / ".zlogin");
        targets.push_back(zdot / ".zshrc");
    } else {
        std::filesystem::path login_rc = home / ".profile";
        for (const char* cand : {".bash_profile", ".bash_login", ".profile"}) {
            if (std::filesystem::exists(home / cand, ec)) {
                login_rc = home / cand;
                break;
            }
        }
        targets.push_back(login_rc);
        if (std::filesystem::exists(home / ".bashrc", ec)) {
            targets.push_back(home / ".bashrc");
        }
    }
    return targets;
}

// Probes installed `agy --version` to choose customModels JSON shape:
//  agy >= 1.5.30 uses a label-keyed object; older builds use an array.
bool probe_agy_uses_map_shape() {
    std::string out;
    FILE* pipe = ::popen("agy --version 2>/dev/null", "r");
    if (!pipe) return false;
    char buf[128];
    while (std::fgets(buf, sizeof(buf), pipe)) out += buf;
    ::pclose(pipe);

    // Parse first X.Y.Z token
    int major = 0, minor = 0, patch = 0;
    if (std::sscanf(out.c_str(), "%*[^0-9]%d.%d.%d", &major, &minor, &patch) == 3 ||
        std::sscanf(out.c_str(), "%d.%d.%d", &major, &minor, &patch) == 3) {
        return major > 1 || (major == 1 && (minor > 5 || (minor == 5 && patch >= 30)));
    }
    return false;
}

void ensure_one_time_backup(const std::filesystem::path& p) {
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) return;
    auto bak = p;
    bak += ".agy-cm.bak";
    if (!std::filesystem::exists(bak, ec)) {
        std::filesystem::copy_file(p, bak, ec);
        ::chmod(bak.c_str(), 0600);
    }
}

std::expected<bool, std::string> sync_agy_cli_settings(
    const std::filesystem::path& settings_path, const Config& cfg, bool remove) {
    std::error_code ec;
    bool exists = std::filesystem::exists(settings_path, ec);
    if (remove && !exists) return false;

    JsonValue doc = JsonValue::object();
    if (exists) {
        auto parsed = parse_jsonc(read_file_str(settings_path));
        if (!parsed || !parsed->is_object()) {
            return std::unexpected("unparseable settings.json left untouched: " + settings_path.string());
        }
        doc = std::move(*parsed);
        ensure_one_time_backup(settings_path);
    }

    std::string base = cfg.endpoint_base();
    std::string owned_prefix = "gemini-api://" + base + "/models/";
    bool use_map = probe_agy_uses_map_shape();

    // Preserve any user-owned entries whose modelName does not point to our gateway
    std::vector<std::pair<std::string, std::string>> kept;
    if (const auto* cmc = doc.find("customModelsConfig"); cmc && cmc->is_object()) {
        if (const auto* cm = cmc->find("customModels"); cm) {
            if (cm->is_array()) {
                for (const auto& item : cm->as_array()) {
                    if (!item.is_object()) continue;
                    std::string mn = item.find("modelName") ? item.find("modelName")->as_string() : "";
                    std::string lbl = item.find("label") ? item.find("label")->as_string() : "";
                    if (!mn.starts_with(owned_prefix)) kept.emplace_back(lbl, mn);
                }
            } else if (cm->is_object()) {
                for (const auto& [k, item] : cm->as_object()) {
                    std::string mn = item.is_object() && item.find("modelName") ? item.find("modelName")->as_string() : "";
                    std::string lbl = item.is_object() && item.find("label") ? item.find("label")->as_string() : k;
                    if (!mn.starts_with(owned_prefix)) kept.emplace_back(lbl, mn);
                }
            }
        }
    }

    if (!remove) {
        for (const auto& p : cfg.providers) {
            if (!p.enabled) continue;
            for (const auto& m : p.models) {
                if (!m.enabled || m.hidden) continue;
                std::string label = m.name.empty() ? (p.id + "/" + m.id) : m.name;
                std::string mname = owned_prefix + p.id + "/" + m.id;
                kept.emplace_back(std::move(label), std::move(mname));
            }
        }
    }

    if (use_map) {
        JsonValue map_val = JsonValue::object();
        for (const auto& [lbl, mn] : kept) {
            map_val.set(lbl, JsonValue::object({{"modelName", mn}, {"label", lbl}}));
        }
        doc["customModelsConfig"].set("customModels", std::move(map_val));
    } else {
        JsonArray arr_val;
        for (const auto& [lbl, mn] : kept) {
            arr_val.push_back(JsonValue::object({{"modelName", mn}, {"label", lbl}}));
        }
        doc["customModelsConfig"].set("customModels", std::move(arr_val));
    }

    return write_if_changed(settings_path, doc.dump(2) + "\n", 0600);
}

std::expected<bool, std::string> sync_ide_settings(
    const std::filesystem::path& ide_path, const Config& cfg, bool remove) {
    std::error_code ec;
    if (!std::filesystem::exists(ide_path, ec)) return false;

    auto parsed = parse_jsonc(read_file_str(ide_path));
    if (!parsed || !parsed->is_object()) {
        return std::unexpected("unparseable IDE settings.json left untouched: " + ide_path.string());
    }
    ensure_one_time_backup(ide_path);
    JsonValue doc = std::move(*parsed);
    std::string base = cfg.endpoint_base();

    if (remove) {
        if (const auto* cc = doc.find("jetski.cloudCodeUrl"); cc && cc->as_string_view() == base) {
            doc.erase("jetski.cloudCodeUrl");
        }
        if (auto* env = doc.find("codeiumDev.languageServerEnv"); env && env->is_object()) {
            if (const auto* g = env->find("GOOGLE_GEMINI_BASE_URL"); g && g->as_string_view() == base) {
                env->erase("GOOGLE_GEMINI_BASE_URL");
            }
            if (const auto* k = env->find("GEMINI_API_KEY"); k && k->as_string_view() == kLocalApiKeySentinel) {
                env->erase("GEMINI_API_KEY");
            }
            if (env->empty()) doc.erase("codeiumDev.languageServerEnv");
        }
    } else {
        doc.set("jetski.cloudCodeUrl", base);
        auto& env = doc["codeiumDev.languageServerEnv"];
        if (!env.is_object()) env = JsonValue::object();
        // Never overwrite a real user-supplied GEMINI_API_KEY
        if (!env.contains("GEMINI_API_KEY") || env["GEMINI_API_KEY"].as_string_view().empty() ||
            env["GEMINI_API_KEY"].as_string_view() == kLocalApiKeySentinel) {
            env.set("GEMINI_API_KEY", std::string(kLocalApiKeySentinel));
        }
        if (!env.contains("GOOGLE_GEMINI_BASE_URL") || env["GOOGLE_GEMINI_BASE_URL"].as_string_view().empty() ||
            env["GOOGLE_GEMINI_BASE_URL"].as_string_view().starts_with("http://127.0.0.1:")) {
            env.set("GOOGLE_GEMINI_BASE_URL", base);
        }
    }
    return write_if_changed(ide_path, doc.dump(2) + "\n", 0600);
}

std::string render_env_hook_script(const Config& cfg, std::string_view ca_bundle_path) {
    std::string base = cfg.endpoint_base();
    std::string ssl_export;
    std::string ssl_scrub;
    if (!ca_bundle_path.empty()) {
        ssl_export = std::format(R"(
    if [ -n "${{SSL_CERT_FILE:-}}" ] && [ "${{SSL_CERT_FILE:-}}" != "{0}" ]; then
      export AGYCM_ORIG_SSL_CERT_FILE="$SSL_CERT_FILE"
    fi
    export SSL_CERT_FILE="{0}"
    _agycm_vars="${{_agycm_vars}},SSL_CERT_FILE")", ca_bundle_path);
        ssl_scrub = std::format(R"(
  if [ -n "${{AGYCM_ORIG_SSL_CERT_FILE:-}}" ]; then
    export SSL_CERT_FILE="$AGYCM_ORIG_SSL_CERT_FILE"
  elif [ "${{SSL_CERT_FILE:-}}" = "{0}" ]; then
    unset SSL_CERT_FILE
  fi
  unset AGYCM_ORIG_SSL_CERT_FILE)", ca_bundle_path);
    }

    std::string ide_pattern = "*\"Antigravity IDE\"*";
    if (cfg.antigravity.vscode_extension) {
        ide_pattern += "|*\"/Code/CachedData/\"*|*\"/Code - Insiders/CachedData/\"*";
    }

    return std::format(R"(# Generated by antigravity-custom-models — fail-safe Antigravity env hook
_agycm_resolving=""
if [ "${{ANTIGRAVITY_RESOLVING_ENVIRONMENT:-}}" = "1" ]; then
  _agycm_resolving="1"
elif [ "${{VSCODE_RESOLVING_ENVIRONMENT:-}}" = "1" ]; then
  case "${{VSCODE_CODE_CACHE_PATH:-}}|${{VSCODE_NLS_CONFIG:-}}" in
    {0}) _agycm_resolving="1" ;;
  esac
fi
if [ "$_agycm_resolving" = "1" ] && [ "${{AGYCM_HOOK_ACTIVE:-}}" != "1" ]; then
  if command -v curl >/dev/null 2>&1 && curl -fsS --max-time 1 "{1}/healthz" >/dev/null 2>&1; then
    _agycm_prefix="AGYCM_ORIG_"
    [ -n "${{CLOUD_CODE_URL:-}}" ] && export AGYCM_ORIG_CLOUD_CODE_URL="$CLOUD_CODE_URL"
    [ -n "${{GOOGLE_GEMINI_BASE_URL:-}}" ] && export AGYCM_ORIG_GOOGLE_GEMINI_BASE_URL="$GOOGLE_GEMINI_BASE_URL"
    [ -n "${{AICODE_ENDPOINT_URL:-}}" ] && export AGYCM_ORIG_AICODE_ENDPOINT_URL="$AICODE_ENDPOINT_URL"
    _agycm_vars="CLOUD_CODE_URL,GOOGLE_GEMINI_BASE_URL,AICODE_ENDPOINT_URL"
    if [ -z "${{GEMINI_API_KEY:-}}" ] || [ "${{GEMINI_API_KEY:-}}" = "{2}" ]; then
      export GEMINI_API_KEY="{2}"
      _agycm_vars="${{_agycm_vars}},GEMINI_API_KEY"
    fi{3}
    export CLOUD_CODE_URL="{1}"
    export GOOGLE_GEMINI_BASE_URL="{1}"
    export AICODE_ENDPOINT_URL="{1}"
    export AGYCM_HOOK_ACTIVE="1"
    export JETSKI_MCP_ENV_RESTORE_PREFIX="$_agycm_prefix"
    export JETSKI_MCP_ENV_RESTORE_VARS="$_agycm_vars"
  fi
elif [ "$_agycm_resolving" != "1" ] && [ "${{AGYCM_HOOK_ACTIVE:-}}" = "1" ]; then
  if [ -n "${{AGYCM_ORIG_CLOUD_CODE_URL:-}}" ]; then
    export CLOUD_CODE_URL="$AGYCM_ORIG_CLOUD_CODE_URL"
  else
    unset CLOUD_CODE_URL
  fi
  if [ -n "${{AGYCM_ORIG_GOOGLE_GEMINI_BASE_URL:-}}" ]; then
    export GOOGLE_GEMINI_BASE_URL="$AGYCM_ORIG_GOOGLE_GEMINI_BASE_URL"
  else
    unset GOOGLE_GEMINI_BASE_URL
  fi
  if [ -n "${{AGYCM_ORIG_AICODE_ENDPOINT_URL:-}}" ]; then
    export AICODE_ENDPOINT_URL="$AGYCM_ORIG_AICODE_ENDPOINT_URL"
  else
    unset AICODE_ENDPOINT_URL
  fi
  if [ "${{GEMINI_API_KEY:-}}" = "{2}" ]; then
    unset GEMINI_API_KEY
  fi{4}
  unset AGYCM_HOOK_ACTIVE AGYCM_ORIG_CLOUD_CODE_URL AGYCM_ORIG_GOOGLE_GEMINI_BASE_URL AGYCM_ORIG_AICODE_ENDPOINT_URL JETSKI_MCP_ENV_RESTORE_PREFIX JETSKI_MCP_ENV_RESTORE_VARS
fi
unset _agycm_resolving
)", ide_pattern, base, kLocalApiKeySentinel, ssl_export, ssl_scrub);
}

constexpr std::string_view kPluginLogoSvg = R"SVG(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128">
  <rect x="12" y="12" width="104" height="104" rx="24" fill="#182032" stroke="#5b8cff" stroke-width="6"/>
  <circle cx="44" cy="46" r="11" fill="#5b8cff"/>
  <circle cx="84" cy="46" r="11" fill="#38c172"/>
  <circle cx="64" cy="84" r="12" fill="#f59e0b"/>
  <path d="M52 53 L60 73 M76 53 L68 73 M55 46 L73 46" stroke="#e6eaf2" stroke-width="4.5" stroke-linecap="round"/>
</svg>
)SVG";

constexpr std::string_view kSidecarMainMjs = R"JS(// SPDX-License-Identifier: AGPL-3.0-only
import { readFileSync, statSync } from 'node:fs';
import { SidecarApp, Response } from 'sidecar_sdk';

const GATEWAY = (process.env.AGYCM_URL || 'http://127.0.0.1:24190').replace(/\/+$/, '');

async function proxyGateway(path, opts = {}, timeoutMs = 20000) {
  try {
    const res = await fetch(`${GATEWAY}${path}`, {
      ...opts,
      headers: { 'Content-Type': 'application/json', ...(opts.headers || {}) },
      signal: AbortSignal.timeout(timeoutMs),
    });
    const text = await res.text();
    let data;
    try { data = JSON.parse(text); } catch { data = { raw: text }; }
    return new Response(JSON.stringify(data), {
      status: res.status,
      contentType: 'application/json; charset=utf-8',
    });
  } catch (err) {
    return new Response(JSON.stringify({ offline: true, error: String(err?.message || err) }), {
      status: 503,
      contentType: 'application/json; charset=utf-8',
    });
  }
}

const HTML_PATH = new URL('./ui.html', import.meta.url);
let cache = { mtimeMs: -1, html: null };
function loadHtml() {
  const m = statSync(HTML_PATH).mtimeMs;
  if (cache.html === null || m !== cache.mtimeMs) {
    cache = { mtimeMs: m, html: readFileSync(HTML_PATH, 'utf8') };
  }
  return cache.html;
}

const app = new SidecarApp();
app.page('/', () => new Response(loadHtml(), {
  contentType: 'text/html; charset=utf-8',
  headers: { 'Cache-Control': 'no-store' },
}));

function register(route, handler, method = 'GET') {
  app.api(`/api${route}`, handler, method);
  app.api(`/api/v1${route}`, handler, method);
}

register('/overview', () => proxyGateway('/api/v1/overview'), 'GET');
register('/monitor', (data) => {
  const chat = data && typeof data.chat === 'string' ? data.chat : '';
  return proxyGateway('/api/v1/monitor' + (chat ? '?chat=' + encodeURIComponent(chat) : ''), {}, 5000);
}, 'GET');
register('/koi-pricing', async (data) => {
  const modelId = data && typeof data.model === 'string' ? data.model : '';
  try {
    const res = await fetch('http://127.0.0.1:24193/koi/v1/models', { headers: { 'Accept': 'application/json' } });
    const body = await res.json().catch(() => ({}));
    const list = Array.isArray(body?.data) ? body.data : (Array.isArray(body) ? body : []);
    const m = list.find(x => x && (x.id === modelId || (modelId && String(x.id||'').endsWith(modelId)) || (modelId && modelId.endsWith(String(x.id||''))))) || (modelId ? null : list[0]);
    const p = m?.koi?.pricing || null;
    return { ok: true, model: modelId, matchedModel: m?.id || null, pricing: p, currency: 'USD', source: 'koi-local' };
  } catch (e) {
    return { ok: false, error: String(e?.message || e) };
  }
}, 'GET');
register('/presets', () => proxyGateway('/api/v1/presets'), 'GET');
register('/config', () => proxyGateway('/api/v1/config'), 'GET');
register('/config', (data) => proxyGateway('/api/v1/config?sync=1', { method: 'PUT', body: JSON.stringify(data || {}) }), 'PUT');
register('/providers/test', (data) => proxyGateway('/api/v1/providers/test', { method: 'POST', body: JSON.stringify(data || {}) }, 45000), 'POST');
register('/providers/models', (data) => proxyGateway('/api/v1/providers/models', { method: 'POST', body: JSON.stringify(data || {}) }, 45000), 'POST');
register('/antigravity/sync', (data) => proxyGateway('/api/v1/antigravity/sync', { method: 'POST', body: JSON.stringify(data || {}) }), 'POST');
register('/metrics/reset', () => proxyGateway('/api/v1/metrics/reset', { method: 'POST', body: '{}' }), 'POST');
register('/breaker/reset', () => proxyGateway('/api/v1/breaker/reset', { method: 'POST', body: '{}' }), 'POST');
register('/failover/reset', () => proxyGateway('/api/v1/failover/reset', { method: 'POST', body: '{}' }), 'POST');
app.run();
)JS";

constexpr std::string_view kPluginSkillMd = R"MD(---
name: custom-models
description: Manage custom OpenAI/Anthropic-compatible models and subagent routing in Google Antigravity via antigravity-custom-models.
---

# Antigravity Custom Models Control

Use this skill when the user wants to inspect or configure OpenAI-compatible or Anthropic-compatible models, or toggle routing of all subagents to a custom model.

## Read-only MCP Tools

- `cm_status` — Live gateway health, endpoint, request totals, and whether `forceAllSubagents` is enabled.
- `cm_models` — List configured providers and enabled custom models.
- `cm_subagent_routes` — Inspect `forceAllSubagents`, `defaultModel`, CloudCode interception state, and per-mode overrides.

## CLI Quick Reference

```bash
agy-custom-models subagents --force-all on --model openrouter/anthropic/claude-sonnet-4.5
agy-custom-models subagents --mode research --mode-model deepseek/deepseek-chat
agy-custom-models add-provider --id openrouter --api openai-compatible --base-url https://openrouter.ai/api/v1 --api-key-env OPENROUTER_API_KEY --model anthropic/claude-sonnet-4.5 --sync
agy-custom-models doctor --json
```

The interactive control panel is available inside the Antigravity Auxiliary Pane (`Custom Models`) and at `http://127.0.0.1:24190/ui`.
)MD";

}  // namespace

std::filesystem::path default_plugin_install_dir() {
    return user_home_dir() / ".gemini" / "config" / "plugins" / std::string(kAppName);
}

std::filesystem::path default_systemd_unit_path() {
    return user_home_dir() / ".config" / "systemd" / "user" / (std::string(kAppName) + ".service");
}

std::expected<SyncReport, std::string> apply_antigravity_sync(
    const Config& cfg, const std::filesystem::path& config_dir) {
    SyncReport rep;

    auto certs = ensure_local_certs(config_dir / "certs");
    if (!certs) return std::unexpected("failed to ensure local TLS certificates: " + certs.error());
    rep.ca_bundle_path = certs->ca_bundle.string();

    auto env_path = config_dir / "env.sh";
    rep.env_script_path = env_path.string();
    auto env_changed = write_if_changed(env_path, render_env_hook_script(cfg, rep.ca_bundle_path), 0600);
    if (!env_changed) return std::unexpected(env_changed.error());
    if (*env_changed) rep.settings_changed = true;

    std::string rc_block = std::format("{}\n[ -f \"{}\" ] && . \"{}\"\n{}\n",
                                       kHookBegin, env_path.string(), env_path.string(), kHookEnd);
    for (const auto& rc : detect_shell_rc_files()) {
        auto r = upsert_marker_block(rc, rc_block);
        if (r) {
            rep.desktop_hook_installed = true;
            rep.rc_files_updated.push_back(rc.string());
            if (*r) rep.settings_changed = true;
        } else {
            rep.notes.push_back("warning: could not update " + rc.string() + ": " + r.error());
        }
    }

    // Sync agy CLI settings.json if dir exists or explicit path given
    std::filesystem::path cli_path = !cfg.antigravity.settings_path.empty()
                                         ? std::filesystem::path(cfg.antigravity.settings_path)
                                         : (user_home_dir() / ".gemini" / "antigravity-cli" / "settings.json");
    rep.cli_settings_path = cli_path.string();
    std::error_code ec;
    if (std::filesystem::exists(cli_path.parent_path(), ec) || !cfg.antigravity.settings_path.empty()) {
        auto r = sync_agy_cli_settings(cli_path, cfg, false);
        if (r) {
            rep.cli_settings_synced = true;
            if (*r) rep.settings_changed = true;
        } else {
            rep.notes.push_back(r.error());
        }
    }

    // Sync hub settings.json (~/.gemini/antigravity/settings.json) if it already exists
    std::filesystem::path hub_path = !cfg.antigravity.hub_settings_path.empty()
                                         ? std::filesystem::path(cfg.antigravity.hub_settings_path)
                                         : (user_home_dir() / ".gemini" / "antigravity" / "settings.json");
    if (std::filesystem::exists(hub_path, ec)) {
        if (auto r = sync_agy_cli_settings(hub_path, cfg, false); r && *r) {
            rep.settings_changed = true;
        }
    }

    // Sync Antigravity IDE settings.json if present
    std::filesystem::path ide_path = !cfg.antigravity.ide_settings_path.empty()
                                         ? std::filesystem::path(cfg.antigravity.ide_settings_path)
                                         : (user_home_dir() / ".config" / "Antigravity IDE" / "User" / "settings.json");
    rep.ide_settings_path = ide_path.string();
    if (std::filesystem::exists(ide_path, ec)) {
        auto r = sync_ide_settings(ide_path, cfg, false);
        if (r) {
            rep.ide_settings_synced = true;
            if (*r) rep.settings_changed = true;
        } else {
            rep.notes.push_back(r.error());
        }
    }

    rep.plugin_dir = default_plugin_install_dir().string();
    rep.plugin_installed = std::filesystem::exists(default_plugin_install_dir() / "plugin.json", ec);
    return rep;
}

std::expected<SyncReport, std::string> remove_antigravity_sync(
    const Config& cfg, const std::filesystem::path& config_dir) {
    SyncReport rep;
    std::error_code ec;
    auto env_path = config_dir / "env.sh";
    std::filesystem::remove(env_path, ec);

    auto home = user_home_dir();
    for (const auto& name : {".profile", ".bash_profile", ".bash_login", ".bashrc", ".zlogin", ".zshrc"}) {
        if (remove_marker_block(home / name)) {
            rep.rc_files_updated.push_back((home / name).string());
            rep.settings_changed = true;
        }
    }

    std::filesystem::path cli_path = !cfg.antigravity.settings_path.empty()
                                         ? std::filesystem::path(cfg.antigravity.settings_path)
                                         : (home / ".gemini" / "antigravity-cli" / "settings.json");
    if (auto r = sync_agy_cli_settings(cli_path, cfg, true); r && *r) rep.settings_changed = true;

    std::filesystem::path hub_path = !cfg.antigravity.hub_settings_path.empty()
                                         ? std::filesystem::path(cfg.antigravity.hub_settings_path)
                                         : (home / ".gemini" / "antigravity" / "settings.json");
    if (auto r = sync_agy_cli_settings(hub_path, cfg, true); r && *r) rep.settings_changed = true;

    std::filesystem::path ide_path = !cfg.antigravity.ide_settings_path.empty()
                                         ? std::filesystem::path(cfg.antigravity.ide_settings_path)
                                         : (home / ".config" / "Antigravity IDE" / "User" / "settings.json");
    if (auto r = sync_ide_settings(ide_path, cfg, true); r && *r) rep.settings_changed = true;

    return rep;
}

std::expected<std::filesystem::path, std::string> install_antigravity_plugin(
    const Config& cfg,
    const std::filesystem::path& binary_path,
    const std::filesystem::path& plugin_dir) {

    JsonValue plugin_json = JsonValue::object({
        {"name", std::string(kAppName)},
        {"displayName", "Custom Models"},
        {"version", std::string(kAppVersion)},
        {"description", "C++26 OpenAI/Anthropic-compatible custom model gateway and subagent router for Google Antigravity."},
        {"logo", "assets/logo.svg"},
        {"suggestedPrompts", JsonValue::array({
            "Show active custom models and subagent routing status",
            "Route all Antigravity subagents to a custom OpenAI/Anthropic model",
            "Check antigravity-custom-models gateway health and recent traffic",
        })},
    });

    JsonValue mcp_json = JsonValue::object({
        {"mcpServers", JsonValue::object({
            {"antigravity-custom-models", JsonValue::object({
                {"command", binary_path.string()},
                {"args", JsonValue::array({"mcp"})},
            })},
        })},
    });

    JsonValue sidecar_json = JsonValue::object({
        {"command", "node"},
        {"args", JsonValue::array({"main.mjs"})},
        {"env", JsonValue::object({{"AGYCM_URL", cfg.endpoint_base()}})},
        {"restart_policy", "always"},
        {"display_name", "Custom Models"},
        {"description", "Configure OpenAI/Anthropic-compatible models and force all subagents to a custom model."},
        {"has_web_ui", true},
        {"agent_permissions", JsonValue::object({{"allows_user_interactions", false}})},
        {"ui_config", JsonValue::object({
            {"display_name", "Custom Models"},
            {"views", JsonValue::array({
                JsonValue::object({
                    {"path", "/"},
                    {"entrypoint", "SIDECAR_UI_ENTRYPOINT_AUX_PANE"},
                    {"title", "Custom Models"},
                }),
            })},
        })},
    });

    if (auto r = write_if_changed(plugin_dir / "plugin.json", plugin_json.dump(2) + "\n", 0644); !r)
        return std::unexpected(r.error());
    if (auto r = write_if_changed(plugin_dir / "mcp_config.json", mcp_json.dump(2) + "\n", 0644); !r)
        return std::unexpected(r.error());
    if (auto r = write_if_changed(plugin_dir / "assets" / "logo.svg", kPluginLogoSvg, 0644); !r)
        return std::unexpected(r.error());
    if (auto r = write_if_changed(plugin_dir / "skills" / "custom-models" / "SKILL.md", kPluginSkillMd, 0644); !r)
        return std::unexpected(r.error());
    if (auto r = write_if_changed(plugin_dir / "sidecars" / "custom_models" / "sidecar.json", sidecar_json.dump(2) + "\n", 0644); !r)
        return std::unexpected(r.error());
    if (auto r = write_if_changed(plugin_dir / "sidecars" / "custom_models" / "main.mjs", kSidecarMainMjs, 0644); !r)
        return std::unexpected(r.error());
    if (auto r = write_if_changed(plugin_dir / "sidecars" / "custom_models" / "ui.html", kWebUiHtml, 0644); !r)
        return std::unexpected(r.error());

    return plugin_dir;
}

std::expected<std::filesystem::path, std::string> write_systemd_user_service(
    const std::filesystem::path& binary_path,
    const std::filesystem::path& config_path) {
    auto unit_path = default_systemd_unit_path();
    std::string unit = std::format(R"([Unit]
Description=Antigravity Custom Models Gateway (C++26 OpenAI/Anthropic BYOM & Subagent Router)
After=network.target

[Service]
Type=simple
ExecStart={} serve --config {}
Restart=on-failure
RestartSec=2

[Install]
WantedBy=default.target
)", binary_path.string(), config_path.string());

    if (auto r = write_if_changed(unit_path, unit, 0644); !r) {
        return std::unexpected(r.error());
    }
    return unit_path;
}

JsonValue sync_report_to_json(const SyncReport& rep) {
    JsonArray rcs;
    for (const auto& s : rep.rc_files_updated) rcs.emplace_back(s);
    JsonArray notes;
    for (const auto& s : rep.notes) notes.emplace_back(s);
    return JsonValue::object({
        {"desktopHookInstalled", rep.desktop_hook_installed},
        {"envScriptPath", rep.env_script_path},
        {"rcFilesUpdated", std::move(rcs)},
        {"caBundlePath", rep.ca_bundle_path},
        {"cliSettingsSynced", rep.cli_settings_synced},
        {"cliSettingsPath", rep.cli_settings_path},
        {"ideSettingsSynced", rep.ide_settings_synced},
        {"ideSettingsPath", rep.ide_settings_path},
        {"pluginInstalled", rep.plugin_installed},
        {"pluginDir", rep.plugin_dir},
        {"settingsChanged", rep.settings_changed},
        {"notes", std::move(notes)},
    });
}

}  // namespace agycm
