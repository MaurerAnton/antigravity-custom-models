// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/config.hpp"

#include "agycm/http_client.hpp"
#include "agycm/http_types.hpp"

#include <cstdlib>
#include <fstream>
#include <sys/stat.h>

namespace agycm {

std::string_view dialect_to_string(ApiDialect d) noexcept {
    switch (d) {
        case ApiDialect::OpenAIChat: return "openai-compatible";
        case ApiDialect::OpenAIResponses: return "openai-responses";
        case ApiDialect::AnthropicMessages: return "anthropic-messages";
    }
    return "openai-compatible";
}

ApiDialect dialect_from_string(std::string_view s) noexcept {
    std::string low = to_lower_ascii(trim_ascii(s));
    if (low == "anthropic" || low == "anthropic-messages" || low == "claude") {
        return ApiDialect::AnthropicMessages;
    }
    if (low == "openai-responses" || low == "responses") {
        return ApiDialect::OpenAIResponses;
    }
    return ApiDialect::OpenAIChat;
}

bool ModelConfig::supports_media(std::string_view kind) const noexcept {
    if (iequals_ascii(kind, "image")) return supports_images;
    if (iequals_ascii(kind, "video")) return supports_video;
    return false;
}

bool ModelConfig::allows_role(std::string_view role) const noexcept {
    if (roles.empty()) return true;
    for (const auto& r : roles) {
        if (iequals_ascii(r, role)) return true;
    }
    return false;
}

std::string ProviderConfig::resolved_api_key() const {
    if (!api_key_env.empty()) {
        if (const char* v = std::getenv(api_key_env.c_str()); v && *v) {
            return std::string(v);
        }
    }
    return api_key;
}

bool ProviderConfig::is_official_anthropic() const {
    auto u = parse_url(base_url);
    return u && iequals_ascii(u->host, "api.anthropic.com");
}

bool ProviderConfig::is_official_openai() const {
    auto u = parse_url(base_url);
    return u && iequals_ascii(u->host, "api.openai.com");
}

bool ProviderConfig::is_deepseek() const {
    if (auto u = parse_url(base_url); u) {
        std::string h = to_lower_ascii(u->host);
        if (h == "api.deepseek.com" || h.ends_with(".deepseek.com") ||
            h == "api.koicompute.co" || h.ends_with(".koicompute.co")) return true;
    }
    std::string pid = to_lower_ascii(id);
    return pid == "deepseek" || pid.starts_with("deepseek-") || pid.starts_with("deepseek_") ||
           pid == "koicompute" || pid.starts_with("koicompute-") || pid.starts_with("koicompute_");
}

bool ProviderConfig::is_refuseless() const {
    if (auto u = parse_url(base_url); u) {
        std::string h = to_lower_ascii(u->host);
        if (h == "api.refuseless.com" || h == "refuseless.com" || h.ends_with(".refuseless.com")) return true;
    }
    std::string pid = to_lower_ascii(id);
    return pid == "refuseless" || pid.starts_with("refuseless-") || pid.starts_with("refuseless_");
}

bool ProviderConfig::is_koicompute() const {
    if (auto u = parse_url(base_url); u) {
        std::string h = to_lower_ascii(u->host);
        if (h == "api.koicompute.co" || h == "koicompute.co" || h.ends_with(".koicompute.co")) return true;
    }
    std::string pid = to_lower_ascii(id);
    return pid == "koicompute" || pid == "koi" ||
           pid.starts_with("koicompute-") || pid.starts_with("koicompute_") ||
           pid.starts_with("koi-") || pid.starts_with("koi_");
}

std::string Config::endpoint_base() const {
    std::string h = trim_ascii(server.host);
    if (h.empty()) h = std::string(kDefaultListenHost);
    if (h.find(':') != std::string::npos && !h.starts_with("[")) {
        h = "[" + h + "]";
    }
    std::uint16_t p = server.port == 0 ? kDefaultListenPort : server.port;
    return "http://" + h + ":" + std::to_string(p);
}

std::vector<ProviderPreset> builtin_presets() {
    return {
        {"openai", "OpenAI (Chat Completions)", ApiDialect::OpenAIChat, "https://api.openai.com/v1", "OPENAI_API_KEY", "gpt-5", true, 400000, 128000, 16384, true, true, false, {"low", "medium", "high"}},
        {"openai-responses", "OpenAI (Responses API)", ApiDialect::OpenAIResponses, "https://api.openai.com/v1", "OPENAI_API_KEY", "gpt-5", true, 400000, 128000, 16384, true, true, false, {"low", "medium", "high"}},
        {"anthropic", "Anthropic (Messages API)", ApiDialect::AnthropicMessages, "https://api.anthropic.com/v1", "ANTHROPIC_API_KEY", "claude-sonnet-4-5", true, 200000, 64000, 16384, true, true, false, {"low", "medium", "high"}},
        {"openrouter", "OpenRouter", ApiDialect::OpenAIChat, "https://openrouter.ai/api/v1", "OPENROUTER_API_KEY", "anthropic/claude-sonnet-4.5", true, 200000, 64000, 16384, true, true, false, {"low", "medium", "high"}},
        {"deepseek", "DeepSeek (OpenAI-compatible)", ApiDialect::OpenAIChat, "https://api.deepseek.com", "DEEPSEEK_API_KEY", "deepseek-flash", true, 1000000, 393216, 65536, true, true, true, {"low", "high", "max"}},
        {"deepseek-anthropic", "DeepSeek (Anthropic Messages)", ApiDialect::AnthropicMessages, "https://api.deepseek.com/anthropic", "DEEPSEEK_API_KEY", "deepseek-flash", true, 1000000, 393216, 65536, true, true, true, {"low", "high", "max"}},
        {"deepseek-responses", "DeepSeek (Responses API)", ApiDialect::OpenAIResponses, "https://api.deepseek.com", "DEEPSEEK_API_KEY", "deepseek-flash", true, 1000000, 393216, 65536, true, true, true, {"low", "high", "max"}},
        {"refuseless", "Refuseless (OpenAI-compatible)", ApiDialect::OpenAIChat, "https://api.refuseless.com/v1", "REFUSELESS_API_KEY", "deepseek-v4.1-flash-1214", true, 1048576, 131072, 131072, true, true, true, {"low", "medium", "high", "xhigh", "max"}},
        {"koicompute", "Koi Compute (OpenAI-compatible)", ApiDialect::OpenAIChat, "https://api.koicompute.co/v1", "KOICOMPUTE_API_KEY", "deepseek/deepseek-v4.1-flash-1214", true, 1048576, 131072, 131072, true, true, true, {"low", "medium", "high", "xhigh", "max"}, 0},
        {"groq", "Groq", ApiDialect::OpenAIChat, "https://api.groq.com/openai/v1", "GROQ_API_KEY", "llama-3.3-70b-versatile", true, 131072, 32768, 8192, false, false, false, {}},
        {"together", "Together AI", ApiDialect::OpenAIChat, "https://api.together.xyz/v1", "TOGETHER_API_KEY", "", true, 131072, 16384, 8192, false, false, false, {}},
        {"fireworks", "Fireworks AI", ApiDialect::OpenAIChat, "https://api.fireworks.ai/inference/v1", "FIREWORKS_API_KEY", "", true, 131072, 16384, 8192, false, false, false, {}},
        {"mistral", "Mistral / Codestral", ApiDialect::OpenAIChat, "https://api.mistral.ai/v1", "MISTRAL_API_KEY", "codestral-latest", true, 256000, 32768, 8192, false, false, false, {}},
        {"xai", "xAI (Grok)", ApiDialect::OpenAIChat, "https://api.x.ai/v1", "XAI_API_KEY", "grok-3", true, 256000, 65536, 16384, true, true, false, {"low", "high"}},
        {"qwen", "Qwen / DashScope", ApiDialect::OpenAIChat, "https://dashscope-intl.aliyuncs.com/compatible-mode/v1", "DASHSCOPE_API_KEY", "qwen3-coder-plus", true, 262144, 65536, 16384, true, false, false, {"low", "medium", "high"}},
        {"ollama", "Ollama (Local)", ApiDialect::OpenAIChat, "http://127.0.0.1:11434/v1", "", "qwen3-coder", false, 131072, 16384, 8192, false, false, false, {}},
        {"lmstudio", "LM Studio (Local)", ApiDialect::OpenAIChat, "http://127.0.0.1:1234/v1", "", "", false, 131072, 16384, 8192, false, false, false, {}},
        {"vllm", "vLLM (Local)", ApiDialect::OpenAIChat, "http://127.0.0.1:8000/v1", "", "", false, 131072, 16384, 8192, false, false, false, {}},
        {"llamacpp", "llama.cpp Server (Local)", ApiDialect::OpenAIChat, "http://127.0.0.1:8080/v1", "", "", false, 131072, 16384, 8192, false, false, false, {}},
        {"custom-openai", "Custom OpenAI-Compatible", ApiDialect::OpenAIChat, "", "", "", false, 200000, 16384, 16384, false, false, false, {}},
        {"custom-anthropic", "Custom Anthropic-Compatible", ApiDialect::AnthropicMessages, "", "", "", false, 200000, 16384, 16384, false, false, false, {}},
    };
}

void apply_known_model_defaults(const ProviderConfig& provider, ModelConfig& model) {
    std::string mid = to_lower_ascii(trim_ascii(model.id));
    if (provider.is_refuseless()) {
        // Per https://docs.refuseless.com and GET https://api.refuseless.com/v1/models:
        // DeepSeek V4.1 Flash 1214 / Abliterated have 1,048,576 context, 131,072 max_output_tokens,
        // vision=true, and reasoning_efforts ["off","low","medium","high","xhigh","max"].
        model.context_window = (mid == "gemma-4-26b-storyteller") ? 262144 : 1048576;
        if (mid == "deepseek-v4.1-flash-fast") {
            model.max_output_tokens = 262144;
        } else if (mid == "minimax-m3.1-flash") {
            model.max_output_tokens = 512000;
        } else if (mid == "qwen4-35b" || mid == "qwen4-35b-abliterated") {
            model.max_output_tokens = 66560;
        } else {
            model.max_output_tokens = 131072;
        }
        model.default_max_output = model.max_output_tokens;
        model.reasoning = (mid != "gemma-4-26b-storyteller");
        model.supports_images = (mid != "glm-5.3-abliterated");
        model.thinking.mode = model.reasoning ? "enabled" : "off";
        model.thinking.default_level = model.reasoning ? "max" : "off";
        if (mid == "deepseek-v4.1-flash-1214" || mid == "deepseek-v4.1-flash-abliterated" ||
            mid == "deepseek-v4.1-flash-abliterated-fast" || mid == "ergo-1.0" ||
            mid == "kimi-k3.1-pro" || mid == "kimi-k3.1-pro-abliterated") {
            model.thinking.efforts = {"low", "medium", "high", "xhigh", "max"};
        } else if (model.reasoning) {
            model.thinking.efforts = {"low", "high", "max"};
        } else {
            model.thinking.efforts.clear();
        }
        return;
    }
    if (provider.is_koicompute()) {
        // Per GET https://api.koicompute.co/v1/models:
        // deepseek/deepseek-v4.1-flash-1214, moonshotai/kimi-k3.1-pro, z-ai/glm-5.3-flash: 1,048,576 context, 131,072 max_output.
        // z-ai/glm-5.4, z-ai/glm-5.3: 1,000,000 context, 131,072 max_output.
        model.context_window = (mid == "z-ai/glm-5.4" || mid == "z-ai/glm-5.3") ? 1000000 : 1048576;
        model.max_output_tokens = 131072;
        model.default_max_output = 131072;
        model.reasoning = true;
        model.supports_images = (mid != "z-ai/glm-5.3");
        model.thinking.mode = "enabled";
        model.thinking.default_level = "max";
        model.thinking.efforts = {"low", "medium", "high", "xhigh", "max"};
        return;
    }
    if (provider.is_deepseek() || mid.starts_with("deepseek-")) {
        // Per https://api-docs.deepseek.com/quick_start/pricing & create-chat-completion:
        // deepseek-flash (DeepSeek-V4.1-Flash-1214) and deepseek-v4-pro (DeepSeek-V4-Pro-0813)
        // both have 1M context length and 384K (393216) max output tokens (64K default in thinking mode).
        model.context_window = 1000000;
        model.max_output_tokens = 393216;
        model.default_max_output = 65536;
        model.reasoning = true;
        model.thinking.mode = "enabled";
        model.thinking.default_level = "high";
        model.thinking.efforts = {"low", "high", "max"};
        if (mid.find("v4-pro") != std::string::npos || mid == "deepseek-reasoner") {
            model.supports_images = false;
        } else {
            model.supports_images = true;
        }
    }
}

std::filesystem::path default_config_dir() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return std::filesystem::path(xdg) / std::string(kAppName);
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".config" / std::string(kAppName);
    }
    return std::filesystem::path("/tmp") / std::string(kAppName);
}

