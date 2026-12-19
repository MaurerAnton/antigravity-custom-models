// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/router.hpp"

#include "agycm/http_types.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <set>

namespace agycm {

namespace {

constexpr int kBreakerFailureThreshold = 4;
constexpr auto kBreakerCooldown = std::chrono::seconds(30);

bool is_known_effort_suffix(std::string_view s) {
    static constexpr std::array<std::string_view, 9> kEfforts = {
        "off", "none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"
    };
    for (auto e : kEfforts) {
        if (iequals_ascii(s, e)) return true;
    }
    return false;
}

std::optional<ResolvedTarget> lookup_target(
    const std::map<std::string, ResolvedTarget, std::less<>>& catalog, std::string_view key) {
    std::string k = to_lower_ascii(trim_ascii(key));
    if (k.empty()) return std::nullopt;
    auto it = catalog.find(k);
    if (it == catalog.end()) return std::nullopt;
    return it->second;
}

std::optional<ResolvedTarget> first_enabled_model(const Config& cfg) {
    for (const auto& p : cfg.providers) {
        if (!p.enabled) continue;
        for (const auto& m : p.models) {
            if (!m.enabled) continue;
            return ResolvedTarget{
                .provider = p,
                .model = m,
                .ref = p.id + "/" + m.id,
                .reason = "default",
            };
        }
    }
    return std::nullopt;
}

bool is_background_utility_request(std::string_view req_model, const RequestSignals& sig) {
    std::string l = to_lower_ascii(req_model);
    if (l == "flash_lite" || l.find("flash-lite") != std::string::npos || l.find("flash_lite") != std::string::npos) {
        return true;
    }
    if (sig.has_image || sig.has_video || sig.has_tools || sig.approx_input_tokens > 4000) {
        return false;
    }
    std::string combined = to_lower_ascii(sig.system_preview) + "\n" + to_lower_ascii(sig.last_user_preview);
    static constexpr std::array<std::string_view, 7> kHints = {
        "generate a short title",
        "generate a concise title",
        "conversation title",
        "summarize the conversation",
        "compact summary",
        "title for this chat",
        "3-5 words title",
    };
    for (auto h : kHints) {
        if (combined.find(h) != std::string::npos) return true;
    }
    return false;
}

std::optional<SubagentRouteEntry> lookup_per_mode_route(const Config& cfg, std::string_view mode) {
    std::string norm = normalize_subagent_mode(mode);
    if (norm.empty()) return std::nullopt;
    for (const auto& [k, entry] : cfg.routing.subagents.per_mode) {
        if (normalize_subagent_mode(k) == norm && (!entry.model.empty() || !entry.effort.empty())) {
            return entry;
        }
    }
    return std::nullopt;
}

}  // namespace

RequestGuard::RequestGuard(int max_concurrent, int max_rpm)
    : max_concurrent_(std::max(1, max_concurrent)), max_rpm_(std::max(1, max_rpm)) {}

void RequestGuard::update_limits(int max_concurrent, int max_rpm) {
    std::scoped_lock lk(mu_);
    max_concurrent_ = std::max(1, max_concurrent);
    max_rpm_ = std::max(1, max_rpm);
}

RequestGuard::Lease::~Lease() {
    if (guard_) guard_->release();
}

RequestGuard::Lease& RequestGuard::Lease::operator=(Lease&& o) noexcept {
    if (this != &o) {
        if (guard_) guard_->release();
        guard_ = o.guard_;
        o.guard_ = nullptr;
    }
    return *this;
}

std::expected<RequestGuard::Lease, std::string> RequestGuard::acquire() {
    std::scoped_lock lk(mu_);
    const auto now = std::chrono::steady_clock::now();
    while (!rpm_window_.empty() && now - rpm_window_.front() >= std::chrono::seconds(60)) {
        rpm_window_.pop_front();
    }
    if (in_flight_ >= max_concurrent_) {
        return std::unexpected(std::format("max concurrent requests ({}) reached", max_concurrent_));
    }
    if (static_cast<int>(rpm_window_.size()) >= max_rpm_) {
        return std::unexpected(std::format("rate limit ({} requests/min) reached", max_rpm_));
    }
    ++in_flight_;
    rpm_window_.push_back(now);
    return Lease(this);
}

void RequestGuard::release() {
    std::scoped_lock lk(mu_);
    if (in_flight_ > 0) --in_flight_;
}

SlotWaitStatus RequestGuard::wait_provider_slot(
    std::string_view provider_id,
    int max_rpm,
    const std::atomic<bool>* cancelled,
    int window_sec) {
    if (max_rpm <= 0) return SlotWaitStatus::Acquired;
    const auto win_dur = std::chrono::seconds(std::max(1, window_sec));
    const std::string key(provider_id);

    std::unique_lock lk(mu_);
    if (balance_exhausted_.contains(key)) {
        return SlotWaitStatus::BalanceExhausted;
    }
    auto& q = rate_queues_[key];
    q.last_max_rpm = max_rpm;

    const auto erase_ticket = [&](std::uint64_t ticket) {
        auto it = std::find(q.wait_tickets.begin(), q.wait_tickets.end(), ticket);
        if (it != q.wait_tickets.end()) q.wait_tickets.erase(it);
    };

    const std::uint64_t my_ticket = ++q.next_ticket;
    q.wait_tickets.push_back(my_ticket);
    const auto wait_start = std::chrono::steady_clock::now();
    bool counted_wait = false;

    while (true) {
        if (cancelled && cancelled->load()) {
            erase_ticket(my_ticket);
            queue_cv_.notify_all();
            return SlotWaitStatus::Cancelled;
        }
        if (balance_exhausted_.contains(key)) {
            erase_ticket(my_ticket);
            queue_cv_.notify_all();
            return SlotWaitStatus::BalanceExhausted;
        }

        const auto now = std::chrono::steady_clock::now();
        while (!q.window.empty() && now - q.window.front() >= win_dur) {
            q.window.pop_front();
        }

        const bool my_turn = !q.wait_tickets.empty() && q.wait_tickets.front() == my_ticket;
        if (my_turn && static_cast<int>(q.window.size()) < max_rpm) {
            q.window.push_back(now);
            q.wait_tickets.pop_front();
            if (counted_wait) {
                auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - wait_start).count();
                q.total_wait_ms += waited_ms;
            }
            queue_cv_.notify_all();
            return SlotWaitStatus::Acquired;
        }

        if (!counted_wait) {
            counted_wait = true;
            ++q.total_waits;
        }

        auto wake_at = now + std::chrono::milliseconds(100);
        if (my_turn && !q.window.empty()) {
            auto slot_free = q.window.front() + win_dur + std::chrono::milliseconds(5);
            if (slot_free < wake_at) wake_at = slot_free;
        }
        queue_cv_.wait_until(lk, wake_at);
    }
}

