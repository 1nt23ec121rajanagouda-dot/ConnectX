#include "test_helpers.hpp"
#include "cx/server/session.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/write.hpp>
#include <gtest/gtest.h>
#include <mutex>
#include <set>
#include <vector>

namespace {

TEST(ResilienceTest, SlowConsumerDisconnectedAndHealthyClientStaysResponsive) {
    auto env = cx::test::create_test_env("slow_reader");
    cx::common::ServerConfig scfg;
    scfg.bind_host = "127.0.0.1";
    scfg.port = 0;
    scfg.io_threads = 2;
    scfg.auth_workers = 1;
    scfg.db_path = env->db_path.string();
    scfg.tls_cert_file = env->server_cert.string();
    scfg.tls_key_file = env->server_key.string();
    scfg.max_pending_out_frames = 32;
    scfg.max_pending_out_bytes = 16384;
    scfg.message_rate_burst = 5000.0;
    scfg.message_rate_per_sec = 5000.0;
    scfg.log_level = "error";

    auto server = std::make_unique<cx::server::Server>(scfg);
    std::string err;
    ASSERT_TRUE(server->start(err)) << err;
    const std::uint16_t port = server->bound_port();

    cx::common::ClientConfig ccfg;
    ccfg.host = "127.0.0.1";
    ccfg.port = port;
    ccfg.ca_cert_file = env->ca_cert.string();
    ccfg.server_hostname = "localhost";
    ccfg.auto_reconnect = false;

    auto sender = std::make_shared<cx::client::ClientCore>(ccfg);
    ASSERT_TRUE(sender->connect_sync(5000, err)) << err;
    ASSERT_TRUE(sender->request_sync({{"type", "REGISTER"}, {"username", "Sender"}, {"password", "Pass1234"}}).ok);
    ASSERT_TRUE(sender->request_sync({{"type", "REGISTER"}, {"username", "SlowBob"}, {"password", "Pass1234"}}).ok);
    ASSERT_TRUE(sender->request_sync({{"type", "LOGIN"}, {"username", "Sender"}, {"password", "Pass1234"}}).ok);

    // Connect SlowBob using raw SSL socket, login, and STOP calling read() so TCP receive window fills
    boost::asio::io_context raw_io;
    boost::asio::ssl::context raw_ssl(boost::asio::ssl::context::tls_client);
    raw_ssl.load_verify_file(env->ca_cert.string());
    raw_ssl.set_verify_mode(boost::asio::ssl::verify_peer);
    boost::asio::ssl::stream<boost::asio::ip::tcp::socket> slow_sock(raw_io, raw_ssl);

    // Set tiny SO_RCVBUF so kernel TCP window fills quickly, forcing server async_write to queue
    boost::asio::ip::tcp::resolver res(raw_io);
    boost::asio::connect(slow_sock.lowest_layer(), res.resolve("127.0.0.1", std::to_string(port)));
    boost::system::error_code buf_ec;
    slow_sock.lowest_layer().set_option(boost::asio::socket_base::receive_buffer_size(1024), buf_ec);
    slow_sock.handshake(boost::asio::ssl::stream_base::client);

    std::vector<std::uint8_t> login_frame;
    ASSERT_TRUE(cx::protocol::encode_frame(
        {{"v", 1}, {"type", "LOGIN"}, {"request_id", "l1"}, {"username", "SlowBob"}, {"password", "Pass1234"}},
        login_frame, err));
    boost::asio::write(slow_sock, boost::asio::buffer(login_frame));

    // Read ONLY AUTH_OK frame, then freeze reading completely
    std::uint8_t hdr[4]{};
    boost::asio::read(slow_sock, boost::asio::buffer(hdr, 4));
    const std::uint32_t auth_len =
        (uint32_t(hdr[0]) << 24) | (uint32_t(hdr[1]) << 16) | (uint32_t(hdr[2]) << 8) | hdr[3];
    std::vector<std::uint8_t> auth_body(auth_len);
    boost::asio::read(slow_sock, boost::asio::buffer(auth_body));

    // Flood up to 250 x 3.8 KiB durable private messages (~950 KiB) using request_sync so sender
    // keeps <= 1 ACK in flight while SlowBob's unread socket overflows server write_queue_.
    const std::string payload(3800, 'Z');
    int acked_ok = 0;
    for (int i = 0; i < 250; ++i) {
        auto ack = sender->request_sync({
            {"type", "SEND_PRIVATE"},
            {"to", "SlowBob"},
            {"client_message_id", "flood-" + std::to_string(i)},
            {"text", payload},
        });
        ASSERT_TRUE(ack.ok) << ack.message;
        ++acked_ok;
        if (server->metrics()->slow_reader_disconnects.load() > 0 && i > 20) {
            break;
        }
    }

    EXPECT_TRUE(cx::test::wait_until(
        [&] { return server->metrics()->slow_reader_disconnects.load() >= 1; }, 10000));

    // Verify healthy sender remains responsive
    auto ping = sender->request_sync({{"type", "PING"}}, 2000);
    EXPECT_TRUE(ping.ok);

    boost::system::error_code close_ec;
    slow_sock.lowest_layer().close(close_ec);

    // SlowBob reconnects via real ClientCore and recovers all stored messages without loss
    std::mutex mu;
    std::set<std::string> recovered_cids;
    auto bob_recovered = std::make_shared<cx::client::ClientCore>(ccfg);
    cx::client::ClientCallbacks cbs;
    cbs.on_chat_message = [&](const nlohmann::json& j) {
        std::lock_guard<std::mutex> l(mu);
        recovered_cids.insert(j.value("client_message_id", ""));
    };
    bob_recovered->set_callbacks(std::move(cbs));
    ASSERT_TRUE(bob_recovered->connect_sync(5000, err)) << err;
    ASSERT_TRUE(bob_recovered->request_sync({{"type", "LOGIN"}, {"username", "SlowBob"}, {"password", "Pass1234"}}).ok);

    EXPECT_TRUE(cx::test::wait_until([&] {
        std::lock_guard<std::mutex> l(mu);
        return recovered_cids.count("flood-0") == 1 &&
               recovered_cids.size() == static_cast<std::size_t>(acked_ok);
    }, 8000));

    bob_recovered->disconnect();
    sender->disconnect();
    server->stop();
}

TEST(ResilienceTest, IdleTimeoutAndReconnectDuringLiveTrafficNoDuplicates) {
    auto env = cx::test::create_test_env("reconnect_live");
    cx::common::ServerConfig scfg;
    scfg.bind_host = "127.0.0.1";
    scfg.port = 0;
    scfg.io_threads = 2;
    scfg.auth_workers = 1;
    scfg.db_path = env->db_path.string();
    scfg.tls_cert_file = env->server_cert.string();
    scfg.tls_key_file = env->server_key.string();
    scfg.idle_timeout_sec = 2;
    scfg.message_rate_burst = 500.0;
    scfg.message_rate_per_sec = 200.0;
    scfg.log_level = "error";

    auto server = std::make_unique<cx::server::Server>(scfg);
    std::string err;
    ASSERT_TRUE(server->start(err)) << err;
    const std::uint16_t port = server->bound_port();

    cx::common::ClientConfig ccfg;
    ccfg.host = "127.0.0.1";
    ccfg.port = port;
    ccfg.ca_cert_file = env->ca_cert.string();
    ccfg.server_hostname = "localhost";
    ccfg.auto_reconnect = false;
    ccfg.heartbeat_interval_sec = 0;

    // 1. Verify idle connection is dropped cleanly after idle_timeout_sec
    auto idle_client = std::make_shared<cx::client::ClientCore>(ccfg);
    ASSERT_TRUE(idle_client->connect_sync(5000, err)) << err;
    EXPECT_TRUE(cx::test::wait_until(
        [&] { return idle_client->connection_state() == cx::client::ConnectionState::Disconnected; },
        5000));

    // 2. Verify reconnect during live traffic loses 0 messages and deduplicates repeats
    auto sender = std::make_shared<cx::client::ClientCore>(ccfg);
    ASSERT_TRUE(sender->connect_sync(5000, err)) << err;
    ASSERT_TRUE(sender->request_sync({{"type", "REGISTER"}, {"username", "Alice"}, {"password", "Pass1234"}}).ok);
    ASSERT_TRUE(sender->request_sync({{"type", "REGISTER"}, {"username", "Bob"}, {"password", "Pass1234"}}).ok);
    ASSERT_TRUE(sender->request_sync({{"type", "LOGIN"}, {"username", "Alice"}, {"password", "Pass1234"}}).ok);

    cx::common::ClientConfig reconn_cfg = ccfg;
    reconn_cfg.auto_reconnect = true;
    reconn_cfg.reconnect_base_ms = 50;
    reconn_cfg.reconnect_max_ms = 200;
    reconn_cfg.heartbeat_interval_sec = 1;

    std::mutex mu;
    std::vector<std::int64_t> delivered_ids;
    std::set<std::int64_t> unique_ids;
    auto bob = std::make_shared<cx::client::ClientCore>(reconn_cfg);
    cx::client::ClientCallbacks bob_cbs;
    bob_cbs.on_chat_message = [&](const nlohmann::json& j) {
        std::lock_guard<std::mutex> l(mu);
        const auto id = j["message_id"].get<std::int64_t>();
        delivered_ids.push_back(id);
        unique_ids.insert(id);
    };
    bob->set_callbacks(std::move(bob_cbs));
    ASSERT_TRUE(bob->connect_sync(5000, err)) << err;
    ASSERT_TRUE(bob->request_sync({{"type", "LOGIN"}, {"username", "Bob"}, {"password", "Pass1234"}}).ok);

    const int total_msgs = 30;
    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(sender->request_sync({
            {"type", "SEND_PRIVATE"},
            {"to", "Bob"},
            {"client_message_id", "live-" + std::to_string(i)},
            {"text", "msg-" + std::to_string(i)},
        }).ok);
    }

    // Force Bob's active server session to drop while Alice keeps sending
    for (const auto& s : server->registry().snapshot_sessions()) {
        if (s->username() == "Bob") {
            s->close_with_reason("SIMULATED_DROP");
            break;
        }
    }

    for (int i = 10; i < total_msgs; ++i) {
        ASSERT_TRUE(sender->request_sync({
            {"type", "SEND_PRIVATE"},
            {"to", "Bob"},
            {"client_message_id", "live-" + std::to_string(i)},
            {"text", "msg-" + std::to_string(i)},
        }).ok);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }

    ASSERT_TRUE(cx::test::wait_until([&] {
        std::lock_guard<std::mutex> l(mu);
        return unique_ids.size() == static_cast<std::size_t>(total_msgs);
    }, 8000));

    {
        std::lock_guard<std::mutex> l(mu);
        EXPECT_EQ(delivered_ids.size(), static_cast<std::size_t>(total_msgs));
        EXPECT_EQ(unique_ids.size(), static_cast<std::size_t>(total_msgs));
    }

    bob->disconnect();
    sender->disconnect();
    server->stop();
}

}  // namespace
