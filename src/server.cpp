// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/server.hpp"

#include "agycm/integrator.hpp"
#include "agycm/signals.hpp"
#include "agycm/web_ui.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <netinet/in.h>
#include <nghttp2/nghttp2.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace agycm {

namespace {

constexpr std::size_t kMaxRequestBodyBytes = 512u << 20;
constexpr int kMaxKeepAliveRequests = 256;
constexpr std::size_t kMaxRecentEvents = 100;
constexpr std::string_view kAnthropicVersion = "2023-06-01";
constexpr std::string_view kH2ClientPreface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

void write_json_resp(StreamWriter& w, int status, const JsonValue& j) {
    HttpHeaders h;
    set_header(h, "Content-Type", "application/json; charset=utf-8");
    set_header(h, "Cache-Control", "no-store");
    w.send_full(status, h, j.dump());
}

void write_gemini_error(StreamWriter& w, int status, std::string_view message) {
    std::string gstatus = (status == 400) ? "INVALID_ARGUMENT"
                        : (status == 401) ? "UNAUTHENTICATED"
                        : (status == 403) ? "PERMISSION_DENIED"
                        : (status == 404) ? "NOT_FOUND"
                        : (status == 429) ? "RESOURCE_EXHAUSTED"
                        : "UNAVAILABLE";
    write_json_resp(w, status, JsonValue::object({
        {"error", JsonValue::object({
            {"code", status},
            {"message", std::string(message)},
            {"status", gstatus},
        })},
    }));
}

std::string join_url_path(std::string_view base, std::string_view suffix) {
    std::string b = trim_ascii(base);
    while (!b.empty() && b.back() == '/') b.pop_back();
    std::string s(suffix);
    if (!s.starts_with("/")) s.insert(s.begin(), '/');
    return b + s;
}

std::string resolve_provider_endpoint(const ProviderConfig& p) {
    std::string b = trim_ascii(p.base_url);
    while (!b.empty() && b.back() == '/') b.pop_back();
    switch (p.api) {
        case ApiDialect::AnthropicMessages:
            if (b.ends_with("/messages")) return b;
            if (b.ends_with("/v1")) return b + "/messages";
            return b + "/v1/messages";
        case ApiDialect::OpenAIResponses:
            if (b.ends_with("/responses")) return b;
            if (b.ends_with("/v1")) return b + "/responses";
            return b + "/v1/responses";
        case ApiDialect::OpenAIChat:
        default:
            if (b.ends_with("/chat/completions")) return b;
            if (b.ends_with("/v1") || b.ends_with("/openai") || b.ends_with("/compatible-mode/v1")) {
                return b + "/chat/completions";
            }
            return b + "/v1/chat/completions";
    }
}

std::string resolve_provider_models_endpoint(const ProviderConfig& p) {
    std::string b = trim_ascii(p.base_url);
    while (!b.empty() && b.back() == '/') b.pop_back();
    if (b.ends_with("/chat/completions")) b.resize(b.size() - 17);
    else if (b.ends_with("/responses")) b.resize(b.size() - 10);
    else if (b.ends_with("/messages")) b.resize(b.size() - 9);
    if (b.ends_with("/models")) return b;
    if (b.ends_with("/v1") || b.ends_with("/openai") || b.ends_with("/compatible-mode/v1")) {
        return b + "/models";
    }
    return b + "/v1/models";
}

HttpHeaders build_provider_headers(const ProviderConfig& p) {
    HttpHeaders h;
    set_header(h, "Content-Type", "application/json");
    set_header(h, "Accept-Encoding", "identity");
    std::string key = p.resolved_api_key();
    if (p.api == ApiDialect::AnthropicMessages) {
        if (!key.empty()) set_header(h, "x-api-key", key);
        set_header(h, "anthropic-version", std::string(kAnthropicVersion));
    } else {
        if (!key.empty()) set_header(h, "Authorization", "Bearer " + key);
    }
    for (const auto& [k, v] : p.custom_headers) {
        if (!k.empty()) set_header(h, k, v);
    }
    return h;
}

int count_provider_images(const JsonValue& value) {
    if (value.is_array()) {
        int count = 0;
        for (const auto& item : value.as_array()) count += count_provider_images(item);
        return count;
    }
    if (!value.is_object()) return 0;
    int count = 0;
    if (const auto* type = value.find("type"); type && type->is_string()) {
        const auto t = type->as_string_view();
        if (t == "image_url" || t == "input_image" || t == "image") ++count;
    }
    for (const auto& [_, child] : value.as_object()) count += count_provider_images(child);
    return count;
}

bool should_fallback_status(const RoutingConfig& rt, int status) {
    if (status == 0 || status >= 500 || status == 402 || status == 408 || status == 429) return true;
    for (const auto& rule : rt.fallback_on_statuses) {
        std::string r = to_lower_ascii(trim_ascii(rule));
        if (r == "any") return true;
        if (r == "4xx" && status >= 400 && status < 500) return true;
        if (r == "5xx" && status >= 500 && status < 600) return true;
        int code = 0;
        auto [ptr, ec] = std::from_chars(r.data(), r.data() + r.size(), code);
        if (ec == std::errc{} && ptr == r.data() + r.size() && code == status) return true;
    }
    return false;
}

std::string redact_secret(std::string text, const ProviderConfig& p) {
    std::string key = p.resolved_api_key();
    if (key.size() >= 6) {
        std::size_t pos = 0;
        while ((pos = text.find(key, pos)) != std::string::npos) {
            text.replace(pos, key.size(), "[REDACTED]");
            pos += 10;
        }
    }
    return text;
}

bool io_write_all(int fd, SSL* ssl, std::string_view data) {
    std::size_t off = 0;
    while (off < data.size()) {
        ssize_t n = 0;
        if (ssl) {
            const int chunk = static_cast<int>(std::min<std::size_t>(data.size() - off, 65536));
            n = SSL_write(ssl, data.data() + off, chunk);
            if (n <= 0) {
                int err = SSL_get_error(ssl, static_cast<int>(n));
                if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) continue;
                return false;
            }
        } else {
            n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

ssize_t io_read_some(int fd, SSL* ssl, char* buf, std::size_t cap) {
    while (true) {
        if (ssl) {
            int n = SSL_read(ssl, buf, static_cast<int>(cap));
            if (n > 0) return n;
            int err = SSL_get_error(ssl, n);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) continue;
            return 0;
        } else {
            ssize_t n = ::recv(fd, buf, cap, 0);
            if (n < 0 && errno == EINTR) continue;
            return n;
        }
    }
}

enum class Http1ParseStatus {
    Ok,
    EofOrError,
    BodyTooLarge,
};

bool read_exact_into(
    int fd, SSL* ssl, std::string& leftover, std::string& dst, std::size_t need, std::vector<char>& tmp) {
    if (need == 0) return true;
    if (!leftover.empty()) {
        std::size_t take = std::min(leftover.size(), need);
        dst.append(leftover.data(), take);
        leftover.erase(0, take);
        need -= take;
    }
    while (need > 0) {
        std::size_t chunk = std::min(need, tmp.size());
        ssize_t n = io_read_some(fd, ssl, tmp.data(), chunk);
        if (n <= 0) return false;
        dst.append(tmp.data(), static_cast<std::size_t>(n));
        need -= static_cast<std::size_t>(n);
    }
    return true;
}

Http1ParseStatus parse_http1_request(int fd, SSL* ssl, std::string& leftover, HttpRequest& out) {
    std::vector<char> tmp(65536);
    std::size_t hdr_end = leftover.find("\r\n\r\n");
    while (hdr_end == std::string::npos) {
        ssize_t n = io_read_some(fd, ssl, tmp.data(), tmp.size());
        if (n <= 0) return Http1ParseStatus::EofOrError;
        leftover.append(tmp.data(), static_cast<std::size_t>(n));
        if (leftover.size() > 256 * 1024) return Http1ParseStatus::EofOrError;
        hdr_end = leftover.find("\r\n\r\n");
    }

    std::string_view hdr_block(leftover.data(), hdr_end);
    std::size_t first_crlf = hdr_block.find("\r\n");
    std::string_view req_line = (first_crlf == std::string_view::npos) ? hdr_block : hdr_block.substr(0, first_crlf);

    auto sp1 = req_line.find(' ');
    if (sp1 == std::string_view::npos) return Http1ParseStatus::EofOrError;
    auto sp2 = req_line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) return Http1ParseStatus::EofOrError;

    out = HttpRequest{};
    out.method = std::string(req_line.substr(0, sp1));
    out.target = std::string(req_line.substr(sp1 + 1, sp2 - sp1 - 1));
    out.http_version = std::string(req_line.substr(sp2 + 1));

    if (auto q = out.target.find('?'); q != std::string::npos) {
        out.path = out.target.substr(0, q);
        out.query = out.target.substr(q + 1);
    } else {
        out.path = out.target;
    }

    if (first_crlf != std::string_view::npos) {
        std::size_t pos = first_crlf + 2;
        while (pos < hdr_block.size()) {
            std::size_t next = hdr_block.find("\r\n", pos);
            std::string_view line = (next == std::string_view::npos)
                                        ? hdr_block.substr(pos)
                                        : hdr_block.substr(pos, next - pos);
            if (auto colon = line.find(':'); colon != std::string_view::npos) {
                out.headers.emplace(trim_ascii(line.substr(0, colon)), trim_ascii(line.substr(colon + 1)));
            }
            if (next == std::string_view::npos) break;
            pos = next + 2;
        }
    }

    leftover.erase(0, hdr_end + 4);

    std::string te = to_lower_ascii(get_header(out.headers, "transfer-encoding"));
    const bool is_chunked = te.find("chunked") != std::string::npos;
    std::optional<std::size_t> content_length;
    if (!is_chunked) {
        if (std::string cl_s = trim_ascii(get_header(out.headers, "content-length")); !cl_s.empty()) {
            std::size_t cl = 0;
            auto [p, ec] = std::from_chars(cl_s.data(), cl_s.data() + cl_s.size(), cl);
            if (ec != std::errc{} || p != cl_s.data() + cl_s.size()) {
                return Http1ParseStatus::EofOrError;
            }
            if (cl > kMaxRequestBodyBytes) {
                return Http1ParseStatus::BodyTooLarge;
            }
            content_length = cl;
        }
    }

    // Handle Expect: 100-continue only after header and Content-Length validation
    if (iequals_ascii(get_header(out.headers, "expect"), "100-continue")) {
        if (!io_write_all(fd, ssl, "HTTP/1.1 100 Continue\r\n\r\n")) {
            return Http1ParseStatus::EofOrError;
        }
    }

    if (is_chunked) {
        while (true) {
            std::size_t crlf = leftover.find("\r\n");
            while (crlf == std::string::npos) {
                ssize_t n = io_read_some(fd, ssl, tmp.data(), tmp.size());
                if (n <= 0) return Http1ParseStatus::EofOrError;
                leftover.append(tmp.data(), static_cast<std::size_t>(n));
                if (leftover.size() > 64 * 1024) return Http1ParseStatus::EofOrError;
                crlf = leftover.find("\r\n");
            }
            std::string sz_str = trim_ascii(std::string_view(leftover).substr(0, crlf));
            if (auto semi = sz_str.find(';'); semi != std::string::npos) sz_str.resize(semi);
            sz_str = trim_ascii(sz_str);
            std::size_t csz = 0;
            auto [p, ec] = std::from_chars(sz_str.data(), sz_str.data() + sz_str.size(), csz, 16);
            if (ec != std::errc{} || p != sz_str.data() + sz_str.size()) {
                return Http1ParseStatus::EofOrError;
            }
            leftover.erase(0, crlf + 2);
            if (csz == 0) {
                // Consume optional trailer header lines until the terminating empty CRLF line
                while (true) {
                    std::size_t tcrlf = leftover.find("\r\n");
                    while (tcrlf == std::string::npos) {
                        ssize_t n = io_read_some(fd, ssl, tmp.data(), tmp.size());
                        if (n <= 0) return Http1ParseStatus::EofOrError;
                        leftover.append(tmp.data(), static_cast<std::size_t>(n));
                        if (leftover.size() > 64 * 1024) return Http1ParseStatus::EofOrError;
                        tcrlf = leftover.find("\r\n");
                    }
                    leftover.erase(0, tcrlf + 2);
                    if (tcrlf == 0) break;
                }
                break;
            }
            if (csz > kMaxRequestBodyBytes || out.body.size() > kMaxRequestBodyBytes - csz) {
                return Http1ParseStatus::BodyTooLarge;
            }
            if (!read_exact_into(fd, ssl, leftover, out.body, csz, tmp)) {
                return Http1ParseStatus::EofOrError;
            }
            while (leftover.size() < 2) {
                ssize_t n = io_read_some(fd, ssl, tmp.data(), tmp.size());
                if (n <= 0) return Http1ParseStatus::EofOrError;
                leftover.append(tmp.data(), static_cast<std::size_t>(n));
            }
            if (leftover[0] != '\r' || leftover[1] != '\n') {
                return Http1ParseStatus::EofOrError;
            }
            leftover.erase(0, 2);
        }
    } else if (content_length.has_value()) {
        const std::size_t cl = *content_length;
        if (cl > 0) {
            out.body.reserve(std::min<std::size_t>(cl, 16u << 20));
            if (!read_exact_into(fd, ssl, leftover, out.body, cl, tmp)) {
                return Http1ParseStatus::EofOrError;
            }
        }
    }

    if (leftover.empty() && leftover.capacity() > 65536) {
        std::string().swap(leftover);
    }
    return Http1ParseStatus::Ok;
}

bool is_hop_header(std::string_view name) {
    std::string low = to_lower_ascii(name);
    return low == "connection" || low == "keep-alive" || low == "proxy-connection" ||
           low == "transfer-encoding" || low == "upgrade" || low == "te" ||
           low == "content-length" || low == "host";
}

JsonValue rewrite_cloudcode_envelope_payload(
    const JsonValue& val, const std::function<JsonValue(const JsonValue&)>& rewrite_gemini, int depth = 0) {
    if (depth > 8 || !val.is_object()) return val;
    JsonValue out = val;
    if (out.contains("candidates") && out["candidates"].is_array()) {
        out = rewrite_gemini(out);
    }
    if (auto* resp = out.find("response"); resp && resp->is_object()) {
        out.set("response", rewrite_cloudcode_envelope_payload(*resp, rewrite_gemini, depth + 1));
    }
    return out;
}

// --- HTTP/2 session context using libnghttp2 ---
struct H2StreamState {
    HttpRequest req;
    std::string response_body;
    std::size_t response_offset = 0;
    bool body_too_large = false;
};

struct H2SessionCtx {
    GatewayServer* server = nullptr;
    int fd = -1;
    SSL* ssl = nullptr;
    std::map<std::int32_t, H2StreamState> streams;
};

ssize_t h2_send_cb(nghttp2_session*, const uint8_t* data, size_t len, int, void* user_data) {
    auto* ctx = static_cast<H2SessionCtx*>(user_data);
    if (!io_write_all(ctx->fd, ctx->ssl, std::string_view(reinterpret_cast<const char*>(data), len))) {
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    return static_cast<ssize_t>(len);
}

int h2_on_begin_headers_cb(nghttp2_session*, const nghttp2_frame* frame, void* user_data) {
    if (frame->hd.type == NGHTTP2_HEADERS && frame->headers.cat == NGHTTP2_HCAT_REQUEST) {
        auto* ctx = static_cast<H2SessionCtx*>(user_data);
        ctx->streams[frame->hd.stream_id] = H2StreamState{};
    }
    return 0;
}

int h2_on_header_cb(
    nghttp2_session*, const nghttp2_frame* frame,
    const uint8_t* name, size_t namelen,
    const uint8_t* value, size_t valuelen,
    uint8_t, void* user_data) {
    if (frame->hd.type != NGHTTP2_HEADERS) return 0;
    auto* ctx = static_cast<H2SessionCtx*>(user_data);
    auto it = ctx->streams.find(frame->hd.stream_id);
    if (it == ctx->streams.end()) return 0;
    std::string_view k(reinterpret_cast<const char*>(name), namelen);
    std::string_view v(reinterpret_cast<const char*>(value), valuelen);
    if (k == ":method") {
        it->second.req.method = std::string(v);
    } else if (k == ":path") {
        it->second.req.target = std::string(v);
        if (auto q = it->second.req.target.find('?'); q != std::string::npos) {
            it->second.req.path = it->second.req.target.substr(0, q);
            it->second.req.query = it->second.req.target.substr(q + 1);
        } else {
            it->second.req.path = it->second.req.target;
        }
    } else if (k == ":authority") {
        set_header(it->second.req.headers, "Host", std::string(v));
    } else if (!k.starts_with(":")) {
        it->second.req.headers.emplace(std::string(k), std::string(v));
    }
    return 0;
}

int h2_on_data_chunk_cb(nghttp2_session*, uint8_t, int32_t stream_id, const uint8_t* data, size_t len, void* user_data) {
    auto* ctx = static_cast<H2SessionCtx*>(user_data);
    if (auto it = ctx->streams.find(stream_id); it != ctx->streams.end()) {
        if (it->second.body_too_large) return 0;
        if (len > kMaxRequestBodyBytes || it->second.req.body.size() > kMaxRequestBodyBytes - len) {
            it->second.body_too_large = true;
            std::string().swap(it->second.req.body);
            return 0;
        }
        it->second.req.body.append(reinterpret_cast<const char*>(data), len);
    }
    return 0;
}

ssize_t h2_data_read_cb(
    nghttp2_session*, int32_t stream_id, uint8_t* buf, size_t length,
    uint32_t* data_flags, nghttp2_data_source*, void* user_data) {
    auto* ctx = static_cast<H2SessionCtx*>(user_data);
    auto it = ctx->streams.find(stream_id);
    if (it == ctx->streams.end()) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        return 0;
    }
    auto& st = it->second;
    std::size_t rem = st.response_body.size() - st.response_offset;
    std::size_t take = std::min(rem, length);
    if (take > 0) {
        std::memcpy(buf, st.response_body.data() + st.response_offset, take);
        st.response_offset += take;
    }
    if (st.response_offset >= st.response_body.size()) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
    }
    return static_cast<ssize_t>(take);
}

