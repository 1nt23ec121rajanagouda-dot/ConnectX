#pragma once

#include "cx/client/client_core.hpp"
#include "cx/common/config.hpp"
#include "cx/server/server.hpp"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

namespace cx::test {

struct TempCertBundle {
    std::filesystem::path dir;
    std::filesystem::path ca_cert;
    std::filesystem::path rogue_ca_cert;
    std::filesystem::path server_cert;
    std::filesystem::path server_key;
    std::filesystem::path db_path;

    ~TempCertBundle() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

inline void add_x509_ext(X509* cert, X509* issuer, int nid, const char* value) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, const_cast<char*>(value));
    if (!ext) throw std::runtime_error("X509V3_EXT_conf_nid failed");
    X509_add_ext(cert, ext, -1);
    X509_EXTENSION_free(ext);
}

inline void write_pem_cert(const std::filesystem::path& path, X509* cert) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) throw std::runtime_error("Failed to open cert file for write");
    PEM_write_X509(f, cert);
    std::fclose(f);
}

inline void write_pem_key(const std::filesystem::path& path, EVP_PKEY* key) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) throw std::runtime_error("Failed to open key file for write");
    PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
    std::fclose(f);
}

inline std::unique_ptr<TempCertBundle> create_test_env(const std::string& tag) {
    auto b = std::make_unique<TempCertBundle>();
    static std::atomic<int> counter{1};
    b->dir = std::filesystem::temp_directory_path() /
             ("cx_test_" + tag + "_" + std::to_string(::getpid()) + "_" +
              std::to_string(counter.fetch_add(1)));
    std::filesystem::create_directories(b->dir);

    b->ca_cert = b->dir / "ca.crt";
    b->rogue_ca_cert = b->dir / "rogue_ca.crt";
    b->server_cert = b->dir / "server.crt";
    b->server_key = b->dir / "server.key";
    b->db_path = b->dir / "connectx.db";

    auto make_ec_key = []() -> EVP_PKEY* {
        EVP_PKEY* pkey = EVP_EC_gen("P-256");
        if (!pkey) throw std::runtime_error("EVP_EC_gen failed");
        return pkey;
    };

    auto make_ca = [&](const char* cn, EVP_PKEY* ca_key, long serial) -> X509* {
        X509* x = X509_new();
        X509_set_version(x, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(x), serial);
        X509_gmtime_adj(X509_get_notBefore(x), 0);
        X509_gmtime_adj(X509_get_notAfter(x), 3600L * 24 * 30);
        X509_set_pubkey(x, ca_key);
        X509_NAME* name = X509_get_subject_name(x);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>(cn), -1, -1, 0);
        X509_set_issuer_name(x, name);
        add_x509_ext(x, x, NID_basic_constraints, "critical,CA:TRUE");
        add_x509_ext(x, x, NID_key_usage, "critical,keyCertSign,cRLSign");
        X509_sign(x, ca_key, EVP_sha256());
        return x;
    };

    EVP_PKEY* ca_key = make_ec_key();
    X509* ca = make_ca("ConnectX Test CA", ca_key, 1);
    write_pem_cert(b->ca_cert, ca);

    EVP_PKEY* rogue_key = make_ec_key();
    X509* rogue = make_ca("Rogue Untrusted CA", rogue_key, 2);
    write_pem_cert(b->rogue_ca_cert, rogue);

    EVP_PKEY* srv_key = make_ec_key();
    X509* srv = X509_new();
    X509_set_version(srv, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(srv), 10);
    X509_gmtime_adj(X509_get_notBefore(srv), 0);
    X509_gmtime_adj(X509_get_notAfter(srv), 3600L * 24 * 30);
    X509_set_pubkey(srv, srv_key);
    X509_NAME* sname = X509_get_subject_name(srv);
    X509_NAME_add_entry_by_txt(sname, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(srv, X509_get_subject_name(ca));
    add_x509_ext(srv, ca, NID_basic_constraints, "CA:FALSE");
    add_x509_ext(srv, ca, NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1");
    X509_sign(srv, ca_key, EVP_sha256());

    write_pem_cert(b->server_cert, srv);
    write_pem_key(b->server_key, srv_key);

    X509_free(srv);
    X509_free(ca);
    X509_free(rogue);
    EVP_PKEY_free(srv_key);
    EVP_PKEY_free(ca_key);
    EVP_PKEY_free(rogue_key);
    return b;
}

template <typename Pred>
inline bool wait_until(Pred&& pred, int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

}  // namespace cx::test
