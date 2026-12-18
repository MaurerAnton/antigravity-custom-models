// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/http_client.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace agycm {

namespace {

struct UniqueFd {
    int fd = -1;
    explicit UniqueFd(int f = -1) noexcept : fd(f) {}
    ~UniqueFd() { if (fd >= 0) ::close(fd); }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    UniqueFd(UniqueFd&& o) noexcept : fd(o.fd) { o.fd = -1; }
    UniqueFd& operator=(UniqueFd&& o) noexcept {
        if (this != &o) {
            if (fd >= 0) ::close(fd);
            fd = o.fd;
            o.fd = -1;
        }
        return *this;
    }
};

struct ConnStream {
    UniqueFd sock;
    UniqueSsl ssl;
    int read_timeout_sec = 180;
    const std::atomic<bool>* cancel = nullptr;

    bool is_cancelled() const noexcept {
        return cancel && cancel->load(std::memory_order_relaxed);
    }

    bool wait_ready(short events, int timeout_sec) const {
        int remaining_ms = timeout_sec * 1000;
        while (remaining_ms > 0) {
            if (is_cancelled()) return false;
            int step = std::min(remaining_ms, 250);
            pollfd pfd{};
            pfd.fd = sock.fd;
            pfd.events = events;
            int rc = ::poll(&pfd, 1, step);
            if (rc > 0) return true;
            if (rc < 0 && errno != EINTR) return false;
            remaining_ms -= step;
        }
        return false;
    }

    std::expected<void, std::string> write_all(std::string_view data) {
        std::size_t off = 0;
        while (off < data.size()) {
            if (is_cancelled()) return std::unexpected("request cancelled");
            ssize_t n = 0;
            if (ssl) {
                const int chunk = static_cast<int>(std::min<std::size_t>(data.size() - off, 65536));
                n = SSL_write(ssl.get(), data.data() + off, chunk);
                if (n <= 0) {
                    int err = SSL_get_error(ssl.get(), static_cast<int>(n));
                    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                        short ev = (err == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
                        if (!wait_ready(ev, 30)) return std::unexpected("TLS write timed out or cancelled");
                        continue;
                    }
                    unsigned long oerr = ERR_get_error();
                    if (oerr != 0) {
                        char ebuf[256];
                        ERR_error_string_n(oerr, ebuf, sizeof(ebuf));
                        return std::unexpected(std::string("TLS write error: ") + ebuf);
                    }
                    if (err == SSL_ERROR_SYSCALL && errno != 0) {
                        return std::unexpected(std::string("TLS write error: ") + std::strerror(errno));
                    }
                    return std::unexpected("TLS write error");
                }
            } else {
                if (!wait_ready(POLLOUT, 30)) return std::unexpected("socket write timed out or cancelled");
                n = ::send(sock.fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
                if (n < 0) {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                    return std::unexpected(std::string("socket write error: ") + std::strerror(errno));
                }
            }
            off += static_cast<std::size_t>(n);
        }
        return {};
    }

    // Returns 0 on clean EOF, >0 on bytes read, or error.
    std::expected<std::size_t, std::string> read_some(char* buf, std::size_t cap) {
        while (true) {
            if (is_cancelled()) return std::unexpected("request cancelled");
            if (ssl) {
                if (SSL_pending(ssl.get()) == 0) {
                    if (!wait_ready(POLLIN, read_timeout_sec)) {
                        return std::unexpected(is_cancelled() ? "request cancelled" : "upstream TLS read timed out");
                    }
                }
                int n = SSL_read(ssl.get(), buf, static_cast<int>(cap));
                if (n > 0) return static_cast<std::size_t>(n);
                int err = SSL_get_error(ssl.get(), n);
                if (err == SSL_ERROR_ZERO_RETURN) return std::size_t{0};
                if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) continue;
                if (err == SSL_ERROR_SYSCALL && n == 0) return std::size_t{0};
                return std::unexpected("upstream TLS read error");
            } else {
                if (!wait_ready(POLLIN, read_timeout_sec)) {
                    return std::unexpected(is_cancelled() ? "request cancelled" : "upstream socket read timed out");
                }
                ssize_t n = ::recv(sock.fd, buf, cap, 0);
                if (n > 0) return static_cast<std::size_t>(n);
                if (n == 0) return std::size_t{0};
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                return std::unexpected(std::string("upstream socket read error: ") + std::strerror(errno));
            }
        }
    }
};

std::expected<UniqueFd, std::string> connect_tcp(const std::string& host, std::uint16_t port, int timeout_sec) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    std::string port_str = std::to_string(port);

