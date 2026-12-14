// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include <exception>
#include <functional>
#include <print>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agycm::test {

inline std::vector<std::pair<std::string, std::function<void()>>>& registry() {
    static std::vector<std::pair<std::string, std::function<void()>>> tests;
    return tests;
}

struct Registrar {
    Registrar(std::string name, std::function<void()> fn) {
        registry().emplace_back(std::move(name), std::move(fn));
    }
};

inline void require_true(bool cond, std::string_view expr,
                         std::source_location loc = std::source_location::current()) {
    if (!cond) {
        throw std::runtime_error(
            std::string(loc.file_name()) + ":" + std::to_string(loc.line()) +
            ": assertion failed: " + std::string(expr));
    }
}

template <typename A, typename B>
void require_eq(const A& a, const B& b, std::string_view expr,
                std::source_location loc = std::source_location::current()) {
    if (!(a == b)) {
        throw std::runtime_error(
            std::string(loc.file_name()) + ":" + std::to_string(loc.line()) +
            ": equality assertion failed: " + std::string(expr));
    }
}

inline int run_all() {
    int passed = 0;
    int failed = 0;
    for (const auto& [name, fn] : registry()) {
        try {
            fn();
            std::println("[PASS] {}", name);
            ++passed;
        } catch (const std::exception& ex) {
            std::println(stderr, "[FAIL] {}: {}", name, ex.what());
            ++failed;
        }
    }
    std::println("Summary: {} passed, {} failed", passed, failed);
    return failed == 0 ? 0 : 1;
}

}  // namespace agycm::test

#define AGYCM_TEST(name)                                                           \
    static void agycm_test_##name();                                               \
    static ::agycm::test::Registrar agycm_reg_##name(#name, agycm_test_##name);    \
    static void agycm_test_##name()

#define REQUIRE(cond) ::agycm::test::require_true(static_cast<bool>(cond), #cond)
#define REQUIRE_EQ(a, b) ::agycm::test::require_eq((a), (b), #a " == " #b)
