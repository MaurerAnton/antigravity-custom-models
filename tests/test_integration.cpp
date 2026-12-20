// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/config.hpp"
#include "agycm/http_client.hpp"
#include "agycm/server.hpp"
#include "test_framework.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <filesystem>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace agycm;

namespace {

// Minimal loopback HTTP/1.1 mock server for hermetic end-to-end tests
class MockUpstreamServer {
public:
    using Handler = std::function<HttpResponse(const HttpRequest&)>;

    explicit MockUpstreamServer(Handler h) : handler_(std::move(h)) {}
    ~MockUpstreamServer() { stop(); }

    std::uint16_t start() {
        fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int opt = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        REQUIRE(::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        socklen_t len = sizeof(addr);
        REQUIRE(::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);
        REQUIRE(::listen(fd_, 32) == 0);
        running_.store(true);
        th_ = std::thread([this]() { loop(); });
        return port_;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (fd_ >= 0) {
            ::shutdown(fd_, SHUT_RDWR);
            ::close(fd_);
            fd_ = -1;
        }
        if (th_.joinable()) th_.join();
    }

    std::string base_url() const { return "http://127.0.0.1:" + std::to_string(port_); }

private:
    Handler handler_;
    int fd_ = -1;
    std::uint16_t port_ = 0;
    std::atomic<bool> running_{false};
    std::thread th_;

    void loop() {
        while (running_.load()) {
            pollfd pfd{fd_, POLLIN, 0};
            if (::poll(&pfd, 1, 100) <= 0) continue;
            int cfd = ::accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
            if (cfd < 0) continue;
            handle_conn(cfd);
            ::close(cfd);
        }
    }

    void handle_conn(int cfd) {
        std::string buf;
        char tmp[8192];
        while (buf.find("\r\n\r\n") == std::string::npos) {
            ssize_t n = ::recv(cfd, tmp, sizeof(tmp), 0);
            if (n <= 0) return;
            buf.append(tmp, static_cast<std::size_t>(n));
        }
        auto hdr_end = buf.find("\r\n\r\n");
        std::string_view hdr(buf.data(), hdr_end);
        auto first = hdr.find("\r\n");
        std::string_view line = hdr.substr(0, first);
        auto sp1 = line.find(' ');
        auto sp2 = line.find(' ', sp1 + 1);

        HttpRequest req;
        req.method = std::string(line.substr(0, sp1));
        req.target = std::string(line.substr(sp1 + 1, sp2 - sp1 - 1));
        if (auto q = req.target.find('?'); q != std::string::npos) {
            req.path = req.target.substr(0, q);
            req.query = req.target.substr(q + 1);
        } else {
            req.path = req.target;
        }
        std::size_t pos = first + 2;
        std::size_t cl = 0;
        while (pos < hdr.size()) {
            auto next = hdr.find("\r\n", pos);
            std::string_view hl = (next == std::string_view::npos) ? hdr.substr(pos) : hdr.substr(pos, next - pos);
            if (auto c = hl.find(':'); c != std::string_view::npos) {
                std::string k = trim_ascii(hl.substr(0, c));
                std::string v = trim_ascii(hl.substr(c + 1));
                if (iequals_ascii(k, "content-length")) cl = static_cast<std::size_t>(std::stoul(v));
                req.headers.emplace(std::move(k), std::move(v));
            }
            if (next == std::string_view::npos) break;
            pos = next + 2;
        }
        req.body = buf.substr(hdr_end + 4);
        while (req.body.size() < cl) {
            ssize_t n = ::recv(cfd, tmp, sizeof(tmp), 0);
            if (n <= 0) break;
            req.body.append(tmp, static_cast<std::size_t>(n));
        }
        if (req.body.size() > cl) req.body.resize(cl);

        HttpResponse resp = handler_(req);
        std::string wire = "HTTP/1.1 " + std::to_string(resp.status) + " " +
                           std::string(http_reason_phrase(resp.status)) + "\r\n";
        for (const auto& [k, v] : resp.headers) {
            wire += k + ": " + v + "\r\n";
        }
        wire += "Content-Length: " + std::to_string(resp.body.size()) + "\r\nConnection: close\r\n\r\n";
        wire += resp.body;
        [[maybe_unused]] auto _ = ::send(cfd, wire.data(), wire.size(), MSG_NOSIGNAL);
    }
};

}  // namespace

AGYCM_TEST(end_to_end_openai_anthropic_cloudcode_and_force_all_subagents) {
    std::atomic<int> openai_hits{0};
    std::atomic<int> anthropic_hits{0};
    std::atomic<int> cloudcode_gen_hits{0};
    std::string last_anthropic_user_text;
    std::mutex capture_mu;

    // 1. Mock OpenAI-compatible SSE server
    MockUpstreamServer mock_openai([&](const HttpRequest& req) {
        openai_hits.fetch_add(1);
        HttpResponse r;
        if (req.path == "/v1/models") {
            set_header(r.headers, "Content-Type", "application/json");
            r.body = R"({"data":[{"id":"gpt-custom"}]})";
            return r;
        }
        set_header(r.headers, "Content-Type", "text/event-stream");
        r.body =
            "data: {\"id\":\"oai_1\",\"choices\":[{\"delta\":{\"content\":\"From OpenAI custom!\"}}]}\n\n"
            "data: {\"id\":\"oai_1\",\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":21,\"completion_tokens\":7}}\n\n"
            "data: [DONE]\n\n";
        return r;
    });
    mock_openai.start();

    // 2. Mock Anthropic-compatible SSE server
    MockUpstreamServer mock_anthropic([&](const HttpRequest& req) {
        anthropic_hits.fetch_add(1);
        if (auto p = parse_json(req.body); p && p->is_object()) {
            const auto& msgs = (*p)["messages"].as_array();
            if (!msgs.empty()) {
                std::scoped_lock lk(capture_mu);
                last_anthropic_user_text = msgs[0]["content"].as_array()[0]["text"].as_string();
            }
        }
        HttpResponse r;
        set_header(r.headers, "Content-Type", "text/event-stream");
        r.body =
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"anth_1\",\"usage\":{\"input_tokens\":30}}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"From Anthropic subagent!\"}}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":9}}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
        return r;
    });
    mock_anthropic.start();

    // 3. Mock Google CloudCode upstream server
    MockUpstreamServer mock_cloudcode([&](const HttpRequest& req) {
        HttpResponse r;
        if (req.path == "/v1internal:fetchAvailableModels") {
            set_header(r.headers, "Content-Type", "application/json");
            r.body = R"({"models":{"gemini-4-neon":{"model":"MODEL_PLACEHOLDER_M10","displayName":"Gemini 4 Neon"}},"agentModelSorts":[{"displayName":"Recommended","groups":[{"displayName":"Models","modelIds":["gemini-4-neon"]}]}]})";
            return r;
        }
        if (req.path == "/v1internal:listExperiments") {
            set_header(r.headers, "Content-Type", "application/json");
            r.body = R"({"flags":[]})";
            return r;
        }
        if (req.path == "/v1internal:streamGenerateContent") {
            cloudcode_gen_hits.fetch_add(1);
            set_header(r.headers, "Content-Type", "text/event-stream");
            // Native parent model emits invoke_subagent targeting an explicit custom model
            r.body =
                "data: {\"response\":{\"candidates\":[{\"index\":0,\"content\":{\"role\":\"model\",\"parts\":[{\"functionCall\":{\"id\":\"fc1\",\"name\":\"invoke_subagent\",\"args\":{\"TypeName\":\"custom\",\"Model\":\"mock-anthropic/claude-custom\",\"Prompt\":\"Audit crypto\"}}}]}}]},\"traceId\":\"\",\"metadata\":{}}\n\n";
            return r;
        }
        r.status = 404;
        r.body = "{}";
        return r;
    });
    mock_cloudcode.start();

    auto tmp_dir = std::filesystem::temp_directory_path() / ("agycm_it_" + random_hex(6));
    std::filesystem::create_directories(tmp_dir);

    ConfigStore store(tmp_dir / "config.json");
    Config cfg;
    cfg.server.host = "127.0.0.1";
    cfg.server.port = 0;  // ephemeral port
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "mock-anthropic/claude-custom";
    cfg.routing.subagents.intercept_cloudcode_subagents = true;
    cfg.routing.subagents.inject_invoke_subagent_bridge = true;

    ProviderConfig p_oai;
    p_oai.id = "mock-openai";
    p_oai.api = ApiDialect::OpenAIChat;
    p_oai.base_url = mock_openai.base_url() + "/v1";
    p_oai.api_key = "sk-secret-openai-123456";
    p_oai.models.push_back(ModelConfig{.id = "gpt-custom", .name = "GPT Custom"});

    ProviderConfig p_anth;
    p_anth.id = "mock-anthropic";
    p_anth.api = ApiDialect::AnthropicMessages;
    p_anth.base_url = mock_anthropic.base_url() + "/v1";
    p_anth.api_key = "sk-ant-secret-999999";
    p_anth.models.push_back(ModelConfig{.id = "claude-custom", .name = "Claude Custom"});

    cfg.providers = {p_oai, p_anth};
    REQUIRE(store.save(cfg).has_value());

    GatewayServer server(store, tmp_dir / "certs");
    server.set_cloudcode_upstream_override(mock_cloudcode.base_url());
    REQUIRE(server.start().has_value());
    std::string gw = "http://127.0.0.1:" + std::to_string(server.bound_port());

    HttpClient client;
    HttpClientOptions copts;
    copts.verify_tls = false;

    // A) Plain HTTP healthz AND multiplexed TLS healthz on the exact same port!
    auto h1 = client.request("GET", gw + "/healthz", {}, "", copts);
    REQUIRE(h1.has_value() && h1->status == 200);
    auto h_tls = client.request("GET", "https://127.0.0.1:" + std::to_string(server.bound_port()) + "/healthz", {}, "", copts);
    REQUIRE(h_tls.has_value() && h_tls->status == 200);

    // B) Direct OpenAI-compatible Gemini SSE streaming
    auto oai_resp = client.request(
        "POST", gw + "/v1beta/models/mock-openai/gpt-custom:streamGenerateContent?alt=sse",
        {{"Content-Type", "application/json"}},
        R"({"contents":[{"role":"user","parts":[{"text":"Hello"}]}]})", copts);
    REQUIRE(oai_resp.has_value() && oai_resp->status == 200);
    REQUIRE(oai_resp->body.find("From OpenAI custom!") != std::string::npos);
    REQUIRE_EQ(openai_hits.load(), 1);

    // C) CloudCode catalog injection (/v1internal:fetchAvailableModels)
    auto cat = client.request("POST", gw + "/v1internal:fetchAvailableModels",
                              {{"Content-Type", "application/json"}}, "{}", copts);
    REQUIRE(cat.has_value() && cat->status == 200);
    auto cat_j = parse_json(cat->body);
    REQUIRE(cat_j.has_value());
    REQUIRE((*cat_j)["models"].contains("byom/gpt-custom"));
    REQUIRE((*cat_j)["models"].contains("byom/claude-custom"));

    // D) CloudCode native parent model passes through AND rewrites invoke_subagent with tracking token
    auto native_parent = client.request(
        "POST", gw + "/v1internal:streamGenerateContent?alt=sse",
        {{"Content-Type", "application/json"}},
        R"({"model":"gemini-4-neon","request":{"sessionId":"parent-1","systemInstruction":{"parts":[{"text":"You are Antigravity."}]},"contents":[{"role":"user","parts":[{"text":"Spawn subagent"}]}]}})",
        copts);
    REQUIRE(native_parent.has_value() && native_parent->status == 200);
    REQUIRE_EQ(cloudcode_gen_hits.load(), 1);
    REQUIRE(native_parent->body.find("[agycm-route:") != std::string::npos);
    REQUIRE(native_parent->body.find("\"Model\":\"inherit\"") != std::string::npos);

    // Extract the issued [agycm-route:...] token and simulate the child's turn-1 CloudCode request
    auto mpos = native_parent->body.find("[agycm-route:");
    auto mend = native_parent->body.find(']', mpos);
    std::string marker = native_parent->body.substr(mpos, mend - mpos + 1);

    std::string child_body = JsonValue::object({
        {"model", "gemini-4-flash"},
        {"request", JsonValue::object({
            {"sessionId", "child-1"},
            {"systemInstruction", JsonValue::object({{"parts", JsonValue::array({JsonValue::object({{"text", "Custom child agent"}})})}})},
            {"contents", JsonValue::array({
                JsonValue::object({
                    {"role", "user"},
                    {"parts", JsonValue::array({JsonValue::object({{"text", "Audit crypto\n\n" + marker}})})},
                }),
            })},
        })},
    }).dump();

    auto child_resp = client.request(
        "POST", gw + "/v1internal:streamGenerateContent?alt=sse",
        {{"Content-Type", "application/json"}}, child_body, copts);
    REQUIRE(child_resp.has_value() && child_resp->status == 200);
    // Must be intercepted (NOT hitting CloudCode upstream again!) and wrapped in CloudCode envelope!
    REQUIRE_EQ(cloudcode_gen_hits.load(), 1);
    REQUIRE_EQ(anthropic_hits.load(), 1);
    REQUIRE(child_resp->body.find("\"response\":{") != std::string::npos);
    REQUIRE(child_resp->body.find("From Anthropic subagent!") != std::string::npos);
    // Marker must have been cleanly stripped before reaching Anthropic!
    {
        std::scoped_lock lk(capture_mu);
        REQUIRE_EQ(last_anthropic_user_text, "Audit crypto");
    }

    // E) CloudCode heuristic subagent interception (research subagent with NO marker) when forceAllSubagents=true
    auto research_resp = client.request(
        "POST", gw + "/v1internal:streamGenerateContent?alt=sse",
        {{"Content-Type", "application/json"}},
        R"({"model":"gemini-4-flash","request":{"sessionId":"research-1","systemInstruction":{"parts":[{"text":"You are a research subagent."}]},"contents":[{"role":"user","parts":[{"text":"Find tests"}]}]}})",
        copts);
    REQUIRE(research_resp.has_value() && research_resp->status == 200);
    REQUIRE_EQ(cloudcode_gen_hits.load(), 1);
    REQUIRE_EQ(anthropic_hits.load(), 2);
    REQUIRE(research_resp->body.find("From Anthropic subagent!") != std::string::npos);

    // F) Admin API redacts secrets and preserves them when PUT sends masked placeholder
    auto cfg_get = client.request("GET", gw + "/api/v1/config", {}, "", copts);
    REQUIRE(cfg_get.has_value() && cfg_get->status == 200);
    REQUIRE(cfg_get->body.find("sk-secret-openai-123456") == std::string::npos);
    REQUIRE(cfg_get->body.find("********") != std::string::npos);

    auto cfg_put = client.request("PUT", gw + "/api/v1/config", {{"Content-Type", "application/json"}}, cfg_get->body, copts);
    REQUIRE(cfg_put.has_value() && cfg_put->status == 200);
    REQUIRE_EQ(store.get().providers[0].api_key, "sk-secret-openai-123456");

    // G) Embedded Web UI & Sidecar preload/route compatibility
    auto ui_resp = client.request("GET", gw + "/ui", {}, "", copts);
    REQUIRE(ui_resp.has_value() && ui_resp->status == 200);
    REQUIRE(ui_resp->body.find("<script src=\"/preload.js\"></script>") != std::string::npos);
    REQUIRE(ui_resp->body.find("window.sidecar.fetch") != std::string::npos);

    auto preload_resp = client.request("GET", gw + "/preload.js", {}, "", copts);
    REQUIRE(preload_resp.has_value() && preload_resp->status == 200);

    auto presets_alias = client.request("GET", gw + "/api/presets", {}, "", copts);
    REQUIRE(presets_alias.has_value() && presets_alias->status == 200);
    REQUIRE(presets_alias->body.find("deepseek") != std::string::npos);

    auto ov_alias = client.request("GET", gw + "/api/overview", {}, "", copts);
    REQUIRE(ov_alias.has_value() && ov_alias->status == 200);
    auto ov_j = parse_json(ov_alias->body);
    REQUIRE(ov_j.has_value());
    REQUIRE((*ov_j)["passthroughRequests"].as_int() >= 2);

    // Adding a provider without /v1 suffix via /api/config alias persists and preserves existing secrets
    auto cfg_j = parse_json(cfg_get->body);
    REQUIRE(cfg_j.has_value());
    (*cfg_j)["providers"].push_back(JsonValue::object({
        {"id", "deepseek"},
        {"name", "deepseek"},
        {"api", "openai-compatible"},
        {"baseUrl", "https://api.deepseek.com"},
        {"apiKey", "sk-deepseek-test"},
        {"apiKeyEnv", ""},
        {"enabled", true},
        {"models", JsonValue::array({JsonValue::object({
            {"id", "deepseek-chat"},
            {"name", "DeepSeek Chat"},
            {"enabled", true},
            {"reasoning", true},
            {"supportsImages", true},
        })})},
    }));
    auto cfg_put_alias = client.request("PUT", gw + "/api/config", {{"Content-Type", "application/json"}}, cfg_j->dump(), copts);
    REQUIRE(cfg_put_alias.has_value() && cfg_put_alias->status == 200);
    REQUIRE_EQ(store.get().providers.size(), std::size_t{3});
    REQUIRE_EQ(store.get().providers[0].api_key, "sk-secret-openai-123456");
    REQUIRE_EQ(store.get().providers[2].id, "deepseek");
    REQUIRE_EQ(store.get().providers[2].api_key, "sk-deepseek-test");

    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}