int h2_on_frame_recv_cb(nghttp2_session* session, const nghttp2_frame* frame, void* user_data) {
    if ((frame->hd.type != NGHTTP2_DATA && frame->hd.type != NGHTTP2_HEADERS) ||
        !(frame->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
        return 0;
    }
    auto* ctx = static_cast<H2SessionCtx*>(user_data);
    auto it = ctx->streams.find(frame->hd.stream_id);
    if (it == ctx->streams.end()) return 0;

    int resp_status = 200;
    HttpHeaders resp_headers;
    std::string resp_body;

    StreamWriter sw;
    sw.send_full = [&](int status, const HttpHeaders& hdrs, std::string_view body) {
        resp_status = status;
        resp_headers = hdrs;
        resp_body.assign(body);
    };
    sw.begin_stream = [&](int status, const HttpHeaders& hdrs) {
        resp_status = status;
        resp_headers = hdrs;
        return true;
    };
    sw.write_chunk = [&](std::string_view chunk) {
        resp_body.append(chunk);
        return true;
    };
    sw.end_stream = []() {};

    if (it->second.body_too_large) {
        write_gemini_error(
            sw, 413, std::format("request body exceeds gateway limit ({} MiB)", kMaxRequestBodyBytes >> 20));
    } else {
        ctx->server->dispatch_request(it->second.req, sw);
    }
    std::string().swap(it->second.req.body);
    it->second.response_body = std::move(resp_body);
    it->second.response_offset = 0;

    std::string status_str = std::to_string(resp_status);
    std::vector<std::pair<std::string, std::string>> lowered;
    lowered.emplace_back(":status", status_str);
    for (const auto& [k, v] : resp_headers) {
        if (is_hop_header(k)) continue;
        lowered.emplace_back(to_lower_ascii(k), v);
    }

    std::vector<nghttp2_nv> nvs;
    nvs.reserve(lowered.size());
    for (const auto& [k, v] : lowered) {
        nvs.push_back(nghttp2_nv{
            const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(k.data())),
            const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(v.data())),
            k.size(), v.size(), NGHTTP2_NV_FLAG_NONE,
        });
    }

    nghttp2_data_provider dp{};
    dp.read_callback = h2_data_read_cb;
    nghttp2_submit_response(session, frame->hd.stream_id, nvs.data(), nvs.size(), &dp);
    return 0;
}

int h2_on_stream_close_cb(nghttp2_session*, int32_t stream_id, uint32_t, void* user_data) {
    auto* ctx = static_cast<H2SessionCtx*>(user_data);
    ctx->streams.erase(stream_id);
    return 0;
}

}  // namespace

GatewayServer::GatewayServer(ConfigStore& store, std::filesystem::path certs_dir)
    : store_(store),
      certs_dir_(std::move(certs_dir)),
      guard_(store.get().server.max_concurrent, store.get().server.max_rpm),
      started_at_(std::chrono::steady_clock::now()),
      metrics_started_at_(started_at_) {
    store_.on_change([this](const Config& next) {
        guard_.update_limits(next.server.max_concurrent, next.server.max_rpm);
    });
}

GatewayServer::~GatewayServer() {
    stop();
}

void GatewayServer::set_cloudcode_upstream_override(std::string url) {
    std::scoped_lock lk(upstream_mu_);
    cloudcode_override_ = std::move(url);
}

void GatewayServer::set_aicode_upstream_override(std::string url) {
    std::scoped_lock lk(upstream_mu_);
    aicode_override_ = std::move(url);
}

void GatewayServer::set_gemini_upstream_override(std::string url) {
    std::scoped_lock lk(upstream_mu_);
    gemini_override_ = std::move(url);
}

std::vector<std::string> GatewayServer::cloudcode_upstreams() const {
    std::scoped_lock lk(upstream_mu_);
    if (!cloudcode_override_.empty()) return {cloudcode_override_};
    return {std::string(kCloudCodeDailyUpstream), std::string(kCloudCodeProdUpstream)};
}

std::vector<std::string> GatewayServer::aicode_upstreams() const {
    std::scoped_lock lk(upstream_mu_);
    if (!aicode_override_.empty()) return {aicode_override_};
    return {std::string(kAICodeDefaultUpstream)};
}

std::string GatewayServer::gemini_upstream() const {
    std::scoped_lock lk(upstream_mu_);
    if (!gemini_override_.empty()) return gemini_override_;
    return std::string(kGeminiDefaultUpstream);
}

