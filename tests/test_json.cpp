// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/json.hpp"
#include "test_framework.hpp"

using namespace agycm;

AGYCM_TEST(parse_primitives_and_containers) {
    auto v = parse_json(R"({"a": 1, "b": -2.5, "c": true, "d": null, "e": [1, "two", false]})");
    REQUIRE(v.has_value());
    REQUIRE(v->is_object());
    REQUIRE_EQ((*v)["a"].as_int(), 1);
    REQUIRE((*v)["b"].as_double() < -2.4 && (*v)["b"].as_double() > -2.6);
    REQUIRE_EQ((*v)["c"].as_bool(), true);
    REQUIRE((*v)["d"].is_null());
    REQUIRE_EQ((*v)["e"].size(), 3u);
    REQUIRE_EQ((*v)["e"].as_array()[1].as_string(), "two");
}

AGYCM_TEST(parse_unicode_and_surrogate_pairs) {
    auto v = parse_json(R"({"emoji": "\uD83D\uDE80", "cyrillic": "\u041F\u0440\u0438\u0432\u0435\u0442"})");
    REQUIRE(v.has_value());
    REQUIRE_EQ((*v)["emoji"].as_string(), "\xF0\x9F\x9A\x80");
    REQUIRE_EQ((*v)["cyrillic"].as_string(), "Привет");
    auto roundtrip = parse_json(v->dump());
    REQUIRE(roundtrip.has_value());
    REQUIRE_EQ(*roundtrip, *v);
}

AGYCM_TEST(parse_jsonc_comments_and_trailing_commas) {
    std::string_view doc = R"({
        // Line comment
        "url": "https://example.com//not-a-comment",
        /* Block
           comment */
        "items": [1, 2, 3,],
    })";
    auto v = parse_jsonc(doc);
    REQUIRE(v.has_value());
    REQUIRE_EQ((*v)["url"].as_string(), "https://example.com//not-a-comment");
    REQUIRE_EQ((*v)["items"].size(), 3u);
}

AGYCM_TEST(reject_malformed_json) {
    REQUIRE(!parse_json("{unquoted: 1}").has_value());
    REQUIRE(!parse_json("[1, 2").has_value());
    REQUIRE(!parse_json("123 trailing").has_value());
}

int main() { return agycm::test::run_all(); }
