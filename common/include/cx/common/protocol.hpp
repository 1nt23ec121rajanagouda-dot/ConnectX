#pragma once

#include <cstddef>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace cx::protocol {

constexpr int kProtocolVersion = 1;
constexpr std::size_t kHeaderBytes = 4;
constexpr std::uint32_t kMaxFrameBytes = 64 * 1024;
constexpr std::size_t kMaxTextBytes = 4 * 1024;
constexpr std::size_t kMaxIdBytes = 64;
constexpr std::size_t kMaxNameBytes = 32;

struct DecodeError {
    bool has_error = false;
    bool fatal = false;
    std::string code;
    std::string message;
};

struct DecodedFrame {
    nlohmann::json json;
    std::size_t wire_bytes = 0;
};

// Strict RFC 3629 UTF-8 validation (rejects overlongs, surrogates, >U+10FFFF, truncated sequences).
bool is_valid_utf8(std::string_view input);

// Encodes a JSON payload into [4-byte big-endian length][UTF-8 JSON bytes].
// Returns false if serialized length is 0 or exceeds kMaxFrameBytes.
bool encode_frame(const nlohmann::json& payload,
                  std::vector<std::uint8_t>& out,
                  std::string& err);

// Incremental framing state machine.
// Checks 4-byte length header against kMaxFrameBytes BEFORE allocating payload buffer.
class FrameDecoder {
public:
    FrameDecoder() { header_buf_.reserve(kHeaderBytes); }

    bool feed(const std::uint8_t* data,
              std::size_t len,
              std::vector<DecodedFrame>& out,
              DecodeError& err);

    void reset();
    [[nodiscard]] bool in_mid_frame() const noexcept;

private:
    enum class State { ReadingHeader, ReadingPayload };

    State state_ = State::ReadingHeader;
    std::vector<std::uint8_t> header_buf_;
    std::vector<std::uint8_t> payload_buf_;
    std::uint32_t expected_len_ = 0;
};

bool validate_envelope(const nlohmann::json& j,
                       std::string& type,
                       std::string& request_id,
                       std::string& err_code,
                       std::string& err_msg);

nlohmann::json make_error_json(std::string_view request_id,
                               std::string_view code,
                               std::string_view message);

nlohmann::json make_ok_json(std::string_view request_id,
                            std::string_view action,
                            nlohmann::json extra = nlohmann::json::object());

nlohmann::json make_ack_json(std::string_view request_id,
                             std::string_view client_message_id,
                             std::int64_t message_id,
                             std::string_view status,
                             std::int64_t timestamp_ms,
                             bool duplicate = false);

}  // namespace cx::protocol
