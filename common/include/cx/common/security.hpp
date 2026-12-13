#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace cx::security {

// Must be called once at startup before Argon2id / random helpers.
bool init_crypto();

std::string hash_password(std::string_view password,
                          std::uint64_t ops_limit = 2,
                          std::size_t mem_limit_bytes = 16 * 1024 * 1024);

bool verify_password(std::string_view encoded_hash, std::string_view password);

std::string sha256_hex(std::string_view input);

bool normalize_username(std::string_view raw,
                        std::string& display,
                        std::string& canonical,
                        std::string& err);

bool normalize_group_name(std::string_view raw,
                          std::string& display,
                          std::string& canonical,
                          std::string& err);

bool validate_password_policy(std::string_view password, std::string& err);
bool validate_chat_text(std::string_view text, std::string& err);
bool validate_id_token(std::string_view token, std::string& err);

// Capped exponential backoff with full jitter in [0, min(max_ms, base_ms * 2^attempt)].
std::uint32_t compute_backoff_ms(std::size_t attempt,
                                   std::uint32_t base_ms,
                                   std::uint32_t max_ms);

}  // namespace cx::security
