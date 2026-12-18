// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/crypto_tls.hpp"
#include "agycm/http_types.hpp"

#include <atomic>
#include <expected>
#include <functional>
#include <string>
#include <string_view>

namespace agycm {

struct HttpClientOptions {
    int connect_timeout_sec = 15;
    int read_timeout_sec = 180;
    std::size_t max_response_bytes = 256u << 20;
    bool allow_insecure_lan = false;
    bool verify_tls = true;
    int max_redirects = 3;
};

struct StreamResponseMeta {
    int status = 200;
    std::string reason;
    HttpHeaders headers;
};

using OnStreamHeaders = std::function<bool(const StreamResponseMeta&)>;
using OnStreamChunk = std::function<bool(std::string_view)>;

class HttpClient {
public:
    HttpClient();
    ~HttpClient() = default;

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    [[nodiscard]] std::expected<HttpResponse, std::string> request(
        std::string_view method,
        std::string_view url,
        const HttpHeaders& headers,
        std::string_view body,
        const HttpClientOptions& opts = {},
        const std::atomic<bool>* cancel = nullptr) const;

    [[nodiscard]] std::expected<StreamResponseMeta, std::string> stream_request(
        std::string_view method,
        std::string_view url,
        const HttpHeaders& headers,
        std::string_view body,
        const OnStreamHeaders& on_headers,
        const OnStreamChunk& on_chunk,
        const HttpClientOptions& opts = {},
        const std::atomic<bool>* cancel = nullptr) const;

    [[nodiscard]] static bool is_loopback_host(std::string_view host);
    [[nodiscard]] static bool is_private_or_metadata_host(std::string_view host);
    [[nodiscard]] static std::expected<void, std::string> validate_upstream_url(
        std::string_view url, bool allow_insecure_lan);

private:
    UniqueSslCtx client_ssl_ctx_;

    [[nodiscard]] std::expected<StreamResponseMeta, std::string> execute_once(
        std::string_view method,
        const ParsedUrl& parsed,
        const HttpHeaders& headers,
        std::string_view body,
        const OnStreamHeaders& on_headers,
        const OnStreamChunk& on_chunk,
        const HttpClientOptions& opts,
        const std::atomic<bool>* cancel) const;
};

}  // namespace agycm
