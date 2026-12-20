// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/monitor.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace agycm {

namespace {

constexpr std::size_t kMaxChats = 32;
constexpr std::size_t kMaxReasoningBytes = 32u * 1024u;
constexpr std::size_t kMaxRecentCompletions = 512;
constexpr std::size_t kMaxChatRecentCompletions = 128;
constexpr std::size_t kMaxSamples = 4096;

double round2(double v) {
    if (!std::isfinite(v)) return 0.0;
    return std::round(v * 100.0) / 100.0;
}

std::int64_t wall_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void accumulate_text(std::string_view text, std::uint64_t& ascii_bytes, std::uint64_t& non_ascii_chars) {
    for (const unsigned char c : text) {
        if (c < 0x80) ++ascii_bytes;
        else if ((c & 0xC0) != 0x80) ++non_ascii_chars;
    }
}

std::uint64_t estimated_tokens(std::uint64_t ascii_bytes, std::uint64_t non_ascii_chars) {
    return (ascii_bytes + 3u) / 4u + non_ascii_chars;
}

void trim_reasoning(std::string& text) {
    if (text.size() <= kMaxReasoningBytes) return;
    std::size_t cut = text.size() - kMaxReasoningBytes;
    // Keep the tail aligned to a UTF-8 code point boundary.
    while (cut < text.size() && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) ++cut;
    text.erase(0, cut);
}

}  // namespace

struct TrafficMonitor::Impl {
    struct TimedDouble {
        Clock::time_point at;
        double value = 0.0;
    };
    struct RatePeakSample {
        Clock::time_point at;
        double recent_tps = 0.0;
        double live_tps = 0.0;
    };

    struct ImageEvent {
        Clock::time_point at;
        int count = 0;
    };

    struct Completion {
        Clock::time_point at;
        bool ok = false;
        int output_tokens = 0;
        int reasoning_tokens = 0;
        std::int64_t latency_ms = 0;
        std::int64_t ttft_ms = 0;
        std::int64_t decode_ms = 0;
    };

    struct Stats {
        std::uint64_t requests = 0;
        std::uint64_t ok = 0;
        std::uint64_t failed = 0;
        std::uint64_t input_tokens = 0;
        std::uint64_t output_tokens = 0;
        std::uint64_t reasoning_tokens = 0;
        std::uint64_t cache_read_tokens = 0;
        std::uint64_t images_total = 0;
        double ttft_sum_ms = 0.0;
        std::uint64_t ttft_count = 0;
        double ttft_max_ms = 0.0;
        double latency_sum_ms = 0.0;
        std::uint64_t latency_count = 0;
        double decode_ms_sum = 0.0;
        std::uint64_t decode_count = 0;
        std::deque<TimedDouble> ttft_samples;
        std::deque<ImageEvent> images;
        std::deque<Completion> completions;
    };

    struct ChatState {
        std::string id;
        Stats stats;
        std::string selected_model;
        std::string working_target_ref;
        std::string working_model;
        std::string working_model_name;
        std::string working_provider;
        std::string working_provider_name;
        std::string route_reason;
        std::string reasoning;
        bool reasoning_active = false;
        std::int64_t reasoning_updated_ms = 0;
        std::int64_t last_activity_ms = 0;
        Clock::time_point last_activity = Clock::now();
    };

    struct ActiveRequest {
        RequestHandle handle;
        std::string requested_model;
        std::string target_ref;
        std::string model_id;
        std::string model_name;
        std::string provider_id;
        std::string provider_name;
        std::string route_reason;
        bool stream = false;
        Clock::time_point started = Clock::now();
        std::optional<Clock::time_point> first_token_at;
        std::int64_t ttft_ms = 0;
        std::uint64_t ascii_bytes = 0;
        std::uint64_t non_ascii_chars = 0;
        std::uint64_t reasoning_ascii_bytes = 0;
        std::uint64_t reasoning_non_ascii_chars = 0;
        int images_sent = 0;
        bool had_reasoning = false;
    };

    mutable std::mutex mu;
    Clock::time_point started_at = Clock::now();
    std::uint64_t next_id = 1;
    Stats global;
    std::map<std::string, ChatState, std::less<>> chats;
    std::map<std::uint64_t, ActiveRequest> active;

