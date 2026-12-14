// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/json.hpp"

#include <string>
#include <string_view>

namespace agycm {

struct RequestSignals {
    bool has_image = false;
    bool has_video = false;
    bool has_tools = false;
    bool is_compaction = false;
    std::string subagent_mode;  // empty = main/parent turn; otherwise canonical mode key
    int message_count = 0;
    int approx_input_tokens = 0;
    std::string system_preview;
    std::string last_user_preview;

    [[nodiscard]] bool is_subagent() const noexcept { return !subagent_mode.empty(); }
};

[[nodiscard]] std::string normalize_subagent_mode(std::string_view mode);
[[nodiscard]] std::string strip_parent_customization_blocks(std::string_view text);
[[nodiscard]] bool is_compaction_request(const JsonValue& gemini_req);
[[nodiscard]] RequestSignals extract_request_signals(const JsonValue& gemini_req);

}  // namespace agycm
