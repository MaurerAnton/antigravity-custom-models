// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/subagent_bridge.hpp"

#include "agycm/crypto_tls.hpp"
#include "agycm/http_types.hpp"
#include "agycm/signals.hpp"

#include <algorithm>
#include <vector>

namespace agycm {

namespace {

constexpr std::string_view kMarkerPrefix = "[agycm-route:";
constexpr std::string_view kMarkerSuffix = "]";
constexpr std::string_view kRelaxedModelDesc =
    "Model for this subagent: inherit (default), flash_lite, flash, pro, or any enabled custom model reference (provider/model, id, or alias) configured in antigravity-custom-models.";

bool is_native_tier(std::string_view m) {
    std::string low = to_lower_ascii(trim_ascii(m));
    return low.empty() || low == "inherit" || low == "flash_lite" || low == "flash" || low == "pro";
}

bool is_valid_token_chars(std::string_view tok) {
    if (tok.size() < 8 || tok.size() > 64) return false;
    for (char c : tok) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '-';
        if (!ok) return false;
    }
    return true;
}

std::string extract_conversation_scope_impl(const JsonValue& gemini_req) {
    if (const auto* labels = gemini_req.find("labels"); labels && labels->is_object()) {
        if (const auto* cid = labels->find("cascade_id"); cid && cid->is_string() && !cid->as_string_view().empty()) {
            return "cascade:" + cid->as_string();
        }
    }
    if (const auto* sid = gemini_req.find("sessionId"); sid && sid->is_string() && !sid->as_string_view().empty()) {
        return "session:" + sid->as_string();
    }
    if (const auto* cid = gemini_req.find("conversationId"); cid && cid->is_string() && !cid->as_string_view().empty()) {
        return "conv:" + cid->as_string();
    }
    return {};
}

bool relax_model_property(JsonValue* prop_obj) {
    if (!prop_obj || !prop_obj->is_object()) return false;
    bool changed = prop_obj->erase("enum");
    const auto* desc = prop_obj->find("description");
    if (!desc || !desc->is_string() || desc->as_string_view() != kRelaxedModelDesc) {
        prop_obj->set("description", std::string(kRelaxedModelDesc));
        changed = true;
    }
    return changed;
}

}  // namespace

SubagentBridge::SubagentBridge(std::chrono::seconds ttl, std::size_t max_entries)
    : ttl_(ttl), max_entries_(max_entries) {}

std::string SubagentBridge::extract_conversation_scope(const JsonValue& gemini_req) {
    return extract_conversation_scope_impl(gemini_req);
}

void SubagentBridge::clear() {
    std::scoped_lock lk(mu_);
    tokens_.clear();
    bindings_.clear();
}

void SubagentBridge::prune_locked() {
    const auto now = std::chrono::steady_clock::now();
    for (auto it = tokens_.begin(); it != tokens_.end();) {
        if (now - it->second.touched >= ttl_) it = tokens_.erase(it);
        else ++it;
    }
    for (auto it = bindings_.begin(); it != bindings_.end();) {
        if (now - it->second.touched >= ttl_ || !tokens_.contains(it->second.token)) {
            it = bindings_.erase(it);
        } else {
            ++it;
        }
    }
    while (tokens_.size() > max_entries_) tokens_.erase(tokens_.begin());
    while (bindings_.size() > max_entries_) bindings_.erase(bindings_.begin());
}

void SubagentBridge::strip_all_markers_from_text(std::string& text, std::vector<std::string>& extracted_tokens) {
    std::size_t pos = 0;
    while ((pos = text.find(kMarkerPrefix, pos)) != std::string::npos) {
        std::size_t tok_start = pos + kMarkerPrefix.size();
        std::size_t end = text.find(kMarkerSuffix, tok_start);
        if (end == std::string::npos) break;
        std::string_view tok(text.data() + tok_start, end - tok_start);
        if (!is_valid_token_chars(tok)) {
            pos = tok_start;
            continue;
        }
        extracted_tokens.emplace_back(tok);
        std::size_t erase_start = pos;
        std::size_t erase_end = end + kMarkerSuffix.size();
        if (erase_start >= 2 && text[erase_start - 1] == '\n' && text[erase_start - 2] == '\n') {
            erase_start -= 2;
        } else if (erase_start >= 1 && text[erase_start - 1] == '\n') {
            erase_start -= 1;
        }
        text.erase(erase_start, erase_end - erase_start);
        pos = erase_start;
    }
}

