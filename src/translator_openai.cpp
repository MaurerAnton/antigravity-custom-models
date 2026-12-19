// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/translator.hpp"

#include "agycm/crypto_tls.hpp"
#include "agycm/http_types.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <set>

namespace agycm {

namespace {

bool is_schema_int_keyword(std::string_view k) {
    static constexpr std::array<std::string_view, 8> kKeys = {
        "minItems", "maxItems", "minLength", "maxLength",
        "minProperties", "maxProperties", "minContains", "maxContains"
    };
    for (auto key : kKeys) {
        if (k == key) return true;
    }
    return false;
}

bool is_schema_num_keyword(std::string_view k) {
    static constexpr std::array<std::string_view, 5> kKeys = {
        "minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "multipleOf"
    };
    for (auto key : kKeys) {
        if (k == key) return true;
    }
    return false;
}

bool is_schema_map_keyword(std::string_view k) {
    return k == "properties" || k == "$defs" || k == "definitions" ||
           k == "patternProperties" || k == "dependentSchemas";
}

bool is_schema_literal_keyword(std::string_view k) {
    return k == "enum" || k == "const" || k == "default" || k == "examples";
}

// Converts Google Gemini / CloudCode protobuf Type enum (int 1..7 or "STRING"/"TYPE_STRING")
// into standard lowercase JSON Schema type strings.
std::string normalize_schema_type_token(const JsonValue& v) {
    auto from_enum_int = [](std::int64_t n) -> std::string {
        switch (n) {
            case 1: return "string";
            case 2: return "number";
            case 3: return "integer";
            case 4: return "boolean";
            case 5: return "array";
            case 6: return "object";
            case 7: return "null";
            default: return {};
        }
    };
    if (v.is_number()) {
        return from_enum_int(v.as_int(0));
    }
    if (!v.is_string()) return {};
    std::string low = to_lower_ascii(trim_ascii(v.as_string_view()));
    if (low.starts_with("type_")) low.erase(0, 5);
    if (low == "string" || low == "number" || low == "integer" ||
        low == "boolean" || low == "array" || low == "object" || low == "null") {
        return low;
    }
    if (low == "bool") return "boolean";
    if (low == "int" || low == "int32" || low == "int64") return "integer";
    if (low == "float" || low == "double") return "number";
    std::int64_t num = 0;
    auto [p, ec] = std::from_chars(low.data(), low.data() + low.size(), num);
    if (ec == std::errc{} && p == low.data() + low.size()) {
        return from_enum_int(num);
    }
    return {};
}

std::string parse_tool_calling_mode(const JsonValue* v) {
    if (!v) return {};
    if (v->is_number()) {
        switch (v->as_int(0)) {
            case 1: return "auto";
            case 2: return "any";
            case 3: return "none";
            case 4: return "auto";  // VALIDATED
            default: return {};
        }
    }
    if (!v->is_string()) return {};
    std::string m = to_lower_ascii(trim_ascii(v->as_string_view()));
    if (m.starts_with("mode_")) m.erase(0, 5);
    if (m == "validated") return "auto";
    return m;
}

const JsonValue* effective_system(const JsonValue& req) {
    if (const auto* s = req.find("systemInstruction"); s && s->is_object()) return s;
    if (const auto* s = req.find("system_instruction"); s && s->is_object()) return s;
    return nullptr;
}

JsonValue decode_tool_args_object(std::string_view raw) {
    std::string t = trim_ascii(raw);
    if (t.empty()) return JsonValue::object();
    auto parsed = parse_json(t);
    if (parsed && parsed->is_object()) return std::move(*parsed);
    return JsonValue::object();
}

JsonValue make_text_chunk(std::string_view model_label, std::string_view resp_id, std::string_view text, bool thought) {
    JsonValue part = JsonValue::object();
    part.set("text", std::string(text));
    if (thought) part.set("thought", true);

    JsonValue cand = JsonValue::object();
    cand.set("index", 0);
    cand.set("content", JsonValue::object({
        {"role", "model"},
        {"parts", JsonValue::array({std::move(part)})},
    }));

    JsonValue chunk = JsonValue::object();
    if (!resp_id.empty()) chunk.set("responseId", std::string(resp_id));
    chunk.set("modelVersion", std::string(model_label));
    chunk.set("candidates", JsonValue::array({std::move(cand)}));
    return chunk;
}

JsonValue make_tool_call_chunk(
    std::string_view model_label,
    std::string_view resp_id,
    std::string_view call_id,
    std::string_view name,
    JsonValue args) {
    JsonValue fc = JsonValue::object({
        {"id", std::string(call_id)},
        {"name", std::string(name)},
        {"args", std::move(args)},
    });
    JsonValue part = JsonValue::object({
        {"thoughtSignature", std::string(kPlaceholderThoughtSignature)},
        {"functionCall", std::move(fc)},
    });
    JsonValue cand = JsonValue::object({
        {"index", 0},
        {"content", JsonValue::object({
            {"role", "model"},
            {"parts", JsonValue::array({std::move(part)})},
        })},
    });
    JsonValue chunk = JsonValue::object();
    if (!resp_id.empty()) chunk.set("responseId", std::string(resp_id));
    chunk.set("modelVersion", std::string(model_label));
    chunk.set("candidates", JsonValue::array({std::move(cand)}));
    return chunk;
}

JsonValue make_stop_chunk(std::string_view model_label, const UsageSnapshot& usage) {
    JsonValue cand = JsonValue::object({
        {"index", 0},
        {"finishReason", map_finish_reason_to_gemini(usage.stop_reason)},
        {"content", JsonValue::object({
            {"role", "model"},
            {"parts", JsonValue::array()},
        })},
    });
    JsonValue chunk = JsonValue::object();
    if (!usage.response_id.empty()) chunk.set("responseId", usage.response_id);
    chunk.set("modelVersion", std::string(model_label));
    chunk.set("candidates", JsonValue::array({std::move(cand)}));
    chunk.set("usageMetadata", make_gemini_usage(usage));
    return chunk;
}

void sanitize_openai_messages(JsonArray& messages) {
    // Ensure every role="tool" message references a preceding assistant tool_call,
    // and ensure every assistant tool_call is followed by matching tool responses.
    JsonArray cleaned;
    std::set<std::string> known_call_ids;
    std::vector<std::string> awaiting_ids;

    auto flush_missing_tool_results = [&]() {
        for (const auto& missing_id : awaiting_ids) {
            cleaned.push_back(JsonValue::object({
                {"role", "tool"},
                {"tool_call_id", missing_id},
                {"content", "{\"status\":\"omitted_by_compaction\"}"},
            }));
        }
        awaiting_ids.clear();
    };

    for (auto& msg : messages) {
        std::string role = msg.find("role") ? msg.find("role")->as_string() : "";
        if (role == "tool") {
            std::string tid = msg.find("tool_call_id") ? msg.find("tool_call_id")->as_string() : "";
            if (tid.empty() || !known_call_ids.contains(tid)) {
                continue;  // drop orphaned tool result
            }
            std::erase(awaiting_ids, tid);
            cleaned.push_back(std::move(msg));
            continue;
        }
        if (!awaiting_ids.empty()) {
            flush_missing_tool_results();
        }
        if (role == "assistant") {
            if (const auto* tcs = msg.find("tool_calls"); tcs && tcs->is_array()) {
                for (const auto& tc : tcs->as_array()) {
                    if (const auto* id = tc.find("id"); id && id->is_string() && !id->as_string_view().empty()) {
                        known_call_ids.insert(id->as_string());
                        awaiting_ids.push_back(id->as_string());
                    }
                }
            }
        }
        cleaned.push_back(std::move(msg));
    }
    if (!awaiting_ids.empty()) {
        flush_missing_tool_results();
    }
    messages = std::move(cleaned);
}

}  // namespace

// --- Shared helpers ---

ReplayCache::ReplayCache(std::size_t max_entries, std::chrono::seconds ttl)
    : max_entries_(max_entries), ttl_(ttl) {}

void ReplayCache::store_thinking(std::string_view thinking_text, std::string_view signature) {
    std::string sig = trim_ascii(signature);
    if (thinking_text.empty() || sig.empty()) return;
    std::scoped_lock lk(mu_);
    prune_locked();
    thinking_sigs_[sha256_hex(thinking_text)] = Entry{
        .value = std::move(sig),
        .touched = std::chrono::steady_clock::now(),
    };
}

std::string ReplayCache::lookup_thinking(std::string_view thinking_text) {
    if (thinking_text.empty()) return {};
    std::scoped_lock lk(mu_);
    prune_locked();
    auto it = thinking_sigs_.find(sha256_hex(thinking_text));
    if (it == thinking_sigs_.end()) return {};
    it->second.touched = std::chrono::steady_clock::now();
    return it->second.value;
}

void ReplayCache::clear() {
    std::scoped_lock lk(mu_);
    thinking_sigs_.clear();
}

void ReplayCache::prune_locked() {
    const auto now = std::chrono::steady_clock::now();
    for (auto it = thinking_sigs_.begin(); it != thinking_sigs_.end();) {
        if (now - it->second.touched >= ttl_) it = thinking_sigs_.erase(it);
        else ++it;
    }
    while (thinking_sigs_.size() > max_entries_) {
        thinking_sigs_.erase(thinking_sigs_.begin());
    }
}

bool is_placeholder_thought_signature(std::string_view sig) {
    std::string s = trim_ascii(sig);
    return s.empty() || s == kPlaceholderThoughtSignature || s == kRawPlaceholderThoughtSignature;
}

bool is_byom_synthetic_thought_signature(std::string_view sig) {
    auto dec = base64_decode(trim_ascii(sig));
    if (!dec) return false;
    return dec->starts_with("agy-anthropic-sig-v1:") ||
           dec->starts_with("agy-openai-reasoning-v1:") ||
           dec->starts_with("agy-raw-sig-v1:") ||
           dec->starts_with("agycm-sig-v1:");
}

JsonValue normalize_json_schema(const JsonValue& schema) {
    if (schema.is_array()) {
        JsonArray out;
        out.reserve(schema.size());
        for (const auto& elem : schema.as_array()) {
            out.push_back(normalize_json_schema(elem));
        }
        return JsonValue(std::move(out));
    }
    if (!schema.is_object()) {
        return schema;
    }
    JsonObject out;
    for (const auto& [k, v] : schema.as_object()) {
        // Strip Gemini / OpenAPI-only keywords rejected by strict JSON Schema validators
        if (k == "$schema" || k == "$id" || k == "propertyOrdering" || k == "nullable" || k == "example") {
            continue;
        }
        if (k == "format" && v.is_string() && iequals_ascii(trim_ascii(v.as_string_view()), "enum")) {
            continue;
        }
        if (k == "type") {
            if (v.is_array()) {
                JsonArray types;
                std::set<std::string> seen;
                for (const auto& elem : v.as_array()) {
                    std::string t = normalize_schema_type_token(elem);
                    if (!t.empty() && seen.insert(t).second) types.emplace_back(std::move(t));
                }
                if (types.size() == 1) {
                    out.emplace(k, std::move(types[0]));
                } else if (!types.empty()) {
                    out.emplace(k, JsonValue(std::move(types)));
                }
            } else {
                std::string t = normalize_schema_type_token(v);
                if (!t.empty()) out.emplace(k, JsonValue(std::move(t)));
            }
            continue;
        }
        if (is_schema_int_keyword(k) && v.is_string()) {
            std::string trimmed = trim_ascii(v.as_string_view());
            std::int64_t n = 0;
            auto [p, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), n);
            if (ec == std::errc{} && p == trimmed.data() + trimmed.size()) {
                out.emplace(k, JsonValue(n));
                continue;
            }
        }
        if (is_schema_num_keyword(k) && v.is_string()) {
            std::string trimmed = trim_ascii(v.as_string_view());
            double d = 0.0;
            auto [p, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), d);
            if (ec == std::errc{} && p == trimmed.data() + trimmed.size()) {
                out.emplace(k, JsonValue(d));
                continue;
            }
        }
        if (is_schema_map_keyword(k) && v.is_object()) {
            JsonObject mapped;
            for (const auto& [pk, pv] : v.as_object()) {
                mapped.emplace(pk, normalize_json_schema(pv));
            }
            out.emplace(k, JsonValue(std::move(mapped)));
            continue;
        }
        if (is_schema_literal_keyword(k)) {
            out.emplace(k, v);
            continue;
        }
        if (k == "required" && v.is_array()) {
            JsonArray reqs;
            std::set<std::string> seen;
            for (const auto& elem : v.as_array()) {
                if (elem.is_string() && !elem.as_string_view().empty() && seen.insert(elem.as_string()).second) {
                    reqs.emplace_back(elem.as_string());
                }
            }
            if (!reqs.empty()) out.emplace(k, JsonValue(std::move(reqs)));
            continue;
        }
        out.emplace(k, normalize_json_schema(v));
    }

    // Infer missing type for TYPE_UNSPECIFIED (0) or omitted type
    if (!out.contains("type")) {
        if (out.contains("properties")) {
            out.emplace("type", JsonValue("object"));
        } else if (out.contains("items")) {
            out.emplace("type", JsonValue("array"));
        } else if (auto it = out.find("enum"); it != out.end() && it->second.is_array() && !it->second.empty()) {
            bool all_str = true;
            for (const auto& e : it->second.as_array()) {
                if (!e.is_string()) { all_str = false; break; }
            }
            if (all_str) out.emplace("type", JsonValue("string"));
        }
    }

    if (auto it = out.find("type"); it != out.end() && it->second.is_string()) {
        const auto t = it->second.as_string_view();
        if (t == "object" && !out.contains("properties")) {
            out.emplace("properties", JsonValue::object());
        } else if (t == "array" && !out.contains("items")) {
            out.emplace("items", JsonValue::object());
        }
    }

    // Keep only required keys present in properties when properties is explicitly declared
    if (auto pit = out.find("properties"); pit != out.end() && pit->second.is_object()) {
        if (auto rit = out.find("required"); rit != out.end() && rit->second.is_array()) {
            JsonArray filtered;
            for (const auto& r : rit->second.as_array()) {
                if (r.is_string() && pit->second.contains(r.as_string_view())) {
                    filtered.push_back(r);
                }
            }
            if (filtered.empty()) out.erase(rit);
            else rit->second = JsonValue(std::move(filtered));
        }
    }

    return JsonValue(std::move(out));
}