    std::deque<RatePeakSample> rate_peak_samples; // 60s sampling, bounded to 31 days
    Clock::time_point last_rate_peak_sample = {};
    double peak_recent_tps_all_time = 0.0;

    static void prune_stats(Stats& s, Clock::time_point now, std::size_t max_completions) {
        const auto cutoff = now - std::chrono::seconds(60);
        while (!s.ttft_samples.empty() &&
               (s.ttft_samples.front().at < cutoff || s.ttft_samples.size() > kMaxSamples)) {
            s.ttft_samples.pop_front();
        }
        while (!s.images.empty() &&
               (s.images.front().at < cutoff || s.images.size() > kMaxSamples)) {
            s.images.pop_front();
        }
        while (!s.completions.empty() &&
               (s.completions.front().at < cutoff || s.completions.size() > max_completions)) {
            s.completions.pop_front();
        }
    }

    void prune_all_locked(Clock::time_point now) {
        prune_stats(global, now, kMaxRecentCompletions);
        for (auto& [_, chat] : chats) prune_stats(chat.stats, now, kMaxChatRecentCompletions);
    }

    bool chat_has_active_locked(std::string_view chat_id) const {
        for (const auto& [_, req] : active) {
            if (req.handle.chat_id == chat_id) return true;
        }
        return false;
    }

    bool chat_has_active_reasoning_locked(std::string_view chat_id) const {
        for (const auto& [_, req] : active) {
            if (req.handle.chat_id == chat_id && req.had_reasoning) return true;
        }
        return false;
    }

    ChatState& ensure_chat_locked(std::string_view raw_chat_id, Clock::time_point now) {
        std::string chat_id = raw_chat_id.empty() ? std::string("unscoped") : std::string(raw_chat_id);
        if (auto it = chats.find(chat_id); it != chats.end()) return it->second;
        if (chats.size() >= kMaxChats) {
            auto victim = chats.end();
            for (auto it = chats.begin(); it != chats.end(); ++it) {
                if (chat_has_active_locked(it->first)) continue;
                if (victim == chats.end() || it->second.last_activity < victim->second.last_activity) victim = it;
            }
            if (victim != chats.end()) chats.erase(victim);
        }
        ChatState state;
        state.id = chat_id;
        state.last_activity = now;
        state.last_activity_ms = wall_now_ms();
        auto [it, _] = chats.emplace(chat_id, std::move(state));
        return it->second;
    }

    double live_tokens_locked(std::string_view only_chat, Clock::time_point now) const {
        double sum = 0.0;
        for (const auto& [_, req] : active) {
            if (!only_chat.empty() && req.handle.chat_id != only_chat) continue;
            if (!req.first_token_at) continue;
            const std::uint64_t tokens = estimated_tokens(req.ascii_bytes, req.non_ascii_chars);
            if (tokens == 0) continue;
            const double elapsed_s = std::max(
                0.25,
                std::chrono::duration<double>(now - *req.first_token_at).count());
            sum += static_cast<double>(tokens) / elapsed_s;
        }
        return sum;
    }

    int active_count_locked(std::string_view only_chat) const {
        if (only_chat.empty()) return static_cast<int>(active.size());
        int count = 0;
        for (const auto& [_, req] : active) {
            if (req.handle.chat_id == only_chat) ++count;
        }
        return count;
    }

    void note_rate_peak_sample_locked(Clock::time_point now, double recent_tps) {
        if (recent_tps > peak_recent_tps_all_time) peak_recent_tps_all_time = recent_tps;
        if (last_rate_peak_sample.time_since_epoch().count() != 0 &&
            now - last_rate_peak_sample < std::chrono::seconds(60)) {
            // update last sample if this is higher
            if (!rate_peak_samples.empty() && recent_tps > rate_peak_samples.back().recent_tps) {
                rate_peak_samples.back().recent_tps = recent_tps;
            }
            return;
        }
        last_rate_peak_sample = now;
        rate_peak_samples.push_back(RatePeakSample{now, recent_tps});
        const auto cutoff = now - std::chrono::days(31);
        while (!rate_peak_samples.empty() && rate_peak_samples.front().at < cutoff) rate_peak_samples.pop_front();
    }