std::expected<void, std::string> GatewayServer::start() {
    if (running_.load()) return {};
    Config cfg = store_.get();
    if (!HttpClient::is_loopback_host(cfg.server.host)) {
        return std::unexpected("refusing to bind non-loopback host: " + cfg.server.host);
    }

    // Prepare local TLS cert context (non-fatal if unavailable)
    if (auto certs = ensure_local_certs(certs_dir_); certs) {
        if (auto ctx = create_server_ssl_ctx(*certs); ctx) {
            server_ssl_ctx_ = std::move(*ctx);
        }
    }

    if (::pipe2(wakeup_pipe_, O_NONBLOCK | O_CLOEXEC) != 0) {
        return std::unexpected("pipe2 failed");
    }

    bool ipv6 = (cfg.server.host == "::1" || cfg.server.host == "[::1]");
    int fd = ::socket(ipv6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return std::unexpected(std::string("socket failed: ") + std::strerror(errno));

    int opt = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (ipv6) {
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_addr = in6addr_loopback;
        addr.sin6_port = htons(cfg.server.port);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            int e = errno;
            ::close(fd);
            return std::unexpected(std::format("bind [::1]:{} failed: {}", cfg.server.port, std::strerror(e)));
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            bound_port_.store(ntohs(addr.sin6_port));
        }
    } else {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(cfg.server.port);
        std::string bind_ip = (cfg.server.host == "localhost") ? "127.0.0.1" : cfg.server.host;
        ::inet_pton(AF_INET, bind_ip.c_str(), &addr.sin_addr);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            int e = errno;
            ::close(fd);
            return std::unexpected(std::format("bind {}:{} failed: {}", bind_ip, cfg.server.port, std::strerror(e)));
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            bound_port_.store(ntohs(addr.sin_port));
        }
    }

    if (::listen(fd, 128) != 0) {
        int e = errno;
        ::close(fd);
        return std::unexpected(std::string("listen failed: ") + std::strerror(e));
    }

    listen_fd_ = fd;
    running_.store(true);
    accept_thread_ = std::thread([this]() { accept_loop(); });
    return {};
}

void GatewayServer::stop() {
    if (!running_.exchange(false)) return;
    if (wakeup_pipe_[1] >= 0) {
        char c = 'x';
        [[maybe_unused]] auto _ = ::write(wakeup_pipe_[1], &c, 1);
    }
    if (accept_thread_.joinable()) accept_thread_.join();
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    for (int i = 0; i < 2; ++i) {
        if (wakeup_pipe_[i] >= 0) {
            ::close(wakeup_pipe_[i]);
            wakeup_pipe_[i] = -1;
        }
    }
    // Wait briefly for in-flight worker threads to unwind
    for (int i = 0; i < 100 && active_conns_.load() > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void GatewayServer::accept_loop() {
    while (running_.load()) {
        pollfd pfds[2] = {
            {listen_fd_, POLLIN, 0},
            {wakeup_pipe_[0], POLLIN, 0},
        };
        int rc = ::poll(pfds, 2, 500);
        if (rc <= 0) continue;
        if (pfds[1].revents & POLLIN) break;
        if (pfds[0].revents & POLLIN) {
            int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
            if (cfd < 0) continue;
            active_conns_.fetch_add(1);
            std::thread([this, cfd]() {
                handle_client_fd(cfd);
                ::close(cfd);
                active_conns_.fetch_sub(1);
            }).detach();
        }
    }
}

void GatewayServer::handle_client_fd(int client_fd) {
    timeval tv{60, 0};
    ::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    // Peek first byte to multiplex TLS (0x16) and plain HTTP/1.1 or h2c on one port
    unsigned char first_byte = 0;
    ssize_t peeked = ::recv(client_fd, &first_byte, 1, MSG_PEEK);
    if (peeked <= 0) return;

    if (first_byte == 0x16 && server_ssl_ctx_) {
        UniqueSsl ssl(SSL_new(server_ssl_ctx_.get()));
        if (!ssl) return;
        SSL_set_fd(ssl.get(), client_fd);
        if (SSL_accept(ssl.get()) != 1) return;

        const unsigned char* alpn = nullptr;
        unsigned int alpn_len = 0;
        SSL_get0_alpn_selected(ssl.get(), &alpn, &alpn_len);
        if (alpn && alpn_len == 2 && std::memcmp(alpn, "h2", 2) == 0) {
            serve_http2_stream(client_fd, ssl.get(), {});
        } else {
            serve_http1_stream(client_fd, ssl.get());
        }
        SSL_shutdown(ssl.get());
        return;
    }

    // Check for h2c prior knowledge ("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n")
    if (first_byte == 'P') {
        char pbuf[24];
        ssize_t n = ::recv(client_fd, pbuf, sizeof(pbuf), MSG_PEEK);
        if (n == 24 && std::string_view(pbuf, 24) == kH2ClientPreface) {
            serve_http2_stream(client_fd, nullptr, {});
            return;
        }
    }

    serve_http1_stream(client_fd, nullptr);
}

void GatewayServer::serve_http2_stream(int fd, SSL* ssl, std::string_view /*initial_bytes*/) {
    nghttp2_session_callbacks* cbs = nullptr;
    if (nghttp2_session_callbacks_new(&cbs) != 0) return;
    nghttp2_session_callbacks_set_send_callback(cbs, h2_send_cb);
    nghttp2_session_callbacks_set_on_begin_headers_callback(cbs, h2_on_begin_headers_cb);
    nghttp2_session_callbacks_set_on_header_callback(cbs, h2_on_header_cb);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, h2_on_data_chunk_cb);
    nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, h2_on_frame_recv_cb);
    nghttp2_session_callbacks_set_on_stream_close_callback(cbs, h2_on_stream_close_cb);

    H2SessionCtx ctx{.server = this, .fd = fd, .ssl = ssl};
    nghttp2_session* session = nullptr;
    if (nghttp2_session_server_new(&session, cbs, &ctx) != 0) {
        nghttp2_session_callbacks_del(cbs);
        return;
    }
    nghttp2_session_callbacks_del(cbs);

    nghttp2_settings_entry iv[1] = {{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 64}};
    nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, iv, 1);
    nghttp2_session_send(session);

    char buf[16384];
    while (running_.load() && (nghttp2_session_want_read(session) || nghttp2_session_want_write(session))) {
        ssize_t n = io_read_some(fd, ssl, buf, sizeof(buf));
        if (n <= 0) break;
        ssize_t rv = nghttp2_session_mem_recv(session, reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n));
        if (rv < 0) break;
        if (nghttp2_session_send(session) != 0) break;
    }

    nghttp2_session_del(session);
}

void GatewayServer::serve_http1_stream(int fd, SSL* ssl) {
    std::string leftover;
    // Allow up to kMaxKeepAliveRequests pipelined/keep-alive requests per connection
    for (int req_idx = 0; req_idx < kMaxKeepAliveRequests && running_.load(); ++req_idx) {
        HttpRequest req;
        auto parse_status = parse_http1_request(fd, ssl, leftover, req);
        if (parse_status == Http1ParseStatus::BodyTooLarge) {
            std::string body = JsonValue::object({
                {"error", JsonValue::object({
                    {"code", 413},
                    {"message", std::format("request body exceeds gateway limit ({} MiB)", kMaxRequestBodyBytes >> 20)},
                    {"status", "INVALID_ARGUMENT"},
                })},
            }).dump();
            std::string wire = std::format(
                "HTTP/1.1 413 Payload Too Large\r\n"
                "Content-Type: application/json; charset=utf-8\r\n"
                "Cache-Control: no-store\r\n"
                "Content-Length: {}\r\n"
                "Connection: close\r\n\r\n{}",
                body.size(), body);
            io_write_all(fd, ssl, wire);
            if (!ssl) ::shutdown(fd, SHUT_WR);
            break;
        }
        if (parse_status != Http1ParseStatus::Ok) break;

        bool keep_alive = !iequals_ascii(get_header(req.headers, "connection"), "close") &&
                          (req_idx + 1 < kMaxKeepAliveRequests);
        bool response_sent = false;
        bool is_chunked = false;
        std::atomic<bool> cancelled{false};

        StreamWriter writer;
        writer.cancelled = &cancelled;
        writer.send_full = [&](int status, const HttpHeaders& hdrs, std::string_view body) {
            if (response_sent) return;
            response_sent = true;
            std::string wire = std::format("HTTP/1.1 {} {}\r\n", status, http_reason_phrase(status));
            for (const auto& [k, v] : hdrs) {
                if (is_hop_header(k)) continue;
                wire += std::format("{}: {}\r\n", k, v);
            }
            wire += std::format("Content-Length: {}\r\n", body.size());
            wire += std::format("Connection: {}\r\n\r\n", keep_alive ? "keep-alive" : "close");
            wire.append(body);
            if (!io_write_all(fd, ssl, wire)) {
                cancelled.store(true);
                keep_alive = false;
            }
        };
        writer.begin_stream = [&](int status, const HttpHeaders& hdrs) -> bool {
            if (response_sent) return true;
            response_sent = true;
            is_chunked = true;
            std::string wire = std::format("HTTP/1.1 {} {}\r\n", status, http_reason_phrase(status));
            for (const auto& [k, v] : hdrs) {
                if (is_hop_header(k)) continue;
                wire += std::format("{}: {}\r\n", k, v);
            }
            wire += "Transfer-Encoding: chunked\r\n";
            wire += std::format("Connection: {}\r\n\r\n", keep_alive ? "keep-alive" : "close");
            if (!io_write_all(fd, ssl, wire)) {
                cancelled.store(true);
                keep_alive = false;
                return false;
            }
            return true;
        };
        writer.write_chunk = [&](std::string_view chunk) -> bool {
            if (chunk.empty()) return true;
            std::string frame = std::format("{:x}\r\n", chunk.size());
            frame.append(chunk);
            frame += "\r\n";
            if (!io_write_all(fd, ssl, frame)) {
                cancelled.store(true);
                keep_alive = false;
                return false;
            }
            return true;
        };
        writer.end_stream = [&]() {
            if (is_chunked) {
                io_write_all(fd, ssl, "0\r\n\r\n");
            }
        };

        dispatch_request(req, writer);
        if (!keep_alive) break;
    }
}

void GatewayServer::record_logical_request(bool is_subagent) {
    std::scoped_lock lk(telemetry_mu_);
    const auto now = std::chrono::steady_clock::now();
    const auto cutoff = now - std::chrono::hours(1);
    ++logical_total_requests_;
    total_req_times_.push_back(now);
    while (!total_req_times_.empty() && total_req_times_.front() < cutoff) {
        total_req_times_.pop_front();
    }
    if (is_subagent) {
        ++logical_subagent_requests_;
        subagent_req_times_.push_back(now);
        while (!subagent_req_times_.empty() && subagent_req_times_.front() < cutoff) {
            subagent_req_times_.pop_front();
        }
    }
}

void GatewayServer::record_provider_served(std::string_view provider_id) {
    if (provider_id.empty()) return;
    std::scoped_lock lk(telemetry_mu_);
    const auto now = std::chrono::steady_clock::now();
    const auto cutoff = now - std::chrono::hours(1);
    auto key = std::string(provider_id);
    ++provider_req_counts_[key];
    auto& q = provider_req_times_[key];
    q.push_back(now);
    while (!q.empty() && q.front() < cutoff) {
        q.pop_front();
    }
}

void GatewayServer::record_event(TelemetryEvent ev) {
    std::scoped_lock lk(telemetry_mu_);
    ++total_requests_;
    if (!ev.subagent_mode.empty()) ++subagent_requests_;
    recent_events_.push_back(std::move(ev));
    while (recent_events_.size() > kMaxRecentEvents) recent_events_.pop_front();
}

