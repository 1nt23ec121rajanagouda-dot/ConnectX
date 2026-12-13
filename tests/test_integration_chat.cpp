#include "test_helpers.hpp"

#include <gtest/gtest.h>
#include <mutex>
#include <vector>

namespace {

struct RecordedClient {
    std::shared_ptr<cx::client::ClientCore> core;
    std::mutex mu;
    std::vector<nlohmann::json> messages;
    std::vector<nlohmann::json> broadcasts;
    std::vector<nlohmann::json> receipts;
    std::vector<nlohmann::json> auth_events;
    bool session_replaced = false;

    void bind_callbacks() {
        cx::client::ClientCallbacks cbs;
        cbs.on_auth_ok = [this](const nlohmann::json& j) {
            std::lock_guard<std::mutex> lock(mu);
            auth_events.push_back(j);
        };
        cbs.on_chat_message = [this](const nlohmann::json& j) {
            std::lock_guard<std::mutex> lock(mu);
            messages.push_back(j);
        };
        cbs.on_broadcast = [this](const nlohmann::json& j) {
            std::lock_guard<std::mutex> lock(mu);
            broadcasts.push_back(j);
        };
        cbs.on_receipt_update = [this](const nlohmann::json& j) {
            std::lock_guard<std::mutex> lock(mu);
            receipts.push_back(j);
        };
        cbs.on_session_replaced = [this](const std::string&) {
            std::lock_guard<std::mutex> lock(mu);
            session_replaced = true;
        };
        core->set_callbacks(std::move(cbs));
    }