int resolve_max_output_tokens(const JsonValue& gemini_req, const TranslateOptions& opts) {
    int max_out = opts.model.default_max_output > 0 ? opts.model.default_max_output : 16384;
    bool explicit_req_max = false;
    if (const auto* gc = gemini_req.find("generationConfig"); gc && gc->is_object()) {
        if (const auto* m = gc->find("maxOutputTokens"); m && m->is_number() && m->as_int() > 0) {
            max_out = static_cast<int>(m->as_int());
            explicit_req_max = true;
        }
    }
    // DeepSeek default output rules (https://api-docs.deepseek.com/api/create-chat-completion):
    // 8K in non-thinking mode, 64K in thinking mode, 128K when reasoning_effort == max; hard cap 384K (393216).
    if (!explicit_req_max && opts.provider.is_deepseek()) {
        std::string eff = resolve_effective_effort(gemini_req, opts);
        bool thinking_on = opts.model.reasoning && !iequals_ascii(opts.model.thinking.mode, "off") &&
                           eff != "off" && eff != "none";
        if (!thinking_on) {
            max_out = std::min(max_out, 8192);
        } else if (eff == "max" || eff == "ultra") {
            max_out = std::max(max_out, 131072);
        } else {
            max_out = std::max(max_out, 65536);
        }
    }
    if (opts.model.max_output_tokens > 0 && max_out > opts.model.max_output_tokens) {
        max_out = opts.model.max_output_tokens;
    }
    if (opts.model.context_window > 0 && opts.approx_input_tokens > 0) {
        int margin = std::min(2048, std::max(256, opts.approx_input_tokens / 20));
        int headroom = opts.model.context_window - opts.approx_input_tokens - margin;
        // Only clamp when the rough char-based estimate still leaves headroom.
        // If the estimate alone exceeds the context window, forcing max_tokens
        // down to a tiny floor cannot make the request fit and only guarantees
        // truncated replies (e.g. Antigravity turns failing at 1024 tokens).
        // Keep the requested/model output budget and let the upstream enforce
        // its real token limit (local proxies may shrink the prompt first).
        if (headroom > 0) {
            int floor_val = std::min(1024, max_out);
            if (headroom < floor_val) headroom = floor_val;
            if (max_out > headroom) max_out = headroom;
        }
    }
    return std::max(256, max_out);
}

