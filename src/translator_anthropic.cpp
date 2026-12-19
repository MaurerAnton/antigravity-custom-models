// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/translator.hpp"

#include "agycm/crypto_tls.hpp"
#include "agycm/http_types.hpp"

#include <algorithm>
#include <format>
#include <set>

namespace agycm {

namespace {

const JsonValue* effective_system(const JsonValue& req) {
    if (const auto* s = req.find("systemInstruction"); s && s->is_object()) return s;
    if (const auto* s = req.find("system_instruction"); s && s->is_object()) return s;
    return nullptr;
}

bool is_thinking_block(const JsonValue& b) {
    std::string_view t = b.find("type") ? b.find("type")->as_string_view() : "";
    return t == "thinking" || t == "redacted_thinking";
}

JsonArray merge_assistant_blocks(JsonArray existing, JsonArray incoming) {
    JsonArray thinking;
    JsonArray rest;
    for (auto& b : existing) {
        if (is_thinking_block(b)) thinking.push_back(std::move(b));
        else rest.push_back(std::move(b));
    }
    for (auto& b : incoming) {
        if (is_thinking_block(b)) thinking.push_back(std::move(b));
        else rest.push_back(std::move(b));
    }
    for (auto& b : rest) thinking.push_back(std::move(b));
    return thinking;
}

JsonValue build_anthropic_tool_result_content(const JsonValue& fr, bool supports_images) {
    const auto* nested = fr.find("parts");
    if (!nested || !nested->is_array() || nested->empty()) {
        return JsonValue(fr.find("response") ? serialize_tool_response(*fr.find("response")) : "{}");
    }
    JsonArray blocks;
    if (const auto* r = fr.find("response"); r && r->is_object() && !r->empty()) {
        blocks.push_back(JsonValue::object({{"type", "text"}, {"text", serialize_tool_response(*r)}}));
    }
    for (const auto& np : nested->as_array()) {
        if (!np.is_object()) continue;
        if (np.find("thought") && np.find("thought")->as_bool()) continue;
        if (const auto* idata = np.find("inlineData"); idata && idata->is_object()) {
            std::string mime = idata->find("mimeType") ? trim_ascii(idata->find("mimeType")->as_string_view()) : "";
            std::string data = idata->find("data") ? idata->find("data")->as_string() : "";
            if (to_lower_ascii(mime).starts_with("image/") && supports_images) {
                blocks.push_back(JsonValue::object({
                    {"type", "image"},
                    {"source", JsonValue::object({{"type", "base64"}, {"media_type", mime}, {"data", data}})},
                }));
            } else {
                blocks.push_back(JsonValue::object({
                    {"type", "text"},
                    {"text", std::format("[Attached inline media ({}) not supported]", mime)},
                }));
            }
        } else if (const auto* t = np.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
            blocks.push_back(JsonValue::object({{"type", "text"}, {"text", t->as_string()}}));
        }
    }
    if (blocks.empty()) {
        return JsonValue(fr.find("response") ? serialize_tool_response(*fr.find("response")) : "{}");
    }
    return JsonValue(std::move(blocks));
}

void sanitize_anthropic_tool_pairs(JsonArray& messages) {
    // 1. Collect all tool_use IDs emitted by assistant messages and tool_result IDs emitted by user messages.
    std::set<std::string> emitted_uses;
    std::set<std::string> emitted_results;
    for (const auto& msg : messages) {
        std::string role = msg.find("role") ? msg.find("role")->as_string() : "";
        const auto* content = msg.find("content");
        if (!content || !content->is_array()) continue;
        for (const auto& blk : content->as_array()) {
            std::string_view t = blk.find("type") ? blk.find("type")->as_string_view() : "";
            if (role == "assistant" && t == "tool_use") {
                if (const auto* id = blk.find("id"); id && id->is_string()) emitted_uses.insert(id->as_string());
            } else if (role == "user" && t == "tool_result") {
                if (const auto* id = blk.find("tool_use_id"); id && id->is_string()) emitted_results.insert(id->as_string());
            }
        }
    }

    // 2. Strip orphaned tool_results lacking a matching tool_use, and backfill missing tool_results right after assistant tool_use turns.
    JsonArray out;
    for (std::size_t i = 0; i < messages.size(); ++i) {
        auto& msg = messages[i];
        std::string role = msg.find("role") ? msg.find("role")->as_string() : "";
        auto* content = msg.find("content");
        if (!content || !content->is_array()) continue;

        JsonArray kept;
        std::vector<std::string> turn_tool_uses;
        for (auto& blk : *content->as_array_ptr()) {
            std::string_view t = blk.find("type") ? blk.find("type")->as_string_view() : "";
            if (role == "user" && t == "tool_result") {
                std::string tid = blk.find("tool_use_id") ? blk.find("tool_use_id")->as_string() : "";
                if (!emitted_uses.contains(tid)) continue;
            }
            if (role == "assistant" && t == "tool_use") {
                if (const auto* id = blk.find("id"); id && id->is_string()) turn_tool_uses.push_back(id->as_string());
            }
            kept.push_back(std::move(blk));
        }
        if (kept.empty()) continue;

        msg.set("content", std::move(kept));
        out.push_back(std::move(msg));

        if (role == "assistant" && !turn_tool_uses.empty()) {
            // Check which tool_uses are missing from the immediately following user message
            std::set<std::string> next_results;
            if (i + 1 < messages.size() && messages[i + 1].find("role")->as_string_view() == "user") {
                if (const auto* nc = messages[i + 1].find("content"); nc && nc->is_array()) {
                    for (const auto& nb : nc->as_array()) {
                        if (nb.find("type") && nb.find("type")->as_string_view() == "tool_result" && nb.find("tool_use_id")) {
                            next_results.insert(nb.find("tool_use_id")->as_string());
                        }
                    }
                }
            }
            JsonArray synthetic_results;
            for (const auto& uid : turn_tool_uses) {
                if (!next_results.contains(uid)) {
                    synthetic_results.push_back(JsonValue::object({
                        {"type", "tool_result"},
                        {"tool_use_id", uid},
                        {"content", "{\"status\":\"omitted_by_compaction\"}"},
                    }));
                }
            }
            if (!synthetic_results.empty()) {
                if (i + 1 < messages.size() && messages[i + 1].find("role")->as_string_view() == "user") {
                    auto& next_arr = messages[i + 1]["content"].mutable_array();
                    next_arr.insert(next_arr.begin(), synthetic_results.begin(), synthetic_results.end());
                } else {
                    out.push_back(JsonValue::object({{"role", "user"}, {"content", std::move(synthetic_results)}}));
                }
            }
        }
    }
    messages = std::move(out);
}

void attach_tail_cache_breakpoints(JsonArray& messages) {
    int placed = 0;
    for (int i = static_cast<int>(messages.size()) - 1; i >= 0 && placed < 2; --i) {
        auto& m = messages[static_cast<std::size_t>(i)];
        if (m.find("role")->as_string_view() != "user") continue;
        auto* content = m.find("content");
        if (!content || !content->is_array() || content->empty()) continue;
        content->mutable_array().back().set("cache_control", JsonValue::object({{"type", "ephemeral"}}));
        ++placed;
    }
}

int effort_to_budget(std::string_view effort) {
    std::string e = to_lower_ascii(trim_ascii(effort));
    if (e == "minimal") return 1024;
    if (e == "low") return 2048;
    if (e == "medium") return 8192;
    if (e == "high") return 16384;
    if (e == "xhigh" || e == "max") return 32768;
    if (e == "ultra") return 49152;
    return 8192;
}

std::string clamp_anthropic_effort(std::string_view desired, const std::vector<std::string>& supported) {
    std::string d = to_lower_ascii(trim_ascii(desired));
    if (supported.empty()) {
        if (d == "minimal") return "low";
        if (d == "xhigh" || d == "ultra") return "max";
        return d.empty() ? "high" : d;
    }
    for (const auto& s : supported) {
        if (iequals_ascii(s, d)) return s;
    }
    auto rank = [](std::string_view s) {
        if (iequals_ascii(s, "none") || iequals_ascii(s, "off")) return 0;
        if (iequals_ascii(s, "minimal")) return 1;
        if (iequals_ascii(s, "low")) return 2;
        if (iequals_ascii(s, "medium")) return 3;
        if (iequals_ascii(s, "high")) return 4;
        if (iequals_ascii(s, "xhigh")) return 5;
        if (iequals_ascii(s, "max")) return 6;
        if (iequals_ascii(s, "ultra")) return 7;
        return 4;
    };
    int want = rank(d);
    std::string best = supported.front();
    int best_dist = 999;
    for (const auto& s : supported) {
        int dist = std::abs(rank(s) - want);
        if (dist < best_dist) {
            best_dist = dist;
            best = s;
        }
    }
    return best;
}

JsonValue decode_args_json(std::string_view raw) {
    std::string t = trim_ascii(raw);
    if (t.empty()) return JsonValue::object();
    auto p = parse_json(t);
    if (p && p->is_object()) return std::move(*p);
    return JsonValue::object();
}

JsonValue make_anth_text_chunk(std::string_view model_label, std::string_view resp_id, std::string_view text, bool thought) {
    JsonValue part = JsonValue::object({{"text", std::string(text)}});
    if (thought) part.set("thought", true);
    JsonValue chunk = JsonValue::object({
        {"modelVersion", std::string(model_label)},
        {"candidates", JsonValue::array({
            JsonValue::object({
                {"index", 0},
                {"content", JsonValue::object({{"role", "model"}, {"parts", JsonValue::array({std::move(part)})}})},
            }),
        })},
    });
    if (!resp_id.empty()) chunk.set("responseId", std::string(resp_id));
    return chunk;
}

}  // namespace

std::expected<JsonValue, std::string> gemini_to_anthropic(
    const JsonValue& gemini_req, const TranslateOptions& opts) {
    if (!gemini_req.is_object()) return std::unexpected("empty gemini request");

    int max_tokens = resolve_max_output_tokens(gemini_req, opts);
    bool use_cache = opts.prompt_cache && !opts.skip_cache;

    JsonValue out = JsonValue::object({
        {"model", opts.model.id},
        {"max_tokens", max_tokens},
        {"stream", opts.stream},
    });

    // 1. System blocks
    JsonArray system_blocks;
    if (const auto* sys = effective_system(gemini_req)) {
        std::string joined;
        if (const auto* parts = sys->find("parts"); parts && parts->is_array()) {
            for (const auto& p : parts->as_array()) {
                if (const auto* t = p.find("text"); t && t->is_string() && !trim_ascii(t->as_string_view()).empty()) {
                    if (!joined.empty()) joined += "\n\n";
                    joined += t->as_string_view();
                }
            }
        }
        if (!joined.empty()) {
            system_blocks.push_back(JsonValue::object({{"type", "text"}, {"text", std::move(joined)}}));
        }
    }
    if (!trim_ascii(opts.model.system_prompt).empty()) {
        system_blocks.push_back(JsonValue::object({{"type", "text"}, {"text", trim_ascii(opts.model.system_prompt)}}));
    }
    if (!system_blocks.empty()) {
        if (use_cache) {
            system_blocks.back().set("cache_control", JsonValue::object({{"type", "ephemeral"}}));
        }
        out.set("system", std::move(system_blocks));
    }

    // 2. Tools & tool_choice
    bool tool_choice_none = false;
    JsonValue desired_tc;
    if (const auto* tc = gemini_req.find("toolConfig"); tc && tc->is_object()) {
        if (const auto* fcc = tc->find("functionCallingConfig"); fcc && fcc->is_object()) {
            std::string mode;
            if (const auto* mv = fcc->find("mode"); mv) {
                if (mv->is_number()) {
                    switch (mv->as_int(0)) {
                        case 1: case 4: mode = "auto"; break;
                        case 2: mode = "any"; break;
                        case 3: mode = "none"; break;
                        default: break;
                    }
                } else if (mv->is_string()) {
                    mode = to_lower_ascii(trim_ascii(mv->as_string_view()));
                    if (mode.starts_with("mode_")) mode.erase(0, 5);
                    if (mode == "validated") mode = "auto";
                }
            }
            if (mode == "none") tool_choice_none = true;
            else if (mode == "any") {
                const auto* allowed = fcc->find("allowedFunctionNames");
                if (allowed && allowed->is_array() && allowed->size() == 1) {
                    desired_tc = JsonValue::object({{"type", "tool"}, {"name", allowed->as_array()[0].as_string()}});
                } else {
                    desired_tc = JsonValue::object({{"type", "any"}});
                }
            } else if (mode == "auto") {
                desired_tc = JsonValue::object({{"type", "auto"}});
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
                    if (!raw_params || !raw_params->is_object() || raw_params->empty()) raw_params = fn.find("parameters");
                    JsonValue schema = (raw_params && raw_params->is_object())
                                           ? normalize_json_schema(*raw_params)
                                           : JsonValue::object({{"type", "object"}, {"properties", JsonValue::object()}});
                    if (!schema.contains("type") || !iequals_ascii(schema["type"].as_string_view(), "object")) {
                        schema.set("type", "object");
                    }
                    JsonValue tj = JsonValue::object({{"name", std::move(name)}, {"input_schema", std::move(schema)}});
                    if (const auto* desc = fn.find("description"); desc && desc->is_string() && !desc->as_string_view().empty()) {
                        tj.set("description", desc->as_string());
                    }
                    tools.push_back(std::move(tj));
                }
            }
        }
        if (!tools.empty()) {
            if (use_cache) {
                tools.back().set("cache_control", JsonValue::object({{"type", "ephemeral"}}));
            }
            out.set("tools", std::move(tools));
            if (!desired_tc.is_null()) out.set("tool_choice", std::move(desired_tc));
        }
    }

