// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/signals.hpp"

#include "agycm/http_types.hpp"

#include <algorithm>
#include <array>
#include <set>
#include <utility>

namespace agycm {

namespace {

bool has_folded_prefix(std::string_view text, std::size_t at, std::string_view prefix) noexcept {
    if (at + prefix.size() > text.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        unsigned char a = static_cast<unsigned char>(text[at + i]);
        unsigned char b = static_cast<unsigned char>(prefix[i]);
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
        if (a != b) return false;
    }
    return true;
}

std::string strip_tag_pair(std::string_view text, std::string_view open_tag, std::string_view close_tag) {
    std::string out;
    std::size_t copy_from = 0;
    std::size_t pending_start = std::string::npos;
    bool changed = false;

    for (std::size_t i = 0; i < text.size();) {
        if (pending_start == std::string::npos && has_folded_prefix(text, i, open_tag)) {
            pending_start = i;
            i += open_tag.size();
            continue;
        }
        if (pending_start != std::string::npos && has_folded_prefix(text, i, close_tag)) {
            if (!changed) {
                changed = true;
                out.reserve(text.size());
            }
            out.append(text.substr(copy_from, pending_start - copy_from));
            copy_from = i + close_tag.size();
            pending_start = std::string::npos;
            i = copy_from;
            continue;
        }
        ++i;
    }
    if (!changed) return std::string(text);
    out.append(text.substr(copy_from));
    return out;
}

bool contains_any(std::string_view haystack, std::initializer_list<std::string_view> needles) noexcept {
    for (auto n : needles) {
        if (haystack.find(n) != std::string_view::npos) return true;
    }
    return false;
}

bool is_mime_prefix(std::string_view mime, std::string_view prefix) noexcept {
    std::string low = to_lower_ascii(trim_ascii(mime));
    return low.starts_with(prefix);
}

bool is_estimated_media_mime(std::string_view mime) {
    std::string low = to_lower_ascii(trim_ascii(mime));
    return low.starts_with("image/") || low.starts_with("video/") ||
           low.starts_with("audio/") || low == "application/pdf";
}

const JsonValue* effective_system_node(const JsonValue& req) {
    if (const auto* s = req.find("systemInstruction"); s && s->is_object()) return s;
    if (const auto* s = req.find("system_instruction"); s && s->is_object()) return s;
    return nullptr;
}

std::string truncate_preview(std::string_view s, std::size_t max_len) {
    if (s.size() <= max_len) return std::string(s);
    std::size_t cut = max_len;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) --cut;
    return std::string(s.substr(0, cut));
}

std::string collapse_whitespace(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool in_ws = true;
    for (unsigned char c : s) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!in_ws) {
                out.push_back(' ');
                in_ws = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            in_ws = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

void inspect_part_recursive(const JsonValue& part, int depth, RequestSignals& sig, int& total_chars, int& media_count) {
    if (!part.is_object()) return;

    if (depth == 0) {
        if (const auto* t = part.find("text"); t && t->is_string()) {
            total_chars += static_cast<int>(t->as_string_view().size());
        }
        if (const auto* fc = part.find("functionCall"); fc && fc->is_object()) {
            total_chars += static_cast<int>(fc->dump().size());
        }
        if (const auto* fr = part.find("functionResponse"); fr && fr->is_object()) {
            if (const auto* n = fr->find("name"); n && n->is_string()) total_chars += static_cast<int>(n->as_string_view().size());
            if (const auto* id = fr->find("id"); id && id->is_string()) total_chars += static_cast<int>(id->as_string_view().size());
            if (const auto* r = fr->find("response"); r) total_chars += static_cast<int>(r->dump().size());
        }
    }

    auto inspect_mime = [&](std::string_view mime) {
        if (is_mime_prefix(mime, "image/")) sig.has_image = true;
        else if (is_mime_prefix(mime, "video/")) sig.has_video = true;
        if (is_estimated_media_mime(mime)) ++media_count;
    };

    if (const auto* idata = part.find("inlineData"); idata && idata->is_object()) {
        if (const auto* m = idata->find("mimeType"); m && m->is_string()) inspect_mime(m->as_string_view());
    }
    if (const auto* fdata = part.find("fileData"); fdata && fdata->is_object()) {
        if (const auto* m = fdata->find("mimeType"); m && m->is_string()) inspect_mime(m->as_string_view());
    }

    if (const auto* fr = part.find("functionResponse"); fr && fr->is_object() && depth < 4) {
        if (const auto* nested = fr->find("parts"); nested && nested->is_array()) {
            for (const auto& np : nested->as_array()) {
                inspect_part_recursive(np, depth + 1, sig, total_chars, media_count);
            }
        }
    }
}

std::string detect_subagent_mode(const JsonValue& req, const std::set<std::string, std::less<>>& tool_names) {
    std::string system_raw;
    if (const auto* sys = effective_system_node(req)) {
        if (const auto* parts = sys->find("parts"); parts && parts->is_array()) {
            for (const auto& p : parts->as_array()) {
                if (const auto* t = p.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                    system_raw += t->as_string_view();
                    system_raw.push_back('\n');
                }
            }
        }
    }

    std::string sys_lower = to_lower_ascii(strip_parent_customization_blocks(system_raw));
    bool is_main_antigravity = sys_lower.find("you are antigravity") != std::string::npos;

    // Locate the last user turn containing plain text
    int last_user_idx = -1;
    const auto* contents = req.find("contents");
    if (contents && contents->is_array()) {
        const auto& arr = contents->as_array();
        for (std::size_t i = 0; i < arr.size(); ++i) {
            std::string role = arr[i].find("role") ? arr[i].find("role")->as_string() : "";
            if (!role.empty() && !iequals_ascii(role, "user")) continue;
            if (const auto* parts = arr[i].find("parts"); parts && parts->is_array()) {
                for (const auto& p : parts->as_array()) {
                    if (const auto* t = p.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                        last_user_idx = static_cast<int>(i);
                        break;
                    }
                }
            }
        }
    }

    std::string last_user_lower;
    if (last_user_idx >= 0 && contents && contents->is_array()) {
        std::string raw_user;
        const auto& turn = contents->as_array()[static_cast<std::size_t>(last_user_idx)];
        if (const auto* parts = turn.find("parts"); parts && parts->is_array()) {
            for (const auto& p : parts->as_array()) {
                if (const auto* t = p.find("text"); t && t->is_string()) {
                    raw_user += t->as_string_view();
                }
            }
        }
        last_user_lower = to_lower_ascii(trim_ascii(strip_parent_customization_blocks(raw_user)));
    }

    std::string sys_path_lower = sys_lower;
    std::replace(sys_path_lower.begin(), sys_path_lower.end(), '\\', '/');

    auto has_tool = [&](std::string_view name) { return tool_names.contains(name); };

    bool has_subagent_cue =
        contains_any(sys_lower, {"<subagent", "subagent", "parent", "conversation id"}) ||
        last_user_lower.find("[subagent:") != std::string::npos ||
        has_tool("read_file") || has_tool("run_command");

    if (!is_main_antigravity &&
        (sys_lower.find("browser subagent") != std::string::npos ||
         has_tool("webview_browser") || has_tool("click_browser_pixel"))) {
        return "browser";
    }
    if (!is_main_antigravity &&
        (sys_lower.find("image-generator subagent") != std::string::npos ||
         sys_lower.find("image generator subagent") != std::string::npos ||
         has_tool("generate_image_call"))) {
        return "image-generator";
    }
    if (!is_main_antigravity && sys_lower.find("research subagent") != std::string::npos) {
        return "research";
    }
    if (sys_lower.find("<swarm_worker>") != std::string::npos ||
        sys_lower.find("you have just started. you are @worker") != std::string::npos ||
        (has_tool("swarm") && !trim_ascii(sys_lower).empty() && !is_main_antigravity)) {
        return "swarm";
    }
    if (contains_any(sys_lower, {"find-skills subagent", "name: find-skills", "npx skills find", "npx skills add", "skills.sh/"}) ||
        (!is_main_antigravity &&
         (last_user_lower.starts_with("[subagent:find-skills]") ||
          last_user_lower.find("you are a find-skills subagent") != std::string::npos ||
          (last_user_lower.find("/find-skills") != std::string::npos &&
           contains_any(last_user_lower, {"skill.md", "skills.sh", "npx skills", "subagent"}))))) {
        return "find-skills";
    }
    if (!is_main_antigravity &&
        (contains_any(sys_lower, {"you are a workflow agent", "run-workflow agent"}) ||
         last_user_lower.starts_with("[subagent:run-workflow]") ||
         (has_tool("finish") && contains_any(sys_lower, {"workflow agent", "run-workflow", "run_workflow"})))) {
        return "run-workflow";
    }
    if (!is_main_antigravity &&
        contains_any(sys_lower, {"<boost>", "deepcoder", "deepinvestigator", "improvement worker", "workerl0",
                                 "pipeline coordinator", "pipeline-coordinator", "pipeline_coordinator", "battle-clones"})) {
        return "boost";
    }
    if (!is_main_antigravity &&
        (sys_path_lower.find("you are a teamwork ") != std::string::npos ||
         sys_path_lower.find(".agents/teamwork/") != std::string::npos ||
         sys_path_lower.find("scratch/teamwork/") != std::string::npos ||
         sys_lower.find("you are dispatched by an agent, not the user") != std::string::npos ||
         last_user_lower.find("you are dispatched by an agent, not the user") != std::string::npos)) {
        return "teamwork";
    }
    if ((!is_main_antigravity && last_user_lower.starts_with("[subagent:self]")) ||
        sys_lower.find("<subagent_reminder>") != std::string::npos) {
        return "self";
    }
    if (has_tool("send_message") && !trim_ascii(sys_lower).empty() && !is_main_antigravity && has_subagent_cue) {
        return "custom";
    }
    return {};
}

}  // namespace

std::string normalize_subagent_mode(std::string_view mode) {
    std::string out = to_lower_ascii(trim_ascii(mode));
    std::replace(out.begin(), out.end(), '_', '-');
    if (out == "custom") return "self";
    return out;
}

std::string strip_parent_customization_blocks(std::string_view text) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kTags = {{
        {"<user_rules>", "</user_rules>"},
        {"<skills>", "</skills>"},
        {"<subagents>", "</subagents>"},
        {"<slash_commands>", "</slash_commands>"},
    }};
    std::string cur(text);
    for (const auto& [open_t, close_t] : kTags) {
        cur = strip_tag_pair(cur, open_t, close_t);
    }
    return cur;
}