std::string deterministic_tool_id(int msg_idx, int part_idx, int seq, std::string_view name) {
    std::string digest = sha256_hex(std::format("{}:{}:{}:{}", msg_idx, part_idx, seq, name));
    return "call_" + digest.substr(0, 16);
}

std::string serialize_tool_response(const JsonValue& resp_obj) {
    if (resp_obj.is_null()) return "{}";
    if (resp_obj.is_object() && resp_obj.size() == 1) {
        if (const auto* o = resp_obj.find("output"); o && o->is_string()) return o->as_string();
        if (const auto* r = resp_obj.find("result"); r && r->is_string()) return r->as_string();
    }
    if (resp_obj.is_string()) return resp_obj.as_string();
    return resp_obj.dump();
}

std::string map_finish_reason_to_gemini(std::string_view upstream_reason) {
    std::string r = to_lower_ascii(trim_ascii(upstream_reason));
    if (r == "max_tokens" || r == "length") return "MAX_TOKENS";
    if (r == "content_filter" || r == "refusal") return "SAFETY";
    return "STOP";
}

JsonValue make_gemini_usage(const UsageSnapshot& u) {
    JsonValue meta = JsonValue::object();
    int total = u.input_tokens + u.output_tokens;
    meta.set("promptTokenCount", u.input_tokens);
    meta.set("candidatesTokenCount", u.output_tokens);
    meta.set("totalTokenCount", total);
    if (u.cache_read_tokens > 0) meta.set("cachedContentTokenCount", u.cache_read_tokens);
    if (u.thought_tokens > 0) meta.set("thoughtsTokenCount", u.thought_tokens);
    return meta;
}

std::string resolve_effective_effort(const JsonValue& gemini_req, const TranslateOptions& opts) {
    if (!opts.effort_override.empty()) return to_lower_ascii(trim_ascii(opts.effort_override));
    if (const auto* gc = gemini_req.find("generationConfig"); gc && gc->is_object()) {
        if (const auto* tc = gc->find("thinkingConfig"); tc && tc->is_object()) {
            if (const auto* lvl = tc->find("thinkingLevel"); lvl && lvl->is_string() && !lvl->as_string_view().empty()) {
                return to_lower_ascii(trim_ascii(lvl->as_string_view()));
            }
        }
    }
    if (!opts.model.thinking.default_level.empty()) {
        return to_lower_ascii(trim_ascii(opts.model.thinking.default_level));
    }
    return "high";
}

std::string map_deepseek_effort(std::string_view eff) {
    std::string e = to_lower_ascii(trim_ascii(eff));
    if (e == "minimal" || e == "low") return "low";
    if (e == "max" || e == "ultra") return "max";
    return "high";
}

std::string map_refuseless_effort(std::string_view eff, const std::vector<std::string>& supported) {
    std::string e = to_lower_ascii(trim_ascii(eff));
    if (e == "off" || e == "none") return "off";
    if (e == "minimal") e = "low";
    else if (e == "ultra") e = "max";
    if (e.empty()) e = "max";

    if (!supported.empty()) {
        for (const auto& s : supported) {
            if (iequals_ascii(s, e)) return to_lower_ascii(trim_ascii(s));
        }
        if (e == "medium") {
            for (const auto& s : supported) {
                if (iequals_ascii(s, "high")) return "high";
            }
        }
        if (e == "xhigh") {
            for (const auto& s : supported) {
                if (iequals_ascii(s, "max")) return "max";
            }
        }
    }
    if (e == "low") return "low";
    if (e == "max" || e == "xhigh") return "max";
    return "high";
}

bool refuseless_model_supports_off(const ModelConfig& m) {
    std::string mid = to_lower_ascii(trim_ascii(m.id));
    if (mid.starts_with("deepseek-") || mid == "gemma-4-26b-storyteller" || mid == "ergo-1.0") return true;
    for (const auto& e : m.thinking.efforts) {
        if (iequals_ascii(trim_ascii(e), "off")) return true;
    }
    return false;
}

bool list_contains_effort(const std::vector<std::string>& efforts, std::string_view target) {
    for (const auto& e : efforts) {
        if (iequals_ascii(trim_ascii(e), target)) return true;
    }
    return false;
}

// --- OpenAI Chat Completions ---

