// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/translator.hpp"
#include "test_framework.hpp"

using namespace agycm;

namespace {

JsonValue sample_gemini_req() {
    return JsonValue::object({
        {"systemInstruction", JsonValue::object({
            {"parts", JsonValue::array({JsonValue::object({{"text", "You are a helpful coding agent."}})})},
        })},
        {"tools", JsonValue::array({
            JsonValue::object({
                {"functionDeclarations", JsonValue::array({
                    JsonValue::object({
                        {"name", "read_file"},
                        {"description", "Read file content"},
                        {"parameters", JsonValue::object({
                            {"type", "OBJECT"},
                            {"properties", JsonValue::object({
                                {"path", JsonValue::object({{"type", "STRING"}, {"minLength", "1"}})},
                            })},
                        })},
                    }),
                })},
            }),
        })},
        {"contents", JsonValue::array({
            JsonValue::object({
                {"role", "user"},
                {"parts", JsonValue::array({JsonValue::object({{"text", "Read main.cpp"}})})},
            }),
            JsonValue::object({
                {"role", "model"},
                {"parts", JsonValue::array({
                    JsonValue::object({{"text", "Thinking about reading..."}, {"thought", true}}),
                    JsonValue::object({{"functionCall", JsonValue::object({{"id", "c1"}, {"name", "read_file"}, {"args", JsonValue::object({{"path", "main.cpp"}})}})}}),
                })},
            }),
            JsonValue::object({
                {"role", "model"},  // Antigravity sometimes tags functionResponse with model role
                {"parts", JsonValue::array({
                    JsonValue::object({{"functionResponse", JsonValue::object({{"id", "c1"}, {"name", "read_file"}, {"response", JsonValue::object({{"output", "int main(){}"}})}})}}),
                })},
            }),
        })},
    });
}

}  // namespace

AGYCM_TEST(openai_chat_request_and_stream_translation) {
    TranslateOptions opts;
    opts.provider.api = ApiDialect::OpenAIChat;
    opts.provider.base_url = "https://api.openai.com/v1";
    opts.model.id = "gpt-5";
    opts.model.reasoning = true;
    opts.stream = true;

    auto oai = gemini_to_openai_chat(sample_gemini_req(), opts);
    REQUIRE(oai.has_value());
    REQUIRE_EQ((*oai)["model"].as_string(), "gpt-5");
    REQUIRE_EQ((*oai)["tools"].as_array()[0]["function"]["parameters"]["type"].as_string(), "object");
    REQUIRE_EQ((*oai)["tools"].as_array()[0]["function"]["parameters"]["properties"]["path"]["minLength"].as_int(), 1);

    // Verify functionResponse became role="tool"
    bool saw_tool_msg = false;
    for (const auto& m : (*oai)["messages"].as_array()) {
        if (m["role"].as_string() == "tool") {
            REQUIRE_EQ(m["tool_call_id"].as_string(), "c1");
            REQUIRE_EQ(m["content"].as_string(), "int main(){}");
            saw_tool_msg = true;
        }
    }
    REQUIRE(saw_tool_msg);

    // Stream translation: reasoning + text + tool call + usage
    OpenAIChatStreamTranslator tr("openai/gpt-5");
    std::vector<JsonValue> chunks;
    auto emit = [&](const JsonValue& c) { chunks.push_back(c); };

    REQUIRE(tr.on_sse_event({"", R"({"id":"chat1","choices":[{"delta":{"reasoning_content":"plan"}}]})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"", R"({"id":"chat1","choices":[{"delta":{"content":"Done."}}]})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"", R"({"id":"chat1","choices":[{"delta":{"tool_calls":[{"index":0,"id":"tc_1","function":{"name":"read_file","arguments":"{\"path\":"}}]}}]})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"", R"({"id":"chat1","choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\"a.cpp\"}"}}]},"finish_reason":"tool_calls"}]})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"", R"({"id":"chat1","choices":[],"usage":{"prompt_tokens":100,"completion_tokens":20}})" }, emit).has_value());
    REQUIRE(tr.on_sse_event({"", "[DONE]"}, emit).has_value());

    REQUIRE(chunks.size() >= 4u);
    REQUIRE_EQ(chunks[0]["candidates"].as_array()[0]["content"]["parts"].as_array()[0]["thought"].as_bool(), true);
    REQUIRE_EQ(chunks[1]["candidates"].as_array()[0]["content"]["parts"].as_array()[0]["text"].as_string(), "Done.");
    const auto& tc_part = chunks[2]["candidates"].as_array()[0]["content"]["parts"].as_array()[0];
    REQUIRE_EQ(tc_part["thoughtSignature"].as_string(), std::string(kPlaceholderThoughtSignature));
    REQUIRE_EQ(tc_part["functionCall"]["name"].as_string(), "read_file");
    REQUIRE_EQ(tc_part["functionCall"]["args"]["path"].as_string(), "a.cpp");
    REQUIRE_EQ(tr.usage().input_tokens, 100);
    REQUIRE_EQ(tr.usage().output_tokens, 20);
}