bool SubagentBridge::relax_invoke_subagent_schema(JsonValue& gemini_req) {
    bool modified = false;
    auto* tools = gemini_req.find("tools");
    if (!tools || !tools->is_array()) return false;
    for (auto& group : *tools->as_array_ptr()) {
        auto* decls = group.find("functionDeclarations");
        if (!decls || !decls->is_array()) continue;
        for (auto& decl : *decls->as_array_ptr()) {
            if (!decl.is_object()) continue;
            const auto* name = decl.find("name");
            if (!name || name->as_string_view() != "invoke_subagent") continue;
            for (const char* schema_key : {"parameters", "parametersJsonSchema"}) {
                auto* params = decl.find(schema_key);
                if (!params || !params->is_object()) continue;
                auto* props = params->find("properties");
                if (!props || !props->is_object()) continue;
                // Flat form: properties.Model / properties.model
                if (relax_model_property(props->find("Model"))) modified = true;
                if (relax_model_property(props->find("model"))) modified = true;
                // Batched form: properties.Subagents.items.properties.Model
                for (const char* arr_key : {"Subagents", "subagents"}) {
                    auto* arr = props->find(arr_key);
                    if (!arr || !arr->is_object()) continue;
                    auto* items = arr->find("items");
                    if (!items || !items->is_object()) continue;
                    auto* iprops = items->find("properties");
                    if (!iprops || !iprops->is_object()) continue;
                    if (relax_model_property(iprops->find("Model"))) modified = true;
                    if (relax_model_property(iprops->find("model"))) modified = true;
                }
            }
        }
    }
    return modified;
}