AGYCM_TEST(gateway_retries_http200_sse_unavailable_and_maps_persistent_to_503) {
    std::atomic<int> hits{0};
    std::atomic<bool> always_fail{false};

    MockUpstreamServer mock_oai([&](const HttpRequest&) {
        int n = ++hits;
        if (always_fail.load() || n == 1) {
            return HttpResponse{
                .status = 200,
                .headers = {{"Content-Type", "text/event-stream"}},
                .body = "data: {\"error\":{\"message\":\"The model is unavailable.\"}}\n\n",
            };
        }
        return HttpResponse{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .body =
                "data: {\"id\":\"chatcmpl-retry-ok\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"RETRY_OK\"}}]}\n\n"
                "data: {\"id\":\"chatcmpl-retry-ok\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":5,\"completion_tokens\":2}}\n\n"
                "data: [DONE]\n\n",
        };
    });
    mock_oai.start();

    auto tmp_dir = std::filesystem::temp_directory_path() / ("agycm_retry_test_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);

    Config cfg;
    cfg.server.host = "127.0.0.1";
    cfg.server.port = 0;
    cfg.server.allow_insecure_lan = true;
    cfg.routing.fallback_enabled = false;
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "oai/flaky-model";

    ProviderConfig p;
    p.id = "oai";
    p.name = "FlakyOAI";
    p.api = ApiDialect::OpenAIChat;
    p.base_url = mock_oai.base_url();
    p.api_key = "sk-test";
    p.enabled = true;
    p.models.push_back(ModelConfig{.id = "flaky-model", .name = "Flaky", .enabled = true});
    cfg.providers.push_back(std::move(p));

    ConfigStore store(tmp_dir / "config.json");
    REQUIRE(store.save(cfg).has_value());

    GatewayServer server(store);
    REQUIRE(server.start().has_value());
    std::string gw = "http://127.0.0.1:" + std::to_string(server.bound_port());

    HttpClient client;
    HttpClientOptions copts;
    copts.allow_insecure_lan = true;
    copts.read_timeout_sec = 30;

    std::string body =
        R"({"model":"gemini-4-flash","request":{"sessionId":"r1","systemInstruction":{"parts":[{"text":"You are a research subagent."}]},"contents":[{"role":"user","parts":[{"text":"Ping"}]}]}})";

    // 1) Transient HTTP 200 SSE "The model is unavailable." on attempt 1 retries transparently and succeeds on attempt 2
    auto ok_resp = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                                  {{"Content-Type", "application/json"}}, body, copts);
    REQUIRE(ok_resp.has_value());
    REQUIRE_EQ(ok_resp->status, 200);
    REQUIRE_EQ(hits.load(), 2);
    REQUIRE(ok_resp->body.find("RETRY_OK") != std::string::npos);

    // 2) Persistent HTTP 200 SSE "The model is unavailable." returns HTTP 503 (never HTTP 200!)
    hits.store(0);
    always_fail.store(true);
    auto err_resp = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                                   {{"Content-Type", "application/json"}}, body, copts);
    REQUIRE(err_resp.has_value());
    REQUIRE_EQ(err_resp->status, 503);
    REQUIRE_EQ(hits.load(), 4);
    REQUIRE(err_resp->body.find("The model is unavailable.") != std::string::npos);
    REQUIRE(err_resp->body.find("\"status\":\"UNAVAILABLE\"") != std::string::npos);

    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}