bool is_compaction_request(const JsonValue& gemini_req) {
    const auto* contents = gemini_req.find("contents");
    if (!contents || !contents->is_array() || contents->as_array().empty()) return false;
    const auto& last = contents->as_array().back();
    if (!last.is_object()) return false;
    const auto* role = last.find("role");
    if (!role || !role->is_string() || role->as_string_view() != "user") return false;
    const auto* parts = last.find("parts");
    if (!parts || !parts->is_array() || parts->as_array().empty()) return false;

    std::string joined;
    for (const auto& p : parts->as_array()) {
        if (!p.is_object()) return false;
        if (p.find("thought") && p.find("thought")->as_bool()) return false;
        if (p.find("thoughtSignature") && !p.find("thoughtSignature")->as_string_view().empty()) return false;
        if (p.contains("inlineData") || p.contains("fileData") ||
            p.contains("functionCall") || p.contains("functionResponse")) {
            return false;
        }
        if (const auto* t = p.find("text"); t && t->is_string()) {
            if (!joined.empty()) joined.push_back('\n');
            joined += t->as_string_view();
        }
    }

    std::string text = collapse_whitespace(joined);
    auto contains_all = [&](std::initializer_list<std::string_view> items) {
        for (auto s : items) {
            if (text.find(s) == std::string::npos) return false;
        }
        return true;
    };

    bool legacy =
        text.starts_with("You have been working on the task described above but have not yet completed it. Write a continuation summary that will allow you (or another instance of yourself) to resume work efficiently in a future context window where the full conversation history will NOT be available") &&
        contains_all({"Do not call any tools, simply just provide the summary based on the information available in the current context window.",
                      "1. **Task Overview**", "2. **Progress**", "3. **Key Findings**",
                      "4. **Active Context**", "5. **Next Steps**", "6. **Commitments & Constraints**"}) &&
        text.ends_with("Wrap your response in <summary></summary> tags.");

    bool session =
        text.starts_with("Your main task now is to generate a continuation summary of this session.") &&
        contains_all({"Another agent will read ONLY this summary to continue the work.",
                      "1. Outstanding User Requests", "2. User Knowledge", "3. Work Accomplished",
                      "4. Model Knowledge", "5. Files and Code", "6. Current Work and Next Steps"}) &&
        text.ends_with("Do not call any tools. You must respond directly with the summary without calling any tools or attempting further investigation.");

    return legacy || session;
}