    addrinfo* res = nullptr;
    int gai = ::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        return std::unexpected(std::format("DNS resolution failed for {}: {}", host, ::gai_strerror(gai)));
    }

    int last_errno = 0;
    UniqueFd connected;
    for (addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        UniqueFd fd(::socket(rp->ai_family, rp->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, rp->ai_protocol));
        if (fd.fd < 0) {
            last_errno = errno;
            continue;
        }
        int rc = ::connect(fd.fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            connected = std::move(fd);
            break;
        }
        if (errno == EINPROGRESS) {
            pollfd pfd{fd.fd, POLLOUT, 0};
            int prc = ::poll(&pfd, 1, timeout_sec * 1000);
            if (prc > 0) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (::getsockopt(fd.fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                    connected = std::move(fd);
                    break;
                }
                last_errno = so_err ? so_err : ECONNREFUSED;
            } else {
                last_errno = (prc == 0) ? ETIMEDOUT : errno;
            }
        } else {
            last_errno = errno;
        }
    }
    ::freeaddrinfo(res);
    if (connected.fd < 0) {
        return std::unexpected(std::format("failed to connect to {}:{}: {}", host, port, std::strerror(last_errno)));
    }
    return connected;
}

bool is_ipv4_private_or_metadata(const in_addr& addr) {
    std::uint32_t ip = ntohl(addr.s_addr);
    // 169.254.0.0/16 link-local / cloud metadata (169.254.169.254)
    if ((ip & 0xFFFF0000u) == 0xA9FE0000u) return true;
    // 100.64.0.0/10 CGNAT / Alibaba metadata (100.100.100.200)
    if ((ip & 0xFFC00000u) == 0x64400000u) return true;
    // 10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16, 0.0.0.0/8
    if ((ip & 0xFF000000u) == 0x0A000000u) return true;
    if ((ip & 0xFFF00000u) == 0xAC100000u) return true;
    if ((ip & 0xFFFF0000u) == 0xC0A80000u) return true;
    if ((ip & 0xFF000000u) == 0x00000000u) return true;
    return false;
}

bool is_ipv4_metadata_only(const in_addr& addr) {
    std::uint32_t ip = ntohl(addr.s_addr);
    return (ip & 0xFFFF0000u) == 0xA9FE0000u || ip == 0x646464C8u;
}

bool is_ipv6_private_or_link_local(const in6_addr& addr) {
    // fe80::/10 link-local, fc00::/7 unique local
    if (addr.s6_addr[0] == 0xFE && (addr.s6_addr[1] & 0xC0u) == 0x80u) return true;
    if ((addr.s6_addr[0] & 0xFEu) == 0xFC) return true;
    return false;
}

bool is_sensitive_header(std::string_view name) {
    std::string low = to_lower_ascii(name);
    return low == "authorization" || low == "x-api-key" || low == "cookie" ||
           low.find("key") != std::string::npos || low.find("token") != std::string::npos ||
           low.find("auth") != std::string::npos || low.find("secret") != std::string::npos;
}

}  // namespace

HttpClient::HttpClient() {
    if (auto ctx = create_client_ssl_ctx(); ctx) {
        client_ssl_ctx_ = std::move(*ctx);
    }
}