AGYCM_TEST(anthropic_messages_request_cache_replay_and_stream) {
    ReplayCache cache;
    cache.store_thinking("Thinking about reading...", "sig_authentic_123");

    TranslateOptions opts;
    opts.provider.api = ApiDialect::AnthropicMessages;
    opts.provider.base_url = "https://api.anthropic.com/v1";
    opts.model.id = "claude-sonnet-4-5";
    opts.model.reasoning = true;
    opts.prompt_cache = true;
    opts.replay_cache = &cache;

    auto anth = gemini_to_anthropic(sample_gemini_req(), opts);
    REQUIRE(anth.has_value());
    REQUIRE_EQ((*anth)["model"].as_string(), "claude-sonnet-4-5");
    // System & last tool carry ephemeral prompt cache control
    REQUIRE_EQ((*anth)["system"].as_array().back()["cache_control"]["type"].as_string(), "ephemeral");
    REQUIRE_EQ((*anth)["tools"].as_array().back()["cache_control"]["type"].as_string(), "ephemeral");
    // Assistant turn replayed cached signature and functionResponse became user tool_result
    const auto& msgs = (*anth)["messages"].as_array();
    REQUIRE_EQ(msgs.size(), 3u);
    REQUIRE_EQ(msgs[1]["role"].as_string(), "assistant");
    REQUIRE_EQ(msgs[1]["content"].as_array()[0]["type"].as_string(), "thinking");
    REQUIRE_EQ(msgs[1]["content"].as_array()[0]["signature"].as_string(), "sig_authentic_123");
    REQUIRE_EQ(msgs[2]["role"].as_string(), "user");
    REQUIRE_EQ(msgs[2]["content"].as_array()[0]["type"].as_string(), "tool_result");

    // Stream translation stores thinking signature into ReplayCache
    ReplayCache cache2;
    AnthropicStreamTranslator tr("anthropic/claude-sonnet-4-5", &cache2);
    std::vector<JsonValue> chunks;
    auto emit = [&](const JsonValue& c) { chunks.push_back(c); };

    REQUIRE(tr.on_sse_event({"message_start", R"({"type":"message_start","message":{"id":"msg_1","usage":{"input_tokens":55,"cache_read_input_tokens":40}}})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"content_block_start", R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"content_block_delta", R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"deep thought"}})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"content_block_delta", R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"sig_xyz"}})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"content_block_stop", R"({"type":"content_block_stop","index":0})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"content_block_start", R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"content_block_delta", R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"Answer"}})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"message_delta", R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":12}})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"message_stop", R"({"type":"message_stop"})"}, emit).has_value());

    REQUIRE_EQ(cache2.lookup_thinking("deep thought"), "sig_xyz");
    REQUIRE_EQ(tr.usage().input_tokens, 55);
    REQUIRE_EQ(tr.usage().cache_read_tokens, 40);
    REQUIRE_EQ(tr.usage().output_tokens, 12);
}

AGYCM_TEST(openai_responses_request_and_stream) {
    TranslateOptions opts;
    opts.provider.api = ApiDialect::OpenAIResponses;
    opts.model.id = "gpt-5";
    opts.model.reasoning = true;
    opts.stream = true;

    auto req = gemini_to_openai_responses(sample_gemini_req(), opts);
    REQUIRE(req.has_value());
    REQUIRE_EQ((*req)["instructions"].as_string(), "You are a helpful coding agent.");
    REQUIRE((*req)["input"].is_array());

    OpenAIResponsesStreamTranslator tr("openai/gpt-5");
    std::vector<JsonValue> chunks;
    auto emit = [&](const JsonValue& c) { chunks.push_back(c); };
    REQUIRE(tr.on_sse_event({"response.created", R"({"type":"response.created","response":{"id":"resp_1"}})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"response.output_text.delta", R"({"type":"response.output_text.delta","delta":"Hello!"})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"response.completed", R"({"type":"response.completed","response":{"id":"resp_1","usage":{"input_tokens":10,"output_tokens":5}}})"}, emit).has_value());

    REQUIRE_EQ(chunks.size(), 2u);
    REQUIRE_EQ(chunks[0]["candidates"].as_array()[0]["content"]["parts"].as_array()[0]["text"].as_string(), "Hello!");
    REQUIRE_EQ(tr.usage().output_tokens, 5);
}

