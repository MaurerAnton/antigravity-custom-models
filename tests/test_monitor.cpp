// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/monitor.hpp"
#include "agycm/subagent_bridge.hpp"
#include "test_framework.hpp"

#include <chrono>
#include <string>
#include <string_view>
#include <thread>

using namespace agycm;

namespace {

JsonValue chunk_with_text(std::string_view text, bool thought) {
    JsonValue part = JsonValue::object({{"text", std::string(text)}});
    if (thought) part.set("thought", true);
    return JsonValue::object({
        {"candidates", JsonValue::array({
            JsonValue::object({
                {"content", JsonValue::object({
                    {"role", "model"},
                    {"parts", JsonValue::array({std::move(part)})},
                })},
            }),
        })},
    });
}

JsonValue tool_chunk(std::string_view name) {
    return JsonValue::object({
        {"candidates", JsonValue::array({
            JsonValue::object({
                {"content", JsonValue::object({
                    {"role", "model"},
                    {"parts", JsonValue::array({
                        JsonValue::object({
                            {"functionCall", JsonValue::object({
                                {"id", "call-1"},
                                {"name", std::string(name)},
                                {"args", JsonValue::object()},
                            })},
                        }),
                    })},
                })},
            }),
        })},
    });
}

}  // namespace

AGYCM_TEST(monitor_tracks_live_metrics_ttft_reasoning_images_and_chat_targets) {
    TrafficMonitor mon;

    auto h1 = mon.begin_request("cascade:alpha", "gemini-4-neon", true);
    mon.set_target(
        h1, "koicompute/deepseek/deepseek-v4.1-flash-1214",
        "deepseek/deepseek-v4.1-flash-1214", "DeepSeek V4.1 Flash 1214 (Koi)",
        "koicompute", "Koi Compute", "subagent:force-all");
    mon.note_images_sent(h1, 2);

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    mon.observe_gemini_chunk(h1, chunk_with_text("private reasoning alpha", true));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    mon.observe_gemini_chunk(h1, chunk_with_text("Visible answer", false));

    auto live = mon.snapshot("cascade:alpha");
    REQUIRE(live["ok"].as_bool());
    REQUIRE_EQ(live["selectedChatId"].as_string(), "cascade:alpha");
    REQUIRE_EQ(live["chat"]["id"].as_string(), "cascade:alpha");
    REQUIRE_EQ(live["chat"]["selectedModel"].as_string(), "gemini-4-neon");
    REQUIRE_EQ(live["chat"]["workingModel"].as_string(), "deepseek/deepseek-v4.1-flash-1214");
    REQUIRE_EQ(live["chat"]["workingModelName"].as_string(), "DeepSeek V4.1 Flash 1214 (Koi)");
    REQUIRE_EQ(live["chat"]["workingTargetRef"].as_string(),
               "koicompute/deepseek/deepseek-v4.1-flash-1214");
    REQUIRE_EQ(live["chat"]["workingProvider"].as_string(), "koicompute");
    REQUIRE_EQ(live["chat"]["workingProviderName"].as_string(), "Koi Compute");
    REQUIRE_EQ(live["chat"]["routeReason"].as_string(), "subagent:force-all");
    REQUIRE_EQ(live["chat"]["reasoningText"].as_string(), "private reasoning alpha");
    REQUIRE(live["chat"]["reasoningActive"].as_bool());
    REQUIRE_EQ(live["chat"]["active"].as_int(), std::int64_t{1});
    REQUIRE_EQ(live["all"]["active"].as_int(), std::int64_t{1});
    REQUIRE(live["chat"]["tokensPerSec"].as_double() > 0.0);
    REQUIRE(live["all"]["tokensPerSec"].as_double() > 0.0);
    REQUIRE(live["chat"]["ttftAvgMs"].as_double() >= 10.0);
    REQUIRE_EQ(live["chat"]["ttftCount"].as_int(), std::int64_t{1});
    REQUIRE(live["chat"]["imagesPerMin"].as_double() > 0.0);
    REQUIRE_EQ(live["chat"]["imagesTotal"].as_int(), std::int64_t{2});
    REQUIRE_EQ(live["all"]["imagesTotal"].as_int(), std::int64_t{2});
    REQUIRE_EQ(live["chat"]["activeTargets"].as_array().size(), std::size_t{1});
    REQUIRE_EQ(live["chat"]["activeTargets"].as_array()[0]["modelId"].as_string(),
               "deepseek/deepseek-v4.1-flash-1214");

    mon.finish_request(h1, 200, 100, 20, 12, 50, 45, {});
    auto done = mon.snapshot("cascade:alpha");
    REQUIRE_EQ(done["all"]["requestsTotal"].as_int(), std::int64_t{1});
    REQUIRE_EQ(done["all"]["requestsOk"].as_int(), std::int64_t{1});
    REQUIRE_EQ(done["if_missing"].as_int(), std::int64_t{0});
    REQUIRE_EQ(done["chat"]["outputTokens"].as_int(), std::int64_t{20});
    REQUIRE_EQ(done["chat"]["reasoningTokens"].as_int(), std::int64_t{12});
    REQUIRE_EQ(done["chat"]["cacheReadTokens"].as_int(), std::int64_t{50});
    REQUIRE_EQ(done["chat"]["active"].as_int(), std::int64_t{0});
    REQUIRE(!done["chat"]["reasoningActive"].as_bool());
    REQUIRE_EQ(done["chat"]["reasoningText"].as_string(), "private reasoning alpha");
    REQUIRE_EQ(done["all"]["tokensPerSec"].as_double(), 0.0);
    REQUIRE_EQ(done["chat"]["tokensPerSec"].as_double(), 0.0);

    // Second chat: auto-selection follows most recent activity, and a fallback attempt
    // updates the actual working model/provider while keeping the originally selected model.
    auto h2 = mon.begin_request("session:beta", "gemini-4-neon-xhigh", true);
    mon.set_target(
        h2, "refuseless/deepseek-v4.1-flash-1214",
        "deepseek-v4.1-flash-1214", "DeepSeek V4.1 Flash 1214",
        "refuseless", "Refuseless", "subagent:force-all");
    mon.observe_gemini_chunk(h2, chunk_with_text("beta thought", true));
    mon.set_target(
        h2, "koicompute/deepseek/deepseek-v4.1-flash-1214",
        "deepseek/deepseek-v4.1-flash-1214", "DeepSeek V4.1 Flash 1214 (Koi)",
        "koicompute", "Koi Compute", "balance-failover");
    mon.note_images_sent(h2, 1);
    mon.observe_gemini_chunk(h2, tool_chunk("read_file"));

    auto beta = mon.snapshot("");
    REQUIRE_EQ(beta["selectedChatId"].as_string(), "session:beta");
    REQUIRE_EQ(beta["chat"]["selectedModel"].as_string(), "gemini-4-neon-xhigh");
    REQUIRE_EQ(beta["chat"]["workingModel"].as_string(), "deepseek/deepseek-v4.1-flash-1214");
    REQUIRE_EQ(beta["chat"]["workingProvider"].as_string(), "koicompute");
    REQUIRE_EQ(beta["chat"]["workingTargetRef"].as_string(),
               "koicompute/deepseek/deepseek-v4.1-flash-1214");
    REQUIRE_EQ(beta["chat"]["routeReason"].as_string(), "balance-failover");
    REQUIRE_EQ(beta["chat"]["reasoningText"].as_string(), "beta thought");
    REQUIRE_EQ(beta["chats"].as_array().size(), std::size_t{2});
    REQUIRE(!beta["chats"].as_array()[0].contains("reasoningText"));
    REQUIRE_EQ(beta["all"]["requestsTotal"].as_int(), std::int64_t{1});
    REQUIRE_EQ(beta["all"]["active"].as_int(), std::int64_t{1});
    REQUIRE_EQ(beta["chat"]["imagesTotal"].as_int(), std::int64_t{1});

    auto alpha = mon.snapshot("cascade:alpha");
    REQUIRE_EQ(alpha["selectedChatId"].as_string(), "cascade:alpha");
    REQUIRE_EQ(alpha["chat"]["reasoningText"].as_string(), "private reasoning alpha");
    REQUIRE_EQ(alpha["all"]["requestsTotal"].as_int(), std::int64_t{1});

    mon.finish_request(h2, 200, 10, 0, 0, 0, 5, {});
    auto beta_done = mon.snapshot("session:beta");
    REQUIRE(beta_done["chat"]["outputTokens"].as_int() > 0);
    REQUIRE_EQ(beta_done["all"]["requestsTotal"].as_int(), std::int64_t{2});

    mon.reset();
    auto empty = mon.snapshot("");
    REQUIRE_EQ(empty["chatCount"].as_int(), std::int64_t{0});
    REQUIRE_EQ(empty["all"]["requestsTotal"].as_int(), std::int64_t{0});
    REQUIRE(empty["chat"].is_null());
}

