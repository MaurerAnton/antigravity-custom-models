// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/cloudcode.hpp"

#include "agycm/http_types.hpp"
#include "agycm/router.hpp"
#include "agycm/translator.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <vector>

namespace agycm {

namespace {

constexpr int kSlotStart = 334;
constexpr int kSlotLowEnd = 399;
constexpr int kSlotHighStart = 738;
constexpr int kSlotHighEnd = 1650;
constexpr int kHostOutputReserve = 40000;
constexpr std::string_view kCheckpointerKey = "CASCADE_USE_EXPERIMENT_CHECKPOINTER";
constexpr std::string_view kCheckpointerStrategy = "CHECKPOINT_STRATEGY_SAME_MODEL";

struct ThinkingLevelSpec {
    std::string suffix;
    std::string display;
    int level_num;
};

std::vector<ThinkingLevelSpec> pick_display_levels(const ModelConfig& m) {
    if (!m.reasoning || iequals_ascii(m.thinking.mode, "off")) return {};
    static const std::array<ThinkingLevelSpec, 6> kAll = {{
        {"low", "Low", 1},
        {"medium", "Medium", 2},
        {"high", "High", 3},
        {"xhigh", "Extra", 4},
        {"max", "Max", 4},
        {"ultra", "Ultra", 4},
    }};
    if (m.thinking.efforts.empty()) {
        return {{"low", "Low", 1}, {"high", "High", 3}};
    }
    std::set<std::string> supported;
    for (const auto& e : m.thinking.efforts) supported.insert(to_lower_ascii(trim_ascii(e)));
    std::vector<ThinkingLevelSpec> out;
    for (const auto& spec : kAll) {
        if (supported.contains(spec.suffix)) out.push_back(spec);
    }
    if (out.empty()) out.push_back({"high", "High", 3});
    return out;
}

int thinking_level_num(std::string_view suffix) {
    std::string s = to_lower_ascii(trim_ascii(suffix));
    if (s == "off" || s == "none") return 0;
    if (s == "minimal" || s == "low") return 1;
    if (s == "medium") return 2;
    if (s == "xhigh" || s == "max" || s == "ultra") return 4;
    return 3;
}

std::string model_base_alias(const ModelConfig& m) {
    if (!m.alias.empty()) return to_lower_ascii(m.alias);
    return to_lower_ascii(m.id);
}

std::string make_safe_model_url(std::string_view provider_id, std::string_view model_id, std::string_view effort) {
    std::string ref = std::string(provider_id) + "/" + std::string(model_id);
    // Encode each path segment cleanly
    std::string encoded;
    std::size_t start = 0;
    while (start <= ref.size()) {
        std::size_t slash = ref.find('/', start);
        std::string_view seg = (slash == std::string_view::npos) ? std::string_view(ref).substr(start)
                                                                 : std::string_view(ref).substr(start, slash - start);
        if (!encoded.empty()) encoded.push_back('/');
        encoded += url_encode_path_segment(seg);
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    if (!effort.empty()) {
        encoded.push_back('@');
        encoded += effort;
    }
    return "gemini-api://" + encoded;
}

JsonValue build_checkpointer_experiments(std::string_view slot, int max_tok, int max_out) {
    int token_threshold = std::min(50000, std::max(4096, max_tok / 4));
    if (token_threshold >= max_tok) token_threshold = std::max(1, max_tok / 2);
    int cp_max_out = std::min(32768, max_out);
    if (cp_max_out >= max_tok) cp_max_out = std::max(1, max_tok / 2);

    JsonValue cfg_obj = JsonValue::object({
        {"strategy", std::string(kCheckpointerStrategy)},
        {"max_token_limit", std::to_string(max_tok)},
        {"token_threshold", std::to_string(token_threshold)},
        {"max_overhead_ratio", "0.15"},
        {"enabled", true},
        {"max_output_tokens", std::to_string(cp_max_out)},
        {"checkpoint_model", std::string(slot)},
        {"use_last_planner_model", true},
        {"is_sync", true},
        {"max_user_requests", 10},
        {"include_last_user_message", true},
        {"include_conversation_log", false},
        {"include_running_task_snapshots", true},
        {"include_subagent_snapshots", true},
        {"include_artifact_snapshots", true},
        {"use_model_reported_token_count", true},
        {"session_summary_prompt_override", ""},
    });

    return JsonValue::object({
        {"experiments", JsonValue::object({
            {std::string(kCheckpointerKey), JsonValue::object({{"stringValue", cfg_obj.dump()}})},
        })},
    });
}

JsonValue build_catalog_entry(
    std::string_view slot,
    std::string_view model_url,
    const ModelConfig& m,
    const Config& cfg,
    std::string_view display_name,
    int thinking_lvl) {

    bool supports_img = m.supports_images || cfg.routing.multimodal_auto_route;
    bool supports_vid = m.supports_video || cfg.routing.multimodal_auto_route;

    JsonValue mimes = JsonValue::object({{"text/plain", true}});
    if (supports_img) {
        mimes.set("image/png", true);
        mimes.set("image/jpeg", true);
        mimes.set("image/webp", true);
        mimes.set("image/gif", true);
    }
    if (supports_vid) {
        mimes.set("video/mp4", true);
    }

    int max_tok = m.context_window > 0 ? m.context_window : 200000;
    int max_out = m.max_output_tokens > 0 ? m.max_output_tokens : 16384;
    int catalog_max_tok = max_tok + std::max(max_out, kHostOutputReserve);

    JsonValue entry = JsonValue::object({
        {"model", std::string(slot)},
        {"displayName", std::string(display_name)},
        {"modelUrl", std::string(model_url)},
        {"maxTokens", catalog_max_tok},
        {"maxOutputTokens", max_out},
        {"recommended", true},
        {"supportsThinking", m.reasoning},
        {"supportsThoughtCirculation", m.reasoning},
        {"supportsImages", supports_img},
        {"supportsVideo", supports_vid},
        {"supportsPdf", false},
        {"supportedMimeTypes", std::move(mimes)},
        {"apiProvider", "API_PROVIDER_GOOGLE_GEMINI"},
        {"modelProvider", "MODEL_PROVIDER_GOOGLE"},
        {"toolFormatterType", "TOOL_FORMATTER_TYPE_NONE"},
        {"quotaInfo", JsonValue::object({{"remainingFraction", 1.0}})},
        {"modelExperiments", build_checkpointer_experiments(slot, max_tok, max_out)},
    });
    if (m.reasoning) {
        entry.set("thinkingLevel", thinking_lvl);
    }
    return entry;
}

class SlotAllocator {
public:
    explicit SlotAllocator(const std::set<std::string>& used) : used_(used) {}

    std::string next() {
        while (cursor_ <= kSlotHighEnd) {
            if (cursor_ == kSlotLowEnd + 1) cursor_ = kSlotHighStart;
            std::string slot = std::format("MODEL_PLACEHOLDER_M{}", cursor_++);
            if (!used_.contains(slot)) {
                used_.insert(slot);
                return slot;
            }
        }
        return {};
    }

private:
    std::set<std::string> used_;
    int cursor_ = kSlotStart;
};

struct PlannedCatalogModel {
    ProviderConfig provider;
    ModelConfig model;
    std::string base_key;
    std::vector<ThinkingLevelSpec> levels;
    bool grouped = false;
};

std::vector<PlannedCatalogModel> plan_catalog_models(
    const Config& cfg, bool use_grouped, const std::set<std::string>& occupied) {
    std::set<std::string> taken = occupied;
    auto available = [&](const std::string& base, const std::vector<ThinkingLevelSpec>& lvls, bool variants) {
        if (taken.contains(base)) return false;
        if (variants) {
            for (const auto& l : lvls) {
                if (taken.contains(base + "-" + l.suffix)) return false;
            }
        }
        return true;
    };
    auto reserve = [&](const std::string& base, const std::vector<ThinkingLevelSpec>& lvls, bool variants) {
        taken.insert(base);
        if (variants) {
            for (const auto& l : lvls) taken.insert(base + "-" + l.suffix);
        }
    };

    std::vector<PlannedCatalogModel> plans;
    for (const auto& p : cfg.providers) {
        if (!p.enabled) continue;
        for (const auto& m : p.models) {
            if (!m.enabled || m.hidden) continue;
            auto levels = pick_display_levels(m);
            bool variants = m.reasoning && levels.size() > 1;
            std::string base = "byom/" + model_base_alias(m);
            if (!available(base, levels, variants)) {
                base = "byom/" + to_lower_ascii(p.id) + "/" + to_lower_ascii(m.id);
                while (!available(base, levels, variants)) base.push_back('-');
            }
            reserve(base, levels, variants);
            plans.push_back(PlannedCatalogModel{
                .provider = p,
                .model = m,
                .base_key = std::move(base),
                .levels = std::move(levels),
                .grouped = use_grouped && variants,
            });
        }
    }
    return plans;
}

void append_to_agent_model_sorts(JsonValue& doc, const std::vector<std::string>& keys) {
    if (keys.empty()) return;
    auto* sorts = doc.find("agentModelSorts");
    if (!sorts || !sorts->is_array() || sorts->empty()) {
        JsonArray ids;
        for (const auto& k : keys) ids.emplace_back(k);
        doc.set("agentModelSorts", JsonValue::array({
            JsonValue::object({
                {"displayName", "Recommended"},
                {"groups", JsonValue::array({
                    JsonValue::object({{"displayName", "Models"}, {"modelIds", std::move(ids)}}),
                })},
            }),
        }));
        return;
    }

    auto& sort_arr = sorts->mutable_array();
    std::size_t target_idx = 0;
    for (std::size_t i = 0; i < sort_arr.size(); ++i) {
        if (const auto* dn = sort_arr[i].find("displayName"); dn && iequals_ascii(dn->as_string_view(), "recommended")) {
            target_idx = i;
            break;
        }
    }
    auto* groups = sort_arr[target_idx].find("groups");
    if (!groups || !groups->is_array() || groups->empty()) {
        JsonArray ids;
        for (const auto& k : keys) ids.emplace_back(k);
        sort_arr[target_idx].set("groups", JsonValue::array({
            JsonValue::object({{"displayName", "Models"}, {"modelIds", std::move(ids)}}),
        }));
        return;
    }
    auto& g0 = groups->mutable_array()[0];
    auto& existing = g0["modelIds"].mutable_array();
    std::set<std::string> seen;
    for (const auto& item : existing) {
        if (item.is_string()) seen.insert(item.as_string());
    }
    for (const auto& k : keys) {
        if (!seen.contains(k)) {
            existing.emplace_back(k);
            seen.insert(k);
        }
    }
}

void append_unique_str(std::vector<std::string>& dst, const std::vector<std::string>& add) {
    std::set<std::string> seen(dst.begin(), dst.end());
    for (const auto& s : add) {
        if (!seen.contains(s)) {
            seen.insert(s);
            dst.push_back(s);
        }
    }
}

void inject_roles_flag_list(JsonArray& flags, const Config& cfg, const CatalogSnapshot& snap) {
    auto plans = plan_catalog_models(cfg, snap.use_grouped, snap.occupied_keys);
    std::vector<std::string> orch_keys;
    std::vector<std::string> exec_keys;
    for (const auto& pl : plans) {
        if (pl.model.allows_role("orchestrator")) orch_keys.push_back(pl.base_key);
        if (pl.model.allows_role("executor")) exec_keys.push_back(pl.base_key);
    }
    std::vector<std::string> extra_orch;
    for (const auto& e : cfg.antigravity.extra_orchestrators) {
        if (auto t = trim_ascii(e); !t.empty()) extra_orch.push_back(std::move(t));
    }
    if (orch_keys.empty() && exec_keys.empty() && extra_orch.empty()) return;

    JsonValue* target_flag = nullptr;
    for (auto& item : flags) {
        if (item.is_object() && item.find("name") &&
            item.find("name")->as_string_view() == "orchestrator-model-roles") {
            target_flag = &item;
            break;
        }
    }

    std::vector<std::string> orchestrators = {"gemini-4-neon", "gemini-4-carbon", "gemini-4-argon", "claude-opus-5-5"};
    std::vector<std::string> executors = {"gemini-4-hydrogen", "claude-sonnet-5-5"};

    if (target_flag && target_flag->find("stringValue") && target_flag->find("stringValue")->is_string()) {
        if (auto parsed = parse_json(target_flag->find("stringValue")->as_string_view()); parsed && parsed->is_object()) {
            orchestrators.clear();
            executors.clear();
            if (const auto* o = parsed->find("orchestrators"); o && o->is_array()) {
                for (const auto& x : o->as_array()) if (x.is_string()) orchestrators.push_back(x.as_string());
            }
            if (const auto* e = parsed->find("executors"); e && e->is_array()) {
                for (const auto& x : e->as_array()) if (x.is_string()) executors.push_back(x.as_string());
            }
        }
    }

    append_unique_str(orchestrators, extra_orch);
    if (cfg.antigravity.unlock_orchestrator) {
        std::vector<std::string> merged_o = orch_keys;
        append_unique_str(merged_o, orchestrators);
        orchestrators = std::move(merged_o);

        std::vector<std::string> merged_e = exec_keys;
        append_unique_str(merged_e, executors);
        executors = std::move(merged_e);
    } else {
        append_unique_str(orchestrators, orch_keys);
        append_unique_str(executors, exec_keys);
    }

    JsonArray oj, ej;
    for (const auto& s : orchestrators) oj.emplace_back(s);
    for (const auto& s : executors) ej.emplace_back(s);
    std::string encoded = JsonValue::object({
        {"orchestrators", std::move(oj)},
        {"executors", std::move(ej)},
    }).dump();

    if (target_flag) {
        target_flag->set("stringValue", std::move(encoded));
    } else {
        flags.push_back(JsonValue::object({
            {"name", "orchestrator-model-roles"},
            {"stringValue", std::move(encoded)},
        }));
    }
}

bool sanitize_json_node(JsonValue& val) {
    bool modified = false;
    if (auto* obj = val.as_object_ptr()) {
        for (auto& [k, child] : *obj) {
            if (sanitize_json_node(child)) modified = true;
        }
        for (const char* key : {"thoughtSignature", "thought_signature"}) {
            auto it = obj->find(key);
            if (it == obj->end() || !it->second.is_string()) continue;
            if (!is_byom_synthetic_thought_signature(it->second.as_string_view())) continue;
            if (obj->contains("functionCall") || obj->contains("function_call")) {
                it->second = JsonValue(std::string(kPlaceholderThoughtSignature));
            } else {
                obj->erase(it);
            }
            modified = true;
        }
    } else if (auto* arr = val.as_array_ptr()) {
        for (auto& child : *arr) {
            if (sanitize_json_node(child)) modified = true;
        }
    }
    return modified;
}

}  // namespace

bool is_cloudcode_path(std::string_view path) noexcept {
    return path.starts_with("/v1internal:") || path.starts_with("/v1internal/");
}

bool is_aicode_path(std::string_view path) noexcept {
    return path.starts_with("/v1alpha:") || path.starts_with("/v1alpha/") ||
           path.starts_with("/v1beta:") || path.starts_with("/v1main:") || path.starts_with("/v1main/");
}

bool is_cloudcode_generation_path(std::string_view path) noexcept {
    if (!is_cloudcode_path(path) && !is_aicode_path(path)) return false;
    return path.ends_with(":generateContent") ||
           path.ends_with(":streamGenerateContent") ||
           path.ends_with(":countTokens");
}

std::optional<ParsedGeminiPath> parse_gemini_action_path(std::string_view path) {
    std::string_view rest = path;
    if (rest.starts_with("/v1beta/models/")) rest.remove_prefix(15);
    else if (rest.starts_with("/v1/models/")) rest.remove_prefix(11);
    else if (rest.starts_with("/models/")) rest.remove_prefix(8);
    else return std::nullopt;

    auto colon = rest.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= rest.size()) return std::nullopt;

