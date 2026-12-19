// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/router.hpp"
#include "test_framework.hpp"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace agycm;

namespace {

Config sample_config() {
    Config cfg;
    ProviderConfig openai;
    openai.id = "openai";
    openai.api = ApiDialect::OpenAIChat;
    openai.base_url = "https://api.openai.com/v1";
    openai.models.push_back(ModelConfig{.id = "gpt-5", .name = "GPT-5", .alias = "gpt5", .reasoning = true});
    openai.models.push_back(ModelConfig{.id = "gpt-5-mini", .name = "GPT-5 Mini", .alias = "mini"});

    ProviderConfig anth;
    anth.id = "anthropic";
    anth.api = ApiDialect::AnthropicMessages;
    anth.base_url = "https://api.anthropic.com/v1";
    anth.models.push_back(ModelConfig{.id = "claude-sonnet-4-5", .name = "Claude Sonnet", .alias = "sonnet", .reasoning = true, .supports_images = true});

    cfg.providers.push_back(std::move(openai));
    cfg.providers.push_back(std::move(anth));
    return cfg;
}

}  // namespace

AGYCM_TEST(force_all_subagents_routes_every_subagent_to_custom_model) {
    Config cfg = sample_config();
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "anthropic/claude-sonnet-4-5";
    cfg.routing.subagents.default_effort = "medium";

    ModelIndex idx(cfg);

    // Main parent request on gpt-5 stays on gpt-5
    ResolveContext parent_ctx{.requested_model = "openai/gpt-5", .signals = RequestSignals{}};
    auto parent_plan = resolve_route(cfg, idx, parent_ctx);
    REQUIRE(parent_plan.has_value());
    REQUIRE_EQ(parent_plan->primary.ref, "openai/gpt-5");
    REQUIRE_EQ(parent_plan->primary.reason, "direct");

    // Research subagent inheriting gpt-5 gets forced to claude-sonnet-4-5
    ResolveContext sub_ctx{
        .requested_model = "openai/gpt-5",
        .signals = RequestSignals{.subagent_mode = "research"},
    };
    auto sub_plan = resolve_route(cfg, idx, sub_ctx);
    REQUIRE(sub_plan.has_value());
    REQUIRE_EQ(sub_plan->primary.ref, "anthropic/claude-sonnet-4-5");
    REQUIRE_EQ(sub_plan->primary.reason, "subagent:force-all");
    REQUIRE_EQ(sub_plan->primary.effort_override, "medium");

    // Native CloudCode subagent (e.g. from Gemini 4 Neon parent requesting gemini-4-flash) is ALSO intercepted!
    ResolveContext cc_sub_ctx{
        .requested_model = "gemini-4-flash",
        .signals = RequestSignals{.subagent_mode = "browser"},
    };
    auto cc_plan = resolve_cloudcode_subagent_override(cfg, idx, cc_sub_ctx);
    REQUIRE(cc_plan.has_value());
    REQUIRE_EQ(cc_plan->primary.ref, "anthropic/claude-sonnet-4-5");
    REQUIRE_EQ(cc_plan->primary.reason, "subagent:force-all");

    // Native CloudCode main parent request is NOT intercepted
    ResolveContext cc_main_ctx{.requested_model = "gemini-4-neon", .signals = RequestSignals{}};
    REQUIRE(!resolve_cloudcode_subagent_override(cfg, idx, cc_main_ctx).has_value());
}

AGYCM_TEST(per_mode_override_beats_force_all_default) {
    Config cfg = sample_config();
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "openai/gpt-5-mini";
    cfg.routing.subagents.per_mode["research"] = SubagentRouteEntry{.model = "anthropic/claude-sonnet-4-5", .effort = "high"};

    ModelIndex idx(cfg);
    auto r1 = resolve_route(cfg, idx, ResolveContext{.requested_model = "flash", .signals = RequestSignals{.subagent_mode = "research"}});
    REQUIRE(r1.has_value());
    REQUIRE_EQ(r1->primary.ref, "anthropic/claude-sonnet-4-5");
    REQUIRE_EQ(r1->primary.effort_override, "high");

    auto r2 = resolve_route(cfg, idx, ResolveContext{.requested_model = "flash", .signals = RequestSignals{.subagent_mode = "swarm"}});
    REQUIRE(r2.has_value());
    REQUIRE_EQ(r2->primary.ref, "openai/gpt-5-mini");
    REQUIRE_EQ(r2->primary.reason, "subagent:force-all");
}

