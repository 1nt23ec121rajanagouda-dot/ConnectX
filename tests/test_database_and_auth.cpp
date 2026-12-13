#include "cx/common/security.hpp"
#include "cx/db/store.hpp"

#include <filesystem>
#include <gtest/gtest.h>

namespace {

class TempDbFixture : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(cx::security::init_crypto());
        db_path_ = std::filesystem::temp_directory_path() /
                   ("connectx_db_test_" + std::to_string(::getpid()) + "_" +
                    std::to_string(seq_++) + ".db");
        std::string err;
        ASSERT_TRUE(store_.open_and_migrate(db_path_.string(), 5000, err)) << err;
    }

    void TearDown() override {
        store_.close();
        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(db_path_.string() + "-wal", ec);
        std::filesystem::remove(db_path_.string() + "-shm", ec);
    }

    static inline int seq_ = 1;
    std::filesystem::path db_path_;
    cx::db::Store store_;
};

TEST_F(TempDbFixture, MigrationsAndUniqueCanonicalUsernames) {
    EXPECT_EQ(store_.schema_version(), 2);

    cx::db::UserRecord u1, u2;
    auto r1 = store_.create_user("Raj", "raj", "hash1", 1000, u1);
    EXPECT_EQ(r1.status, cx::db::StoreStatus::Ok);

    auto r2 = store_.create_user("RAJ", "raj", "hash2", 1001, u2);
    EXPECT_EQ(r2.status, cx::db::StoreStatus::AlreadyExists);
    EXPECT_EQ(r2.error_code, "USERNAME_TAKEN");
}

TEST_F(TempDbFixture, IdempotencyAndMonotonicReceipts) {
    cx::db::UserRecord raj, rahul;
    ASSERT_EQ(store_.create_user("Raj", "raj", "h1", 100, raj).status, cx::db::StoreStatus::Ok);
    ASSERT_EQ(store_.create_user("Rahul", "rahul", "h2", 101, rahul).status, cx::db::StoreStatus::Ok);

    const std::string body = "Hello Rahul!";
    const std::string sha = cx::security::sha256_hex("private|rahul|" + body);

    auto s1 = store_.store_private_message(raj.id, "cid-1", "rahul", body, sha, 200);
    ASSERT_EQ(s1.status, cx::db::StoreStatus::Ok);
    const std::int64_t mid = s1.message.id;
    ASSERT_GT(mid, 0);

    // Retry identical payload returns original message_id
    auto s2 = store_.store_private_message(raj.id, "cid-1", "rahul", body, sha, 205);
    ASSERT_EQ(s2.status, cx::db::StoreStatus::Duplicate);
    EXPECT_EQ(s2.message.id, mid);

    // Reuse same client_message_id for different payload fails
    auto s3 = store_.store_private_message(
        raj.id, "cid-1", "rahul", "Different", cx::security::sha256_hex("private|rahul|Different"), 210);
    EXPECT_EQ(s3.status, cx::db::StoreStatus::Conflict);
    EXPECT_EQ(s3.error_code, "IDEMPOTENCY_CONFLICT");

    // Monotonic receipts: STORED -> READ -> DELIVERED attempt does not regress
    std::vector<cx::db::ReceiptTransition> read_tx;
    auto mr = store_.mark_conversation_read(rahul.id, "private", "raj", mid, 300, read_tx);
    ASSERT_EQ(mr.status, cx::db::StoreStatus::Ok);
    ASSERT_EQ(read_tx.size(), 1u);
    EXPECT_EQ(read_tx[0].new_status, 2);

    auto deliv_tx = store_.mark_delivered(rahul.id, {mid}, 310);
    EXPECT_TRUE(deliv_tx.empty());
}

TEST_F(TempDbFixture, GroupMembershipPeriodsGatingAndLastOwnerRule) {
    cx::db::UserRecord raj, rahul, sneha;
    ASSERT_EQ(store_.create_user("Raj", "raj", "h1", 100, raj).status, cx::db::StoreStatus::Ok);
    ASSERT_EQ(store_.create_user("Rahul", "rahul", "h2", 101, rahul).status, cx::db::StoreStatus::Ok);
    ASSERT_EQ(store_.create_user("Sneha", "sneha", "h3", 102, sneha).status, cx::db::StoreStatus::Ok);

    ASSERT_EQ(store_.create_group(raj.id, "team", "team", 200).status, cx::db::StoreStatus::Ok);
    ASSERT_EQ(store_.invite_to_group(raj.id, "team", "rahul", 201).status, cx::db::StoreStatus::Ok);
    ASSERT_EQ(store_.respond_group_invite(rahul.id, "team", true, 202).status, cx::db::StoreStatus::Ok);

    // Last-owner rule: Raj cannot leave while Rahul is in the group
    auto leave_fail = store_.leave_group(raj.id, "team", 203);
    EXPECT_EQ(leave_fail.status, cx::db::StoreStatus::Conflict);
    EXPECT_EQ(leave_fail.error_code, "OWNER_TRANSFER_REQUIRED");

    // Message 1 before Sneha joins
    auto m1 = store_.store_group_message(
        raj.id, "g1", "team", "pre-sneha", cx::security::sha256_hex("group|team|pre-sneha"), 210);
    ASSERT_EQ(m1.status, cx::db::StoreStatus::Ok);

    // Sneha joins
    ASSERT_EQ(store_.invite_to_group(raj.id, "team", "sneha", 220).status, cx::db::StoreStatus::Ok);
    ASSERT_EQ(store_.respond_group_invite(sneha.id, "team", true, 221).status, cx::db::StoreStatus::Ok);

    // Message 2 while Sneha is a member
    auto m2 = store_.store_group_message(
        raj.id, "g2", "team", "during-sneha-1", cx::security::sha256_hex("group|team|during-sneha-1"), 230);
    ASSERT_EQ(m2.status, cx::db::StoreStatus::Ok);

    // Sneha removed
    ASSERT_EQ(store_.remove_group_member(raj.id, "team", "sneha", 240).status, cx::db::StoreStatus::Ok);

    // Removed Sneha cannot fetch history
    auto hist_removed = store_.fetch_history(sneha.id, "group", "team", 0, 50);
    EXPECT_EQ(hist_removed.status, cx::db::StoreStatus::Forbidden);

    // Message 3 while Sneha is removed (missed period)
    auto m3 = store_.store_group_message(
        raj.id, "g3", "team", "missed-by-sneha", cx::security::sha256_hex("group|team|missed-by-sneha"), 250);
    ASSERT_EQ(m3.status, cx::db::StoreStatus::Ok);

    // Sneha rejoins
    ASSERT_EQ(store_.invite_to_group(raj.id, "team", "sneha", 260).status, cx::db::StoreStatus::Ok);
    ASSERT_EQ(store_.respond_group_invite(sneha.id, "team", true, 261).status, cx::db::StoreStatus::Ok);

    // Message 4 after Sneha rejoins
    auto m4 = store_.store_group_message(
        raj.id, "g4", "team", "after-rejoin", cx::security::sha256_hex("group|team|after-rejoin"), 270);
    ASSERT_EQ(m4.status, cx::db::StoreStatus::Ok);

    auto hist_sneha = store_.fetch_history(sneha.id, "group", "team", 0, 50);
    ASSERT_EQ(hist_sneha.status, cx::db::StoreStatus::Ok);
    ASSERT_EQ(hist_sneha.messages.size(), 2u);
    EXPECT_EQ(hist_sneha.messages[0].body, "during-sneha-1");
    EXPECT_EQ(hist_sneha.messages[1].body, "after-rejoin");
}

}  // namespace