bool GatewayServer::check_admin_access(const HttpRequest& req, StreamWriter& writer) const {
    // DNS rebinding defense: Host must be loopback
    std::string host = get_header(req.headers, "host");
    if (!host.empty()) {
        std::string h = host;
        if (h.starts_with("[")) {
            auto end = h.find(']');
            if (end != std::string::npos) h = h.substr(1, end - 1);
        } else if (auto colon = h.rfind(':'); colon != std::string::npos) {
            h = h.substr(0, colon);
        }
        if (!HttpClient::is_loopback_host(h)) {
            write_json_resp(writer, 403, JsonValue::object({{"error", "non-loopback Host header rejected"}}));
            return false;
        }
    }
    // Cross-site browser request defense
    std::string sfs = to_lower_ascii(get_header(req.headers, "sec-fetch-site"));
    if (sfs == "cross-site") {
        write_json_resp(writer, 403, JsonValue::object({{"error", "cross-site request blocked"}}));
        return false;
    }
    std::string origin = get_header(req.headers, "origin");
    if (!origin.empty() && origin != "null") {
        auto parsed = parse_url(origin);
        if (!parsed || !HttpClient::is_loopback_host(parsed->host)) {
            write_json_resp(writer, 403, JsonValue::object({{"error", "non-loopback Origin rejected"}}));
            return false;
        }
    }
    return true;
}

void GatewayServer::dispatch_request(const HttpRequest& req, StreamWriter& writer) {
    if (req.path == "/healthz") {
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now() - started_at_).count();
        write_json_resp(writer, 200, JsonValue::object({
            {"ok", true},
            {"service", std::string(kAppName)},
            {"version", std::string(kAppVersion)},
            {"uptimeSec", uptime},
        }));
        return;
    }

    if (req.path == "/preload.js" && req.method == "GET") {
        if (!check_admin_access(req, writer)) return;
        HttpHeaders h;
        set_header(h, "Content-Type", "application/javascript; charset=utf-8");
        set_header(h, "Cache-Control", "no-store");
        writer.send_full(200, h, "/* Antigravity Custom Models standalone mode */\n");
        return;
    }

    if (req.path == "/" || req.path == "/ui" || req.path == "/ui/") {
        if (!check_admin_access(req, writer)) return;
        HttpHeaders h;
        set_header(h, "Content-Type", "text/html; charset=utf-8");
        set_header(h, "Cache-Control", "no-store");
        writer.send_full(200, h, kWebUiHtml);
        return;
    }

    if (req.path.starts_with("/api/")) {
        if (!check_admin_access(req, writer)) return;
        handle_admin_api(req, writer);
        return;
    }

    if (req.path == "/v1beta/models" || req.path == "/v1beta/models/" ||
        req.path == "/models" || req.path == "/models/" ||
        req.path.starts_with("/v1beta/models/") || req.path.starts_with("/v1/models/") ||
        req.path.starts_with("/models/")) {
        handle_gemini_proxy(req, writer);
        return;
    }

    if (is_cloudcode_path(req.path)) {
        handle_cloudcode(req, writer);
        return;
    }

    if (is_aicode_path(req.path)) {
        handle_aicode(req, writer);
        return;
    }

    write_json_resp(writer, 404, JsonValue::object({{"error", "not found: " + req.path}}));
}

void GatewayServer::handle_admin_api(const HttpRequest& req, StreamWriter& writer) {
    // Accept both /api/v1/... (standalone gateway) and /api/... (Sidecar-compatible alias)
    std::string api_path = req.path;
    if (api_path.starts_with("/api/") && !api_path.starts_with("/api/v1/")) {
        api_path = "/api/v1/" + api_path.substr(5);
    }

    if (api_path == "/api/v1/monitor" && req.method == "GET") {
        write_json_resp(writer, 200, monitor_.snapshot(get_query_param(req.query, "chat")));
        return;
    }

    if (api_path == "/api/v1/overview" && req.method == "GET") {
        Config cfg = store_.get();
        const auto now_steady = std::chrono::steady_clock::now();
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now_steady - started_at_).count();

        auto round2 = [](double v) -> double {
            return std::round(v * 100.0) / 100.0;
        };
        auto build_rpm_json = [&](const std::deque<std::chrono::steady_clock::time_point>& q,
                                  std::uint64_t cumulative_count,
                                  double elapsed_sec) -> JsonValue {
            std::size_t c1 = 0, c5 = 0, c15 = 0, c60 = 0;
            for (auto it = q.rbegin(); it != q.rend(); ++it) {
                const double age_s = std::chrono::duration<double>(now_steady - *it).count();
                if (age_s <= 60.0) ++c1;
                if (age_s <= 300.0) ++c5;
                if (age_s <= 900.0) ++c15;
                if (age_s <= 3600.0) ++c60;
                else break;
            }
            auto rate_for = [&](std::size_t count, double win_sec) -> double {
                if (count == 0 || elapsed_sec <= 0.0) return 0.0;
                double eff_min = std::max(1.0, std::min(elapsed_sec, win_sec)) / 60.0;
                return round2(static_cast<double>(count) / eff_min);
            };
            double session_avg = (cumulative_count == 0 || elapsed_sec <= 0.0)
                                     ? 0.0
                                     : round2(static_cast<double>(cumulative_count) / (std::max(1.0, elapsed_sec) / 60.0));
            return JsonValue::object({
                {"last1m", rate_for(c1, 60.0)},
                {"last5m", rate_for(c5, 300.0)},
                {"last15m", rate_for(c15, 900.0)},
                {"last60m", rate_for(c60, 3600.0)},
                {"sessionAvg", session_avg},
                {"last1mCount", static_cast<std::int64_t>(c1)},
                {"last5mCount", static_cast<std::int64_t>(c5)},
                {"last15mCount", static_cast<std::int64_t>(c15)},
                {"last60mCount", static_cast<std::int64_t>(c60)},
                {"totalCount", static_cast<std::int64_t>(cumulative_count)},
                {"windowSec", round2(elapsed_sec)},
            });
        };

        JsonArray recent;
        std::uint64_t total = 0, sub_total = 0, pass_total = 0, quota_fb_total = 0, bal_fb_total = 0;
        JsonValue subagent_rpm = JsonValue::object();
        JsonValue total_rpm = JsonValue::object();
        JsonValue provider_stats = JsonValue::object();
        {
            std::scoped_lock lk(telemetry_mu_);
            const double metrics_elapsed = std::chrono::duration<double>(now_steady - metrics_started_at_).count();
            total = total_requests_;
            sub_total = subagent_requests_;
            pass_total = passthrough_requests_;
            quota_fb_total = quota_fallback_requests_;
            bal_fb_total = balance_failover_requests_;
            subagent_rpm = build_rpm_json(subagent_req_times_, logical_subagent_requests_, metrics_elapsed);
            total_rpm = build_rpm_json(total_req_times_, logical_total_requests_, metrics_elapsed);
            for (const auto& [pid, cnt] : provider_req_counts_) {
                auto qit = provider_req_times_.find(pid);
                if (qit != provider_req_times_.end()) {
                    provider_stats.set(pid, build_rpm_json(qit->second, cnt, metrics_elapsed));
                }
            }
            for (const auto& ev : recent_events_) {
                recent.push_back(JsonValue::object({
                    {"id", ev.id},
                    {"timestampMs", ev.timestamp_ms},
                    {"requestedModel", ev.requested_model},
                    {"targetRef", ev.target_ref},
                    {"providerId", ev.provider_id},
                    {"routeReason", ev.route_reason},
                    {"subagentMode", ev.subagent_mode},
                    {"chatId", ev.chat_id},
                    {"viaCloudCode", ev.via_cloudcode},
                    {"stream", ev.stream},
                    {"status", ev.status},
                    {"inputTokens", ev.input_tokens},
                    {"outputTokens", ev.output_tokens},
                    {"cacheReadTokens", ev.cache_read_tokens},
                    {"reasoningTokens", ev.reasoning_tokens},
                    {"imagesSent", ev.images_sent},
                    {"ttftMs", ev.ttft_ms},
                    {"latencyMs", ev.latency_ms},
                    {"error", ev.error},
                }));
            }
        }

        auto bal_states = guard_.balance_exhausted_snapshot();
        JsonArray exhausted_arr;
        for (const auto& st : bal_states) {
            exhausted_arr.push_back(JsonValue::object({
                {"providerId", st.provider_id},
                {"error", st.error},
                {"switchedToRef", st.switched_to_ref},
                {"triggeredAtMs", st.triggered_at_ms},
            }));
        }
        JsonValue balance_failover = JsonValue::object({
            {"active", !bal_states.empty()},
            {"failoverRequests", static_cast<std::int64_t>(bal_fb_total)},
            {"exhaustedProviders", std::move(exhausted_arr)},
        });

        JsonValue provider_queues = JsonValue::object();
        auto q_snaps = guard_.queue_snapshot();
        for (const auto& qs : q_snaps) {
            provider_queues.set(qs.provider_id, JsonValue::object({
                {"maxRpm", qs.max_rpm},
                {"windowCount", qs.window_count},
                {"queued", qs.queued},
                {"totalWaits", static_cast<std::int64_t>(qs.total_waits)},
                {"avgWaitMs", qs.avg_wait_ms},
            }));
        }
        // Also surface configured maxRpm for providers that have not dispatched yet
        for (const auto& p : cfg.providers) {
            if (p.max_rpm > 0 && !provider_queues.contains(p.id)) {
                provider_queues.set(p.id, JsonValue::object({
                    {"maxRpm", p.max_rpm},
                    {"windowCount", 0},
                    {"queued", 0},
                    {"totalWaits", std::int64_t{0}},
                    {"avgWaitMs", std::int64_t{0}},
                }));
            }
        }

        write_json_resp(writer, 200, JsonValue::object({
            {"ok", true},
            {"version", std::string(kAppVersion)},
            {"endpoint", cfg.endpoint_base()},
            {"uptimeSec", uptime},
            {"totalRequests", static_cast<std::int64_t>(total)},
            {"subagentRequests", static_cast<std::int64_t>(sub_total)},
            {"passthroughRequests", static_cast<std::int64_t>(pass_total)},
            {"quotaFallbackRequests", static_cast<std::int64_t>(quota_fb_total)},
            {"balanceFailoverRequests", static_cast<std::int64_t>(bal_fb_total)},
            {"subagentRpm", std::move(subagent_rpm)},
            {"totalRpm", std::move(total_rpm)},
            {"providerStats", std::move(provider_stats)},
            {"providerQueues", std::move(provider_queues)},
            {"balanceFailover", std::move(balance_failover)},
            {"cloudcodeQuotaFallback", cfg.routing.cloudcode_quota_fallback},
            {"forceAllSubagents", cfg.routing.subagents.force_all_subagents},
            {"defaultSubagentModel", cfg.routing.subagents.default_model},
            {"recent", std::move(recent)},
        }));
        return;
    }

    if (api_path == "/api/v1/presets" && req.method == "GET") {
        JsonArray arr;
        for (const auto& pr : builtin_presets()) {
            JsonArray effs;
            for (const auto& e : pr.efforts) effs.emplace_back(e);
            arr.push_back(JsonValue::object({
                {"id", pr.id},
                {"name", pr.name},
                {"api", std::string(dialect_to_string(pr.api))},
                {"baseUrl", pr.base_url},
                {"apiKeyEnv", pr.api_key_env},
                {"defaultModel", pr.default_model},
                {"requiresKey", pr.requires_key},
                {"contextWindow", pr.context_window},
                {"maxOutputTokens", pr.max_output_tokens},
                {"defaultMaxOutput", pr.default_max_output},
                {"reasoning", pr.reasoning},
                {"supportsImages", pr.supports_images},
                {"preserveReasoning", pr.preserve_reasoning},
                {"defaultMaxRpm", pr.default_max_rpm},
                {"efforts", std::move(effs)},
            }));
        }
        write_json_resp(writer, 200, JsonValue::object({{"ok", true}, {"presets", std::move(arr)}}));
        return;
    }

    if (api_path == "/api/v1/config") {
        if (req.method == "GET") {
            write_json_resp(writer, 200, config_to_json(store_.get(), true));
            return;
        }
        if (req.method == "PUT" || req.method == "POST") {
            auto parsed = parse_json(req.body);
            if (!parsed) {
                write_json_resp(writer, 400, JsonValue::object({{"error", "invalid JSON: " + parsed.error()}}));
                return;
            }
            auto next = config_from_json(*parsed);
            if (!next) {
                write_json_resp(writer, 400, JsonValue::object({{"error", next.error()}}));
                return;
            }
            merge_preserved_secrets(*next, store_.get());
            if (auto saved = store_.save(*next); !saved) {
                write_json_resp(writer, 400, JsonValue::object({{"error", saved.error()}}));
                return;
            }
            JsonValue resp = JsonValue::object({
                {"ok", true},
                {"config", config_to_json(store_.get(), true)},
            });
            if (get_query_param(req.query, "sync") == "1") {
                if (auto sync = apply_antigravity_sync(store_.get()); sync) {
                    resp.set("sync", sync_report_to_json(*sync));
                }
            }
            write_json_resp(writer, 200, resp);
            return;
        }
        write_json_resp(writer, 405, JsonValue::object({{"error", "method not allowed"}}));
        return;
    }

    if ((api_path == "/api/v1/providers/test" || api_path == "/api/v1/providers/models") && req.method == "POST") {
        auto parsed = parse_json(req.body);
        if (!parsed || !parsed->is_object()) {
            write_json_resp(writer, 400, JsonValue::object({{"error", "invalid JSON body"}}));
            return;
        }
        std::string pid = parsed->find("providerId") ? parsed->find("providerId")->as_string() : "";
        Config cfg = store_.get();
        const ProviderConfig* target = nullptr;
        for (const auto& p : cfg.providers) {
            if (p.id == pid) { target = &p; break; }
        }
        if (!target) {
            write_json_resp(writer, 404, JsonValue::object({{"error", "provider not found: " + pid}}));
            return;
        }
        std::string url = resolve_provider_models_endpoint(*target);
        HttpClientOptions copts;
        copts.connect_timeout_sec = 10;
        copts.read_timeout_sec = 20;
        copts.allow_insecure_lan = cfg.server.allow_insecure_lan;
        auto t0 = std::chrono::steady_clock::now();
        auto r = http_client_.request("GET", url, build_provider_headers(*target), "", copts);
        auto latency = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (!r) {
            write_json_resp(writer, 502, JsonValue::object({{"ok", false}, {"error", redact_secret(r.error(), *target)}}));
            return;
        }
        if (r->status < 200 || r->status >= 300) {
            write_json_resp(writer, 200, JsonValue::object({
                {"ok", false},
                {"status", r->status},
                {"latencyMs", latency},
                {"error", std::format("upstream returned HTTP {}", r->status)},
            }));
            return;
        }
        JsonArray model_ids;
        if (auto body_json = parse_json(r->body); body_json && body_json->is_object()) {
            const JsonValue* arr = body_json->find("data");
            if (!arr || !arr->is_array()) arr = body_json->find("models");
            if (arr && arr->is_array()) {
                for (const auto& item : arr->as_array()) {
                    if (item.is_object() && item.find("id") && item.find("id")->is_string()) {
                        model_ids.emplace_back(item.find("id")->as_string());
                    } else if (item.is_object() && item.find("name") && item.find("name")->is_string()) {
                        model_ids.emplace_back(item.find("name")->as_string());
                    }
                }
            }
        }
        write_json_resp(writer, 200, JsonValue::object({
            {"ok", true},
            {"status", r->status},
            {"latencyMs", latency},
            {"modelCount", static_cast<int>(model_ids.size())},
            {"models", std::move(model_ids)},
        }));
        return;
    }

    if (api_path == "/api/v1/antigravity/sync" && req.method == "POST") {
        auto sync = apply_antigravity_sync(store_.get());
        if (!sync) {
            write_json_resp(writer, 500, JsonValue::object({{"ok", false}, {"error", sync.error()}}));
            return;
        }
        write_json_resp(writer, 200, JsonValue::object({{"ok", true}, {"sync", sync_report_to_json(*sync)}}));
        return;
    }

    if (api_path == "/api/v1/metrics/reset" && req.method == "POST") {
        std::scoped_lock lk(telemetry_mu_);
        metrics_started_at_ = std::chrono::steady_clock::now();
        total_requests_ = 0;
        subagent_requests_ = 0;
        logical_total_requests_ = 0;
        logical_subagent_requests_ = 0;
        passthrough_requests_ = 0;
        quota_fallback_requests_ = 0;
        balance_failover_requests_ = 0;
        total_req_times_.clear();
        subagent_req_times_.clear();
        provider_req_counts_.clear();
        provider_req_times_.clear();
        recent_events_.clear();
        monitor_.reset();
        write_json_resp(writer, 200, JsonValue::object({{"ok", true}}));
        return;
    }

    if ((api_path == "/api/v1/breaker/reset" || api_path == "/api/v1/failover/reset") && req.method == "POST") {
        guard_.reset_breakers();
        {
            std::scoped_lock lk(upstream_mu_);
            quota_cooldown_until_.clear();
        }
        write_json_resp(writer, 200, JsonValue::object({{"ok", true}}));
        return;
    }

    write_json_resp(writer, 404, JsonValue::object({{"error", "unknown admin API route"}}));
}

