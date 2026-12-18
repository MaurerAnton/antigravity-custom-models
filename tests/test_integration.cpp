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

int main() { return agycm::test::run_all(); }