AGYCM_TEST(monitor_bounds_reasoning_and_falls_back_to_unscoped_chat) {
    TrafficMonitor mon;
    auto h = mon.begin_request("", "mock/model", true);
    REQUIRE_EQ(h.chat_id, "unscoped");

    std::string big(4096, 'x');
    for (int i = 0; i < 12; ++i) mon.observe_gemini_chunk(h, chunk_with_text(big, true));

    auto snap = mon.snapshot("");
    REQUIRE_EQ(snap["selectedChatId"].as_string(), "unscoped");
    const auto reasoning = snap["chat"]["reasoningText"].as_string();
    REQUIRE(reasoning.size() <= 32u * 1024u);
    REQUIRE(reasoning.size() >= 32u * 1024u - 4u);
    REQUIRE_EQ(snap["chat"]["reasoningBytes"].as_int(), static_cast<std::int64_t>(reasoning.size()));

    // Unknown selection falls back to the latest active chat.
    auto fallback = mon.snapshot("session:does-not-exist");
    REQUIRE_EQ(fallback["selectedChatId"].as_string(), "unscoped");

    mon.finish_request(h, 503, 0, 0, 0, 0, 10, "upstream down");
    auto failed = mon.snapshot("");
    REQUIRE_EQ(failed["all"]["requestsFailed"].as_int(), std::int64_t{1});
    REQUIRE_EQ(failed["all"]["requestsOk"].as_int(), std::int64_t{0});
}