AGYCM_TEST(deepseek_docs_limits_thinking_and_reasoning_content) {
    ProviderConfig prov;
    prov.id = "deepseek";
    prov.api = ApiDialect::OpenAIChat;
    prov.base_url = "https://api.deepseek.com";
    REQUIRE(prov.is_deepseek());

    ModelConfig flash;
    flash.id = "deepseek-flash";
    apply_known_model_defaults(prov, flash);
    REQUIRE_EQ(flash.context_window, 1000000);
    REQUIRE_EQ(flash.max_output_tokens, 393216);
    REQUIRE_EQ(flash.default_max_output, 65536);
    REQUIRE(flash.reasoning);
    REQUIRE(flash.supports_images);

    ModelConfig pro;
    pro.id = "deepseek-v4-pro";
    apply_known_model_defaults(prov, pro);
    REQUIRE_EQ(pro.context_window, 1000000);
    REQUIRE_EQ(pro.max_output_tokens, 393216);
    REQUIRE(!pro.supports_images);

    // 1. OpenAI Chat format: max_tokens=65536 (high), 131072 (max), thinking.type=enabled, reasoning_content preserved
    TranslateOptions opts;
    opts.provider = prov;
    opts.model = flash;
    opts.stream = true;
    opts.effort_override = "max";

    auto req_oai = gemini_to_openai_chat(sample_gemini_req(), opts);
    REQUIRE(req_oai.has_value());
    REQUIRE(!req_oai->contains("max_completion_tokens"));
    REQUIRE_EQ((*req_oai)["max_tokens"].as_int(), 131072);
    REQUIRE_EQ((*req_oai)["thinking"]["type"].as_string(), "enabled");
    REQUIRE_EQ((*req_oai)["reasoning_effort"].as_string(), "max");
    bool saw_assistant_rc = false;
    for (const auto& m : (*req_oai)["messages"].as_array()) {
        if (m["role"].as_string() == "assistant") {
            REQUIRE(m.contains("reasoning_content"));
            REQUIRE_EQ(m["reasoning_content"].as_string(), "Thinking about reading...");
            saw_assistant_rc = true;
        }
    }
    REQUIRE(saw_assistant_rc);

    // Non-thinking mode disables thinking explicitly and defaults to 8K max_tokens
    opts.effort_override = "off";
    auto req_off = gemini_to_openai_chat(sample_gemini_req(), opts);
    REQUIRE(req_off.has_value());
    REQUIRE_EQ((*req_off)["thinking"]["type"].as_string(), "disabled");
    REQUIRE_EQ((*req_off)["max_tokens"].as_int(), 8192);

    // 2. Anthropic Messages format: thinking.type=enabled + output_config.effort=max
    opts.provider.api = ApiDialect::AnthropicMessages;
    opts.provider.base_url = "https://api.deepseek.com/anthropic";
    opts.effort_override = "max";
    auto req_anth = gemini_to_anthropic(sample_gemini_req(), opts);
    REQUIRE(req_anth.has_value());
    REQUIRE_EQ((*req_anth)["thinking"]["type"].as_string(), "enabled");
    REQUIRE(!(*req_anth)["thinking"].contains("budget_tokens"));
    REQUIRE_EQ((*req_anth)["output_config"]["effort"].as_string(), "max");
    REQUIRE_EQ((*req_anth)["max_tokens"].as_int(), 131072);

    // 3. Responses API format: reasoning.effort=max + output_config.effort=max
    opts.provider.api = ApiDialect::OpenAIResponses;
    opts.provider.base_url = "https://api.deepseek.com";
    auto req_resp = gemini_to_openai_responses(sample_gemini_req(), opts);
    REQUIRE(req_resp.has_value());
    REQUIRE_EQ((*req_resp)["reasoning"]["effort"].as_string(), "max");
    REQUIRE_EQ((*req_resp)["output_config"]["effort"].as_string(), "max");
}

