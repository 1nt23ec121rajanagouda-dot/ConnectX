#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>

namespace cx::common {

struct ServerConfig {
    std::string bind_host = "127.0.0.1";
    std::uint16_t port = 8443;
    std::size_t io_threads = 4;
    std::size_t auth_workers = 2;
    std::size_t auth_queue_capacity = 256;
    std::string db_path = "local_data/connectx.db";
    int db_busy_timeout_ms = 5000;
    std::size_t db_queue_capacity = 2048;
    std::size_t db_batch_max_ops = 32;
    std::size_t db_batch_max_wait_us = 250;
    std::string tls_cert_file = "certs/server.crt";
    std::string tls_key_file = "certs/server.key";
    std::uint32_t heartbeat_interval_sec = 20;
    std::uint32_t idle_timeout_sec = 65;
    std::size_t max_pending_out_frames = 256;
    std::size_t max_pending_out_bytes = 1024 * 1024;
    double login_rate_burst = 10.0;
    double login_rate_per_sec = 2.0;
    double message_rate_burst = 30.0;
    double message_rate_per_sec = 15.0;
    std::uint64_t argon2_ops_limit = 2;
    std::size_t argon2_mem_limit_bytes = 16 * 1024 * 1024;
    std::string log_level = "info";

    static bool load_from_file(const std::string& path, ServerConfig& out, std::string& err) {
        std::ifstream f(path);
        if (!f.is_open()) {
            err = "Cannot open server config file: " + path;
            return false;
        }
        nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            err = "Malformed server config JSON: " + path;
            return false;
        }
        if (j.contains("bind_host") && j["bind_host"].is_string()) out.bind_host = j["bind_host"];
        if (j.contains("port") && j["port"].is_number_unsigned()) out.port = j["port"].get<std::uint16_t>();
        if (j.contains("io_threads") && j["io_threads"].is_number_unsigned()) out.io_threads = j["io_threads"];
        if (j.contains("auth_workers") && j["auth_workers"].is_number_unsigned()) out.auth_workers = j["auth_workers"];
        if (j.contains("auth_queue_capacity") && j["auth_queue_capacity"].is_number_unsigned()) {
            out.auth_queue_capacity = j["auth_queue_capacity"];
        }
        if (j.contains("db_path") && j["db_path"].is_string()) out.db_path = j["db_path"];
        if (j.contains("db_busy_timeout_ms") && j["db_busy_timeout_ms"].is_number_integer()) {
            out.db_busy_timeout_ms = j["db_busy_timeout_ms"];
        }
        if (j.contains("db_queue_capacity") && j["db_queue_capacity"].is_number_unsigned()) {
            out.db_queue_capacity = j["db_queue_capacity"];
        }
        if (j.contains("db_batch_max_ops") && j["db_batch_max_ops"].is_number_unsigned()) {
            out.db_batch_max_ops = j["db_batch_max_ops"];
        }
        if (j.contains("db_batch_max_wait_us") && j["db_batch_max_wait_us"].is_number_unsigned()) {
            out.db_batch_max_wait_us = j["db_batch_max_wait_us"];
        }
        if (j.contains("tls_cert_file") && j["tls_cert_file"].is_string()) out.tls_cert_file = j["tls_cert_file"];
        if (j.contains("tls_key_file") && j["tls_key_file"].is_string()) out.tls_key_file = j["tls_key_file"];
        if (j.contains("heartbeat_interval_sec") && j["heartbeat_interval_sec"].is_number_unsigned()) {
            out.heartbeat_interval_sec = j["heartbeat_interval_sec"];
        }
        if (j.contains("idle_timeout_sec") && j["idle_timeout_sec"].is_number_unsigned()) {
            out.idle_timeout_sec = j["idle_timeout_sec"];
        }
        if (j.contains("max_pending_out_frames") && j["max_pending_out_frames"].is_number_unsigned()) {
            out.max_pending_out_frames = j["max_pending_out_frames"];
        }
        if (j.contains("max_pending_out_bytes") && j["max_pending_out_bytes"].is_number_unsigned()) {
            out.max_pending_out_bytes = j["max_pending_out_bytes"];
        }
        if (j.contains("login_rate_burst") && j["login_rate_burst"].is_number()) out.login_rate_burst = j["login_rate_burst"];
        if (j.contains("login_rate_per_sec") && j["login_rate_per_sec"].is_number()) {
            out.login_rate_per_sec = j["login_rate_per_sec"];
        }
        if (j.contains("message_rate_burst") && j["message_rate_burst"].is_number()) {
            out.message_rate_burst = j["message_rate_burst"];
        }
        if (j.contains("message_rate_per_sec") && j["message_rate_per_sec"].is_number()) {
            out.message_rate_per_sec = j["message_rate_per_sec"];
        }
        if (j.contains("argon2_ops_limit") && j["argon2_ops_limit"].is_number_unsigned()) {
            out.argon2_ops_limit = j["argon2_ops_limit"];
        }
        if (j.contains("argon2_mem_limit_bytes") && j["argon2_mem_limit_bytes"].is_number_unsigned()) {
            out.argon2_mem_limit_bytes = j["argon2_mem_limit_bytes"];
        }
        if (j.contains("log_level") && j["log_level"].is_string()) out.log_level = j["log_level"];
        return true;
    }
};

struct ClientConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 8443;
    std::string ca_cert_file = "certs/ca.crt";
    std::string server_hostname = "localhost";
    std::uint32_t heartbeat_interval_sec = 15;
    std::uint32_t reconnect_base_ms = 250;
    std::uint32_t reconnect_max_ms = 10000;
    bool auto_reconnect = true;

    static bool load_from_file(const std::string& path, ClientConfig& out, std::string& err) {
        std::ifstream f(path);
        if (!f.is_open()) {
            err = "Cannot open client config file: " + path;
            return false;
        }
        nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            err = "Malformed client config JSON: " + path;
            return false;
        }
        if (j.contains("host") && j["host"].is_string()) out.host = j["host"];
        if (j.contains("port") && j["port"].is_number_unsigned()) out.port = j["port"].get<std::uint16_t>();
        if (j.contains("ca_cert_file") && j["ca_cert_file"].is_string()) out.ca_cert_file = j["ca_cert_file"];
        if (j.contains("server_hostname") && j["server_hostname"].is_string()) {
            out.server_hostname = j["server_hostname"];
        }
        if (j.contains("heartbeat_interval_sec") && j["heartbeat_interval_sec"].is_number_unsigned()) {
            out.heartbeat_interval_sec = j["heartbeat_interval_sec"];
        }
        if (j.contains("reconnect_base_ms") && j["reconnect_base_ms"].is_number_unsigned()) {
            out.reconnect_base_ms = j["reconnect_base_ms"];
        }
        if (j.contains("reconnect_max_ms") && j["reconnect_max_ms"].is_number_unsigned()) {
            out.reconnect_max_ms = j["reconnect_max_ms"];
        }
        if (j.contains("auto_reconnect") && j["auto_reconnect"].is_boolean()) {
            out.auto_reconnect = j["auto_reconnect"];
        }
        return true;
    }
};

}  // namespace cx::common
