// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/http_types.hpp"

#include <algorithm>
#include <charconv>
#include <format>
#include <zlib.h>

namespace agycm {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string trim_ascii(std::string_view s) {
    std::size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    std::size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return std::string(s.substr(b, e - b));
}

bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return false;
    }
    return true;
}

bool CaseInsensitiveLess::operator()(std::string_view a, std::string_view b) const noexcept {
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return ca < cb;
    }
    return a.size() < b.size();
}

std::string url_decode(std::string_view s) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hex_val(s[i + 1]);
            int lo = hex_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string url_encode_path_segment(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '.' || c == '~' || c == '@' || c == ':';
        if (safe) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0Fu]);
        }
    }
    return out;
}

std::string get_header(const HttpHeaders& headers, std::string_view name) {
    auto it = headers.find(name);
    return it == headers.end() ? std::string{} : it->second;
}

void set_header(HttpHeaders& headers, std::string name, std::string value) {
    auto [first, last] = headers.equal_range(name);
    headers.erase(first, last);
    headers.emplace(std::move(name), std::move(value));
}

void remove_header(HttpHeaders& headers, std::string_view name) {
    auto [first, last] = headers.equal_range(name);
    headers.erase(first, last);
}

std::string ParsedUrl::request_target() const {
    if (query.empty()) return path.empty() ? "/" : path;
    return (path.empty() ? "/" : path) + "?" + query;
}

std::string ParsedUrl::host_header() const {
    bool is_v6 = host.find(':') != std::string::npos;
    std::string formatted_host = is_v6 ? ("[" + host + "]") : host;
    bool default_port = (scheme == "http" && port == 80) || (scheme == "https" && port == 443);
    if (default_port) return formatted_host;
    return std::format("{}:{}", formatted_host, port);
}

std::string ParsedUrl::origin() const {
    return std::format("{}://{}", scheme, host_header());
}

std::expected<ParsedUrl, std::string> parse_url(std::string_view raw) {
    std::string trimmed = trim_ascii(raw);
    auto scheme_pos = trimmed.find("://");
    if (scheme_pos == std::string::npos) {
        return std::unexpected("URL missing scheme");
    }
    ParsedUrl out;
    out.scheme = to_lower_ascii(std::string_view(trimmed).substr(0, scheme_pos));
    if (out.scheme != "http" && out.scheme != "https") {
        return std::unexpected("unsupported URL scheme: " + out.scheme);
    }
    out.port = (out.scheme == "https") ? 443 : 80;

    std::string_view rest = std::string_view(trimmed).substr(scheme_pos + 3);
    // Strip fragment if present
    if (auto frag = rest.find('#'); frag != std::string_view::npos) {
        rest = rest.substr(0, frag);
    }
    auto path_pos = rest.find('/');
    auto query_pos = rest.find('?');
    std::size_t authority_end = std::min(path_pos, query_pos);
    std::string_view authority = rest.substr(0, authority_end);
    if (authority.empty()) {
        return std::unexpected("URL missing host");
    }
    // Reject embedded userinfo
    if (authority.find('@') != std::string_view::npos) {
        return std::unexpected("URL userinfo not permitted");
    }

    if (authority.front() == '[') {
        auto close = authority.find(']');
        if (close == std::string_view::npos) return std::unexpected("unterminated IPv6 host");
        out.host = std::string(authority.substr(1, close - 1));
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') return std::unexpected("invalid port after IPv6 host");
            auto port_sv = authority.substr(close + 2);
            std::uint16_t p = 0;
            auto [ptr, ec] = std::from_chars(port_sv.data(), port_sv.data() + port_sv.size(), p);
            if (ec != std::errc{} || ptr != port_sv.data() + port_sv.size() || p == 0) {
                return std::unexpected("invalid URL port");
            }
            out.port = p;
        }
    } else {
        auto colon = authority.rfind(':');
        if (colon != std::string_view::npos) {
            out.host = std::string(authority.substr(0, colon));
            auto port_sv = authority.substr(colon + 1);
            std::uint16_t p = 0;
            auto [ptr, ec] = std::from_chars(port_sv.data(), port_sv.data() + port_sv.size(), p);
            if (ec != std::errc{} || ptr != port_sv.data() + port_sv.size() || p == 0) {
                return std::unexpected("invalid URL port");
            }
            out.port = p;
        } else {
            out.host = std::string(authority);
        }
    }
    if (out.host.empty()) return std::unexpected("URL host is empty");

    if (authority_end < rest.size()) {
        std::string_view tail = rest.substr(authority_end);
        auto q = tail.find('?');
        if (q != std::string_view::npos) {
            out.path = std::string(tail.substr(0, q));
            out.query = std::string(tail.substr(q + 1));
        } else {
            out.path = std::string(tail);
        }
    }
    if (out.path.empty()) out.path = "/";
    return out;
}

