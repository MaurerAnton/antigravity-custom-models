// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/json.hpp"

#include <charconv>
#include <cmath>
#include <format>
#include <limits>
#include <string>

namespace agycm {

namespace {

constexpr int kMaxJsonDepth = 128;

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

void write_escaped_string(std::string& out, std::string_view s) {
    out.push_back('"');
    std::size_t i = 0;
    const std::size_t n = s.size();
    while (i < n) {
        std::size_t run_start = i;
        while (i < n) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            if (c < 0x20u || c == '"' || c == '\\') break;
            ++i;
        }
        if (i > run_start) {
            out.append(s.data() + run_start, i - run_start);
        }
        if (i >= n) break;
        unsigned char c = static_cast<unsigned char>(s[i++]);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                out += std::format("\\u{:04x}", static_cast<unsigned int>(c));
                break;
        }
    }
    out.push_back('"');
}

void dump_impl(const JsonValue& val, std::string& out, int indent, int level) {
    if (val.is_null()) {
        out += "null";
    } else if (val.is_bool()) {
        out += val.as_bool() ? "true" : "false";
    } else if (val.is_int()) {
        out += std::to_string(val.as_int());
    } else if (val.is_double()) {
        double d = val.as_double();
        if (!std::isfinite(d)) {
            out += "null";
        } else {
            char buf[64];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d);
            if (ec == std::errc{}) {
                std::string_view sv(buf, static_cast<std::size_t>(ptr - buf));
                out += sv;
                if (sv.find('.') == std::string_view::npos && sv.find('e') == std::string_view::npos &&
                    sv.find('E') == std::string_view::npos) {
                    out += ".0";
                }
            } else {
                out += "0.0";
            }
        }
    } else if (val.is_string()) {
        write_escaped_string(out, val.as_string_view());
    } else if (val.is_array()) {
        const auto& arr = val.as_array();
        if (arr.empty()) {
            out += "[]";
            return;
        }
        out.push_back('[');
        for (std::size_t i = 0; i < arr.size(); ++i) {
            if (i > 0) out.push_back(',');
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<std::size_t>((level + 1) * indent), ' ');
            }
            dump_impl(arr[i], out, indent, level + 1);
        }
        if (indent >= 0) {
            out.push_back('\n');
            out.append(static_cast<std::size_t>(level * indent), ' ');
        }
        out.push_back(']');
    } else if (val.is_object()) {
        const auto& obj = val.as_object();
        if (obj.empty()) {
            out += "{}";
            return;
        }
        out.push_back('{');
        bool first = true;
        for (const auto& [k, v] : obj) {
            if (!first) out.push_back(',');
            first = false;
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<std::size_t>((level + 1) * indent), ' ');
            }
            write_escaped_string(out, k);
            out.push_back(':');
            if (indent >= 0) out.push_back(' ');
            dump_impl(v, out, indent, level + 1);
        }
        if (indent >= 0) {
            out.push_back('\n');
            out.append(static_cast<std::size_t>(level * indent), ' ');
        }
        out.push_back('}');
    }
}

class Parser {
public:
    explicit Parser(std::string_view src) noexcept : src_(src) {}

    std::expected<JsonValue, std::string> parse() {
        // Skip optional UTF-8 BOM
        if (src_.size() >= 3 &&
            static_cast<unsigned char>(src_[0]) == 0xEF &&
            static_cast<unsigned char>(src_[1]) == 0xBB &&
            static_cast<unsigned char>(src_[2]) == 0xBF) {
            pos_ = 3;
        }
        skip_ws();
        auto val = parse_value(0);
        if (!val) return val;
        skip_ws();
        if (pos_ != src_.size()) {
            return std::unexpected(std::format("unexpected trailing character at byte {}", pos_));
        }
        return val;
    }

private:
    std::string_view src_;
    std::size_t pos_ = 0;