SubagentBridge::PreparedRequest SubagentBridge::prepare_request_in_place(
    JsonValue& gemini_req,
    const Config& cfg,
    const ModelResolver& resolve_custom_model) {

    PreparedRequest out;
    out.conversation_scope = extract_conversation_scope_impl(gemini_req);

    if (!cfg.routing.subagents.inject_invoke_subagent_bridge) {
        return out;
    }

    std::vector<std::string> initial_tokens;

    if (auto* contents = gemini_req.find("contents"); contents && contents->is_array()) {
        auto& arr = *contents->as_array_ptr();
        int first_user_idx = -1;
        for (std::size_t i = 0; i < arr.size(); ++i) {
            if (!arr[i].is_object()) continue;
            std::string role = arr[i].find("role") ? arr[i].find("role")->as_string() : "";
            if (iequals_ascii(role, "model") || iequals_ascii(role, "assistant")) break;
            if (role.empty() || iequals_ascii(role, "user")) {
                first_user_idx = static_cast<int>(i);
                break;
            }
        }

        for (std::size_t i = 0; i < arr.size(); ++i) {
            auto* parts = arr[i].find("parts");
            if (!parts || !parts->is_array()) continue;
            for (auto& part : *parts->as_array_ptr()) {
                if (!part.is_object()) continue;
                // Strip markers from text parts; only honor tokens from first user turn as active route.
                if (auto* text_val = part.find("text"); text_val && text_val->is_string()) {
                    if (text_val->as_string_view().find(kMarkerPrefix) != std::string_view::npos) {
                        std::string t = text_val->as_string();
                        std::vector<std::string> found;
                        strip_all_markers_from_text(t, found);
                        if (!found.empty()) {
                            part.set("text", std::move(t));
                            out.modified = true;
                            if (static_cast<int>(i) == first_user_idx) {
                                initial_tokens.insert(initial_tokens.end(), found.begin(), found.end());
                            }
                        }
                    }
                }
                // Also strip markers from historical invoke_subagent functionCall prompts in parent history
                if (auto* fc = part.find("functionCall"); fc && fc->is_object()) {
                    if (const auto* n = fc->find("name"); n && n->as_string_view() == "invoke_subagent") {
                        if (auto* args = fc->find("args"); args && args->is_object()) {
                            for (const char* pk : {"Prompt", "prompt"}) {
                                if (auto* pv = args->find(pk); pv && pv->is_string()) {
                                    if (pv->as_string_view().find(kMarkerPrefix) != std::string_view::npos) {
                                        std::string pt = pv->as_string();
                                        std::vector<std::string> ignored;
                                        strip_all_markers_from_text(pt, ignored);
                                        if (!ignored.empty()) {
                                            args->set(pk, std::move(pt));
                                            out.modified = true;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    {
        std::scoped_lock lk(mu_);
        prune_locked();
        const auto now = std::chrono::steady_clock::now();

        for (const auto& tok : initial_tokens) {
            auto it = tokens_.find(tok);
            if (it == tokens_.end()) continue;
            if (!out.conversation_scope.empty() && it->second.parent_scope == out.conversation_scope) {
                continue;  // Never hijack parent conversation
            }
            it->second.touched = now;
            out.is_bridged_subagent = true;
            out.subagent_type = it->second.subagent_type;
            if (!it->second.target_model_ref.empty()) {
                if (auto resolved = resolve_custom_model(it->second.target_model_ref); resolved) {
                    out.forced_model_ref = *resolved;
                }
            }
            if (!out.conversation_scope.empty()) {
                it->second.child_scope = out.conversation_scope;
                bindings_[out.conversation_scope] = ScopeBinding{
                    .token = tok,
                    .target_model_ref = out.forced_model_ref,
                    .subagent_type = out.subagent_type,
                    .touched = now,
                };
            }
            break;
        }

        if (!out.is_bridged_subagent && !out.conversation_scope.empty()) {
            if (auto it = bindings_.find(out.conversation_scope); it != bindings_.end()) {
                it->second.touched = now;
                if (auto tit = tokens_.find(it->second.token); tit != tokens_.end()) {
                    tit->second.touched = now;
                }
                out.is_bridged_subagent = true;
                out.subagent_type = it->second.subagent_type;
                if (!it->second.target_model_ref.empty()) {
                    if (auto resolved = resolve_custom_model(it->second.target_model_ref); resolved) {
                        out.forced_model_ref = *resolved;
                    }
                }
            }
        }
    }

    if (relax_invoke_subagent_schema(gemini_req)) {
        out.modified = true;
    }
    return out;
}

SubagentBridge::PreparedRequest SubagentBridge::prepare_request(
    const JsonValue& gemini_req,
    const Config& cfg,
    const ModelResolver& resolve_custom_model) {

    JsonValue copy = gemini_req;
    auto out = prepare_request_in_place(copy, cfg, resolve_custom_model);
    out.body = std::move(copy);
    return out;
}

JsonValue SubagentBridge::rewrite_response(
    const JsonValue& gemini_resp,
    std::string_view parent_scope,
    const Config& cfg,
    const ModelResolver& resolve_custom_model) {

    if (!cfg.routing.subagents.inject_invoke_subagent_bridge || !gemini_resp.is_object()) {
        return gemini_resp;
    }

    JsonValue out = gemini_resp;
    auto* cands = out.find("candidates");
    if (!cands || !cands->is_array()) return out;

    auto process_subagent_args = [&](JsonValue& args) {
        if (!args.is_object()) return;
        const char* model_key = args.contains("Model") ? "Model" : (args.contains("model") ? "model" : nullptr);
        const char* prompt_key = args.contains("Prompt") ? "Prompt" : (args.contains("prompt") ? "prompt" : nullptr);
        if (!prompt_key || !args.find(prompt_key)->is_string()) return;

        std::string req_model = model_key && args.find(model_key)->is_string()
                                    ? trim_ascii(args.find(model_key)->as_string_view())
                                    : "";
        std::string type_name;
        if (const auto* tn = args.find("TypeName"); tn && tn->is_string()) type_name = tn->as_string();
        else if (const auto* tn2 = args.find("typeName"); tn2 && tn2->is_string()) type_name = tn2->as_string();

        std::string target_ref;
        bool need_rewrite_model_tier = false;

        if (!req_model.empty() && !is_native_tier(req_model)) {
            if (auto resolved = resolve_custom_model(req_model); resolved) {
                target_ref = *resolved;
                need_rewrite_model_tier = true;
            }
        }

        // Also issue a tracking marker whenever force_all_subagents is enabled so
        // ANY invoke_subagent child (including custom define_subagent prompts) is
        // deterministically recognized on turn 1 and pinned across all child turns.
        if (target_ref.empty() && !cfg.routing.subagents.force_all_subagents) {
            return;
        }

        std::string tok = random_uuid_v4();
        {
            std::scoped_lock lk(mu_);
            prune_locked();
            tokens_[tok] = TokenRecord{
                .parent_scope = std::string(parent_scope),
                .target_model_ref = target_ref,
                .subagent_type = normalize_subagent_mode(type_name),
                .child_scope = {},
                .touched = std::chrono::steady_clock::now(),
            };
        }

        std::string prompt = args.find(prompt_key)->as_string();
        prompt += "\n\n";
        prompt += kMarkerPrefix;
        prompt += tok;
        prompt += kMarkerSuffix;
        args.set(prompt_key, std::move(prompt));

        if (need_rewrite_model_tier && model_key) {
            args.set(model_key, std::string("inherit"));
        }
    };

    for (auto& cand : *cands->as_array_ptr()) {
        auto* content = cand.find("content");
        if (!content || !content->is_object()) continue;
        auto* parts = content->find("parts");
        if (!parts || !parts->is_array()) continue;
        for (auto& part : *parts->as_array_ptr()) {
            auto* fc = part.find("functionCall");
            if (!fc || !fc->is_object()) continue;
            const auto* name = fc->find("name");
            if (!name || name->as_string_view() != "invoke_subagent") continue;
            auto* args = fc->find("args");
            if (!args || !args->is_object()) continue;

            if (auto* batch = args->find("Subagents"); batch && batch->is_array()) {
                for (auto& item : *batch->as_array_ptr()) process_subagent_args(item);
            } else if (auto* batch2 = args->find("subagents"); batch2 && batch2->is_array()) {
                for (auto& item : *batch2->as_array_ptr()) process_subagent_args(item);
            } else {
                process_subagent_args(*args);
            }
        }
    }

    return out;
}

}  // namespace agycm