AGYCM_TEST(circuit_breaker_promotes_healthy_fallback) {
    Config cfg = sample_config();
    ModelIndex idx(cfg);
    RequestGuard guard(16, 120);

    for (int i = 0; i < 4; ++i) guard.record_failure("openai", "HTTP 503");
    REQUIRE(!guard.allow_provider("openai"));

    auto plan = resolve_route(cfg, idx, ResolveContext{.requested_model = "openai/gpt-5"}, &guard);
    REQUIRE(plan.has_value());
    REQUIRE_EQ(plan->primary.provider.id, "anthropic");
    REQUIRE_EQ(plan->primary.reason, "breaker-failover");
}

AGYCM_TEST(insufficient_balance_detection_distinguishes_balance_from_rate_limit) {
    REQUIRE(is_insufficient_balance_error(402, "Payment Required"));
    REQUIRE(is_insufficient_balance_error(402, ""));
    REQUIRE(is_insufficient_balance_error(403, R"({"error":{"message":"Insufficient balance. Please top up your account."}})"));
    REQUIRE(is_insufficient_balance_error(429, R"({"error":{"code":"insufficient_quota","message":"You exceeded your current quota"}})"));
    REQUIRE(is_insufficient_balance_error(400, "Account has out of credits; add credits to continue"));
    // Ordinary transient rate limits or 5xx must NOT trigger permanent balance failover
    REQUIRE(!is_insufficient_balance_error(429, R"({"error":{"message":"Rate limit exceeded, retry in 2s"}})"));
    REQUIRE(!is_insufficient_balance_error(503, "Insufficient balance temporary proxy message"));
    REQUIRE(!is_insufficient_balance_error(200, "insufficient balance"));
}

AGYCM_TEST(sticky_balance_failover_switches_all_routes_directly_to_koicompute) {
    Config cfg;
    cfg.routing.default_model = "refuseless/deepseek-v4.1-flash-1214";
    cfg.routing.fallback_enabled = true;
    cfg.routing.fallback_order = {"koicompute/deepseek/deepseek-v4.1-flash-1214"};
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "refuseless/deepseek-v4.1-flash-1214";
    cfg.routing.subagents.default_effort = "max";
    cfg.routing.cloudcode_quota_fallback = true;

    ProviderConfig ref;
    ref.id = "refuseless";
    ref.base_url = "https://api.refuseless.com/v1";
    ModelConfig rm1{.id = "deepseek-v4.1-flash-1214", .reasoning = true, .supports_images = true};
    apply_known_model_defaults(ref, rm1);
    ModelConfig rm2{.id = "deepseek-v4.1-flash-abliterated", .reasoning = true, .supports_images = true};
    apply_known_model_defaults(ref, rm2);
    ref.models = {rm1, rm2};

    ProviderConfig koi;
    koi.id = "koicompute";
    koi.base_url = "https://api.koicompute.co/v1";
    ModelConfig km1{.id = "deepseek/deepseek-v4.1-flash-1214", .reasoning = true, .supports_images = true};
    apply_known_model_defaults(koi, km1);
    koi.models = {km1};

    cfg.providers = {ref, koi};
    ModelIndex idx(cfg);
    RequestGuard guard(32, 300);

    guard.mark_balance_exhausted("refuseless", "HTTP 402: insufficient balance",
                                 "koicompute/deepseek/deepseek-v4.1-flash-1214");
    REQUIRE(!guard.allow_provider("refuseless"));
    REQUIRE(guard.is_balance_exhausted("refuseless"));
    REQUIRE(guard.allow_provider("koicompute"));

    // 1. Subagent route switches directly to koicompute with max effort and strips refuseless fallbacks
    auto sub_plan = resolve_route(cfg, idx, ResolveContext{
        .requested_model = "gemini-4-neon-xhigh",
        .signals = RequestSignals{.subagent_mode = "self"},
    }, &guard);
    REQUIRE(sub_plan.has_value());
    REQUIRE_EQ(sub_plan->primary.ref, "koicompute/deepseek/deepseek-v4.1-flash-1214");
    REQUIRE_EQ(sub_plan->primary.reason, "balance-failover");
    REQUIRE_EQ(sub_plan->primary.effort_override, "max");
    REQUIRE_EQ(sub_plan->primary.subagent_mode, "self");
    REQUIRE(sub_plan->fallbacks.empty());

    // 2. Direct explicit refuseless call switches directly to koicompute
    auto direct_plan = resolve_route(cfg, idx, ResolveContext{
        .requested_model = "refuseless/deepseek-v4.1-flash-abliterated",
    }, &guard);
    REQUIRE(direct_plan.has_value());
    REQUIRE_EQ(direct_plan->primary.ref, "koicompute/deepseek/deepseek-v4.1-flash-1214");
    REQUIRE_EQ(direct_plan->primary.reason, "balance-failover");

    // 3. CloudCode 0%-quota fallback ALSO switches directly to koicompute
    auto q_plan = resolve_cloudcode_quota_fallback(cfg, idx, ResolveContext{
        .requested_model = "gemini-4-neon-xhigh",
    }, &guard);
    REQUIRE(q_plan.has_value());
    REQUIRE_EQ(q_plan->primary.ref, "koicompute/deepseek/deepseek-v4.1-flash-1214");
    REQUIRE_EQ(q_plan->primary.reason, "quota-fallback:balance-failover");
    REQUIRE_EQ(q_plan->primary.effort_override, "max");
    REQUIRE(q_plan->fallbacks.empty());

    // Clearing failover restores refuseless
    guard.clear_balance_exhausted("refuseless");
    REQUIRE(guard.allow_provider("refuseless"));
}