std::expected<JsonValue, std::string> gemini_to_openai_chat(
    const JsonValue& gemini_req, const TranslateOptions& opts) {
    if (!gemini_req.is_object()) return std::unexpected("empty gemini request");

    const bool is_deepseek = opts.provider.is_deepseek();
    const bool is_refuseless = opts.provider.is_refuseless();
    const bool is_koicompute = opts.provider.is_koicompute();
    const bool is_koi_or_ref = is_refuseless || is_koicompute;
    const bool preserve_rc = opts.provider.preserve_reasoning || is_deepseek || is_koi_or_ref;
    const std::string eff_raw = resolve_effective_effort(gemini_req, opts);
    const bool thinking_enabled = opts.model.reasoning &&
                                  !iequals_ascii(opts.model.thinking.mode, "off") &&
                                  eff_raw != "off" && eff_raw != "none";

    JsonValue out = JsonValue::object();
    out.set("model", opts.model.id);
    out.set("stream", opts.stream);
    // DeepSeek, Refuseless, and Koi Compute Chat Completions specify `max_tokens`; OpenAI official uses `max_completion_tokens`.
    if (is_deepseek || is_koi_or_ref) {
        out.set("max_tokens", resolve_max_output_tokens(gemini_req, opts));
    } else {
        out.set("max_completion_tokens", resolve_max_output_tokens(gemini_req, opts));
    }
    if (opts.stream) {
        out.set("stream_options", JsonValue::object({{"include_usage", true}}));
    }
    if (is_koi_or_ref && opts.prompt_cache && !opts.skip_cache && !opts.prompt_cache_key.empty()) {
        std::string key = opts.prompt_cache_key;
        if (key.size() > 200) key.resize(200);
        out.set("prompt_cache_key", std::move(key));
    }

    JsonArray messages;

    // 1. System prompt
    std::string sys_text;
    if (const auto* sys = effective_system(gemini_req)) {
        if (const auto* parts = sys->find("parts"); parts && parts->is_array()) {
            for (const auto& p : parts->as_array()) {
                if (const auto* t = p.find("text"); t && t->is_string() && !trim_ascii(t->as_string_view()).empty()) {
                    if (!sys_text.empty()) sys_text += "\n\n";
                    sys_text += t->as_string_view();
                }
            }
        }
    }
    if (!trim_ascii(opts.model.system_prompt).empty()) {
        if (!sys_text.empty()) sys_text += "\n\n";
        sys_text += trim_ascii(opts.model.system_prompt);
    }
    if (!sys_text.empty()) {
        messages.push_back(JsonValue::object({{"role", "system"}, {"content", std::move(sys_text)}}));
    }

    // 2. Tools & tool_choice
    bool tool_choice_none = false;
    JsonValue desired_tool_choice;
    if (const auto* tc = gemini_req.find("toolConfig"); tc && tc->is_object()) {
        if (const auto* fcc = tc->find("functionCallingConfig"); fcc && fcc->is_object()) {
            std::string mode = parse_tool_calling_mode(fcc->find("mode"));
            if (mode == "none") {
                tool_choice_none = true;
            } else if (mode == "any") {
                const auto* allowed = fcc->find("allowedFunctionNames");
                if (allowed && allowed->is_array() && allowed->size() == 1) {
                    desired_tool_choice = JsonValue::object({
                        {"type", "function"},
                        {"function", JsonValue::object({{"name", allowed->as_array()[0].as_string()}})},
                    });
                } else {
                    desired_tool_choice = JsonValue("required");
                }
            } else if (mode == "auto") {
                desired_tool_choice = JsonValue("auto");
            }
        }
    }

    if (opts.model.supports_tools && !tool_choice_none) {
        JsonArray tools;
        if (const auto* gtools = gemini_req.find("tools"); gtools && gtools->is_array()) {
            for (const auto& tg : gtools->as_array()) {
                const auto* decls = tg.find("functionDeclarations");
                if (!decls || !decls->is_array()) continue;
                for (const auto& fn : decls->as_array()) {
                    std::string name = fn.find("name") ? trim_ascii(fn.find("name")->as_string_view()) : "";
                    if (name.empty()) continue;
                    const JsonValue* raw_params = fn.find("parametersJsonSchema");
                    if (!raw_params || !raw_params->is_object() || raw_params->empty()) {
                        raw_params = fn.find("parameters");
                    }
                    JsonValue schema = (raw_params && raw_params->is_object())
                                           ? normalize_json_schema(*raw_params)
                                           : JsonValue::object({{"type", "object"}, {"properties", JsonValue::object()}});
                    if (!schema.contains("type") || !iequals_ascii(schema["type"].as_string_view(), "object")) {
                        schema.set("type", "object");
                    }
                    JsonValue fn_obj = JsonValue::object({
                        {"name", std::move(name)},
                        {"parameters", std::move(schema)},
                    });
                    if (const auto* desc = fn.find("description"); desc && desc->is_string() && !desc->as_string_view().empty()) {
                        fn_obj.set("description", desc->as_string());
                    }
                    tools.push_back(JsonValue::object({{"type", "function"}, {"function", std::move(fn_obj)}}));
                }
            }
        }
        if (!tools.empty()) {
            out.set("tools", std::move(tools));
            if (!desired_tool_choice.is_null()) {
                out.set("tool_choice", std::move(desired_tool_choice));
            }
        }
    }

    // 3. Messages
    std::map<std::string, std::vector<std::string>> pending_ids_by_name;
    int call_seq = 0;

    if (const auto* contents = gemini_req.find("contents"); contents && contents->is_array()) {
        const auto& arr = contents->as_array();
        for (int msg_idx = 0; msg_idx < static_cast<int>(arr.size()); ++msg_idx) {
            const auto& turn = arr[static_cast<std::size_t>(msg_idx)];
            if (!turn.is_object()) continue;
            std::string raw_role = turn.find("role") ? to_lower_ascii(trim_ascii(turn.find("role")->as_string_view())) : "user";
            std::string role = (raw_role == "model" || raw_role == "assistant") ? "assistant" : "user";

            JsonArray user_parts;
            std::string assistant_text;
            std::string assistant_reasoning;
            JsonArray tool_calls;
            JsonArray tool_results;

            const auto* parts = turn.find("parts");
            if (!parts || !parts->is_array()) continue;

            for (int part_idx = 0; part_idx < static_cast<int>(parts->size()); ++part_idx) {
                const auto& p = parts->as_array()[static_cast<std::size_t>(part_idx)];
                if (!p.is_object()) continue;

                if (p.find("thought") && p.find("thought")->as_bool()) {
                    if (role == "assistant" && preserve_rc) {
                        if (const auto* t = p.find("text"); t && t->is_string()) {
                            assistant_reasoning += t->as_string_view();
                        }
                    }
                    continue;
                }

                if (const auto* fc = p.find("functionCall"); fc && fc->is_object()) {
                    ++call_seq;
                    std::string name = fc->find("name") ? fc->find("name")->as_string() : "";
                    std::string cid = fc->find("id") ? trim_ascii(fc->find("id")->as_string_view()) : "";
                    if (cid.empty()) cid = deterministic_tool_id(msg_idx, part_idx, call_seq, name);
                    pending_ids_by_name[name].push_back(cid);
                    std::string args_str = fc->find("args") ? fc->find("args")->dump() : "{}";
                    tool_calls.push_back(JsonValue::object({
                        {"id", std::move(cid)},
                        {"type", "function"},
                        {"function", JsonValue::object({
                            {"name", std::move(name)},
                            {"arguments", std::move(args_str)},
                        })},
                    }));
                    continue;
                }

                if (const auto* fr = p.find("functionResponse"); fr && fr->is_object()) {
                    std::string name = fr->find("name") ? fr->find("name")->as_string() : "";
                    std::string cid = fr->find("id") ? trim_ascii(fr->find("id")->as_string_view()) : "";
                    if (cid.empty()) {
                        auto& q = pending_ids_by_name[name];
                        if (!q.empty()) {
                            cid = q.front();
                            q.erase(q.begin());
                        } else {
                            ++call_seq;
                            cid = deterministic_tool_id(msg_idx, part_idx, call_seq, name);
                        }
                    }
                    std::string content = fr->find("response") ? serialize_tool_response(*fr->find("response")) : "{}";
                    if (const auto* nested = fr->find("parts"); nested && nested->is_array()) {
                        for (const auto& np : nested->as_array()) {
                            if (const auto* t = np.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                                content += "\n" + t->as_string();
                            }
                        }
                    }
                    tool_results.push_back(JsonValue::object({
                        {"role", "tool"},
                        {"tool_call_id", std::move(cid)},
                        {"content", std::move(content)},
                    }));
                    continue;
                }

                if (const auto* idata = p.find("inlineData"); idata && idata->is_object()) {
                    std::string mime = idata->find("mimeType") ? trim_ascii(idata->find("mimeType")->as_string_view()) : "";
                    std::string b64 = idata->find("data") ? idata->find("data")->as_string() : "";
                    if (to_lower_ascii(mime).starts_with("image/") && opts.model.supports_images) {
                        user_parts.push_back(JsonValue::object({
                            {"type", "image_url"},
                            {"image_url", JsonValue::object({{"url", "data:" + mime + ";base64," + b64}})},
                        }));
                    } else {
                        user_parts.push_back(JsonValue::object({
                            {"type", "text"},
                            {"text", std::format("[Attached inline media ({}) not supported by model]", mime)},
                        }));
                    }
                    continue;
                }

                if (const auto* fdata = p.find("fileData"); fdata && fdata->is_object()) {
                    std::string uri = fdata->find("fileUri") ? trim_ascii(fdata->find("fileUri")->as_string_view()) : "";
                    std::string mime = fdata->find("mimeType") ? trim_ascii(fdata->find("mimeType")->as_string_view()) : "";
                    if (uri.empty()) continue;
                    const bool allow_uri_img = !is_koi_or_ref || to_lower_ascii(uri).starts_with("data:");
                    if (to_lower_ascii(mime).starts_with("image/") && opts.model.supports_images && allow_uri_img) {
                        user_parts.push_back(JsonValue::object({
                            {"type", "image_url"},
                            {"image_url", JsonValue::object({{"url", uri}})},
                        }));
                    } else {
                        user_parts.push_back(JsonValue::object({
                            {"type", "text"},
                            {"text", std::format("[Referenced file: {} ({})]", uri, mime)},
                        }));
                    }
                    continue;
                }

                if (const auto* t = p.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                    if (role == "assistant") {
                        assistant_text += t->as_string_view();
                    } else {
                        user_parts.push_back(JsonValue::object({{"type", "text"}, {"text", t->as_string()}}));
                    }
                }
            }

            if (role == "assistant") {
                if (!assistant_text.empty() || !tool_calls.empty() || !assistant_reasoning.empty()) {
                    JsonValue msg = JsonValue::object({{"role", "assistant"}});
                    if (!assistant_text.empty()) msg.set("content", std::move(assistant_text));
                    else msg.set("content", nullptr);
                    // DeepSeek requires `reasoning_content` on ALL assistant turns when `tools` is present in thinking mode.
                    const bool is_deepseek_model = is_deepseek ||
                        (is_koi_or_ref && to_lower_ascii(opts.model.id).find("deepseek") != std::string::npos);
                    if (!assistant_reasoning.empty()) {
                        msg.set("reasoning_content", std::move(assistant_reasoning));
                    } else if (is_deepseek_model && thinking_enabled && out.contains("tools")) {
                        msg.set("reasoning_content", "");
                    }
                    if (!tool_calls.empty()) msg.set("tool_calls", std::move(tool_calls));
                    messages.push_back(std::move(msg));
                }
            } else {
                if (!user_parts.empty()) {
                    bool all_text = true;
                    for (const auto& up : user_parts) {
                        if (up.find("type")->as_string_view() != "text") {
                            all_text = false;
                            break;
                        }
                    }
                    if (all_text) {
                        std::string joined;
                        for (const auto& up : user_parts) {
                            if (!joined.empty()) joined.push_back('\n');
                            joined += up.find("text")->as_string_view();
                        }
                        messages.push_back(JsonValue::object({{"role", "user"}, {"content", std::move(joined)}}));
                    } else {
                        messages.push_back(JsonValue::object({{"role", "user"}, {"content", std::move(user_parts)}}));
                    }
                }
            }
            for (auto& tr : tool_results) {
                messages.push_back(std::move(tr));
            }
        }
    }

    sanitize_openai_messages(messages);
    if (messages.empty()) {
        messages.push_back(JsonValue::object({{"role", "user"}, {"content", "Hello"}}));
    }
    out.set("messages", std::move(messages));

    // 4. Sampling & reasoning effort
    if (const auto* gc = gemini_req.find("generationConfig"); gc && gc->is_object()) {
        if (const auto* temp = gc->find("temperature"); temp && temp->is_number()) {
            out.set("temperature", temp->as_double());
        }
        if (const auto* tp = gc->find("topP"); tp && tp->is_number()) {
            out.set("top_p", tp->as_double());
        }
        if (const auto* stop = gc->find("stopSequences"); stop && stop->is_array() && !stop->empty()) {
            out.set("stop", *stop);
        }
    }

    if (is_deepseek) {
        if (thinking_enabled) {
            out.set("thinking", JsonValue::object({{"type", "enabled"}}));
            out.set("reasoning_effort", map_deepseek_effort(eff_raw));
        } else {
            out.set("thinking", JsonValue::object({{"type", "disabled"}}));
        }
    } else if (is_koi_or_ref) {
        if (thinking_enabled) {
            out.set("reasoning_effort", map_refuseless_effort(eff_raw, opts.model.thinking.efforts));
        } else if (opts.model.reasoning && refuseless_model_supports_off(opts.model)) {
            out.set("reasoning_effort", "off");
        }
    } else if (opts.model.reasoning) {
        std::string eff = eff_raw;
        if (!eff.empty() && eff != "off" && eff != "none") {
            if (eff == "minimal") eff = "low";
            else if ((eff == "xhigh" || eff == "max" || eff == "ultra") &&
                     !list_contains_effort(opts.model.thinking.efforts, eff)) {
                eff = list_contains_effort(opts.model.thinking.efforts, "max") ? "max" : "high";
            }
            out.set("reasoning_effort", eff);
        }
    }

    return out;
}