void GatewayServer::handle_gemini_proxy(const HttpRequest& req, StreamWriter& writer) {
    if (req.method == "GET" &&
        (req.path == "/v1beta/models" || req.path == "/v1beta/models/" ||
         req.path == "/models" || req.path == "/models/")) {
        write_json_resp(writer, 200, build_gemini_model_list(store_.get()));
        return;
    }

    if (req.method != "POST") {
        write_gemini_error(writer, 405, "method not allowed");
        return;
    }

    auto parsed_path = parse_gemini_action_path(req.path);
    if (!parsed_path) {
        write_gemini_error(writer, 404, "unsupported Gemini endpoint: " + req.path);
        return;
    }

    Config cfg = store_.get();
    ModelIndex index(cfg);
    auto [requested_model, explicit_effort] = split_model_effort_suffix(index, parsed_path->model);

    auto body_json = parse_json(req.body);
    if (!body_json || !body_json->is_object()) {
        write_gemini_error(writer, 400, "invalid Gemini JSON request");
        return;
    }

    if (parsed_path->action == "countTokens") {
        auto sig = extract_request_signals(*body_json);
        write_json_resp(writer, 200, JsonValue::object({{"totalTokens", sig.approx_input_tokens}}));
        return;
    }

    auto resolve_fn = [&](std::string_view sel) -> std::optional<std::string> {
        if (auto t = index.resolve_explicit(sel); t) return t->ref;
        return std::nullopt;
    };
    auto prep = subagent_bridge_.prepare_request_in_place(*body_json, cfg, resolve_fn);
    auto sig = extract_request_signals(*body_json);

    // If the model isn't configured AND isn't overridden by subagent routing AND the caller
    // supplied a real Google API key (not our sentinel), passthrough to Google Gemini upstream.
    bool is_subagent_target =
        prep.is_bridged_subagent ||
        (sig.is_subagent() &&
         (cfg.routing.subagents.force_all_subagents ||
          cfg.routing.subagents.per_mode.contains(normalize_subagent_mode(sig.subagent_mode))));

    if (!is_subagent_target && !index.is_explicitly_configured(requested_model)) {
        std::string api_key = get_header(req.headers, "x-goog-api-key");
        if (api_key.empty()) api_key = get_query_param(req.query, "key");
        if (!api_key.empty() && api_key != kLocalApiKeySentinel) {
            ResolveContext qctx{
                .requested_model = requested_model,
                .signals = sig,
                .is_bridged_subagent = prep.is_bridged_subagent,
                .bridged_model_ref = prep.forced_model_ref,
                .bridged_subagent_type = prep.subagent_type,
            };
            auto qplan = resolve_cloudcode_quota_fallback(cfg, index, qctx, &guard_);
            const std::string qkey = "gemini:" + (requested_model.empty() ? std::string("default") : requested_model);
            bool in_cooldown = false;
            if (qplan && cfg.routing.cloudcode_quota_cooldown_sec > 0) {
                std::scoped_lock lk(upstream_mu_);
                if (auto it = quota_cooldown_until_.find(qkey); it != quota_cooldown_until_.end()) {
                    if (std::chrono::steady_clock::now() < it->second) in_cooldown = true;
                    else quota_cooldown_until_.erase(it);
                }
            }
            int aborted_status = 0;
            if (!in_cooldown) {
                proxy_upstream_passthrough(req, {gemini_upstream()}, {}, false, {}, writer,
                                           qplan.has_value(), &aborted_status);
                if (aborted_status != 429) return;
                if (cfg.routing.cloudcode_quota_cooldown_sec > 0) {
                    std::scoped_lock lk(upstream_mu_);
                    quota_cooldown_until_[qkey] = std::chrono::steady_clock::now() +
                                                  std::chrono::seconds(cfg.routing.cloudcode_quota_cooldown_sec);
                }
            }
            if (qplan) {
                auto lease = guard_.acquire();
                if (!lease) {
                    write_gemini_error(writer, 429, "[antigravity-custom-models guardrail] " + lease.error());
                    return;
                }
                {
                    std::scoped_lock lk(telemetry_mu_);
                    ++quota_fallback_requests_;
                }
                bool is_stream = (parsed_path->action == "streamGenerateContent");
                bool want_sse = iequals_ascii(get_query_param(req.query, "alt"), "sse") ||
                                (is_stream && get_header(req.headers, "accept").find("text/event-stream") != std::string::npos);
                execute_custom_plan(cfg, *qplan, prep.body, prep, requested_model, is_stream, want_sse, false, writer);
                return;
            }
            return;
        }
    }

    auto lease = guard_.acquire();
    if (!lease) {
        write_gemini_error(writer, 429, "[antigravity-custom-models guardrail] " + lease.error());
        return;
    }

    ResolveContext rctx{
        .requested_model = requested_model,
        .signals = sig,
        .is_bridged_subagent = prep.is_bridged_subagent,
        .bridged_model_ref = prep.forced_model_ref,
        .bridged_subagent_type = prep.subagent_type,
    };
    auto plan = resolve_route(cfg, index, rctx, &guard_);
    if (!plan) {
        write_gemini_error(writer, 503, plan.error());
        return;
    }

    if (!explicit_effort.empty() && !sig.is_compaction &&
        plan->primary.reason != "background-guard" && !plan->primary.reason.starts_with("subagent:")) {
        if (plan->primary.effort_override.empty()) plan->primary.effort_override = explicit_effort;
        for (auto& fb : plan->fallbacks) {
            if (fb.effort_override.empty() && fb.model.reasoning) fb.effort_override = explicit_effort;
        }
    }

    bool is_stream = (parsed_path->action == "streamGenerateContent");
    bool want_sse = iequals_ascii(get_query_param(req.query, "alt"), "sse") ||
                    (is_stream && get_header(req.headers, "accept").find("text/event-stream") != std::string::npos);

    execute_custom_plan(cfg, *plan, *body_json, prep, requested_model, is_stream, want_sse, false, writer);
}

