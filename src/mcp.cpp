// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/mcp.hpp"

#include "agycm/http_client.hpp"
#include "agycm/json.hpp"

#include <iostream>
#include <string>

namespace agycm {

namespace {

void write_mcp_response(const JsonValue& msg) {
    std::cout << msg.dump() << '\n' << std::flush;
}

JsonValue make_tool_result(const JsonValue& data, bool is_error = false) {
    return JsonValue::object({
        {"content", JsonValue::array({
            JsonValue::object({{"type", "text"}, {"text", data.dump(2)}}),
        })},
        {"isError", is_error},
    });
}

JsonValue build_tools_list() {
    auto empty_schema = []() {
        return JsonValue::object({{"type", "object"}, {"properties", JsonValue::object()}});
    };
    return JsonValue::object({
        {"tools", JsonValue::array({
            JsonValue::object({
                {"name", "cm_status"},
                {"description", "Inspect live gateway status, endpoint, uptime, and request telemetry."},
                {"inputSchema", empty_schema()},
            }),
            JsonValue::object({
                {"name", "cm_models"},
                {"description", "List all configured OpenAI/Anthropic-compatible providers and models (redacted)."},
                {"inputSchema", empty_schema()},
            }),
            JsonValue::object({
                {"name", "cm_subagent_routes"},
                {"description", "Inspect subagent routing settings including forceAllSubagents, defaultModel, CloudCode interception, and per-mode overrides."},
                {"inputSchema", empty_schema()},
            }),
        })},
    });
}

}  // namespace

int run_mcp_stdio_server(const ConfigStore& store) {
    HttpClient client;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        auto parsed = parse_json(line);
        if (!parsed || !parsed->is_object()) continue;

        const JsonValue* id = parsed->find("id");
        std::string method = parsed->find("method") ? parsed->find("method")->as_string() : "";
        if (method.starts_with("notifications/")) continue;

        JsonValue resp = JsonValue::object({{"jsonrpc", "2.0"}});
        if (id) resp.set("id", *id);

        if (method == "initialize") {
            resp.set("result", JsonValue::object({
                {"protocolVersion", "2024-11-05"},
                {"capabilities", JsonValue::object({{"tools", JsonValue::object()}})},
                {"serverInfo", JsonValue::object({
                    {"name", std::string(kAppName)},
                    {"version", std::string(kAppVersion)},
                })},
            }));
        } else if (method == "tools/list") {
            resp.set("result", build_tools_list());
        } else if (method == "tools/call") {
            Config cfg = store.get();
            std::string tool_name;
            if (const auto* params = parsed->find("params"); params && params->is_object() && params->find("name")) {
                tool_name = params->find("name")->as_string();
            }

            if (tool_name == "cm_status") {
                HttpClientOptions opts;
                opts.connect_timeout_sec = 2;
                opts.read_timeout_sec = 3;
                auto r = client.request("GET", cfg.endpoint_base() + "/api/v1/overview", {}, "", opts);
                if (r && r->status == 200) {
                    auto j = parse_json(r->body);
                    resp.set("result", make_tool_result(j ? *j : JsonValue::object({{"raw", r->body}})));
                } else {
                    resp.set("result", make_tool_result(JsonValue::object({
                        {"online", false},
                        {"endpoint", cfg.endpoint_base()},
                        {"error", r ? ("HTTP " + std::to_string(r->status)) : r.error()},
                    })));
                }
            } else if (tool_name == "cm_models") {
                JsonArray list;
                for (const auto& p : cfg.providers) {
                    for (const auto& m : p.models) {
                        list.push_back(JsonValue::object({
                            {"ref", p.id + "/" + m.id},
                            {"provider", p.id},
                            {"api", std::string(dialect_to_string(p.api))},
                            {"modelId", m.id},
                            {"name", m.name.empty() ? m.id : m.name},
                            {"enabled", p.enabled && m.enabled},
                            {"reasoning", m.reasoning},
                            {"supportsImages", m.supports_images},
                            {"contextWindow", m.context_window},
                        }));
                    }
                }
                resp.set("result", make_tool_result(JsonValue::object({{"models", std::move(list)}})));
            } else if (tool_name == "cm_subagent_routes") {
                auto full = config_to_json(cfg, true);
                resp.set("result", make_tool_result(full["routing"]["subagents"]));
            } else {
                resp.set("result", make_tool_result(JsonValue::object({{"error", "unknown tool: " + tool_name}}), true));
            }
        } else {
            resp.set("error", JsonValue::object({{"code", -32601}, {"message", "method not found: " + method}}));
        }

        write_mcp_response(resp);
    }
    return 0;
}

}  // namespace agycm