    const bool require_sig =
        opts.provider.is_official_anthropic() || to_lower_ascii(opts.model.id).find("claude") != std::string::npos;

    // 3. Messages
    JsonArray messages;
    auto append_msg = [&](std::string_view role, JsonArray blocks) {
        if (blocks.empty()) return;
        if (!messages.empty() && messages.back().find("role")->as_string_view() == role) {
            auto& prev = messages.back()["content"].mutable_array();
            if (role == "assistant") {
                prev = merge_assistant_blocks(std::move(prev), std::move(blocks));
            } else {
                for (auto& b : blocks) prev.push_back(std::move(b));
            }
            return;
        }
        messages.push_back(JsonValue::object({{"role", std::string(role)}, {"content", std::move(blocks)}}));
    };

    std::map<std::string, std::vector<std::string>> pending_ids;
    int call_seq = 0;

    if (const auto* contents = gemini_req.find("contents"); contents && contents->is_array()) {
        const auto& arr = contents->as_array();
        for (int msg_idx = 0; msg_idx < static_cast<int>(arr.size()); ++msg_idx) {
            const auto& turn = arr[static_cast<std::size_t>(msg_idx)];
            std::string raw_role = turn.find("role") ? to_lower_ascii(trim_ascii(turn.find("role")->as_string_view())) : "user";
            std::string role = (raw_role == "model" || raw_role == "assistant") ? "assistant" : "user";

            JsonArray thinking_blocks;
            JsonArray blocks;
            JsonArray fr_blocks;
            std::string thought_text;

            auto flush_thought = [&]() {
                if (role == "assistant" && !thought_text.empty()) {
                    std::string sig = opts.replay_cache ? opts.replay_cache->lookup_thinking(thought_text) : "";
                    if (!sig.empty() || !require_sig) {
                        JsonValue tb = JsonValue::object({{"type", "thinking"}, {"thinking", thought_text}});
                        if (!sig.empty()) tb.set("signature", std::move(sig));
                        thinking_blocks.push_back(std::move(tb));
                    }
                }
                thought_text.clear();
            };

            const auto* parts = turn.find("parts");
            if (!parts || !parts->is_array()) continue;

            for (int part_idx = 0; part_idx < static_cast<int>(parts->size()); ++part_idx) {
                const auto& p = parts->as_array()[static_cast<std::size_t>(part_idx)];
                if (!p.is_object()) continue;

                if (p.find("thought") && p.find("thought")->as_bool()) {
                    if (role == "assistant") {
                        if (const auto* t = p.find("text"); t && t->is_string()) thought_text += t->as_string_view();
                    }
                    continue;
                }
                flush_thought();

                if (const auto* fc = p.find("functionCall"); fc && fc->is_object()) {
                    ++call_seq;
                    std::string name = fc->find("name") ? fc->find("name")->as_string() : "";
                    std::string cid = fc->find("id") ? trim_ascii(fc->find("id")->as_string_view()) : "";
                    if (cid.empty()) cid = "toolu_" + sha256_hex(std::format("{}:{}:{}:{}", msg_idx, part_idx, call_seq, name)).substr(0, 16);
                    pending_ids[name].push_back(cid);
                    JsonValue input = (fc->find("args") && fc->find("args")->is_object())
                                          ? *fc->find("args")
                                          : JsonValue::object();
                    blocks.push_back(JsonValue::object({
                        {"type", "tool_use"},
                        {"id", std::move(cid)},
                        {"name", std::move(name)},
                        {"input", std::move(input)},
                    }));
                } else if (const auto* fr = p.find("functionResponse"); fr && fr->is_object()) {
                    std::string name = fr->find("name") ? fr->find("name")->as_string() : "";
                    std::string cid = fr->find("id") ? trim_ascii(fr->find("id")->as_string_view()) : "";
                    if (cid.empty()) {
                        auto& q = pending_ids[name];
                        if (!q.empty()) {
                            cid = q.front();
                            q.erase(q.begin());
                        } else {
                            ++call_seq;
                            cid = "toolu_" + sha256_hex(std::format("{}:{}:{}:{}", msg_idx, part_idx, call_seq, name)).substr(0, 16);
                        }
                    }
                    bool is_err = fr->find("response") && fr->find("response")->is_object() &&
                                  fr->find("response")->contains("error");
                    JsonValue tr = JsonValue::object({
                        {"type", "tool_result"},
                        {"tool_use_id", std::move(cid)},
                        {"content", build_anthropic_tool_result_content(*fr, opts.model.supports_images)},
                    });
                    if (is_err) tr.set("is_error", true);
                    fr_blocks.push_back(std::move(tr));
                } else if (const auto* idata = p.find("inlineData"); idata && idata->is_object()) {
                    std::string mime = idata->find("mimeType") ? trim_ascii(idata->find("mimeType")->as_string_view()) : "";
                    std::string data = idata->find("data") ? idata->find("data")->as_string() : "";
                    if (to_lower_ascii(mime).starts_with("image/") && opts.model.supports_images) {
                        blocks.push_back(JsonValue::object({
                            {"type", "image"},
                            {"source", JsonValue::object({{"type", "base64"}, {"media_type", mime}, {"data", data}})},
                        }));
                    } else {
                        blocks.push_back(JsonValue::object({
                            {"type", "text"},
                            {"text", std::format("[Attached inline media ({}) not supported by model]", mime)},
                        }));
                    }
                } else if (const auto* fdata = p.find("fileData"); fdata && fdata->is_object()) {
                    std::string uri = fdata->find("fileUri") ? trim_ascii(fdata->find("fileUri")->as_string_view()) : "";
                    std::string mime = fdata->find("mimeType") ? trim_ascii(fdata->find("mimeType")->as_string_view()) : "";
                    if (uri.empty()) continue;
                    if (to_lower_ascii(mime).starts_with("image/") && opts.model.supports_images) {
                        blocks.push_back(JsonValue::object({
                            {"type", "image"},
                            {"source", JsonValue::object({{"type", "url"}, {"url", uri}})},
                        }));
                    } else {
                        blocks.push_back(JsonValue::object({
                            {"type", "text"},
                            {"text", std::format("[Referenced file: {} ({})]", uri, mime)},
                        }));
                    }
                } else if (const auto* t = p.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                    blocks.push_back(JsonValue::object({{"type", "text"}, {"text", t->as_string()}}));
                }
            }
            flush_thought();
            if (!thinking_blocks.empty()) {
                for (auto& b : blocks) thinking_blocks.push_back(std::move(b));
                blocks = std::move(thinking_blocks);
            }
            append_msg(role, std::move(blocks));
            append_msg("user", std::move(fr_blocks));
        }
    }

