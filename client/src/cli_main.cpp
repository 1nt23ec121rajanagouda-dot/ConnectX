#include "cx/client/client_core.hpp"
#include "cx/common/config.hpp"
#include "cx/common/time_util.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <string>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace {

std::atomic<bool> g_quit{false};
void on_sigint(int) {
    g_quit.store(true);
}

class TerminalUi {
public:
    TerminalUi() : is_tty_(::isatty(STDIN_FILENO) == 1) {
        if (is_tty_) {
            if (::tcgetattr(STDIN_FILENO, &orig_) == 0) {
                has_orig_ = true;
                termios raw = orig_;
                raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO);
                raw.c_cc[VMIN] = 0;
                raw.c_cc[VTIME] = 0;
                ::tcsetattr(STDIN_FILENO, TCSANOW, &raw);
            }
        }
    }

    ~TerminalUi() { restore(); }

    void restore() {
        if (is_tty_ && has_orig_) {
            ::tcsetattr(STDIN_FILENO, TCSANOW, &orig_);
            has_orig_ = false;
        }
    }

    void set_prompt(const std::string& p) {
        std::lock_guard<std::mutex> lock(mu_);
        prompt_ = p;
        redraw_locked();
    }

    void print_line(const std::string& line) {
        std::lock_guard<std::mutex> lock(mu_);
        if (is_tty_) {
            std::cout << "\r\033[K" << line << '\n';
            redraw_locked();
        } else {
            std::cout << line << '\n' << std::flush;
        }
    }

    // Reads a complete command line without blocking incoming print_line() calls.
    // Returns false on EOF or quit signal.
    bool poll_line(std::string& out_line) {
        if (!is_tty_) {
            pollfd pfd{STDIN_FILENO, POLLIN, 0};
            while (!g_quit.load()) {
                const int rc = ::poll(&pfd, 1, 100);
                if (rc <= 0) continue;
                if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
                if (pfd.revents & POLLIN) {
                    if (!std::getline(std::cin, out_line)) return false;
                    return true;
                }
            }
            return false;
        }

        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        while (!g_quit.load()) {
            const int rc = ::poll(&pfd, 1, 100);
            if (rc < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (rc == 0) continue;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
            if (pfd.revents & POLLIN) {
                char buf[256];
                const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
                if (n <= 0) return false;

                std::lock_guard<std::mutex> lock(mu_);
                for (ssize_t i = 0; i < n; ++i) {
                    const unsigned char ch = static_cast<unsigned char>(buf[i]);
                    if (ch == '\r' || ch == '\n') {
                        std::cout << '\n' << std::flush;
                        out_line = std::move(input_buf_);
                        input_buf_.clear();
                        redraw_locked();
                        return true;
                    }
                    if (ch == 4) {  // Ctrl-D
                        if (input_buf_.empty()) {
                            std::cout << '\n';
                            return false;
                        }
                    } else if (ch == 127 || ch == 8) {  // Backspace
                        if (!input_buf_.empty()) {
                            input_buf_.pop_back();
                            redraw_locked();
                        }
                    } else if (ch >= 32 && ch != 127) {
                        input_buf_.push_back(static_cast<char>(ch));
                        std::cout << static_cast<char>(ch) << std::flush;
                    }
                }
            }
        }
        return false;
    }

    // Prompts for password with echo suppressed.
    std::string read_password(const std::string& prompt_label) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!is_tty_) {
            std::cout << prompt_label << std::flush;
            std::string pw;
            std::getline(std::cin, pw);
            return pw;
        }
        std::cout << "\r\033[K" << prompt_label << std::flush;
        std::string pw;
        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        while (!g_quit.load()) {
            const int rc = ::poll(&pfd, 1, 100);
            if (rc <= 0) continue;
            char ch = 0;
            const ssize_t n = ::read(STDIN_FILENO, &ch, 1);
            if (n <= 0) break;
            if (ch == '\r' || ch == '\n') {
                std::cout << '\n';
                break;
            }
            if (static_cast<unsigned char>(ch) == 127 || ch == 8) {
                if (!pw.empty()) pw.pop_back();
            } else if (static_cast<unsigned char>(ch) >= 32) {
                pw.push_back(ch);
            }
        }
        redraw_locked();
        return pw;
    }

    [[nodiscard]] bool is_tty() const noexcept { return is_tty_; }