void GatewayServer::handle_cloudcode(const HttpRequest& req, StreamWriter& writer) {
    auto upstreams = cloudcode_upstreams();

    if (req.method == "POST" && req.path == "/v1internal:fetchAvailableModels") {
        proxy_upstream_and_mutate_json(req, upstreams, [this](JsonValue& doc, const Config& cfg) {
            auto snap = inject_custom_models_into_catalog(doc, cfg);
            std::scoped_lock lk(upstream_mu_);
            catalog_snap_ = std::move(snap);
        }, writer);
        return;
    }

    if (req.method == "POST" && req.path == "/v1internal:listExperiments") {
        proxy_upstream_and_mutate_json(req, upstreams, [this](JsonValue& doc, const Config& cfg) {
            CatalogSnapshot snap;
            {
                std::scoped_lock lk(upstream_mu_);
                snap = catalog_snap_;
            }
            inject_orchestrator_roles_into_experiments(doc, cfg, snap);
        }, writer);
        return;
    }

    if (req.method == "POST" && is_cloudcode_generation_path(req.path)) {
        Config cfg = store_.get();
        ModelIndex index(cfg);

        // Decompress gzip only if needed (zero-copy view when uncompressed)
        std::string decompressed;
        std::string_view decoded_view = req.body;
        bool was_gzip = iequals_ascii(trim_ascii(get_header(req.headers, "content-encoding")), "gzip");
        if (was_gzip) {
            if (auto gunz = gunzip_bounded(req.body); gunz) {
                decompressed = std::move(*gunz);
                decoded_view = decompressed;
            }
        }

        std::string forward_body;
        bool strip_enc = false;
        std::function<JsonValue(const JsonValue&)> resp_rewriter;
        bool parsed_ok = false;
        std::optional<RoutePlan> quota_plan;
        std::string quota_key;
        std::string quota_request_json;
        bool in_quota_cooldown = false;
        std::string req_model;
        SubagentBridge::PreparedRequest prep;
        RequestSignals sig;

        if (auto env_json = parse_json(decoded_view); env_json && env_json->is_object()) {
            parsed_ok = true;
            std::string().swap(decompressed);  // Free decompressed buffer immediately after parse

            JsonValue* inner = env_json->find("request");
            bool has_wrapper = (inner && inner->is_object());
            JsonValue& gemini_node = has_wrapper ? *inner : *env_json;
            req_model = env_json->find("model") ? env_json->find("model")->as_string() : "";

            auto resolve_fn = [&](std::string_view sel) -> std::optional<std::string> {
                if (auto t = index.resolve_explicit(sel); t) return t->ref;
                return std::nullopt;
            };
            const bool bridge_active = cfg.routing.subagents.inject_invoke_subagent_bridge && !index.empty();
            if (bridge_active) {
                prep = subagent_bridge_.prepare_request_in_place(gemini_node, cfg, resolve_fn);
            } else {
                prep = SubagentBridge::PreparedRequest{};
                // Monitoring still needs the per-chat scope even when the invoke_subagent bridge is off.
                prep.conversation_scope = SubagentBridge::extract_conversation_scope(gemini_node);
            }
            sig = extract_request_signals(gemini_node);

            // Check whether this native CloudCode generation call is a subagent that must be
            // rerouted to a custom OpenAI/Anthropic-compatible model!
            if (req.path.ends_with(":generateContent") || req.path.ends_with(":streamGenerateContent")) {
                ResolveContext rctx{
                    .requested_model = req_model,
                    .signals = sig,
                    .is_bridged_subagent = prep.is_bridged_subagent,
                    .bridged_model_ref = prep.forced_model_ref,
                    .bridged_subagent_type = prep.subagent_type,
                };
                if (auto sub_plan = resolve_cloudcode_subagent_override(cfg, index, rctx, &guard_); sub_plan) {
                    auto lease = guard_.acquire();
                    if (!lease) {
                        write_gemini_error(writer, 429, "[antigravity-custom-models guardrail] " + lease.error());
                        return;
                    }
                    bool is_stream = req.path.ends_with(":streamGenerateContent");
                    bool want_sse = iequals_ascii(get_query_param(req.query, "alt"), "sse") || is_stream;
                    execute_custom_plan(cfg, *sub_plan, gemini_node, prep, req_model, is_stream, want_sse, true, writer);
                    return;
                }
            }

            // Native parent model call -> passthrough to Google CloudCode.
            // Sanitize legacy synthetic thought signatures in-place (zero re-parsing).
            bool sanitized = sanitize_cloudcode_json(*env_json);
            bool need_reserialize = (bridge_active && prep.modified) || sanitized;
            if (need_reserialize) {
                std::string dumped = env_json->dump();
                if (was_gzip) {
                    if (auto gz = gzip_compress(dumped, 1); gz) {
                        forward_body = std::move(*gz);
                        strip_enc = false;
                    } else {
                        forward_body = std::move(dumped);
                        strip_enc = true;
                    }
                } else {
                    forward_body = std::move(dumped);
                }
            }

            if (bridge_active) {
                std::string pscope = prep.conversation_scope;
                resp_rewriter = [this, cfg, index, pscope](const JsonValue& payload) {
                    auto rfn = [&](std::string_view sel) -> std::optional<std::string> {
                        if (auto t = index.resolve_explicit(sel); t) return t->ref;
                        return std::nullopt;
                    };
                    return rewrite_cloudcode_envelope_payload(
                        payload,
                        [&](const JsonValue& g) { return subagent_bridge_.rewrite_response(g, pscope, cfg, rfn); });
                };
            }

            const bool is_gen = req.path.ends_with(":generateContent") || req.path.ends_with(":streamGenerateContent");
            if (is_gen && cfg.routing.cloudcode_quota_fallback && !index.empty()) {
                ResolveContext qctx{
                    .requested_model = req_model,
                    .signals = sig,
                    .is_bridged_subagent = prep.is_bridged_subagent,
                    .bridged_model_ref = prep.forced_model_ref,
                    .bridged_subagent_type = prep.subagent_type,
                };
                quota_plan = resolve_cloudcode_quota_fallback(cfg, index, qctx, &guard_);
                if (quota_plan) {
                    quota_key = "cloudcode:" + (req_model.empty() ? std::string("default") : req_model);
                    quota_request_json = gemini_node.dump();
                    if (cfg.routing.cloudcode_quota_cooldown_sec > 0) {
                        std::scoped_lock lk(upstream_mu_);
                        if (auto it = quota_cooldown_until_.find(quota_key); it != quota_cooldown_until_.end()) {
                            if (std::chrono::steady_clock::now() < it->second) in_quota_cooldown = true;
                            else quota_cooldown_until_.erase(it);
                        }
                    }
                }
            }
        }
        // env_json & decompressed are now freed before waiting on upstream I/O
        if (parsed_ok) {
            bool fallback_needed = quota_plan.has_value() && in_quota_cooldown;
            if (!fallback_needed) {
                int aborted_status = 0;
                proxy_upstream_passthrough(req, upstreams, forward_body, strip_enc, resp_rewriter, writer,
                                           quota_plan.has_value(), &aborted_status);
                if (aborted_status != 429) return;
                if (quota_plan) {
                    if (cfg.routing.cloudcode_quota_cooldown_sec > 0) {
                        std::scoped_lock lk(upstream_mu_);
                        quota_cooldown_until_[quota_key] = std::chrono::steady_clock::now() +
                                                           std::chrono::seconds(cfg.routing.cloudcode_quota_cooldown_sec);
                    }
                    fallback_needed = true;
                }
            }

            if (fallback_needed && quota_plan) {
                auto quota_req = parse_json(quota_request_json);
                if (!quota_req) {
                    write_gemini_error(writer, 500, "quota fallback request parse failed");
                    return;
                }
                auto lease = guard_.acquire();
                if (!lease) {
                    write_gemini_error(writer, 429, "[antigravity-custom-models guardrail] " + lease.error());
                    return;
                }
                {
                    std::scoped_lock lk(telemetry_mu_);
                    ++quota_fallback_requests_;
                }
                bool is_stream = req.path.ends_with(":streamGenerateContent");
                bool want_sse = iequals_ascii(get_query_param(req.query, "alt"), "sse") || is_stream;
                execute_custom_plan(cfg, *quota_plan, *quota_req, prep, req_model, is_stream, want_sse, true, writer);
                return;
            }
            return;
        }
    }

    proxy_upstream_passthrough(req, upstreams, {}, false, {}, writer);
}

void GatewayServer::handle_aicode(const HttpRequest& req, StreamWriter& writer) {
    auto upstreams = aicode_upstreams();
    if (req.method == "GET" && req.path.ends_with(":fetchConfig")) {
        proxy_upstream_and_mutate_json(req, upstreams, [this](JsonValue& doc, const Config& cfg) {
            CatalogSnapshot snap;
            {
                std::scoped_lock lk(upstream_mu_);
                snap = catalog_snap_;
            }
            inject_orchestrator_roles_into_aicode_config(doc, cfg, snap);
        }, writer);
        return;
    }
    proxy_upstream_passthrough(req, upstreams, {}, false, {}, writer);
}