std::filesystem::path default_config_path() {
    return default_config_dir() / "config.json";
}

std::expected<void, std::string> validate_config(const Config& cfg) {
    if (!HttpClient::is_loopback_host(cfg.server.host)) {
        return std::unexpected("server.host must be a loopback address (127.0.0.1, localhost, or ::1)");
    }
    for (const auto& p : cfg.providers) {
        if (trim_ascii(p.id).empty()) {
            return std::unexpected("provider id must not be empty");
        }
        if (!p.base_url.empty()) {
            if (auto r = HttpClient::validate_upstream_url(p.base_url, cfg.server.allow_insecure_lan); !r) {
                return std::unexpected("provider '" + p.id + "' baseUrl invalid: " + r.error());
            }
        }
        for (const auto& m : p.models) {
            if (trim_ascii(m.id).empty()) {
                return std::unexpected("provider '" + p.id + "' contains a model with empty id");
            }
        }
    }
    return {};
}

namespace {

JsonValue str_vec_to_json(const std::vector<std::string>& v) {
    JsonArray a;
    a.reserve(v.size());
    for (const auto& s : v) a.emplace_back(s);
    return JsonValue(std::move(a));
}

std::vector<std::string> json_to_str_vec(const JsonValue* v) {
    std::vector<std::string> out;
    if (!v || !v->is_array()) return out;
    for (const auto& elem : v->as_array()) {
        if (elem.is_string()) out.push_back(elem.as_string());
    }
    return out;
}

bool is_masked_value(std::string_view v) {
    return v == kMaskedSecretSentinel || v == "***";
}

}  // namespace

