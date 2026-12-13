#include "cx/common/protocol.hpp"

#include "cx/common/security.hpp"
#include "cx/common/time_util.hpp"

#include <algorithm>
#include <cstring>

namespace cx::protocol {

bool is_valid_utf8(std::string_view input) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(input.data());
    const std::size_t n = input.size();
    std::size_t i = 0;

    auto is_cont = [](std::uint8_t b) { return (b & 0xC0u) == 0x80u; };

    while (i < n) {
        const std::uint8_t b0 = bytes[i];
        if (b0 <= 0x7Fu) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 >= n || !is_cont(bytes[i + 1])) return false;
            i += 2;
            continue;
        }
        if (b0 == 0xE0u) {
            if (i + 2 >= n || bytes[i + 1] < 0xA0u || bytes[i + 1] > 0xBFu || !is_cont(bytes[i + 2])) {
                return false;
            }
            i += 3;
            continue;
        }
        if ((b0 >= 0xE1u && b0 <= 0xECu) || (b0 >= 0xEEu && b0 <= 0xEFu)) {
            if (i + 2 >= n || !is_cont(bytes[i + 1]) || !is_cont(bytes[i + 2])) return false;
            i += 3;
            continue;
        }
        if (b0 == 0xEDu) {
            if (i + 2 >= n || bytes[i + 1] < 0x80u || bytes[i + 1] > 0x9Fu || !is_cont(bytes[i + 2])) {
                return false;
            }
            i += 3;
            continue;
        }
        if (b0 == 0xF0u) {
            if (i + 3 >= n || bytes[i + 1] < 0x90u || bytes[i + 1] > 0xBFu ||
                !is_cont(bytes[i + 2]) || !is_cont(bytes[i + 3])) {
                return false;
            }
            i += 4;
            continue;
        }
        if (b0 >= 0xF1u && b0 <= 0xF3u) {
            if (i + 3 >= n || !is_cont(bytes[i + 1]) || !is_cont(bytes[i + 2]) ||
                !is_cont(bytes[i + 3])) {
                return false;
            }
            i += 4;
            continue;
        }
        if (b0 == 0xF4u) {
            if (i + 3 >= n || bytes[i + 1] < 0x80u || bytes[i + 1] > 0x8Fu ||
                !is_cont(bytes[i + 2]) || !is_cont(bytes[i + 3])) {
                return false;
            }
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

bool encode_frame(const nlohmann::json& payload,
                  std::vector<std::uint8_t>& out,
                  std::string& err) {
    const std::string serialized = payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    if (serialized.empty()) {
        err = "Cannot encode empty frame";
        return false;
    }
    if (serialized.size() > kMaxFrameBytes) {
        err = "Serialized frame exceeds 64 KiB cap";
        return false;
    }

    const std::uint32_t len = static_cast<std::uint32_t>(serialized.size());
    out.resize(kHeaderBytes + len);
    out[0] = static_cast<std::uint8_t>((len >> 24) & 0xFFu);
    out[1] = static_cast<std::uint8_t>((len >> 16) & 0xFFu);
    out[2] = static_cast<std::uint8_t>((len >> 8) & 0xFFu);
    out[3] = static_cast<std::uint8_t>(len & 0xFFu);
    std::memcpy(out.data() + kHeaderBytes, serialized.data(), len);
    return true;
}

void FrameDecoder::reset() {
    state_ = State::ReadingHeader;
    header_buf_.clear();
    payload_buf_.clear();
    expected_len_ = 0;
}

bool FrameDecoder::in_mid_frame() const noexcept {
    return !header_buf_.empty() || state_ == State::ReadingPayload;
}

bool FrameDecoder::feed(const std::uint8_t* data,
                        std::size_t len,
                        std::vector<DecodedFrame>& out,
                        DecodeError& err) {
    err = DecodeError{};
    std::size_t offset = 0;

    while (offset < len) {
        if (state_ == State::ReadingHeader) {
            const std::size_t need = kHeaderBytes - header_buf_.size();
            const std::size_t take = std::min(need, len - offset);
            header_buf_.insert(header_buf_.end(), data + offset, data + offset + take);
            offset += take;

            if (header_buf_.size() == kHeaderBytes) {
                expected_len_ = (static_cast<std::uint32_t>(header_buf_[0]) << 24) |
                                (static_cast<std::uint32_t>(header_buf_[1]) << 16) |
                                (static_cast<std::uint32_t>(header_buf_[2]) << 8) |
                                static_cast<std::uint32_t>(header_buf_[3]);
                if (expected_len_ == 0) {
                    err = DecodeError{true, true, "INVALID_HEADER", "Zero-length frame is not allowed"};
                    return false;
                }
                if (expected_len_ > kMaxFrameBytes) {
                    // Reject BEFORE allocating payload buffer.
                    err = DecodeError{true, true, "FRAME_TOO_LARGE", "Frame length exceeds 64 KiB cap"};
                    return false;
                }
                payload_buf_.clear();
                payload_buf_.reserve(expected_len_);
                header_buf_.clear();
                state_ = State::ReadingPayload;
            }
        } else {
            const std::size_t need = expected_len_ - payload_buf_.size();
            const std::size_t take = std::min(need, len - offset);
            payload_buf_.insert(payload_buf_.end(), data + offset, data + offset + take);
            offset += take;

            if (payload_buf_.size() == expected_len_) {
                const std::string_view sv(reinterpret_cast<const char*>(payload_buf_.data()),
                                          payload_buf_.size());
                if (!is_valid_utf8(sv)) {
                    err = DecodeError{true, true, "INVALID_UTF8", "Frame payload is not valid UTF-8"};
                    return false;
                }
                nlohmann::json parsed = nlohmann::json::parse(sv, nullptr, false);
                if (parsed.is_discarded() || !parsed.is_object()) {
                    err = DecodeError{true, true, "MALFORMED_JSON", "Frame payload must be a JSON object"};
                    return false;
                }
                out.push_back(DecodedFrame{std::move(parsed), kHeaderBytes + expected_len_});
                payload_buf_.clear();
                expected_len_ = 0;
                state_ = State::ReadingHeader;
            }
        }
    }

    return true;
}

bool validate_envelope(const nlohmann::json& j,
                       std::string& type,
                       std::string& request_id,
                       std::string& err_code,
                       std::string& err_msg) {
    if (!j.contains("v") || !j["v"].is_number_integer() || j["v"].get<int>() != kProtocolVersion) {
        err_code = "UNSUPPORTED_VERSION";
        err_msg = "Unsupported or missing protocol version 'v' (expected 1)";
        return false;
    }
    if (!j.contains("type") || !j["type"].is_string()) {
        err_code = "VALIDATION_ERROR";
        err_msg = "Missing or invalid string field 'type'";
        return false;
    }
    type = j["type"].get<std::string>();
    if (type.empty() || type.size() > 64) {
        err_code = "VALIDATION_ERROR";
        err_msg = "Invalid message 'type' length";
        return false;
    }

    request_id.clear();
    if (j.contains("request_id")) {
        if (!j["request_id"].is_string()) {
            err_code = "VALIDATION_ERROR";
            err_msg = "Field 'request_id' must be a string";
            return false;
        }
        request_id = j["request_id"].get<std::string>();
        std::string id_err;
        if (!cx::security::validate_id_token(request_id, id_err)) {
            err_code = "VALIDATION_ERROR";
            err_msg = "Invalid 'request_id': " + id_err;
            return false;
        }
    }
    return true;
}

nlohmann::json make_error_json(std::string_view request_id,
                               std::string_view code,
                               std::string_view message) {
    nlohmann::json j{
        {"v", kProtocolVersion},
        {"type", "ERROR"},
        {"code", code},
        {"message", message},
    };
    if (!request_id.empty()) {
        j["request_id"] = request_id;
    }
    return j;
}

nlohmann::json make_ok_json(std::string_view request_id,
                            std::string_view action,
                            nlohmann::json extra) {
    nlohmann::json j = extra.is_object() ? std::move(extra) : nlohmann::json::object();
    j["v"] = kProtocolVersion;
    j["type"] = "OK";
    j["action"] = action;
    if (!request_id.empty()) {
        j["request_id"] = request_id;
    }
    return j;
}

nlohmann::json make_ack_json(std::string_view request_id,
                             std::string_view client_message_id,
                             std::int64_t message_id,
                             std::string_view status,
                             std::int64_t timestamp_ms,
                             bool duplicate) {
    nlohmann::json j{
        {"v", kProtocolVersion},
        {"type", "ACK"},
        {"client_message_id", client_message_id},
        {"message_id", message_id},
        {"status", status},
        {"timestamp_ms", timestamp_ms},
        {"timestamp_utc", cx::common::format_utc_iso8601(timestamp_ms)},
        {"duplicate", duplicate},
    };
    if (!request_id.empty()) {
        j["request_id"] = request_id;
    }
    return j;
}

}  // namespace cx::protocol
