#include "cx/common/bounded_queue.hpp"
#include "cx/common/protocol.hpp"
#include "cx/common/rate_limiter.hpp"
#include "cx/common/security.hpp"

#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace {

using cx::protocol::DecodeError;
using cx::protocol::DecodedFrame;
using cx::protocol::FrameDecoder;

TEST(ProtocolFramingTest, EncodesAndDecodesSingleAndCoalescedFrames) {
    nlohmann::json j1 = {{"v", 1}, {"type", "PING"}, {"request_id", "r1"}};
    nlohmann::json j2 = {{"v", 1}, {"type", "SEND_PRIVATE"}, {"request_id", "r2"}, {"to", "Rahul"}, {"text", "Hi"}};

    std::vector<std::uint8_t> f1, f2;
    std::string err;
    ASSERT_TRUE(cx::protocol::encode_frame(j1, f1, err)) << err;
    ASSERT_TRUE(cx::protocol::encode_frame(j2, f2, err)) << err;

    std::vector<std::uint8_t> combined = f1;
    combined.insert(combined.end(), f2.begin(), f2.end());

    FrameDecoder dec;
    std::vector<DecodedFrame> out;
    DecodeError derr;
    ASSERT_TRUE(dec.feed(combined.data(), combined.size(), out, derr)) << derr.message;
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].json["type"], "PING");
    EXPECT_EQ(out[1].json["to"], "Rahul");
    EXPECT_FALSE(dec.in_mid_frame());
}

TEST(ProtocolFramingTest, HandlesByteByByteFragmentation) {
    nlohmann::json j = {{"v", 1}, {"type", "SEND_PRIVATE"}, {"request_id", "r9"}, {"text", "hello fragmentation"}};
    std::vector<std::uint8_t> raw;
    std::string err;
    ASSERT_TRUE(cx::protocol::encode_frame(j, raw, err));

    FrameDecoder dec;
    std::vector<DecodedFrame> out;
    DecodeError derr;

    for (std::size_t i = 0; i < raw.size() - 1; ++i) {
        ASSERT_TRUE(dec.feed(&raw[i], 1, out, derr));
        EXPECT_TRUE(out.empty());
        EXPECT_TRUE(dec.in_mid_frame());
    }
    ASSERT_TRUE(dec.feed(&raw.back(), 1, out, derr));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].json["text"], "hello fragmentation");
    EXPECT_FALSE(dec.in_mid_frame());
}

TEST(ProtocolFramingTest, RejectsZeroLengthAndOversizedHeaderBeforeAllocation) {
    FrameDecoder dec;
    std::vector<DecodedFrame> out;
    DecodeError derr;

    std::uint8_t zero_hdr[4] = {0, 0, 0, 0};
    EXPECT_FALSE(dec.feed(zero_hdr, 4, out, derr));
    EXPECT_TRUE(derr.fatal);
    EXPECT_EQ(derr.code, "INVALID_HEADER");

    dec.reset();
    // 65537 = 0x00010001 (> 64 KiB cap)
    std::uint8_t big_hdr[4] = {0x00, 0x01, 0x00, 0x01};
    EXPECT_FALSE(dec.feed(big_hdr, 4, out, derr));
    EXPECT_TRUE(derr.fatal);
    EXPECT_EQ(derr.code, "FRAME_TOO_LARGE");
}

TEST(ProtocolFramingTest, RejectsInvalidUtf8AndMalformedJson) {
    auto send_raw_body = [](const std::string& body, DecodeError& derr) -> bool {
        const std::uint32_t len = static_cast<std::uint32_t>(body.size());
        std::vector<std::uint8_t> frame(4 + len);
        frame[0] = static_cast<std::uint8_t>((len >> 24) & 0xFF);
        frame[1] = static_cast<std::uint8_t>((len >> 16) & 0xFF);
        frame[2] = static_cast<std::uint8_t>((len >> 8) & 0xFF);
        frame[3] = static_cast<std::uint8_t>(len & 0xFF);
        std::memcpy(frame.data() + 4, body.data(), len);
        FrameDecoder dec;
        std::vector<DecodedFrame> out;
        return dec.feed(frame.data(), frame.size(), out, derr);
    };

    DecodeError derr;
    // Invalid UTF-8 (overlong 0xC0 0x80)
    EXPECT_FALSE(send_raw_body(std::string("\xC0\x80", 2), derr));
    EXPECT_EQ(derr.code, "INVALID_UTF8");

    // UTF-16 surrogate U+D800 encoded in UTF-8: ED A0 80
    EXPECT_FALSE(send_raw_body(std::string("\xED\xA0\x80", 3), derr));
    EXPECT_EQ(derr.code, "INVALID_UTF8");

    // Malformed JSON
    EXPECT_FALSE(send_raw_body("{bad json", derr));
    EXPECT_EQ(derr.code, "MALFORMED_JSON");

    // Valid UTF-8 emoji
    EXPECT_TRUE(cx::protocol::is_valid_utf8("Hello 🚀 ConnectX"));
}

TEST(SecurityAndPolicyTest, UsernameNormalizationAndPasswordHashing) {
    ASSERT_TRUE(cx::security::init_crypto());
    std::string disp, canon, err;
    ASSERT_TRUE(cx::security::normalize_username("Raj_01", disp, canon, err));
    EXPECT_EQ(disp, "Raj_01");
    EXPECT_EQ(canon, "raj_01");

    EXPECT_FALSE(cx::security::normalize_username("a", disp, canon, err));
    EXPECT_FALSE(cx::security::normalize_username("bad name", disp, canon, err));

    const std::string hash = cx::security::hash_password("SuperSecret123", 2, 16 * 1024 * 1024);
    EXPECT_NE(hash.find("$argon2id$"), std::string::npos);
    EXPECT_TRUE(cx::security::verify_password(hash, "SuperSecret123"));
    EXPECT_FALSE(cx::security::verify_password(hash, "WrongPass"));

    std::string big_text(4097, 'a');
    EXPECT_FALSE(cx::security::validate_chat_text(big_text, err));
    EXPECT_TRUE(cx::security::validate_chat_text(std::string(4096, 'a'), err));
}

TEST(RateLimiterAndBackoffTest, TokenBucketRefillsAndBackoffWithinCap) {
    cx::common::TokenBucketRateLimiter lim(2.0, 1.0);
    auto t0 = std::chrono::steady_clock::now();
    EXPECT_TRUE(lim.allow_at("u1", t0));
    EXPECT_TRUE(lim.allow_at("u1", t0));
    EXPECT_FALSE(lim.allow_at("u1", t0));
    EXPECT_TRUE(lim.allow_at("u1", t0 + std::chrono::seconds(1)));

    for (std::size_t a = 0; a < 10; ++a) {
        const auto d = cx::security::compute_backoff_ms(a, 100, 1000);
        EXPECT_LE(d, 1000u);
    }
}

TEST(BoundedQueueTest, RejectsWhenFullAndUnblocksOnClose) {
    cx::common::BoundedQueue<int> q(2);
    EXPECT_TRUE(q.try_push(1));
    EXPECT_TRUE(q.try_push(2));
    EXPECT_FALSE(q.try_push(3));
    q.close();
    int val = 0;
    EXPECT_TRUE(q.pop(val));
    EXPECT_EQ(val, 1);
    EXPECT_TRUE(q.pop(val));
    EXPECT_EQ(val, 2);
    EXPECT_FALSE(q.pop(val));
}

}  // namespace