    void skip_ws() noexcept {
        while (pos_ < src_.size()) {
            char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    std::expected<JsonValue, std::string> parse_value(int depth) {
        if (depth > kMaxJsonDepth) {
            return std::unexpected("JSON nesting depth exceeded");
        }
        skip_ws();
        if (pos_ >= src_.size()) {
            return std::unexpected("unexpected end of JSON input");
        }
        char c = src_[pos_];
        switch (c) {
            case 'n': return parse_literal("null", JsonValue(nullptr));
            case 't': return parse_literal("true", JsonValue(true));
            case 'f': return parse_literal("false", JsonValue(false));
            case '"': {
                auto s = parse_string();
                if (!s) return std::unexpected(s.error());
                return JsonValue(std::move(*s));
            }
            case '[': return parse_array(depth + 1);
            case '{': return parse_object(depth + 1);
            default:
                if (c == '-' || (c >= '0' && c <= '9')) {
                    return parse_number();
                }
                return std::unexpected(std::format("unexpected character '{}' at byte {}", c, pos_));
        }
    }

    std::expected<JsonValue, std::string> parse_literal(std::string_view lit, JsonValue value) {
        if (src_.substr(pos_, lit.size()) != lit) {
            return std::unexpected(std::format("expected '{}' at byte {}", lit, pos_));
        }
        pos_ += lit.size();
        return value;
    }

    std::expected<std::uint16_t, std::string> parse_hex4() {
        if (pos_ + 4 > src_.size()) {
            return std::unexpected("truncated \\uXXXX escape");
        }
        std::uint16_t val = 0;
        for (int i = 0; i < 4; ++i) {
            char c = src_[pos_++];
            val <<= 4;
            if (c >= '0' && c <= '9') val |= static_cast<std::uint16_t>(c - '0');
            else if (c >= 'a' && c <= 'f') val |= static_cast<std::uint16_t>(10 + (c - 'a'));
            else if (c >= 'A' && c <= 'F') val |= static_cast<std::uint16_t>(10 + (c - 'A'));
            else return std::unexpected("invalid hex digit in \\uXXXX escape");
        }
        return val;
    }

    std::expected<std::string, std::string> parse_string() {
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            return std::unexpected("expected '\"'");
        }
        ++pos_;
        std::string out;
        const std::size_t n = src_.size();
        while (pos_ < n) {
            std::size_t run_start = pos_;
            while (pos_ < n) {
                unsigned char c = static_cast<unsigned char>(src_[pos_]);
                if (c == '"' || c == '\\' || c < 0x20u) break;
                ++pos_;
            }
            if (pos_ > run_start) {
                out.append(src_.data() + run_start, pos_ - run_start);
            }
            if (pos_ >= n) break;
            unsigned char c = static_cast<unsigned char>(src_[pos_++]);
            if (c == '"') {
                return out;
            }
            if (c < 0x20u) {
                return std::unexpected(std::format("unescaped control character at byte {}", pos_ - 1));
            }
            if (pos_ >= n) {
                return std::unexpected("unterminated escape sequence");
            }
            char esc = src_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    auto u1 = parse_hex4();
                    if (!u1) return std::unexpected(u1.error());
                    std::uint32_t cp = *u1;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2 <= n && src_[pos_] == '\\' && src_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            auto u2 = parse_hex4();
                            if (!u2) return std::unexpected(u2.error());
                            if (*u2 >= 0xDC00u && *u2 <= 0xDFFFu) {
                                cp = 0x10000u + (((cp - 0xD800u) << 10) | (*u2 - 0xDC00u));
                            } else {
                                cp = 0xFFFDu;
                            }
                        } else {
                            cp = 0xFFFDu;
                        }
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    return std::unexpected(std::format("invalid escape '\\{}' at byte {}", esc, pos_ - 1));
            }
        }
        return std::unexpected("unterminated string literal");
    }

    std::expected<JsonValue, std::string> parse_number() {
        std::size_t start = pos_;
        bool is_float = false;
        if (src_[pos_] == '-') ++pos_;
        if (pos_ >= src_.size()) return std::unexpected("invalid number");
        if (src_[pos_] == '0') {
            ++pos_;
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        } else {
            return std::unexpected("invalid number syntax");
        }
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                return std::unexpected("invalid fractional number");
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                return std::unexpected("invalid exponent");
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        std::string_view token = src_.substr(start, pos_ - start);
        if (!is_float) {
            std::int64_t i = 0;
            auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), i);
            if (ec == std::errc{} && ptr == token.data() + token.size()) {
                return JsonValue(i);
            }
        }
        double d = 0.0;
        auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), d);
        if (ec != std::errc{} || ptr != token.data() + token.size()) {
            return std::unexpected(std::format("number out of range: {}", token));
        }
        return JsonValue(d);
    }

    std::expected<JsonValue, std::string> parse_array(int depth) {
        ++pos_;  // '['
        JsonArray arr;
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == ']') {
            ++pos_;
            return JsonValue(std::move(arr));
        }
        while (true) {
            auto elem = parse_value(depth);
            if (!elem) return elem;
            arr.push_back(std::move(*elem));
            skip_ws();
            if (pos_ >= src_.size()) return std::unexpected("unterminated array");
            if (src_[pos_] == ']') {
                ++pos_;
                return JsonValue(std::move(arr));
            }
            if (src_[pos_] != ',') {
                return std::unexpected(std::format("expected ',' or ']' in array at byte {}", pos_));
            }
            ++pos_;
        }
    }

    std::expected<JsonValue, std::string> parse_object(int depth) {
        ++pos_;  // '{'
        JsonObject obj;
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == '}') {
            ++pos_;
            return JsonValue(std::move(obj));
        }
        while (true) {
            skip_ws();
            auto key = parse_string();
            if (!key) return std::unexpected(key.error());
            skip_ws();
            if (pos_ >= src_.size() || src_[pos_] != ':') {
                return std::unexpected(std::format("expected ':' after object key at byte {}", pos_));
            }
            ++pos_;
            auto val = parse_value(depth);
            if (!val) return val;
            obj.insert_or_assign(std::move(*key), std::move(*val));
            skip_ws();
            if (pos_ >= src_.size()) return std::unexpected("unterminated object");
            if (src_[pos_] == '}') {
                ++pos_;
                return JsonValue(std::move(obj));
            }
            if (src_[pos_] != ',') {
                return std::unexpected(std::format("expected ',' or '}}' in object at byte {}", pos_));
            }
            ++pos_;
        }
    }
};

}  // namespace