bool HttpClient::is_loopback_host(std::string_view host) {
    std::string h = to_lower_ascii(trim_ascii(host));
    if (h == "localhost" || h == "127.0.0.1" || h == "::1" || h == "[::1]") return true;
    in_addr v4{};
    if (::inet_pton(AF_INET, h.c_str(), &v4) == 1) {
        return (ntohl(v4.s_addr) & 0xFF000000u) == 0x7F000000u;
    }
    in6_addr v6{};
    if (::inet_pton(AF_INET6, h.c_str(), &v6) == 1) {
        return IN6_IS_ADDR_LOOPBACK(&v6);
    }
    return false;
}

bool HttpClient::is_private_or_metadata_host(std::string_view host) {
    std::string h = to_lower_ascii(trim_ascii(host));
    if (h == "metadata.google.internal" || h == "metadata" || h.ends_with(".internal")) return true;
    in_addr v4{};
    if (::inet_pton(AF_INET, h.c_str(), &v4) == 1) {
        return is_ipv4_private_or_metadata(v4);
    }
    in6_addr v6{};
    if (::inet_pton(AF_INET6, h.c_str(), &v6) == 1) {
        return is_ipv6_private_or_link_local(v6);
    }
    return false;
}

std::expected<void, std::string> HttpClient::validate_upstream_url(std::string_view url, bool allow_insecure_lan) {
    auto parsed = parse_url(url);
    if (!parsed) return std::unexpected(parsed.error());

    std::string low_host = to_lower_ascii(parsed->host);
    if (low_host == "metadata.google.internal" || low_host == "metadata") {
        return std::unexpected("cloud metadata endpoint is blocked");
    }
    in_addr v4{};
    if (::inet_pton(AF_INET, low_host.c_str(), &v4) == 1 && is_ipv4_metadata_only(v4)) {
        return std::unexpected("link-local/metadata IP is blocked");
    }
    if (parsed->scheme == "http") {
        bool loopback = is_loopback_host(parsed->host);
        if (!loopback && !allow_insecure_lan) {
            return std::unexpected("remote upstream URL must use https:// (http:// is allowed for loopback or when allowInsecureLan is enabled)");
        }
    }
    return {};
}

