// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#include "agycm/crypto_tls.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <format>
#include <fstream>
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <sys/stat.h>
#include <vector>

namespace agycm {

namespace {

std::string openssl_last_error() {
    unsigned long err = ERR_get_error();
    if (err == 0) return "unknown OpenSSL error";
    char buf[256];
    ERR_error_string_n(err, buf, sizeof(buf));
    return std::string(buf);
}

struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* p) const noexcept { if (p) EVP_PKEY_free(p); }
};
using UniquePkey = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;

struct X509Deleter {
    void operator()(X509* x) const noexcept { if (x) X509_free(x); }
};
using UniqueX509 = std::unique_ptr<X509, X509Deleter>;

struct X509NameDeleter {
    void operator()(X509_NAME* n) const noexcept { if (n) X509_NAME_free(n); }
};
using UniqueX509Name = std::unique_ptr<X509_NAME, X509NameDeleter>;

struct BioDeleter {
    void operator()(BIO* b) const noexcept { if (b) BIO_free_all(b); }
};
using UniqueBio = std::unique_ptr<BIO, BioDeleter>;

std::expected<UniquePkey, std::string> generate_ec_p256_key() {
    UniquePkey pkey(EVP_EC_gen("P-256"));
    if (!pkey) {
        return std::unexpected("failed to generate ECDSA P-256 key: " + openssl_last_error());
    }
    return pkey;
}

bool add_x509_ext(X509* cert, X509* issuer, int nid, const char* value) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
    if (!ext) return false;
    bool ok = X509_add_ext(cert, ext, -1) == 1;
    X509_EXTENSION_free(ext);
    return ok;
}

std::expected<void, std::string> write_pem_file(const std::filesystem::path& path, std::string_view pem, mode_t mode) {
    auto tmp = path;
    tmp += ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return std::unexpected("failed to open temp file for writing: " + tmp.string());
        ofs.write(pem.data(), static_cast<std::streamsize>(pem.size()));
        if (!ofs) return std::unexpected("failed to write file: " + tmp.string());
    }
    ::chmod(tmp.c_str(), mode);
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) return std::unexpected("failed to rename cert file: " + ec.message());
    ::chmod(path.c_str(), mode);
    return {};
}

std::expected<std::string, std::string> x509_to_pem(X509* cert) {
    UniqueBio bio(BIO_new(BIO_s_mem()));
    if (!bio || PEM_write_bio_X509(bio.get(), cert) != 1) {
        return std::unexpected("failed to encode X509 PEM: " + openssl_last_error());
    }
    BUF_MEM* mem = nullptr;
    BIO_get_mem_ptr(bio.get(), &mem);
    return std::string(mem->data, mem->length);
}

std::expected<std::string, std::string> pkey_to_pem(EVP_PKEY* key) {
    UniqueBio bio(BIO_new(BIO_s_mem()));
    if (!bio || PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        return std::unexpected("failed to encode private key PEM: " + openssl_last_error());
    }
    BUF_MEM* mem = nullptr;
    BIO_get_mem_ptr(bio.get(), &mem);
    return std::string(mem->data, mem->length);
}

std::string find_system_ca_bundle() {
    static constexpr std::array<std::string_view, 5> kCandidates = {
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/ca-bundle.pem",
        "/etc/ssl/cert.pem",
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    };
    for (auto path : kCandidates) {
        std::error_code ec;
        if (std::filesystem::exists(path, ec) && std::filesystem::file_size(path, ec) > 0) {
            return std::string(path);
        }
    }
    return {};
}

int alpn_select_cb(
    SSL* /*ssl*/,
    const unsigned char** out,
    unsigned char* outlen,
    const unsigned char* in,
    unsigned int inlen,
    void* /*arg*/) {
    static constexpr unsigned char kAlpnH2[] = "\x02h2";
    static constexpr unsigned char kAlpnHttp11[] = "\x08http/1.1";
    unsigned char* selected = nullptr;
    unsigned char selected_len = 0;
    if (SSL_select_next_proto(&selected, &selected_len, kAlpnH2, sizeof(kAlpnH2) - 1, in, inlen) ==
        OPENSSL_NPN_NEGOTIATED) {
        *out = selected;
        *outlen = selected_len;
        return SSL_TLSEXT_ERR_OK;
    }
    if (SSL_select_next_proto(&selected, &selected_len, kAlpnHttp11, sizeof(kAlpnHttp11) - 1, in, inlen) ==
        OPENSSL_NPN_NEGOTIATED) {
        *out = selected;
        *outlen = selected_len;
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_NOACK;
}

}  // namespace

