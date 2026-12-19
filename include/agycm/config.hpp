// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/json.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace agycm {

inline constexpr std::string_view kAppName = "antigravity-custom-models";
inline constexpr std::string_view kAppVersion = "1.0.0";
inline constexpr std::string_view kDefaultListenHost = "127.0.0.1";
inline constexpr std::uint16_t kDefaultListenPort = 24190;
inline constexpr std::string_view kLocalApiKeySentinel = "agy-cm-local";
inline constexpr std::string_view kMaskedSecretSentinel = "********";

enum class ApiDialect {
    OpenAIChat,         // /v1/chat/completions
    OpenAIResponses,    // /v1/responses
    AnthropicMessages,  // /v1/messages
};

[[nodiscard]] std::string_view dialect_to_string(ApiDialect d) noexcept;
[[nodiscard]] ApiDialect dialect_from_string(std::string_view s) noexcept;

struct ThinkingConfig {
    std::string mode = "anthropic-adaptive";  // "off", "enabled", "anthropic-adaptive"
    std::string default_level = "high";
    std::vector<std::string> efforts;         // e.g. {"low", "medium", "high"}
    int budget_tokens = 0;
};

struct ModelConfig {
    std::string id;
    std::string name;
    std::string alias;
    bool enabled = true;
    bool hidden = false;
    bool reasoning = false;
    bool supports_tools = true;
    bool supports_images = false;
    bool supports_video = false;
    int context_window = 200000;
    int max_output_tokens = 16384;
    int default_max_output = 16384;
    std::string system_prompt;
    std::string compaction_effort;
    std::vector<std::string> roles;  // empty = both orchestrator & executor
    ThinkingConfig thinking;

    [[nodiscard]] bool supports_media(std::string_view kind) const noexcept;
    [[nodiscard]] bool allows_role(std::string_view role) const noexcept;
};

struct ProviderConfig {
    std::string id;
    std::string name;
    ApiDialect api = ApiDialect::OpenAIChat;
    std::string base_url;
    std::string api_key;
    std::string api_key_env;
    bool enabled = true;
    bool preserve_reasoning = false;
    int max_rpm = 0;  // 0 = unlimited; >0 enables FIFO sliding-window pacing queue per provider
    std::map<std::string, std::string> custom_headers;
    std::vector<ModelConfig> models;

    [[nodiscard]] std::string resolved_api_key() const;
    [[nodiscard]] bool is_official_anthropic() const;
    [[nodiscard]] bool is_official_openai() const;
    [[nodiscard]] bool is_deepseek() const;
    [[nodiscard]] bool is_refuseless() const;
    [[nodiscard]] bool is_koicompute() const;
};

struct SubagentRouteEntry {
    std::string model;
    std::string effort;
};

struct SubagentRoutingConfig {
    // Headline feature: route ALL subagents to default_model (or per_mode override)
    // across both Gemini wire and native CloudCode traffic.
    bool force_all_subagents = false;
    std::string default_model;
    std::string default_effort;
    bool intercept_cloudcode_subagents = true;
    bool inject_invoke_subagent_bridge = true;
    std::map<std::string, SubagentRouteEntry> per_mode;
};

struct RoutingConfig {
    std::string default_model;
    std::map<std::string, std::string> tier_map;  // flash, flash_lite, pro
    bool background_guard = false;
    std::string background_model;
    std::string background_effort = "minimal";
    std::string compaction_effort;
    bool multimodal_auto_route = false;
    std::string multimodal_model;
    bool prompt_cache_control = true;
    bool fallback_enabled = true;
    std::vector<std::string> fallback_order;
    std::vector<std::string> fallback_on_statuses;
    bool cloudcode_quota_fallback = true;
    std::string cloudcode_quota_fallback_model;
    std::string cloudcode_quota_fallback_effort;
    int cloudcode_quota_cooldown_sec = 300;
    SubagentRoutingConfig subagents;
};

struct ServerConfig {
    std::string host = std::string(kDefaultListenHost);
    std::uint16_t port = kDefaultListenPort;
    int upstream_timeout_sec = 180;
    bool allow_insecure_lan = false;
    int max_concurrent = 32;
    int max_rpm = 120;
};

struct AntigravityConfig {
    std::string model_prefix;
    bool unlock_orchestrator = false;
    bool vscode_extension = false;
    std::vector<std::string> extra_orchestrators;
    std::string settings_path;
    std::string hub_settings_path;
    std::string ide_settings_path;
};

struct Config {
    ServerConfig server;
    RoutingConfig routing;
    AntigravityConfig antigravity;
    std::vector<ProviderConfig> providers;

    [[nodiscard]] std::string endpoint_base() const;
};

struct ProviderPreset {
    std::string id;
    std::string name;
    ApiDialect api = ApiDialect::OpenAIChat;
    std::string base_url;
    std::string api_key_env;
    std::string default_model;
    bool requires_key = true;
    int context_window = 200000;
    int max_output_tokens = 16384;
    int default_max_output = 16384;
    bool reasoning = false;
    bool supports_images = false;
    bool preserve_reasoning = false;
    std::vector<std::string> efforts;
    int default_max_rpm = 0;
};

[[nodiscard]] std::vector<ProviderPreset> builtin_presets();
void apply_known_model_defaults(const ProviderConfig& provider, ModelConfig& model);
[[nodiscard]] std::filesystem::path default_config_dir();
[[nodiscard]] std::filesystem::path default_config_path();
[[nodiscard]] std::expected<void, std::string> validate_config(const Config& cfg);

[[nodiscard]] JsonValue config_to_json(const Config& cfg, bool redact_secrets);
[[nodiscard]] std::expected<Config, std::string> config_from_json(const JsonValue& j);
void merge_preserved_secrets(Config& next, const Config& current);

class ConfigStore {
public:
    explicit ConfigStore(std::filesystem::path path = default_config_path());

    [[nodiscard]] std::expected<void, std::string> load();
    [[nodiscard]] std::expected<void, std::string> save(Config next);
    [[nodiscard]] Config get() const;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    void on_change(std::function<void(const Config&)> cb);

private:
    std::filesystem::path path_;
    mutable std::mutex mu_;
    Config cfg_;
    std::vector<std::function<void(const Config&)>> listeners_;
};

}  // namespace agycm
