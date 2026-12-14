// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/config.hpp"

namespace agycm {

// Runs a strictly read-only stdio JSON-RPC 2.0 MCP server exposing
// cm_status, cm_models, and cm_subagent_routes.
int run_mcp_stdio_server(const ConfigStore& store);

}  // namespace agycm