AGYCM_TEST(cloudcode_parent_429_fails_over_to_subagent_model) {
    std::atomic<int> cloudcode_429_hits{0};
    std::atomic<int> custom_hits{0};
    std::string last_custom_body;
    std::mutex body_mu;

    MockUpstreamServer mock_cloudcode([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        r.headers.emplace("Content-Type", "application/json");
        if (req.path.ends_with(":streamGenerateContent") || req.path.ends_with(":generateContent")) {
            ++cloudcode_429_hits;
            r.status = 429;
            r.body = R"({"error":{"code":429,"message":"You have exhausted your weekly quota.","status":"RESOURCE_EXHAUSTED"}})";
            return r;
        }
        r.status = 200;
        r.body = "{}";
        return r;
    });

    MockUpstreamServer mock_custom([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            ++custom_hits;
            {
                std::scoped_lock lk(body_mu);
                last_custom_body = req.body;
            }
            r.status = 200;
            r.headers.emplace("Content-Type", "text/event-stream");
            r.body =
                "data: {\"id\":\"chatcmpl-qf\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"Seamless quota failover ok\"},\"finish_reason\":null}]}\n\n"
                "data: {\"id\":\"chatcmpl-qf\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":12,\"completion_tokens\":5}}\n\n"
                "data: [DONE]\n\n";
            return r;
        }
        r.status = 404;
        return r;
    });

    mock_cloudcode.start();
    mock_custom.start();

    auto tmp_dir = std::filesystem::temp_directory_path() / ("agycm_qfb_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);
    ConfigStore store(tmp_dir / "config.json");

    Config cfg;
    cfg.server.host = "127.0.0.1";
    cfg.server.port = 0;
    cfg.routing.cloudcode_quota_fallback = true;
    cfg.routing.cloudcode_quota_cooldown_sec = 60;
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "refuseless/deepseek-v4.1-flash-1214";
    cfg.routing.subagents.default_effort = "max";

    ProviderConfig prov;
    prov.id = "refuseless";
    prov.name = "Refuseless";
    prov.api = ApiDialect::OpenAIChat;
    prov.base_url = mock_custom.base_url() + "/v1";
    prov.api_key = "sk-test-refuseless";
    ModelConfig mc;
    mc.id = "deepseek-v4.1-flash-1214";
    mc.name = "DeepSeek v4.1 Flash";
    mc.reasoning = true;
    mc.thinking.efforts = {"low", "medium", "high", "max"};
    mc.thinking.default_level = "max";
    prov.models.push_back(mc);
    cfg.providers.push_back(prov);

    REQUIRE(store.save(cfg).has_value());

    GatewayServer server(store, tmp_dir / "certs");
    server.set_cloudcode_upstream_override(mock_cloudcode.base_url());
    REQUIRE(server.start().has_value());

    HttpClient client;
    HttpClientOptions copts;
    copts.allow_insecure_lan = true;
    std::string gw = "http://127.0.0.1:" + std::to_string(server.bound_port());

    std::string parent_req = R"({
        "model": "gemini-3.5-pro",
        "request": {
            "contents": [{"role": "user", "parts": [{"text": "Continue this chat even at 0% Gemini quota"}]}]
        }
    })";

    // Turn 1: CloudCode returns 429 -> seamlessly fails over to subagent model (HTTP 200 SSE CloudCode envelope)
    auto r1 = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}}, parent_req, copts);
    REQUIRE(r1.has_value());
    REQUIRE_EQ(r1->status, 200);
    REQUIRE(r1->body.find("Seamless quota failover ok") != std::string::npos);
    REQUIRE(r1->body.find("\"response\"") != std::string::npos);
    REQUIRE_EQ(cloudcode_429_hits.load(), 1);
    REQUIRE_EQ(custom_hits.load(), 1);

    // Turn 2: Within cooldown -> skips 429 CloudCode upstream directly and serves via custom subagent model
    auto r2 = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}}, parent_req, copts);
    REQUIRE(r2.has_value());
    REQUIRE_EQ(r2->status, 200);
    REQUIRE(r2->body.find("Seamless quota failover ok") != std::string::npos);
    REQUIRE_EQ(cloudcode_429_hits.load(), 1);
    REQUIRE_EQ(custom_hits.load(), 2);

    // Verify status/overview reports quotaFallbackRequests == 2
    auto st = client.request("GET", gw + "/api/overview", {}, "", copts);
    REQUIRE(st.has_value() && st->status == 200);
    auto st_j = parse_json(st->body);
    REQUIRE(st_j.has_value());
    REQUIRE_EQ((*st_j)["quotaFallbackRequests"].as_int(), std::int64_t{2});

    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}

