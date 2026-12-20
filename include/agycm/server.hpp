// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/cloudcode.hpp"
#include "agycm/config.hpp"
#include "agycm/crypto_tls.hpp"
#include "agycm/http_client.hpp"
#include "agycm/http_types.hpp"
#include "agycm/monitor.hpp"
#include "agycm/router.hpp"
#include "agycm/subagent_bridge.hpp"
#include "agycm/translator.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace agycm {

struct TelemetryEvent {
    std::string id;
    std::int64_t timestamp_ms = 0;
    std::string requested_model;
    std::string target_ref;
    std::string provider_id;
    std::string route_reason;
    std::string subagent_mode;
    bool via_cloudcode = false;
    bool stream = false;
    int status = 200;
    int input_tokens = 0;
    int output_tokens = 0;
    int cache_read_tokens = 0;
    int reasoning_tokens = 0;
    int images_sent = 0;
    std::string chat_id;
    std::int64_t ttft_ms = 0;
    std::int64_t latency_ms = 0;
    std::string error;
};

struct StreamWriter {
    std::function<void(int status, const HttpHeaders& headers, std::string_view body)> send_full;
    std::function<bool(int status, const HttpHeaders& headers)> begin_stream;
    std::function<bool(std::string_view chunk)> write_chunk;
    std::function<void()> end_stream;
    const std::atomic<bool>* cancelled = nullptr;
};

class GatewayServer {
public:
    GatewayServer(ConfigStore& store, std::filesystem::path certs_dir = default_config_dir() / "certs");
    ~GatewayServer();

    GatewayServer(const GatewayServer&) = delete;
    GatewayServer& operator=(const GatewayServer&) = delete;

    [[nodiscard]] std::expected<void, std::string> start();
    void stop();

    [[nodiscard]] std::uint16_t bound_port() const noexcept { return bound_port_.load(); }
    [[nodiscard]] bool is_running() const noexcept { return running_.load(); }

    // Upstream overrides for hermetic integration testing
    void set_cloudcode_upstream_override(std::string url);
    void set_aicode_upstream_override(std::string url);
    void set_gemini_upstream_override(std::string url);

    // Dispatches a single HTTP request (used by HTTP/1.1, TLS, HTTP/2, and direct tests)
    void dispatch_request(const HttpRequest& req, StreamWriter& writer);

private:
    ConfigStore& store_;
    std::filesystem::path certs_dir_;
    HttpClient http_client_;
    RequestGuard guard_;
    ReplayCache replay_cache_;
    SubagentBridge subagent_bridge_;
    TrafficMonitor monitor_;
    UniqueSslCtx server_ssl_ctx_;
    std::chrono::steady_clock::time_point started_at_;

    mutable std::mutex upstream_mu_;
    std::string cloudcode_override_;
    std::string aicode_override_;
    std::string gemini_override_;
    CatalogSnapshot catalog_snap_;
    std::map<std::string, std::chrono::steady_clock::time_point, std::less<>> quota_cooldown_until_;

    mutable std::mutex telemetry_mu_;
    std::chrono::steady_clock::time_point metrics_started_at_;
    std::uint64_t total_requests_ = 0;
    std::uint64_t subagent_requests_ = 0;
    std::uint64_t logical_total_requests_ = 0;
    std::uint64_t logical_subagent_requests_ = 0;
    std::uint64_t passthrough_requests_ = 0;
    std::uint64_t quota_fallback_requests_ = 0;
    std::uint64_t balance_failover_requests_ = 0;
    std::deque<std::chrono::steady_clock::time_point> total_req_times_;
    std::deque<std::chrono::steady_clock::time_point> subagent_req_times_;
    std::map<std::string, std::uint64_t, std::less<>> provider_req_counts_;
    std::map<std::string, std::deque<std::chrono::steady_clock::time_point>, std::less<>> provider_req_times_;
    std::deque<TelemetryEvent> recent_events_;

    int listen_fd_ = -1;
    int wakeup_pipe_[2] = {-1, -1};
    std::atomic<bool> running_{false};
    std::atomic<std::uint16_t> bound_port_{0};
    std::atomic<int> active_conns_{0};
    std::thread accept_thread_;

    void accept_loop();
    void handle_client_fd(int client_fd);
    void serve_http1_stream(int fd, SSL* ssl);
    void serve_http2_stream(int fd, SSL* ssl, std::string_view initial_bytes);

    void record_logical_request(bool is_subagent);
    void record_provider_served(std::string_view provider_id);
    void record_event(TelemetryEvent ev);

    // Route handlers
    bool check_admin_access(const HttpRequest& req, StreamWriter& writer) const;
    void handle_admin_api(const HttpRequest& req, StreamWriter& writer);
    void handle_gemini_proxy(const HttpRequest& req, StreamWriter& writer);
    void handle_cloudcode(const HttpRequest& req, StreamWriter& writer);
    void handle_aicode(const HttpRequest& req, StreamWriter& writer);

    std::vector<std::string> cloudcode_upstreams() const;
    std::vector<std::string> aicode_upstreams() const;
    std::string gemini_upstream() const;

    void execute_custom_plan(
        const Config& cfg,
        const RoutePlan& plan,
        const JsonValue& gemini_req,
        const SubagentBridge::PreparedRequest& prep,
        std::string_view requested_model,
        bool is_stream,
        bool want_sse,
        bool cloud_envelope,
        StreamWriter& writer);

    struct ProviderAttemptResult {
        int status = 0;
        UsageSnapshot usage;
        bool stream_committed = false;
        std::string error;
    };

    ProviderAttemptResult call_provider_target(
        const Config& cfg,
        const ResolvedTarget& target,
        const JsonValue& gemini_req,
        const SubagentBridge::PreparedRequest& prep,
        const ModelIndex& index,
        int approx_input_tokens,
        bool is_stream,
        bool want_sse,
        bool cloud_envelope,
        const TrafficMonitor::RequestHandle& monitor_handle,
        StreamWriter& writer);

    void proxy_upstream_and_mutate_json(
        const HttpRequest& req,
        const std::vector<std::string>& upstreams,
        const std::function<void(JsonValue&, const Config&)>& mutate,
        StreamWriter& writer);

    void proxy_upstream_passthrough(
        const HttpRequest& req,
        const std::vector<std::string>& upstreams,
        std::string_view override_body,
        bool strip_content_encoding,
        const std::function<JsonValue(const JsonValue&)>& rewrite_json_payload,
        StreamWriter& writer,
        bool abort_on_quota_exhausted = false,
        int* out_aborted_status = nullptr);
};

}  // namespace agycm
