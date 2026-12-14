#pragma once

#include "cx/db/sqlite_db.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace cx::common {
struct ServerMetrics;
}

namespace cx::db {

enum class StoreStatus {
    Ok,
    Duplicate,
    NotFound,
    AlreadyExists,
    Forbidden,
    Conflict,
    InvalidInput,
    InternalError
};

struct UserRecord {
    std::int64_t id = 0;
    std::string username;
    std::string username_canonical;
    std::string password_hash;
    std::int64_t created_at_ms = 0;
};

struct MessageRecord {
    std::int64_t id = 0;
    std::int64_t sender_id = 0;
    std::string sender_username;
    std::string client_message_id;
    std::string conv_type;  // "private" | "group"
    std::int64_t peer_user_id = 0;
    std::string peer_username;
    std::int64_t group_id = 0;
    std::string group_name;
    std::string body;
    std::int64_t created_at_ms = 0;
    int delivery_status = 0;  // 0=STORED, 1=DELIVERED, 2=READ
};

struct StoredMessageResult {
    StoreStatus status = StoreStatus::InternalError;
    std::string error_code;
    std::string error_message;
    MessageRecord message;
    std::vector<std::int64_t> recipient_ids;
};

struct GroupInfo {
    std::int64_t id = 0;
    std::string name;
    std::string owner_username;
    std::string my_role;
    int member_count = 0;
    int unread_count = 0;
};

struct GroupInviteInfo {
    std::string group_name;
    std::string invited_by;
    std::int64_t created_at_ms = 0;
};

struct GroupMemberInfo {
    std::int64_t user_id = 0;
    std::string username;
    std::string role;
    std::int64_t joined_at_ms = 0;
};

struct ConversationSummary {
    std::string conv_type;  // "private" | "group"
    std::string target;     // peer username or group name
    std::string role;       // for groups
    int unread_count = 0;
    std::int64_t last_message_id = 0;
    std::string last_sender;
    std::string last_preview;
    std::int64_t last_timestamp_ms = 0;
};

struct ReceiptTransition {
    std::int64_t message_id = 0;
    std::int64_t sender_id = 0;
    std::string conv_type;
    std::string target;  // peer username (for private) or group name (for group)
    std::string recipient_username;
    int new_status = 0;  // 1=DELIVERED, 2=READ
    std::int64_t updated_at_ms = 0;
};

struct HistoryResult {
    StoreStatus status = StoreStatus::Ok;
    std::string error_code;
    std::string error_message;
    std::vector<MessageRecord> messages;  // chronological ascending
    std::int64_t next_before_id = 0;
    bool has_more = false;
};

struct ActionResult {
    StoreStatus status = StoreStatus::Ok;
    std::string error_code;
    std::string error_message;
    std::int64_t group_id = 0;
    std::string group_name;
    std::int64_t target_user_id = 0;
    std::string target_username;
    std::vector<std::int64_t> notify_user_ids;
    bool group_deleted = false;
};

struct BatchPrivateWrite {
    std::int64_t sender_id = 0;
    std::string client_message_id;
    std::string recipient_canonical;
    std::string body;
    std::string body_sha256;
    std::int64_t now_ms = 0;
};

struct BatchDeliveredWrite {
    std::int64_t recipient_id = 0;
    std::vector<std::int64_t> message_ids;
    std::int64_t now_ms = 0;
};

struct BatchDeliveredResult {
    std::vector<ReceiptTransition> transitions;
    bool ok = true;
    std::string error_message;
};

struct BatchWriteItem {
    enum class Kind { PrivateMessage, MarkDelivered } kind = Kind::PrivateMessage;
    BatchPrivateWrite priv;
    BatchDeliveredWrite deliv;
};

struct BatchWriteResult {
    StoredMessageResult priv;
    BatchDeliveredResult deliv;
};

class Store {
public:
    void set_metrics(cx::common::ServerMetrics* metrics) noexcept { metrics_ = metrics; }
    [[nodiscard]] sqlite3* db_handle() const noexcept { return db_.handle(); }
    bool open_and_migrate(const std::string& db_path, int busy_timeout_ms, std::string& err);
    void close();
    [[nodiscard]] int schema_version();

    // Users
    ActionResult create_user(const std::string& display_username,
                             const std::string& canonical_username,
                             const std::string& password_hash,
                             std::int64_t now_ms,
                             UserRecord& out_user);
    std::optional<UserRecord> find_user_by_canonical(const std::string& canonical_username);
    std::optional<UserRecord> find_user_by_id(std::int64_t user_id);

