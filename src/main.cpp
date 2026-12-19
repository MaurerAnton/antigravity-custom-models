// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/config.hpp"
#include "agycm/http_client.hpp"
#include "agycm/http_types.hpp"
#include "agycm/integrator.hpp"
#include "agycm/mcp.hpp"
#include "agycm/server.hpp"

#include <atomic>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_stop_requested{false};

void handle_signal(int) {
    g_stop_requested.store(true);
}

void print_usage() {
    std::println(R"(antigravity-custom-models v{} — Modern C++26 OpenAI/Anthropic gateway & subagent router for Google Antigravity

Usage:
  agy-custom-models serve [--config PATH] [--host 127.0.0.1] [--port 24190]
  agy-custom-models install [--config PATH] [--no-plugin] [--no-service]
  agy-custom-models uninstall [--config PATH]
  agy-custom-models sync [--remove] [--config PATH] [--json]
  agy-custom-models install-plugin [--dir PATH] [--config PATH]
  agy-custom-models presets [--json]
  agy-custom-models add-provider --id ID --api DIALECT --base-url URL
      [--api-key KEY | --api-key-env VAR | --api-key-file PATH] --model MODEL_ID [--name NAME]
      [--context TOKENS] [--max-output TOKENS] [--default-effort LEVEL] [--max-rpm N]
      [--reasoning] [--images] [--preserve-reasoning] [--sync] [--config PATH]
  agy-custom-models subagents [--force-all on|off] [--model REF] [--effort LEVEL]
      [--mode MODE --mode-model REF] [--cloudcode on|off] [--bridge on|off]
      [--config PATH] [--json]
  agy-custom-models reset-failover [--config PATH] [--json]
  agy-custom-models status [--config PATH] [--json]
  agy-custom-models doctor [--config PATH] [--json]
  agy-custom-models mcp [--config PATH]

Dialects: openai-compatible | openai-responses | anthropic-messages
License:  AGPL-3.0-only)", agycm::kAppVersion);
}

std::filesystem::path self_executable_path(const char* argv0) {
    std::error_code ec;
    auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !exe.empty()) return exe;
    return std::filesystem::absolute(argv0 ? argv0 : "agy-custom-models", ec);
}

