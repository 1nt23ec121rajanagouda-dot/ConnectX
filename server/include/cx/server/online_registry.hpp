#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace cx::server {

class Session;

struct OnlineEntry {
    std::uint64_t session_id = 0;
    std::int64_t user_id = 0;
    std::string username;
    std::string username_canonical;
    std::weak_ptr<Session> session;
};

class OnlineRegistry {
public:
    // Registers active session for user_id. Returns previously active session (if any)
    // so caller can close it OUTSIDE any lock.
    std::shared_ptr<Session> register_session(std::int64_t user_id,
                                              std::string username,
                                              std::string canonical_username,
                                              std::uint64_t session_id,
                                              std::weak_ptr<Session> sess);

    // Removes session ONLY if the active session_id matches, preventing stale disconnects
    // from wiping out a newer active session.
    bool unregister_if_match(std::int64_t user_id, std::uint64_t session_id);

    std::shared_ptr<Session> find_session(std::int64_t user_id) const;
    std::vector<std::shared_ptr<Session>> snapshot_sessions() const;
    std::vector<std::string> online_usernames() const;
    std::size_t count() const;

private:
    mutable std::mutex mu_;
    std::unordered_map<std::int64_t, OnlineEntry> by_user_;
};

}  // namespace cx::server