AGYCM_TEST(insufficient_balance_switches_directly_to_koicompute_and_tracks_subagent_rpm) {
    std::atomic<int> ref_hits{0};
    std::atomic<int> koi_hits{0};
    std::string last_koi_body;
    std::mutex body_mu;

    MockUpstreamServer mock_ref([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            ++ref_hits;
            r.status = 402;
            r.headers.emplace("Content-Type", "application/json");
            r.body = R"({"error":{"code":"insufficient_balance","message":"Insufficient balance. Please top up."}})";
            return r;
        }
        r.status = 404;
        return r;
    });

    MockUpstreamServer mock_koi([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            ++koi_hits;
            {
                std::scoped_lock lk(body_mu);
                last_koi_body = req.body;
            }
            r.status = 200;
            r.headers.emplace("Content-Type", "text/event-stream");
            r.body =
                "data: {\"id\":\"koi-1\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"reasoning_content\":\"max thinking\"},\"finish_reason\":null}]}\n\n"
                "data: {\"id\":\"koi-1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Served by Koi Compute\"},\"finish_reason\":null}]}\n\n"
                "data: {\"id\":\"koi-1\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":20,\"completion_tokens\":8}}\n\n"
                "data: [DONE]\n\n";
            return r;
        }
        r.status = 404;
        return r;
    });

    MockUpstreamServer mock_cloudcode([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path.ends_with(":streamGenerateContent") || req.path.ends_with(":generateContent")) {
            r.status = 429;
            r.headers.emplace("Content-Type", "application/json");
            r.body = R"({"error":{"code":429,"message":"Quota exhausted","status":"RESOURCE_EXHAUSTED"}})";
            return r;
        }
        r.status = 404;
        return r;
    });

    mock_ref.start();
    mock_koi.start();
    mock_cloudcode.start();

    auto tmp_dir = std::filesystem::temp_directory_path() / ("agycm_koi_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);
    ConfigStore store(tmp_dir / "config.json");

    Config cfg;
    cfg.server.host = "127.0.0.1";
    cfg.server.port = 0;
    cfg.routing.default_model = "refuseless/deepseek-v4.1-flash-1214";
    cfg.routing.fallback_enabled = true;
    cfg.routing.fallback_order = {"koicompute/deepseek/deepseek-v4.1-flash-1214"};
    cfg.routing.cloudcode_quota_fallback = true;
    cfg.routing.cloudcode_quota_cooldown_sec = 60;
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "refuseless/deepseek-v4.1-flash-1214";
    cfg.routing.subagents.default_effort = "max";

    ProviderConfig ref;
    ref.id = "refuseless";
    ref.name = "Refuseless";
    ref.api = ApiDialect::OpenAIChat;
    ref.base_url = mock_ref.base_url() + "/v1";
    ref.api_key = "sk-test-ref";
    ref.preserve_reasoning = true;
    ModelConfig rm1{.id = "deepseek-v4.1-flash-1214", .name = "DeepSeek V4.1 Flash 1214", .reasoning = true, .supports_images = true};
    apply_known_model_defaults(ref, rm1);
    ref.models.push_back(rm1);

    ProviderConfig koi;
    koi.id = "koicompute";
    koi.name = "Koi Compute";
    koi.api = ApiDialect::OpenAIChat;
    koi.base_url = mock_koi.base_url() + "/v1";
    koi.api_key = "sk-test-koi";
    koi.preserve_reasoning = true;
    ModelConfig km1{.id = "deepseek/deepseek-v4.1-flash-1214", .name = "DeepSeek V4.1 Flash 1214 (Koi)", .reasoning = true, .supports_images = true};
    apply_known_model_defaults(koi, km1);
    koi.models.push_back(km1);

    cfg.providers = {ref, koi};
    REQUIRE(store.save(cfg).has_value());

    GatewayServer server(store, tmp_dir / "certs");
    server.set_cloudcode_upstream_override(mock_cloudcode.base_url());
    REQUIRE(server.start().has_value());

    HttpClient client;
    HttpClientOptions copts;
    copts.allow_insecure_lan = true;
    std::string gw = "http://127.0.0.1:" + std::to_string(server.bound_port());

    std::string subagent_req = R"({
        "model": "gemini-4-neon-xhigh",
        "request": {
            "systemInstruction": {"parts": [{"text": "You are a research subagent spawned by invoke_subagent."}]},
            "contents": [{"role": "user", "parts": [{"text": "Inspect the codebase"}]}]
        }
    })";

    // Turn 1: Subagent hits refuseless -> HTTP 402 -> transparently retries on koicompute (HTTP 200!)
    auto r1 = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}}, subagent_req, copts);
    REQUIRE(r1.has_value());
    REQUIRE_EQ(r1->status, 200);
    REQUIRE(r1->body.find("Served by Koi Compute") != std::string::npos);
    REQUIRE_EQ(ref_hits.load(), 1);
    REQUIRE_EQ(koi_hits.load(), 1);

    // Verify Koi received max reasoning + max_tokens=131072
    {
        std::scoped_lock lk(body_mu);
        auto pj = parse_json(last_koi_body);
        REQUIRE(pj.has_value());
        REQUIRE_EQ((*pj)["model"].as_string(), "deepseek/deepseek-v4.1-flash-1214");
        REQUIRE_EQ((*pj)["reasoning_effort"].as_string(), "max");
        REQUIRE_EQ((*pj)["max_tokens"].as_int(), std::int64_t{131072});
    }

    // Turn 2: Second subagent request skips refuseless DIRECTLY -> goes straight to koicompute!
    auto r2 = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}}, subagent_req, copts);
    REQUIRE(r2.has_value());
    REQUIRE_EQ(r2->status, 200);
    REQUIRE_EQ(ref_hits.load(), 1);
    REQUIRE_EQ(koi_hits.load(), 2);

    // Turn 3: Direct Gemini proxy call explicitly naming refuseless/... ALSO goes straight to koicompute!
    auto r3 = client.request("POST", gw + "/v1beta/models/refuseless/deepseek-v4.1-flash-1214:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}, {"x-goog-api-key", "agy-cm-local"}},
                             R"({"contents":[{"role":"user","parts":[{"text":"Direct call"}]}]})", copts);
    REQUIRE(r3.has_value());
    REQUIRE_EQ(r3->status, 200);
    REQUIRE_EQ(ref_hits.load(), 1);
    REQUIRE_EQ(koi_hits.load(), 3);

    // Turn 4: CloudCode parent 429 quota fallback ALSO skips refuseless and goes straight to koicompute!
    auto r4 = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}},
                             R"({"model":"gemini-4-neon-xhigh","request":{"contents":[{"role":"user","parts":[{"text":"Parent chat"}]}]}})",
                             copts);
    REQUIRE(r4.has_value());
    REQUIRE_EQ(r4->status, 200);
    REQUIRE_EQ(ref_hits.load(), 1);
    REQUIRE_EQ(koi_hits.load(), 4);

    // Verify /api/overview reports exact subagent RPM & active balanceFailover
    auto ov_res = client.request("GET", gw + "/api/overview", {}, "", copts);
    REQUIRE(ov_res.has_value() && ov_res->status == 200);
    auto ov = parse_json(ov_res->body);
    REQUIRE(ov.has_value());
    REQUIRE((*ov)["subagentRpm"].is_object());
    REQUIRE_EQ((*ov)["subagentRpm"]["last1mCount"].as_int(), std::int64_t{2});
    REQUIRE_EQ((*ov)["subagentRpm"]["totalCount"].as_int(), std::int64_t{2});
    REQUIRE((*ov)["subagentRpm"]["last1m"].as_double() > 0.0);
    REQUIRE((*ov)["subagentRpm"]["sessionAvg"].as_double() > 0.0);
    REQUIRE_EQ((*ov)["totalRpm"]["totalCount"].as_int(), std::int64_t{4});
    REQUIRE_EQ((*ov)["providerStats"]["koicompute"]["totalCount"].as_int(), std::int64_t{4});
    REQUIRE((*ov)["balanceFailover"]["active"].as_bool());
    REQUIRE_EQ((*ov)["balanceFailover"]["failoverRequests"].as_int(), std::int64_t{4});
    const auto& exh0 = (*ov)["balanceFailover"]["exhaustedProviders"].as_array().at(0);
    REQUIRE_EQ(exh0.find("providerId")->as_string(), "refuseless");
    REQUIRE_EQ(exh0.find("switchedToRef")->as_string(),
               "koicompute/deepseek/deepseek-v4.1-flash-1214");

    // Resetting failover clears exhausted state
    auto rst = client.request("POST", gw + "/api/v1/failover/reset", {{"Content-Type", "application/json"}}, "{}", copts);
    REQUIRE(rst.has_value() && rst->status == 200);
    auto ov2 = parse_json(client.request("GET", gw + "/api/overview", {}, "", copts)->body);
    REQUIRE(ov2.has_value());
    REQUIRE(!(*ov2)["balanceFailover"]["active"].as_bool());

    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}