AGYCM_TEST(cloudcode_protobuf_integer_tool_schema_normalization) {
    // Reproduces Antigravity CloudCode tool declarations where google.ai.generativelanguage.v1beta.Type
    // is serialized as protobuf integer enums (1=STRING, 2=NUMBER, 3=INTEGER, 4=BOOLEAN, 5=ARRAY, 6=OBJECT).
    JsonValue cloud_req = JsonValue::object({
        {"toolConfig", JsonValue::object({
            {"functionCallingConfig", JsonValue::object({{"mode", 1}})},
        })},
        {"tools", JsonValue::array({
            JsonValue::object({
                {"functionDeclarations", JsonValue::array({
                    JsonValue::object({
                        {"name", "send_message"},
                        {"description", "Send a message to another agent."},
                        {"parameters", JsonValue::object({
                            {"type", 6},
                            {"propertyOrdering", JsonValue::array({"Message", "Recipient"})},
                            {"properties", JsonValue::object({
                                {"Message", JsonValue::object({{"type", 1}, {"nullable", false}})},
                                {"Recipient", JsonValue::object({{"type", 1}, {"minLength", "1"}})},
                                {"Priority", JsonValue::object({{"type", 3}, {"minimum", "0"}})},
                                {"Weight", JsonValue::object({{"type", 2}})},
                                {"Urgent", JsonValue::object({{"type", 4}})},
                                {"Tags", JsonValue::object({{"type", 5}})},
                                {"Kind", JsonValue::object({{"type", "TYPE_STRING"}, {"format", "enum"}, {"enum", JsonValue::array({"a", "b"})}})},
                                {"type", JsonValue::object({{"type", 1}})},  // property literally named "type"
                                {"Meta", JsonValue::object({{"type", 0}, {"properties", JsonValue::object({{"k", JsonValue::object({{"type", 1}})}})}})},
                            })},
                            {"required", JsonValue::array({"Message", "Recipient", "MissingGhost"})},
                        })},
                    }),
                })},
            }),
        })},
        {"contents", JsonValue::array({
            JsonValue::object({{"role", "user"}, {"parts", JsonValue::array({JsonValue::object({{"text", "hi"}})})}}),
        })},
    });

    TranslateOptions opts;
    opts.provider.id = "deepseek";
    opts.provider.api = ApiDialect::OpenAIChat;
    opts.provider.base_url = "https://api.deepseek.com";
    opts.model.id = "deepseek-flash";
    opts.model.supports_tools = true;

    auto oai = gemini_to_openai_chat(cloud_req, opts);
    REQUIRE(oai.has_value());
    REQUIRE_EQ((*oai)["tool_choice"].as_string(), "auto");

    const auto& params = (*oai)["tools"].as_array()[0]["function"]["parameters"];
    REQUIRE_EQ(params["type"].as_string(), "object");
    REQUIRE(!params.contains("propertyOrdering"));
    const auto& props = params["properties"];
    REQUIRE_EQ(props["Message"]["type"].as_string(), "string");
    REQUIRE(!props["Message"].contains("nullable"));
    REQUIRE_EQ(props["Recipient"]["type"].as_string(), "string");
    REQUIRE_EQ(props["Recipient"]["minLength"].as_int(), 1);
    REQUIRE_EQ(props["Priority"]["type"].as_string(), "integer");
    REQUIRE_EQ(props["Weight"]["type"].as_string(), "number");
    REQUIRE_EQ(props["Urgent"]["type"].as_string(), "boolean");
    REQUIRE_EQ(props["Tags"]["type"].as_string(), "array");
    REQUIRE(props["Tags"]["items"].is_object());
    REQUIRE_EQ(props["Kind"]["type"].as_string(), "string");
    REQUIRE(!props["Kind"].contains("format"));
    REQUIRE_EQ(props["type"]["type"].as_string(), "string");
    REQUIRE_EQ(props["Meta"]["type"].as_string(), "object");
    REQUIRE_EQ(params["required"].size(), 2u);  // MissingGhost filtered out
}