std::expected<std::pair<JsonValue, UsageSnapshot>, std::string> openai_chat_unary_to_gemini(
    const JsonValue& openai_resp, std::string_view model_label) {
    if (!openai_resp.is_object()) return std::unexpected("invalid OpenAI response JSON");
    if (const auto* err = openai_resp.find("error"); err && err->is_object()) {
        std::string msg = err->find("message") ? err->find("message")->as_string() : "upstream OpenAI error";
        return std::unexpected(msg);
    }

    UsageSnapshot usage;
    if (const auto* id = openai_resp.find("id"); id && id->is_string()) usage.response_id = id->as_string();
    if (const auto* u = openai_resp.find("usage"); u && u->is_object()) {
        usage.input_tokens = static_cast<int>(u->find("prompt_tokens") ? u->find("prompt_tokens")->as_int() : 0);
        usage.output_tokens = static_cast<int>(u->find("completion_tokens") ? u->find("completion_tokens")->as_int() : 0);
        if (const auto* det = u->find("prompt_tokens_details"); det && det->is_object()) {
            usage.cache_read_tokens = static_cast<int>(det->find("cached_tokens") ? det->find("cached_tokens")->as_int() : 0);
        }
        if (usage.cache_read_tokens == 0 && u->find("prompt_cache_hit_tokens")) {
            usage.cache_read_tokens = static_cast<int>(u->find("prompt_cache_hit_tokens")->as_int());
        }
        if (const auto* cdet = u->find("completion_tokens_details"); cdet && cdet->is_object()) {
            if (const auto* rt = cdet->find("reasoning_tokens"); rt && rt->is_number()) {
                usage.thought_tokens = static_cast<int>(rt->as_int());
            }
        }
    }

    JsonArray parts;
    std::string finish_reason = "stop";
    if (const auto* choices = openai_resp.find("choices"); choices && choices->is_array() && !choices->empty()) {
        const auto& c0 = choices->as_array()[0];
        if (const auto* fr = c0.find("finish_reason"); fr && fr->is_string()) finish_reason = fr->as_string();
        if (const auto* msg = c0.find("message"); msg && msg->is_object()) {
            std::string reasoning;
            if (const auto* rc = msg->find("reasoning_content"); rc && rc->is_string()) reasoning = rc->as_string();
            else if (const auto* r = msg->find("reasoning"); r && r->is_string()) reasoning = r->as_string();
            if (!reasoning.empty()) {
                parts.push_back(JsonValue::object({{"text", std::move(reasoning)}, {"thought", true}}));
            }
            if (const auto* content = msg->find("content"); content && content->is_string() && !content->as_string_view().empty()) {
                parts.push_back(JsonValue::object({{"text", content->as_string()}}));
            }
            if (const auto* tcs = msg->find("tool_calls"); tcs && tcs->is_array()) {
                int seq = 0;
                for (const auto& tc : tcs->as_array()) {
                    ++seq;
                    const auto* fn = tc.find("function");
                    if (!fn || !fn->is_object()) continue;
                    std::string name = fn->find("name") ? fn->find("name")->as_string() : "";
                    std::string cid = tc.find("id") ? trim_ascii(tc.find("id")->as_string_view()) : "";
                    if (cid.empty()) cid = deterministic_tool_id(0, seq, seq, name);
                    JsonValue args = fn->find("arguments") && fn->find("arguments")->is_string()
                                         ? decode_tool_args_object(fn->find("arguments")->as_string_view())
                                         : JsonValue::object();
                    parts.push_back(JsonValue::object({
                        {"thoughtSignature", std::string(kPlaceholderThoughtSignature)},
                        {"functionCall", JsonValue::object({
                            {"id", std::move(cid)},
                            {"name", std::move(name)},
                            {"args", std::move(args)},
                        })},
                    }));
                }
            }
        }
    }
    usage.stop_reason = finish_reason;

    JsonValue out = JsonValue::object({
        {"modelVersion", std::string(model_label)},
        {"candidates", JsonValue::array({
            JsonValue::object({
                {"index", 0},
                {"finishReason", map_finish_reason_to_gemini(finish_reason)},
                {"content", JsonValue::object({
                    {"role", "model"},
                    {"parts", std::move(parts)},
                })},
            }),
        })},
        {"usageMetadata", make_gemini_usage(usage)},
    });
    if (!usage.response_id.empty()) out.set("responseId", usage.response_id);
    return std::pair{std::move(out), std::move(usage)};
}