private:
    void redraw_locked() {
        if (is_tty_) {
            std::cout << "\r\033[K" << prompt_ << input_buf_ << std::flush;
        }
    }

    bool is_tty_ = false;
    bool has_orig_ = false;
    termios orig_{};
    std::mutex mu_;
    std::string prompt_ = "connectx> ";
    std::string input_buf_;
};

void print_help(TerminalUi& ui) {
    ui.print_line(
        "Commands:\n"
        "  /register <user>                         Register a new user (prompts password)\n"
        "  /login <user>                            Sign in (prompts password)\n"
        "  /logout                                  Sign out\n"
        "  /online                                  List currently connected users\n"
        "  /msg <user> <text>                       Send durable private message\n"
        "  /all <text>                              Send transient broadcast to online users\n"
        "  /group create <group>                    Create a named group (you become owner)\n"
        "  /group invite <group> <user>             Invite user (owner/admin)\n"
        "  /group accept <group>                    Accept pending group invite\n"
        "  /group decline <group>                   Decline pending group invite\n"
        "  /group leave <group>                     Leave group (last-owner rule applies)\n"
        "  /group remove <group> <user>             Remove member (owner/admin)\n"
        "  /group transfer <group> <user>           Transfer ownership (owner)\n"
        "  /group promote <group> <user>            Promote member to admin (owner)\n"
        "  /group demote <group> <user>             Demote admin to member (owner)\n"
        "  /group delete <group>                    Delete group (owner)\n"
        "  /group list                              List joined groups and pending invites\n"
        "  /group members <group>                   List active members of a group\n"
        "  /g <group> <text>                        Send durable message to a group\n"
        "  /history <private|group> <target> [before_id] [limit]\n"
        "                                           Fetch paginated history\n"
        "  /read <private|group> <target> [msg_id]  Mark conversation as read\n"
        "  /sync                                    Refresh conversations and unread badges\n"
        "  /metrics                                 Fetch live server observability snapshot\n"
        "  /quit                                    Disconnect and exit");
}