    std::size_t message_count() {
        std::lock_guard<std::mutex> lock(mu);
        return messages.size();
    }
};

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
    cfg.message_rate_burst = 200.0;
    cfg.message_rate_per_sec = 100.0;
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

TEST(IntegrationChatTest, FullRajRahulSnehaDemoWithServerRestartAndAssertions) {
    auto env = cx::test::create_test_env("raj_rahul_sneha");
    auto server = std::make_unique<cx::server::Server>(make_server_cfg(*env, 0));
    std::string err;
    ASSERT_TRUE(server->start(err)) << err;
    const std::uint16_t port = server->bound_port();
    ASSERT_GT(port, 0);

    auto make_client = [&](std::uint16_t p) {
        auto rc = std::make_shared<RecordedClient>();
        rc->core = std::make_shared<cx::client::ClientCore>(make_client_cfg(*env, p));
        rc->bind_callbacks();
        return rc;
    };

    auto raj = make_client(port);
    auto rahul = make_client(port);
    auto sneha = make_client(port);

    ASSERT_TRUE(raj->core->connect_sync(5000, err)) << err;
    ASSERT_TRUE(rahul->core->connect_sync(5000, err)) << err;
    ASSERT_TRUE(sneha->core->connect_sync(5000, err)) << err;

    const std::string pw_raj = "RajPass!2026";
    const std::string pw_rahul = "RahulPass!2026";
    const std::string pw_sneha = "SnehaPass!2026";

    ASSERT_TRUE(raj->core->request_sync({{"type", "REGISTER"}, {"username", "Raj"}, {"password", pw_raj}}).ok);
    ASSERT_TRUE(rahul->core->request_sync({{"type", "REGISTER"}, {"username", "Rahul"}, {"password", pw_rahul}}).ok);
    ASSERT_TRUE(sneha->core->request_sync({{"type", "REGISTER"}, {"username", "Sneha"}, {"password", pw_sneha}}).ok);

    // Duplicate registration fails
    auto dup_reg = raj->core->request_sync({{"type", "REGISTER"}, {"username", "raj"}, {"password", "Other1234"}});
    EXPECT_FALSE(dup_reg.ok);
    EXPECT_EQ(dup_reg.code, "USERNAME_TAKEN");

    ASSERT_TRUE(raj->core->request_sync({{"type", "LOGIN"}, {"username", "Raj"}, {"password", pw_raj}}).ok);
    ASSERT_TRUE(rahul->core->request_sync({{"type", "LOGIN"}, {"username", "Rahul"}, {"password", pw_rahul}}).ok);
    ASSERT_TRUE(sneha->core->request_sync({{"type", "LOGIN"}, {"username", "Sneha"}, {"password", pw_sneha}}).ok);

    // 1. Raj privately messages Rahul; Sneha sees nothing.
    auto dm1 = raj->core->request_sync({
        {"type", "SEND_PRIVATE"},
        {"to", "Rahul"},
        {"client_message_id", "dm-1"},
        {"text", "Hi Rahul, private 1"},
    });
    ASSERT_TRUE(dm1.ok) << dm1.message;
    EXPECT_EQ(dm1.payload["status"], "STORED");
    const std::int64_t dm1_id = dm1.payload["message_id"].get<std::int64_t>();

    ASSERT_TRUE(cx::test::wait_until([&] { return rahul->message_count() == 1; }));
    EXPECT_EQ(sneha->message_count(), 0u);
    EXPECT_EQ(rahul->messages[0]["from"], "Raj");
    EXPECT_EQ(rahul->messages[0]["text"], "Hi Rahul, private 1");

    // 2. Raj creates group "team" with Rahul; Sneha cannot post or fetch history until admitted.
    ASSERT_TRUE(raj->core->request_sync({{"type", "GROUP_CREATE"}, {"group", "team"}}).ok);
    ASSERT_TRUE(raj->core->request_sync({{"type", "GROUP_INVITE"}, {"group", "team"}, {"username", "Rahul"}}).ok);
    ASSERT_TRUE(rahul->core->request_sync({{"type", "GROUP_ACCEPT"}, {"group", "team"}}).ok);

    auto sneha_post = sneha->core->request_sync({
        {"type", "SEND_GROUP"},
        {"group", "team"},
        {"client_message_id", "s-unauth"},
        {"text", "Intruder message"},
    });
    EXPECT_FALSE(sneha_post.ok);
    EXPECT_EQ(sneha_post.code, "FORBIDDEN");

    auto sneha_hist = sneha->core->request_sync({
        {"type", "FETCH_HISTORY"},
        {"conversation_type", "group"},
        {"target", "team"},
    });
    EXPECT_FALSE(sneha_hist.ok);
    EXPECT_EQ(sneha_hist.code, "FORBIDDEN");

    auto grp1 = raj->core->request_sync({
        {"type", "SEND_GROUP"},
        {"group", "team"},
        {"client_message_id", "grp-1"},
        {"text", "Welcome Rahul to team!"},
    });
    ASSERT_TRUE(grp1.ok);
    ASSERT_TRUE(cx::test::wait_until([&] { return rahul->message_count() == 2; }));
    EXPECT_EQ(sneha->message_count(), 0u);

    // Admit Sneha; Sneha cannot see pre-join group message
    ASSERT_TRUE(raj->core->request_sync({{"type", "GROUP_INVITE"}, {"group", "team"}, {"username", "Sneha"}}).ok);
    ASSERT_TRUE(sneha->core->request_sync({{"type", "GROUP_ACCEPT"}, {"group", "team"}}).ok);

    auto sneha_hist_after = sneha->core->request_sync({
        {"type", "FETCH_HISTORY"},
        {"conversation_type", "group"},
        {"target", "team"},
    });
    ASSERT_TRUE(sneha_hist_after.ok);
    EXPECT_TRUE(sneha_hist_after.payload["messages"].empty());

    // 3. Rahul disconnects; Raj sends a 2nd private message + transient broadcast.
    rahul->core->disconnect();
    ASSERT_TRUE(cx::test::wait_until([&] { return server->registry().count() == 2; }));

    auto dm2 = raj->core->request_sync({
        {"type", "SEND_PRIVATE"},
        {"to", "Rahul"},
        {"client_message_id", "dm-2"},
        {"text", "Offline durable DM #2"},
    });
    ASSERT_TRUE(dm2.ok);
    const std::int64_t dm2_id = dm2.payload["message_id"].get<std::int64_t>();
    EXPECT_GT(dm2_id, dm1_id);

    // Retry same client_message_id returns original message_id cleanly
    auto dm2_retry = raj->core->request_sync({
        {"type", "SEND_PRIVATE"},
        {"to", "Rahul"},
        {"client_message_id", "dm-2"},
        {"text", "Offline durable DM #2"},
    });
    ASSERT_TRUE(dm2_retry.ok);
    EXPECT_EQ(dm2_retry.payload["message_id"].get<std::int64_t>(), dm2_id);
    EXPECT_TRUE(dm2_retry.payload["duplicate"].get<bool>());

    // Transient broadcast reaches Raj and Sneha only, never replayed to offline Rahul
    ASSERT_TRUE(raj->core->request_sync({{"type", "BROADCAST"}, {"text", "Transient alert"}}).ok);
    ASSERT_TRUE(cx::test::wait_until([&] {
        std::lock_guard<std::mutex> l(sneha->mu);
        return sneha->broadcasts.size() == 1;
    }));

    // 4. Server restarts on new port with the SAME database!
    raj->core->disconnect();
    sneha->core->disconnect();
    server->stop();
    server.reset();

    server = std::make_unique<cx::server::Server>(make_server_cfg(*env, 0));
    ASSERT_TRUE(server->start(err)) << err;
    const std::uint16_t port2 = server->bound_port();

    auto raj2 = make_client(port2);
    auto rahul2 = make_client(port2);
    ASSERT_TRUE(raj2->core->connect_sync(5000, err)) << err;
    ASSERT_TRUE(rahul2->core->connect_sync(5000, err)) << err;

    ASSERT_TRUE(raj2->core->request_sync({{"type", "LOGIN"}, {"username", "Raj"}, {"password", pw_raj}}).ok);
    auto rahul_login = rahul2->core->request_sync({{"type", "LOGIN"}, {"username", "Rahul"}, {"password", pw_rahul}});
    ASSERT_TRUE(rahul_login.ok) << rahul_login.message;

    // Verify persisted unread count in AUTH_OK conversations summary
    bool found_raj_unread = false;
    for (const auto& c : rahul_login.payload["conversations"]) {
        if (c["conversation_type"] == "private" && c["target"] == "Raj") {
            EXPECT_GE(c["unread_count"].get<int>(), 1);
            found_raj_unread = true;
        }
    }
    EXPECT_TRUE(found_raj_unread);

    // Offline message #2 arrives ONCE and broadcast is NOT replayed
    ASSERT_TRUE(cx::test::wait_until([&] { return rahul2->message_count() == 1; }));
    EXPECT_EQ(rahul2->messages[0]["message_id"].get<std::int64_t>(), dm2_id);
    EXPECT_EQ(rahul2->messages[0]["text"], "Offline durable DM #2");
    EXPECT_TRUE(rahul2->messages[0]["replayed"].get<bool>());
    EXPECT_TRUE(rahul2->broadcasts.empty());

    // Rahul marks conversation read -> Raj receives READ receipt update
    auto mr = rahul2->core->request_sync({
        {"type", "MARK_READ"},
        {"conversation_type", "private"},
        {"target", "Raj"},
        {"up_to_message_id", dm2_id},
    });
    ASSERT_TRUE(mr.ok);

    ASSERT_TRUE(cx::test::wait_until([&] {
        std::lock_guard<std::mutex> l(raj2->mu);
        for (const auto& r : raj2->receipts) {
            if (r["message_id"].get<std::int64_t>() == dm2_id && r["status"] == "READ") {
                return true;
            }
        }
        return false;
    }));

    raj2->core->disconnect();
    rahul2->core->disconnect();
    server->stop();
}

TEST(IntegrationSecurityTest, NegativeTlsAuthSpoofingAndStaleSessionTests) {
    auto env = cx::test::create_test_env("security_neg");
    auto server = std::make_unique<cx::server::Server>(make_server_cfg(*env, 0));
    std::string err;
    ASSERT_TRUE(server->start(err)) << err;
    const std::uint16_t port = server->bound_port();

    // 1. Untrusted CA certificate must fail TLS handshake
    {
        auto cfg = make_client_cfg(*env, port);
        cfg.ca_cert_file = env->rogue_ca_cert.string();
        auto c = std::make_shared<cx::client::ClientCore>(cfg);
        EXPECT_FALSE(c->connect_sync(4000, err));
    }

    // 2. Wrong hostname must fail TLS hostname verification
    {
        auto cfg = make_client_cfg(*env, port);
        cfg.server_hostname = "evil.example.com";
        auto c = std::make_shared<cx::client::ClientCore>(cfg);
        EXPECT_FALSE(c->connect_sync(4000, err));
    }

    // 3. Valid TLS client: wrong password fails, spoofed `from` is ignored, stale session doesn't kill new one
    auto c1 = std::make_shared<RecordedClient>();
    c1->core = std::make_shared<cx::client::ClientCore>(make_client_cfg(*env, port));
    c1->bind_callbacks();
    ASSERT_TRUE(c1->core->connect_sync(5000, err)) << err;

    ASSERT_TRUE(c1->core->request_sync({{"type", "REGISTER"}, {"username", "Alice"}, {"password", "Alice1234"}}).ok);
    ASSERT_TRUE(c1->core->request_sync({{"type", "REGISTER"}, {"username", "Bob"}, {"password", "Bob12345"}}).ok);

    auto bad_pw = c1->core->request_sync({{"type", "LOGIN"}, {"username", "Alice"}, {"password", "WrongPass"}});
    EXPECT_FALSE(bad_pw.ok);
    EXPECT_EQ(bad_pw.code, "AUTH_FAILED");

    ASSERT_TRUE(c1->core->request_sync({{"type", "LOGIN"}, {"username", "Alice"}, {"password", "Alice1234"}}).ok);

    auto bob = std::make_shared<RecordedClient>();
    bob->core = std::make_shared<cx::client::ClientCore>(make_client_cfg(*env, port));
    bob->bind_callbacks();
    ASSERT_TRUE(bob->core->connect_sync(5000, err)) << err;
    ASSERT_TRUE(bob->core->request_sync({{"type", "LOGIN"}, {"username", "Bob"}, {"password", "Bob12345"}}).ok);

    // Spoofed `from` field must be ignored; sender is Alice!
    ASSERT_TRUE(c1->core->request_sync({
        {"type", "SEND_PRIVATE"},
        {"from", "AdminSpoof"},
        {"to", "Bob"},
        {"client_message_id", "spoof-1"},
        {"text", "Who sent this?"},
    }).ok);
    ASSERT_TRUE(cx::test::wait_until([&] { return bob->message_count() == 1; }));
    EXPECT_EQ(bob->messages[0]["from"], "Alice");

    // Repeated login replaces c1 with c2; c1's disconnect must NOT remove c2 from OnlineRegistry
    auto c2 = std::make_shared<RecordedClient>();
    c2->core = std::make_shared<cx::client::ClientCore>(make_client_cfg(*env, port));
    c2->bind_callbacks();
    ASSERT_TRUE(c2->core->connect_sync(5000, err)) << err;
    ASSERT_TRUE(c2->core->request_sync({{"type", "LOGIN"}, {"username", "Alice"}, {"password", "Alice1234"}}).ok);

    ASSERT_TRUE(cx::test::wait_until([&] {
        std::lock_guard<std::mutex> l(c1->mu);
        return c1->session_replaced;
    }));
    c1->core->disconnect();

    // Give server a moment to process c1 socket close, then Bob sends DM to Alice (must reach c2!)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_TRUE(bob->core->request_sync({
        {"type", "SEND_PRIVATE"},
        {"to", "Alice"},
        {"client_message_id", "after-replace-1"},
        {"text", "Still online on c2"},
    }).ok);
    ASSERT_TRUE(cx::test::wait_until([&] { return c2->message_count() == 1; }));
    EXPECT_EQ(c2->messages[0]["text"], "Still online on c2");

    c2->core->disconnect();
    bob->core->disconnect();
    server->stop();
}

}  // namespace