    std::string model = url_decode(rest.substr(0, colon));
    std::string action(rest.substr(colon + 1));
    if (action != "generateContent" && action != "streamGenerateContent" && action != "countTokens") {
        return std::nullopt;
    }
    return ParsedGeminiPath{.model = std::move(model), .action = std::move(action)};
}

CatalogSnapshot inject_custom_models_into_catalog(JsonValue& doc, const Config& cfg) {
    if (!doc.is_object()) doc = JsonValue::object();
    auto& models_map = doc["models"].mutable_object();
    JsonObject* grouped_map = nullptr;
    bool use_grouped = false;
    if (auto* g = doc.find("groupedModels"); g && g->is_object() && !g->empty()) {
        grouped_map = g->as_object_ptr();
        use_grouped = true;
    }

    CatalogSnapshot snap;
    snap.use_grouped = use_grouped;
    for (const auto& [k, v] : models_map) {
        snap.occupied_keys.insert(k);
        if (v.is_object() && v.find("model") && v.find("model")->is_string()) {
            snap.used_slots.insert(v.find("model")->as_string());
        }
    }
    if (grouped_map) {
        for (const auto& [k, _] : *grouped_map) snap.occupied_keys.insert(k);
    }

    SlotAllocator alloc(snap.used_slots);
    auto plans = plan_catalog_models(cfg, use_grouped, snap.occupied_keys);
    std::vector<std::string> added_keys;

    for (const auto& pl : plans) {
        std::string display_name = pl.model.name.empty() ? pl.model.id : pl.model.name;
        if (pl.grouped && grouped_map) {
            std::string want_def = pl.model.thinking.default_level.empty()
                                       ? "high"
                                       : to_lower_ascii(trim_ascii(pl.model.thinking.default_level));
            JsonArray group_levels;
            std::vector<std::string> variant_keys;
            std::vector<std::string> variant_suffixes;
            int default_idx = -1;
            int high_idx = -1;

            for (const auto& lvl : pl.levels) {
                std::string slot = alloc.next();
                if (slot.empty()) break;
                std::string vkey = pl.base_key + "-" + lvl.suffix;
                std::string murl = make_safe_model_url(pl.provider.id, pl.model.id, lvl.suffix);
                models_map.insert_or_assign(
                    vkey, build_catalog_entry(slot, murl, pl.model, cfg,
                                              std::format("{} ({})", display_name, lvl.display), lvl.level_num));
                int idx = static_cast<int>(variant_keys.size());
                variant_keys.push_back(vkey);
                variant_suffixes.push_back(lvl.suffix);
                if (lvl.suffix == want_def) default_idx = idx;
                if (lvl.suffix == "high") high_idx = idx;
                group_levels.push_back(JsonValue::object({
                    {"thinkingSuffix", lvl.suffix},
                    {"thinkingDisplayName", lvl.display},
                }));
            }
            if (default_idx < 0) default_idx = (high_idx >= 0) ? high_idx : (variant_keys.empty() ? -1 : 0);
            if (default_idx >= 0) {
                added_keys.push_back(variant_keys[static_cast<std::size_t>(default_idx)]);
                for (int i = 0; i < static_cast<int>(variant_keys.size()); ++i) {
                    if (i != default_idx) added_keys.push_back(variant_keys[static_cast<std::size_t>(i)]);
                }
                grouped_map->insert_or_assign(pl.base_key, JsonValue::object({
                    {"displayName", display_name},
                    {"defaultThinkingSuffix", variant_suffixes[static_cast<std::size_t>(default_idx)]},
                    {"supportedThinkingLevels", std::move(group_levels)},
                }));
            }
        } else {
            std::string slot = alloc.next();
            if (slot.empty()) continue;
            std::string def_suffix = pl.model.reasoning
                                         ? (pl.model.thinking.default_level.empty() ? "high" : to_lower_ascii(pl.model.thinking.default_level))
                                         : "";
            std::string murl = make_safe_model_url(pl.provider.id, pl.model.id, def_suffix);
            models_map.insert_or_assign(
                pl.base_key, build_catalog_entry(slot, murl, pl.model, cfg, display_name, thinking_level_num(def_suffix)));
            added_keys.push_back(pl.base_key);
        }
    }

    if (!added_keys.empty() && cfg.antigravity.unlock_orchestrator && !models_map.contains("gemini-pro-orchestrator")) {
        for (const auto& pl : plans) {
            if (!pl.model.allows_role("orchestrator")) continue;
            if (std::string slot = alloc.next(); !slot.empty()) {
                std::string def_eff = pl.model.reasoning
                                          ? (pl.model.thinking.default_level.empty() ? "high" : to_lower_ascii(pl.model.thinking.default_level))
                                          : "";
                std::string murl = make_safe_model_url(pl.provider.id, pl.model.id, def_eff);
                JsonValue entry = build_catalog_entry(slot, murl, pl.model, cfg, "Orchestrator", thinking_level_num(def_eff));
                entry.set("recommended", false);
                models_map.insert_or_assign("gemini-pro-orchestrator", std::move(entry));
                added_keys.push_back("gemini-pro-orchestrator");
            }
            break;
        }
    }

    append_to_agent_model_sorts(doc, added_keys);
    return snap;
}

void inject_orchestrator_roles_into_experiments(JsonValue& doc, const Config& cfg, const CatalogSnapshot& snap) {
    if (!doc.is_object()) return;
    auto& flags = doc["flags"].mutable_array();
    inject_roles_flag_list(flags, cfg, snap);
}

void inject_orchestrator_roles_into_aicode_config(JsonValue& doc, const Config& cfg, const CatalogSnapshot& snap) {
    if (!doc.is_object()) return;
    auto& exp_cfg = doc["experimentConfig"];
    if (!exp_cfg.is_object()) exp_cfg = JsonValue::object();
    auto& flags = exp_cfg["experimentFlags"].mutable_array();
    inject_roles_flag_list(flags, cfg, snap);
}

bool sanitize_cloudcode_json(JsonValue& val) {
    return sanitize_json_node(val);
}

SanitizeResult sanitize_cloudcode_request_body(std::string_view raw, std::string_view content_encoding) {
    bool is_gzip = iequals_ascii(trim_ascii(content_encoding), "gzip");
    if (!is_gzip && raw.find("thoughtSignature") == std::string_view::npos &&
        raw.find("thought_signature") == std::string_view::npos) {
        return SanitizeResult{.body = std::string(raw), .stripped_gzip = false, .modified = false};
    }

    std::string decoded;
    if (is_gzip) {
        auto d = gunzip_bounded(raw);
        if (!d) return SanitizeResult{.body = std::string(raw), .stripped_gzip = false, .modified = false};
        decoded = std::move(*d);
    } else {
        decoded = std::string(raw);
    }

    auto parsed = parse_json(decoded);
    if (!parsed) return SanitizeResult{.body = std::string(raw), .stripped_gzip = false, .modified = false};
    if (!sanitize_cloudcode_json(*parsed)) {
        return SanitizeResult{.body = std::string(raw), .stripped_gzip = false, .modified = false};
    }
    return SanitizeResult{.body = parsed->dump(), .stripped_gzip = is_gzip, .modified = true};
}

JsonValue wrap_cloudcode_response(const JsonValue& gemini_resp) {
    return JsonValue::object({
        {"response", gemini_resp},
        {"traceId", ""},
        {"metadata", JsonValue::object()},
    });
}

JsonValue build_gemini_model_list(const Config& cfg) {
    JsonArray models;
    for (const auto& p : cfg.providers) {
        if (!p.enabled) continue;
        for (const auto& m : p.models) {
            if (!m.enabled || m.hidden) continue;
            models.push_back(JsonValue::object({
                {"name", "models/" + p.id + "/" + m.id},
                {"displayName", m.name.empty() ? m.id : m.name},
                {"description", std::format("{} ({})", p.name.empty() ? p.id : p.name, dialect_to_string(p.api))},
                {"inputTokenLimit", m.context_window},
                {"outputTokenLimit", m.max_output_tokens},
                {"supportedGenerationMethods", JsonValue::array({"generateContent", "streamGenerateContent", "countTokens"})},
            }));
        }
    }
    return JsonValue::object({{"models", std::move(models)}});
}

}  // namespace agycm