void GatewayServer::execute_custom_plan(
    const Config& cfg,
    const RoutePlan& plan,
    const JsonValue& gemini_req,
    const SubagentBridge::PreparedRequest& prep,
    std::string_view requested_model,
    bool is_stream,
    bool want_sse,
    bool cloud_envelope,
    StreamWriter& writer) {

    ModelIndex index(cfg);
    auto sig = extract_request_signals(gemini_req);
    std::vector<ResolvedTarget> targets;
    targets.push_back(plan.primary);
    for (const auto& fb : plan.fallbacks) targets.push_back(fb);

    const bool logical_is_subagent = !plan.primary.subagent_mode.empty();
    record_logical_request(logical_is_subagent);

    const bool started_via_balance_failover =
        plan.primary.reason == "balance-failover" || plan.primary.reason == "quota-fallback:balance-failover";
    std::vector<std::string> balance_failed_providers;

    std::string req_id = random_hex(8);
    auto start_steady = std::chrono::steady_clock::now();
    auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch()).count();
    auto monitor_handle = monitor_.begin_request(
        prep.conversation_scope, requested_model, is_stream, logical_is_subagent);
    auto elapsed_ms = [&]() -> std::int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - start_steady).count();
    };
    auto finish_monitor = [&](int status, const UsageSnapshot& usage, std::int64_t latency_ms,
                              std::string_view error) {
        monitor_.finish_request(monitor_handle, status, usage.input_tokens, usage.output_tokens,
                                usage.thought_tokens, usage.cache_read_tokens, latency_ms, error);
    };

    int last_status = 502;
    std::string last_error = "all configured custom model targets failed";

    auto sleep_cancelable_ms = [&](int ms) {
        int remaining = ms;
        while (remaining > 0) {
            if (writer.cancelled && writer.cancelled->load()) return;
            int step = std::min(remaining, 50);
            std::this_thread::sleep_for(std::chrono::milliseconds(step));
            remaining -= step;
        }
    };

    auto is_transient_retryable = [](int status) {
        return status == 0 || status == 408 || status == 429 || status >= 500;
    };

    for (std::size_t idx = 0; idx < targets.size(); ++idx) {
        const auto& target = targets[idx];
        if (writer.cancelled && writer.cancelled->load()) {
            finish_monitor(499, UsageSnapshot{}, elapsed_ms(), "client cancelled");
            return;
        }
        if (idx > 0 && !guard_.allow_provider(target.provider.id)) continue;

        ProviderAttemptResult res;
        long long latency = 0;
        int max_attempts = (idx == 0) ? 4 : 2;
        for (int attempt = 0; attempt < max_attempts; ++attempt) {
            if (writer.cancelled && writer.cancelled->load()) {
                finish_monitor(499, UsageSnapshot{}, elapsed_ms(), "client cancelled");
                return;
            }
            if (target.provider.max_rpm > 0) {
                auto slot = guard_.wait_provider_slot(target.provider.id, target.provider.max_rpm, writer.cancelled);
                if (slot == SlotWaitStatus::Cancelled) {
                    finish_monitor(499, UsageSnapshot{}, elapsed_ms(), "client cancelled");
                    return;
                }
                if (slot == SlotWaitStatus::BalanceExhausted) {
                    res = ProviderAttemptResult{};
                    res.status = 402;
                    res.error = "provider balance exhausted while queued";
                    break;
                }
            }

            monitor_.set_target(
                monitor_handle, target.ref, target.model.id, target.model.name,
                target.provider.id, target.provider.name, target.reason);
            res = call_provider_target(
                cfg, target, gemini_req, prep, index, sig.approx_input_tokens,
                is_stream, want_sse, cloud_envelope, monitor_handle, writer);

            latency = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - start_steady).count();

            if (res.error.empty()) break;

            const bool bal = is_insufficient_balance_error(res.status, res.error);
            const bool rate_limited = (res.status == 429 && !res.stream_committed && !bal);
            const bool transient_pre_commit =
                !res.stream_committed && !bal && is_transient_retryable(res.status);

            // On upstream 429 (e.g. koi "Too many Stream requests. Slow down and retry shortly."),
            // retry on the SAME provider with gentle jittered exponential backoff before failing over.
            if (rate_limited) {
                max_attempts = 8;
                if (attempt + 1 < max_attempts) {
                    const int base_ms = std::min(6500, 1200 + attempt * 900);
                    const int jitter_ms = static_cast<int>((std::hash<std::string>{}(req_id) >> (attempt * 3)) % 600);
                    sleep_cancelable_ms(base_ms + jitter_ms);
                    if (writer.cancelled && writer.cancelled->load()) {
                        finish_monitor(499, UsageSnapshot{}, elapsed_ms(), "client cancelled");
                        return;
                    }
                    continue;
                }
                break;
            }

            // Retry transient pre-commit HTTP 5xx / connection blips (e.g. Koi 503 model_unavailable)
            // several times with exponential jittered backoff before failing over.
            const bool upstream_http_5xx =
                transient_pre_commit && (res.status == 0 || res.status >= 500 || res.error.starts_with("upstream HTTP "));
            if (upstream_http_5xx && idx == 0) {
                max_attempts = 4;
                if (attempt + 1 < max_attempts) {
                    const int base_ms = 900 + attempt * 1400;
                    const int jitter_ms = static_cast<int>((std::hash<std::string>{}(req_id) >> (attempt * 3 + 1)) % 500);
                    sleep_cancelable_ms(base_ms + jitter_ms);
                    if (writer.cancelled && writer.cancelled->load()) {
                        finish_monitor(499, UsageSnapshot{}, elapsed_ms(), "client cancelled");
                        return;
                    }
                    continue;
                }
                break;
            }
            if (attempt + 1 < max_attempts && transient_pre_commit) {
                sleep_cancelable_ms(600);
                if (writer.cancelled && writer.cancelled->load()) {
                    finish_monitor(499, UsageSnapshot{}, elapsed_ms(), "client cancelled");
                    return;
                }
                continue;
            }
            break;
        }

        if (res.error.empty()) {
            guard_.record_success(target.provider.id);
            record_provider_served(target.provider.id);
            std::string route_reason = target.reason;
            if (!balance_failed_providers.empty()) {
                for (const auto& fp : balance_failed_providers) {
                    guard_.set_balance_switched_to(fp, target.ref);
                }
                route_reason = "balance-failover";
            }
            if (started_via_balance_failover || !balance_failed_providers.empty()) {
                std::scoped_lock lk(telemetry_mu_);
                ++balance_failover_requests_;
            }
            monitor_.set_target(
                monitor_handle, target.ref, target.model.id, target.model.name,
                target.provider.id, target.provider.name, route_reason);
            const int ev_status = res.status > 0 ? res.status : 200;
            record_event(TelemetryEvent{
                .id = req_id,
                .timestamp_ms = now_ms,
                .requested_model = std::string(requested_model),
                .target_ref = target.ref,
                .provider_id = target.provider.id,
                .route_reason = std::move(route_reason),
                .subagent_mode = target.subagent_mode,
                .via_cloudcode = cloud_envelope,
                .stream = is_stream,
                .status = ev_status,
                .input_tokens = res.usage.input_tokens,
                .output_tokens = res.usage.output_tokens,
                .cache_read_tokens = res.usage.cache_read_tokens,
                .reasoning_tokens = res.usage.thought_tokens,
                .images_sent = monitor_.request_images_sent(monitor_handle),
                .chat_id = monitor_handle.chat_id,
                .ttft_ms = monitor_.request_ttft_ms(monitor_handle),
                .latency_ms = latency,
            });
            finish_monitor(ev_status, res.usage, latency, {});
            return;
        }

        std::string safe_err = redact_secret(res.error, target.provider);
        last_status = (res.status > 0 && !(res.status >= 200 && res.status < 300)) ? res.status : 503;
        last_error = safe_err;

        const bool balance_exhausted = is_insufficient_balance_error(res.status, safe_err);
        if (balance_exhausted) {
            guard_.mark_balance_exhausted(target.provider.id, safe_err);
            balance_failed_providers.push_back(target.provider.id);
        } else if (res.status == 0 || res.status == 429 || res.status >= 500) {
            guard_.record_failure(target.provider.id, safe_err);
        } else {
            guard_.record_neutral(target.provider.id);
        }

        record_event(TelemetryEvent{
            .id = req_id,
            .timestamp_ms = now_ms,
            .requested_model = std::string(requested_model),
            .target_ref = target.ref,
            .provider_id = target.provider.id,
            .route_reason = target.reason,
            .subagent_mode = target.subagent_mode,
            .via_cloudcode = cloud_envelope,
            .stream = is_stream,
            .status = last_status,
            .reasoning_tokens = res.usage.thought_tokens,
            .images_sent = monitor_.request_images_sent(monitor_handle),
            .chat_id = monitor_handle.chat_id,
            .ttft_ms = monitor_.request_ttft_ms(monitor_handle),
            .latency_ms = latency,
            .error = safe_err,
        });

        if (res.stream_committed) {
            finish_monitor(last_status, res.usage, latency, safe_err);
            return;
        }
        if (!balance_exhausted && !should_fallback_status(cfg.routing, last_status)) break;
    }

    finish_monitor(last_status, UsageSnapshot{}, elapsed_ms(), last_error);
    write_gemini_error(writer, last_status, last_error);
}

GatewayServer::ProviderAttemptResult GatewayServer::call_provider_target(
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
    StreamWriter& writer) {

    ProviderAttemptResult res;
    TranslateOptions topts{
        .provider = target.provider,
        .model = target.model,
        .stream = is_stream,
        .effort_override = target.effort_override,
        .prompt_cache = cfg.routing.prompt_cache_control,
        .skip_cache = target.skip_cache,
        .approx_input_tokens = approx_input_tokens,
        .replay_cache = &replay_cache_,
        .prompt_cache_key = prep.conversation_scope,
    };

    std::string body_str;
    int images_sent = 0;
    {
        std::expected<JsonValue, std::string> req_payload;
        switch (target.provider.api) {
            case ApiDialect::AnthropicMessages:
                req_payload = gemini_to_anthropic(gemini_req, topts);
                break;
            case ApiDialect::OpenAIResponses:
                req_payload = gemini_to_openai_responses(gemini_req, topts);
                break;
            case ApiDialect::OpenAIChat:
            default:
                req_payload = gemini_to_openai_chat(gemini_req, topts);
                break;
        }
        if (!req_payload) {
            res.status = 400;
            res.error = "request translation failed: " + req_payload.error();
            return res;
        }
        images_sent = count_provider_images(*req_payload);
        body_str = req_payload->dump();
    }  // Release translated JSON DOM before upstream streaming wait
    monitor_.note_images_sent(monitor_handle, images_sent);

    std::string endpoint = resolve_provider_endpoint(target.provider);
    HttpHeaders hdrs = build_provider_headers(target.provider);
    if (is_stream) set_header(hdrs, "Accept", "text/event-stream");

    HttpClientOptions copts;
    copts.read_timeout_sec = cfg.server.upstream_timeout_sec;
    copts.allow_insecure_lan = cfg.server.allow_insecure_lan;

    auto resolve_fn = [&](std::string_view sel) -> std::optional<std::string> {
        if (auto t = index.resolve_explicit(sel); t) return t->ref;
        return std::nullopt;
    };
    auto maybe_rewrite_out = [&](const JsonValue& g) -> JsonValue {
        if (!cfg.routing.subagents.inject_invoke_subagent_bridge) return g;
        return subagent_bridge_.rewrite_response(g, prep.conversation_scope, cfg, resolve_fn);
    };

    if (!is_stream) {
        auto http_res = http_client_.request("POST", endpoint, hdrs, body_str, copts, writer.cancelled);
        if (!http_res) {
            res.status = 0;
            res.error = http_res.error();
            return res;
        }
        res.status = http_res->status;
        if (http_res->status < 200 || http_res->status >= 300) {
            res.error = std::format("upstream HTTP {}: {}", http_res->status, http_res->body.substr(0, 512));
            return res;
        }
        auto parsed = parse_json(http_res->body);
        if (!parsed) {
            res.status = 502;
            res.error = "upstream returned invalid JSON: " + parsed.error();
            return res;
        }
        std::expected<std::pair<JsonValue, UsageSnapshot>, std::string> translated;
        switch (target.provider.api) {
            case ApiDialect::AnthropicMessages:
                translated = anthropic_unary_to_gemini(*parsed, target.ref, &replay_cache_);
                break;
            case ApiDialect::OpenAIResponses:
                translated = openai_responses_unary_to_gemini(*parsed, target.ref);
                break;
            case ApiDialect::OpenAIChat:
            default:
                translated = openai_chat_unary_to_gemini(*parsed, target.ref);
                break;
        }
        if (!translated) {
            res.status = 502;
            res.error = translated.error();
            return res;
        }
        res.usage = translated->second;
        monitor_.observe_gemini_chunk(monitor_handle, translated->first);
        JsonValue final_g = maybe_rewrite_out(translated->first);
        JsonValue out_payload = cloud_envelope ? wrap_cloudcode_response(final_g) : final_g;
        write_json_resp(writer, 200, out_payload);
        res.stream_committed = true;
        return res;
    }

    // Streaming path (SSE or JSON array stream)
    int upstream_status = 0;
    std::string error_body;
    SseParser sse_parser;
    OpenAIChatStreamTranslator oai_chat_tr(target.ref);
    OpenAIResponsesStreamTranslator oai_resp_tr(target.ref);
    AnthropicStreamTranslator anth_tr(target.ref, &replay_cache_);
    bool first_json_array_item = true;
    std::string stream_err;

    auto emit_gemini_chunk = [&](const JsonValue& g_chunk) {
        monitor_.observe_gemini_chunk(monitor_handle, g_chunk);
        if (!res.stream_committed) {
            HttpHeaders out_h;
            set_header(out_h, "Content-Type", want_sse ? "text/event-stream; charset=utf-8" : "application/json; charset=utf-8");
            set_header(out_h, "Cache-Control", "no-cache");
            if (!writer.begin_stream(200, out_h)) {
                stream_err = "downstream disconnected";
                return;
            }
            if (!want_sse) writer.write_chunk("[");
            res.stream_committed = true;
        }
        JsonValue rewritten = maybe_rewrite_out(g_chunk);
        JsonValue wire_obj = cloud_envelope ? wrap_cloudcode_response(rewritten) : rewritten;
        std::string payload = wire_obj.dump();
        if (want_sse) {
            if (!writer.write_chunk("data: " + payload + "\n\n")) {
                stream_err = "downstream write failed";
            }
        } else {
            std::string item = first_json_array_item ? payload : ("," + payload);
            first_json_array_item = false;
            if (!writer.write_chunk(item)) {
                stream_err = "downstream write failed";
            }
        }
    };

    auto meta = http_client_.stream_request(
        "POST", endpoint, hdrs, body_str,
        [&](const StreamResponseMeta& m) -> bool {
            upstream_status = m.status;
            res.status = m.status;
            return true;
        },
        [&](std::string_view chunk) -> bool {
            if (upstream_status < 200 || upstream_status >= 300) {
                if (error_body.size() < 4096) error_body.append(chunk.substr(0, 4096 - error_body.size()));
                return true;
            }
            sse_parser.feed(chunk, [&](const SseEvent& ev) {
                if (!stream_err.empty()) return;
                std::expected<void, std::string> r;
                switch (target.provider.api) {
                    case ApiDialect::AnthropicMessages:
                        r = anth_tr.on_sse_event(ev, emit_gemini_chunk);
                        break;
                    case ApiDialect::OpenAIResponses:
                        r = oai_resp_tr.on_sse_event(ev, emit_gemini_chunk);
                        break;
                    case ApiDialect::OpenAIChat:
                    default:
                        r = oai_chat_tr.on_sse_event(ev, emit_gemini_chunk);
                        break;
                }
                if (!r) stream_err = r.error();
            });
            return stream_err.empty();
        },
        copts, writer.cancelled);

    if (!meta) {
        res.status = upstream_status;
        res.error = meta.error();
        if (res.stream_committed) {
            if (!want_sse) writer.write_chunk("]");
            writer.end_stream();
        }
        return res;
    }

    if (upstream_status < 200 || upstream_status >= 300) {
        res.status = upstream_status;
        res.error = std::format("upstream HTTP {}: {}", upstream_status, error_body.substr(0, 512));
        return res;
    }

    if (stream_err.empty()) {
        sse_parser.finish([&](const SseEvent& ev) {
            if (!stream_err.empty()) return;
            std::expected<void, std::string> r;
            switch (target.provider.api) {
                case ApiDialect::AnthropicMessages: r = anth_tr.on_sse_event(ev, emit_gemini_chunk); break;
                case ApiDialect::OpenAIResponses: r = oai_resp_tr.on_sse_event(ev, emit_gemini_chunk); break;
                case ApiDialect::OpenAIChat:
                default: r = oai_chat_tr.on_sse_event(ev, emit_gemini_chunk); break;
            }
            if (!r) stream_err = r.error();
        });
    }

    switch (target.provider.api) {
        case ApiDialect::AnthropicMessages:
            if (stream_err.empty()) anth_tr.finish(emit_gemini_chunk);
            res.usage = anth_tr.usage();
            break;
        case ApiDialect::OpenAIResponses:
            if (stream_err.empty()) oai_resp_tr.finish(emit_gemini_chunk);
            res.usage = oai_resp_tr.usage();
            break;
        case ApiDialect::OpenAIChat:
        default:
            if (stream_err.empty()) oai_chat_tr.finish(emit_gemini_chunk);
            res.usage = oai_chat_tr.usage();
            break;
    }

    if (res.stream_committed) {
        if (!want_sse) writer.write_chunk("]");
        writer.end_stream();
    }
    if (!stream_err.empty()) {
        res.error = stream_err;
        if (!res.stream_committed && res.status >= 200 && res.status < 300) {
            // Upstream sent HTTP 200 SSE headers then returned an in-stream error payload
            // (e.g. "The model is unavailable." or balance/rate-limit) before emitting any
            // content chunks. Normalize to a retryable/failover HTTP status instead of
            // returning a bogus HTTP 200 error downstream.
            std::string low = to_lower_ascii(stream_err);
            if (is_insufficient_balance_error(0, stream_err)) {
                res.status = 402;
            } else if (low.find("rate") != std::string::npos ||
                       low.find("too many") != std::string::npos ||
                       low.find("429") != std::string::npos ||
                       low.find("quota") != std::string::npos) {
                res.status = 429;
            } else {
                res.status = 503;
            }
        }
    } else if (!res.stream_committed && upstream_status >= 200 && upstream_status < 300) {
        res.status = 503;
        res.error = "upstream closed stream without emitting content";
    }
    return res;
}

