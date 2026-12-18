// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/config.hpp"
#include "agycm/json.hpp"

#include <expected>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace agycm {

inline constexpr std::string_view kCloudCodeDailyUpstream = "https://daily-cloudcode-pa.googleapis.com";
inline constexpr std::string_view kCloudCodeProdUpstream = "https://cloudcode-pa.googleapis.com";
inline constexpr std::string_view kAICodeDefaultUpstream = "https://aicode.googleapis.com";
inline constexpr std::string_view kGeminiDefaultUpstream = "https://generativelanguage.googleapis.com";

struct CatalogSnapshot {
    std::set<std::string> occupied_keys;
    std::set<std::string> used_slots;
    bool use_grouped = false;
};

[[nodiscard]] bool is_cloudcode_path(std::string_view path) noexcept;
[[nodiscard]] bool is_aicode_path(std::string_view path) noexcept;
[[nodiscard]] bool is_cloudcode_generation_path(std::string_view path) noexcept;

// Parses "/v1beta/models/<model>:<action>" or "/v1/models/<model>:<action>" or "/models/<model>:<action>"
struct ParsedGeminiPath {
    std::string model;
    std::string action;  // generateContent, streamGenerateContent, countTokens
};
[[nodiscard]] std::optional<ParsedGeminiPath> parse_gemini_action_path(std::string_view path);

// Injects enabled custom models into /v1internal:fetchAvailableModels response JSON.
CatalogSnapshot inject_custom_models_into_catalog(JsonValue& doc, const Config& cfg);

// Injects enabled custom models into /v1internal:listExperiments response JSON.
void inject_orchestrator_roles_into_experiments(JsonValue& doc, const Config& cfg, const CatalogSnapshot& snap = {});

// Injects enabled custom models into /v1alpha:fetchConfig response JSON.
void inject_orchestrator_roles_into_aicode_config(JsonValue& doc, const Config& cfg, const CatalogSnapshot& snap = {});

// Defense-in-depth sanitizer for native CloudCode generation bodies: strips only
// synthetic BYOM thoughtSignature markers while preserving genuine Google signatures.
struct SanitizeResult {
    std::string body;
    bool stripped_gzip = false;
    bool modified = false;
};
[[nodiscard]] bool sanitize_cloudcode_json(JsonValue& val);
[[nodiscard]] SanitizeResult sanitize_cloudcode_request_body(std::string_view raw, std::string_view content_encoding);

// Wraps a GeminiResponse JSON object in Antigravity's CloudCode envelope.
[[nodiscard]] JsonValue wrap_cloudcode_response(const JsonValue& gemini_resp);

// Builds GET /v1beta/models response listing enabled custom models.
[[nodiscard]] JsonValue build_gemini_model_list(const Config& cfg);

}  // namespace agycm
