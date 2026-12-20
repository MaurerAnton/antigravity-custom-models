// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/config.hpp"
#include "agycm/json.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace agycm {

// Bridges Antigravity's fixed invoke_subagent Model tiers (inherit, flash_lite,
// flash, pro) to custom OpenAI/Anthropic-compatible models and deterministically
// tracks spawned subagents across turns.
class SubagentBridge {
public:
    using ModelResolver = std::function<std::optional<std::string>(std::string_view selector)>;

    struct PreparedRequest {
        JsonValue body;
        std::string conversation_scope;
        bool is_bridged_subagent = false;
        bool modified = false;
        std::string forced_model_ref;  // non-empty if child is explicitly bound to a custom model
        std::string subagent_type;     // TypeName from invoke_subagent if known
    };

    explicit SubagentBridge(std::chrono::seconds ttl = std::chrono::hours(2), std::size_t max_entries = 4096);

    // Extracts the stable per-chat scope used for routing bindings, cache keys,
    // and in-memory traffic monitoring (cascade_id > sessionId > conversationId).
    [[nodiscard]] static std::string extract_conversation_scope(const JsonValue& gemini_req);

    void clear();

    // Prepares an incoming GeminiRequest (unwrapped from CloudCode or direct Gemini wire):
    //  - Extracts and strips any opaque [agycm-route:<uuid>] token in the initial child prompt
    //  - Binds the child's conversation scope to the resolved custom model
    //  - Strips historical markers from parent history
    //  - Relaxes invoke_subagent tool schema Model enum so parent models can request custom models by name
    [[nodiscard]] PreparedRequest prepare_request(
        const JsonValue& gemini_req,
        const Config& cfg,
        const ModelResolver& resolve_custom_model);

    // Same as prepare_request, mutating gemini_req directly without deep-copying
    // large inline media/history payloads. Returned PreparedRequest.body is null.
    [[nodiscard]] PreparedRequest prepare_request_in_place(
        JsonValue& gemini_req,
        const Config& cfg,
        const ModelResolver& resolve_custom_model);

    // Inspects an outgoing GeminiResponse (unary or SSE chunk) for invoke_subagent
    // functionCalls. When a custom model is requested in Model (or when
    // force_all_subagents is enabled), issues a short-lived opaque routing token,
    // appends it to Prompt, and maps Model back to a native Antigravity tier so
    // Antigravity's schema validator accepts the tool call.
    [[nodiscard]] JsonValue rewrite_response(
        const JsonValue& gemini_resp,
        std::string_view parent_scope,
        const Config& cfg,
        const ModelResolver& resolve_custom_model);

private:
    struct TokenRecord {
        std::string parent_scope;
        std::string target_model_ref;
        std::string subagent_type;
        std::string child_scope;
        std::chrono::steady_clock::time_point touched;
    };

    struct ScopeBinding {
        std::string token;
        std::string target_model_ref;
        std::string subagent_type;
        std::chrono::steady_clock::time_point touched;
    };

    std::chrono::seconds ttl_;
    std::size_t max_entries_;
    mutable std::mutex mu_;
    std::map<std::string, TokenRecord> tokens_;
    std::map<std::string, ScopeBinding> bindings_;

    void prune_locked();
    static bool relax_invoke_subagent_schema(JsonValue& gemini_req);
    static void strip_all_markers_from_text(std::string& text, std::vector<std::string>& extracted_tokens);
};

}  // namespace agycm