AGYCM_TEST(provider_rpm_queue_paces_fifo_and_aborts_on_balance_exhausted) {
    RequestGuard guard(32, 300);

    // 1. Sliding window pacing (cap 2 per 1-second window): 3rd call must wait >= 900 ms
    auto t0 = std::chrono::steady_clock::now();
    REQUIRE(guard.wait_provider_slot("koicompute", 2, nullptr, 1) == SlotWaitStatus::Acquired);
    REQUIRE(guard.wait_provider_slot("koicompute", 2, nullptr, 1) == SlotWaitStatus::Acquired);
    REQUIRE(guard.wait_provider_slot("koicompute", 2, nullptr, 1) == SlotWaitStatus::Acquired);
    auto dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - t0).count();
    REQUIRE(dt_ms >= 900);

    auto snaps = guard.queue_snapshot(1);
    REQUIRE_EQ(snaps.size(), std::size_t{1});
    REQUIRE_EQ(snaps[0].provider_id, "koicompute");
    REQUIRE_EQ(snaps[0].max_rpm, 2);
    REQUIRE(snaps[0].total_waits >= std::uint64_t{1});

    // 2. Queued waiter must wake up IMMEDIATELY with BalanceExhausted when provider runs out of balance!
    RequestGuard guard2(32, 300);
    REQUIRE(guard2.wait_provider_slot("koicompute", 1, nullptr, 60) == SlotWaitStatus::Acquired);
    std::atomic<int> waiter_res{0};
    auto w0 = std::chrono::steady_clock::now();
    std::thread waiter([&]() {
        auto s = guard2.wait_provider_slot("koicompute", 1, nullptr, 60);
        waiter_res.store(s == SlotWaitStatus::BalanceExhausted ? 1 : 2);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    guard2.mark_balance_exhausted("koicompute", "HTTP 402: out of credits");
    waiter.join();
    auto wake_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - w0).count();
    REQUIRE_EQ(waiter_res.load(), 1);
    REQUIRE(wake_ms < 2000);  // woke up immediately instead of waiting 60 s!
}

int main() { return agycm::test::run_all(); }