void print_usage(const char* argv0) {
    std::cout << "Usage: " << argv0 << " [options]\n"
              << "  --config <path>      Client JSON config path\n"
              << "  --host <host>        Server IP/host (default 127.0.0.1)\n"
              << "  --port <port>        Server port (default 8443)\n"
              << "  --ca <path>          CA certificate path (default certs/ca.crt)\n"
              << "  --hostname <name>    Expected TLS server hostname (default localhost)\n"
              << "  --help               Show this help\n";
}

}  // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, on_sigint);
    std::signal(SIGTERM, on_sigint);

    cx::common::ClientConfig cfg;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need_val = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << '\n';
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--config") {
            std::string err;
            if (!cx::common::ClientConfig::load_from_file(need_val("--config"), cfg, err)) {
                std::cerr << err << '\n';
                return 1;
            }
        } else if (arg == "--host") {
            cfg.host = need_val("--host");
        } else if (arg == "--port") {
            cfg.port = static_cast<std::uint16_t>(std::stoi(need_val("--port")));
        } else if (arg == "--ca") {
            cfg.ca_cert_file = need_val("--ca");
        } else if (arg == "--hostname") {
            cfg.server_hostname = need_val("--hostname");
        } else {
            std::cerr << "Unknown option: " << arg << '\n';
            return 2;
        }
    }

    TerminalUi ui;
    auto client = std::make_shared<cx::client::ClientCore>(cfg);

    std::mutex sync_mu;
    std::condition_variable sync_cv;
    int pending_rpcs = 0;
    int expected_replays = 0;
    int received_replays = 0;

    auto rpc_enter = [&]() {
        std::lock_guard<std::mutex> l(sync_mu);
        ++pending_rpcs;
    };
    auto rpc_done = [&]() {
        std::lock_guard<std::mutex> l(sync_mu);
        if (pending_rpcs > 0) --pending_rpcs;
        sync_cv.notify_all();
    };
    auto wait_piped = [&]() {
        if (ui.is_tty()) return;
        std::unique_lock<std::mutex> l(sync_mu);
        sync_cv.wait_for(l, std::chrono::seconds(5), [&]() {
            return pending_rpcs == 0 && received_replays >= expected_replays;
        });
    };

    cx::client::ClientCallbacks cbs;
    cbs.on_connection_state = [&ui](cx::client::ConnectionState st, const std::string& detail) {
        if (st == cx::client::ConnectionState::Reconnecting ||
            st == cx::client::ConnectionState::Disconnected) {
            ui.print_line("[conn] " + detail);
        }
    };
    cbs.on_auth_ok = [&](const nlohmann::json& auth) {
        {
            std::lock_guard<std::mutex> l(sync_mu);
            expected_replays = auth.value("pending_replay_count", 0);
            received_replays = 0;
            sync_cv.notify_all();
        }
        const std::string user = auth.value("username", "");
        ui.set_prompt(user + "@connectx> ");
        std::ostringstream oss;
        oss << "[auth] Signed in as " << user << " | Online: ";
        if (auth.contains("online_users") && auth["online_users"].is_array()) {
            for (std::size_t i = 0; i < auth["online_users"].size(); ++i) {
                if (i > 0) oss << ", ";
                oss << auth["online_users"][i].get<std::string>();
            }
        }
        if (auth.contains("conversations") && auth["conversations"].is_array()) {
            for (const auto& c : auth["conversations"]) {
                const int unread = c.value("unread_count", 0);
                if (unread > 0) {
                    oss << "\n  [unread] " << c.value("conversation_type", "") << " "
                        << c.value("target", "") << ": " << unread << " unread";
                }
            }
        }
        if (auth.contains("pending_invites") && auth["pending_invites"].is_array() &&
            !auth["pending_invites"].empty()) {
            for (const auto& inv : auth["pending_invites"]) {
                oss << "\n  [invite] Group '" << inv.value("group", "") << "' from "
                    << inv.value("invited_by", "") << " (run /group accept "
                    << inv.value("group", "") << ")";
            }
        }
        ui.print_line(oss.str());
    };
    cbs.on_chat_message = [&](const nlohmann::json& msg) {
        const std::string type = msg.value("type", "");
        const std::int64_t mid = msg.value("message_id", std::int64_t{0});
        const std::string from = msg.value("from", "");
        const std::string text = msg.value("text", "");
        const bool replayed = msg.value("replayed", false);
        const std::string tag = replayed ? "[REPLAY] " : "";
        if (type == "PRIVATE_MESSAGE") {
            ui.print_line(tag + "[DM from " + from + " #" + std::to_string(mid) + "] " + text);
        } else {
            ui.print_line(tag + "[#" + msg.value("group", "") + " | " + from + " #" +
                          std::to_string(mid) + "] " + text);
        }
        if (replayed) {
            std::lock_guard<std::mutex> l(sync_mu);
            ++received_replays;
            sync_cv.notify_all();
        }
    };
    cbs.on_broadcast = [&ui](const nlohmann::json& msg) {
        ui.print_line("[BROADCAST (transient) from " + msg.value("from", "") + "] " +
                      msg.value("text", ""));
    };
    cbs.on_presence = [&ui](const nlohmann::json& ev) {
        ui.print_line("[presence] " + ev.value("username", "") + " is now " +
                      ev.value("event", ""));
    };
    cbs.on_group_event = [&ui](const nlohmann::json& ev) {
        ui.print_line("[group:" + ev.value("group", "") + "] " + ev.value("event", "") +
                      " actor=" + ev.value("actor", "") +
                      (ev.contains("target") ? (" target=" + ev.value("target", "")) : ""));
    };
    cbs.on_receipt_update = [&ui](const nlohmann::json& r) {
        ui.print_line("[receipt] msg #" + std::to_string(r.value("message_id", std::int64_t{0})) +
                      " (" + r.value("conversation_type", "") + ":" + r.value("target", "") +
                      ") -> " + r.value("status", "") + " by " + r.value("recipient", ""));
    };
    cbs.on_session_replaced = [&ui](const std::string& reason) {
        ui.set_prompt("connectx> ");
        ui.print_line("[session] Disconnected: " + reason);
    };
    cbs.on_async_error = [&ui](const std::string& code, const std::string& message) {
        ui.print_line("[error:" + code + "] " + message);
    };
    client->set_callbacks(std::move(cbs));

    std::string conn_err;
    if (!client->connect_sync(5000, conn_err)) {
        ui.restore();
        std::cerr << "Failed to connect to " << cfg.host << ":" << cfg.port << ": " << conn_err
                  << '\n';
        return 1;
    }

    ui.print_line("Connected via verified TLS to " + cfg.host + ":" + std::to_string(cfg.port) +
                  ". Type /help for commands.");

    std::string line;
    while (!g_quit.load() && ui.poll_line(line)) {
        if (line.empty()) continue;

        std::istringstream iss(line);
        std::string cmd;
        iss >> cmd;
        if (cmd.empty()) continue;

        auto rest_of_line = [&]() -> std::string {
            std::string rest;
            std::getline(iss, rest);
            if (!rest.empty() && rest.front() == ' ') {
                rest.erase(rest.begin());
            }
            return rest;
        };

        if (cmd == "/quit" || cmd == "/exit") {
            wait_piped();
            break;
        } else if (cmd == "/help") {
            print_help(ui);
        } else if (cmd == "/register") {
            std::string user;
            iss >> user;
            if (user.empty()) {
                ui.print_line("[usage] /register <username>");
                continue;
            }
            const std::string pw = ui.read_password("Password for " + user + ": ");
            rpc_enter();
            client->register_user(user, pw, [&](const cx::client::RpcResponse& r) {
                if (r.ok) {
                    ui.print_line("[ok] Registered " + r.payload.value("username", "") +
                                  ". Now run /login <username>.");
                } else {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                }
                rpc_done();
            });
            wait_piped();
        } else if (cmd == "/login") {
            std::string user;
            iss >> user;
            if (user.empty()) {
                ui.print_line("[usage] /login <username>");
                continue;
            }
            const std::string pw = ui.read_password("Password for " + user + ": ");
            rpc_enter();
            client->login(user, pw, [&](const cx::client::RpcResponse& r) {
                if (!r.ok) {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                }
                rpc_done();
            });
            wait_piped();
        } else if (cmd == "/logout") {
            rpc_enter();
            client->logout([&](const cx::client::RpcResponse& r) {
                if (r.ok) {
                    ui.set_prompt("connectx> ");
                    ui.print_line("[ok] Logged out.");
                } else {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                }
                rpc_done();
            });
            wait_piped();
        } else if (cmd == "/online") {
            rpc_enter();
            client->send_request({{"type", "LIST_ONLINE"}}, [&](const cx::client::RpcResponse& r) {
                if (!r.ok) {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                    rpc_done();
                    return;
                }
                std::ostringstream oss;
                oss << "[online] ";
                const auto& arr = r.payload["online_users"];
                for (std::size_t i = 0; i < arr.size(); ++i) {
                    if (i > 0) oss << ", ";
                    oss << arr[i].get<std::string>();
                }
                ui.print_line(oss.str());
                rpc_done();
            });
            wait_piped();
        } else if (cmd == "/msg") {
            std::string to;
            iss >> to;
            std::string text = rest_of_line();
            if (to.empty() || text.empty()) {
                ui.print_line("[usage] /msg <username> <text>");
                continue;
            }
            rpc_enter();
            client->send_private(to, text, "", [&, to](const cx::client::RpcResponse& r) {
                if (r.ok) {
                    ui.print_line("[ack] DM to " + to + " #" +
                                  std::to_string(r.payload.value("message_id", std::int64_t{0})) +
                                  " " + r.payload.value("status", ""));
                } else {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                }
                rpc_done();
            });
            wait_piped();
        } else if (cmd == "/all") {
            std::string text = rest_of_line();
            if (text.empty()) {
                ui.print_line("[usage] /all <text>");
                continue;
            }
            rpc_enter();
            client->send_broadcast(text, [&](const cx::client::RpcResponse& r) {
                if (r.ok) {
                    ui.print_line("[ok] Transient broadcast delivered to " +
                                  std::to_string(r.payload.value("delivered_count", 0)) +
                                  " online session(s).");
                } else {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                }
                rpc_done();
            });
            wait_piped();
        } else if (cmd == "/g") {
            std::string group;
            iss >> group;
            std::string text = rest_of_line();
            if (group.empty() || text.empty()) {
                ui.print_line("[usage] /g <group> <text>");
                continue;
            }
            rpc_enter();
            client->send_group(group, text, "", [&, group](const cx::client::RpcResponse& r) {
                if (r.ok) {
                    ui.print_line("[ack] Group #" + group + " msg #" +
                                  std::to_string(r.payload.value("message_id", std::int64_t{0})) +
                                  " " + r.payload.value("status", ""));
                } else {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                }
                rpc_done();
            });
            wait_piped();
        } else if (cmd == "/group") {
            std::string sub;
            iss >> sub;
            auto simple_cb = [&](const cx::client::RpcResponse& r) {
                if (r.ok) {
                    ui.print_line("[ok] " + r.payload.dump());
                } else {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                }
                rpc_done();
            };
            if (sub == "list") {
                rpc_enter();
                client->send_request({{"type", "GROUP_LIST"}}, [&](const cx::client::RpcResponse& r) {
                    if (!r.ok) {
                        ui.print_line("[error:" + r.code + "] " + r.message);
                        rpc_done();
                        return;
                    }
                    std::ostringstream oss;
                    oss << "[groups]";
                    for (const auto& g : r.payload["groups"]) {
                        oss << "\n  #" << g.value("name", "") << " (role=" << g.value("role", "")
                            << ", owner=" << g.value("owner", "")
                            << ", members=" << g.value("member_count", 0)
                            << ", unread=" << g.value("unread_count", 0) << ")";
                    }
                    for (const auto& inv : r.payload["pending_invites"]) {
                        oss << "\n  [pending invite] #" << inv.value("group", "")
                            << " by " << inv.value("invited_by", "");
                    }
                    ui.print_line(oss.str());
                    rpc_done();
                });
                wait_piped();
            } else if (sub == "create" || sub == "accept" || sub == "decline" ||
                       sub == "leave" || sub == "delete" || sub == "members") {
                std::string grp;
                iss >> grp;
                if (grp.empty()) {
                    ui.print_line("[usage] /group " + sub + " <group>");
                    continue;
                }
                std::string type;
                if (sub == "create") type = "GROUP_CREATE";
                else if (sub == "accept") type = "GROUP_ACCEPT";
                else if (sub == "decline") type = "GROUP_DECLINE";
                else if (sub == "leave") type = "GROUP_LEAVE";
                else if (sub == "delete") type = "GROUP_DELETE";
                else type = "GROUP_MEMBERS";
                rpc_enter();
                client->send_request({{"type", type}, {"group", grp}}, simple_cb);
                wait_piped();
            } else if (sub == "invite" || sub == "remove" || sub == "transfer" ||
                       sub == "promote" || sub == "demote") {
                std::string grp;
                std::string target;
                iss >> grp >> target;
                if (grp.empty() || target.empty()) {
                    ui.print_line("[usage] /group " + sub + " <group> <username>");
                    continue;
                }
                rpc_enter();
                if (sub == "invite") {
                    client->send_request(
                        {{"type", "GROUP_INVITE"}, {"group", grp}, {"username", target}}, simple_cb);
                } else if (sub == "remove") {
                    client->send_request(
                        {{"type", "GROUP_REMOVE"}, {"group", grp}, {"username", target}}, simple_cb);
                } else if (sub == "transfer") {
                    client->send_request(
                        {{"type", "GROUP_TRANSFER_OWNER"}, {"group", grp}, {"username", target}},
                        simple_cb);
                } else {
                    client->send_request({{"type", "GROUP_SET_ROLE"},
                                          {"group", grp},
                                          {"username", target},
                                          {"role", sub == "promote" ? "admin" : "member"}},
                                         simple_cb);
                }
                wait_piped();
            } else {
                ui.print_line("[error] Unknown /group subcommand. Type /help.");
            }
        } else if (cmd == "/history") {
            std::string ctype;
            std::string target;
            std::int64_t before_id = 0;
            int limit = 50;
            iss >> ctype >> target >> before_id >> limit;
            if ((ctype != "private" && ctype != "group") || target.empty()) {
                ui.print_line("[usage] /history <private|group> <target> [before_id] [limit]");
                continue;
            }
            rpc_enter();
            client->fetch_history(ctype, target, before_id, limit, [&](const cx::client::RpcResponse& r) {
                if (!r.ok) {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                    rpc_done();
                    return;
                }
                std::ostringstream oss;
                oss << "[history " << r.payload.value("conversation_type", "") << ":"
                    << r.payload.value("target", "") << "]";
                for (const auto& m : r.payload["messages"]) {
                    const int st = m.value("delivery_status", 0);
                    const char* st_str = st >= 2 ? "READ" : (st == 1 ? "DELIVERED" : "STORED");
                    oss << "\n  #" << m.value("message_id", std::int64_t{0}) << " ["
                        << m.value("timestamp_utc", "") << "] " << m.value("from", "") << ": "
                        << m.value("text", "") << " (" << st_str << ")";
                }
                if (r.payload.value("has_more", false)) {
                    oss << "\n  (more available: before_id="
                        << r.payload.value("next_before_id", std::int64_t{0}) << ")";
                }
                ui.print_line(oss.str());
                rpc_done();
            });
            wait_piped();
        } else if (cmd == "/read") {
            std::string ctype;
            std::string target;
            std::int64_t up_to = 0;
            iss >> ctype >> target >> up_to;
            if ((ctype != "private" && ctype != "group") || target.empty()) {
                ui.print_line("[usage] /read <private|group> <target> [up_to_message_id]");
                continue;
            }
            rpc_enter();
            client->mark_read(ctype, target, up_to, [&](const cx::client::RpcResponse& r) {
                if (r.ok) {
                    ui.print_line("[ok] Marked " + std::to_string(r.payload.value("updated_count", 0)) +
                                  " message(s) read.");
                } else {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                }
                rpc_done();
            });
            wait_piped();
        } else if (cmd == "/sync") {
            rpc_enter();
            client->send_request({{"type", "SYNC_STATE"}}, [&](const cx::client::RpcResponse& r) {
                if (r.ok) {
                    ui.print_line("[sync] " + r.payload.dump());
                } else {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                }
                rpc_done();
            });
            wait_piped();
        } else if (cmd == "/metrics") {
            rpc_enter();
            client->send_request({{"type", "METRICS"}}, [&](const cx::client::RpcResponse& r) {
                if (r.ok) {
                    ui.print_line("[metrics] " + r.payload["metrics"].dump(2));
                } else {
                    ui.print_line("[error:" + r.code + "] " + r.message);
                }
                rpc_done();
            });
            wait_piped();
        } else {
            ui.print_line("[error] Unknown command '" + cmd + "'. Type /help.");
        }
    }

    wait_piped();
    client->disconnect();
    ui.restore();
    return 0;
}
