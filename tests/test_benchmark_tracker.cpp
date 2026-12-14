#include "../benchmarks/bench_tracker.hpp"

#include <gtest/gtest.h>

namespace {

TEST(BenchmarkTrackerTest, RejectsMissingAcksAndDroppedDeliveriesEvenIfMissingIdsZero) {
    cx::bench::BenchTracker tracker(2, 4);
    tracker.set_phase(cx::bench::BenchPhase::TimedWindow);

    // Attempt 0: full success (ACK + delivery + receipt)
    const auto id0 = tracker.register_attempt(0, 1, "user_0", "user_1", 0, 1000, 1000);
    tracker.on_ack(id0, cx::client::RpcResponse{true, false, "", "", {{"message_id", 101}}}, 2000);
    tracker.on_delivery(
        1, {{"client_message_id", "meas-0"}, {"message_id", 101}, {"from", "user_0"}, {"to", "user_1"}},
        3000, false);
    tracker.on_receipt_update({{"message_id", 101}, {"status", "DELIVERED"}});

    // Attempt 1: ACK never arrives AND delivery never arrives -> committed - delivered == 0, MUST STILL FAIL!
    (void)tracker.register_attempt(0, 1, "user_0", "user_1", 0, 1000, 1000);

    tracker.snapshot_at_deadline();
    tracker.set_phase(cx::bench::BenchPhase::Drain);
    const auto s = tracker.finalize();

    EXPECT_FALSE(s.passed);
    EXPECT_EQ(s.offered_count, 2u);
    EXPECT_EQ(s.committed_count, 1u);
    EXPECT_EQ(s.unique_deliveries, 1u);
    EXPECT_EQ(s.missing_deliveries_after_drain, 0u);  // Legacy committed-delivered gap is 0!
    EXPECT_EQ(s.unacknowledged_requests, 1u);
    EXPECT_EQ(s.errors, 1u);
}

TEST(BenchmarkTrackerTest, HandlesOutOfOrderDeliveryBeforeAckAndDetectsWrongRecipient) {
    cx::bench::BenchTracker tracker(2, 4);
    tracker.set_phase(cx::bench::BenchPhase::TimedWindow);

    const auto id0 = tracker.register_attempt(0, 1, "user_0", "user_1", 0, 1000, 1000);
    // Out-of-order: delivery and receipt arrive BEFORE ACK!
    tracker.on_delivery(
        1, {{"client_message_id", "meas-0"}, {"message_id", 55}, {"from", "user_0"}, {"to", "user_1"}},
        1500, false);
    tracker.on_receipt_update({{"message_id", 55}, {"status", "DELIVERED"}});
    tracker.on_ack(id0, cx::client::RpcResponse{true, false, "", "", {{"message_id", 55}}}, 2000);

    // Duplicate before dedup event
    tracker.on_delivery(
        1, {{"client_message_id", "meas-0"}, {"message_id", 55}, {"from", "user_0"}, {"to", "user_1"}},
        2100, true);

    // Attempt 1 delivered to WRONG recipient
    const auto id1 = tracker.register_attempt(0, 2, "user_0", "user_2", 1, 1000, 1000);
    tracker.on_ack(id1, cx::client::RpcResponse{true, false, "", "", {{"message_id", 56}}}, 2200);
    tracker.on_delivery(
        1, {{"client_message_id", "meas-1"}, {"message_id", 56}, {"from", "user_0"}, {"to", "user_1"}},
        2300, false);

    // Cutoff ignores late arrivals
    tracker.snapshot_at_deadline();
    tracker.set_phase(cx::bench::BenchPhase::Closed);
    tracker.on_delivery(
        2, {{"client_message_id", "meas-1"}, {"message_id", 56}, {"from", "user_0"}, {"to", "user_2"}},
        3000, false);

    const auto s = tracker.finalize();
    EXPECT_FALSE(s.passed);
    EXPECT_EQ(s.duplicates_before_dedup, 1u);
    EXPECT_EQ(s.duplicates_after_dedup, 0u);
    EXPECT_EQ(s.wrong_recipients, 1u);
    EXPECT_EQ(s.post_cutoff_deliveries, 1u);
}

TEST(BenchmarkTrackerTest, ValidatesCliArgsAndRejectsUnknownFlags) {
    cx::bench::BenchOptions opt;
    std::string err;
    bool help = false;

    const char* bad_flag[] = {"bench", "--bogus-flag"};
    EXPECT_FALSE(cx::bench::parse_bench_args(2, const_cast<char**>(bad_flag), opt, err, help));

    const char* bad_range[] = {"bench", "--connections", "10", "--active-senders", "10"};
    EXPECT_FALSE(cx::bench::parse_bench_args(5, const_cast<char**>(bad_range), opt, err, help));

    const char* help_flag[] = {"bench", "--help"};
    EXPECT_TRUE(cx::bench::parse_bench_args(2, const_cast<char**>(help_flag), opt, err, help));
    EXPECT_TRUE(help);
}

}  // namespace
