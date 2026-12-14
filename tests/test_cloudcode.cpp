// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/cloudcode.hpp"
#include "agycm/crypto_tls.hpp"
#include "agycm/translator.hpp"
#include "test_framework.hpp"

using namespace agycm;

AGYCM_TEST(catalog_injection_and_orchestrator_roles) {
    Config cfg;
    cfg.antigravity.unlock_orchestrator = true;
    ProviderConfig p;
    p.id = "openrouter";
    p.api = ApiDialect::OpenAIChat;
    p.base_url = "https://openrouter.ai/api/v1";
    p.models.push_back(ModelConfig{
        .id = "anthropic/claude-sonnet-4.5",
        .name = "Claude Sonnet 4.5",
        .alias = "sonnet",
        .reasoning = true,
        .supports_images = true,
        .context_window = 200000,
        .max_output_tokens = 16384,
        .thinking = ThinkingConfig{.default_level = "high", .efforts = {"low", "high"}},
    });
    cfg.providers.push_back(p);

    JsonValue doc = JsonValue::object({
        {"models", JsonValue::object({
            {"gemini-4-neon", JsonValue::object({{"model", "MODEL_PLACEHOLDER_M334"}, {"displayName", "Gemini 4 Neon"}})},
        })},
        {"groupedModels", JsonValue::object({
            {"gemini-4-neon", JsonValue::object({{"displayName", "Gemini 4 Neon"}})},
        })},
        {"agentModelSorts", JsonValue::array({
            JsonValue::object({
                {"displayName", "Recommended"},
                {"groups", JsonValue::array({
                    JsonValue::object({{"displayName", "Models"}, {"modelIds", JsonValue::array({"gemini-4-neon"})}}),
                })},
            }),
        })},
    });

    auto snap = inject_custom_models_into_catalog(doc, cfg);
    REQUIRE(doc["models"].contains("byom/sonnet-low"));
    REQUIRE(doc["models"].contains("byom/sonnet-high"));
    REQUIRE(doc["models"].contains("gemini-pro-orchestrator"));
    // Slot M334 was already occupied by gemini-4-neon, so custom models must start at M335+
    REQUIRE(doc["models"]["byom/sonnet-low"]["model"].as_string() != "MODEL_PLACEHOLDER_M334");
    REQUIRE(doc["models"]["byom/sonnet-high"]["modelUrl"].as_string().starts_with("gemini-api://"));
    REQUIRE(doc["groupedModels"].contains("byom/sonnet"));

    JsonValue exp_doc = JsonValue::object({{"flags", JsonValue::array()}});
    inject_orchestrator_roles_into_experiments(exp_doc, cfg, snap);
    REQUIRE_EQ(exp_doc["flags"].size(), 1u);
    auto roles = parse_json(exp_doc["flags"].as_array()[0]["stringValue"].as_string());
    REQUIRE(roles.has_value());
    REQUIRE_EQ((*roles)["orchestrators"].as_array()[0].as_string(), "byom/sonnet");
}

AGYCM_TEST(thought_signature_sanitizer_strips_only_synthetic) {
    std::string synthetic = base64_encode("agy-anthropic-sig-v1:old_blob");
    std::string genuine = base64_encode("native_google_signature_bytes");

    JsonValue req = JsonValue::object({
        {"contents", JsonValue::array({
            JsonValue::object({
                {"role", "model"},
                {"parts", JsonValue::array({
                    JsonValue::object({{"text", "t1"}, {"thought", true}, {"thoughtSignature", synthetic}}),
                    JsonValue::object({{"functionCall", JsonValue::object({{"name", "ls"}})}, {"thoughtSignature", synthetic}}),
                    JsonValue::object({{"functionCall", JsonValue::object({{"name", "pwd"}})}, {"thoughtSignature", genuine}}),
                })},
            }),
        })},
    });

    auto san = sanitize_cloudcode_request_body(req.dump(), "");
    REQUIRE(san.modified);
    auto out = parse_json(san.body);
    REQUIRE(out.has_value());
    const auto& parts = (*out)["contents"].as_array()[0]["parts"].as_array();
    REQUIRE(!parts[0].contains("thoughtSignature"));
    REQUIRE_EQ(parts[1]["thoughtSignature"].as_string(), std::string(kPlaceholderThoughtSignature));
    REQUIRE_EQ(parts[2]["thoughtSignature"].as_string(), genuine);
}

int main() { return agycm::test::run_all(); }