JsonValue config_to_json(const Config& cfg, bool redact_secrets) {
    JsonValue root = JsonValue::object();

    JsonValue srv = JsonValue::object();
    srv.set("host", cfg.server.host);
    srv.set("port", static_cast<int>(cfg.server.port));
    srv.set("upstreamTimeoutSec", cfg.server.upstream_timeout_sec);
    srv.set("allowInsecureLan", cfg.server.allow_insecure_lan);
    srv.set("maxConcurrent", cfg.server.max_concurrent);
    srv.set("maxRpm", cfg.server.max_rpm);
    root.set("server", std::move(srv));

    JsonValue sub = JsonValue::object();
    sub.set("forceAllSubagents", cfg.routing.subagents.force_all_subagents);
    sub.set("defaultModel", cfg.routing.subagents.default_model);
    sub.set("defaultEffort", cfg.routing.subagents.default_effort);
    sub.set("interceptCloudCodeSubagents", cfg.routing.subagents.intercept_cloudcode_subagents);
    sub.set("injectInvokeSubagentBridge", cfg.routing.subagents.inject_invoke_subagent_bridge);
    JsonValue per_mode = JsonValue::object();
    for (const auto& [mode, entry] : cfg.routing.subagents.per_mode) {
        JsonValue e = JsonValue::object();
        e.set("model", entry.model);
        e.set("effort", entry.effort);
        per_mode.set(mode, std::move(e));
    }
    sub.set("perMode", std::move(per_mode));

    JsonValue routing = JsonValue::object();
    routing.set("defaultModel", cfg.routing.default_model);
    JsonValue tier_map = JsonValue::object();
    for (const auto& [k, v] : cfg.routing.tier_map) tier_map.set(k, v);
    routing.set("tierMap", std::move(tier_map));
    routing.set("backgroundGuard", cfg.routing.background_guard);
    routing.set("backgroundModel", cfg.routing.background_model);
    routing.set("backgroundEffort", cfg.routing.background_effort);
    routing.set("compactionEffort", cfg.routing.compaction_effort);
    routing.set("multimodalAutoRoute", cfg.routing.multimodal_auto_route);
    routing.set("multimodalModel", cfg.routing.multimodal_model);
    routing.set("promptCacheControl", cfg.routing.prompt_cache_control);
    routing.set("fallbackEnabled", cfg.routing.fallback_enabled);
    routing.set("fallbackOrder", str_vec_to_json(cfg.routing.fallback_order));
    routing.set("fallbackOnStatuses", str_vec_to_json(cfg.routing.fallback_on_statuses));
    routing.set("cloudcodeQuotaFallback", cfg.routing.cloudcode_quota_fallback);
    routing.set("cloudcodeQuotaFallbackModel", cfg.routing.cloudcode_quota_fallback_model);
    routing.set("cloudcodeQuotaFallbackEffort", cfg.routing.cloudcode_quota_fallback_effort);
    routing.set("cloudcodeQuotaCooldownSec", cfg.routing.cloudcode_quota_cooldown_sec);
    routing.set("subagents", std::move(sub));
    root.set("routing", std::move(routing));

    JsonValue agy = JsonValue::object();
    agy.set("modelPrefix", cfg.antigravity.model_prefix);
    agy.set("unlockOrchestrator", cfg.antigravity.unlock_orchestrator);
    agy.set("vscodeExtension", cfg.antigravity.vscode_extension);
    agy.set("extraOrchestrators", str_vec_to_json(cfg.antigravity.extra_orchestrators));
    agy.set("settingsPath", cfg.antigravity.settings_path);
    agy.set("hubSettingsPath", cfg.antigravity.hub_settings_path);
    agy.set("ideSettingsPath", cfg.antigravity.ide_settings_path);
    root.set("antigravity", std::move(agy));

    JsonArray providers;
    for (const auto& p : cfg.providers) {
        JsonValue pj = JsonValue::object();
        pj.set("id", p.id);
        pj.set("name", p.name);
        pj.set("api", std::string(dialect_to_string(p.api)));
        pj.set("baseUrl", p.base_url);
        pj.set("apiKey", (redact_secrets && !p.api_key.empty()) ? std::string(kMaskedSecretSentinel) : p.api_key);
        pj.set("apiKeyEnv", p.api_key_env);
        pj.set("hasApiKey", !p.resolved_api_key().empty());
        pj.set("enabled", p.enabled);
        pj.set("preserveReasoning", p.preserve_reasoning);
        pj.set("maxRpm", p.max_rpm);

        JsonValue hdrs = JsonValue::object();
        for (const auto& [hk, hv] : p.custom_headers) {
            hdrs.set(hk, (redact_secrets && !hv.empty()) ? std::string(kMaskedSecretSentinel) : hv);
        }
        pj.set("customHeaders", std::move(hdrs));

        JsonArray models;
        for (const auto& m : p.models) {
            JsonValue mj = JsonValue::object();
            mj.set("id", m.id);
            mj.set("name", m.name);
            mj.set("alias", m.alias);
            mj.set("enabled", m.enabled);
            mj.set("hidden", m.hidden);
            mj.set("reasoning", m.reasoning);
            mj.set("supportsTools", m.supports_tools);
            mj.set("supportsImages", m.supports_images);
            mj.set("supportsVideo", m.supports_video);
            mj.set("contextWindow", m.context_window);
            mj.set("maxOutputTokens", m.max_output_tokens);
            mj.set("defaultMaxOutput", m.default_max_output);
            mj.set("systemPrompt", m.system_prompt);
            mj.set("compactionEffort", m.compaction_effort);
            mj.set("roles", str_vec_to_json(m.roles));
            JsonValue th = JsonValue::object();
            th.set("mode", m.thinking.mode);
            th.set("defaultLevel", m.thinking.default_level);
            th.set("efforts", str_vec_to_json(m.thinking.efforts));
            th.set("budgetTokens", m.thinking.budget_tokens);
            mj.set("thinking", std::move(th));
            models.push_back(std::move(mj));
        }
        pj.set("models", std::move(models));
        providers.push_back(std::move(pj));
    }
    root.set("providers", std::move(providers));
    return root;
}

