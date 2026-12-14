// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/config.hpp"
#include "agycm/signals.hpp"

#include <chrono>
#include <deque>
#include <expected>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agycm {

struct ResolvedTarget {
    ProviderConfig provider;
    ModelConfig model;
    std::string ref;              // "provider_id/model_id"
    std::string reason;           // "subagent:force-all", "subagent:<mode>", "subagent:explicit", "direct", "tier:<k>", "default", "fallback"
    std::string effort_override;
    std::string subagent_mode;
    bool skip_cache = false;
};

struct RoutePlan {
    ResolvedTarget primary;
    std::vector<ResolvedTarget> fallbacks;
};

enum class BreakerState { Closed, Open, HalfOpen };

struct ProviderHealth {
    std::string provider_id;
    BreakerState state = BreakerState::Closed;
    int consecutive_failures = 0;
    std::string last_error;
};

class RequestGuard {
public:
    explicit RequestGuard(int max_concurrent = 32, int max_rpm = 120);

    void update_limits(int max_concurrent, int max_rpm);

    class Lease {
    public:
        Lease() = default;
        explicit Lease(RequestGuard* g) noexcept : guard_(g) {}
        ~Lease();
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& o) noexcept : guard_(o.guard_) { o.guard_ = nullptr; }
        Lease& operator=(Lease&& o) noexcept;

    private:
        RequestGuard* guard_ = nullptr;
    };

    [[nodiscard]] std::expected<Lease, std::string> acquire();
    [[nodiscard]] bool allow_provider(std::string_view provider_id);
    void record_success(std::string_view provider_id);
    void record_failure(std::string_view provider_id, std::string error);
    void record_neutral(std::string_view provider_id);
    void reset_breakers();
    [[nodiscard]] std::vector<ProviderHealth> snapshot(const std::vector<std::string>& provider_ids) const;

private:
    struct Breaker {
        BreakerState state = BreakerState::Closed;
        int failures = 0;
        std::chrono::steady_clock::time_point opened_at{};
        bool probe_in_flight = false;
        std::string last_error;
    };

    mutable std::mutex mu_;
    int max_concurrent_ = 32;
    int max_rpm_ = 120;
    int in_flight_ = 0;
    std::deque<std::chrono::steady_clock::time_point> rpm_window_;
    std::map<std::string, Breaker, std::less<>> breakers_;

    void release();
};

class ModelIndex {
public:
    explicit ModelIndex(const Config& cfg);

    [[nodiscard]] std::optional<ResolvedTarget> resolve_explicit(std::string_view requested_model) const;
    [[nodiscard]] bool is_explicitly_configured(std::string_view requested_model) const;
    [[nodiscard]] std::string clean_requested_model(std::string_view raw) const;
    [[nodiscard]] bool empty() const noexcept { return catalog_.empty(); }
    [[nodiscard]] const std::map<std::string, ResolvedTarget, std::less<>>& catalog() const noexcept { return catalog_; }

private:
    std::map<std::string, ResolvedTarget, std::less<>> catalog_;
    std::string prefix_;
    bool unlock_orchestrator_ = false;
};

[[nodiscard]] std::pair<std::string, std::string> split_model_effort_suffix(
    const ModelIndex& index, std::string_view requested_model);

[[nodiscard]] bool is_orchestrator_placeholder(std::string_view model);
[[nodiscard]] std::string detect_tier_key(std::string_view model);

struct ResolveContext {
    std::string requested_model;
    RequestSignals signals;
    bool is_bridged_subagent = false;
    std::string bridged_model_ref;
    std::string bridged_subagent_type;
};

// Resolves primary custom model target and ordered fallback chain.
[[nodiscard]] std::expected<RoutePlan, std::string> resolve_route(
    const Config& cfg,
    const ModelIndex& index,
    const ResolveContext& ctx,
    RequestGuard* guard = nullptr);

// Determines whether a native CloudCode generation request should be intercepted
// and rerouted to a custom model because it is a subagent call.
[[nodiscard]] std::optional<RoutePlan> resolve_cloudcode_subagent_override(
    const Config& cfg,
    const ModelIndex& index,
    const ResolveContext& ctx,
    RequestGuard* guard = nullptr);

}  // namespace agycm