void GatewayServer::proxy_upstream_and_mutate_json(
    const HttpRequest& req,
    const std::vector<std::string>& upstreams,
    const std::function<void(JsonValue&, const Config&)>& mutate,
    StreamWriter& writer) {

    {
        std::scoped_lock lk(telemetry_mu_);
        ++passthrough_requests_;
    }

    HttpHeaders fwd;
    for (const auto& [k, v] : req.headers) {
        if (is_hop_header(k) || iequals_ascii(k, "accept-encoding")) continue;
        fwd.emplace(k, v);
    }
    set_header(fwd, "Accept-Encoding", "gzip");

    HttpClientOptions copts;
    copts.read_timeout_sec = 60;
    copts.allow_insecure_lan = true;

    HttpResponse chosen;
    bool got_resp = false;
    std::string last_err = "upstream unreachable";

    for (std::size_t i = 0; i < upstreams.size(); ++i) {
        std::string url = join_url_path(upstreams[i], req.target);
        auto r = http_client_.request(req.method, url, fwd, req.body, copts, writer.cancelled);
        if (!r) {
            last_err = r.error();
            continue;
        }
        bool retryable = (i + 1 < upstreams.size()) &&
                         (r->status == 401 || r->status == 403 || r->status == 404 || r->status == 429 || r->status >= 500);
        chosen = std::move(*r);
        got_resp = true;
        if (!retryable) break;
    }

    if (!got_resp) {
        write_json_resp(writer, 502, JsonValue::object({{"error", "upstream error: " + last_err}}));
        return;
    }

    if (chosen.status != 200) {
        HttpHeaders out_h = chosen.headers;
        remove_header(out_h, "transfer-encoding");
        remove_header(out_h, "content-length");
        writer.send_full(chosen.status, out_h, chosen.body);
        return;
    }

    std::string raw_body = chosen.body;
    if (iequals_ascii(trim_ascii(get_header(chosen.headers, "content-encoding")), "gzip")) {
        if (auto d = gunzip_bounded(raw_body); d) raw_body = std::move(*d);
    }

    auto parsed = parse_json(raw_body);
    if (!parsed) {
        HttpHeaders out_h = chosen.headers;
        remove_header(out_h, "content-encoding");
        writer.send_full(200, out_h, raw_body);
        return;
    }

    mutate(*parsed, store_.get());

    HttpHeaders out_h = chosen.headers;
    remove_header(out_h, "content-encoding");
    set_header(out_h, "Content-Type", "application/json; charset=utf-8");
    writer.send_full(200, out_h, parsed->dump());
}

void GatewayServer::proxy_upstream_passthrough(
    const HttpRequest& req,
    const std::vector<std::string>& upstreams,
    std::string_view override_body,
    bool strip_content_encoding,
    const std::function<JsonValue(const JsonValue&)>& rewrite_json_payload,
    StreamWriter& writer,
    bool abort_on_quota_exhausted,
    int* out_aborted_status) {

    if (out_aborted_status) *out_aborted_status = 0;

    {
        std::scoped_lock lk(telemetry_mu_);
        ++passthrough_requests_;
    }

    HttpHeaders fwd;
    for (const auto& [k, v] : req.headers) {
        if (is_hop_header(k)) continue;
        if (strip_content_encoding && iequals_ascii(k, "content-encoding")) continue;
        if (rewrite_json_payload && iequals_ascii(k, "accept-encoding")) continue;
        fwd.emplace(k, v);
    }
    if (rewrite_json_payload) {
        set_header(fwd, "Accept-Encoding", "identity");
    }

    std::string_view body_to_send = override_body.empty() ? std::string_view(req.body) : override_body;
    HttpClientOptions copts;
    copts.read_timeout_sec = store_.get().server.upstream_timeout_sec;
    copts.allow_insecure_lan = true;

    std::string last_err = "upstream unreachable";

    for (std::size_t i = 0; i < upstreams.size(); ++i) {
        std::string url = join_url_path(upstreams[i], req.target);
        bool retry_next = false;
        bool aborted_quota = false;
        bool headers_sent = false;
        bool is_sse_rewrite = false;
        bool is_json_rewrite = false;
        std::string json_buf;
        SseParser sse_parser;
        int resp_status = 200;
        HttpHeaders resp_headers;

        auto meta = http_client_.stream_request(
            req.method, url, fwd, body_to_send,
            [&](const StreamResponseMeta& m) -> bool {
                resp_status = m.status;
                resp_headers = m.headers;
                if (i + 1 < upstreams.size() &&
                    (m.status == 401 || m.status == 403 || m.status == 404 || m.status == 429 || m.status >= 500)) {
                    retry_next = true;
                    return false;
                }
                if (abort_on_quota_exhausted && m.status == 429) {
                    aborted_quota = true;
                    return false;
                }
                std::string ct = to_lower_ascii(get_header(m.headers, "content-type"));
                bool ok_2xx = (m.status >= 200 && m.status < 300);
                if (rewrite_json_payload && ok_2xx) {
                    if (ct.find("text/event-stream") != std::string::npos) {
                        is_sse_rewrite = true;
                        HttpHeaders out_h = m.headers;
                        remove_header(out_h, "content-encoding");
                        headers_sent = writer.begin_stream(m.status, out_h);
                        return headers_sent;
                    }
                    if (ct.find("application/json") != std::string::npos) {
                        is_json_rewrite = true;
                        return true;  // buffer unary JSON to rewrite invoke_subagent calls
                    }
                }
                headers_sent = writer.begin_stream(m.status, m.headers);
                return headers_sent;
            },
            [&](std::string_view chunk) -> bool {
                if (retry_next) return false;
                if (is_json_rewrite) {
                    json_buf.append(chunk);
                    return true;
                }
                if (is_sse_rewrite) {
                    bool ok = true;
                    sse_parser.feed(chunk, [&](const SseEvent& ev) {
                        if (!ok) return;
                        std::string data_out = ev.data;
                        std::string trimmed = trim_ascii(ev.data);
                        if (!trimmed.empty() && trimmed != "[DONE]") {
                            if (auto p = parse_json(trimmed); p) {
                                data_out = rewrite_json_payload(*p).dump();
                            }
                        }
                        std::string frame;
                        if (!ev.event.empty()) frame += "event: " + ev.event + "\n";
                        frame += "data: " + data_out + "\n\n";
                        ok = writer.write_chunk(frame);
                    });
                    return ok;
                }
                return writer.write_chunk(chunk);
            },
            copts, writer.cancelled);

        if (retry_next) continue;
        if (aborted_quota) {
            if (out_aborted_status) *out_aborted_status = resp_status;
            return;
        }
        if (!meta) {
            last_err = meta.error();
            if (headers_sent) {
                writer.end_stream();
                return;
            }
            continue;
        }
        if (is_json_rewrite) {
            std::string body_out = json_buf;
            if (iequals_ascii(trim_ascii(get_header(resp_headers, "content-encoding")), "gzip")) {
                if (auto d = gunzip_bounded(body_out); d) body_out = std::move(*d);
            }
            if (auto p = parse_json(body_out); p) {
                body_out = rewrite_json_payload(*p).dump();
            }
            HttpHeaders out_h = resp_headers;
            remove_header(out_h, "content-encoding");
            writer.send_full(resp_status, out_h, body_out);
            return;
        }
        if (is_sse_rewrite) {
            sse_parser.finish([&](const SseEvent& ev) {
                std::string data_out = ev.data;
                if (auto p = parse_json(trim_ascii(ev.data)); p) data_out = rewrite_json_payload(*p).dump();
                std::string frame;
                if (!ev.event.empty()) frame += "event: " + ev.event + "\n";
                frame += "data: " + data_out + "\n\n";
                writer.write_chunk(frame);
            });
        }
        if (headers_sent) writer.end_stream();
        return;
    }

    write_json_resp(writer, 502, JsonValue::object({{"error", "upstream error: " + last_err}}));
}

}  // namespace agycm