AGYCM_TEST(monitor_keeps_parent_selected_model_when_subagent_requests_differ) {
    TrafficMonitor mon;
    auto parent = mon.begin_request("cascade:parent", "gemini-4-neon-xhigh", true);
    mon.set_target(
        parent, "koicompute/deepseek/deepseek-v4.1-flash-1214",
        "deepseek/deepseek-v4.1-flash-1214", "DeepSeek V4.1 Flash 1214 (Koi)",
        "koicompute", "Koi Compute", "balance-failover");
    auto child = mon.begin_request("cascade:parent", "gemini-4-flash", true, true);
    mon.set_target(
        child, "koicompute/deepseek/deepseek-v4.1-flash-1214",
        "deepseek/deepseek-v4.1-flash-1214", "DeepSeek V4.1 Flash 1214 (Koi)",
        "koicompute", "Koi Compute", "subagent:research");

    auto snap = mon.snapshot("cascade:parent");
    REQUIRE_EQ(snap["chat"]["selectedModel"].as_string(), "gemini-4-neon-xhigh");
    REQUIRE_EQ(snap["chat"]["workingModel"].as_string(), "deepseek/deepseek-v4.1-flash-1214");
    REQUIRE_EQ(snap["chat"]["activeTargets"].as_array().size(), std::size_t{2});
    REQUIRE_EQ(snap["chat"]["activeTargets"].as_array()[0]["requestedModel"].as_string(),
               "gemini-4-neon-xhigh");
    REQUIRE_EQ(snap["chat"]["activeTargets"].as_array()[1]["requestedModel"].as_string(),
               "gemini-4-flash");

    mon.finish_request(parent, 200, 10, 5, 0, 0, 5, {});
    mon.finish_request(child, 200, 10, 5, 0, 0, 5, {});
}

AGYCM_TEST(conversation_scope_prefers_cascade_then_session_then_conversation) {
    auto with_labels = JsonValue::object({
        {"labels", JsonValue::object({{"cascade_id", "c-1"}})},
        {"sessionId", "s-1"},
        {"conversationId", "v-1"},
    });
    REQUIRE_EQ(SubagentBridge::extract_conversation_scope(with_labels), "cascade:c-1");

    auto with_session = JsonValue::object({
        {"sessionId", "s-1"},
        {"conversationId", "v-1"},
    });
    REQUIRE_EQ(SubagentBridge::extract_conversation_scope(with_session), "session:s-1");

    auto with_conversation = JsonValue::object({{"conversationId", "v-1"}});
    REQUIRE_EQ(SubagentBridge::extract_conversation_scope(with_conversation), "conv:v-1");
    REQUIRE(SubagentBridge::extract_conversation_scope(JsonValue::object()).empty());
}

int main() { return agycm::test::run_all(); }