AGYCM_TEST(refuseless_docs_limits_max_reasoning_and_vision) {
    ProviderConfig prov;
    prov.id = "refuseless";
    prov.api = ApiDialect::OpenAIChat;
    prov.base_url = "https://api.refuseless.com/v1";
    REQUIRE(prov.is_refuseless());
    REQUIRE(!prov.is_deepseek());

    ModelConfig m1214;
    m1214.id = "deepseek-v4.1-flash-1214";
    apply_known_model_defaults(prov, m1214);
    REQUIRE_EQ(m1214.context_window, 1048576);
    REQUIRE_EQ(m1214.max_output_tokens, 131072);
    REQUIRE_EQ(m1214.default_max_output, 131072);
    REQUIRE(m1214.reasoning);
    REQUIRE(m1214.supports_images);
    REQUIRE_EQ(m1214.thinking.default_level, "max");

    ModelConfig mabl;
    mabl.id = "deepseek-v4.1-flash-abliterated";
    apply_known_model_defaults(prov, mabl);
    REQUIRE_EQ(mabl.context_window, 1048576);
    REQUIRE_EQ(mabl.max_output_tokens, 131072);
    REQUIRE_EQ(mabl.thinking.default_level, "max");
    REQUIRE(mabl.supports_images);

    // 1. OpenAI Chat: max_tokens=131072, default reasoning_effort=max (not downgraded to high),
    // no extra DeepSeek `thinking` field, reasoning_content preserved, prompt_cache_key forwarded.
    TranslateOptions opts;
    opts.provider = prov;
    opts.model = m1214;
    opts.stream = true;
    opts.prompt_cache_key = "cascade:abc123";

    auto req_max = gemini_to_openai_chat(sample_gemini_req(), opts);
    REQUIRE(req_max.has_value());
    REQUIRE(!req_max->contains("max_completion_tokens"));
    REQUIRE(!req_max->contains("thinking"));
    REQUIRE_EQ((*req_max)["max_tokens"].as_int(), 131072);
    REQUIRE_EQ((*req_max)["reasoning_effort"].as_string(), "max");
    REQUIRE_EQ((*req_max)["prompt_cache_key"].as_string(), "cascade:abc123");

    bool saw_rc = false;
    for (const auto& m : (*req_max)["messages"].as_array()) {
        if (m["role"].as_string() == "assistant") {
            REQUIRE_EQ(m["reasoning_content"].as_string(), "Thinking about reading...");
            saw_rc = true;
        }
    }
    REQUIRE(saw_rc);

    // Off and minimal mappings
    opts.effort_override = "off";
    auto req_off = gemini_to_openai_chat(sample_gemini_req(), opts);
    REQUIRE(req_off.has_value());
    REQUIRE_EQ((*req_off)["reasoning_effort"].as_string(), "off");

    opts.effort_override = "minimal";
    auto req_min = gemini_to_openai_chat(sample_gemini_req(), opts);
    REQUIRE(req_min.has_value());
    REQUIRE_EQ((*req_min)["reasoning_effort"].as_string(), "low");

    // Remote image URL in fileData must not be sent as image_url on Refuseless (returns 400);
    // inline base64 data URLs remain supported.
    JsonValue img_req = JsonValue::object({
        {"contents", JsonValue::array({
            JsonValue::object({
                {"role", "user"},
                {"parts", JsonValue::array({
                    JsonValue::object({{"inlineData", JsonValue::object({{"mimeType", "image/png"}, {"data", "iVBORw=="}})}}),
                    JsonValue::object({{"fileData", JsonValue::object({{"mimeType", "image/png"}, {"fileUri", "https://example.com/a.png"}})}}),
                })},
            }),
        })},
    });
    opts.effort_override = "";
    auto req_img = gemini_to_openai_chat(img_req, opts);
    REQUIRE(req_img.has_value());
    const auto& ucontent = (*req_img)["messages"].as_array()[0]["content"].as_array();
    REQUIRE_EQ(ucontent.size(), 2u);
    REQUIRE_EQ(ucontent[0]["type"].as_string(), "image_url");
    REQUIRE(ucontent[0]["image_url"]["url"].as_string().starts_with("data:image/png;base64,"));
    REQUIRE_EQ(ucontent[1]["type"].as_string(), "text");

    // 2. Streaming reasoning_tokens capture
    OpenAIChatStreamTranslator tr("refuseless/deepseek-v4.1-flash-1214");
    std::vector<JsonValue> chunks;
    auto emit = [&](const JsonValue& c) { chunks.push_back(c); };
    REQUIRE(tr.on_sse_event({"", R"({"id":"c1","choices":[],"usage":{"prompt_tokens":50,"completion_tokens":30,"prompt_tokens_details":{"cached_tokens":10},"completion_tokens_details":{"reasoning_tokens":18}}})"}, emit).has_value());
    REQUIRE(tr.on_sse_event({"", "[DONE]"}, emit).has_value());
    REQUIRE_EQ(tr.usage().thought_tokens, 18);
    REQUIRE_EQ(tr.usage().cache_read_tokens, 10);

    // 3. Responses API & Anthropic Messages API on Refuseless
    opts.provider.api = ApiDialect::OpenAIResponses;
    auto req_resp = gemini_to_openai_responses(sample_gemini_req(), opts);
    REQUIRE(req_resp.has_value());
    REQUIRE_EQ((*req_resp)["reasoning"]["effort"].as_string(), "max");

    opts.provider.api = ApiDialect::AnthropicMessages;
    auto req_anth = gemini_to_anthropic(sample_gemini_req(), opts);
    REQUIRE(req_anth.has_value());
    REQUIRE_EQ((*req_anth)["output_config"]["effort"].as_string(), "max");

    AnthropicStreamTranslator atr("refuseless/deepseek-v4.1-flash-1214");
    std::vector<JsonValue> achunks;
    auto aemit = [&](const JsonValue& c) { achunks.push_back(c); };
    REQUIRE(atr.on_sse_event({"message_start", R"({"type":"message_start","message":{"id":"m1","usage":{"input_tokens":0}}})"}, aemit).has_value());
    REQUIRE(atr.on_sse_event({"message_delta", R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"input_tokens":42,"cache_read_input_tokens":12,"output_tokens":9}})"}, aemit).has_value());
    REQUIRE(atr.on_sse_event({"message_stop", R"({"type":"message_stop"})"}, aemit).has_value());
    REQUIRE_EQ(atr.usage().input_tokens, 42);
    REQUIRE_EQ(atr.usage().cache_read_tokens, 12);
    REQUIRE_EQ(atr.usage().output_tokens, 9);
}