std::vector<ProviderQueueSnapshot> RequestGuard::queue_snapshot(int window_sec) const {
    const auto win_dur = std::chrono::seconds(std::max(1, window_sec));
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lk(mu_);
    std::vector<ProviderQueueSnapshot> out;
    out.reserve(rate_queues_.size());
    for (const auto& [pid, q] : rate_queues_) {
        int active = 0;
        for (auto it = q.window.rbegin(); it != q.window.rend(); ++it) {
            if (now - *it < win_dur) ++active;
            else break;
        }
        ProviderQueueSnapshot snap;
        snap.provider_id = pid;
        snap.max_rpm = q.last_max_rpm;
        snap.window_count = active;
        snap.queued = static_cast<int>(q.wait_tickets.size());
        snap.total_waits = q.total_waits;
        snap.avg_wait_ms = q.total_waits > 0 ? (q.total_wait_ms / static_cast<std::int64_t>(q.total_waits)) : 0;
        out.push_back(std::move(snap));
    }
    return out;
}

bool is_insufficient_balance_error(int status, std::string_view error_text) noexcept {
    if (status == 402) return true;
    if (status != 400 && status != 401 && status != 403 && status != 429) return false;
    std::string low = to_lower_ascii(error_text);
    static constexpr std::array<std::string_view, 22> kBalancePatterns = {
        "insufficient_balance",
        "insufficient balance",
        "insufficient_quota",
        "insufficient quota",
        "insufficient_credits",
        "insufficient credits",
        "insufficient_credit",
        "insufficient credit",
        "insufficient_funds",
        "insufficient funds",
        "out of credits",
        "no credits",
        "credit balance",
        "balance is too low",
        "balance too low",
        "low balance",
        "zero balance",
        "not enough credits",
        "not enough balance",
        "payment_required",
        "payment required",
        "exceeded your current quota",
    };
    for (auto pat : kBalancePatterns) {
        if (low.find(pat) != std::string::npos) return true;
    }
    if (low.find("billing") != std::string::npos &&
        (low.find("limit") != std::string::npos || low.find("exhaust") != std::string::npos ||
         low.find("balance") != std::string::npos || low.find("credit") != std::string::npos)) {
        return true;
    }
    if ((low.find("top up") != std::string::npos || low.find("add funds") != std::string::npos ||
         low.find("add credits") != std::string::npos || low.find("recharge") != std::string::npos) &&
        (low.find("balance") != std::string::npos || low.find("credit") != std::string::npos ||
         low.find("account") != std::string::npos)) {
        return true;
    }
    return false;
}