OpenAIChatStreamTranslator::OpenAIChatStreamTranslator(std::string model_label)
    : model_label_(std::move(model_label)) {}

void OpenAIChatStreamTranslator::flush_tools(const std::function<void(const JsonValue&)>& emit_chunk) {
    for (auto& [idx, tool] : pending_tools_) {
        if (tool.name.empty()) continue;
        std::string cid = tool.id.empty() ? deterministic_tool_id(0, idx, idx + 1, tool.name) : tool.id;
        emit_chunk(make_tool_call_chunk(
            model_label_, usage_.response_id, cid, tool.name, decode_tool_args_object(tool.arguments)));
    }
    pending_tools_.clear();
}

void OpenAIChatStreamTranslator::emit_stop(const std::function<void(const JsonValue&)>& emit_chunk) {
    if (emitted_stop_) return;
    flush_tools(emit_chunk);
    emitted_stop_ = true;
    emit_chunk(make_stop_chunk(model_label_, usage_));
}

std::expected<void, std::string> OpenAIChatStreamTranslator::on_sse_event(
    const SseEvent& ev, const std::function<void(const JsonValue&)>& emit_chunk) {
    std::string payload = trim_ascii(ev.data);
    if (payload.empty()) return {};
    if (payload == "[DONE]") {
        emit_stop(emit_chunk);
        return {};
    }
    auto parsed = parse_json(payload);
    if (!parsed || !parsed->is_object()) return {};

    if (const auto* err = parsed->find("error"); err && err->is_object()) {
        std::string msg = err->find("message") ? err->find("message")->as_string() : "upstream stream error";
        return std::unexpected(msg);
    }
    saw_any_event_ = true;

    if (const auto* id = parsed->find("id"); id && id->is_string() && usage_.response_id.empty()) {
        usage_.response_id = id->as_string();
    }
    if (const auto* u = parsed->find("usage"); u && u->is_object()) {
        usage_.input_tokens = static_cast<int>(u->find("prompt_tokens") ? u->find("prompt_tokens")->as_int() : usage_.input_tokens);
        usage_.output_tokens = static_cast<int>(u->find("completion_tokens") ? u->find("completion_tokens")->as_int() : usage_.output_tokens);
        if (const auto* det = u->find("prompt_tokens_details"); det && det->is_object()) {
            usage_.cache_read_tokens = static_cast<int>(det->find("cached_tokens") ? det->find("cached_tokens")->as_int() : 0);
        }
        if (usage_.cache_read_tokens == 0 && u->find("prompt_cache_hit_tokens")) {
            usage_.cache_read_tokens = static_cast<int>(u->find("prompt_cache_hit_tokens")->as_int());
        }
        if (const auto* cdet = u->find("completion_tokens_details"); cdet && cdet->is_object()) {
            if (const auto* rt = cdet->find("reasoning_tokens"); rt && rt->is_number()) {
                usage_.thought_tokens = static_cast<int>(rt->as_int());
            }
        }
    }

    if (const auto* choices = parsed->find("choices"); choices && choices->is_array() && !choices->empty()) {
        const auto& c0 = choices->as_array()[0];
        if (const auto* delta = c0.find("delta"); delta && delta->is_object()) {
            std::string reasoning;
            if (const auto* rc = delta->find("reasoning_content"); rc && rc->is_string()) reasoning = rc->as_string();
            else if (const auto* r = delta->find("reasoning"); r && r->is_string()) reasoning = r->as_string();
            if (!reasoning.empty()) {
                emit_chunk(make_text_chunk(model_label_, usage_.response_id, reasoning, true));
            }
            if (const auto* content = delta->find("content"); content && content->is_string() && !content->as_string_view().empty()) {
                emit_chunk(make_text_chunk(model_label_, usage_.response_id, content->as_string_view(), false));
            }
            if (const auto* tcs = delta->find("tool_calls"); tcs && tcs->is_array()) {
                for (const auto& tc : tcs->as_array()) {
                    int idx = static_cast<int>(tc.find("index") ? tc.find("index")->as_int(0) : 0);
                    auto& slot = pending_tools_[idx];
                    slot.index = idx;
                    if (const auto* id = tc.find("id"); id && id->is_string() && !id->as_string_view().empty()) {
                        slot.id = id->as_string();
                    }
                    if (const auto* fn = tc.find("function"); fn && fn->is_object()) {
                        if (const auto* n = fn->find("name"); n && n->is_string() && !n->as_string_view().empty()) {
                            slot.name += n->as_string_view();
                        }
                        if (const auto* a = fn->find("arguments"); a && a->is_string()) {
                            slot.arguments += a->as_string_view();
                        }
                    }
                }
            }
        }
        if (const auto* fr = c0.find("finish_reason"); fr && fr->is_string() && !fr->as_string_view().empty()) {
            usage_.stop_reason = fr->as_string();
        }
    }
    return {};
}

void OpenAIChatStreamTranslator::finish(const std::function<void(const JsonValue&)>& emit_chunk) {
    if (saw_any_event_ && !emitted_stop_) {
        emit_stop(emit_chunk);
    }
}

// --- OpenAI Responses API (/v1/responses) ---

