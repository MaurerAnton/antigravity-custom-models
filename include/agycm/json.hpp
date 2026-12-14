// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace agycm {

class JsonValue;

using JsonArray = std::vector<JsonValue>;
using JsonObject = std::map<std::string, JsonValue, std::less<>>;

class JsonValue {
public:
    using Storage = std::variant<
        std::nullptr_t,
        bool,
        std::int64_t,
        double,
        std::string,
        JsonArray,
        JsonObject>;

    JsonValue() noexcept : data_(nullptr) {}
    JsonValue(std::nullptr_t) noexcept : data_(nullptr) {}
    JsonValue(bool v) noexcept : data_(v) {}
    JsonValue(int v) noexcept : data_(static_cast<std::int64_t>(v)) {}
    JsonValue(std::int64_t v) noexcept : data_(v) {}
    JsonValue(std::uint64_t v) noexcept : data_(static_cast<std::int64_t>(v)) {}
    JsonValue(double v) noexcept : data_(v) {}
    JsonValue(const char* v) : data_(std::string(v ? v : "")) {}
    JsonValue(std::string v) noexcept : data_(std::move(v)) {}
    JsonValue(std::string_view v) : data_(std::string(v)) {}
    JsonValue(JsonArray v) noexcept : data_(std::move(v)) {}
    JsonValue(JsonObject v) noexcept : data_(std::move(v)) {}

    static JsonValue object(std::initializer_list<std::pair<std::string, JsonValue>> init = {}) {
        JsonObject obj;
        for (const auto& [k, v] : init) {
            obj.insert_or_assign(k, v);
        }
        return JsonValue(std::move(obj));
    }

    static JsonValue array(std::initializer_list<JsonValue> init = {}) {
        return JsonValue(JsonArray(init.begin(), init.end()));
    }

    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::nullptr_t>(data_); }
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(data_); }
    [[nodiscard]] bool is_int() const noexcept { return std::holds_alternative<std::int64_t>(data_); }
    [[nodiscard]] bool is_double() const noexcept { return std::holds_alternative<double>(data_); }
    [[nodiscard]] bool is_number() const noexcept { return is_int() || is_double(); }
    [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data_); }
    [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<JsonArray>(data_); }
    [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<JsonObject>(data_); }

    [[nodiscard]] bool as_bool(bool fallback = false) const noexcept {
        if (const auto* p = std::get_if<bool>(&data_)) return *p;
        return fallback;
    }

    [[nodiscard]] std::int64_t as_int(std::int64_t fallback = 0) const noexcept {
        if (const auto* p = std::get_if<std::int64_t>(&data_)) return *p;
        if (const auto* p = std::get_if<double>(&data_)) return static_cast<std::int64_t>(*p);
        return fallback;
    }

    [[nodiscard]] double as_double(double fallback = 0.0) const noexcept {
        if (const auto* p = std::get_if<double>(&data_)) return *p;
        if (const auto* p = std::get_if<std::int64_t>(&data_)) return static_cast<double>(*p);
        return fallback;
    }

    [[nodiscard]] std::string as_string(std::string_view fallback = "") const {
        if (const auto* p = std::get_if<std::string>(&data_)) return *p;
        return std::string(fallback);
    }

    [[nodiscard]] std::string_view as_string_view(std::string_view fallback = "") const noexcept {
        if (const auto* p = std::get_if<std::string>(&data_)) return *p;
        return fallback;
    }

    template <typename Self>
    auto* as_array_ptr(this Self& self) noexcept {
        return std::get_if<JsonArray>(&self.data_);
    }

    template <typename Self>
    auto* as_object_ptr(this Self& self) noexcept {
        return std::get_if<JsonObject>(&self.data_);
    }

    [[nodiscard]] const JsonArray& as_array() const {
        static const JsonArray empty;
        if (const auto* p = std::get_if<JsonArray>(&data_)) return *p;
        return empty;
    }

    [[nodiscard]] const JsonObject& as_object() const {
        static const JsonObject empty;
        if (const auto* p = std::get_if<JsonObject>(&data_)) return *p;
        return empty;
    }

    JsonArray& mutable_array() {
        if (!is_array()) data_ = JsonArray{};
        return std::get<JsonArray>(data_);
    }

    JsonObject& mutable_object() {
        if (!is_object()) data_ = JsonObject{};
        return std::get<JsonObject>(data_);
    }

    [[nodiscard]] const JsonValue* find(std::string_view key) const noexcept {
        const auto* obj = std::get_if<JsonObject>(&data_);
        if (!obj) return nullptr;
        auto it = obj->find(key);
        return it == obj->end() ? nullptr : &it->second;
    }

    [[nodiscard]] JsonValue* find(std::string_view key) noexcept {
        auto* obj = std::get_if<JsonObject>(&data_);
        if (!obj) return nullptr;
        auto it = obj->find(key);
        return it == obj->end() ? nullptr : &it->second;
    }

    [[nodiscard]] bool contains(std::string_view key) const noexcept {
        return find(key) != nullptr;
    }

    JsonValue& operator[](std::string_view key) {
        auto& obj = mutable_object();
        auto it = obj.find(key);
        if (it != obj.end()) return it->second;
        auto [inserted, _] = obj.emplace(std::string(key), JsonValue{});
        return inserted->second;
    }

    [[nodiscard]] const JsonValue& operator[](std::string_view key) const noexcept {
        static const JsonValue null_val{};
        const auto* obj = std::get_if<JsonObject>(&data_);
        if (!obj) return null_val;
        auto it = obj->find(key);
        return it == obj->end() ? null_val : it->second;
    }

    void set(std::string_view key, JsonValue value) {
        mutable_object().insert_or_assign(std::string(key), std::move(value));
    }

    bool erase(std::string_view key) {
        auto* obj = std::get_if<JsonObject>(&data_);
        if (!obj) return false;
        auto it = obj->find(key);
        if (it == obj->end()) return false;
        obj->erase(it);
        return true;
    }

    void push_back(JsonValue value) {
        mutable_array().push_back(std::move(value));
    }

    [[nodiscard]] std::size_t size() const noexcept {
        if (const auto* a = std::get_if<JsonArray>(&data_)) return a->size();
        if (const auto* o = std::get_if<JsonObject>(&data_)) return o->size();
        if (const auto* s = std::get_if<std::string>(&data_)) return s->size();
        return 0;
    }

    [[nodiscard]] bool empty() const noexcept {
        if (is_null()) return true;
        if (const auto* a = std::get_if<JsonArray>(&data_)) return a->empty();
        if (const auto* o = std::get_if<JsonObject>(&data_)) return o->empty();
        if (const auto* s = std::get_if<std::string>(&data_)) return s->empty();
        return false;
    }

    [[nodiscard]] std::string dump(int indent = -1) const;

    [[nodiscard]] bool operator==(const JsonValue& other) const = default;

    [[nodiscard]] const Storage& storage() const noexcept { return data_; }

private:
    Storage data_;
};

[[nodiscard]] std::expected<JsonValue, std::string> parse_json(std::string_view input);
[[nodiscard]] std::expected<JsonValue, std::string> parse_jsonc(std::string_view input);
[[nodiscard]] std::string strip_jsonc(std::string_view input);

}  // namespace agycm