bool RequestGuard::allow_provider(std::string_view provider_id) {
    std::scoped_lock lk(mu_);
    if (balance_exhausted_.contains(provider_id)) {
        return false;
    }
    auto it = breakers_.find(provider_id);
    if (it == breakers_.end()) return true;
    auto& b = it->second;
    if (b.state == BreakerState::Closed) return true;
    const auto now = std::chrono::steady_clock::now();
    if (b.state == BreakerState::Open) {
        if (now - b.opened_at >= kBreakerCooldown && !b.probe_in_flight) {
            b.state = BreakerState::HalfOpen;
            b.probe_in_flight = true;
            return true;
        }
        return false;
    }
    // HalfOpen: allow only one probe in flight
    if (!b.probe_in_flight) {
        b.probe_in_flight = true;
        return true;
    }
    return false;
}

void RequestGuard::record_success(std::string_view provider_id) {
    std::scoped_lock lk(mu_);
    auto& b = breakers_[std::string(provider_id)];
    b.state = BreakerState::Closed;
    b.failures = 0;
    b.probe_in_flight = false;
    b.last_error.clear();
}

void RequestGuard::record_failure(std::string_view provider_id, std::string error) {
    std::scoped_lock lk(mu_);
    auto& b = breakers_[std::string(provider_id)];
    b.probe_in_flight = false;
    b.last_error = std::move(error);
    ++b.failures;
    if (b.state == BreakerState::HalfOpen || b.failures >= kBreakerFailureThreshold) {
        b.state = BreakerState::Open;
        b.opened_at = std::chrono::steady_clock::now();
    }
}

void RequestGuard::record_neutral(std::string_view provider_id) {
    std::scoped_lock lk(mu_);
    if (auto it = breakers_.find(provider_id); it != breakers_.end()) {
        it->second.probe_in_flight = false;
    }
}

void RequestGuard::mark_balance_exhausted(
    std::string_view provider_id, std::string error, std::string switched_to_ref) {
    {
        std::scoped_lock lk(mu_);
        auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count();
        auto& st = balance_exhausted_[std::string(provider_id)];
        st.provider_id = std::string(provider_id);
        st.error = std::move(error);
        if (!switched_to_ref.empty()) st.switched_to_ref = std::move(switched_to_ref);
        if (st.triggered_at_ms == 0) st.triggered_at_ms = now_ms;
    }
    queue_cv_.notify_all();
}

void RequestGuard::set_balance_switched_to(std::string_view provider_id, std::string switched_to_ref) {
    if (switched_to_ref.empty()) return;
    std::scoped_lock lk(mu_);
    if (auto it = balance_exhausted_.find(provider_id); it != balance_exhausted_.end()) {
        it->second.switched_to_ref = std::move(switched_to_ref);
    }
}

bool RequestGuard::is_balance_exhausted(std::string_view provider_id) const {
    std::scoped_lock lk(mu_);
    return balance_exhausted_.contains(provider_id);
}

void RequestGuard::clear_balance_exhausted(std::string_view provider_id) {
    {
        std::scoped_lock lk(mu_);
        if (provider_id.empty()) {
            balance_exhausted_.clear();
        } else if (auto it = balance_exhausted_.find(provider_id); it != balance_exhausted_.end()) {
            balance_exhausted_.erase(it);
        }
    }
    queue_cv_.notify_all();
}