    if (messages.empty()) {
        messages.push_back(JsonValue::object({
            {"role", "user"},
            {"content", JsonValue::array({JsonValue::object({{"type", "text"}, {"text", "Hello"}})})},
        }));
    }
    if (messages.front().find("role")->as_string_view() != "user") {
        messages.insert(messages.begin(), JsonValue::object({
            {"role", "user"},
            {"content", JsonValue::array({JsonValue::object({{"type", "text"}, {"text", "Continue."}})})},
        }));
    }

    sanitize_anthropic_tool_pairs(messages);
    if (use_cache) attach_tail_cache_breakpoints(messages);

    // 4. Sampling & Thinking config
    if (const auto* gc = gemini_req.find("generationConfig"); gc && gc->is_object()) {
        if (const auto* temp = gc->find("temperature"); temp && temp->is_number()) {
            out.set("temperature", std::clamp(temp->as_double(), 0.0, 1.0));
        }
        if (const auto* tp = gc->find("topP"); tp && tp->is_number()) out.set("top_p", tp->as_double());
        if (const auto* tk = gc->find("topK"); tk && tk->is_number() && tk->as_int() > 0) out.set("top_k", tk->as_int());
        if (const auto* stop = gc->find("stopSequences"); stop && stop->is_array() && !stop->empty()) {
            out.set("stop_sequences", *stop);
        }
    }