std::expected<StreamResponseMeta, std::string> HttpClient::execute_once(
    std::string_view method,
    const ParsedUrl& parsed,
    const HttpHeaders& headers,
    std::string_view body,
    const OnStreamHeaders& on_headers,
    const OnStreamChunk& on_chunk,
    const HttpClientOptions& opts,
    const std::atomic<bool>* cancel) const {

    auto fd = connect_tcp(parsed.host, parsed.port, opts.connect_timeout_sec);
    if (!fd) return std::unexpected(fd.error());

    ConnStream conn;
    conn.sock = std::move(*fd);
    conn.read_timeout_sec = opts.read_timeout_sec;
    conn.cancel = cancel;

    if (parsed.scheme == "https") {
        if (!client_ssl_ctx_) return std::unexpected("client TLS context unavailable");
        UniqueSsl ssl(SSL_new(client_ssl_ctx_.get()));
        if (!ssl) return std::unexpected("SSL_new failed");
        SSL_set_fd(ssl.get(), conn.sock.fd);

        // Set SNI & hostname/IP verification
        in_addr v4{};
        in6_addr v6{};
        bool is_ip = (::inet_pton(AF_INET, parsed.host.c_str(), &v4) == 1) ||
                     (::inet_pton(AF_INET6, parsed.host.c_str(), &v6) == 1);
        if (!is_ip) {
            SSL_set_tlsext_host_name(ssl.get(), parsed.host.c_str());
        }
        if (opts.verify_tls) {
            SSL_set_verify(ssl.get(), SSL_VERIFY_PEER, nullptr);
            X509_VERIFY_PARAM* param = SSL_get0_param(ssl.get());
            if (is_ip) {
                X509_VERIFY_PARAM_set1_ip_asc(param, parsed.host.c_str());
            } else {
                X509_VERIFY_PARAM_set1_host(param, parsed.host.c_str(), parsed.host.size());
            }
        } else {
            SSL_set_verify(ssl.get(), SSL_VERIFY_NONE, nullptr);
        }

        while (true) {
            int rc = SSL_connect(ssl.get());
            if (rc == 1) break;
            int err = SSL_get_error(ssl.get(), rc);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                short ev = (err == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
                if (!conn.wait_ready(ev, opts.connect_timeout_sec)) {
                    return std::unexpected("TLS handshake timed out");
                }
                continue;
            }
            unsigned long oerr = ERR_get_error();
            char ebuf[256] = "TLS handshake failed";
            if (oerr != 0) ERR_error_string_n(oerr, ebuf, sizeof(ebuf));
            return std::unexpected(std::format("TLS handshake failed for {}: {}", parsed.host, ebuf));
        }
        conn.ssl = std::move(ssl);
    }

    // Build HTTP/1.1 request headers (avoid copying large request bodies into a combined buffer)
    const bool inline_body = body.size() <= 16384;
    std::string wire;
    wire.reserve(512 + (inline_body ? body.size() : 0));
    wire += std::format("{} {} HTTP/1.1\r\n", method, parsed.request_target());
    wire += std::format("Host: {}\r\n", parsed.host_header());
    wire += "Connection: close\r\n";

    bool has_ua = false;
    bool has_cl = false;
    for (const auto& [k, v] : headers) {
        if (iequals_ascii(k, "host") || iequals_ascii(k, "connection") ||
            iequals_ascii(k, "transfer-encoding")) {
            continue;
        }
        if (iequals_ascii(k, "user-agent")) has_ua = true;
        if (iequals_ascii(k, "content-length")) has_cl = true;
        wire += std::format("{}: {}\r\n", k, v);
    }
    if (!has_ua) {
        wire += "User-Agent: antigravity-custom-models/1.0\r\n";
    }
    if (!has_cl && (!body.empty() || iequals_ascii(method, "POST") || iequals_ascii(method, "PUT"))) {
        wire += std::format("Content-Length: {}\r\n", body.size());
    }
    wire += "\r\n";
    if (inline_body) {
        wire.append(body);
    }

    if (auto wr = conn.write_all(wire); !wr) {
        return std::unexpected(wr.error());
    }
    if (!inline_body && !body.empty()) {
        if (auto wr = conn.write_all(body); !wr) {
            return std::unexpected(wr.error());
        }
    }

    // Read response status line and headers
    std::string recv_buf;
    recv_buf.reserve(8192);
    char tmp[16384];
    std::size_t hdr_end = std::string::npos;
    while (hdr_end == std::string::npos) {
        auto n = conn.read_some(tmp, sizeof(tmp));
        if (!n) return std::unexpected(n.error());
        if (*n == 0) return std::unexpected("unexpected EOF while reading upstream response headers");
        recv_buf.append(tmp, *n);
        if (recv_buf.size() > 256 * 1024) {
            return std::unexpected("upstream response headers exceeded 256 KiB");
        }
        hdr_end = recv_buf.find("\r\n\r\n");
    }

    std::string_view hdr_block(recv_buf.data(), hdr_end);
    std::size_t first_crlf = hdr_block.find("\r\n");
    std::string_view status_line = (first_crlf == std::string_view::npos) ? hdr_block : hdr_block.substr(0, first_crlf);

    // Parse "HTTP/1.1 200 OK"
    StreamResponseMeta meta;
    auto sp1 = status_line.find(' ');
    if (sp1 == std::string_view::npos) return std::unexpected("malformed HTTP status line");
    auto after_sp1 = status_line.substr(sp1 + 1);
    auto sp2 = after_sp1.find(' ');
    std::string_view code_sv = (sp2 == std::string_view::npos) ? after_sp1 : after_sp1.substr(0, sp2);
    auto [cptr, cec] = std::from_chars(code_sv.data(), code_sv.data() + code_sv.size(), meta.status);
    if (cec != std::errc{} || cptr != code_sv.data() + code_sv.size()) {
        return std::unexpected("invalid HTTP status code");
    }
    meta.reason = (sp2 == std::string_view::npos) ? std::string(http_reason_phrase(meta.status))
                                                  : std::string(after_sp1.substr(sp2 + 1));

    if (first_crlf != std::string_view::npos) {
        std::size_t pos = first_crlf + 2;
        while (pos < hdr_block.size()) {
            std::size_t next = hdr_block.find("\r\n", pos);
            std::string_view line = (next == std::string_view::npos)
                                        ? hdr_block.substr(pos)
                                        : hdr_block.substr(pos, next - pos);
            if (auto colon = line.find(':'); colon != std::string_view::npos) {
                meta.headers.emplace(trim_ascii(line.substr(0, colon)), trim_ascii(line.substr(colon + 1)));
            }
            if (next == std::string_view::npos) break;
            pos = next + 2;
        }
    }

    if (on_headers && !on_headers(meta)) {
        return meta;
    }

    // No body on HEAD, 204, 304
    if (iequals_ascii(method, "HEAD") || meta.status == 204 || meta.status == 304) {
        return meta;
    }

    std::string tail = recv_buf.substr(hdr_end + 4);
    std::string te = to_lower_ascii(get_header(meta.headers, "transfer-encoding"));
    bool is_chunked = te.find("chunked") != std::string::npos;

    std::optional<std::size_t> content_length;
    if (!is_chunked) {
        std::string cl_str = get_header(meta.headers, "content-length");
        if (!cl_str.empty()) {
            std::size_t cl = 0;
            auto [p, ec] = std::from_chars(cl_str.data(), cl_str.data() + cl_str.size(), cl);
            if (ec == std::errc{} && p == cl_str.data() + cl_str.size()) {
                content_length = cl;
            }
        }
    }

    if (is_chunked) {
        std::string cbuf = std::move(tail);
        while (true) {
            std::size_t crlf = cbuf.find("\r\n");
            while (crlf == std::string::npos) {
                auto n = conn.read_some(tmp, sizeof(tmp));
                if (!n) return std::unexpected(n.error());
                if (*n == 0) return meta;
                cbuf.append(tmp, *n);
                crlf = cbuf.find("\r\n");
            }
            std::string_view size_sv = std::string_view(cbuf).substr(0, crlf);
            if (auto semi = size_sv.find(';'); semi != std::string_view::npos) {
                size_sv = size_sv.substr(0, semi);
            }
            std::string size_trimmed = trim_ascii(size_sv);
            std::size_t chunk_size = 0;
            auto [p, ec] = std::from_chars(size_trimmed.data(), size_trimmed.data() + size_trimmed.size(), chunk_size, 16);
            if (ec != std::errc{}) {
                return std::unexpected("malformed HTTP chunk size");
            }
            cbuf.erase(0, crlf + 2);
            if (chunk_size == 0) {
                break;
            }
            while (cbuf.size() < chunk_size + 2) {
                auto n = conn.read_some(tmp, sizeof(tmp));
                if (!n) return std::unexpected(n.error());
                if (*n == 0) return std::unexpected("truncated HTTP chunked body");
                cbuf.append(tmp, *n);
            }
            if (on_chunk && !on_chunk(std::string_view(cbuf.data(), chunk_size))) {
                return meta;
            }
            cbuf.erase(0, chunk_size + 2);
        }
    } else if (content_length.has_value()) {
        std::size_t remaining = *content_length;
        if (!tail.empty() && remaining > 0) {
            std::size_t take = std::min(tail.size(), remaining);
            if (on_chunk && !on_chunk(std::string_view(tail.data(), take))) return meta;
            remaining -= take;
        }
        while (remaining > 0) {
            auto n = conn.read_some(tmp, std::min(sizeof(tmp), remaining));
            if (!n) return std::unexpected(n.error());
            if (*n == 0) break;
            if (on_chunk && !on_chunk(std::string_view(tmp, *n))) return meta;
            remaining -= *n;
        }
    } else {
        if (!tail.empty() && on_chunk && !on_chunk(tail)) return meta;
        while (true) {
            auto n = conn.read_some(tmp, sizeof(tmp));
            if (!n) return std::unexpected(n.error());
            if (*n == 0) break;
            if (on_chunk && !on_chunk(std::string_view(tmp, *n))) return meta;
        }
    }

    return meta;
}