std::expected<JsonValue, std::string> gemini_to_openai_responses(
    const JsonValue& gemini_req, const TranslateOptions& opts) {
    if (!gemini_req.is_object()) return std::unexpected("empty gemini request");

    JsonValue out = JsonValue::object();
    out.set("model", opts.model.id);
    out.set("stream", opts.stream);
    out.set("store", false);
    out.set("max_output_tokens", resolve_max_output_tokens(gemini_req, opts));

    std::string instructions;
    if (const auto* sys = effective_system(gemini_req)) {
        if (const auto* parts = sys->find("parts"); parts && parts->is_array()) {
            for (const auto& p : parts->as_array()) {
                if (const auto* t = p.find("text"); t && t->is_string() && !trim_ascii(t->as_string_view()).empty()) {
                    if (!instructions.empty()) instructions += "\n\n";
                    instructions += t->as_string_view();
                }
            }
        }
    }
    if (!trim_ascii(opts.model.system_prompt).empty()) {
        if (!instructions.empty()) instructions += "\n\n";
        instructions += trim_ascii(opts.model.system_prompt);
    }
    if (!instructions.empty()) {
        out.set("instructions", std::move(instructions));
    }

    if (opts.model.supports_tools) {
        JsonArray tools;
        if (const auto* gtools = gemini_req.find("tools"); gtools && gtools->is_array()) {
            for (const auto& tg : gtools->as_array()) {
                const auto* decls = tg.find("functionDeclarations");
                if (!decls || !decls->is_array()) continue;
                for (const auto& fn : decls->as_array()) {
                    std::string name = fn.find("name") ? trim_ascii(fn.find("name")->as_string_view()) : "";
                    if (name.empty()) continue;
                    const JsonValue* raw_params = fn.find("parametersJsonSchema");
                    if (!raw_params || !raw_params->is_object() || raw_params->empty()) raw_params = fn.find("parameters");
                    JsonValue schema = (raw_params && raw_params->is_object())
                                           ? normalize_json_schema(*raw_params)
                                           : JsonValue::object({{"type", "object"}, {"properties", JsonValue::object()}});
                    if (!schema.contains("type")) schema.set("type", "object");
                    JsonValue tool_obj = JsonValue::object({
                        {"type", "function"},
                        {"name", std::move(name)},
                        {"parameters", std::move(schema)},
                    });
                    if (const auto* desc = fn.find("description"); desc && desc->is_string() && !desc->as_string_view().empty()) {
                        tool_obj.set("description", desc->as_string());
                    }
                    tools.push_back(std::move(tool_obj));
                }
            }
        }
        if (!tools.empty()) out.set("tools", std::move(tools));
    }

    JsonArray input;
    std::map<std::string, std::vector<std::string>> pending_ids_by_name;
    int call_seq = 0;

    if (const auto* contents = gemini_req.find("contents"); contents && contents->is_array()) {
        const auto& arr = contents->as_array();
        for (int msg_idx = 0; msg_idx < static_cast<int>(arr.size()); ++msg_idx) {
            const auto& turn = arr[static_cast<std::size_t>(msg_idx)];
            std::string raw_role = turn.find("role") ? to_lower_ascii(trim_ascii(turn.find("role")->as_string_view())) : "user";
            std::string role = (raw_role == "model" || raw_role == "assistant") ? "assistant" : "user";
            const auto* parts = turn.find("parts");
            if (!parts || !parts->is_array()) continue;

            JsonArray msg_content;
            for (int part_idx = 0; part_idx < static_cast<int>(parts->size()); ++part_idx) {
                const auto& p = parts->as_array()[static_cast<std::size_t>(part_idx)];
                if (p.find("thought") && p.find("thought")->as_bool()) continue;

                if (const auto* fc = p.find("functionCall"); fc && fc->is_object()) {
                    if (!msg_content.empty()) {
                        input.push_back(JsonValue::object({{"type", "message"}, {"role", role}, {"content", std::move(msg_content)}}));
                        msg_content.clear();
                    }
                    ++call_seq;
                    std::string name = fc->find("name") ? fc->find("name")->as_string() : "";
                    std::string cid = fc->find("id") ? trim_ascii(fc->find("id")->as_string_view()) : "";
                    if (cid.empty()) cid = deterministic_tool_id(msg_idx, part_idx, call_seq, name);
                    pending_ids_by_name[name].push_back(cid);
                    input.push_back(JsonValue::object({
                        {"type", "function_call"},
                        {"call_id", std::move(cid)},
                        {"name", std::move(name)},
                        {"arguments", fc->find("args") ? fc->find("args")->dump() : "{}"},
                    }));
                    continue;
                }

                if (const auto* fr = p.find("functionResponse"); fr && fr->is_object()) {
                    if (!msg_content.empty()) {
                        input.push_back(JsonValue::object({{"type", "message"}, {"role", role}, {"content", std::move(msg_content)}}));
                        msg_content.clear();
                    }
                    std::string name = fr->find("name") ? fr->find("name")->as_string() : "";
                    std::string cid = fr->find("id") ? trim_ascii(fr->find("id")->as_string_view()) : "";
                    if (cid.empty()) {
                        auto& q = pending_ids_by_name[name];
                        if (!q.empty()) {
                            cid = q.front();
                            q.erase(q.begin());
                        } else {
                            ++call_seq;
                            cid = deterministic_tool_id(msg_idx, part_idx, call_seq, name);
                        }
                    }
                    input.push_back(JsonValue::object({
                        {"type", "function_call_output"},
                        {"call_id", std::move(cid)},
                        {"output", fr->find("response") ? serialize_tool_response(*fr->find("response")) : "{}"},
                    }));
                    continue;
                }

                if (const auto* idata = p.find("inlineData"); idata && idata->is_object()) {
                    std::string mime = idata->find("mimeType") ? trim_ascii(idata->find("mimeType")->as_string_view()) : "";
                    std::string b64 = idata->find("data") ? idata->find("data")->as_string() : "";
                    if (to_lower_ascii(mime).starts_with("image/") && opts.model.supports_images && role == "user") {
                        msg_content.push_back(JsonValue::object({
                            {"type", "input_image"},
                            {"image_url", "data:" + mime + ";base64," + b64},
                        }));
                    }
                    continue;
                }

                if (const auto* t = p.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                    msg_content.push_back(JsonValue::object({
                        {"type", role == "assistant" ? "output_text" : "input_text"},
                        {"text", t->as_string()},
                    }));
                }
            }
            if (!msg_content.empty()) {
                input.push_back(JsonValue::object({{"type", "message"}, {"role", role}, {"content", std::move(msg_content)}}));
            }
        }
    }

    if (input.empty()) {
        input.push_back(JsonValue::object({
            {"type", "message"},
            {"role", "user"},
            {"content", JsonValue::array({JsonValue::object({{"type", "input_text"}, {"text", "Hello"}})})},
        }));
    }
    out.set("input", std::move(input));

    if (opts.provider.is_deepseek()) {
        std::string eff = resolve_effective_effort(gemini_req, opts);
        bool on = opts.model.reasoning && !iequals_ascii(opts.model.thinking.mode, "off") &&
                  eff != "off" && eff != "none";
        if (!on) {
            out.set("reasoning", JsonValue::object({{"effort", "none"}}));
        } else {
            std::string mapped = map_deepseek_effort(eff);
            out.set("reasoning", JsonValue::object({{"effort", mapped}}));
            out.set("output_config", JsonValue::object({{"effort", mapped}}));
        }
    } else if (opts.provider.is_refuseless() || opts.provider.is_koicompute()) {
        std::string eff = resolve_effective_effort(gemini_req, opts);
        bool on = opts.model.reasoning && !iequals_ascii(opts.model.thinking.mode, "off") &&
                  eff != "off" && eff != "none";
        if (!on) {
            if (opts.model.reasoning && refuseless_model_supports_off(opts.model)) {
                out.set("reasoning", JsonValue::object({{"effort", "off"}}));
            }
        } else {
            out.set("reasoning", JsonValue::object({{"effort", map_refuseless_effort(eff, opts.model.thinking.efforts)}}));
        }
    } else if (opts.model.reasoning) {
        std::string eff = resolve_effective_effort(gemini_req, opts);
        if (!eff.empty()) {
            if (eff == "off") eff = "none";
            else if (eff == "minimal") eff = "low";
            else if ((eff == "max" || eff == "ultra") &&
                     !list_contains_effort(opts.model.thinking.efforts, eff)) {
                eff = list_contains_effort(opts.model.thinking.efforts, "max") ? "max" : "high";
            }
            out.set("reasoning", JsonValue::object({{"effort", eff}}));
        }
    }

    return out;
}