    double peak_recent_tps_window_locked(Clock::time_point now, std::chrono::seconds window) const {
        const auto cutoff = now - window;
        double peak = 0.0;
        for (const auto& s : rate_peak_samples) {
            if (s.at >= cutoff && s.recent_tps > peak) peak = s.recent_tps;
        }
        return peak;
    }

    JsonValue stats_json_locked(
        Stats& s,
        Clock::time_point now,
        double window_s,
        int active_count,
        double live_tokens_per_sec) {
        double ttft60_sum = 0.0;
        double ttft60_max = 0.0;
        for (const auto& sample : s.ttft_samples) {
            ttft60_sum += sample.value;
            if (sample.value > ttft60_max) ttft60_max = sample.value;
        }
        const double ttft60 = s.ttft_samples.empty()
                                  ? 0.0
                                  : ttft60_sum / static_cast<double>(s.ttft_samples.size());

        double images60 = 0.0;
        for (const auto& ev : s.images) images60 += static_cast<double>(ev.count);

        std::uint64_t out60 = 0;
        std::uint64_t req60 = 0;
        double decode_ms = 0.0;
        std::uint64_t decode_out = 0;
        for (const auto& c : s.completions) {
            ++req60;
            out60 += static_cast<std::uint64_t>(std::max(0, c.output_tokens));
            if (c.ok && c.decode_ms > 0 && c.output_tokens > 0) {
                decode_ms += static_cast<double>(c.decode_ms);
                decode_out += static_cast<std::uint64_t>(c.output_tokens);
            }
        }

        const double ttft_avg = s.ttft_count > 0
                                    ? s.ttft_sum_ms / static_cast<double>(s.ttft_count)
                                    : 0.0;
        const double latency_avg = s.latency_count > 0
                                       ? s.latency_sum_ms / static_cast<double>(s.latency_count)
                                       : 0.0;
        const double recent_tokens_per_sec =
            window_s > 0.0 ? static_cast<double>(out60) / window_s : 0.0;
        const double decode_tokens_per_sec =
            decode_ms > 0.0 ? static_cast<double>(decode_out) / (decode_ms / 1000.0) : 0.0;

        (void)now;
        return JsonValue::object({
            {"active", active_count},
            {"requestsTotal", static_cast<std::int64_t>(s.requests)},
            {"requestsOk", static_cast<std::int64_t>(s.ok)},
            {"requestsFailed", static_cast<std::int64_t>(s.failed)},
            {"requestsPerMin", round2(static_cast<double>(req60) * 60.0 / window_s)},
            {"ttftAvgMs", round2(ttft_avg)},
            {"ttftAvg60sMs", round2(ttft60)},
            {"ttftMaxMs", round2(s.ttft_max_ms)},
            {"ttftMax60sMs", round2(ttft60_max)},
            {"ttftCount", static_cast<std::int64_t>(s.ttft_count)},
            {"ttftCount60s", static_cast<std::int64_t>(s.ttft_samples.size())},
            {"tokensPerSec", round2(live_tokens_per_sec)},
            {"recentTokensPerSec", round2(recent_tokens_per_sec)},
            {"decodeTokensPerSec", round2(decode_tokens_per_sec)},
            {"generatedTokensLast60s", static_cast<std::int64_t>(out60)},
            {"imagesPerMin", round2(images60 * 60.0 / window_s)},
            {"imagesLast60s", static_cast<std::int64_t>(images60)},
            {"imagesTotal", static_cast<std::int64_t>(s.images_total)},
            {"inputTokens", static_cast<std::int64_t>(s.input_tokens)},
            {"cacheReadTokens", static_cast<std::int64_t>(s.cache_read_tokens)},
            {"outputTokens", static_cast<std::int64_t>(s.output_tokens)},
            {"reasoningTokens", static_cast<std::int64_t>(s.reasoning_tokens)},
            {"latencyAvgMs", round2(latency_avg)},
        });
    }

