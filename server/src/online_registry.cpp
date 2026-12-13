#include "cx/server/online_registry.hpp"

namespace cx::server {

std::shared_ptr<Session> OnlineRegistry::register_session(std::int64_t user_id,
                                                          std::string username,
                                                          std::string canonical_username,
                                                          std::uint64_t session_id,
                                                          std::weak_ptr<Session> sess) {
    std::shared_ptr<Session> previous;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = by_user_.find(user_id);
    if (it != by_user_.end()) {
        previous = it->second.session.lock();
    }
    by_user_[user_id] = OnlineEntry{
        session_id,
        user_id,
        std::move(username),
        std::move(canonical_username),
        std::move(sess),
    };
    return previous;
}

bool OnlineRegistry::unregister_if_match(std::int64_t user_id, std::uint64_t session_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = by_user_.find(user_id);
    if (it == by_user_.end() || it->second.session_id != session_id) {
        return false;
    }
    by_user_.erase(it);
    return true;
}

std::shared_ptr<Session> OnlineRegistry::find_session(std::int64_t user_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = by_user_.find(user_id);
    if (it == by_user_.end()) {
        return nullptr;
    }
    return it->second.session.lock();
}

std::vector<std::shared_ptr<Session>> OnlineRegistry::snapshot_sessions() const {
    std::vector<std::shared_ptr<Session>> out;
    std::lock_guard<std::mutex> lock(mu_);
    out.reserve(by_user_.size());
    for (const auto& [uid, entry] : by_user_) {
        if (auto s = entry.session.lock()) {
            out.push_back(std::move(s));
        }
    }
    return out;
}

std::vector<std::string> OnlineRegistry::online_usernames() const {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(mu_);
    out.reserve(by_user_.size());
    for (const auto& [uid, entry] : by_user_) {
        if (!entry.session.expired()) {
            out.push_back(entry.username);
        }
    }
    return out;
}

std::size_t OnlineRegistry::count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return by_user_.size();
}

}  // namespace cx::server
