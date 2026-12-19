// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/config.hpp"
#include "agycm/http_types.hpp"
#include "agycm/json.hpp"

#include <chrono>
#include <expected>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace agycm {

// Standard base64 encoding of "skip_thought_signature_validator".
// Antigravity's protobuf client unmarshals thoughtSignature as bytes, so every
// emitted signature must be valid standard base64 and must never contain foreign
// provider replay blobs that break native Gemini models on mid-session switches.
inline constexpr std::string_view kPlaceholderThoughtSignature =
    "c2tpcF90aG91Z2h0X3NpZ25hdHVyZV92YWxpZGF0b3I=";
inline constexpr std::string_view kRawPlaceholderThoughtSignature =
    "skip_thought_signature_validator";

struct UsageSnapshot {
    int input_tokens = 0;
    int output_tokens = 0;
    int cache_creation_tokens = 0;
    int cache_read_tokens = 0;
    int thought_tokens = 0;
    std::string stop_reason;
    std::string response_id;
};

class ReplayCache {
public:
    explicit ReplayCache(std::size_t max_entries = 1024, std::chrono::seconds ttl = std::chrono::hours(2));

    void store_thinking(std::string_view thinking_text, std::string_view signature);
    [[nodiscard]] std::string lookup_thinking(std::string_view thinking_text);
    void clear();

private:
    struct Entry {
        std::string value;
        std::chrono::steady_clock::time_point touched;
    };
    std::size_t max_entries_;
    std::chrono::seconds ttl_;
    mutable std::mutex mu_;
    std::map<std::string, Entry, std::less<>> thinking_sigs_;

    void prune_locked();
};

struct TranslateOptions {
    ProviderConfig provider;
    ModelConfig model;
    bool stream = false;
    std::string effort_override;
    bool prompt_cache = true;
    bool skip_cache = false;
    int approx_input_tokens = 0;
    ReplayCache* replay_cache = nullptr;
    std::string prompt_cache_key;
};

[[nodiscard]] bool is_placeholder_thought_signature(std::string_view sig);
[[nodiscard]] bool is_byom_synthetic_thought_signature(std::string_view sig);
[[nodiscard]] JsonValue normalize_json_schema(const JsonValue& schema);
[[nodiscard]] int resolve_max_output_tokens(const JsonValue& gemini_req, const TranslateOptions& opts);
[[nodiscard]] std::string deterministic_tool_id(int msg_idx, int part_idx, int seq, std::string_view name);
[[nodiscard]] std::string serialize_tool_response(const JsonValue& resp_obj);
[[nodiscard]] std::string map_finish_reason_to_gemini(std::string_view upstream_reason);
[[nodiscard]] JsonValue make_gemini_usage(const UsageSnapshot& u);
[[nodiscard]] std::string resolve_effective_effort(const JsonValue& gemini_req, const TranslateOptions& opts);

// --- OpenAI Chat Completions (/v1/chat/completions) ---
[[nodiscard]] std::expected<JsonValue, std::string> gemini_to_openai_chat(
    const JsonValue& gemini_req, const TranslateOptions& opts);

[[nodiscard]] std::expected<std::pair<JsonValue, UsageSnapshot>, std::string> openai_chat_unary_to_gemini(
    const JsonValue& openai_resp, std::string_view model_label);

class OpenAIChatStreamTranslator {
public:
    explicit OpenAIChatStreamTranslator(std::string model_label);

    [[nodiscard]] std::expected<void, std::string> on_sse_event(
        const SseEvent& ev, const std::function<void(const JsonValue&)>& emit_chunk);
    void finish(const std::function<void(const JsonValue&)>& emit_chunk);

    [[nodiscard]] const UsageSnapshot& usage() const noexcept { return usage_; }

private:
    struct PendingTool {
        int index = 0;
        std::string id;
        std::string name;
        std::string arguments;
    };

    std::string model_label_;
    UsageSnapshot usage_;
    std::map<int, PendingTool> pending_tools_;
    bool emitted_stop_ = false;
    bool saw_any_event_ = false;

    void flush_tools(const std::function<void(const JsonValue&)>& emit_chunk);
    void emit_stop(const std::function<void(const JsonValue&)>& emit_chunk);
};

// --- OpenAI Responses API (/v1/responses) ---
[[nodiscard]] std::expected<JsonValue, std::string> gemini_to_openai_responses(
    const JsonValue& gemini_req, const TranslateOptions& opts);

[[nodiscard]] std::expected<std::pair<JsonValue, UsageSnapshot>, std::string> openai_responses_unary_to_gemini(
    const JsonValue& responses_resp, std::string_view model_label);

class OpenAIResponsesStreamTranslator {
public:
    explicit OpenAIResponsesStreamTranslator(std::string model_label);

    [[nodiscard]] std::expected<void, std::string> on_sse_event(
        const SseEvent& ev, const std::function<void(const JsonValue&)>& emit_chunk);
    void finish(const std::function<void(const JsonValue&)>& emit_chunk);

    [[nodiscard]] const UsageSnapshot& usage() const noexcept { return usage_; }

private:
    struct ActiveCall {
        std::string call_id;
        std::string name;
        std::string arguments;
        bool emitted = false;
    };

    std::string model_label_;
    UsageSnapshot usage_;
    std::map<std::string, ActiveCall> calls_by_item_id_;
    bool emitted_stop_ = false;
};

// --- Anthropic Messages API (/v1/messages) ---
[[nodiscard]] std::expected<JsonValue, std::string> gemini_to_anthropic(
    const JsonValue& gemini_req, const TranslateOptions& opts);

[[nodiscard]] std::expected<std::pair<JsonValue, UsageSnapshot>, std::string> anthropic_unary_to_gemini(
    const JsonValue& anthropic_resp, std::string_view model_label, ReplayCache* cache = nullptr);

class AnthropicStreamTranslator {
public:
    AnthropicStreamTranslator(std::string model_label, ReplayCache* cache = nullptr);

    [[nodiscard]] std::expected<void, std::string> on_sse_event(
        const SseEvent& ev, const std::function<void(const JsonValue&)>& emit_chunk);
    void finish(const std::function<void(const JsonValue&)>& emit_chunk);

    [[nodiscard]] const UsageSnapshot& usage() const noexcept { return usage_; }

private:
    struct ActiveTool {
        int index = 0;
        int seq = 0;
        std::string id;
        std::string name;
        JsonValue initial_args;
        std::string partial_json;
    };

    std::string model_label_;
    ReplayCache* cache_ = nullptr;
    UsageSnapshot usage_;
    std::map<int, std::string> block_types_;
    std::map<int, ActiveTool> active_tools_;
    std::map<int, std::string> thinking_text_;
    std::map<int, std::string> thinking_sig_;
    int tool_seq_ = 0;
    bool sent_stop_ = false;
};

}  // namespace agycm