std::vector<BalanceExhaustedState> RequestGuard::balance_exhausted_snapshot() const {
    std::scoped_lock lk(mu_);
    std::vector<BalanceExhaustedState> out;
    out.reserve(balance_exhausted_.size());
    for (const auto& [_, st] : balance_exhausted_) {
        out.push_back(st);
    }
    return out;
}

void RequestGuard::reset_breakers() {
    {
        std::scoped_lock lk(mu_);
        breakers_.clear();
        balance_exhausted_.clear();
    }
    queue_cv_.notify_all();
}

std::vector<ProviderHealth> RequestGuard::snapshot(const std::vector<std::string>& provider_ids) const {
    std::scoped_lock lk(mu_);
    std::vector<ProviderHealth> out;
    out.reserve(provider_ids.size());
    for (const auto& id : provider_ids) {
        ProviderHealth h{.provider_id = id};
        if (auto it = breakers_.find(id); it != breakers_.end()) {
            h.state = it->second.state;
            h.consecutive_failures = it->second.failures;
            h.last_error = it->second.last_error;
        }
        if (auto bit = balance_exhausted_.find(id); bit != balance_exhausted_.end()) {
            h.balance_exhausted = true;
            h.balance_switched_to = bit->second.switched_to_ref;
            if (h.last_error.empty()) h.last_error = bit->second.error;
        }
        out.push_back(std::move(h));
    }
    return out;
}

ModelIndex::ModelIndex(const Config& cfg)
    : prefix_(cfg.antigravity.model_prefix),
      unlock_orchestrator_(cfg.antigravity.unlock_orchestrator) {
    auto put = [&](std::string_view key, const ResolvedTarget& target) {
        std::string k = to_lower_ascii(trim_ascii(key));
        if (k.empty() || catalog_.contains(k)) return;
        catalog_.emplace(std::move(k), target);
    };

    // Pass 1: fully-qualified provider/model refs win over ambiguous bare IDs
    for (const auto& p : cfg.providers) {
        if (!p.enabled) continue;
        for (const auto& m : p.models) {
            if (!m.enabled) continue;
            ResolvedTarget t{.provider = p, .model = m, .ref = p.id + "/" + m.id};
            put(t.ref, t);
        }
    }
    // Pass 2: bare model IDs and aliases
    for (const auto& p : cfg.providers) {
        if (!p.enabled) continue;
        for (const auto& m : p.models) {
            if (!m.enabled) continue;
            ResolvedTarget t{.provider = p, .model = m, .ref = p.id + "/" + m.id};
            put(m.id, t);
            if (!m.alias.empty()) put(m.alias, t);
        }
    }
    // Pass 3: strip optional "models/" prefix
    for (const auto& p : cfg.providers) {
        if (!p.enabled) continue;
        for (const auto& m : p.models) {
            if (!m.enabled) continue;
            std::string low = to_lower_ascii(m.id);
            if (low.starts_with("models/")) {
                ResolvedTarget t{.provider = p, .model = m, .ref = p.id + "/" + m.id};
                put(low.substr(7), t);
            }
        }
    }
}

std::string ModelIndex::clean_requested_model(std::string_view raw) const {
    std::string s = trim_ascii(raw);
    if (lookup_target(catalog_, s).has_value()) return s;
    if (s.starts_with("models/")) {
        s = s.substr(7);
        if (lookup_target(catalog_, s).has_value()) return s;
    }
    if (!prefix_.empty() && s.starts_with(prefix_)) {
        s = s.substr(prefix_.size());
    }
    return trim_ascii(s);
}

std::optional<ResolvedTarget> ModelIndex::resolve_explicit(std::string_view requested_model) const {
    std::string key = clean_requested_model(requested_model);
    if (key.empty()) return std::nullopt;
    return lookup_target(catalog_, key);
}

bool ModelIndex::is_explicitly_configured(std::string_view requested_model) const {
    if (resolve_explicit(requested_model).has_value()) return true;
    return unlock_orchestrator_ && is_orchestrator_placeholder(clean_requested_model(requested_model));
}

