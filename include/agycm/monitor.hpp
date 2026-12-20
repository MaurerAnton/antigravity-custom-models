// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/json.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace agycm {

// In-memory, process-local traffic monitor backing the Activity UI and
// /api/v1/monitor.  It intentionally never writes prompts or reasoning to disk.
class TrafficMonitor {
public:
    using Clock = std::chrono::steady_clock;

    struct RequestHandle {
        std::uint64_t id = 0;
        std::string chat_id;
    };

    TrafficMonitor();
    ~TrafficMonitor();

    TrafficMonitor(const TrafficMonitor&) = delete;
    TrafficMonitor& operator=(const TrafficMonitor&) = delete;

    [[nodiscard]] RequestHandle begin_request(
        std::string_view chat_id,
        std::string_view requested_model,
        bool stream,
        bool is_subagent = false);

    void set_target(
        const RequestHandle& handle,
        std::string_view target_ref,
        std::string_view model_id,
        std::string_view model_name,
        std::string_view provider_id,
        std::string_view provider_name,
        std::string_view route_reason);

    // Observes a Gemini-format chunk just before it is sent downstream.
    // Captures TTFT, live output token estimates, and hidden reasoning text.
    void observe_gemini_chunk(const RequestHandle& handle, const JsonValue& gemini_chunk);

    // Counts images actually present in an outbound provider request body.
    void note_images_sent(const RequestHandle& handle, int count);

    void finish_request(
        const RequestHandle& handle,
        int status,
        int input_tokens,
        int output_tokens,
        int reasoning_tokens,
        int cache_read_tokens,
        std::int64_t latency_ms,
        std::string_view error);

    [[nodiscard]] int request_images_sent(const RequestHandle& handle) const;
    [[nodiscard]] std::int64_t request_ttft_ms(const RequestHandle& handle) const;

    // selected_chat == "" follows the most recently active chat.
    [[nodiscard]] JsonValue snapshot(std::string_view selected_chat);

    void reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace agycm