    bool thinking_active = false;
    const bool is_deepseek = opts.provider.is_deepseek();
    const bool is_refuseless = opts.provider.is_refuseless();
    if (is_deepseek) {
        std::string eff = resolve_effective_effort(gemini_req, opts);
        bool on = opts.model.reasoning && !iequals_ascii(opts.model.thinking.mode, "off") &&
                  eff != "off" && eff != "none";
        if (!on) {
            out.set("thinking", JsonValue::object({{"type", "disabled"}}));
        } else {
            // DeepSeek Anthropic API: thinking.type="enabled" (budget_tokens ignored) + output_config.effort in {low,high,max}.
            std::string mapped = (eff == "minimal" || eff == "low") ? "low"
                                 : ((eff == "max" || eff == "ultra") ? "max" : "high");
            out.set("thinking", JsonValue::object({{"type", "enabled"}}));
            out.set("output_config", JsonValue::object({{"effort", mapped}}));
            thinking_active = true;
        }
    } else if (is_refuseless) {
        std::string eff = resolve_effective_effort(gemini_req, opts);
        bool on = opts.model.reasoning && !iequals_ascii(opts.model.thinking.mode, "off") &&
                  eff != "off" && eff != "none";
        if (!on) {
            out.set("thinking", JsonValue::object({{"type", "disabled"}}));
        } else {
            // Per https://docs.refuseless.com/api/messages: output_config.effort wins over thinking.
            std::string mapped = (eff == "minimal" || eff == "low") ? "low"
                                 : ((eff == "xhigh" || eff == "max" || eff == "ultra") ? "max" : "high");
            out.set("output_config", JsonValue::object({{"effort", mapped}}));
            thinking_active = true;
        }
    } else if (opts.model.reasoning && !iequals_ascii(opts.model.thinking.mode, "off")) {
        std::string eff = resolve_effective_effort(gemini_req, opts);
        if (eff == "off" || eff == "none") {
            out.set("thinking", JsonValue::object({{"type", "disabled"}}));
        } else {
            std::string mode = opts.model.thinking.mode.empty() ? "anthropic-adaptive" : opts.model.thinking.mode;
            if (mode == "enabled") {
                if (max_tokens < 1025) {
                    out.set("thinking", JsonValue::object({{"type", "disabled"}}));
                } else {
                    int budget = opts.model.thinking.budget_tokens > 0
                                     ? opts.model.thinking.budget_tokens
                                     : effort_to_budget(eff);
                    if (budget >= max_tokens) budget = std::min(std::max(1024, max_tokens / 2), max_tokens - 1);
                    out.set("thinking", JsonValue::object({{"type", "enabled"}, {"budget_tokens", budget}}));
                    out.erase("temperature");
                    thinking_active = true;
                }
            } else {
                out.set("thinking", JsonValue::object({{"type", "adaptive"}}));
                out.set("output_config", JsonValue::object({{"effort", clamp_anthropic_effort(eff, opts.model.thinking.efforts)}}));
                thinking_active = true;
            }
        }
    }