std::expected<std::pair<JsonValue, UsageSnapshot>, std::string> openai_responses_unary_to_gemini(
    const JsonValue& resp, std::string_view model_label) {
    if (!resp.is_object()) return std::unexpected("invalid OpenAI Responses payload");
    if (const auto* err = resp.find("error"); err && err->is_object()) {
        return std::unexpected(err->find("message") ? err->find("message")->as_string() : "upstream Responses error");
    }

    UsageSnapshot usage;
    if (const auto* id = resp.find("id"); id && id->is_string()) usage.response_id = id->as_string();
    if (const auto* u = resp.find("usage"); u && u->is_object()) {
        usage.input_tokens = static_cast<int>(u->find("input_tokens") ? u->find("input_tokens")->as_int() : 0);
        usage.output_tokens = static_cast<int>(u->find("output_tokens") ? u->find("output_tokens")->as_int() : 0);
        if (const auto* det = u->find("input_tokens_details"); det && det->is_object()) {
            usage.cache_read_tokens = static_cast<int>(det->find("cached_tokens") ? det->find("cached_tokens")->as_int() : 0);
        }
    }

    JsonArray parts;
    if (const auto* output = resp.find("output"); output && output->is_array()) {
        int seq = 0;
        for (const auto& item : output->as_array()) {
            std::string type = item.find("type") ? item.find("type")->as_string() : "";
            if (type == "reasoning") {
                if (const auto* summ = item.find("summary"); summ && summ->is_array()) {
                    for (const auto& s : summ->as_array()) {
                        if (const auto* t = s.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                            parts.push_back(JsonValue::object({{"text", t->as_string()}, {"thought", true}}));
                        }
                    }
                }
            } else if (type == "message") {
                if (const auto* content = item.find("content"); content && content->is_array()) {
                    for (const auto& c : content->as_array()) {
                        if (const auto* t = c.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                            parts.push_back(JsonValue::object({{"text", t->as_string()}}));
                        }
                    }
                }
            } else if (type == "function_call") {
                ++seq;
                std::string name = item.find("name") ? item.find("name")->as_string() : "";
                std::string cid = item.find("call_id") ? item.find("call_id")->as_string() : "";
                if (cid.empty()) cid = deterministic_tool_id(0, seq, seq, name);
                JsonValue args = item.find("arguments") && item.find("arguments")->is_string()
                                     ? decode_tool_args_object(item.find("arguments")->as_string_view())
                                     : JsonValue::object();
                parts.push_back(JsonValue::object({
                    {"thoughtSignature", std::string(kPlaceholderThoughtSignature)},
                    {"functionCall", JsonValue::object({
                        {"id", std::move(cid)},
                        {"name", std::move(name)},
                        {"args", std::move(args)},
                    })},
                }));
            }
        }
    }

    usage.stop_reason = (resp.find("status") && resp.find("status")->as_string_view() == "incomplete") ? "length" : "stop";
    JsonValue out = JsonValue::object({
        {"modelVersion", std::string(model_label)},
        {"candidates", JsonValue::array({
            JsonValue::object({
                {"index", 0},
                {"finishReason", map_finish_reason_to_gemini(usage.stop_reason)},
                {"content", JsonValue::object({{"role", "model"}, {"parts", std::move(parts)}})},
            }),
        })},
        {"usageMetadata", make_gemini_usage(usage)},
    });
    if (!usage.response_id.empty()) out.set("responseId", usage.response_id);
    return std::pair{std::move(out), std::move(usage)};
}

OpenAIResponsesStreamTranslator::OpenAIResponsesStreamTranslator(std::string model_label)
    : model_label_(std::move(model_label)) {}

std::expected<void, std::string> OpenAIResponsesStreamTranslator::on_sse_event(
    const SseEvent& ev, const std::function<void(const JsonValue&)>& emit_chunk) {
    std::string payload = trim_ascii(ev.data);
    if (payload.empty() || payload == "[DONE]") return {};
    auto parsed = parse_json(payload);
    if (!parsed || !parsed->is_object()) return {};

    std::string type = parsed->find("type") ? parsed->find("type")->as_string() : ev.event;
    if (type == "error" || type == "response.failed") {
        if (const auto* err = parsed->find("error"); err && err->is_object() && err->find("message")) {
            return std::unexpected(err->find("message")->as_string());
        }
        return std::unexpected("upstream OpenAI Responses stream error");
    }

    if (type == "response.created") {
        if (const auto* r = parsed->find("response"); r && r->is_object() && r->find("id")) {
            usage_.response_id = r->find("id")->as_string();
        }
    } else if (type == "response.output_text.delta") {
        if (const auto* d = parsed->find("delta"); d && d->is_string() && !d->as_string_view().empty()) {
            emit_chunk(make_text_chunk(model_label_, usage_.response_id, d->as_string_view(), false));
        }
    } else if (type == "response.reasoning_summary_text.delta" || type == "response.reasoning_text.delta") {
        if (const auto* d = parsed->find("delta"); d && d->is_string() && !d->as_string_view().empty()) {
            emit_chunk(make_text_chunk(model_label_, usage_.response_id, d->as_string_view(), true));
        }
    } else if (type == "response.output_item.added") {
        if (const auto* item = parsed->find("item"); item && item->is_object()) {
            if (item->find("type") && item->find("type")->as_string_view() == "function_call") {
                std::string iid = item->find("id") ? item->find("id")->as_string() : "";
                if (!iid.empty()) {
                    calls_by_item_id_[iid] = ActiveCall{
                        .call_id = item->find("call_id") ? item->find("call_id")->as_string() : iid,
                        .name = item->find("name") ? item->find("name")->as_string() : "",
                        .arguments = item->find("arguments") ? item->find("arguments")->as_string() : "",
                        .emitted = false,
                    };
                }
            }
        }
    } else if (type == "response.function_call_arguments.delta") {
        std::string iid = parsed->find("item_id") ? parsed->find("item_id")->as_string() : "";
        if (auto it = calls_by_item_id_.find(iid); it != calls_by_item_id_.end()) {
            if (const auto* d = parsed->find("delta"); d && d->is_string()) {
                it->second.arguments += d->as_string_view();
            }
        }
    } else if (type == "response.output_item.done") {
        if (const auto* item = parsed->find("item"); item && item->is_object()) {
            if (item->find("type") && item->find("type")->as_string_view() == "function_call") {
                std::string iid = item->find("id") ? item->find("id")->as_string() : "";
                std::string cid = item->find("call_id") ? item->find("call_id")->as_string() : iid;
                std::string name = item->find("name") ? item->find("name")->as_string() : "";
                std::string args = item->find("arguments") ? item->find("arguments")->as_string() : "";
                if (auto it = calls_by_item_id_.find(iid); it != calls_by_item_id_.end()) {
                    if (args.empty()) args = it->second.arguments;
                    if (name.empty()) name = it->second.name;
                    if (cid.empty()) cid = it->second.call_id;
                    it->second.emitted = true;
                }
                if (!name.empty()) {
                    emit_chunk(make_tool_call_chunk(
                        model_label_, usage_.response_id, cid, name, decode_tool_args_object(args)));
                }
            }
        }
    } else if (type == "response.completed" || type == "response.incomplete") {
        if (const auto* r = parsed->find("response"); r && r->is_object()) {
            if (const auto* u = r->find("usage"); u && u->is_object()) {
                usage_.input_tokens = static_cast<int>(u->find("input_tokens") ? u->find("input_tokens")->as_int() : 0);
                usage_.output_tokens = static_cast<int>(u->find("output_tokens") ? u->find("output_tokens")->as_int() : 0);
                if (const auto* det = u->find("input_tokens_details"); det && det->is_object()) {
                    usage_.cache_read_tokens = static_cast<int>(det->find("cached_tokens") ? det->find("cached_tokens")->as_int() : 0);
                }
            }
        }
        usage_.stop_reason = (type == "response.incomplete") ? "length" : "stop";
        emitted_stop_ = true;
        emit_chunk(make_stop_chunk(model_label_, usage_));
    }
    return {};
}

void OpenAIResponsesStreamTranslator::finish(const std::function<void(const JsonValue&)>& emit_chunk) {
    for (auto& [id, call] : calls_by_item_id_) {
        if (!call.emitted && !call.name.empty()) {
            call.emitted = true;
            emit_chunk(make_tool_call_chunk(
                model_label_, usage_.response_id, call.call_id, call.name, decode_tool_args_object(call.arguments)));
        }
    }
    if (!emitted_stop_) {
        emitted_stop_ = true;
        emit_chunk(make_stop_chunk(model_label_, usage_));
    }
}

}  // namespace agycm
