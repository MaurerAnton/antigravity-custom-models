// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agycm {

[[nodiscard]] std::string to_lower_ascii(std::string_view s);
[[nodiscard]] std::string trim_ascii(std::string_view s);
[[nodiscard]] bool iequals_ascii(std::string_view a, std::string_view b) noexcept;
[[nodiscard]] std::string url_decode(std::string_view s);
[[nodiscard]] std::string url_encode_path_segment(std::string_view s);

struct CaseInsensitiveLess {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept;
};

using HttpHeaders = std::multimap<std::string, std::string, CaseInsensitiveLess>;

[[nodiscard]] std::string get_header(const HttpHeaders& headers, std::string_view name);
void set_header(HttpHeaders& headers, std::string name, std::string value);
void remove_header(HttpHeaders& headers, std::string_view name);

struct ParsedUrl {
    std::string scheme;  // "http" or "https"
    std::string host;    // hostname or IP without brackets
    std::uint16_t port = 80;
    std::string path;    // starts with "/"
    std::string query;   // without leading "?"

    [[nodiscard]] std::string request_target() const;
    [[nodiscard]] std::string host_header() const;
    [[nodiscard]] std::string origin() const;
};

[[nodiscard]] std::expected<ParsedUrl, std::string> parse_url(std::string_view raw);
[[nodiscard]] std::string get_query_param(std::string_view query, std::string_view key);

struct HttpRequest {
    std::string method = "GET";
    std::string target = "/";
    std::string path = "/";
    std::string query;
    std::string http_version = "HTTP/1.1";
    HttpHeaders headers;
    std::string body;
};

struct HttpResponse {
    int status = 200;
    std::string reason = "OK";
    HttpHeaders headers;
    std::string body;
};

[[nodiscard]] std::string_view http_reason_phrase(int status) noexcept;
[[nodiscard]] std::expected<std::string, std::string> gunzip_bounded(std::string_view compressed, std::size_t max_bytes = 512u << 20);
[[nodiscard]] std::expected<std::string, std::string> inflate_bounded(std::string_view compressed, std::size_t max_bytes = 512u << 20);
[[nodiscard]] std::expected<std::string, std::string> gzip_compress(std::string_view input, int level = 1);

struct SseEvent {
    std::string event;
    std::string data;
};

class SseParser {
public:
    void feed(std::string_view chunk, const std::function<void(const SseEvent&)>& on_event);
    void finish(const std::function<void(const SseEvent&)>& on_event);

private:
    std::string line_buf_;
    std::string current_event_;
    std::string current_data_;
    bool has_data_ = false;
    bool pending_cr_ = false;

    void process_line(std::string_view line, const std::function<void(const SseEvent&)>& on_event);
    void emit_if_ready(const std::function<void(const SseEvent&)>& on_event);
};

}  // namespace agycm