    // Non-Claude Anthropic-compatible providers (e.g. DeepSeek Anthropic endpoint)
    // require a leading thinking block on assistant turns in thinking mode (for DeepSeek,
    // on EVERY assistant turn when `tools` is present, even turns without tool_use).
    if (!require_sig && thinking_active) {
        const bool require_all_assistant = is_deepseek && out.contains("tools");
        for (auto& m : messages) {
            if (m.find("role")->as_string_view() != "assistant") continue;
            auto& arr = m["content"].mutable_array();
            if (arr.empty() || is_thinking_block(arr.front())) continue;
            bool need_block = require_all_assistant;
            if (!need_block) {
                for (const auto& b : arr) {
                    if (b.find("type") && b.find("type")->as_string_view() == "tool_use") {
                        need_block = true;
                        break;
                    }
                }
            }
            if (need_block) {
                arr.insert(arr.begin(), JsonValue::object({{"type", "thinking"}, {"thinking", "..."}}));
            }
        }
    }

    out.set("messages", std::move(messages));
    return out;
}

std::expected<std::pair<JsonValue, UsageSnapshot>, std::string> anthropic_unary_to_gemini(
    const JsonValue& resp, std::string_view model_label, ReplayCache* cache) {
    if (!resp.is_object()) return std::unexpected("invalid Anthropic response JSON");
    if (const auto* err = resp.find("error"); err && err->is_object()) {
        std::string msg = err->find("message") ? err->find("message")->as_string() : "upstream Anthropic error";
        return std::unexpected(msg);
    }

    UsageSnapshot usage;
    if (const auto* id = resp.find("id"); id && id->is_string()) usage.response_id = id->as_string();
    if (const auto* sr = resp.find("stop_reason"); sr && sr->is_string()) usage.stop_reason = sr->as_string();
    if (const auto* u = resp.find("usage"); u && u->is_object()) {
        usage.input_tokens = static_cast<int>(u->find("input_tokens") ? u->find("input_tokens")->as_int() : 0);
        usage.output_tokens = static_cast<int>(u->find("output_tokens") ? u->find("output_tokens")->as_int() : 0);
        usage.cache_creation_tokens = static_cast<int>(u->find("cache_creation_input_tokens") ? u->find("cache_creation_input_tokens")->as_int() : 0);
        usage.cache_read_tokens = static_cast<int>(u->find("cache_read_input_tokens") ? u->find("cache_read_input_tokens")->as_int() : 0);
    }

    JsonArray parts;
    if (const auto* content = resp.find("content"); content && content->is_array()) {
        int seq = 0;
        for (const auto& blk : content->as_array()) {
            std::string_view type = blk.find("type") ? blk.find("type")->as_string_view() : "";
            if (type == "thinking") {
                std::string t = blk.find("thinking") ? blk.find("thinking")->as_string() : "";
                std::string sig = blk.find("signature") ? blk.find("signature")->as_string() : "";
                if (!t.empty()) {
                    if (cache && !sig.empty()) cache->store_thinking(t, sig);
                    parts.push_back(JsonValue::object({{"text", std::move(t)}, {"thought", true}}));
                }
            } else if (type == "text") {
                std::string t = blk.find("text") ? blk.find("text")->as_string() : "";
                if (!t.empty()) parts.push_back(JsonValue::object({{"text", std::move(t)}}));
            } else if (type == "tool_use") {
                ++seq;
                std::string name = blk.find("name") ? blk.find("name")->as_string() : "";
                std::string cid = blk.find("id") ? trim_ascii(blk.find("id")->as_string_view()) : "";
                if (cid.empty()) cid = deterministic_tool_id(0, seq, seq, name);
                JsonValue args = (blk.find("input") && blk.find("input")->is_object())
                                     ? *blk.find("input")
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

AnthropicStreamTranslator::AnthropicStreamTranslator(std::string model_label, ReplayCache* cache)
    : model_label_(std::move(model_label)), cache_(cache) {}

std::expected<void, std::string> AnthropicStreamTranslator::on_sse_event(
    const SseEvent& ev, const std::function<void(const JsonValue&)>& emit_chunk) {
    std::string payload = trim_ascii(ev.data);
    if (payload.empty() || payload == "[DONE]") return {};
    auto parsed = parse_json(payload);
    if (!parsed || !parsed->is_object()) return {};

    std::string type = parsed->find("type") ? parsed->find("type")->as_string() : ev.event;
    if (type == "error") {
        if (const auto* err = parsed->find("error"); err && err->is_object()) {
            std::string et = err->find("type") ? err->find("type")->as_string() : "error";
            std::string msg = err->find("message") ? err->find("message")->as_string() : "upstream stream error";
            return std::unexpected(et + ": " + msg);
        }
        return std::unexpected("upstream Anthropic stream error");
    }

    if (type == "message_start") {
        if (const auto* msg = parsed->find("message"); msg && msg->is_object()) {
            if (const auto* id = msg->find("id"); id && id->is_string()) usage_.response_id = id->as_string();
            if (const auto* u = msg->find("usage"); u && u->is_object()) {
                usage_.input_tokens = static_cast<int>(u->find("input_tokens") ? u->find("input_tokens")->as_int() : 0);
                usage_.cache_creation_tokens = static_cast<int>(u->find("cache_creation_input_tokens") ? u->find("cache_creation_input_tokens")->as_int() : 0);
                usage_.cache_read_tokens = static_cast<int>(u->find("cache_read_input_tokens") ? u->find("cache_read_input_tokens")->as_int() : 0);
                if (u->find("output_tokens") && u->find("output_tokens")->as_int() > 0) {
                    usage_.output_tokens = static_cast<int>(u->find("output_tokens")->as_int());
                }
            }
        }
    } else if (type == "content_block_start") {
        int idx = static_cast<int>(parsed->find("index") ? parsed->find("index")->as_int(0) : 0);
        if (const auto* cb = parsed->find("content_block"); cb && cb->is_object()) {
            std::string bt = cb->find("type") ? cb->find("type")->as_string() : "";
            block_types_[idx] = bt;
            if (bt == "tool_use") {
                ActiveTool tool;
                tool.index = idx;
                tool.seq = tool_seq_++;
                tool.id = cb->find("id") ? cb->find("id")->as_string() : "";
                tool.name = cb->find("name") ? cb->find("name")->as_string() : "";
                if (const auto* inp = cb->find("input"); inp && inp->is_object() && !inp->empty()) {
                    tool.initial_args = *inp;
                }
                active_tools_[idx] = std::move(tool);
            } else if (bt == "thinking") {
                if (const auto* sig = cb->find("signature"); sig && sig->is_string() && !sig->as_string_view().empty()) {
                    thinking_sig_[idx] += sig->as_string_view();
                }
            } else if (bt == "text") {
                if (const auto* t = cb->find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                    emit_chunk(make_anth_text_chunk(model_label_, usage_.response_id, t->as_string_view(), false));
                }
            }
        }
    } else if (type == "content_block_delta") {
        int idx = static_cast<int>(parsed->find("index") ? parsed->find("index")->as_int(0) : 0);
        if (const auto* d = parsed->find("delta"); d && d->is_object()) {
            std::string_view dt = d->find("type") ? d->find("type")->as_string_view() : "";
            if (dt == "text_delta") {
                if (const auto* t = d->find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                    emit_chunk(make_anth_text_chunk(model_label_, usage_.response_id, t->as_string_view(), false));
                }
            } else if (dt == "thinking_delta") {
                if (const auto* t = d->find("thinking"); t && t->is_string() && !t->as_string_view().empty()) {
                    thinking_text_[idx] += t->as_string_view();
                    emit_chunk(make_anth_text_chunk(model_label_, usage_.response_id, t->as_string_view(), true));
                }
            } else if (dt == "signature_delta") {
                if (const auto* s = d->find("signature"); s && s->is_string()) {
                    thinking_sig_[idx] += s->as_string_view();
                }
            } else if (dt == "input_json_delta") {
                if (auto it = active_tools_.find(idx); it != active_tools_.end()) {
                    if (const auto* pj = d->find("partial_json"); pj && pj->is_string()) {
                        it->second.partial_json += pj->as_string_view();
                    }
                }
            }
        }
    } else if (type == "content_block_stop") {
        int idx = static_cast<int>(parsed->find("index") ? parsed->find("index")->as_int(0) : 0);
        if (auto it = active_tools_.find(idx); it != active_tools_.end()) {
            JsonValue args = decode_args_json(it->second.partial_json);
            if (args.empty() && it->second.initial_args.is_object() && !it->second.initial_args.empty()) {
                args = it->second.initial_args;
            }
            std::string cid = trim_ascii(it->second.id);
            if (cid.empty()) cid = deterministic_tool_id(0, it->second.index, it->second.seq, it->second.name);
            JsonValue chunk = JsonValue::object({
                {"modelVersion", model_label_},
                {"candidates", JsonValue::array({
                    JsonValue::object({
                        {"index", 0},
                        {"content", JsonValue::object({
                            {"role", "model"},
                            {"parts", JsonValue::array({
                                JsonValue::object({
                                    {"thoughtSignature", std::string(kPlaceholderThoughtSignature)},
                                    {"functionCall", JsonValue::object({
                                        {"id", std::move(cid)},
                                        {"name", it->second.name},
                                        {"args", std::move(args)},
                                    })},
                                }),
                            })},
                        })},
                    }),
                })},
            });
            if (!usage_.response_id.empty()) chunk.set("responseId", usage_.response_id);
            emit_chunk(chunk);
            active_tools_.erase(it);
        }
        if (cache_) {
            auto tt = thinking_text_.find(idx);
            auto ts = thinking_sig_.find(idx);
            if (tt != thinking_text_.end() && ts != thinking_sig_.end()) {
                cache_->store_thinking(tt->second, ts->second);
            }
        }
        thinking_text_.erase(idx);
        thinking_sig_.erase(idx);
    } else if (type == "message_delta") {
        if (const auto* d = parsed->find("delta"); d && d->is_object()) {
            if (const auto* sr = d->find("stop_reason"); sr && sr->is_string() && !sr->as_string_view().empty()) {
                usage_.stop_reason = sr->as_string();
            }
        }
        if (const auto* u = parsed->find("usage"); u && u->is_object()) {
            if (const auto* inp = u->find("input_tokens"); inp && inp->is_number() && inp->as_int() > 0) {
                usage_.input_tokens = static_cast<int>(inp->as_int());
            }
            if (const auto* cc = u->find("cache_creation_input_tokens"); cc && cc->is_number() && cc->as_int() > 0) {
                usage_.cache_creation_tokens = static_cast<int>(cc->as_int());
            }
            if (const auto* cr = u->find("cache_read_input_tokens"); cr && cr->is_number() && cr->as_int() > 0) {
                usage_.cache_read_tokens = static_cast<int>(cr->as_int());
            }
            if (const auto* o = u->find("output_tokens"); o && o->is_number()) {
                usage_.output_tokens = static_cast<int>(o->as_int());
            }
        }
    } else if (type == "message_stop") {
        sent_stop_ = true;
        JsonValue chunk = JsonValue::object({
            {"modelVersion", model_label_},
            {"candidates", JsonValue::array({
                JsonValue::object({
                    {"index", 0},
                    {"finishReason", map_finish_reason_to_gemini(usage_.stop_reason)},
                    {"content", JsonValue::object({{"role", "model"}, {"parts", JsonValue::array()}})},
                }),
            })},
            {"usageMetadata", make_gemini_usage(usage_)},
        });
        if (!usage_.response_id.empty()) chunk.set("responseId", usage_.response_id);
        emit_chunk(chunk);
    }
    return {};
}

void AnthropicStreamTranslator::finish(const std::function<void(const JsonValue&)>& emit_chunk) {
    for (auto& [idx, tool] : active_tools_) {
        JsonValue args = decode_args_json(tool.partial_json);
        if (args.empty() && tool.initial_args.is_object()) args = tool.initial_args;
        std::string cid = trim_ascii(tool.id);
        if (cid.empty()) cid = deterministic_tool_id(0, tool.index, tool.seq, tool.name);
        JsonValue chunk = JsonValue::object({
            {"modelVersion", model_label_},
            {"candidates", JsonValue::array({
                JsonValue::object({
                    {"index", 0},
                    {"content", JsonValue::object({
                        {"role", "model"},
                        {"parts", JsonValue::array({
                            JsonValue::object({
                                {"thoughtSignature", std::string(kPlaceholderThoughtSignature)},
                                {"functionCall", JsonValue::object({{"id", std::move(cid)}, {"name", tool.name}, {"args", std::move(args)}})},
                            }),
                        })},
                    })},
                }),
            })},
        });
        if (!usage_.response_id.empty()) chunk.set("responseId", usage_.response_id);
        emit_chunk(chunk);
    }
    active_tools_.clear();

    if (!sent_stop_) {
        sent_stop_ = true;
        JsonValue chunk = JsonValue::object({
            {"modelVersion", model_label_},
            {"candidates", JsonValue::array({
                JsonValue::object({
                    {"index", 0},
                    {"finishReason", map_finish_reason_to_gemini(usage_.stop_reason)},
                    {"content", JsonValue::object({{"role", "model"}, {"parts", JsonValue::array()}})},
                }),
            })},
            {"usageMetadata", make_gemini_usage(usage_)},
        });
        if (!usage_.response_id.empty()) chunk.set("responseId", usage_.response_id);
        emit_chunk(chunk);
    }
}

}  // namespace agycm