std::string base64_encode(std::string_view input) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    std::size_t i = 0;
    while (i + 3 <= input.size()) {
        std::uint32_t v = (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i])) << 16) |
                          (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 1])) << 8) |
                          static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 2]));
        out.push_back(kTable[(v >> 18) & 0x3Fu]);
        out.push_back(kTable[(v >> 12) & 0x3Fu]);
        out.push_back(kTable[(v >> 6) & 0x3Fu]);
        out.push_back(kTable[v & 0x3Fu]);
        i += 3;
    }
    if (i < input.size()) {
        std::uint32_t v = static_cast<std::uint32_t>(static_cast<unsigned char>(input[i])) << 16;
        if (i + 1 < input.size()) {
            v |= static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 1])) << 8;
        }
        out.push_back(kTable[(v >> 18) & 0x3Fu]);
        out.push_back(kTable[(v >> 12) & 0x3Fu]);
        out.push_back(i + 1 < input.size() ? kTable[(v >> 6) & 0x3Fu] : '=');
        out.push_back('=');
    }
    return out;
}

std::expected<std::string, std::string> base64_decode(std::string_view input) {
    std::array<std::int8_t, 256> lut{};
    lut.fill(-1);
    for (int i = 0; i < 26; ++i) {
        lut[static_cast<std::size_t>('A' + i)] = static_cast<std::int8_t>(i);
        lut[static_cast<std::size_t>('a' + i)] = static_cast<std::int8_t>(26 + i);
    }
    for (int i = 0; i < 10; ++i) {
        lut[static_cast<std::size_t>('0' + i)] = static_cast<std::int8_t>(52 + i);
    }
    lut[static_cast<std::size_t>('+')] = 62;
    lut[static_cast<std::size_t>('/')] = 63;

    std::string cleaned;
    cleaned.reserve(input.size());
    for (char c : input) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        cleaned.push_back(c);
    }
    if (cleaned.size() % 4 != 0) {
        return std::unexpected("invalid base64 length");
    }

    std::string out;
    out.reserve((cleaned.size() / 4) * 3);
    for (std::size_t i = 0; i < cleaned.size(); i += 4) {
        char c0 = cleaned[i], c1 = cleaned[i + 1], c2 = cleaned[i + 2], c3 = cleaned[i + 3];
        if (c0 == '=' || c1 == '=') return std::unexpected("invalid base64 padding");
        int v0 = lut[static_cast<unsigned char>(c0)];
        int v1 = lut[static_cast<unsigned char>(c1)];
        int v2 = c2 == '=' ? 0 : lut[static_cast<unsigned char>(c2)];
        int v3 = c3 == '=' ? 0 : lut[static_cast<unsigned char>(c3)];
        if (v0 < 0 || v1 < 0 || (c2 != '=' && v2 < 0) || (c3 != '=' && v3 < 0)) {
            return std::unexpected("invalid base64 character");
        }
        if (c2 == '=' && c3 != '=') return std::unexpected("malformed base64 padding");
        std::uint32_t triple = (static_cast<std::uint32_t>(v0) << 18) |
                               (static_cast<std::uint32_t>(v1) << 12) |
                               (static_cast<std::uint32_t>(v2) << 6) |
                               static_cast<std::uint32_t>(v3);
        out.push_back(static_cast<char>((triple >> 16) & 0xFFu));
        if (c2 != '=') out.push_back(static_cast<char>((triple >> 8) & 0xFFu));
        if (c3 != '=') out.push_back(static_cast<char>(triple & 0xFFu));
    }
    return out;
}