    JsonValue active_targets_json_locked(std::string_view chat_id, Clock::time_point now) const {
        JsonArray targets;
        for (const auto& [_, req] : active) {
            if (req.handle.chat_id != chat_id) continue;
            targets.push_back(JsonValue::object({
                {"requestedModel", req.requested_model},
                {"targetRef", req.target_ref},
                {"modelId", req.model_id},
                {"modelName", req.model_name},
                {"providerId", req.provider_id},
                {"providerName", req.provider_name},
                {"routeReason", req.route_reason},
                {"stream", req.stream},
                {"ageMs", static_cast<std::int64_t>(
                              std::chrono::duration_cast<std::chrono::milliseconds>(now - req.started).count())},
                {"ttftMs", req.ttft_ms},
                {"estimatedTokens", static_cast<std::int64_t>(
                                       estimated_tokens(req.ascii_bytes, req.non_ascii_chars))},
                {"imagesSent", req.images_sent},
            }));
        }
        return JsonValue(std::move(targets));
    }

    JsonValue chat_json_locked(ChatState& chat, Clock::time_point now, double window_s, bool include_reasoning) {
        const int chat_active = active_count_locked(chat.id);
        const double chat_live = live_tokens_locked(chat.id, now);
        JsonValue out = stats_json_locked(chat.stats, now, window_s, chat_active, chat_live);
        out.set("id", chat.id);
        out.set("selectedModel", chat.selected_model);
        out.set("workingModel", chat.working_model);
        out.set("workingModelName", chat.working_model_name);
        out.set("workingTargetRef", chat.working_target_ref);
        out.set("workingProvider", chat.working_provider);
        out.set("workingProviderName", chat.working_provider_name);
        out.set("routeReason", chat.route_reason);
        out.set("lastActivityMs", chat.last_activity_ms);
        out.set("reasoningActive", chat.reasoning_active);
        out.set("reasoningBytes", static_cast<std::int64_t>(chat.reasoning.size()));
        out.set("reasoningUpdatedMs", chat.reasoning_updated_ms);
        out.set("activeTargets", active_targets_json_locked(chat.id, now));
        if (include_reasoning) out.set("reasoningText", chat.reasoning);
        return out;
    }
};

TrafficMonitor::TrafficMonitor() : impl_(std::make_unique<Impl>()) {}
TrafficMonitor::~TrafficMonitor() = default;

TrafficMonitor::RequestHandle TrafficMonitor::begin_request(
    std::string_view chat_id,
    std::string_view requested_model,
    bool stream,
    bool is_subagent) {
    const auto now = Clock::now();
    std::scoped_lock lk(impl_->mu);
    auto& chat = impl_->ensure_chat_locked(chat_id, now);
    // "Selected model" means the model chosen for the chat in Antigravity, not a
    // subagent's tier/model request. Keep the parent's selection when possible.
    if (!is_subagent || chat.selected_model.empty()) chat.selected_model = std::string(requested_model);
    chat.last_activity = now;
    chat.last_activity_ms = wall_now_ms();
    if (!impl_->chat_has_active_reasoning_locked(chat.id)) chat.reasoning_active = false;

    Impl::ActiveRequest req;
    req.handle.id = impl_->next_id++;
    req.handle.chat_id = chat.id;
    req.requested_model = std::string(requested_model);
    req.stream = stream;
    req.started = now;
    RequestHandle out = req.handle;
    impl_->active.emplace(out.id, std::move(req));
    return out;
}

void TrafficMonitor::set_target(
    const RequestHandle& handle,
    std::string_view target_ref,
    std::string_view model_id,
    std::string_view model_name,
    std::string_view provider_id,
    std::string_view provider_name,
    std::string_view route_reason) {
    const auto now = Clock::now();
    std::scoped_lock lk(impl_->mu);
    auto it = impl_->active.find(handle.id);
    if (it == impl_->active.end()) return;
    auto& req = it->second;
    req.target_ref = std::string(target_ref);
    req.model_id = std::string(model_id);
    req.model_name = std::string(model_name);
    req.provider_id = std::string(provider_id);
    req.provider_name = std::string(provider_name);
    req.route_reason = std::string(route_reason);
    if (auto cit = impl_->chats.find(req.handle.chat_id); cit != impl_->chats.end()) {
        auto& chat = cit->second;
        chat.working_target_ref = req.target_ref;
        chat.working_model = req.model_id;
        chat.working_model_name = req.model_name;
        chat.working_provider = req.provider_id;
        chat.working_provider_name = req.provider_name;
        chat.route_reason = req.route_reason;
        chat.last_activity = now;
        chat.last_activity_ms = wall_now_ms();
    }
}

