#include "cx/common/security.hpp"

#include "cx/common/protocol.hpp"

#include <algorithm>
#include <cctype>
#include <memory>
#include <openssl/evp.h>
#include <sodium.h>
#include <stdexcept>

namespace cx::security {

namespace {
bool is_allowed_ident_char(unsigned char ch) {
    return std::isalnum(ch) != 0 || ch == '_' || ch == '-' || ch == '.';
}

bool normalize_ident(std::string_view raw,
                     std::string_view kind,
                     std::string& display,
                     std::string& canonical,
                     std::string& err) {
    if (raw.size() < 2 || raw.size() > cx::protocol::kMaxNameBytes) {
        err = std::string(kind) + " must be 2 to 32 characters";
        return false;
    }
    for (unsigned char ch : raw) {
        if (!is_allowed_ident_char(ch)) {
            err = std::string(kind) + " may only contain letters, digits, '_', '-', '.'";
            return false;
        }
    }
    if (raw.front() == '.' || raw.back() == '.') {
        err = std::string(kind) + " cannot start or end with '.'";
        return false;
    }
    display.assign(raw);
    canonical.resize(raw.size());
    std::transform(raw.begin(), raw.end(), canonical.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return true;
}
}  // namespace

bool init_crypto() {
    return sodium_init() >= 0;
}

std::string hash_password(std::string_view password,
                          std::uint64_t ops_limit,
                          std::size_t mem_limit_bytes) {
    if (!init_crypto()) {
        throw std::runtime_error("libsodium initialization failed");
    }
    const unsigned long long ops =
        std::max<unsigned long long>(ops_limit, crypto_pwhash_OPSLIMIT_MIN);
    const std::size_t mem =
        std::max<std::size_t>(mem_limit_bytes, crypto_pwhash_MEMLIMIT_MIN);

    char out[crypto_pwhash_STRBYTES]{};
    if (crypto_pwhash_str_alg(out,
                              password.data(),
                              password.size(),
                              ops,
                              mem,
                              crypto_pwhash_ALG_ARGON2ID13) != 0) {
        throw std::runtime_error("Argon2id hashing failed (out of memory)");
    }
    return std::string(out);
}

bool verify_password(std::string_view encoded_hash, std::string_view password) {
    if (!init_crypto() || encoded_hash.empty()) {
        return false;
    }
    std::string hash_z(encoded_hash);
    return crypto_pwhash_str_verify(hash_z.c_str(), password.data(), password.size()) == 0;
}

std::string sha256_hex(std::string_view input) {
    struct CtxDeleter {
        void operator()(EVP_MD_CTX* ctx) const { EVP_MD_CTX_free(ctx); }
    };
    std::unique_ptr<EVP_MD_CTX, CtxDeleter> ctx(EVP_MD_CTX_new());
    if (!ctx) {
        throw std::runtime_error("EVP_MD_CTX_new failed");
    }
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int digest_len = 0;
    if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(ctx.get(), input.data(), input.size()) != 1 ||
        EVP_DigestFinal_ex(ctx.get(), digest, &digest_len) != 1) {
        throw std::runtime_error("SHA-256 digest computation failed");
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest_len * 2);
    for (unsigned int i = 0; i < digest_len; ++i) {
        out.push_back(kHex[(digest[i] >> 4) & 0x0F]);
        out.push_back(kHex[digest[i] & 0x0F]);
    }
    return out;
}

bool normalize_username(std::string_view raw,
                        std::string& display,
                        std::string& canonical,
                        std::string& err) {
    return normalize_ident(raw, "Username", display, canonical, err);
}

bool normalize_group_name(std::string_view raw,
                          std::string& display,
                          std::string& canonical,
                          std::string& err) {
    return normalize_ident(raw, "Group name", display, canonical, err);
}

bool validate_password_policy(std::string_view password, std::string& err) {
    if (password.size() < 4 || password.size() > 128) {
        err = "Password must be 4 to 128 bytes";
        return false;
    }
    if (password.find('\0') != std::string_view::npos) {
        err = "Password cannot contain NUL bytes";
        return false;
    }
    return true;
}

bool validate_chat_text(std::string_view text, std::string& err) {
    if (text.empty()) {
        err = "Message text cannot be empty";
        return false;
    }
    if (text.size() > cx::protocol::kMaxTextBytes) {
        err = "Message text exceeds 4 KiB cap";
        return false;
    }
    if (text.find('\0') != std::string_view::npos) {
        err = "Message text cannot contain NUL bytes";
        return false;
    }
    if (!cx::protocol::is_valid_utf8(text)) {
        err = "Message text must be valid UTF-8";
        return false;
    }
    return true;
}

bool validate_id_token(std::string_view token, std::string& err) {
    if (token.empty() || token.size() > cx::protocol::kMaxIdBytes) {
        err = "Identifier must be 1 to 64 characters";
        return false;
    }
    for (unsigned char ch : token) {
        if (std::isalnum(ch) == 0 && ch != '_' && ch != '-' && ch != '.' && ch != ':') {
            err = "Identifier contains disallowed characters";
            return false;
        }
    }
    return true;
}

std::uint32_t compute_backoff_ms(std::size_t attempt,
                                   std::uint32_t base_ms,
                                   std::uint32_t max_ms) {
    if (base_ms == 0) base_ms = 100;
    if (max_ms < base_ms) max_ms = base_ms;

    std::uint64_t cap = base_ms;
    const std::size_t clamped_attempt = std::min<std::size_t>(attempt, 20);
    cap <<= clamped_attempt;
    if (cap > max_ms) {
        cap = max_ms;
    }
    if (!init_crypto()) {
        return static_cast<std::uint32_t>(cap);
    }
    return randombytes_uniform(static_cast<std::uint32_t>(cap) + 1u);
}

}  // namespace cx::security