AGYCM_TEST(three_tier_balance_failover_refuseless_to_koi_to_official_deepseek) {
    std::atomic<int> ref_hits{0};
    std::atomic<int> koi_hits{0};
    std::atomic<int> ds_hits{0};
    std::string last_ds_body;
    std::mutex body_mu;

    MockUpstreamServer mock_ref([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            ++ref_hits;
            r.status = 402;
            r.headers.emplace("Content-Type", "application/json");
            r.body = R"({"error":{"message":"Insufficient balance on refuseless"}})";
            return r;
        }
        r.status = 404;
        return r;
    });

    MockUpstreamServer mock_koi([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            ++koi_hits;
            r.status = 402;
            r.headers.emplace("Content-Type", "application/json");
            r.body = R"({"error":{"message":"Out of credits on koicompute"}})";
            return r;
        }
        r.status = 404;
        return r;
    });

    MockUpstreamServer mock_ds([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            ++ds_hits;
            {
                std::scoped_lock lk(body_mu);
                last_ds_body = req.body;
            }
            r.status = 200;
            r.headers.emplace("Content-Type", "text/event-stream");
            r.body =
                "data: {\"id\":\"ds-1\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"reasoning_content\":\"ds max thinking\"},\"finish_reason\":null}]}\n\n"
                "data: {\"id\":\"ds-1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Served by Official DeepSeek\"},\"finish_reason\":null}]}\n\n"
                "data: {\"id\":\"ds-1\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":18,\"completion_tokens\":6}}\n\n"
                "data: [DONE]\n\n";
            return r;
        }
        r.status = 404;
        return r;
    });

    mock_ref.start();
    mock_koi.start();
    mock_ds.start();

    auto tmp_dir = std::filesystem::temp_directory_path() / ("agycm_3tier_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);
    ConfigStore store(tmp_dir / "config.json");

    Config cfg;
    cfg.server.host = "127.0.0.1";
    cfg.server.port = 0;
    cfg.routing.default_model = "refuseless/deepseek-v4.1-flash-1214";
    cfg.routing.fallback_enabled = true;
    cfg.routing.fallback_order = {"koicompute/deepseek/deepseek-v4.1-flash-1214", "deepseek/deepseek-flash"};
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "refuseless/deepseek-v4.1-flash-1214";
    cfg.routing.subagents.default_effort = "max";

    ProviderConfig ref;
    ref.id = "refuseless";
    ref.api = ApiDialect::OpenAIChat;
    ref.base_url = mock_ref.base_url() + "/v1";
    ref.api_key = "sk-ref";
    ModelConfig rm{.id = "deepseek-v4.1-flash-1214", .reasoning = true, .supports_images = true};
    apply_known_model_defaults(ref, rm);
    ref.models.push_back(rm);

    ProviderConfig koi;
    koi.id = "koicompute";
    koi.api = ApiDialect::OpenAIChat;
    koi.base_url = mock_koi.base_url() + "/v1";
    koi.api_key = "sk-koi";
    koi.max_rpm = 60;
    ModelConfig km{.id = "deepseek/deepseek-v4.1-flash-1214", .reasoning = true, .supports_images = true};
    apply_known_model_defaults(koi, km);
    koi.models.push_back(km);

    ProviderConfig ds;
    ds.id = "deepseek";
    ds.api = ApiDialect::OpenAIChat;
    ds.base_url = mock_ds.base_url();
    ds.api_key = "sk-ds";
    ds.preserve_reasoning = true;
    ModelConfig dm{.id = "deepseek-flash", .reasoning = true, .supports_images = true};
    apply_known_model_defaults(ds, dm);
    dm.thinking.default_level = "max";
    ds.models.push_back(dm);

    cfg.providers = {ref, koi, ds};
    REQUIRE(store.save(cfg).has_value());

    GatewayServer server(store, tmp_dir / "certs");
    REQUIRE(server.start().has_value());

    HttpClient client;
    HttpClientOptions copts;
    copts.allow_insecure_lan = true;
    std::string gw = "http://127.0.0.1:" + std::to_string(server.bound_port());

    std::string sub_req = R"({
        "model": "gemini-4-neon-xhigh",
        "request": {
            "systemInstruction": {"parts": [{"text": "You are a research subagent spawned by invoke_subagent."}]},
            "contents": [{"role": "user", "parts": [{"text": "Run task"}]}]
        }
    })";

    // Turn 1: refuseless 402 -> koicompute (queued <= 60 RPM) 402 -> Official DeepSeek 200!
    auto r1 = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}}, sub_req, copts);
    REQUIRE(r1.has_value() && r1->status == 200);
    REQUIRE(r1->body.find("Served by Official DeepSeek") != std::string::npos);
    REQUIRE_EQ(ref_hits.load(), 1);
    REQUIRE_EQ(koi_hits.load(), 1);
    REQUIRE_EQ(ds_hits.load(), 1);

    // Verify official DeepSeek received exact thinking=enabled + reasoning_effort=max!
    {
        std::scoped_lock lk(body_mu);
        auto pj = parse_json(last_ds_body);
        REQUIRE(pj.has_value());
        REQUIRE_EQ((*pj)["model"].as_string(), "deepseek-flash");
        REQUIRE_EQ((*pj)["reasoning_effort"].as_string(), "max");
        REQUIRE_EQ((*pj)["thinking"]["type"].as_string(), "enabled");
    }

    // Turn 2: Skips BOTH refuseless AND koicompute directly -> straight to Official DeepSeek!
    auto r2 = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}}, sub_req, copts);
    REQUIRE(r2.has_value() && r2->status == 200);
    REQUIRE_EQ(ref_hits.load(), 1);
    REQUIRE_EQ(koi_hits.load(), 1);
    REQUIRE_EQ(ds_hits.load(), 2);

    // Verify overview exposes providerQueues.koicompute (maxRpm=60) and both exhausted providers -> deepseek/deepseek-flash
    auto ov = parse_json(client.request("GET", gw + "/api/overview", {}, "", copts)->body);
    REQUIRE(ov.has_value());
    REQUIRE_EQ((*ov)["providerQueues"]["koicompute"]["maxRpm"].as_int(), std::int64_t{60});
    REQUIRE_EQ((*ov)["balanceFailover"]["exhaustedProviders"].as_array().size(), std::size_t{2});
    REQUIRE_EQ((*ov)["providerStats"]["deepseek"]["totalCount"].as_int(), std::int64_t{2});

    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}

