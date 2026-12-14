// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/router.hpp"
#include "test_framework.hpp"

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

int main() { return agycm::test::run_all(); }