AGYCM_TEST(koicompute_docs_limits_max_reasoning_and_vision) {
    ProviderConfig prov;
    prov.id = "koicompute";
    prov.api = ApiDialect::OpenAIChat;
    prov.base_url = "https://api.koicompute.co/v1";
    REQUIRE(prov.is_koicompute());

    ModelConfig mc;
    mc.id = "deepseek/deepseek-v4.1-flash-1214";
    apply_known_model_defaults(prov, mc);
    REQUIRE_EQ(mc.context_window, 1048576);
    REQUIRE_EQ(mc.max_output_tokens, 131072);
    REQUIRE_EQ(mc.default_max_output, 131072);
    REQUIRE(mc.reasoning);
    REQUIRE(mc.supports_images);
    REQUIRE_EQ(mc.thinking.default_level, "max");

    TranslateOptions opts{
        .provider = prov,
        .model = mc,
        .stream = true,
        .prompt_cache = true,
        .prompt_cache_key = "koi-scope-1",
    };
    auto req = gemini_to_openai_chat(sample_gemini_req(), opts);
    REQUIRE(req.has_value());
    REQUIRE_EQ((*req)["model"].as_string(), "deepseek/deepseek-v4.1-flash-1214");
    REQUIRE_EQ((*req)["max_tokens"].as_int(), std::int64_t{131072});
    REQUIRE_EQ((*req)["reasoning_effort"].as_string(), "max");
    REQUIRE_EQ((*req)["prompt_cache_key"].as_string(), "koi-scope-1");

    // A crude char-based estimate over the context window must not collapse
    // max_tokens to 1024: local proxy/shrinker may trim the real prompt, and
    // an upstream provider will enforce its own actual token limit.
    opts.approx_input_tokens = 1215046;
    REQUIRE_EQ(resolve_max_output_tokens(sample_gemini_req(), opts), 131072);
    auto req_over = gemini_to_anthropic(sample_gemini_req(), opts);
    REQUIRE(req_over.has_value());
    REQUIRE_EQ((*req_over)["max_tokens"].as_int(), std::int64_t{131072});

    // Normal headroom clamping still applies when the estimate fits comfortably.
    opts.approx_input_tokens = 1000000;
    REQUIRE_EQ(resolve_max_output_tokens(sample_gemini_req(), opts), 46528);
}

int main() { return agycm::test::run_all(); }