std::expected<Config, std::string> config_from_json(const JsonValue& j) {
    if (!j.is_object()) return std::unexpected("config root must be a JSON object");
    Config cfg;

    if (const auto* srv = j.find("server"); srv && srv->is_object()) {
        if (const auto* v = srv->find("host"); v && v->is_string()) cfg.server.host = v->as_string();
        if (const auto* v = srv->find("port"); v && v->is_number()) {
            auto p = v->as_int(kDefaultListenPort);
            if (p >= 0 && p <= 65535) cfg.server.port = static_cast<std::uint16_t>(p);
        }
        if (const auto* v = srv->find("upstreamTimeoutSec"); v && v->is_number())
            cfg.server.upstream_timeout_sec = static_cast<int>(v->as_int(180));
        if (const auto* v = srv->find("allowInsecureLan"); v && v->is_bool())
            cfg.server.allow_insecure_lan = v->as_bool();
        if (const auto* v = srv->find("maxConcurrent"); v && v->is_number())
            cfg.server.max_concurrent = static_cast<int>(v->as_int(32));
        if (const auto* v = srv->find("maxRpm"); v && v->is_number())
            cfg.server.max_rpm = static_cast<int>(v->as_int(120));
    }

    if (const auto* rt = j.find("routing"); rt && rt->is_object()) {
        if (const auto* v = rt->find("defaultModel"); v && v->is_string()) cfg.routing.default_model = v->as_string();
        if (const auto* tm = rt->find("tierMap"); tm && tm->is_object()) {
            for (const auto& [k, val] : tm->as_object()) {
                if (val.is_string()) cfg.routing.tier_map[k] = val.as_string();
            }
        }
        if (const auto* v = rt->find("backgroundGuard"); v && v->is_bool()) cfg.routing.background_guard = v->as_bool();
        if (const auto* v = rt->find("backgroundModel"); v && v->is_string()) cfg.routing.background_model = v->as_string();
        if (const auto* v = rt->find("backgroundEffort"); v && v->is_string()) cfg.routing.background_effort = v->as_string();
        if (const auto* v = rt->find("compactionEffort"); v && v->is_string()) cfg.routing.compaction_effort = v->as_string();
        if (const auto* v = rt->find("multimodalAutoRoute"); v && v->is_bool()) cfg.routing.multimodal_auto_route = v->as_bool();
        if (const auto* v = rt->find("multimodalModel"); v && v->is_string()) cfg.routing.multimodal_model = v->as_string();
        if (const auto* v = rt->find("promptCacheControl"); v && v->is_bool()) cfg.routing.prompt_cache_control = v->as_bool();
        if (const auto* v = rt->find("fallbackEnabled"); v && v->is_bool()) cfg.routing.fallback_enabled = v->as_bool();
        cfg.routing.fallback_order = json_to_str_vec(rt->find("fallbackOrder"));
        cfg.routing.fallback_on_statuses = json_to_str_vec(rt->find("fallbackOnStatuses"));
        if (const auto* v = rt->find("cloudcodeQuotaFallback"); v && v->is_bool())
            cfg.routing.cloudcode_quota_fallback = v->as_bool();
        if (const auto* v = rt->find("cloudcodeQuotaFallbackModel"); v && v->is_string())
            cfg.routing.cloudcode_quota_fallback_model = v->as_string();
        if (const auto* v = rt->find("cloudcodeQuotaFallbackEffort"); v && v->is_string())
            cfg.routing.cloudcode_quota_fallback_effort = v->as_string();
        if (const auto* v = rt->find("cloudcodeQuotaCooldownSec"); v && v->is_number())
            cfg.routing.cloudcode_quota_cooldown_sec = std::max(0, static_cast<int>(v->as_int(300)));

        if (const auto* sub = rt->find("subagents"); sub && sub->is_object()) {
            if (const auto* v = sub->find("forceAllSubagents"); v && v->is_bool())
                cfg.routing.subagents.force_all_subagents = v->as_bool();
            if (const auto* v = sub->find("defaultModel"); v && v->is_string())
                cfg.routing.subagents.default_model = v->as_string();
            if (const auto* v = sub->find("defaultEffort"); v && v->is_string())
                cfg.routing.subagents.default_effort = v->as_string();
            if (const auto* v = sub->find("interceptCloudCodeSubagents"); v && v->is_bool())
                cfg.routing.subagents.intercept_cloudcode_subagents = v->as_bool();
            if (const auto* v = sub->find("injectInvokeSubagentBridge"); v && v->is_bool())
                cfg.routing.subagents.inject_invoke_subagent_bridge = v->as_bool();
            if (const auto* pm = sub->find("perMode"); pm && pm->is_object()) {
                for (const auto& [mode, entry] : pm->as_object()) {
                    if (!entry.is_object()) continue;
                    SubagentRouteEntry e;
                    if (const auto* mv = entry.find("model"); mv && mv->is_string()) e.model = mv->as_string();
                    if (const auto* ev = entry.find("effort"); ev && ev->is_string()) e.effort = ev->as_string();
                    if (!e.model.empty() || !e.effort.empty()) {
                        cfg.routing.subagents.per_mode[mode] = std::move(e);
                    }
                }
            }
        }
    }

    if (const auto* agy = j.find("antigravity"); agy && agy->is_object()) {
        if (const auto* v = agy->find("modelPrefix"); v && v->is_string()) cfg.antigravity.model_prefix = v->as_string();
        if (const auto* v = agy->find("unlockOrchestrator"); v && v->is_bool()) cfg.antigravity.unlock_orchestrator = v->as_bool();
        if (const auto* v = agy->find("vscodeExtension"); v && v->is_bool()) cfg.antigravity.vscode_extension = v->as_bool();
        cfg.antigravity.extra_orchestrators = json_to_str_vec(agy->find("extraOrchestrators"));
        if (const auto* v = agy->find("settingsPath"); v && v->is_string()) cfg.antigravity.settings_path = v->as_string();
        if (const auto* v = agy->find("hubSettingsPath"); v && v->is_string()) cfg.antigravity.hub_settings_path = v->as_string();
        if (const auto* v = agy->find("ideSettingsPath"); v && v->is_string()) cfg.antigravity.ide_settings_path = v->as_string();
    }

    if (const auto* provs = j.find("providers"); provs && provs->is_array()) {
        for (const auto& pj : provs->as_array()) {
            if (!pj.is_object()) continue;
            ProviderConfig p;
            if (const auto* v = pj.find("id"); v && v->is_string()) p.id = trim_ascii(v->as_string());
            if (const auto* v = pj.find("name"); v && v->is_string()) p.name = v->as_string();
            if (const auto* v = pj.find("api"); v && v->is_string()) p.api = dialect_from_string(v->as_string());
            if (const auto* v = pj.find("baseUrl"); v && v->is_string()) p.base_url = trim_ascii(v->as_string());
            if (const auto* v = pj.find("apiKey"); v && v->is_string()) p.api_key = v->as_string();
            if (const auto* v = pj.find("apiKeyEnv"); v && v->is_string()) p.api_key_env = trim_ascii(v->as_string());
            if (const auto* v = pj.find("enabled"); v && v->is_bool()) p.enabled = v->as_bool();
            if (const auto* v = pj.find("preserveReasoning"); v && v->is_bool()) p.preserve_reasoning = v->as_bool();
            if (const auto* v = pj.find("maxRpm"); v && v->is_number())
                p.max_rpm = std::max(0, static_cast<int>(v->as_int(0)));
            if (const auto* ch = pj.find("customHeaders"); ch && ch->is_object()) {
                for (const auto& [hk, hv] : ch->as_object()) {
                    if (hv.is_string()) p.custom_headers[hk] = hv.as_string();
                }
            }
            if (const auto* models = pj.find("models"); models && models->is_array()) {
                for (const auto& mj : models->as_array()) {
                    if (!mj.is_object()) continue;
                    ModelConfig m;
                    if (const auto* v = mj.find("id"); v && v->is_string()) m.id = trim_ascii(v->as_string());
                    if (const auto* v = mj.find("name"); v && v->is_string()) m.name = v->as_string();
                    if (const auto* v = mj.find("alias"); v && v->is_string()) m.alias = trim_ascii(v->as_string());
                    if (const auto* v = mj.find("enabled"); v && v->is_bool()) m.enabled = v->as_bool();
                    if (const auto* v = mj.find("hidden"); v && v->is_bool()) m.hidden = v->as_bool();
                    if (const auto* v = mj.find("reasoning"); v && v->is_bool()) m.reasoning = v->as_bool();
                    if (const auto* v = mj.find("supportsTools"); v && v->is_bool()) m.supports_tools = v->as_bool();
                    if (const auto* v = mj.find("supportsImages"); v && v->is_bool()) m.supports_images = v->as_bool();
                    if (const auto* v = mj.find("supportsVideo"); v && v->is_bool()) m.supports_video = v->as_bool();
                    if (const auto* v = mj.find("contextWindow"); v && v->is_number())
                        m.context_window = static_cast<int>(v->as_int(200000));
                    if (const auto* v = mj.find("maxOutputTokens"); v && v->is_number())
                        m.max_output_tokens = static_cast<int>(v->as_int(16384));
                    if (const auto* v = mj.find("defaultMaxOutput"); v && v->is_number())
                        m.default_max_output = static_cast<int>(v->as_int(16384));
                    if (const auto* v = mj.find("systemPrompt"); v && v->is_string()) m.system_prompt = v->as_string();
                    if (const auto* v = mj.find("compactionEffort"); v && v->is_string()) m.compaction_effort = v->as_string();
                    m.roles = json_to_str_vec(mj.find("roles"));
                    if (const auto* th = mj.find("thinking"); th && th->is_object()) {
                        if (const auto* v = th->find("mode"); v && v->is_string()) m.thinking.mode = v->as_string();
                        if (const auto* v = th->find("defaultLevel"); v && v->is_string()) m.thinking.default_level = v->as_string();
                        m.thinking.efforts = json_to_str_vec(th->find("efforts"));
                        if (const auto* v = th->find("budgetTokens"); v && v->is_number())
                            m.thinking.budget_tokens = static_cast<int>(v->as_int(0));
                    }
                    p.models.push_back(std::move(m));
                }
            }
            cfg.providers.push_back(std::move(p));
        }
    }
    return cfg;
}