std::string JsonValue::dump(int indent) const {
    std::string out;
    out.reserve(128);
    dump_impl(*this, out, indent, 0);
    return out;
}

std::expected<JsonValue, std::string> parse_json(std::string_view input) {
    return Parser(input).parse();
}

std::string strip_jsonc(std::string_view input) {
    // Pass 1: strip // and /* */ comments while preserving string literals.
    std::string no_comments;
    no_comments.reserve(input.size());
    bool in_str = false;
    bool escaped = false;
    for (std::size_t i = 0; i < input.size(); ++i) {
        char c = input[i];
        if (in_str) {
            no_comments.push_back(c);
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
            no_comments.push_back(c);
            continue;
        }
        if (c == '/' && i + 1 < input.size() && input[i + 1] == '/') {
            i += 2;
            while (i < input.size() && input[i] != '\n') ++i;
            if (i < input.size()) no_comments.push_back('\n');
            continue;
        }
        if (c == '/' && i + 1 < input.size() && input[i + 1] == '*') {
            i += 2;
            while (i + 1 < input.size() && !(input[i] == '*' && input[i + 1] == '/')) ++i;
            ++i;
            continue;
        }
        no_comments.push_back(c);
    }

    // Pass 2: remove trailing commas before '}' or ']'.
    std::string out;
    out.reserve(no_comments.size());
    in_str = false;
    escaped = false;
    for (std::size_t i = 0; i < no_comments.size(); ++i) {
        char c = no_comments[i];
        if (in_str) {
            out.push_back(c);
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') {
            in_str = true;
            out.push_back(c);
            continue;
        }
        if (c == ',') {
            std::size_t j = i + 1;
            while (j < no_comments.size() &&
                   (no_comments[j] == ' ' || no_comments[j] == '\t' || no_comments[j] == '\r' || no_comments[j] == '\n')) {
                ++j;
            }
            if (j < no_comments.size() && (no_comments[j] == '}' || no_comments[j] == ']')) {
                continue;  // drop trailing comma
            }
        }
        out.push_back(c);
    }
    return out;
}

std::expected<JsonValue, std::string> parse_jsonc(std::string_view input) {
    return parse_json(strip_jsonc(input));
}

}  // namespace agycm