std::expected<StreamResponseMeta, std::string> HttpClient::stream_request(
    std::string_view method,
    std::string_view url,
    const HttpHeaders& headers,
    std::string_view body,
    const OnStreamHeaders& on_headers,
    const OnStreamChunk& on_chunk,
    const HttpClientOptions& opts,
    const std::atomic<bool>* cancel) const {

    if (auto valid = validate_upstream_url(url, opts.allow_insecure_lan); !valid) {
        return std::unexpected(valid.error());
    }
    auto cur_url = parse_url(url);
    if (!cur_url) return std::unexpected(cur_url.error());

    HttpHeaders cur_headers = headers;
    std::string cur_method(method);
    std::string_view cur_body = body;
    bool initial_is_loopback = is_loopback_host(cur_url->host);

    for (int hop = 0; hop <= opts.max_redirects; ++hop) {
        bool redirected = false;
        std::string next_location;
        int redir_status = 0;

        auto res = execute_once(
            cur_method, *cur_url, cur_headers, cur_body,
            [&](const StreamResponseMeta& meta) -> bool {
                if ((meta.status == 301 || meta.status == 302 || meta.status == 303 ||
                     meta.status == 307 || meta.status == 308) &&
                    hop < opts.max_redirects) {
                    std::string loc = get_header(meta.headers, "location");
                    if (!loc.empty()) {
                        redirected = true;
                        next_location = std::move(loc);
                        redir_status = meta.status;
                        return false;  // abort body read and follow redirect
                    }
                }
                return on_headers ? on_headers(meta) : true;
            },
            on_chunk, opts, cancel);

        if (!res) return res;
        if (!redirected) return res;

        std::string resolved_url = next_location;
        if (next_location.starts_with("/")) {
            resolved_url = cur_url->origin() + next_location;
        }
        if (auto valid = validate_upstream_url(resolved_url, opts.allow_insecure_lan); !valid) {
            return std::unexpected("blocked redirect: " + valid.error());
        }
        auto next_parsed = parse_url(resolved_url);
        if (!next_parsed) return std::unexpected("invalid redirect URL: " + next_parsed.error());

        // Prevent SSRF pivot from remote host into loopback or private address space
        if (!initial_is_loopback &&
            (is_loopback_host(next_parsed->host) || is_private_or_metadata_host(next_parsed->host))) {
            return std::unexpected("blocked cross-boundary redirect to local/private host");
        }
        // Strip credentials when crossing host boundaries
        if (!iequals_ascii(cur_url->host_header(), next_parsed->host_header())) {
            for (auto it = cur_headers.begin(); it != cur_headers.end();) {
                if (is_sensitive_header(it->first)) it = cur_headers.erase(it);
                else ++it;
            }
        }
        if (redir_status == 303 || ((redir_status == 301 || redir_status == 302) && iequals_ascii(cur_method, "POST"))) {
            cur_method = "GET";
            cur_body = {};
        }
        cur_url = std::move(*next_parsed);
    }
    return std::unexpected("too many redirects");
}

std::expected<HttpResponse, std::string> HttpClient::request(
    std::string_view method,
    std::string_view url,
    const HttpHeaders& headers,
    std::string_view body,
    const HttpClientOptions& opts,
    const std::atomic<bool>* cancel) const {

    HttpResponse resp;
    bool overflow = false;
    auto meta = stream_request(
        method, url, headers, body,
        [&](const StreamResponseMeta& m) {
            resp.status = m.status;
            resp.reason = m.reason;
            resp.headers = m.headers;
            return true;
        },
        [&](std::string_view chunk) {
            if (resp.body.size() + chunk.size() > opts.max_response_bytes) {
                overflow = true;
                return false;
            }
            resp.body.append(chunk);
            return true;
        },
        opts, cancel);
    if (!meta) return std::unexpected(meta.error());
    if (overflow) return std::unexpected("upstream response exceeded max_response_bytes");
    return resp;
}

}  // namespace agycm
