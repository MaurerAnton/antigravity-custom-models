// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/signals.hpp"
#include "test_framework.hpp"

using namespace agycm;

namespace {

JsonValue make_req(std::string_view sys, std::string_view user, std::initializer_list<std::string_view> tools = {}) {
    JsonValue req = JsonValue::object();
    if (!sys.empty()) {
        req.set("systemInstruction", JsonValue::object({
            {"parts", JsonValue::array({JsonValue::object({{"text", std::string(sys)}})})},
        }));
    }
    if (!user.empty()) {
        req.set("contents", JsonValue::array({
            JsonValue::object({
                {"role", "user"},
                {"parts", JsonValue::array({JsonValue::object({{"text", std::string(user)}})})},
            }),
        }));
    }
    if (tools.size() > 0) {
        JsonArray decls;
        for (auto t : tools) decls.push_back(JsonValue::object({{"name", std::string(t)}}));
        req.set("tools", JsonValue::array({JsonValue::object({{"functionDeclarations", std::move(decls)}})}));
    }
    return req;
}

}  // namespace

AGYCM_TEST(detects_all_subagent_modes) {
    REQUIRE_EQ(extract_request_signals(make_req("You are a research subagent.", "Inspect repo")).subagent_mode, "research");
    REQUIRE_EQ(extract_request_signals(make_req("You are a browser subagent.", "Click login")).subagent_mode, "browser");
    REQUIRE_EQ(extract_request_signals(make_req("", "Navigate", {"webview_browser"})).subagent_mode, "browser");
    REQUIRE_EQ(extract_request_signals(make_req("", "Draw icon", {"generate_image_call"})).subagent_mode, "image-generator");
    REQUIRE_EQ(extract_request_signals(make_req("<swarm_worker>Task A</swarm_worker>", "Run")).subagent_mode, "swarm");
    REQUIRE_EQ(extract_request_signals(make_req("You have just started. You are @worker-1", "Go")).subagent_mode, "swarm");
    REQUIRE_EQ(extract_request_signals(make_req("You are Antigravity.\n<subagent_reminder>Child</subagent_reminder>", "Do work")).subagent_mode, "self");
    REQUIRE_EQ(extract_request_signals(make_req("You are a workflow agent.", "Execute", {"finish"})).subagent_mode, "run-workflow");
    REQUIRE_EQ(extract_request_signals(make_req("<boost>Deep review</boost>", "Audit")).subagent_mode, "boost");
    REQUIRE_EQ(extract_request_signals(make_req("You are a teamwork worker.", "Step 1")).subagent_mode, "teamwork");
    REQUIRE_EQ(extract_request_signals(make_req("You are a find-skills subagent.", "Search")).subagent_mode, "find-skills");
    REQUIRE_EQ(extract_request_signals(make_req("You are a custom database subagent.", "Check", {"send_message"})).subagent_mode, "custom");
}

AGYCM_TEST(guards_main_antigravity_parent_from_false_positives) {
    std::string main_sys = R"(You are Antigravity, an AI coding assistant.
<user_rules>When delegating use [subagent:self] or research subagent.</user_rules>
<skills>browser subagent and image-generator subagent docs</skills>
<subagents>research, browser, self, swarm</subagents>
<slash_commands>/boost /teamwork /find-skills</slash_commands>)";

    REQUIRE_EQ(extract_request_signals(make_req(main_sys, "Explain what research subagent and deepcoder do.")).subagent_mode, "");
    REQUIRE_EQ(extract_request_signals(make_req("You are Antigravity.", "Hi", {"swarm", "finish"})).subagent_mode, "");
    REQUIRE_EQ(extract_request_signals(make_req("You are a Slack assistant.", "Post hi", {"send_message"})).subagent_mode, "");
}

AGYCM_TEST(detects_compaction_and_media_signals) {
    std::string session_comp =
        "Your main task now is to generate a continuation summary of this session. "
        "Another agent will read ONLY this summary to continue the work. "
        "1. Outstanding User Requests 2. User Knowledge 3. Work Accomplished "
        "4. Model Knowledge 5. Files and Code 6. Current Work and Next Steps "
        "Do not call any tools. You must respond directly with the summary without calling any tools or attempting further investigation.";
    auto sig = extract_request_signals(make_req("You are Antigravity.", session_comp));
    REQUIRE(sig.is_compaction);
    REQUIRE(!sig.is_subagent());

    JsonValue img_req = JsonValue::object({
        {"contents", JsonValue::array({
            JsonValue::object({
                {"role", "user"},
                {"parts", JsonValue::array({
                    JsonValue::object({{"inlineData", JsonValue::object({{"mimeType", "image/png"}, {"data", "AAAA"}})}}),
                })},
            }),
        })},
    });
    auto isig = extract_request_signals(img_req);
    REQUIRE(isig.has_image);
    REQUIRE(isig.approx_input_tokens >= 1024);
}

int main() { return agycm::test::run_all(); }