std::pair<std::string, std::string> split_model_effort_suffix(
    const ModelIndex& index, std::string_view requested_model) {
    std::string raw = trim_ascii(requested_model);
    if (index.resolve_explicit(raw).has_value()) {
        return {raw, ""};
    }
    auto at = raw.rfind('@');
    if (at == std::string::npos || at == 0 || at + 1 >= raw.size()) {
        return {raw, ""};
    }
    std::string suffix = to_lower_ascii(raw.substr(at + 1));
    if (!is_known_effort_suffix(suffix)) {
        return {raw, ""};
    }
    std::string base = raw.substr(0, at);
    return {base, suffix};
}

bool is_orchestrator_placeholder(std::string_view model) {
    std::string l = to_lower_ascii(trim_ascii(model));
    return l == "gemini-pro-coordinator" || l == "gemini-pro-orchestrator" ||
           l.starts_with("gemini-pro-orchestrator-");
}

std::string detect_tier_key(std::string_view model) {
    std::string l = to_lower_ascii(trim_ascii(model));
    if (l == "flash_lite" || l == "flash-lite" || l == "byom-lite" ||
        (l.starts_with("gemini-") && (l.find("flash-lite") != std::string::npos || l.find("flash_lite") != std::string::npos))) {
        return "flash_lite";
    }
    if (l == "flash" || l == "byom-fast" || l == "fast" ||
        (l.starts_with("gemini-") && l.find("flash") != std::string::npos)) {
        return "flash";
    }
    if (l == "pro" || l == "byom-pro" || l == "deep" || l == "max" ||
        (l.starts_with("gemini-") &&
         (l.find("-pro") != std::string::npos || l.find("neon") != std::string::npos ||
          l.find("carbon") != std::string::npos || l.find("argon") != std::string::npos))) {
        return "pro";
    }
    return {};
}