AGYCM_TEST(http200_sse_unavailable_retries_and_fails_over) {
    std::atomic<int> ref_hits{0};
    std::atomic<int> koi_hits{0};
    std::atomic<bool> ref_always_fail{false};

    MockUpstreamServer mock_ref([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            int n = ++ref_hits;
            r.status = 200;
            r.headers.emplace("Content-Type", "text/event-stream");
            if (ref_always_fail.load() || n == 1) {
                r.body = "data: {\"error\":{\"message\":\"The model is unavailable.\"}}\n\n";
            } else {
                r.body =
                    "data: {\"id\":\"chatcmpl-ref-retry\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"Recovered on primary retry!\"},\"finish_reason\":null}]}\n\n"
                    "data: {\"id\":\"chatcmpl-ref-retry\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                    "data: [DONE]\n\n";
            }
            return r;
        }
        r.status = 404;
        return r;
    });

    MockUpstreamServer mock_koi([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            ++koi_hits;
            r.status = 200;
            r.headers.emplace("Content-Type", "text/event-stream");
            r.body =
                "data: {\"id\":\"chatcmpl-koi-fb\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"Failed over to Koi after HTTP200 SSE error!\"},\"finish_reason\":null}]}\n\n"
                "data: {\"id\":\"chatcmpl-koi-fb\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                "data: [DONE]\n\n";
            return r;
        }
        r.status = 404;
        return r;
    });

    mock_ref.start();
    mock_koi.start();

    auto tmp_dir = std::filesystem::temp_directory_path() / ("agycm_sse200_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);
    ConfigStore store(tmp_dir / "config.json");

    Config cfg;
    cfg.server.host = "127.0.0.1";
    cfg.server.port = 0;
    cfg.routing.default_model = "refuseless/deepseek-v4.1-flash-1214";
    cfg.routing.fallback_enabled = true;
    cfg.routing.fallback_order = {"koicompute/deepseek/deepseek-v4.1-flash-1214"};
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "refuseless/deepseek-v4.1-flash-1214";

    ProviderConfig ref;
    ref.id = "refuseless";
    ref.api = ApiDialect::OpenAIChat;
    ref.base_url = mock_ref.base_url() + "/v1";
    ref.api_key = "sk-ref";
    ref.models.push_back(ModelConfig{.id = "deepseek-v4.1-flash-1214", .reasoning = true, .supports_images = true});

    ProviderConfig koi;
    koi.id = "koicompute";
    koi.api = ApiDialect::OpenAIChat;
    koi.base_url = mock_koi.base_url() + "/v1";
    koi.api_key = "sk-koi";
    koi.max_rpm = 60;
    koi.models.push_back(ModelConfig{.id = "deepseek/deepseek-v4.1-flash-1214", .reasoning = true, .supports_images = true});

    cfg.providers = {ref, koi};
    REQUIRE(store.save(cfg).has_value());

    GatewayServer server(store, tmp_dir / "certs");
    REQUIRE(server.start().has_value());

    HttpClient client;
    HttpClientOptions copts;
    copts.allow_insecure_lan = true;
    std::string gw = "http://127.0.0.1:" + std::to_string(server.bound_port());
    std::string sub_req = R"({
        "model": "gemini-4-neon-xhigh",
        "request": {
            "systemInstruction": {"parts": [{"text": "You are a research subagent spawned by invoke_subagent."}]},
            "contents": [{"role": "user", "parts": [{"text": "Test"}]}]
        }
    })";

    // Case 1: Single transient HTTP 200 SSE "The model is unavailable." -> recovers on primary retry!
    auto r1 = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}}, sub_req, copts);
    REQUIRE(r1.has_value() && r1->status == 200);
    REQUIRE(r1->body.find("Recovered on primary retry!") != std::string::npos);
    REQUIRE_EQ(ref_hits.load(), 2);
    REQUIRE_EQ(koi_hits.load(), 0);

    // Case 2: Persistent HTTP 200 SSE "The model is unavailable." -> retries four times then fails over to Koi!
    ref_hits.store(0);
    koi_hits.store(0);
    ref_always_fail.store(true);
    auto r2 = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}}, sub_req, copts);
    REQUIRE(r2.has_value() && r2->status == 200);
    REQUIRE(r2->body.find("Failed over to Koi after HTTP200 SSE error!") != std::string::npos);
    REQUIRE_EQ(ref_hits.load(), 4);
    REQUIRE_EQ(koi_hits.load(), 1);

    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}

