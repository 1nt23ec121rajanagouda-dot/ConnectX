#include "test_helpers.hpp"

#include "cx/common/metrics.hpp"
#include "cx/common/security.hpp"
#include "cx/common/time_util.hpp"
#include "cx/db/db_executor.hpp"
#include "cx/db/store.hpp"

#include <atomic>
#include <boost/asio/io_context.hpp>
#include <boost/asio/strand.hpp>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <gtest/gtest.h>
#include <mutex>
#include <sqlite3.h>
#include <string>
#include <thread>
#include <vector>

namespace {

struct TempDbDir {
    std::filesystem::path dir;
    std::filesystem::path db_path;

    explicit TempDbDir(const std::string& tag) {
        static std::atomic<int> counter{1};
        dir = std::filesystem::temp_directory_path() /
              ("cx_batch_test_" + tag + "_" + std::to_string(::getpid()) + "_" +
               std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(dir);
        db_path = dir / "test.db";
    }

    ~TempDbDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

struct TestReply {
    boost::asio::io_context io;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> guard{
        boost::asio::make_work_guard(io)};
    std::thread th{[this] { io.run(); }};

    ~TestReply() {
        guard.reset();
        io.stop();
        if (th.joinable()) th.join();
    }

    boost::asio::any_io_executor make_strand() {
        return boost::asio::make_strand(io);
    }
};

int abort_commit_hook(void*) {
    return 1;
}

int query_count(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
    int val = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        val = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return val;
}

cx::common::ServerConfig make_server_cfg(const cx::test::TempCertBundle& env, std::uint16_t port = 0) {
    cx::common::ServerConfig cfg;
    cfg.bind_host = "127.0.0.1";
    cfg.port = port;
    cfg.io_threads = 2;
    cfg.auth_workers = 2;
    cfg.db_path = env.db_path.string();
    cfg.tls_cert_file = env.server_cert.string();
    cfg.tls_key_file = env.server_key.string();
    cfg.log_level = "error";
    cfg.login_rate_burst = 100.0;
    cfg.login_rate_per_sec = 50.0;
    cfg.message_rate_burst = 1000.0;
    cfg.message_rate_per_sec = 1000.0;
    return cfg;
}

cx::common::ClientConfig make_client_cfg(const cx::test::TempCertBundle& env, std::uint16_t port) {
    cx::common::ClientConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = port;
    cfg.ca_cert_file = env.ca_cert.string();
    cfg.server_hostname = "localhost";
    cfg.auto_reconnect = false;
    cfg.heartbeat_interval_sec = 30;
    return cfg;
}

}  // namespace

TEST(DbBatchingTest, IsolatesPartialFailureInsideMultiOpBatchWithSavepoints) {
    TempDbDir tmp("partial_failure");
    cx::db::Store store;
    std::string err;
    ASSERT_TRUE(store.open_and_migrate(tmp.db_path.string(), 5000, err)) << err;

    cx::db::UserRecord alice, bob, charlie;
    ASSERT_EQ(store.create_user("alice", "alice", "hash", 1000, alice).status,
              cx::db::StoreStatus::Ok);
    ASSERT_EQ(store.create_user("bob", "bob", "hash", 1000, bob).status,
              cx::db::StoreStatus::Ok);
    ASSERT_EQ(store.create_user("charlie", "charlie", "hash", 1000, charlie).status,
              cx::db::StoreStatus::Ok);

    auto pre = store.store_private_message(alice.id, "pre-1", "bob", "hello", "h0", 1000);
    ASSERT_EQ(pre.status, cx::db::StoreStatus::Ok);

    // Trigger failure AFTER INSERT INTO messages has already executed inside op #1
    const std::string trig_sql =
        "CREATE TEMP TRIGGER fail_charlie_recip BEFORE INSERT ON message_recipients "
        "WHEN NEW.recipient_id = " +
        std::to_string(charlie.id) +
        " BEGIN SELECT RAISE(ABORT, 'injected recipient failure'); END;";
    ASSERT_EQ(sqlite3_exec(store.db_handle(), trig_sql.c_str(), nullptr, nullptr, nullptr),
              SQLITE_OK);

    std::vector<cx::db::BatchWriteItem> items(5);
    items[0].kind = cx::db::BatchWriteItem::Kind::PrivateMessage;
    items[0].priv = {alice.id, "b-ok-1", "bob", "ok1", "h1", 2000};

    items[1].kind = cx::db::BatchWriteItem::Kind::PrivateMessage;
    items[1].priv = {alice.id, "b-fail-recip", "charlie", "fail-mid", "h2", 2001};

    items[2].kind = cx::db::BatchWriteItem::Kind::PrivateMessage;
    items[2].priv = {alice.id, "b-missing", "no_such_user", "missing", "h3", 2002};

    items[3].kind = cx::db::BatchWriteItem::Kind::PrivateMessage;
    items[3].priv = {alice.id, "b-ok-2", "bob", "ok2", "h4", 2003};

    items[4].kind = cx::db::BatchWriteItem::Kind::MarkDelivered;
    items[4].deliv = {bob.id, {pre.message.id}, 2004};

    std::vector<cx::db::BatchWriteResult> results;
    std::string commit_err;
    ASSERT_TRUE(store.execute_write_batch(items, results, commit_err)) << commit_err;
    ASSERT_EQ(results.size(), 5u);

    EXPECT_EQ(results[0].priv.status, cx::db::StoreStatus::Ok);
    EXPECT_EQ(results[1].priv.status, cx::db::StoreStatus::InternalError);
    EXPECT_EQ(results[2].priv.status, cx::db::StoreStatus::NotFound);
    EXPECT_EQ(results[3].priv.status, cx::db::StoreStatus::Ok);
    EXPECT_TRUE(results[4].deliv.ok);
    ASSERT_EQ(results[4].deliv.transitions.size(), 1u);
    EXPECT_EQ(results[4].deliv.transitions[0].message_id, pre.message.id);

    // Savepoint rollback must remove op #1's partial messages insert while preserving siblings
    EXPECT_EQ(query_count(store.db_handle(),
                          "SELECT COUNT(*) FROM messages WHERE client_message_id = 'b-fail-recip';"),
              0);
    EXPECT_EQ(query_count(store.db_handle(),
                          "SELECT COUNT(*) FROM messages WHERE client_message_id IN ('b-ok-1', 'b-ok-2');"),
              2);
    EXPECT_EQ(query_count(store.db_handle(),
                          "SELECT status FROM message_recipients WHERE message_id = 1;"),
              1);
    store.close();
}

TEST(DbBatchingTest, RollsBackAllWritesAndSuppressesSuccessOnFailedOuterCommit) {
    TempDbDir tmp("commit_fail");
    auto metrics = std::make_shared<cx::common::ServerMetrics>();
    TestReply reply;
    cx::db::DbExecutor exec(metrics, 64, 32, std::chrono::milliseconds(20));
    std::string err;
    ASSERT_TRUE(exec.start(tmp.db_path.string(), 5000, err)) << err;

    cx::db::UserRecord alice, bob;
    cx::db::StoredMessageResult pre;
    exec.run_sync([&](cx::db::Store& store) {
        EXPECT_EQ(store.create_user("alice", "alice", "hash", 1000, alice).status,
                  cx::db::StoreStatus::Ok);
        EXPECT_EQ(store.create_user("bob", "bob", "hash", 1000, bob).status,
                  cx::db::StoreStatus::Ok);
        pre = store.store_private_message(alice.id, "pre-commit", "bob", "initial", "hp", 1000);
        EXPECT_EQ(pre.status, cx::db::StoreStatus::Ok);
        return 0;
    });

    // Install commit failure hook via barrier, hold worker briefly so next writes coalesce into 1 batch
    std::promise<void> hook_installed;
    std::promise<void> release_hook_barrier;
    auto release_fut = release_hook_barrier.get_future().share();
    ASSERT_TRUE(exec.submit(
        reply.make_strand(),
        [&](cx::db::Store& store) {
            sqlite3_commit_hook(store.db_handle(), &abort_commit_hook, nullptr);
            hook_installed.set_value();
            release_fut.wait();
            return 0;
        },
        [](int) {}));
    hook_installed.get_future().wait();

    std::promise<cx::db::StoredMessageResult> p1, p2;
    std::promise<cx::db::BatchDeliveredResult> d1;
    ASSERT_TRUE(exec.submit_private_message(
        reply.make_strand(),
        {alice.id, "fail-batch-1", "bob", "body1", "h1", 2000},
        [&](cx::db::StoredMessageResult r) { p1.set_value(std::move(r)); }));
    ASSERT_TRUE(exec.submit_private_message(
        reply.make_strand(),
        {alice.id, "fail-batch-2", "bob", "body2", "h2", 2001},
        [&](cx::db::StoredMessageResult r) { p2.set_value(std::move(r)); }));
    ASSERT_TRUE(exec.submit_mark_delivered(
        reply.make_strand(),
        {bob.id, {pre.message.id}, 2002},
        [&](cx::db::BatchDeliveredResult r) { d1.set_value(std::move(r)); }));

    release_hook_barrier.set_value();

    const auto r1 = p1.get_future().get();
    const auto r2 = p2.get_future().get();
    const auto rd = d1.get_future().get();

    EXPECT_EQ(r1.status, cx::db::StoreStatus::InternalError);
    EXPECT_EQ(r2.status, cx::db::StoreStatus::InternalError);
    EXPECT_FALSE(rd.ok);
    EXPECT_TRUE(rd.transitions.empty());

    // Remove commit hook and verify DB is completely untouched and recovers cleanly
    std::promise<void> hook_removed;
    ASSERT_TRUE(exec.submit(
        reply.make_strand(),
        [&](cx::db::Store& store) {
            sqlite3_commit_hook(store.db_handle(), nullptr, nullptr);
            EXPECT_EQ(query_count(store.db_handle(), "SELECT COUNT(*) FROM messages;"), 1);
            EXPECT_EQ(query_count(store.db_handle(),
                                  "SELECT status FROM message_recipients WHERE message_id = 1;"),
                      0);
            return 0;
        },
        [&](int) { hook_removed.set_value(); }));
    hook_removed.get_future().wait();

    std::promise<cx::db::StoredMessageResult> p3;
    ASSERT_TRUE(exec.submit_private_message(
        reply.make_strand(),
        {alice.id, "recover-1", "bob", "recovered", "hr", 3000},
        [&](cx::db::StoredMessageResult r) { p3.set_value(std::move(r)); }));
    EXPECT_EQ(p3.get_future().get().status, cx::db::StoreStatus::Ok);
    exec.stop();
}

TEST(DbBatchingTest, QueueSaturationRejectsDeterministicallyWithoutDroppingAcceptedWork) {
    TempDbDir tmp("saturation");
    auto metrics = std::make_shared<cx::common::ServerMetrics>();
    TestReply reply;
    cx::db::DbExecutor exec(metrics, /*queue_capacity=*/4, 32, std::chrono::microseconds(250));
    std::string err;
    ASSERT_TRUE(exec.start(tmp.db_path.string(), 5000, err)) << err;

    cx::db::UserRecord alice, bob;
    cx::db::StoredMessageResult pre;
    exec.run_sync([&](cx::db::Store& store) {
        EXPECT_EQ(store.create_user("alice", "alice", "hash", 1000, alice).status,
                  cx::db::StoreStatus::Ok);
        EXPECT_EQ(store.create_user("bob", "bob", "hash", 1000, bob).status,
                  cx::db::StoreStatus::Ok);
        pre = store.store_private_message(alice.id, "seed", "bob", "seed", "hs", 1000);
        return 0;
    });

    std::promise<void> worker_busy;
    std::promise<void> release_worker;
    auto release_fut = release_worker.get_future().share();
    ASSERT_TRUE(exec.submit(
        reply.make_strand(),
        [&](cx::db::Store&) {
            worker_busy.set_value();
            release_fut.wait();
            return 0;
        },
        [](int) {}));
    worker_busy.get_future().wait();

    std::atomic<int> accepted_done{0};
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(exec.submit_private_message(
            reply.make_strand(),
            {alice.id, "sat-" + std::to_string(i), "bob", "hi", "hh", 2000 + i},
            [&](cx::db::StoredMessageResult r) {
                EXPECT_EQ(r.status, cx::db::StoreStatus::Ok);
                accepted_done.fetch_add(1);
            }));
    }
    ASSERT_TRUE(exec.submit_mark_delivered(
        reply.make_strand(),
        {bob.id, {pre.message.id}, 2005},
        [&](cx::db::BatchDeliveredResult r) {
            EXPECT_TRUE(r.ok);
            EXPECT_EQ(r.transitions.size(), 1u);
            accepted_done.fetch_add(1);
        }));