std::string get_query_param(std::string_view query, std::string_view key) {
    std::size_t pos = 0;
    while (pos <= query.size()) {
        std::size_t amp = query.find('&', pos);
        std::string_view pair = (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
        auto eq = pair.find('=');
        std::string_view k = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
        if (k == key) {
            return eq == std::string_view::npos ? std::string{} : url_decode(pair.substr(eq + 1));
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return {};
}

std::string_view http_reason_phrase(int status) noexcept {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "OK";
    }
}

namespace {

std::expected<std::string, std::string> zlib_decompress_bounded(
    std::string_view compressed, int window_bits, std::size_t max_bytes) {
    z_stream zs{};
    if (inflateInit2(&zs, window_bits) != Z_OK) {
        return std::unexpected("zlib inflateInit2 failed");
    }
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(compressed.data()));
    zs.avail_in = static_cast<uInt>(compressed.size());

    std::string out;
    out.reserve(std::min<std::size_t>(compressed.size() * 2, std::min<std::size_t>(max_bytes, 16u << 20)));
    std::vector<char> buf(65536);
    int ret = Z_OK;
    while (ret != Z_STREAM_END) {
        zs.next_out = reinterpret_cast<Bytef*>(buf.data());
        zs.avail_out = static_cast<uInt>(buf.size());
        ret = inflate(&zs, Z_NO_FLUSH);
        std::size_t produced = buf.size() - zs.avail_out;
        if (out.size() + produced > max_bytes) {
            inflateEnd(&zs);
            return std::unexpected("decompressed payload exceeds size limit");
        }
        out.append(buf.data(), produced);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            inflateEnd(&zs);
            return std::unexpected("zlib inflate error");
        }
        if (zs.avail_in == 0 && produced == 0 && ret != Z_STREAM_END) {
            break;
        }
    }
    inflateEnd(&zs);
    return out;
}

}  // namespace

std::expected<std::string, std::string> gunzip_bounded(std::string_view compressed, std::size_t max_bytes) {
    return zlib_decompress_bounded(compressed, 16 + MAX_WBITS, max_bytes);
}

std::expected<std::string, std::string> inflate_bounded(std::string_view compressed, std::size_t max_bytes) {
    return zlib_decompress_bounded(compressed, MAX_WBITS, max_bytes);
}

std::expected<std::string, std::string> gzip_compress(std::string_view input, int level) {
    z_stream zs{};
    if (deflateInit2(&zs, level, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return std::unexpected("zlib deflateInit2 failed");
    }
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    zs.avail_in = static_cast<uInt>(input.size());

    std::string out;
    out.reserve(std::min<std::size_t>(input.size() / 2 + 64, 16u << 20));
    std::vector<char> buf(65536);
    int ret = Z_OK;
    while (ret != Z_STREAM_END) {
        zs.next_out = reinterpret_cast<Bytef*>(buf.data());
        zs.avail_out = static_cast<uInt>(buf.size());
        ret = deflate(&zs, Z_FINISH);
        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
            deflateEnd(&zs);
            return std::unexpected("zlib deflate error");
        }
        std::size_t produced = buf.size() - zs.avail_out;
        out.append(buf.data(), produced);
        if (ret == Z_BUF_ERROR && produced == 0) {
            deflateEnd(&zs);
            return std::unexpected("zlib deflate stalled");
        }
    }
    deflateEnd(&zs);
    return out;
}

void SseParser::feed(std::string_view chunk, const std::function<void(const SseEvent&)>& on_event) {
    for (char c : chunk) {
        if (pending_cr_) {
            pending_cr_ = false;
            if (c == '\n') continue;
        }
        if (c == '\r') {
            pending_cr_ = true;
            process_line(line_buf_, on_event);
            line_buf_.clear();
        } else if (c == '\n') {
            process_line(line_buf_, on_event);
            line_buf_.clear();
        } else {
            line_buf_.push_back(c);
        }
    }
}

void SseParser::finish(const std::function<void(const SseEvent&)>& on_event) {
    if (!line_buf_.empty()) {
        process_line(line_buf_, on_event);
        line_buf_.clear();
    }
    emit_if_ready(on_event);
}

void SseParser::process_line(std::string_view line, const std::function<void(const SseEvent&)>& on_event) {
    if (line.empty()) {
        emit_if_ready(on_event);
        return;
    }
    if (line.front() == ':') {
        return;  // SSE comment / keepalive
    }
    auto colon = line.find(':');
    std::string_view field = (colon == std::string_view::npos) ? line : line.substr(0, colon);
    std::string_view val;
    if (colon != std::string_view::npos) {
        val = line.substr(colon + 1);
        if (!val.empty() && val.front() == ' ') val.remove_prefix(1);
    }
    if (field == "event") {
        current_event_ = std::string(val);
    } else if (field == "data") {
        if (has_data_) current_data_.push_back('\n');
        current_data_.append(val);
        has_data_ = true;
    }
}

void SseParser::emit_if_ready(const std::function<void(const SseEvent&)>& on_event) {
    if (!has_data_) {
        current_event_.clear();
        return;
    }
    SseEvent ev{std::move(current_event_), std::move(current_data_)};
    current_event_.clear();
    current_data_.clear();
    has_data_ = false;
    on_event(ev);
}

}  // namespace agycm