AGYCM_TEST(upstream_429_retries_same_provider_before_failover) {
    std::atomic<int> koi_hits{0};
    std::atomic<int> ref_hits{0};

    MockUpstreamServer mock_ref([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            ++ref_hits;
            r.status = 402;
            r.headers.emplace("Content-Type", "application/json");
            r.body = R"({"error":{"code":"insufficient_credits_for_hold","message":"Balance too low","type":"api_error"}})";
            return r;
        }
        r.status = 404;
        return r;
    });

    MockUpstreamServer mock_koi([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            int n = ++koi_hits;
            if (n == 1) {
                r.status = 429;
                r.headers.emplace("Content-Type", "application/json");
                r.body = R"({"error":{"message":"Too many Stream requests. Slow down and retry shortly.","type":"rate_limit_error","code":"rate_limit_exceeded"}})";
                return r;
            }
            r.status = 200;
            r.headers.emplace("Content-Type", "text/event-stream");
            r.body =
                "data: {\"id\":\"chatcmpl-koi\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"Recovered on koi after 429 backoff!\"},\"finish_reason\":null}]}\n\n"
                "data: {\"id\":\"chatcmpl-koi\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                "data: [DONE]\n\n";
            return r;
        }
        r.status = 404;
        return r;
    });

    mock_ref.start();
    mock_koi.start();

    auto tmp_dir = std::filesystem::temp_directory_path() / ("agycm_429_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);
    ConfigStore store(tmp_dir / "config.json");

    Config cfg;
    cfg.server.host = "127.0.0.1";
    cfg.server.port = 0;
    cfg.routing.default_model = "refuseless/deepseek-v4.1-flash-1214";
    cfg.routing.fallback_enabled = true;
    cfg.routing.fallback_order = {"koicompute/deepseek/deepseek-v4.1-flash-1214"};
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "refuseless/deepseek-v4.1-flash-1214";

    ProviderConfig ref;
    ref.id = "refuseless";
    ref.api = ApiDialect::OpenAIChat;
    ref.base_url = mock_ref.base_url() + "/v1";
    ref.api_key = "sk-ref";
    ref.models.push_back(ModelConfig{.id = "deepseek-v4.1-flash-1214", .reasoning = true, .supports_images = true});

    ProviderConfig koi;
    koi.id = "koicompute";
    koi.api = ApiDialect::OpenAIChat;
    koi.base_url = mock_koi.base_url() + "/v1";
    koi.api_key = "sk-koi";
    koi.max_rpm = 0;
    koi.models.push_back(ModelConfig{.id = "deepseek/deepseek-v4.1-flash-1214", .reasoning = true, .supports_images = true});

    cfg.providers = {ref, koi};
    REQUIRE(store.save(cfg).has_value());

    GatewayServer server(store, tmp_dir / "certs");
    REQUIRE(server.start().has_value());

    HttpClient client;
    HttpClientOptions copts;
    copts.allow_insecure_lan = true;
    std::string gw = "http://127.0.0.1:" + std::to_string(server.bound_port());
    std::string sub_req = R"({
        "model": "gemini-4-neon-xhigh",
        "request": {
            "systemInstruction": {"parts": [{"text": "You are a research subagent spawned by invoke_subagent."}]},
            "contents": [{"role": "user", "parts": [{"text": "Test 429 retry"}]}]
        }
    })";

    auto r1 = client.request("POST", gw + "/v1internal:streamGenerateContent?alt=sse",
                             {{"Content-Type", "application/json"}}, sub_req, copts);
    REQUIRE(r1.has_value() && r1->status == 200);
    REQUIRE(r1->body.find("Recovered on koi after 429 backoff!") != std::string::npos);
    REQUIRE_EQ(koi_hits.load(), 2);
    REQUIRE_EQ(ref_hits.load(), 1);

    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}


AGYCM_TEST(monitor_endpoint_reports_live_chat_working_model_reasoning_ttft_and_images) {
    std::atomic<int> upstream_hits{0};
    std::string last_upstream_body;
    std::mutex body_mu;

    MockUpstreamServer mock_openai([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            ++upstream_hits;
            {
                std::scoped_lock lk(body_mu);
                last_upstream_body = req.body;
            }
            r.status = 200;
            r.headers.emplace("Content-Type", "text/event-stream");
            r.body =
                "data: {\"id\":\"chatcmpl-mon\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"reasoning_content\":\"hidden reasoning from upstream\"}}]}\n\n"
                "data: {\"id\":\"chatcmpl-mon\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Visible final answer\"}}]}\n\n"
                "data: {\"id\":\"chatcmpl-mon\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":30,\"completion_tokens\":14,\"prompt_tokens_details\":{\"cached_tokens\":10},\"completion_tokens_details\":{\"reasoning_tokens\":9}}}\n\n"
                "data: [DONE]\n\n";
            return r;
        }
        r.status = 404;
        return r;
    });
    mock_openai.start();

    auto tmp_dir = std::filesystem::temp_directory_path() / ("agycm_mon_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);
    ConfigStore store(tmp_dir / "config.json");

    Config cfg;
    cfg.server.host = "127.0.0.1";
    cfg.server.port = 0;
    cfg.routing.fallback_enabled = false;

    ProviderConfig prov;
    prov.id = "mockprov";
    prov.name = "Mock Provider";
    prov.api = ApiDialect::OpenAIChat;
    prov.base_url = mock_openai.base_url() + "/v1";
    prov.api_key = "sk-test-monitor";
    prov.preserve_reasoning = true;
    ModelConfig model;
    model.id = "mock-model";
    model.name = "Mock Working Model";
    model.reasoning = true;
    model.supports_images = true;
    prov.models.push_back(model);
    cfg.providers.push_back(prov);
    REQUIRE(store.save(cfg).has_value());

    GatewayServer server(store, tmp_dir / "certs");
    REQUIRE(server.start().has_value());
    std::string gw = "http://127.0.0.1:" + std::to_string(server.bound_port());

    HttpClient client;
    HttpClientOptions copts;
    copts.allow_insecure_lan = true;

    std::string req_body = R"({
        "labels": {"cascade_id": "chat-monitor-1"},
        "contents": [{
            "role": "user",
            "parts": [
                {"text": "Describe this image"},
                {"inlineData": {"mimeType": "image/png", "data": "iVBORw0KGgo="}}
            ]
        }]
    })";
    auto resp = client.request(
        "POST", gw + "/v1beta/models/mockprov/mock-model:streamGenerateContent?alt=sse",
        {{"Content-Type", "application/json"}}, req_body, copts);
    REQUIRE(resp.has_value());
    REQUIRE_EQ(resp->status, 200);
    REQUIRE(resp->body.find("hidden reasoning from upstream") != std::string::npos);
    REQUIRE(resp->body.find("Visible final answer") != std::string::npos);
    REQUIRE(resp->body.find("\"thought\":true") != std::string::npos);
    REQUIRE_EQ(upstream_hits.load(), 1);
    {
        std::scoped_lock lk(body_mu);
        auto up = parse_json(last_upstream_body);
        REQUIRE(up.has_value());
        REQUIRE(last_upstream_body.find("image_url") != std::string::npos);
    }

    auto mon_res = client.request("GET", gw + "/api/v1/monitor?chat=cascade%3Achat-monitor-1", {}, "", copts);
    REQUIRE(mon_res.has_value());
    REQUIRE_EQ(mon_res->status, 200);
    auto mon = parse_json(mon_res->body);
    REQUIRE(mon.has_value());
    REQUIRE((*mon)["ok"].as_bool());
    REQUIRE_EQ((*mon)["selectedChatId"].as_string(), "cascade:chat-monitor-1");
    REQUIRE_EQ((*mon)["chatCount"].as_int(), std::int64_t{1});
    REQUIRE_EQ((*mon)["all"]["requestsTotal"].as_int(), std::int64_t{1});
    REQUIRE_EQ((*mon)["all"]["requestsOk"].as_int(), std::int64_t{1});
    REQUIRE_EQ((*mon)["all"]["active"].as_int(), std::int64_t{0});
    REQUIRE((*mon)["all"]["recentTokensPerSec"].as_double() > 0.0);
    REQUIRE((*mon)["all"]["imagesPerMin"].as_double() > 0.0);
    REQUIRE_EQ((*mon)["all"]["imagesTotal"].as_int(), std::int64_t{1});

    const auto& chat = (*mon)["chat"];
    REQUIRE_EQ(chat["id"].as_string(), "cascade:chat-monitor-1");
    REQUIRE_EQ(chat["selectedModel"].as_string(), "mockprov/mock-model");
    REQUIRE_EQ(chat["workingModel"].as_string(), "mock-model");
    REQUIRE_EQ(chat["workingModelName"].as_string(), "Mock Working Model");
    REQUIRE_EQ(chat["workingTargetRef"].as_string(), "mockprov/mock-model");
    REQUIRE_EQ(chat["workingProvider"].as_string(), "mockprov");
    REQUIRE_EQ(chat["workingProviderName"].as_string(), "Mock Provider");
    REQUIRE_EQ(chat["reasoningText"].as_string(), "hidden reasoning from upstream");
    REQUIRE_EQ(chat["reasoningBytes"].as_int(),
               static_cast<std::int64_t>(std::string_view("hidden reasoning from upstream").size()));
    REQUIRE(!chat["reasoningActive"].as_bool());
    REQUIRE(chat["ttftCount"].as_int() >= 1);
    REQUIRE(chat["ttftAvgMs"].as_double() >= 0.0);
    REQUIRE_EQ(chat["outputTokens"].as_int(), std::int64_t{14});
    REQUIRE_EQ(chat["reasoningTokens"].as_int(), std::int64_t{9});
    REQUIRE_EQ(chat["cacheReadTokens"].as_int(), std::int64_t{10});
    REQUIRE_EQ(chat["imagesTotal"].as_int(), std::int64_t{1});
    REQUIRE(chat["imagesPerMin"].as_double() > 0.0);
    REQUIRE_EQ(chat["tokensPerSec"].as_double(), 0.0);

    // Sidecar-compatible alias also resolves scoped chat selection.
    auto alias_res = client.request("GET", gw + "/api/monitor?chat=cascade%3Achat-monitor-1", {}, "", copts);
    REQUIRE(alias_res.has_value());
    REQUIRE_EQ(alias_res->status, 200);
    auto alias_j = parse_json(alias_res->body);
    REQUIRE(alias_j.has_value());
    REQUIRE_EQ((*alias_j)["selectedChatId"].as_string(), "cascade:chat-monitor-1");

    // Unified /overview recent event now exposes chat id, TTFT, reasoning tokens and images sent.
    auto ov_res = client.request("GET", gw + "/api/overview", {}, "", copts);
    REQUIRE(ov_res.has_value());
    REQUIRE_EQ(ov_res->status, 200);
    auto ov = parse_json(ov_res->body);
    REQUIRE(ov.has_value());
    const auto& recent = (*ov)["recent"].as_array();
    REQUIRE(!recent.empty());
    REQUIRE_EQ(recent.back()["chatId"].as_string(), "cascade:chat-monitor-1");
    REQUIRE_EQ(recent.back()["targetRef"].as_string(), "mockprov/mock-model");
    REQUIRE_EQ(recent.back()["imagesSent"].as_int(), std::int64_t{1});
    REQUIRE_EQ(recent.back()["reasoningTokens"].as_int(), std::int64_t{9});
    REQUIRE(recent.back()["ttftMs"].as_int() >= 0);

    // Reset stats also clears the in-memory monitor/reasoning buffers.
    auto rst = client.request("POST", gw + "/api/v1/metrics/reset", {{"Content-Type", "application/json"}}, "{}", copts);
    REQUIRE(rst.has_value());
    REQUIRE_EQ(rst->status, 200);
    auto after_reset = parse_json(client.request("GET", gw + "/api/v1/monitor", {}, "", copts)->body);
    REQUIRE(after_reset.has_value());
    REQUIRE_EQ((*after_reset)["chatCount"].as_int(), std::int64_t{0});
    REQUIRE((*after_reset)["chat"].is_null());

    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}