std::expected<RoutePlan, std::string> resolve_route(
    const Config& cfg,
    const ModelIndex& index,
    const ResolveContext& ctx,
    RequestGuard* guard) {

    if (index.empty()) {
        return std::unexpected("no enabled custom providers or models configured");
    }

    const auto& catalog = index.catalog();
    std::string req_clean = index.clean_requested_model(ctx.requested_model);

    std::string subagent_mode = normalize_subagent_mode(ctx.signals.subagent_mode);
    if (subagent_mode.empty() && ctx.is_bridged_subagent) {
        subagent_mode = ctx.bridged_subagent_type.empty() ? "self" : normalize_subagent_mode(ctx.bridged_subagent_type);
    }
    const bool is_subagent = !subagent_mode.empty() || ctx.is_bridged_subagent;

    std::optional<ResolvedTarget> primary;
    std::string subagent_effort;

    // 1. Explicit bridged subagent target (e.g. parent explicitly passed a custom model to invoke_subagent)
    if (ctx.is_bridged_subagent && !ctx.bridged_model_ref.empty()) {
        auto [bmodel, beffort] = split_model_effort_suffix(index, ctx.bridged_model_ref);
        if (auto t = lookup_target(catalog, bmodel); t) {
            t->reason = "subagent:explicit";
            if (!beffort.empty()) {
                t->effort_override = beffort;
            } else if (!cfg.routing.subagents.default_effort.empty()) {
                t->effort_override = cfg.routing.subagents.default_effort;
            }
            primary = *t;
        }
    }

    // 2. Background utility guard (conversation title, flash_lite helper)
    bool background = !is_subagent && cfg.routing.background_guard && is_background_utility_request(req_clean, ctx.signals);
    if (!primary && background) {
        if (auto t = lookup_target(catalog, cfg.routing.background_model); t) {
            t->reason = "background-guard";
            t->effort_override = cfg.routing.background_effort.empty() ? "minimal" : cfg.routing.background_effort;
            primary = *t;
        }
    }

    // 3. First-class Subagent Routing: per-mode override, then Force-All-Subagents master switch!
    if (!primary && is_subagent) {
        if (auto per = lookup_per_mode_route(cfg, subagent_mode); per) {
            subagent_effort = per->effort;
            if (!per->model.empty()) {
                if (auto t = lookup_target(catalog, per->model); t) {
                    t->reason = "subagent:" + subagent_mode;
                    t->effort_override = per->effort;
                    primary = *t;
                }
            }
        }
        if (!primary && cfg.routing.subagents.force_all_subagents) {
            if (!cfg.routing.subagents.default_model.empty()) {
                if (auto t = lookup_target(catalog, cfg.routing.subagents.default_model); t) {
                    t->reason = "subagent:force-all";
                    t->effort_override = subagent_effort.empty() ? cfg.routing.subagents.default_effort : subagent_effort;
                    primary = *t;
                }
            }
            if (!primary) {
                if (auto t = lookup_target(catalog, cfg.routing.default_model); t) {
                    t->reason = "subagent:force-all";
                    t->effort_override = subagent_effort.empty() ? cfg.routing.subagents.default_effort : subagent_effort;
                    primary = *t;
                } else if (auto first = first_enabled_model(cfg); first) {
                    first->reason = "subagent:force-all";
                    first->effort_override = subagent_effort.empty() ? cfg.routing.subagents.default_effort : subagent_effort;
                    primary = *first;
                }
            }
        }
    }

    // 4. Direct explicit lookup by provider/model, id, or alias
    if (!primary && !req_clean.empty()) {
        if (auto t = lookup_target(catalog, req_clean); t) {
            t->reason = "direct";
            primary = *t;
        }
    }

    // 5. Opt-in Orchestrator placeholder
    if (!primary && cfg.antigravity.unlock_orchestrator && is_orchestrator_placeholder(req_clean)) {
        for (const auto& p : cfg.providers) {
            if (!p.enabled) continue;
            for (const auto& m : p.models) {
                if (!m.enabled || !m.allows_role("orchestrator")) continue;
                if (auto t = lookup_target(catalog, p.id + "/" + m.id); t) {
                    t->reason = "orchestrator-placeholder";
                    if (m.reasoning) {
                        t->effort_override = m.thinking.default_level.empty() ? "high" : m.thinking.default_level;
                    }
                    primary = *t;
                    break;
                }
            }
            if (primary) break;
        }
    }

    // 6. Tier map routing
    if (!primary) {
        if (std::string tier = detect_tier_key(req_clean); !tier.empty()) {
            if (auto it = cfg.routing.tier_map.find(tier); it != cfg.routing.tier_map.end() && !it->second.empty()) {
                if (auto t = lookup_target(catalog, it->second); t) {
                    t->reason = "tier:" + tier;
                    primary = *t;
                }
            }
        }
    }

    // 7. Default route
    if (!primary) {
        if (auto t = lookup_target(catalog, cfg.routing.default_model); t) {
            t->reason = "default";
            primary = *t;
        } else if (auto first = first_enabled_model(cfg); first) {
            primary = *first;
        }
    }

    if (!primary) {
        return std::unexpected(std::format("could not resolve target model for '{}'", ctx.requested_model));
    }

    if (!subagent_effort.empty() && primary->effort_override.empty()) {
        primary->effort_override = subagent_effort;
    }

    // 8. Multimodal auto-reroute
    bool needs_img = ctx.signals.has_image && !primary->model.supports_media("image");
    bool needs_vid = ctx.signals.has_video && !primary->model.supports_media("video");
    if (cfg.routing.multimodal_auto_route && (needs_img || needs_vid)) {
        if (auto mm = lookup_target(catalog, cfg.routing.multimodal_model); mm) {
            if ((!ctx.signals.has_image || mm->model.supports_media("image")) &&
                (!ctx.signals.has_video || mm->model.supports_media("video"))) {
                mm->reason = "multimodal-reroute";
                mm->effort_override = primary->effort_override;
                primary = *mm;
            }
        }
    }

    primary->subagent_mode = subagent_mode;

    // 9. Build ordered fallback chain
    std::vector<ResolvedTarget> fallbacks;
    if (cfg.routing.fallback_enabled) {
        std::set<std::string> seen{primary->ref};
        auto consider = [&](std::string_view ref) {
            auto t = lookup_target(catalog, ref);
            if (!t || seen.contains(t->ref)) return;
            if (ctx.signals.has_video && !t->model.supports_media("video")) return;
            if (ctx.signals.has_image && !t->model.supports_media("image")) return;
            seen.insert(t->ref);
            t->reason = "fallback";
            t->subagent_mode = subagent_mode;
            if (t->effort_override.empty()) t->effort_override = primary->effort_override;
            fallbacks.push_back(std::move(*t));
        };
        for (const auto& ref : cfg.routing.fallback_order) consider(ref);
        for (const auto& p : cfg.providers) {
            if (!p.enabled) continue;
            for (const auto& m : p.models) {
                if (m.enabled) consider(p.id + "/" + m.id);
            }
        }
    }

    // Circuit-breaker / sticky insufficient-balance promotion if primary provider is currently blocked
    if (guard && !guard->allow_provider(primary->provider.id) && !fallbacks.empty()) {
        const bool bal_exhausted = guard->is_balance_exhausted(primary->provider.id);
        std::size_t pick = static_cast<std::size_t>(-1);
        for (std::size_t i = 0; i < fallbacks.size(); ++i) {
            if (guard->allow_provider(fallbacks[i].provider.id)) {
                pick = i;
                break;
            }
        }
        if (pick == static_cast<std::size_t>(-1) && bal_exhausted) {
            // During an upstream 503 burst the healthy fallback's circuit breaker may be open,
            // but we must still prefer it over a known balance-exhausted primary.
            for (std::size_t i = 0; i < fallbacks.size(); ++i) {
                if (!guard->is_balance_exhausted(fallbacks[i].provider.id)) {
                    pick = i;
                    break;
                }
            }
        }
        if (pick != static_cast<std::size_t>(-1)) {
            ResolvedTarget old_primary = *primary;
            primary = fallbacks[pick];
            primary->reason = bal_exhausted ? "balance-failover" : "breaker-failover";
            if (primary->subagent_mode.empty()) primary->subagent_mode = old_primary.subagent_mode;
            if (primary->effort_override.empty()) primary->effort_override = old_primary.effort_override;
            fallbacks.erase(fallbacks.begin() + static_cast<std::ptrdiff_t>(pick));
            if (!bal_exhausted) {
                fallbacks.push_back(std::move(old_primary));
            }
        }
        if (bal_exhausted) {
            std::erase_if(fallbacks, [&](const ResolvedTarget& fb) {
                return guard->is_balance_exhausted(fb.provider.id);
            });
        }
    }

    // Compaction effort & cache policy
    if (ctx.signals.is_compaction) {
        std::string comp = trim_ascii(cfg.routing.compaction_effort);
        if (comp.empty() && cfg.routing.background_guard) comp = trim_ascii(cfg.routing.background_effort);
        if (comp.empty()) comp = "minimal";
        primary->effort_override = !primary->model.compaction_effort.empty() ? primary->model.compaction_effort : comp;
        for (auto& fb : fallbacks) {
            fb.effort_override = !fb.model.compaction_effort.empty() ? fb.model.compaction_effort : comp;
        }
    }

    primary->skip_cache = ctx.signals.is_compaction || background;
    for (auto& fb : fallbacks) fb.skip_cache = primary->skip_cache;

    return RoutePlan{.primary = std::move(*primary), .fallbacks = std::move(fallbacks)};
}