void merge_preserved_secrets(Config& next, const Config& current) {
    for (auto& np : next.providers) {
        for (const auto& cp : current.providers) {
            if (cp.id != np.id) continue;
            if (is_masked_value(np.api_key)) {
                np.api_key = cp.api_key;
            }
            for (auto& [hk, hv] : np.custom_headers) {
                if (is_masked_value(hv)) {
                    if (auto it = cp.custom_headers.find(hk); it != cp.custom_headers.end()) {
                        hv = it->second;
                    }
                }
            }
            break;
        }
    }
}

ConfigStore::ConfigStore(std::filesystem::path path) : path_(std::move(path)) {}

std::expected<void, std::string> ConfigStore::load() {
    std::error_code ec;
    if (!std::filesystem::exists(path_, ec)) {
        return {};  // start with clean default config
    }
    std::ifstream ifs(path_, std::ios::binary);
    if (!ifs) return std::unexpected("failed to open config file: " + path_.string());
    std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    auto parsed = parse_json(raw);
    if (!parsed) return std::unexpected("failed to parse config JSON: " + parsed.error());
    auto loaded = config_from_json(*parsed);
    if (!loaded) return std::unexpected(loaded.error());
    if (auto valid = validate_config(*loaded); !valid) return std::unexpected(valid.error());
    std::vector<std::function<void(const Config&)>> cbs;
    Config snapshot;
    {
        std::scoped_lock lk(mu_);
        cfg_ = std::move(*loaded);
        snapshot = cfg_;
        cbs = listeners_;
    }
    for (const auto& cb : cbs) cb(snapshot);
    return {};
}

