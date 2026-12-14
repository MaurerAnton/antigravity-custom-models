// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include <expected>
#include <filesystem>
#include <memory>
#include <openssl/ssl.h>
#include <string>
#include <string_view>

namespace agycm {

struct LocalCertPaths {
    std::filesystem::path ca_cert;
    std::filesystem::path ca_key;
    std::filesystem::path server_cert;
    std::filesystem::path server_key;
    std::filesystem::path ca_bundle;
};

struct SslCtxDeleter {
    void operator()(SSL_CTX* ctx) const noexcept {
        if (ctx) SSL_CTX_free(ctx);
    }
};
using UniqueSslCtx = std::unique_ptr<SSL_CTX, SslCtxDeleter>;

struct SslDeleter {
    void operator()(SSL* ssl) const noexcept {
        if (ssl) SSL_free(ssl);
    }
};
using UniqueSsl = std::unique_ptr<SSL, SslDeleter>;

[[nodiscard]] std::string base64_encode(std::string_view input);
[[nodiscard]] std::expected<std::string, std::string> base64_decode(std::string_view input);
[[nodiscard]] std::string sha256_hex(std::string_view input);
[[nodiscard]] std::string random_uuid_v4();
[[nodiscard]] std::string random_hex(std::size_t bytes);

[[nodiscard]] std::expected<LocalCertPaths, std::string> ensure_local_certs(const std::filesystem::path& certs_dir);
[[nodiscard]] std::expected<UniqueSslCtx, std::string> create_server_ssl_ctx(const LocalCertPaths& paths);
[[nodiscard]] std::expected<UniqueSslCtx, std::string> create_client_ssl_ctx();

}  // namespace agycm