AGYCM_TEST(monitor_cloudcode_reports_selected_vs_working_model_and_scope_with_bridge_off) {
    MockUpstreamServer mock_openai([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        if (req.path == "/v1/chat/completions") {
            r.status = 200;
            r.headers.emplace("Content-Type", "text/event-stream");
            r.body =
                "data: {\"id\":\"chatcmpl-cc\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"CloudCode routed\"}}]}\n\n"
                "data: {\"id\":\"chatcmpl-cc\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":12,\"completion_tokens\":5}}\n\n"
                "data: [DONE]\n\n";
            return r;
        }
        r.status = 404;
        return r;
    });
    mock_openai.start();

    auto tmp_dir = std::filesystem::temp_directory_path() / ("agycm_mon_cc_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);
    ConfigStore store(tmp_dir / "config.json");

    Config cfg;
    cfg.server.host = "127.0.0.1";
    cfg.server.port = 0;
    cfg.routing.fallback_enabled = false;
    cfg.routing.subagents.force_all_subagents = true;
    cfg.routing.subagents.default_model = "mockprov/mock-model";
    cfg.routing.subagents.intercept_cloudcode_subagents = true;
    cfg.routing.subagents.inject_invoke_subagent_bridge = false;

    ProviderConfig prov;
    prov.id = "mockprov";
    prov.name = "Mock Provider";
    prov.api = ApiDialect::OpenAIChat;
    prov.base_url = mock_openai.base_url() + "/v1";
    prov.api_key = "sk-test-monitor";
    ModelConfig model;
    model.id = "mock-model";
    model.name = "Mock Working Model";
    model.reasoning = true;
    prov.models.push_back(model);
    cfg.providers.push_back(prov);
    REQUIRE(store.save(cfg).has_value());

    GatewayServer server(store, tmp_dir / "certs");
    REQUIRE(server.start().has_value());
    std::string gw = "http://127.0.0.1:" + std::to_string(server.bound_port());

    HttpClient client;
    HttpClientOptions copts;
    copts.allow_insecure_lan = true;
    const std::string req_body = R"({
        "model": "gemini-4-flash",
        "request": {
            "labels": {"cascade_id": "cc-chat-1"},
            "systemInstruction": {"parts": [{"text": "You are a research subagent."}]},
            "contents": [{"role": "user", "parts": [{"text": "Route me"}]}]
        }
    })";
    auto resp = client.request(
        "POST", gw + "/v1internal:streamGenerateContent?alt=sse",
        {{"Content-Type", "application/json"}}, req_body, copts);
    REQUIRE(resp.has_value());
    REQUIRE_EQ(resp->status, 200);
    REQUIRE(resp->body.find("CloudCode routed") != std::string::npos);

    auto mon_res = client.request("GET", gw + "/api/v1/monitor?chat=cascade%3Acc-chat-1", {}, "", copts);
    REQUIRE(mon_res.has_value());
    REQUIRE_EQ(mon_res->status, 200);
    auto mon = parse_json(mon_res->body);
    REQUIRE(mon.has_value());
    REQUIRE_EQ((*mon)["selectedChatId"].as_string(), "cascade:cc-chat-1");
    const auto& chat = (*mon)["chat"];
    REQUIRE_EQ(chat["selectedModel"].as_string(), "gemini-4-flash");
    REQUIRE_EQ(chat["workingModel"].as_string(), "mock-model");
    REQUIRE_EQ(chat["workingModelName"].as_string(), "Mock Working Model");
    REQUIRE_EQ(chat["workingTargetRef"].as_string(), "mockprov/mock-model");
    REQUIRE_EQ(chat["workingProvider"].as_string(), "mockprov");
    REQUIRE_EQ(chat["workingProviderName"].as_string(), "Mock Provider");
    REQUIRE_EQ(chat["routeReason"].as_string(), "subagent:force-all");
    REQUIRE_EQ(chat["requestsTotal"].as_int(), std::int64_t{1});
    REQUIRE_EQ(chat["requestsOk"].as_int(), std::int64_t{1});
    REQUIRE_EQ(chat["outputTokens"].as_int(), std::int64_t{5});

    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}

int main() { return agycm::test::run_all(); }