std::expected<void, std::string> ConfigStore::save(Config next) {
    if (auto valid = validate_config(next); !valid) return std::unexpected(valid.error());

    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    if (ec) return std::unexpected("failed to create config dir: " + ec.message());
    ::chmod(path_.parent_path().c_str(), 0700);

    // Reject symlinks on config file to prevent symlink attacks
    if (std::filesystem::is_symlink(path_, ec)) {
        return std::unexpected("refusing to write config through a symlink");
    }

    std::string serialized = config_to_json(next, false).dump(2) + "\n";
    auto tmp = path_;
    tmp += ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return std::unexpected("failed to open temp config file");
        ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
        if (!ofs) return std::unexpected("failed to write temp config file");
    }
    ::chmod(tmp.c_str(), 0600);
    std::filesystem::rename(tmp, path_, ec);
    if (ec) return std::unexpected("failed to rename config file: " + ec.message());
    ::chmod(path_.c_str(), 0600);

    std::vector<std::function<void(const Config&)>> cbs;
    Config snapshot;
    {
        std::scoped_lock lk(mu_);
        cfg_ = std::move(next);
        snapshot = cfg_;
        cbs = listeners_;
    }
    for (const auto& cb : cbs) cb(snapshot);
    return {};
}

Config ConfigStore::get() const {
    std::scoped_lock lk(mu_);
    return cfg_;
}

void ConfigStore::on_change(std::function<void(const Config&)> cb) {
    std::scoped_lock lk(mu_);
    listeners_.push_back(std::move(cb));
}

}  // namespace agycm