void TrafficMonitor::observe_gemini_chunk(const RequestHandle& handle, const JsonValue& gemini_chunk) {
    const auto now = Clock::now();
    bool has_output = false;
    std::uint64_t ascii_bytes = 0;
    std::uint64_t non_ascii_chars = 0;
    std::uint64_t reasoning_ascii = 0;
    std::uint64_t reasoning_non_ascii = 0;
    std::string reasoning;

    if (const auto* candidates = gemini_chunk.find("candidates");
        candidates && candidates->is_array()) {
        for (const auto& cand : candidates->as_array()) {
            const auto* content = cand.find("content");
            if (!content || !content->is_object()) continue;
            const auto* parts = content->find("parts");
            if (!parts || !parts->is_array()) continue;
            for (const auto& part : parts->as_array()) {
                if (!part.is_object()) continue;
                const auto* text = part.find("text");
                if (text && text->is_string() && !text->as_string_view().empty()) {
                    has_output = true;
                    const auto sv = text->as_string_view();
                    accumulate_text(sv, ascii_bytes, non_ascii_chars);
                    const bool thought = part.find("thought") && part.find("thought")->is_bool() &&
                                         part.find("thought")->as_bool();
                    if (thought) {
                        accumulate_text(sv, reasoning_ascii, reasoning_non_ascii);
                        reasoning.append(sv);
                    }
                }
                if (const auto* fc = part.find("functionCall"); fc && fc->is_object()) {
                    has_output = true;
                    const std::string dumped = fc->dump();
                    accumulate_text(dumped, ascii_bytes, non_ascii_chars);
                }
            }
        }
    }

    if (!has_output && reasoning.empty()) return;

    std::scoped_lock lk(impl_->mu);
    auto it = impl_->active.find(handle.id);
    if (it == impl_->active.end()) return;
    auto& req = it->second;

    req.ascii_bytes += ascii_bytes;
    req.non_ascii_chars += non_ascii_chars;
    req.reasoning_ascii_bytes += reasoning_ascii;
    req.reasoning_non_ascii_chars += reasoning_non_ascii;

    auto& chat = impl_->ensure_chat_locked(req.handle.chat_id, now);
    chat.last_activity = now;
    chat.last_activity_ms = wall_now_ms();

    if (has_output && !req.first_token_at) {
        req.first_token_at = now;
        const double ttft_ms = std::chrono::duration<double, std::milli>(now - req.started).count();
        req.ttft_ms = static_cast<std::int64_t>(std::llround(std::max(0.0, ttft_ms)));
        for (Impl::Stats* stats : {&impl_->global, &chat.stats}) {
            stats->ttft_sum_ms += ttft_ms;
            ++stats->ttft_count;
            if (ttft_ms > stats->ttft_max_ms) stats->ttft_max_ms = ttft_ms;
            stats->ttft_samples.push_back(Impl::TimedDouble{now, ttft_ms});
            if (stats->ttft_samples.size() > kMaxSamples) stats->ttft_samples.pop_front();
        }
    }

    if (!reasoning.empty()) {
        if (!req.had_reasoning) {
            req.had_reasoning = true;
            if (!chat.reasoning.empty()) chat.reasoning += "\n\n";
        }
        chat.reasoning += reasoning;
        trim_reasoning(chat.reasoning);
        chat.reasoning_active = true;
        chat.reasoning_updated_ms = wall_now_ms();
    }
}

void TrafficMonitor::note_images_sent(const RequestHandle& handle, int count) {
    if (count <= 0) return;
    const auto now = Clock::now();
    std::scoped_lock lk(impl_->mu);
    auto it = impl_->active.find(handle.id);
    if (it == impl_->active.end()) return;
    auto& req = it->second;
    req.images_sent += count;
    auto& chat = impl_->ensure_chat_locked(req.handle.chat_id, now);
    impl_->global.images.push_back(Impl::ImageEvent{now, count});
    while (impl_->global.images.size() > kMaxSamples) impl_->global.images.pop_front();
    impl_->global.images_total += static_cast<std::uint64_t>(count);
    chat.stats.images.push_back(Impl::ImageEvent{now, count});
    while (chat.stats.images.size() > kMaxSamples) chat.stats.images.pop_front();
    chat.stats.images_total += static_cast<std::uint64_t>(count);
    chat.last_activity = now;
    chat.last_activity_ms = wall_now_ms();
}