bool parse_bool_arg(std::string_view v) {
    std::string l = agycm::to_lower_ascii(agycm::trim_ascii(v));
    return l == "1" || l == "true" || l == "on" || l == "yes";
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);

    std::vector<std::string_view> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);

    if (args.empty() || args[0] == "-h" || args[0] == "--help" || args[0] == "help") {
        print_usage();
        return 0;
    }

    std::string_view cmd = args[0];
    std::filesystem::path config_path = agycm::default_config_path();
    bool want_json = false;

    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--config" && i + 1 < args.size()) {
            config_path = std::filesystem::path(args[++i]);
        } else if (args[i] == "--json") {
            want_json = true;
        }
    }

    agycm::ConfigStore store(config_path);
    if (auto loaded = store.load(); !loaded) {
        std::println(stderr, "Error loading config: {}", loaded.error());
        return 1;
    }

    if (cmd == "mcp") {
        return agycm::run_mcp_stdio_server(store);
    }

    if (cmd == "presets") {
        auto presets = agycm::builtin_presets();
        if (want_json) {
            agycm::JsonArray arr;
            for (const auto& p : presets) {
                arr.push_back(agycm::JsonValue::object({
                    {"id", p.id},
                    {"name", p.name},
                    {"api", std::string(agycm::dialect_to_string(p.api))},
                    {"baseUrl", p.base_url},
                    {"apiKeyEnv", p.api_key_env},
                    {"defaultModel", p.default_model},
                }));
            }
            std::println("{}", agycm::JsonValue::object({{"presets", std::move(arr)}}).dump(2));
        } else {
            for (const auto& p : presets) {
                std::println("{:<20} {:<20} {}", p.id, agycm::dialect_to_string(p.api), p.base_url);
            }
        }
        return 0;
    }

    if (cmd == "serve") {
        auto cfg = store.get();
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--host" && i + 1 < args.size()) {
                cfg.server.host = std::string(args[++i]);
            } else if (args[i] == "--port" && i + 1 < args.size()) {
                cfg.server.port = static_cast<std::uint16_t>(std::stoi(std::string(args[++i])));
            }
        }
        // Save default config if file does not exist yet
        std::error_code ec;
        if (!std::filesystem::exists(config_path, ec)) {
            if (auto r = store.save(cfg); !r) {
                std::println(stderr, "Warning: could not initialize config file: {}", r.error());
            }
        }

        agycm::GatewayServer server(store, config_path.parent_path() / "certs");
        if (auto started = server.start(); !started) {
            std::println(stderr, "Failed to start gateway: {}", started.error());
            return 1;
        }

        std::signal(SIGINT, handle_signal);
        std::signal(SIGTERM, handle_signal);

        std::println("antigravity-custom-models v{} listening on {}:{}",
                     agycm::kAppVersion, cfg.server.host, server.bound_port());
        std::println("Control panel: http://{}:{}/ui", cfg.server.host, server.bound_port());

        while (!g_stop_requested.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        server.stop();
        std::println("Gateway stopped cleanly.");
        return 0;
    }

    if (cmd == "add-provider") {
        agycm::ProviderConfig prov;
        agycm::ModelConfig model;
        bool do_sync = false;
        bool explicit_ctx = false;
        bool explicit_max_out = false;
        bool explicit_reasoning = false;
        bool explicit_images = false;
        std::string explicit_default_effort;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--id" && i + 1 < args.size()) prov.id = std::string(args[++i]);
            else if (args[i] == "--name" && i + 1 < args.size()) model.name = std::string(args[++i]);
            else if (args[i] == "--api" && i + 1 < args.size()) prov.api = agycm::dialect_from_string(args[++i]);
            else if (args[i] == "--base-url" && i + 1 < args.size()) prov.base_url = std::string(args[++i]);
            else if (args[i] == "--api-key" && i + 1 < args.size()) prov.api_key = std::string(args[++i]);
            else if (args[i] == "--api-key-env" && i + 1 < args.size()) prov.api_key_env = std::string(args[++i]);
            else if (args[i] == "--api-key-file" && i + 1 < args.size()) {
                std::filesystem::path kf(args[++i]);
                std::ifstream ifs(kf, std::ios::binary);
                if (!ifs) {
                    std::println(stderr, "Error: failed to open api-key-file: {}", kf.string());
                    return 1;
                }
                std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                prov.api_key = agycm::trim_ascii(raw);
            }
            else if (args[i] == "--model" && i + 1 < args.size()) model.id = std::string(args[++i]);
            else if (args[i] == "--alias" && i + 1 < args.size()) model.alias = std::string(args[++i]);
            else if (args[i] == "--context" && i + 1 < args.size()) {
                model.context_window = std::stoi(std::string(args[++i]));
                explicit_ctx = true;
            } else if (args[i] == "--max-output" && i + 1 < args.size()) {
                model.max_output_tokens = std::stoi(std::string(args[++i]));
                model.default_max_output = model.max_output_tokens;
                explicit_max_out = true;
            } else if (args[i] == "--default-effort" && i + 1 < args.size()) {
                explicit_default_effort = agycm::to_lower_ascii(agycm::trim_ascii(args[++i]));
            } else if (args[i] == "--max-rpm" && i + 1 < args.size()) {
                prov.max_rpm = std::max(0, std::stoi(std::string(args[++i])));
            } else if (args[i] == "--preserve-reasoning") {
                prov.preserve_reasoning = true;
            } else if (args[i] == "--reasoning") {
                model.reasoning = true;
                model.thinking.efforts = {"low", "medium", "high"};
                explicit_reasoning = true;
            } else if (args[i] == "--images") {
                model.supports_images = true;
                explicit_images = true;
            } else if (args[i] == "--sync") {
                do_sync = true;
            }
        }
        if (prov.id.empty() || prov.base_url.empty()) {
            std::println(stderr, "Error: --id and --base-url are required");
            return 1;
        }
        prov.name = prov.id;
        if (prov.is_deepseek() || prov.is_refuseless() || prov.is_koicompute()) prov.preserve_reasoning = true;
        if (!model.id.empty()) {
            if (model.name.empty()) model.name = model.id;
            agycm::ModelConfig defaults = model;
            agycm::apply_known_model_defaults(prov, defaults);
            if (!explicit_ctx) model.context_window = defaults.context_window;
            if (!explicit_max_out) {
                model.max_output_tokens = defaults.max_output_tokens;
                model.default_max_output = defaults.default_max_output;
            }
            if (!explicit_reasoning) {
                model.reasoning = defaults.reasoning;
                model.thinking = defaults.thinking;
            } else if (!defaults.thinking.efforts.empty()) {
                model.thinking = defaults.thinking;
            }
            if (!explicit_default_effort.empty()) {
                model.thinking.default_level = explicit_default_effort;
            }
            if (!explicit_images) model.supports_images = defaults.supports_images;
            prov.models.push_back(model);
        }

        auto cfg = store.get();
        bool merged = false;
        for (auto& existing : cfg.providers) {
            if (existing.id == prov.id) {
                existing.api = prov.api;
                existing.base_url = prov.base_url;
                if (prov.preserve_reasoning) existing.preserve_reasoning = true;
                if (prov.max_rpm > 0) existing.max_rpm = prov.max_rpm;
                if (!prov.api_key.empty()) existing.api_key = prov.api_key;
                if (!prov.api_key_env.empty()) existing.api_key_env = prov.api_key_env;
                if (!model.id.empty()) {
                    bool replaced = false;
                    for (auto& em : existing.models) {
                        if (em.id == model.id) {
                            em = model;
                            replaced = true;
                            break;
                        }
                    }
                    if (!replaced) existing.models.push_back(model);
                }
                merged = true;
                break;
            }
        }
        if (!merged) cfg.providers.push_back(std::move(prov));
        if (auto saved = store.save(cfg); !saved) {
            std::println(stderr, "Error saving config: {}", saved.error());
            return 1;
        }
        if (do_sync) {
            if (auto rep = agycm::apply_antigravity_sync(store.get(), config_path.parent_path()); !rep) {
                std::println(stderr, "Sync error: {}", rep.error());
                return 1;
            }
        }
        if (want_json) {
            std::println("{}", agycm::JsonValue::object({{"ok", true}, {"config", agycm::config_to_json(store.get(), true)}}).dump(2));
        } else {
            std::println("Saved provider configuration to {}", config_path.string());
        }
        return 0;
    }

    if (cmd == "subagents") {
        auto cfg = store.get();
        bool changed = false;
        std::string mode_key;
        std::string mode_model;
        std::string mode_effort;

        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--force-all" && i + 1 < args.size()) {
                cfg.routing.subagents.force_all_subagents = parse_bool_arg(args[++i]);
                changed = true;
            } else if (args[i] == "--model" && i + 1 < args.size()) {
                cfg.routing.subagents.default_model = std::string(args[++i]);
                changed = true;
            } else if (args[i] == "--effort" && i + 1 < args.size()) {
                cfg.routing.subagents.default_effort = std::string(args[++i]);
                changed = true;
            } else if (args[i] == "--cloudcode" && i + 1 < args.size()) {
                cfg.routing.subagents.intercept_cloudcode_subagents = parse_bool_arg(args[++i]);
                changed = true;
            } else if (args[i] == "--bridge" && i + 1 < args.size()) {
                cfg.routing.subagents.inject_invoke_subagent_bridge = parse_bool_arg(args[++i]);
                changed = true;
            } else if (args[i] == "--mode" && i + 1 < args.size()) {
                mode_key = std::string(args[++i]);
            } else if (args[i] == "--mode-model" && i + 1 < args.size()) {
                mode_model = std::string(args[++i]);
                changed = true;
            } else if (args[i] == "--mode-effort" && i + 1 < args.size()) {
                mode_effort = std::string(args[++i]);
                changed = true;
            }
        }
        if (!mode_key.empty() && (!mode_model.empty() || !mode_effort.empty())) {
            cfg.routing.subagents.per_mode[mode_key] = agycm::SubagentRouteEntry{
                .model = mode_model,
                .effort = mode_effort,
            };
        }
        if (changed) {
            if (auto saved = store.save(cfg); !saved) {
                std::println(stderr, "Error saving config: {}", saved.error());
                return 1;
            }
        }
        auto j = agycm::config_to_json(store.get(), true)["routing"]["subagents"];
        if (want_json) {
            std::println("{}", j.dump(2));
        } else {
            const auto& s = store.get().routing.subagents;
            std::println("Force ALL subagents to custom model : {}", s.force_all_subagents ? "ON" : "OFF");
            std::println("Default subagent model              : {}", s.default_model.empty() ? "(first enabled model)" : s.default_model);
            std::println("Default subagent effort             : {}", s.default_effort.empty() ? "(model default)" : s.default_effort);
            std::println("Intercept CloudCode subagents       : {}", s.intercept_cloudcode_subagents ? "ON" : "OFF");
            std::println("invoke_subagent bridge              : {}", s.inject_invoke_subagent_bridge ? "ON" : "OFF");
            for (const auto& [m, e] : s.per_mode) {
                std::println("  override [{:<15}] -> model={} effort={}", m, e.model, e.effort);
            }
        }
        return 0;
    }

    if (cmd == "sync") {
        bool remove = false;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--remove") remove = true;
        }
        auto rep = remove ? agycm::remove_antigravity_sync(store.get(), config_path.parent_path())
                          : agycm::apply_antigravity_sync(store.get(), config_path.parent_path());
        if (!rep) {
            std::println(stderr, "Sync failed: {}", rep.error());
            return 1;
        }
        if (want_json) {
            std::println("{}", agycm::sync_report_to_json(*rep).dump(2));
        } else {
            std::println("Antigravity sync {}: desktopHook={} env={}",
                         remove ? "removed" : "applied",
                         rep->desktop_hook_installed ? "installed" : "off",
                         rep->env_script_path);
        }
        return 0;
    }

    if (cmd == "install-plugin") {
        std::filesystem::path pdir = agycm::default_plugin_install_dir();
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--dir" && i + 1 < args.size()) pdir = std::filesystem::path(args[++i]);
        }
        auto res = agycm::install_antigravity_plugin(store.get(), self_executable_path(argv[0]), pdir);
        if (!res) {
            std::println(stderr, "Plugin install failed: {}", res.error());
            return 1;
        }
        std::println("Installed Antigravity plugin to {}", res->string());
        return 0;
    }

    if (cmd == "install") {
        bool do_plugin = true;
        bool do_service = true;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--no-plugin") do_plugin = false;
            else if (args[i] == "--no-service") do_service = false;
        }
        if (auto saved = store.save(store.get()); !saved) {
            std::println(stderr, "Config init failed: {}", saved.error());
            return 1;
        }
        auto exe = self_executable_path(argv[0]);
        if (do_plugin) {
            auto pres = agycm::install_antigravity_plugin(store.get(), exe);
            if (!pres) {
                std::println(stderr, "Plugin install error: {}", pres.error());
                return 1;
            }
            std::println("Installed Antigravity Sidecar plugin: {}", pres->string());
        }
        if (do_service) {
            auto sres = agycm::write_systemd_user_service(exe, config_path);
            if (!sres) {
                std::println(stderr, "Warning: systemd unit write failed: {}", sres.error());
            } else {
                std::println("Wrote systemd user unit: {}", sres->string());
            }
        }
        auto sync = agycm::apply_antigravity_sync(store.get(), config_path.parent_path());
        if (!sync) {
            std::println(stderr, "Sync error: {}", sync.error());
            return 1;
        }
        std::println("Applied Antigravity env hook: {}", sync->env_script_path);
        std::println("Local CA bundle: {}", sync->ca_bundle_path);
        return 0;
    }

    if (cmd == "uninstall") {
        auto sync = agycm::remove_antigravity_sync(store.get(), config_path.parent_path());
        std::error_code ec;
        std::filesystem::remove_all(agycm::default_plugin_install_dir(), ec);
        std::filesystem::remove(agycm::default_systemd_unit_path(), ec);
        std::println("Removed Antigravity hooks, plugin, and systemd user unit.");
        return sync ? 0 : 1;
    }

    if (cmd == "reset-failover") {
        auto cfg = store.get();
        agycm::HttpClient client;
        agycm::HttpClientOptions copts;
        copts.connect_timeout_sec = 2;
        copts.read_timeout_sec = 5;
        auto r = client.request("POST", cfg.endpoint_base() + "/api/v1/failover/reset",
                                {{"Content-Type", "application/json"}}, "{}", copts);
        bool ok = r && r->status == 200;
        if (want_json) {
            std::println("{}", agycm::JsonValue::object({
                {"ok", ok},
                {"endpoint", cfg.endpoint_base()},
                {"error", ok ? "" : (r ? ("HTTP " + std::to_string(r->status)) : r.error())},
            }).dump(2));
        } else if (ok) {
            std::println("Reset provider circuit breakers & balance failover on {}", cfg.endpoint_base());
        } else {
            std::println(stderr, "Failed to reset failover on {}: {}",
                         cfg.endpoint_base(), r ? ("HTTP " + std::to_string(r->status)) : r.error());
        }
        return ok ? 0 : 1;
    }

    if (cmd == "status" || cmd == "doctor") {
        auto cfg = store.get();
        agycm::HttpClient client;
        agycm::HttpClientOptions copts;
        copts.connect_timeout_sec = 2;
        copts.read_timeout_sec = 3;
        auto health = client.request("GET", cfg.endpoint_base() + "/api/v1/overview", {}, "", copts);
        bool online = health && health->status == 200;

        agycm::JsonValue report = agycm::JsonValue::object({
            {"version", std::string(agycm::kAppVersion)},
            {"configPath", config_path.string()},
            {"endpoint", cfg.endpoint_base()},
            {"gatewayOnline", online},
            {"providerCount", static_cast<int>(cfg.providers.size())},
            {"forceAllSubagents", cfg.routing.subagents.force_all_subagents},
            {"defaultSubagentModel", cfg.routing.subagents.default_model},
            {"pluginDir", agycm::default_plugin_install_dir().string()},
            {"pluginInstalled", std::filesystem::exists(agycm::default_plugin_install_dir() / "plugin.json")},
        });
        std::optional<agycm::JsonValue> ov_opt;
        if (online) {
            if (auto ov = agycm::parse_json(health->body); ov) {
                ov_opt = *ov;
                report.set("overview", *ov);
            }
        }
        if (want_json) {
            std::println("{}", report.dump(2));
        } else {
            std::println("Gateway : {} ({})", online ? "ONLINE" : "OFFLINE", cfg.endpoint_base());
            std::println("Config  : {}", config_path.string());
            std::println("Plugin  : {} ({})",
                         std::filesystem::exists(agycm::default_plugin_install_dir() / "plugin.json") ? "installed" : "not installed",
                         agycm::default_plugin_install_dir().string());
            std::println("Subagents force-all : {} (model: {})",
                         cfg.routing.subagents.force_all_subagents ? "ON" : "OFF",
                         cfg.routing.subagents.default_model.empty() ? "(default)" : cfg.routing.subagents.default_model);
            if (ov_opt && ov_opt->is_object()) {
                if (const auto* srpm = ov_opt->find("subagentRpm"); srpm && srpm->is_object()) {
                    auto d = [&](const char* k) { return srpm->find(k) ? srpm->find(k)->as_double() : 0.0; };
                    auto n = [&](const char* k) { return srpm->find(k) ? srpm->find(k)->as_int() : std::int64_t{0}; };
                    std::println("Subagent API req/min: 1m={:.2f} ({}) | 5m={:.2f} ({}) | 15m={:.2f} ({}) | 60m={:.2f} | session avg={:.2f} (total {})",
                                 d("last1m"), n("last1mCount"), d("last5m"), n("last5mCount"),
                                 d("last15m"), n("last15mCount"), d("last60m"), d("sessionAvg"), n("totalCount"));
                }
                if (const auto* pq = ov_opt->find("providerQueues"); pq && pq->is_object() && !pq->as_object().empty()) {
                    std::println("Provider RPM queues :");
                    for (const auto& [pid, qv] : pq->as_object()) {
                        if (!qv.is_object()) continue;
                        auto qi = [&](const char* k) { return qv.find(k) ? qv.find(k)->as_int() : std::int64_t{0}; };
                        std::println("  [{:<12}] {}/{} in 60s window | queued={} | totalWaits={} (avg {} ms)",
                                     pid, qi("windowCount"), qi("maxRpm"), qi("queued"), qi("totalWaits"), qi("avgWaitMs"));
                    }
                }
                if (const auto* bf = ov_opt->find("balanceFailover"); bf && bf->is_object()) {
                    bool active = bf->find("active") && bf->find("active")->as_bool();
                    std::int64_t fb_cnt = bf->find("failoverRequests") ? bf->find("failoverRequests")->as_int() : 0;
                    std::println("Balance failover    : {} (served {} failover requests)", active ? "ACTIVE" : "standby", fb_cnt);
                    if (const auto* arr = bf->find("exhaustedProviders"); arr && arr->is_array()) {
                        for (const auto& item : arr->as_array()) {
                            if (!item.is_object()) continue;
                            std::string pid = item.find("providerId") ? item.find("providerId")->as_string() : "";
                            std::string sw = item.find("switchedToRef") ? item.find("switchedToRef")->as_string() : "";
                            std::println("  exhausted [{}] -> switched directly to {}", pid, sw.empty() ? "(fallback)" : sw);
                        }
                    }
                }
            }
        }
        return 0;
    }

    std::println(stderr, "Unknown command: {}", cmd);
    print_usage();
    return 1;
}