RequestSignals extract_request_signals(const JsonValue& gemini_req) {
    RequestSignals sig;
    if (!gemini_req.is_object()) return sig;

    const auto* contents = gemini_req.find("contents");
    if (contents && contents->is_array()) {
        sig.message_count = static_cast<int>(contents->as_array().size());
    }
    sig.is_compaction = is_compaction_request(gemini_req);

    std::set<std::string, std::less<>> tool_names;
    if (const auto* tools = gemini_req.find("tools"); tools && tools->is_array()) {
        for (const auto& t : tools->as_array()) {
            if (!t.is_object()) continue;
            const auto* decls = t.find("functionDeclarations");
            if (!decls || !decls->is_array()) continue;
            if (!decls->as_array().empty()) sig.has_tools = true;
            for (const auto& d : decls->as_array()) {
                if (const auto* n = d.find("name"); n && n->is_string()) {
                    std::string low = to_lower_ascii(trim_ascii(n->as_string_view()));
                    if (!low.empty()) tool_names.insert(std::move(low));
                }
            }
        }
    }

    sig.subagent_mode = detect_subagent_mode(gemini_req, tool_names);

    int total_chars = 0;
    int media_count = 0;

    if (const auto* sys = effective_system_node(gemini_req)) {
        if (const auto* parts = sys->find("parts"); parts && parts->is_array()) {
            for (const auto& p : parts->as_array()) {
                inspect_part_recursive(p, 0, sig, total_chars, media_count);
                if (sig.system_preview.empty()) {
                    if (const auto* t = p.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                        sig.system_preview = truncate_preview(t->as_string_view(), 300);
                    }
                }
            }
        }
    }

    if (contents && contents->is_array()) {
        for (const auto& c : contents->as_array()) {
            if (!c.is_object()) continue;
            std::string role = c.find("role") ? c.find("role")->as_string() : "";
            bool is_user = role.empty() || iequals_ascii(role, "user");
            if (const auto* parts = c.find("parts"); parts && parts->is_array()) {
                for (const auto& p : parts->as_array()) {
                    inspect_part_recursive(p, 0, sig, total_chars, media_count);
                    if (is_user) {
                        if (const auto* t = p.find("text"); t && t->is_string() && !t->as_string_view().empty()) {
                            sig.last_user_preview = truncate_preview(t->as_string_view(), 300);
                        }
                    }
                }
            }
        }
    }

    if (total_chars > 0) {
        sig.approx_input_tokens = std::max(1, total_chars / 4);
    }
    sig.approx_input_tokens += media_count * 1024;
    return sig;
}

}  // namespace agycm