void TrafficMonitor::finish_request(
    const RequestHandle& handle,
    int status,
    int input_tokens,
    int output_tokens,
    int reasoning_tokens,
    int cache_read_tokens,
    std::int64_t latency_ms,
    std::string_view error) {
    const auto now = Clock::now();
    std::scoped_lock lk(impl_->mu);
    auto it = impl_->active.find(handle.id);
    if (it == impl_->active.end()) return;
    const Impl::ActiveRequest req = std::move(it->second);
    impl_->active.erase(it);

    auto& chat = impl_->ensure_chat_locked(req.handle.chat_id, now);
    const bool ok = status >= 200 && status < 300 && error.empty();
    const int est_out = static_cast<int>(estimated_tokens(req.ascii_bytes, req.non_ascii_chars));
    const int est_reasoning = static_cast<int>(
        estimated_tokens(req.reasoning_ascii_bytes, req.reasoning_non_ascii_chars));
    const int eff_out = output_tokens > 0 ? output_tokens : est_out;
    const int eff_reasoning = reasoning_tokens > 0 ? reasoning_tokens : est_reasoning;
    const std::int64_t safe_latency = std::max<std::int64_t>(0, latency_ms);
    std::int64_t decode_ms = 0;
    if (ok && req.stream && req.first_token_at && safe_latency > req.ttft_ms) {
        decode_ms = safe_latency - req.ttft_ms;
    }

    auto apply_stats = [&](Impl::Stats& s, std::size_t max_completions) {
        ++s.requests;
        if (ok) ++s.ok;
        else ++s.failed;
        if (input_tokens > 0) s.input_tokens += static_cast<std::uint64_t>(input_tokens);
        if (eff_out > 0) s.output_tokens += static_cast<std::uint64_t>(eff_out);
        if (eff_reasoning > 0) s.reasoning_tokens += static_cast<std::uint64_t>(eff_reasoning);
        if (cache_read_tokens > 0) s.cache_read_tokens += static_cast<std::uint64_t>(cache_read_tokens);
        s.latency_sum_ms += static_cast<double>(safe_latency);
        ++s.latency_count;
        if (decode_ms > 0 && eff_out > 0) {
            s.decode_ms_sum += static_cast<double>(decode_ms);
            ++s.decode_count;
        }
        s.completions.push_back(Impl::Completion{
            .at = now,
            .ok = ok,
            .output_tokens = eff_out,
            .reasoning_tokens = eff_reasoning,
            .latency_ms = safe_latency,
            .ttft_ms = req.ttft_ms,
            .decode_ms = decode_ms,
        });
        Impl::prune_stats(s, now, max_completions);
    };

    apply_stats(impl_->global, kMaxRecentCompletions);
    apply_stats(chat.stats, kMaxChatRecentCompletions);
    chat.last_activity = now;
    chat.last_activity_ms = wall_now_ms();

    if (req.had_reasoning) {
        const bool still_active = impl_->chat_has_active_reasoning_locked(req.handle.chat_id);
        chat.reasoning_active = still_active;
        if (!still_active) chat.reasoning_updated_ms = wall_now_ms();
    }
}

int TrafficMonitor::request_images_sent(const RequestHandle& handle) const {
    std::scoped_lock lk(impl_->mu);
    if (auto it = impl_->active.find(handle.id); it != impl_->active.end()) {
        return it->second.images_sent;
    }
    return 0;
}

std::int64_t TrafficMonitor::request_ttft_ms(const RequestHandle& handle) const {
    std::scoped_lock lk(impl_->mu);
    if (auto it = impl_->active.find(handle.id); it != impl_->active.end()) {
        return it->second.ttft_ms;
    }
    return 0;
}