std::string sha256_hex(std::string_view input) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), digest);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(SHA256_DIGEST_LENGTH * 2);
    for (unsigned char b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

std::string random_hex(std::size_t bytes) {
    std::vector<unsigned char> buf(bytes);
    RAND_bytes(buf.data(), static_cast<int>(buf.size()));
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (unsigned char b : buf) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

std::string random_uuid_v4() {
    std::array<unsigned char, 16> b{};
    RAND_bytes(b.data(), static_cast<int>(b.size()));
    b[6] = static_cast<unsigned char>((b[6] & 0x0Fu) | 0x40u);
    b[8] = static_cast<unsigned char>((b[8] & 0x3Fu) | 0x80u);
    return std::format(
        "{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
        b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

std::expected<LocalCertPaths, std::string> ensure_local_certs(const std::filesystem::path& certs_dir) {
    std::error_code ec;
    std::filesystem::create_directories(certs_dir, ec);
    if (ec) return std::unexpected("failed to create certs dir: " + ec.message());
    ::chmod(certs_dir.c_str(), 0700);

    LocalCertPaths paths{
        .ca_cert = certs_dir / "ca.pem",
        .ca_key = certs_dir / "ca-key.pem",
        .server_cert = certs_dir / "server.pem",
        .server_key = certs_dir / "server-key.pem",
        .ca_bundle = certs_dir / "ca-bundle.pem",
    };

    bool have_all = std::filesystem::exists(paths.ca_cert, ec) &&
                    std::filesystem::exists(paths.ca_key, ec) &&
                    std::filesystem::exists(paths.server_cert, ec) &&
                    std::filesystem::exists(paths.server_key, ec);

    std::string ca_pem_str;
    if (!have_all) {
        auto ca_key = generate_ec_p256_key();
        if (!ca_key) return std::unexpected(ca_key.error());

        UniqueX509 ca_cert(X509_new());
        if (!ca_cert) return std::unexpected("X509_new failed");
        X509_set_version(ca_cert.get(), 2);
        ASN1_INTEGER_set(X509_get_serialNumber(ca_cert.get()), 1);
        X509_gmtime_adj(X509_getm_notBefore(ca_cert.get()), -3600);
        X509_gmtime_adj(X509_getm_notAfter(ca_cert.get()), 10L * 365 * 24 * 3600);
        X509_set_pubkey(ca_cert.get(), ca_key->get());

        UniqueX509Name ca_name(X509_NAME_new());
        if (!ca_name) return std::unexpected("X509_NAME_new failed");
        X509_NAME_add_entry_by_txt(ca_name.get(), "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>("antigravity-custom-models Local CA"),
                                   -1, -1, 0);
        X509_set_subject_name(ca_cert.get(), ca_name.get());
        X509_set_issuer_name(ca_cert.get(), ca_name.get());

        if (!add_x509_ext(ca_cert.get(), ca_cert.get(), NID_basic_constraints, "critical,CA:TRUE,pathlen:0") ||
            !add_x509_ext(ca_cert.get(), ca_cert.get(), NID_key_usage, "critical,keyCertSign,cRLSign") ||
            !add_x509_ext(ca_cert.get(), ca_cert.get(), NID_subject_key_identifier, "hash")) {
            return std::unexpected("failed to add CA extensions: " + openssl_last_error());
        }
        if (X509_sign(ca_cert.get(), ca_key->get(), EVP_sha256()) == 0) {
            return std::unexpected("failed to sign local CA: " + openssl_last_error());
        }

        auto srv_key = generate_ec_p256_key();
        if (!srv_key) return std::unexpected(srv_key.error());

        UniqueX509 srv_cert(X509_new());
        if (!srv_cert) return std::unexpected("X509_new failed for server cert");
        X509_set_version(srv_cert.get(), 2);
        ASN1_INTEGER_set(X509_get_serialNumber(srv_cert.get()), 2);
        X509_gmtime_adj(X509_getm_notBefore(srv_cert.get()), -3600);
        X509_gmtime_adj(X509_getm_notAfter(srv_cert.get()), 825L * 24 * 3600);
        X509_set_pubkey(srv_cert.get(), srv_key->get());

        UniqueX509Name srv_name(X509_NAME_new());
        if (!srv_name) return std::unexpected("X509_NAME_new failed for server cert");
        X509_NAME_add_entry_by_txt(srv_name.get(), "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>("127.0.0.1"),
                                   -1, -1, 0);
        X509_set_subject_name(srv_cert.get(), srv_name.get());
        X509_set_issuer_name(srv_cert.get(), ca_name.get());

        if (!add_x509_ext(srv_cert.get(), ca_cert.get(), NID_basic_constraints, "critical,CA:FALSE") ||
            !add_x509_ext(srv_cert.get(), ca_cert.get(), NID_key_usage, "critical,digitalSignature,keyEncipherment") ||
            !add_x509_ext(srv_cert.get(), ca_cert.get(), NID_ext_key_usage, "serverAuth") ||
            !add_x509_ext(srv_cert.get(), ca_cert.get(), NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1,IP:::1")) {
            return std::unexpected("failed to add server cert extensions: " + openssl_last_error());
        }
        if (X509_sign(srv_cert.get(), ca_key->get(), EVP_sha256()) == 0) {
            return std::unexpected("failed to sign server cert: " + openssl_last_error());
        }

        auto ca_pem = x509_to_pem(ca_cert.get());
        auto ca_key_pem = pkey_to_pem(ca_key->get());
        auto srv_pem = x509_to_pem(srv_cert.get());
        auto srv_key_pem = pkey_to_pem(srv_key->get());
        if (!ca_pem || !ca_key_pem || !srv_pem || !srv_key_pem) {
            return std::unexpected("failed to serialize local certificates");
        }
        ca_pem_str = *ca_pem;
        if (auto r = write_pem_file(paths.ca_cert, *ca_pem, 0644); !r) return std::unexpected(r.error());
        if (auto r = write_pem_file(paths.ca_key, *ca_key_pem, 0600); !r) return std::unexpected(r.error());
        if (auto r = write_pem_file(paths.server_cert, *srv_pem, 0644); !r) return std::unexpected(r.error());
        if (auto r = write_pem_file(paths.server_key, *srv_key_pem, 0600); !r) return std::unexpected(r.error());
    } else {
        std::ifstream ifs(paths.ca_cert, std::ios::binary);
        ca_pem_str.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }

    // Build combined CA bundle = system CAs + local CA so SSL_CERT_FILE keeps trusting public HTTPS too.
    std::string bundle;
    if (std::string sys_bundle = find_system_ca_bundle(); !sys_bundle.empty()) {
        std::ifstream ifs(sys_bundle, std::ios::binary);
        if (ifs) {
            bundle.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
            if (!bundle.empty() && bundle.back() != '\n') bundle.push_back('\n');
        }
    }
    bundle += ca_pem_str;
    if (auto r = write_pem_file(paths.ca_bundle, bundle, 0644); !r) {
        return std::unexpected(r.error());
    }

    return paths;
}

std::expected<UniqueSslCtx, std::string> create_server_ssl_ctx(const LocalCertPaths& paths) {
    UniqueSslCtx ctx(SSL_CTX_new(TLS_server_method()));
    if (!ctx) return std::unexpected("SSL_CTX_new(TLS_server_method) failed: " + openssl_last_error());
    SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
    SSL_CTX_set_mode(ctx.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    SSL_CTX_set_alpn_select_cb(ctx.get(), alpn_select_cb, nullptr);

    if (SSL_CTX_use_certificate_file(ctx.get(), paths.server_cert.c_str(), SSL_FILETYPE_PEM) != 1) {
        return std::unexpected("failed to load server certificate: " + openssl_last_error());
    }
    if (SSL_CTX_use_PrivateKey_file(ctx.get(), paths.server_key.c_str(), SSL_FILETYPE_PEM) != 1) {
        return std::unexpected("failed to load server private key: " + openssl_last_error());
    }
    if (SSL_CTX_check_private_key(ctx.get()) != 1) {
        return std::unexpected("server certificate and key mismatch");
    }
    return ctx;
}

std::expected<UniqueSslCtx, std::string> create_client_ssl_ctx() {
    UniqueSslCtx ctx(SSL_CTX_new(TLS_client_method()));
    if (!ctx) return std::unexpected("SSL_CTX_new(TLS_client_method) failed: " + openssl_last_error());
    SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
    SSL_CTX_set_mode(ctx.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
    if (SSL_CTX_set_default_verify_paths(ctx.get()) != 1) {
        return std::unexpected("SSL_CTX_set_default_verify_paths failed: " + openssl_last_error());
    }
    return ctx;
}

}  // namespace agycm