    // Queue capacity is 4: next enqueue attempts must fail immediately without blocking
    EXPECT_FALSE(exec.submit_private_message(
        reply.make_strand(),
        {alice.id, "overflow-msg", "bob", "hi", "hh", 2010},
        [](cx::db::StoredMessageResult) { FAIL() << "Overflow op should not run"; }));
    EXPECT_FALSE(exec.submit_mark_delivered(
        reply.make_strand(),
        {bob.id, {pre.message.id}, 2011},
        [](cx::db::BatchDeliveredResult) { FAIL() << "Overflow receipt should not run"; }));

    release_worker.set_value();
    ASSERT_TRUE(cx::test::wait_until([&] { return accepted_done.load() == 4; }, 5000));
    exec.stop();

    EXPECT_EQ(metrics->db_queue_rejected.load(), 2u);
    EXPECT_EQ(metrics->db_queue_high_water.load(), 4u);

    cx::db::Store verify;
    ASSERT_TRUE(verify.open_and_migrate(tmp.db_path.string(), 5000, err)) << err;
    EXPECT_EQ(query_count(verify.db_handle(), "SELECT COUNT(*) FROM messages;"), 4);
    EXPECT_EQ(query_count(verify.db_handle(),
                          "SELECT status FROM message_recipients WHERE message_id = 1;"),
              1);
    verify.close();
}

TEST(DbBatchingTest, BarrierFlushesWriteBatchInStrictOrderBeforeReadAndGroupChange) {
    TempDbDir tmp("order_barrier");
    auto metrics = std::make_shared<cx::common::ServerMetrics>();
    TestReply reply;
    cx::db::DbExecutor exec(metrics, 64, 32, std::chrono::microseconds(1000));
    std::string err;
    ASSERT_TRUE(exec.start(tmp.db_path.string(), 5000, err)) << err;

    cx::db::UserRecord alice, bob;
    exec.run_sync([&](cx::db::Store& store) {
        EXPECT_EQ(store.create_user("alice", "alice", "hash", 1000, alice).status,
                  cx::db::StoreStatus::Ok);
        EXPECT_EQ(store.create_user("bob", "bob", "hash", 1000, bob).status,
                  cx::db::StoreStatus::Ok);
        EXPECT_EQ(store.create_group(alice.id, "devs", "devs", 1000).status,
                  cx::db::StoreStatus::Ok);
        EXPECT_EQ(store.invite_to_group(alice.id, "devs", "bob", 1000).status,
                  cx::db::StoreStatus::Ok);
        EXPECT_EQ(store.respond_group_invite(bob.id, "devs", true, 1000).status,
                  cx::db::StoreStatus::Ok);
        return 0;
    });

    std::promise<void> worker_held, release_worker;
    auto release_fut = release_worker.get_future().share();
    ASSERT_TRUE(exec.submit(
        reply.make_strand(),
        [&](cx::db::Store&) {
            worker_held.set_value();
            release_fut.wait();
            return 0;
        },
        [](int) {}));
    worker_held.get_future().wait();

    // Queue: Write(ord-1), Write(ord-2), Barrier(fetch_history), Write(ord-3),
    // Barrier(leave_group(bob)), Barrier(store_group_message(bob) -> must fail!)
    std::promise<cx::db::HistoryResult> hist_promise;
    std::promise<cx::db::StoredMessageResult> w3_promise;
    std::promise<cx::db::StoredMessageResult> grp_after_leave;

    ASSERT_TRUE(exec.submit_private_message(
        reply.make_strand(),
        {alice.id, "ord-1", "bob", "first", "h1", 2000},
        [](cx::db::StoredMessageResult r) { EXPECT_EQ(r.status, cx::db::StoreStatus::Ok); }));
    ASSERT_TRUE(exec.submit_private_message(
        reply.make_strand(),
        {alice.id, "ord-2", "bob", "second", "h2", 2001},
        [](cx::db::StoredMessageResult r) { EXPECT_EQ(r.status, cx::db::StoreStatus::Ok); }));
    ASSERT_TRUE(exec.submit(
        reply.make_strand(),
        [&](cx::db::Store& store) {
            return store.fetch_history(alice.id, "private", "bob", 0, 50);
        },
        [&](cx::db::HistoryResult h) { hist_promise.set_value(std::move(h)); }));
    ASSERT_TRUE(exec.submit_private_message(
        reply.make_strand(),
        {alice.id, "ord-3", "bob", "third", "h3", 2002},
        [&](cx::db::StoredMessageResult r) { w3_promise.set_value(std::move(r)); }));
    ASSERT_TRUE(exec.submit(
        reply.make_strand(),
        [&](cx::db::Store& store) { return store.leave_group(bob.id, "devs", 2003); },
        [](cx::db::ActionResult r) { EXPECT_EQ(r.status, cx::db::StoreStatus::Ok); }));
    ASSERT_TRUE(exec.submit(
        reply.make_strand(),
        [&](cx::db::Store& store) {
            return store.store_group_message(bob.id, "grp-after", "devs", "blocked", "hg", 2004);
        },
        [&](cx::db::StoredMessageResult r) { grp_after_leave.set_value(std::move(r)); }));

    release_worker.set_value();

    const auto hist = hist_promise.get_future().get();
    const auto r3 = w3_promise.get_future().get();
    const auto grp = grp_after_leave.get_future().get();
    ASSERT_EQ(hist.status, cx::db::StoreStatus::Ok);
    ASSERT_EQ(hist.messages.size(), 2u);
    EXPECT_EQ(hist.messages[0].client_message_id, "ord-1");
    EXPECT_EQ(hist.messages[1].client_message_id, "ord-2");
    EXPECT_EQ(r3.status, cx::db::StoreStatus::Ok);
    EXPECT_EQ(grp.status, cx::db::StoreStatus::Forbidden);
    exec.stop();
}

TEST(DbBatchingTest, GracefulDrainCommitsAllQueuedWritesBeforeStopReturns) {
    TempDbDir tmp("graceful_drain");
    auto metrics = std::make_shared<cx::common::ServerMetrics>();
    TestReply reply;
    cx::db::DbExecutor exec(metrics, 256, 32, std::chrono::microseconds(250));
    std::string err;
    ASSERT_TRUE(exec.start(tmp.db_path.string(), 5000, err)) << err;

    cx::db::UserRecord alice, bob;
    exec.run_sync([&](cx::db::Store& store) {
        EXPECT_EQ(store.create_user("alice", "alice", "hash", 1000, alice).status,
                  cx::db::StoreStatus::Ok);
        EXPECT_EQ(store.create_user("bob", "bob", "hash", 1000, bob).status,
                  cx::db::StoreStatus::Ok);
        return 0;
    });

    for (int i = 0; i < 32; ++i) {
        ASSERT_TRUE(exec.submit_private_message(
            reply.make_strand(),
            {alice.id, "drain-" + std::to_string(i), "bob", "msg", "hd", 3000 + i},
            [](cx::db::StoredMessageResult) {}));
    }
    exec.stop();

    cx::db::Store verify;
    ASSERT_TRUE(verify.open_and_migrate(tmp.db_path.string(), 5000, err)) << err;
    EXPECT_EQ(query_count(verify.db_handle(), "SELECT COUNT(*) FROM messages;"), 32);
    verify.close();
}

TEST(ServerConcurrencyIntegrationTest,
     ConcurrentDuplicateSendsOrderedDeliveryAndReceiptPersistenceAfterRestart) {
    auto env = cx::test::create_test_env("concurrency_restart");
    auto scfg = make_server_cfg(*env);

    {
        cx::server::Server server(scfg);
        std::string err;
        ASSERT_TRUE(server.start(err)) << err;

        auto ccfg = make_client_cfg(*env, server.bound_port());
        auto alice = std::make_shared<cx::client::ClientCore>(ccfg);
        auto bob = std::make_shared<cx::client::ClientCore>(ccfg);

        std::mutex b_mu, a_mu;
        std::vector<nlohmann::json> bob_msgs;
        std::vector<nlohmann::json> alice_receipts;
        {
            cx::client::ClientCallbacks acbs;
            acbs.on_receipt_update = [&](const nlohmann::json& j) {
                std::lock_guard<std::mutex> lk(a_mu);
                alice_receipts.push_back(j);
            };
            alice->set_callbacks(std::move(acbs));

            cx::client::ClientCallbacks bcbs;
            bcbs.on_chat_message = [&](const nlohmann::json& j) {
                std::lock_guard<std::mutex> lk(b_mu);
                bob_msgs.push_back(j);
            };
            bob->set_callbacks(std::move(bcbs));
        }

        ASSERT_TRUE(alice->connect_sync(5000, err)) << err;
        ASSERT_TRUE(bob->connect_sync(5000, err)) << err;
        ASSERT_TRUE(alice->request_sync({{"v", 1}, {"type", "REGISTER"}, {"username", "alice"}, {"password", "Secret123!"}}).ok);
        ASSERT_TRUE(bob->request_sync({{"v", 1}, {"type", "REGISTER"}, {"username", "bob"}, {"password", "Secret123!"}}).ok);
        ASSERT_TRUE(alice->request_sync({{"v", 1}, {"type", "LOGIN"}, {"username", "alice"}, {"password", "Secret123!"}}).ok);
        ASSERT_TRUE(bob->request_sync({{"v", 1}, {"type", "LOGIN"}, {"username", "bob"}, {"password", "Secret123!"}}).ok);

        // Concurrent duplicate sends sharing same idempotency key + conflict check
        std::atomic<int> dup_done{0};
        std::vector<std::int64_t> dup_msg_ids(4, 0);
        for (int i = 0; i < 4; ++i) {
            alice->send_private("bob", "same-body", "dup-key-1", [&, idx = i](const cx::client::RpcResponse& r) {
                EXPECT_TRUE(r.ok);
                dup_msg_ids[idx] = r.payload.value("message_id", std::int64_t{0});
                dup_done.fetch_add(1);
            });
        }
        ASSERT_TRUE(cx::test::wait_until([&] { return dup_done.load() == 4; }, 5000));
        for (int i = 1; i < 4; ++i) {
            EXPECT_EQ(dup_msg_ids[i], dup_msg_ids[0]);
        }
        EXPECT_GE(server.metrics()->messages_idempotent_hits.load(), 1u);

        auto conflict = alice->request_sync({{"v", 1},
                                             {"type", "SEND_PRIVATE"},
                                             {"to", "bob"},
                                             {"text", "different-body"},
                                             {"client_message_id", "dup-key-1"}});
        EXPECT_FALSE(conflict.ok);
        EXPECT_EQ(conflict.code, "IDEMPOTENCY_CONFLICT");

        // Ordered pipelined delivery under batching (40 distinct messages)
        std::atomic<int> pipe_done{0};
        for (int i = 0; i < 40; ++i) {
            alice->send_private(
                "bob",
                "seq-" + std::to_string(i),
                "pipe-" + std::to_string(i),
                [&](const cx::client::RpcResponse& r) {
                    EXPECT_TRUE(r.ok);
                    pipe_done.fetch_add(1);
                });
        }
        ASSERT_TRUE(cx::test::wait_until([&] { return pipe_done.load() == 40; }, 5000));
        ASSERT_TRUE(cx::test::wait_until([&] {
            std::lock_guard<std::mutex> lk(b_mu);
            return bob_msgs.size() == 41;  // 1 dup + 40 pipelined
        }, 5000));
        ASSERT_TRUE(cx::test::wait_until([&] {
            std::lock_guard<std::mutex> lk(a_mu);
            return alice_receipts.size() >= 41;
        }, 5000));

        {
            std::lock_guard<std::mutex> lk(b_mu);
            std::int64_t prev_id = 0;
            for (const auto& m : bob_msgs) {
                const auto mid = m.value("message_id", std::int64_t{0});
                EXPECT_GT(mid, prev_id);
                prev_id = mid;
            }
            for (int i = 0; i < 40; ++i) {
                EXPECT_EQ(bob_msgs[1 + i].value("text", ""), "seq-" + std::to_string(i));
            }
        }

        alice->disconnect();
        bob->disconnect();
        server.stop();
    }

    // Restart server on the same DB and verify DELIVERED receipts persisted
    {
        cx::server::Server server2(scfg);
        std::string err;
        ASSERT_TRUE(server2.start(err)) << err;
        auto ccfg = make_client_cfg(*env, server2.bound_port());
        auto alice = std::make_shared<cx::client::ClientCore>(ccfg);
        auto bob = std::make_shared<cx::client::ClientCore>(ccfg);

        ASSERT_TRUE(alice->connect_sync(5000, err)) << err;
        ASSERT_TRUE(bob->connect_sync(5000, err)) << err;
        auto alogin = alice->request_sync({{"v", 1}, {"type", "LOGIN"}, {"username", "alice"}, {"password", "Secret123!"}});
        auto blogin = bob->request_sync({{"v", 1}, {"type", "LOGIN"}, {"username", "bob"}, {"password", "Secret123!"}});
        ASSERT_TRUE(alogin.ok);
        ASSERT_TRUE(blogin.ok);
        EXPECT_EQ(blogin.payload.value("pending_replay_count", -1), 0);

        auto hist_sync = alice->request_sync({{"v", 1},
                                              {"type", "FETCH_HISTORY"},
                                              {"conversation_type", "private"},
                                              {"target", "bob"},
                                              {"before_id", 0},
                                              {"limit", 100}});
        ASSERT_TRUE(hist_sync.ok);
        ASSERT_EQ(hist_sync.payload["messages"].size(), 41u);
        for (const auto& hm : hist_sync.payload["messages"]) {
            EXPECT_EQ(hm.value("delivery_status", -1), 1);
        }

        alice->disconnect();
        bob->disconnect();
        server2.stop();
    }
}

TEST(ServerConcurrencyIntegrationTest, BoundedQueueSaturationReturnsServerBusyAndPreservesState) {
    auto env = cx::test::create_test_env("srv_saturation");
    auto scfg = make_server_cfg(*env);
    scfg.db_queue_capacity = 2;
    scfg.db_batch_max_ops = 1;
    scfg.db_batch_max_wait_us = 0;
    scfg.max_pending_out_frames = 2048;
    scfg.max_pending_out_bytes = 8 * 1024 * 1024;
    scfg.message_rate_burst = 10000.0;
    scfg.message_rate_per_sec = 10000.0;

    cx::server::Server server(scfg);
    std::string err;
    ASSERT_TRUE(server.start(err)) << err;

    auto ccfg = make_client_cfg(*env, server.bound_port());
    auto alice = std::make_shared<cx::client::ClientCore>(ccfg);
    auto bob = std::make_shared<cx::client::ClientCore>(ccfg);

    std::atomic<int> bob_received{0};
    {
        cx::client::ClientCallbacks bcbs;
        bcbs.on_chat_message = [&](const nlohmann::json&) { bob_received.fetch_add(1); };
        bob->set_callbacks(std::move(bcbs));
    }

    ASSERT_TRUE(alice->connect_sync(5000, err)) << err;
    ASSERT_TRUE(bob->connect_sync(5000, err)) << err;
    ASSERT_TRUE(alice->request_sync({{"v", 1}, {"type", "REGISTER"}, {"username", "alice"}, {"password", "Secret123!"}}).ok);
    ASSERT_TRUE(bob->request_sync({{"v", 1}, {"type", "REGISTER"}, {"username", "bob"}, {"password", "Secret123!"}}).ok);
    ASSERT_TRUE(alice->request_sync({{"v", 1}, {"type", "LOGIN"}, {"username", "alice"}, {"password", "Secret123!"}}).ok);
    ASSERT_TRUE(bob->request_sync({{"v", 1}, {"type", "LOGIN"}, {"username", "bob"}, {"password", "Secret123!"}}).ok);

    constexpr int kBurst = 500;
    std::atomic<int> done{0};
    std::atomic<int> ok_cnt{0};
    std::atomic<int> busy_cnt{0};
    for (int i = 0; i < kBurst; ++i) {
        alice->send_private("bob", "flood-" + std::to_string(i), "sat-" + std::to_string(i),
                            [&](const cx::client::RpcResponse& r) {
                                if (r.ok) {
                                    ok_cnt.fetch_add(1);
                                } else if (r.code == "SERVER_BUSY") {
                                    busy_cnt.fetch_add(1);
                                }
                                done.fetch_add(1);
                            });
    }
    ASSERT_TRUE(cx::test::wait_until([&] { return done.load() == kBurst; }, 8000));
    ASSERT_TRUE(cx::test::wait_until([&] { return bob_received.load() == ok_cnt.load(); }, 5000))
        << "ok=" << ok_cnt.load() << " busy=" << busy_cnt.load()
        << " bob_received=" << bob_received.load()
        << " slow_disc=" << server.metrics()->slow_reader_disconnects.load()
        << " db_ack_rej=" << server.metrics()->db_ack_delivered_rejected.load();

    EXPECT_GT(ok_cnt.load(), 0);
    EXPECT_GT(busy_cnt.load(), 0);
    EXPECT_EQ(ok_cnt.load() + busy_cnt.load(), kBurst);
    EXPECT_EQ(server.metrics()->db_send_private_rejected.load(),
              static_cast<std::uint64_t>(busy_cnt.load()));

    alice->disconnect();
    bob->disconnect();
    server.stop();
}