JsonValue TrafficMonitor::snapshot(std::string_view selected_chat) {
    const auto now = Clock::now();
    std::scoped_lock lk(impl_->mu);
    impl_->prune_all_locked(now);
    const double elapsed_s = std::max(
        0.0,
        std::chrono::duration<double>(now - impl_->started_at).count());
    const double window_s = std::max(1.0, std::min(60.0, elapsed_s));

    std::vector<Impl::ChatState*> ordered;
    ordered.reserve(impl_->chats.size());
    for (auto& [_, chat] : impl_->chats) ordered.push_back(&chat);
    std::sort(ordered.begin(), ordered.end(), [](const Impl::ChatState* a, const Impl::ChatState* b) {
        if (a->last_activity_ms != b->last_activity_ms) return a->last_activity_ms > b->last_activity_ms;
        return a->last_activity > b->last_activity;
    });

    Impl::ChatState* selected = nullptr;
    if (!selected_chat.empty()) {
        if (auto it = impl_->chats.find(selected_chat); it != impl_->chats.end()) {
            selected = &it->second;
        }
    }
    if (!selected && !ordered.empty()) selected = ordered.front();

    JsonArray chat_list;
    for (auto* chat : ordered) {
        chat_list.push_back(impl_->chat_json_locked(*chat, now, window_s, false));
    }

    JsonValue selected_json = JsonValue(nullptr);
    if (selected) selected_json = impl_->chat_json_locked(*selected, now, window_s, true);
    JsonValue selected_id = selected ? JsonValue(selected->id) : JsonValue("");

    const double all_live = impl_->live_tokens_locked({}, now);
    // Use recent (60s) output rate as the sampled peak metric; it's stable and comparable.
    const double all_recent_tps = window_s > 0.0
        ? static_cast<double>([&]() {
              std::uint64_t out60 = 0;
              for (const auto& c : impl_->global.completions) out60 += static_cast<std::uint64_t>(std::max(0, c.output_tokens));
              return out60;
          }()) / window_s
        : 0.0;
    impl_->note_rate_peak_sample_locked(now, all_recent_tps);

    JsonValue all = impl_->stats_json_locked(impl_->global, now, window_s, impl_->active_count_locked({}), all_live);
    all.set("peakRecentTokensPerSec1m", round2(impl_->peak_recent_tps_window_locked(now, std::chrono::seconds(60))));
    all.set("peakRecentTokensPerSec5m", round2(impl_->peak_recent_tps_window_locked(now, std::chrono::seconds(5 * 60))));
    all.set("peakRecentTokensPerSec15m", round2(impl_->peak_recent_tps_window_locked(now, std::chrono::seconds(15 * 60))));
    all.set("peakRecentTokensPerSec1h", round2(impl_->peak_recent_tps_window_locked(now, std::chrono::seconds(60 * 60))));
    all.set("peakRecentTokensPerSec8h", round2(impl_->peak_recent_tps_window_locked(now, std::chrono::seconds(8 * 60 * 60))));
    all.set("peakRecentTokensPerSec24h", round2(impl_->peak_recent_tps_window_locked(now, std::chrono::seconds(24 * 60 * 60))));
    all.set("peakRecentTokensPerSec7d", round2(impl_->peak_recent_tps_window_locked(now, std::chrono::seconds(7 * 24 * 60 * 60))));
    all.set("peakRecentTokensPerSec30d", round2(impl_->peak_recent_tps_window_locked(now, std::chrono::seconds(30 * 24 * 60 * 60))));
    all.set("peakRecentTokensPerSecAllTime", round2(impl_->peak_recent_tps_all_time));
    all.set("peakLiveTokensPerSecNow", round2(all_live));

    return JsonValue::object({
        {"ok", true},
        {"generatedAtMs", wall_now_ms()},
        {"uptimeSec", round2(elapsed_s)},
        {"selectedChatId", std::move(selected_id)},
        {"all", std::move(all)},
        {"chat", std::move(selected_json)},
        {"chats", std::move(chat_list)},
        {"chatCount", static_cast<std::int64_t>(ordered.size())},
    });
}

void TrafficMonitor::reset() {
    std::scoped_lock lk(impl_->mu);
    impl_->started_at = Clock::now();
    impl_->global = Impl::Stats{};
    impl_->chats.clear();
    impl_->active.clear();
}

}  // namespace agycm