    // Messaging
    StoredMessageResult store_private_message(std::int64_t sender_id,
                                              const std::string& client_message_id,
                                              const std::string& recipient_canonical,
                                              const std::string& body,
                                              const std::string& body_sha256,
                                              std::int64_t now_ms);

    StoredMessageResult store_group_message(std::int64_t sender_id,
                                            const std::string& client_message_id,
                                            const std::string& group_canonical,
                                            const std::string& body,
                                            const std::string& body_sha256,
                                            std::int64_t now_ms);

    // Groups
    ActionResult create_group(std::int64_t owner_id,
                              const std::string& display_name,
                              const std::string& canonical_name,
                              std::int64_t now_ms);

    ActionResult invite_to_group(std::int64_t actor_id,
                                 const std::string& group_canonical,
                                 const std::string& target_canonical,
                                 std::int64_t now_ms);

    ActionResult respond_group_invite(std::int64_t user_id,
                                      const std::string& group_canonical,
                                      bool accept,
                                      std::int64_t now_ms);

    ActionResult leave_group(std::int64_t user_id,
                             const std::string& group_canonical,
                             std::int64_t now_ms);

    ActionResult remove_group_member(std::int64_t actor_id,
                                     const std::string& group_canonical,
                                     const std::string& target_canonical,
                                     std::int64_t now_ms);

    ActionResult transfer_group_ownership(std::int64_t actor_id,
                                          const std::string& group_canonical,
                                          const std::string& target_canonical,
                                          std::int64_t now_ms);

    ActionResult set_group_member_role(std::int64_t actor_id,
                                       const std::string& group_canonical,
                                       const std::string& target_canonical,
                                       const std::string& new_role,
                                       std::int64_t now_ms);

    ActionResult delete_group(std::int64_t actor_id,
                              const std::string& group_canonical,
                              std::int64_t now_ms);

    std::vector<GroupInfo> list_user_groups(std::int64_t user_id);
    std::vector<GroupInviteInfo> list_pending_invites(std::int64_t user_id);
    ActionResult list_group_members(std::int64_t actor_id,
                                    const std::string& group_canonical,
                                    std::vector<GroupMemberInfo>& out_members);

    // Batch transaction execution for compatible adjacent writes (preserves per-op failure
    // isolation via SQLite savepoints without nested BEGIN statements).
    bool execute_write_batch(const std::vector<BatchWriteItem>& items,
                             std::vector<BatchWriteResult>& out_results,
                             std::string& out_commit_err);

    // Replay, history, receipts, summaries
    std::vector<MessageRecord> get_pending_deliveries(std::int64_t user_id);
    std::vector<ReceiptTransition> mark_delivered(std::int64_t recipient_id,
                                                  const std::vector<std::int64_t>& message_ids,
                                                  std::int64_t now_ms);

    ActionResult mark_conversation_read(std::int64_t reader_id,
                                        const std::string& conv_type,
                                        const std::string& target_canonical,
                                        std::int64_t up_to_message_id,
                                        std::int64_t now_ms,
                                        std::vector<ReceiptTransition>& out_transitions);

    HistoryResult fetch_history(std::int64_t requester_id,
                                const std::string& conv_type,
                                const std::string& target_canonical,
                                std::int64_t before_id,
                                int limit);

    std::vector<ConversationSummary> get_conversations_summary(std::int64_t user_id);

private:
    bool apply_migration_v1(std::string& err);
    bool apply_migration_v2(std::string& err);
    std::int64_t current_max_message_id();
    std::vector<std::int64_t> active_group_member_ids(std::int64_t group_id);
    bool prepare_once(Statement& stmt, std::string_view sql, std::string& err);
    void clear_prepared_statements() noexcept;
    StoredMessageResult store_private_message_in_tx(std::int64_t sender_id,
                                                    const std::string& client_message_id,
                                                    const std::string& recipient_canonical,
                                                    const std::string& body,
                                                    const std::string& body_sha256,
                                                    std::int64_t now_ms);
    BatchDeliveredResult mark_delivered_in_tx(std::int64_t recipient_id,
                                              const std::vector<std::int64_t>& message_ids,
                                              std::int64_t now_ms);

    SqliteDb db_;
    cx::common::ServerMetrics* metrics_ = nullptr;

    struct HotStatements {
        Statement find_user_canonical;
        Statement find_user_id;
        Statement priv_chk_idemp;
        Statement priv_ins_msg;
        Statement priv_ins_recip;
        Statement mark_deliv_sel;
        Statement mark_deliv_upd;
        Statement grp_find;
        Statement grp_chk_member;
        Statement grp_chk_idemp;
        Statement grp_ins_msg;
        Statement grp_ins_snap;
        Statement grp_list_recips;
    } hot_;
};

}  // namespace cx::db