std::optional<RoutePlan> resolve_cloudcode_subagent_override(
    const Config& cfg,
    const ModelIndex& index,
    const ResolveContext& ctx,
    RequestGuard* guard) {

    if (index.empty() || !cfg.routing.subagents.intercept_cloudcode_subagents) {
        return std::nullopt;
    }

    std::string mode = normalize_subagent_mode(ctx.signals.subagent_mode);
    if (mode.empty() && ctx.is_bridged_subagent) {
        mode = ctx.bridged_subagent_type.empty() ? "self" : normalize_subagent_mode(ctx.bridged_subagent_type);
    }

    const bool has_explicit_bridge = ctx.is_bridged_subagent && !ctx.bridged_model_ref.empty();
    const bool has_per_mode = !mode.empty() && lookup_per_mode_route(cfg, mode).has_value() &&
                              !lookup_per_mode_route(cfg, mode)->model.empty();
    const bool force_all = cfg.routing.subagents.force_all_subagents && (!mode.empty() || ctx.is_bridged_subagent);

    if (!has_explicit_bridge && !has_per_mode && !force_all) {
        return std::nullopt;
    }

    auto plan = resolve_route(cfg, index, ctx, guard);
    if (!plan) return std::nullopt;
    return *plan;
}

std::optional<RoutePlan> resolve_cloudcode_quota_fallback(
    const Config& cfg,
    const ModelIndex& index,
    const ResolveContext& ctx,
    RequestGuard* guard) {

    if (index.empty() || !cfg.routing.cloudcode_quota_fallback) {
        return std::nullopt;
    }

    auto try_pick = [&](std::string_view sel) -> std::optional<ResolvedTarget> {
        std::string trimmed = trim_ascii(sel);
        if (trimmed.empty()) return std::nullopt;
        return index.resolve_explicit(trimmed);
    };

    std::optional<ResolvedTarget> primary = try_pick(cfg.routing.cloudcode_quota_fallback_model);
    if (!primary) primary = try_pick(cfg.routing.subagents.default_model);
    if (!primary) primary = try_pick(cfg.routing.default_model);
    if (!primary) {
        for (const auto& [ref, tgt] : index.catalog()) {
            (void)ref;
            if (tgt.provider.enabled && tgt.model.enabled) {
                primary = tgt;
                break;
            }
        }
    }
    if (!primary) return std::nullopt;

    primary->reason = "quota-fallback";
    std::string effort = trim_ascii(cfg.routing.cloudcode_quota_fallback_effort);
    if (effort.empty()) effort = trim_ascii(cfg.routing.subagents.default_effort);
    if (effort.empty() && primary->model.reasoning) effort = trim_ascii(primary->model.thinking.default_level);
    if (!effort.empty() && primary->model.reasoning) {
        primary->effort_override = effort;
    }

    std::vector<ResolvedTarget> fallbacks;
    if (cfg.routing.fallback_enabled) {
        for (const auto& fb_sel : cfg.routing.fallback_order) {
            auto fb = try_pick(fb_sel);
            if (!fb || fb->ref == primary->ref) continue;
            bool dup = false;
            for (const auto& ex : fallbacks) {
                if (ex.ref == fb->ref) { dup = true; break; }
            }
            if (dup) continue;
            fb->reason = "quota-fallback:backup";
            if (!effort.empty() && fb->model.reasoning) fb->effort_override = effort;
            fallbacks.push_back(std::move(*fb));
        }
        // Also add any other enabled custom models as secondary safety fallbacks
        for (const auto& [ref, tgt] : index.catalog()) {
            (void)ref;
            if (!tgt.provider.enabled || !tgt.model.enabled || tgt.ref == primary->ref) continue;
            bool dup = false;
            for (const auto& ex : fallbacks) {
                if (ex.ref == tgt.ref) { dup = true; break; }
            }
            if (dup) continue;
            ResolvedTarget fb = tgt;
            fb.reason = "quota-fallback:backup";
            if (!effort.empty() && fb.model.reasoning) fb.effort_override = effort;
            fallbacks.push_back(std::move(fb));
        }
    }

    if (guard && !guard->allow_provider(primary->provider.id)) {
        const bool bal_exhausted = guard->is_balance_exhausted(primary->provider.id);
        for (std::size_t i = 0; i < fallbacks.size(); ++i) {
            if (guard->allow_provider(fallbacks[i].provider.id)) {
                auto old_primary = std::move(*primary);
                primary = std::move(fallbacks[i]);
                primary->reason = bal_exhausted ? "quota-fallback:balance-failover" : "quota-fallback:breaker";
                if (primary->effort_override.empty()) primary->effort_override = old_primary.effort_override;
                fallbacks.erase(fallbacks.begin() + static_cast<std::ptrdiff_t>(i));
                if (!bal_exhausted) {
                    fallbacks.push_back(std::move(old_primary));
                }
                break;
            }
        }
        if (bal_exhausted) {
            std::erase_if(fallbacks, [&](const ResolvedTarget& fb) {
                return guard->is_balance_exhausted(fb.provider.id);
            });
        }
    }

    if (ctx.signals.is_compaction) {
        std::string comp = trim_ascii(cfg.routing.compaction_effort);
        if (comp.empty() && cfg.routing.background_guard) comp = trim_ascii(cfg.routing.background_effort);
        if (comp.empty()) comp = "minimal";
        primary->effort_override = !primary->model.compaction_effort.empty() ? primary->model.compaction_effort : comp;
        for (auto& fb : fallbacks) {
            fb.effort_override = !fb.model.compaction_effort.empty() ? fb.model.compaction_effort : comp;
        }
        primary->skip_cache = true;
        for (auto& fb : fallbacks) fb.skip_cache = true;
    }

    return RoutePlan{.primary = std::move(*primary), .fallbacks = std::move(fallbacks)};
}

}  // namespace agycm
