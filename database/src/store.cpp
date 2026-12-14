#include "cx/db/store.hpp"

#include "cx/common/metrics.hpp"
#include "cx/common/time_util.hpp"

#include <algorithm>

namespace cx::db {

namespace {
bool is_sqlite_constraint_error(const std::string& err) {
    return err.find("UNIQUE") != std::string::npos || err.find("constraint") != std::string::npos;
}
}  // namespace

bool Store::open_and_migrate(const std::string& db_path, int busy_timeout_ms, std::string& err) {
    clear_prepared_statements();
    if (!db_.open(db_path, busy_timeout_ms, err)) {
        return false;
    }
    if (!db_.exec(
            "CREATE TABLE IF NOT EXISTS schema_migrations ("
            "  version INTEGER PRIMARY KEY,"
            "  applied_at_ms INTEGER NOT NULL"
            ");",
            err)) {
        return false;
    }

    const int ver = schema_version();
    if (ver < 1) {
        if (!apply_migration_v1(err)) return false;
    }
    if (schema_version() < 2) {
        if (!apply_migration_v2(err)) return false;
    }
    return true;
}

void Store::close() {
    clear_prepared_statements();
    db_.close();
}

bool Store::prepare_once(Statement& stmt, std::string_view sql, std::string& err) {
    if (stmt.is_prepared()) return true;
    return stmt.prepare(db_.handle(), sql, err);
}

void Store::clear_prepared_statements() noexcept {
    hot_.find_user_canonical.finalize();
    hot_.find_user_id.finalize();
    hot_.priv_chk_idemp.finalize();
    hot_.priv_ins_msg.finalize();
    hot_.priv_ins_recip.finalize();
    hot_.mark_deliv_sel.finalize();
    hot_.mark_deliv_upd.finalize();
    hot_.grp_find.finalize();
    hot_.grp_chk_member.finalize();
    hot_.grp_chk_idemp.finalize();
    hot_.grp_ins_msg.finalize();
    hot_.grp_ins_snap.finalize();
    hot_.grp_list_recips.finalize();
}

int Store::schema_version() {
    Statement stmt;
    std::string err;
    if (!stmt.prepare(db_.handle(), "SELECT COALESCE(MAX(version), 0) FROM schema_migrations;", err)) {
        return 0;
    }
    if (stmt.step(err) == Statement::StepResult::Row) {
        return stmt.col_int(0);
    }
    return 0;
}

bool Store::apply_migration_v1(std::string& err) {
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) return false;

    const char* ddl = R"SQL(
CREATE TABLE IF NOT EXISTS users (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    username TEXT NOT NULL,
    username_canonical TEXT NOT NULL UNIQUE,
    password_hash TEXT NOT NULL,
    created_at_ms INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS groups (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL,
    name_canonical TEXT NOT NULL,
    owner_user_id INTEGER NOT NULL REFERENCES users(id),
    created_at_ms INTEGER NOT NULL,
    deleted_at_ms INTEGER NULL
);

CREATE UNIQUE INDEX IF NOT EXISTS idx_groups_active_name
    ON groups(name_canonical) WHERE deleted_at_ms IS NULL;

CREATE TABLE IF NOT EXISTS group_membership_periods (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    group_id INTEGER NOT NULL REFERENCES groups(id) ON DELETE CASCADE,
    user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    role TEXT NOT NULL CHECK(role IN ('owner', 'admin', 'member')),
    start_after_message_id INTEGER NOT NULL,
    end_at_message_id INTEGER NULL,
    joined_at_ms INTEGER NOT NULL,
    left_at_ms INTEGER NULL
);

CREATE UNIQUE INDEX IF NOT EXISTS idx_group_active_member
    ON group_membership_periods(group_id, user_id) WHERE left_at_ms IS NULL;

CREATE INDEX IF NOT EXISTS idx_group_periods_lookup
    ON group_membership_periods(group_id, user_id, start_after_message_id, end_at_message_id);

CREATE TABLE IF NOT EXISTS group_invitations (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    group_id INTEGER NOT NULL REFERENCES groups(id) ON DELETE CASCADE,
    invited_user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    invited_by_user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    status TEXT NOT NULL CHECK(status IN ('pending', 'accepted', 'declined', 'revoked')),
    created_at_ms INTEGER NOT NULL,
    updated_at_ms INTEGER NOT NULL
);

CREATE UNIQUE INDEX IF NOT EXISTS idx_group_pending_invite
    ON group_invitations(group_id, invited_user_id) WHERE status = 'pending';

CREATE TABLE IF NOT EXISTS messages (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    sender_id INTEGER NOT NULL REFERENCES users(id),
    client_message_id TEXT NOT NULL,
    conv_type TEXT NOT NULL CHECK(conv_type IN ('private', 'group')),
    peer_user_id INTEGER NULL REFERENCES users(id),
    group_id INTEGER NULL REFERENCES groups(id),
    body TEXT NOT NULL,
    body_sha256 TEXT NOT NULL,
    created_at_ms INTEGER NOT NULL,
    UNIQUE(sender_id, client_message_id)
);

CREATE INDEX IF NOT EXISTS idx_msg_private ON messages(conv_type, sender_id, peer_user_id, id);
CREATE INDEX IF NOT EXISTS idx_msg_private_rev ON messages(conv_type, peer_user_id, sender_id, id);
CREATE INDEX IF NOT EXISTS idx_msg_group ON messages(group_id, id);

CREATE TABLE IF NOT EXISTS message_recipients (
    message_id INTEGER NOT NULL REFERENCES messages(id) ON DELETE CASCADE,
    recipient_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    status INTEGER NOT NULL DEFAULT 0,
    stored_at_ms INTEGER NOT NULL,
    delivered_at_ms INTEGER NULL,
    read_at_ms INTEGER NULL,
    cancelled INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY(message_id, recipient_id)
);

CREATE INDEX IF NOT EXISTS idx_recip_pending
    ON message_recipients(recipient_id, status, cancelled, message_id);
)SQL";

    if (!db_.exec(ddl, err)) return false;

    Statement ins;
    if (!ins.prepare(db_.handle(), "INSERT INTO schema_migrations(version, applied_at_ms) VALUES(1, ?);", err)) {
        return false;
    }
    ins.bind_int64(1, cx::common::now_utc_ms());
    if (ins.step(err) == Statement::StepResult::Error) return false;

    return tx.commit(err);
}

bool Store::apply_migration_v2(std::string& err) {
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) return false;

    const char* ddl = R"SQL(
CREATE INDEX IF NOT EXISTS idx_users_canonical ON users(username_canonical);
CREATE INDEX IF NOT EXISTS idx_groups_canonical ON groups(name_canonical);
CREATE INDEX IF NOT EXISTS idx_recip_msg ON message_recipients(message_id, status, cancelled);
)SQL";
    if (!db_.exec(ddl, err)) return false;

    Statement ins;
    if (!ins.prepare(db_.handle(), "INSERT INTO schema_migrations(version, applied_at_ms) VALUES(2, ?);", err)) {
        return false;
    }
    ins.bind_int64(1, cx::common::now_utc_ms());
    if (ins.step(err) == Statement::StepResult::Error) return false;

    return tx.commit(err);
}

std::int64_t Store::current_max_message_id() {
    Statement stmt;
    std::string err;
    if (!stmt.prepare(db_.handle(), "SELECT COALESCE(MAX(id), 0) FROM messages;", err)) {
        return 0;
    }
    if (stmt.step(err) == Statement::StepResult::Row) {
        return stmt.col_int64(0);
    }
    return 0;
}

std::vector<std::int64_t> Store::active_group_member_ids(std::int64_t group_id) {
    std::vector<std::int64_t> out;
    Statement stmt;
    std::string err;
    if (!stmt.prepare(db_.handle(),
                      "SELECT user_id FROM group_membership_periods WHERE group_id = ? AND left_at_ms IS NULL;",
                      err)) {
        return out;
    }
    stmt.bind_int64(1, group_id);
    while (stmt.step(err) == Statement::StepResult::Row) {
        out.push_back(stmt.col_int64(0));
    }
    return out;
}

ActionResult Store::create_user(const std::string& display_username,
                                const std::string& canonical_username,
                                const std::string& password_hash,
                                std::int64_t now_ms,
                                UserRecord& out_user) {
    ActionResult res;
    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    Statement ins;
    if (!ins.prepare(db_.handle(),
                     "INSERT INTO users(username, username_canonical, password_hash, created_at_ms) "
                     "VALUES(?, ?, ?, ?);",
                     err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    ins.bind_text(1, display_username);
    ins.bind_text(2, canonical_username);
    ins.bind_text(3, password_hash);
    ins.bind_int64(4, now_ms);

    if (ins.step(err) == Statement::StepResult::Error) {
        if (is_sqlite_constraint_error(err)) {
            res.status = StoreStatus::AlreadyExists;
            res.error_code = "USERNAME_TAKEN";
            res.error_message = "Username is already registered";
        } else {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
        }
        return res;
    }

    out_user.id = db_.last_insert_rowid();
    out_user.username = display_username;
    out_user.username_canonical = canonical_username;
    out_user.password_hash = password_hash;
    out_user.created_at_ms = now_ms;

    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }
    res.status = StoreStatus::Ok;
    res.target_user_id = out_user.id;
    res.target_username = out_user.username;
    return res;
}

std::optional<UserRecord> Store::find_user_by_canonical(const std::string& canonical_username) {
    std::string err;
    if (!prepare_once(hot_.find_user_canonical,
                      "SELECT id, username, username_canonical, password_hash, created_at_ms "
                      "FROM users WHERE username_canonical = ?;",
                      err)) {
        return std::nullopt;
    }
    StatementResetGuard guard(hot_.find_user_canonical);
    hot_.find_user_canonical.bind_text(1, canonical_username);
    if (hot_.find_user_canonical.step(err) == Statement::StepResult::Row) {
        UserRecord u;
        u.id = hot_.find_user_canonical.col_int64(0);
        u.username = hot_.find_user_canonical.col_text(1);
        u.username_canonical = hot_.find_user_canonical.col_text(2);
        u.password_hash = hot_.find_user_canonical.col_text(3);
        u.created_at_ms = hot_.find_user_canonical.col_int64(4);
        return u;
    }
    return std::nullopt;
}

std::optional<UserRecord> Store::find_user_by_id(std::int64_t user_id) {
    std::string err;
    if (!prepare_once(hot_.find_user_id,
                      "SELECT id, username, username_canonical, password_hash, created_at_ms "
                      "FROM users WHERE id = ?;",
                      err)) {
        return std::nullopt;
    }
    StatementResetGuard guard(hot_.find_user_id);
    hot_.find_user_id.bind_int64(1, user_id);
    if (hot_.find_user_id.step(err) == Statement::StepResult::Row) {
        UserRecord u;
        u.id = hot_.find_user_id.col_int64(0);
        u.username = hot_.find_user_id.col_text(1);
        u.username_canonical = hot_.find_user_id.col_text(2);
        u.password_hash = hot_.find_user_id.col_text(3);
        u.created_at_ms = hot_.find_user_id.col_int64(4);
        return u;
    }
    return std::nullopt;
}

StoredMessageResult Store::store_private_message_in_tx(std::int64_t sender_id,
                                                         const std::string& client_message_id,
                                                         const std::string& recipient_canonical,
                                                         const std::string& body,
                                                         const std::string& body_sha256,
                                                         std::int64_t now_ms) {
    StoredMessageResult res;
    std::string err;

    auto sender_opt = find_user_by_id(sender_id);
    auto peer_opt = find_user_by_canonical(recipient_canonical);
    if (!sender_opt || !peer_opt) {
        res.status = StoreStatus::NotFound;
        res.error_code = "USER_NOT_FOUND";
        res.error_message = "Recipient user does not exist";
        return res;
    }
    if (peer_opt->id == sender_id) {
        res.status = StoreStatus::InvalidInput;
        res.error_code = "VALIDATION_ERROR";
        res.error_message = "Cannot send a private message to yourself";
        return res;
    }

    // Idempotency check
    {
        if (!prepare_once(hot_.priv_chk_idemp,
                          "SELECT id, conv_type, peer_user_id, body_sha256, created_at_ms "
                          "FROM messages WHERE sender_id = ? AND client_message_id = ?;",
                          err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        StatementResetGuard guard(hot_.priv_chk_idemp);
        hot_.priv_chk_idemp.bind_int64(1, sender_id);
        hot_.priv_chk_idemp.bind_text(2, client_message_id);
        const auto step_res = hot_.priv_chk_idemp.step(err);
        if (step_res == Statement::StepResult::Error) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        if (step_res == Statement::StepResult::Row) {
            const std::int64_t existing_id = hot_.priv_chk_idemp.col_int64(0);
            const std::string existing_type = hot_.priv_chk_idemp.col_text(1);
            const std::int64_t existing_peer =
                hot_.priv_chk_idemp.col_is_null(2) ? 0 : hot_.priv_chk_idemp.col_int64(2);
            const std::string existing_hash = hot_.priv_chk_idemp.col_text(3);
            const std::int64_t existing_ts = hot_.priv_chk_idemp.col_int64(4);
            if (existing_type == "private" && existing_peer == peer_opt->id &&
                existing_hash == body_sha256) {
                res.status = StoreStatus::Duplicate;
                res.message.id = existing_id;
                res.message.sender_id = sender_id;
                res.message.sender_username = sender_opt->username;
                res.message.client_message_id = client_message_id;
                res.message.conv_type = "private";
                res.message.peer_user_id = peer_opt->id;
                res.message.peer_username = peer_opt->username;
                res.message.body = body;
                res.message.created_at_ms = existing_ts;
                res.recipient_ids = {peer_opt->id};
                return res;
            }
            res.status = StoreStatus::Conflict;
            res.error_code = "IDEMPOTENCY_CONFLICT";
            res.error_message = "client_message_id already used for a different payload";
            return res;
        }
    }

    if (!prepare_once(hot_.priv_ins_msg,
                      "INSERT INTO messages(sender_id, client_message_id, conv_type, peer_user_id, "
                      "group_id, body, body_sha256, created_at_ms) "
                      "VALUES(?, ?, 'private', ?, NULL, ?, ?, ?);",
                      err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    {
        StatementResetGuard guard(hot_.priv_ins_msg);
        hot_.priv_ins_msg.bind_int64(1, sender_id);
        hot_.priv_ins_msg.bind_text(2, client_message_id);
        hot_.priv_ins_msg.bind_int64(3, peer_opt->id);
        hot_.priv_ins_msg.bind_text(4, body);
        hot_.priv_ins_msg.bind_text(5, body_sha256);
        hot_.priv_ins_msg.bind_int64(6, now_ms);
        if (hot_.priv_ins_msg.step(err) == Statement::StepResult::Error) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
    }

    const std::int64_t msg_id = db_.last_insert_rowid();

    if (!prepare_once(hot_.priv_ins_recip,
                      "INSERT INTO message_recipients(message_id, recipient_id, status, stored_at_ms, cancelled) "
                      "VALUES(?, ?, 0, ?, 0);",
                      err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    {
        StatementResetGuard guard(hot_.priv_ins_recip);
        hot_.priv_ins_recip.bind_int64(1, msg_id);
        hot_.priv_ins_recip.bind_int64(2, peer_opt->id);
        hot_.priv_ins_recip.bind_int64(3, now_ms);
        if (hot_.priv_ins_recip.step(err) == Statement::StepResult::Error) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
    }

    res.status = StoreStatus::Ok;
    res.message.id = msg_id;
    res.message.sender_id = sender_id;
    res.message.sender_username = sender_opt->username;
    res.message.client_message_id = client_message_id;
    res.message.conv_type = "private";
    res.message.peer_user_id = peer_opt->id;
    res.message.peer_username = peer_opt->username;
    res.message.body = body;
    res.message.created_at_ms = now_ms;
    res.recipient_ids = {peer_opt->id};
    return res;
}

StoredMessageResult Store::store_private_message(std::int64_t sender_id,
                                                 const std::string& client_message_id,
                                                 const std::string& recipient_canonical,
                                                 const std::string& body,
                                                 const std::string& body_sha256,
                                                 std::int64_t now_ms) {
    StoredMessageResult res;
    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    res = store_private_message_in_tx(
        sender_id, client_message_id, recipient_canonical, body, body_sha256, now_ms);
    if (res.status != StoreStatus::Ok && res.status != StoreStatus::Duplicate) {
        tx.rollback();
        return res;
    }

    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        tx.rollback();
        res = StoredMessageResult{};
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_ && res.status == StoreStatus::Ok) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }
    return res;
}

StoredMessageResult Store::store_group_message(std::int64_t sender_id,
                                               const std::string& client_message_id,
                                               const std::string& group_canonical,
                                               const std::string& body,
                                               const std::string& body_sha256,
                                               std::int64_t now_ms) {
    StoredMessageResult res;
    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    auto sender_opt = find_user_by_id(sender_id);
    if (!sender_opt) {
        res.status = StoreStatus::NotFound;
        res.error_code = "USER_NOT_FOUND";
        res.error_message = "Sender user not found";
        return res;
    }

    std::int64_t group_id = 0;
    std::string group_name;
    {
        if (!prepare_once(hot_.grp_find,
                          "SELECT id, name FROM groups WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                          err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        StatementResetGuard guard(hot_.grp_find);
        hot_.grp_find.bind_text(1, group_canonical);
        if (hot_.grp_find.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "GROUP_NOT_FOUND";
            res.error_message = "Group does not exist";
            return res;
        }
        group_id = hot_.grp_find.col_int64(0);
        group_name = hot_.grp_find.col_text(1);
    }

    // Must be an active member
    {
        if (!prepare_once(hot_.grp_chk_member,
                          "SELECT role FROM group_membership_periods "
                          "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                          err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        StatementResetGuard guard(hot_.grp_chk_member);
        hot_.grp_chk_member.bind_int64(1, group_id);
        hot_.grp_chk_member.bind_int64(2, sender_id);
        if (hot_.grp_chk_member.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::Forbidden;
            res.error_code = "FORBIDDEN";
            res.error_message = "You are not an active member of this group";
            return res;
        }
    }

    // Idempotency check
    {
        if (!prepare_once(hot_.grp_chk_idemp,
                          "SELECT id, conv_type, group_id, body_sha256, created_at_ms "
                          "FROM messages WHERE sender_id = ? AND client_message_id = ?;",
                          err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        StatementResetGuard guard(hot_.grp_chk_idemp);
        hot_.grp_chk_idemp.bind_int64(1, sender_id);
        hot_.grp_chk_idemp.bind_text(2, client_message_id);
        if (hot_.grp_chk_idemp.step(err) == Statement::StepResult::Row) {
            const std::int64_t existing_id = hot_.grp_chk_idemp.col_int64(0);
            const std::string existing_type = hot_.grp_chk_idemp.col_text(1);
            const std::int64_t existing_group =
                hot_.grp_chk_idemp.col_is_null(2) ? 0 : hot_.grp_chk_idemp.col_int64(2);
            const std::string existing_hash = hot_.grp_chk_idemp.col_text(3);
            const std::int64_t existing_ts = hot_.grp_chk_idemp.col_int64(4);
            if (existing_type == "group" && existing_group == group_id &&
                existing_hash == body_sha256) {
                if (prepare_once(hot_.grp_list_recips,
                                 "SELECT recipient_id FROM message_recipients "
                                 "WHERE message_id = ? AND cancelled = 0;",
                                 err)) {
                    StatementResetGuard rguard(hot_.grp_list_recips);
                    hot_.grp_list_recips.bind_int64(1, existing_id);
                    while (hot_.grp_list_recips.step(err) == Statement::StepResult::Row) {
                        res.recipient_ids.push_back(hot_.grp_list_recips.col_int64(0));
                    }
                }
                tx.commit(err);
                res.status = StoreStatus::Duplicate;
                res.message.id = existing_id;
                res.message.sender_id = sender_id;
                res.message.sender_username = sender_opt->username;
                res.message.client_message_id = client_message_id;
                res.message.conv_type = "group";
                res.message.group_id = group_id;
                res.message.group_name = group_name;
                res.message.body = body;
                res.message.created_at_ms = existing_ts;
                return res;
            }
            res.status = StoreStatus::Conflict;
            res.error_code = "IDEMPOTENCY_CONFLICT";
            res.error_message = "client_message_id already used for a different payload";
            return res;
        }
    }

    if (!prepare_once(hot_.grp_ins_msg,
                      "INSERT INTO messages(sender_id, client_message_id, conv_type, peer_user_id, "
                      "group_id, body, body_sha256, created_at_ms) "
                      "VALUES(?, ?, 'group', NULL, ?, ?, ?, ?);",
                      err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    {
        StatementResetGuard guard(hot_.grp_ins_msg);
        hot_.grp_ins_msg.bind_int64(1, sender_id);
        hot_.grp_ins_msg.bind_text(2, client_message_id);
        hot_.grp_ins_msg.bind_int64(3, group_id);
        hot_.grp_ins_msg.bind_text(4, body);
        hot_.grp_ins_msg.bind_text(5, body_sha256);
        hot_.grp_ins_msg.bind_int64(6, now_ms);
        if (hot_.grp_ins_msg.step(err) == Statement::StepResult::Error) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
    }

    const std::int64_t msg_id = db_.last_insert_rowid();

    // Snapshot all eligible active recipients atomically within the commit transaction
    if (!prepare_once(hot_.grp_ins_snap,
                      "INSERT INTO message_recipients(message_id, recipient_id, status, stored_at_ms, cancelled) "
                      "SELECT ?, user_id, 0, ?, 0 FROM group_membership_periods "
                      "WHERE group_id = ? AND left_at_ms IS NULL AND user_id != ?;",
                      err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    {
        StatementResetGuard guard(hot_.grp_ins_snap);
        hot_.grp_ins_snap.bind_int64(1, msg_id);
        hot_.grp_ins_snap.bind_int64(2, now_ms);
        hot_.grp_ins_snap.bind_int64(3, group_id);
        hot_.grp_ins_snap.bind_int64(4, sender_id);
        if (hot_.grp_ins_snap.step(err) == Statement::StepResult::Error) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
    }

    if (prepare_once(hot_.grp_list_recips,
                     "SELECT recipient_id FROM message_recipients WHERE message_id = ? AND cancelled = 0;",
                     err)) {
        StatementResetGuard guard(hot_.grp_list_recips);
        hot_.grp_list_recips.bind_int64(1, msg_id);
        while (hot_.grp_list_recips.step(err) == Statement::StepResult::Row) {
            res.recipient_ids.push_back(hot_.grp_list_recips.col_int64(0));
        }
    }

    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }

    res.status = StoreStatus::Ok;
    res.message.id = msg_id;
    res.message.sender_id = sender_id;
    res.message.sender_username = sender_opt->username;
    res.message.client_message_id = client_message_id;
    res.message.conv_type = "group";
    res.message.group_id = group_id;
    res.message.group_name = group_name;
    res.message.body = body;
    res.message.created_at_ms = now_ms;
    return res;
}

ActionResult Store::create_group(std::int64_t owner_id,
                                 const std::string& display_name,
                                 const std::string& canonical_name,
                                 std::int64_t now_ms) {
    ActionResult res;
    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    const std::int64_t max_msg_id = current_max_message_id();

    Statement ins_g;
    if (!ins_g.prepare(db_.handle(),
                       "INSERT INTO groups(name, name_canonical, owner_user_id, created_at_ms, deleted_at_ms) "
                       "VALUES(?, ?, ?, ?, NULL);",
                       err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    ins_g.bind_text(1, display_name);
    ins_g.bind_text(2, canonical_name);
    ins_g.bind_int64(3, owner_id);
    ins_g.bind_int64(4, now_ms);
    if (ins_g.step(err) == Statement::StepResult::Error) {
        if (is_sqlite_constraint_error(err)) {
            res.status = StoreStatus::AlreadyExists;
            res.error_code = "GROUP_EXISTS";
            res.error_message = "An active group with this name already exists";
        } else {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
        }
        return res;
    }

    const std::int64_t group_id = db_.last_insert_rowid();

    Statement ins_m;
    if (!ins_m.prepare(db_.handle(),
                       "INSERT INTO group_membership_periods"
                       "(group_id, user_id, role, start_after_message_id, end_at_message_id, joined_at_ms, left_at_ms) "
                       "VALUES(?, ?, 'owner', ?, NULL, ?, NULL);",
                       err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    ins_m.bind_int64(1, group_id);
    ins_m.bind_int64(2, owner_id);
    ins_m.bind_int64(3, max_msg_id);
    ins_m.bind_int64(4, now_ms);
    if (ins_m.step(err) == Statement::StepResult::Error) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }

    res.status = StoreStatus::Ok;
    res.group_id = group_id;
    res.group_name = display_name;
    res.notify_user_ids = {owner_id};
    return res;
}

ActionResult Store::invite_to_group(std::int64_t actor_id,
                                    const std::string& group_canonical,
                                    const std::string& target_canonical,
                                    std::int64_t now_ms) {
    ActionResult res;
    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    std::int64_t group_id = 0;
    std::string group_name;
    {
        Statement g;
        if (!g.prepare(db_.handle(),
                       "SELECT id, name FROM groups WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        g.bind_text(1, group_canonical);
        if (g.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "GROUP_NOT_FOUND";
            res.error_message = "Group does not exist";
            return res;
        }
        group_id = g.col_int64(0);
        group_name = g.col_text(1);
    }

    // Check actor role
    {
        Statement r;
        if (!r.prepare(db_.handle(),
                       "SELECT role FROM group_membership_periods "
                       "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        r.bind_int64(1, group_id);
        r.bind_int64(2, actor_id);
        if (r.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::Forbidden;
            res.error_code = "FORBIDDEN";
            res.error_message = "Only active group members may access this group";
            return res;
        }
        const std::string role = r.col_text(0);
        if (role != "owner" && role != "admin") {
            res.status = StoreStatus::Forbidden;
            res.error_code = "FORBIDDEN";
            res.error_message = "Only owners or admins may invite members";
            return res;
        }
    }

    auto target_opt = find_user_by_canonical(target_canonical);
    if (!target_opt) {
        res.status = StoreStatus::NotFound;
        res.error_code = "USER_NOT_FOUND";
        res.error_message = "Invited user does not exist";
        return res;
    }

    // Check if already active member
    {
        Statement chk;
        if (!chk.prepare(db_.handle(),
                         "SELECT 1 FROM group_membership_periods "
                         "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                         err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        chk.bind_int64(1, group_id);
        chk.bind_int64(2, target_opt->id);
        if (chk.step(err) == Statement::StepResult::Row) {
            res.status = StoreStatus::AlreadyExists;
            res.error_code = "ALREADY_MEMBER";
            res.error_message = "User is already an active member of this group";
            return res;
        }
    }

    Statement ins;
    if (!ins.prepare(db_.handle(),
                     "INSERT INTO group_invitations"
                     "(group_id, invited_user_id, invited_by_user_id, status, created_at_ms, updated_at_ms) "
                     "VALUES(?, ?, ?, 'pending', ?, ?);",
                     err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    ins.bind_int64(1, group_id);
    ins.bind_int64(2, target_opt->id);
    ins.bind_int64(3, actor_id);
    ins.bind_int64(4, now_ms);
    ins.bind_int64(5, now_ms);
    if (ins.step(err) == Statement::StepResult::Error) {
        if (is_sqlite_constraint_error(err)) {
            res.status = StoreStatus::AlreadyExists;
            res.error_code = "INVITE_PENDING";
            res.error_message = "An invitation is already pending for this user";
        } else {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
        }
        return res;
    }

    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }

    res.status = StoreStatus::Ok;
    res.group_id = group_id;
    res.group_name = group_name;
    res.target_user_id = target_opt->id;
    res.target_username = target_opt->username;
    res.notify_user_ids = {target_opt->id};
    return res;
}

ActionResult Store::respond_group_invite(std::int64_t user_id,
                                         const std::string& group_canonical,
                                         bool accept,
                                         std::int64_t now_ms) {
    ActionResult res;
    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    std::int64_t group_id = 0;
    std::string group_name;
    {
        Statement g;
        if (!g.prepare(db_.handle(),
                       "SELECT id, name FROM groups WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        g.bind_text(1, group_canonical);
        if (g.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "GROUP_NOT_FOUND";
            res.error_message = "Group does not exist";
            return res;
        }
        group_id = g.col_int64(0);
        group_name = g.col_text(1);
    }

    std::int64_t invite_id = 0;
    {
        Statement inv;
        if (!inv.prepare(db_.handle(),
                         "SELECT id FROM group_invitations "
                         "WHERE group_id = ? AND invited_user_id = ? AND status = 'pending';",
                         err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        inv.bind_int64(1, group_id);
        inv.bind_int64(2, user_id);
        if (inv.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::Forbidden;
            res.error_code = "NO_INVITATION";
            res.error_message = "No pending invitation exists for this group";
            return res;
        }
        invite_id = inv.col_int64(0);
    }

    Statement upd;
    if (!upd.prepare(db_.handle(),
                     "UPDATE group_invitations SET status = ?, updated_at_ms = ? WHERE id = ?;",
                     err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    upd.bind_text(1, accept ? "accepted" : "declined");
    upd.bind_int64(2, now_ms);
    upd.bind_int64(3, invite_id);
    if (upd.step(err) == Statement::StepResult::Error) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    if (accept) {
        const std::int64_t max_msg_id = current_max_message_id();
        Statement ins_m;
        if (!ins_m.prepare(db_.handle(),
                           "INSERT INTO group_membership_periods"
                           "(group_id, user_id, role, start_after_message_id, end_at_message_id, joined_at_ms, left_at_ms) "
                           "VALUES(?, ?, 'member', ?, NULL, ?, NULL);",
                           err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        ins_m.bind_int64(1, group_id);
        ins_m.bind_int64(2, user_id);
        ins_m.bind_int64(3, max_msg_id);
        ins_m.bind_int64(4, now_ms);
        if (ins_m.step(err) == Statement::StepResult::Error) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
    }

    auto notify = active_group_member_ids(group_id);
    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }

    res.status = StoreStatus::Ok;
    res.group_id = group_id;
    res.group_name = group_name;
    res.notify_user_ids = std::move(notify);
    return res;
}

ActionResult Store::leave_group(std::int64_t user_id,
                                const std::string& group_canonical,
                                std::int64_t now_ms) {
    ActionResult res;
    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    std::int64_t group_id = 0;
    std::string group_name;
    {
        Statement g;
        if (!g.prepare(db_.handle(),
                       "SELECT id, name FROM groups WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        g.bind_text(1, group_canonical);
        if (g.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "GROUP_NOT_FOUND";
            res.error_message = "Group does not exist";
            return res;
        }
        group_id = g.col_int64(0);
        group_name = g.col_text(1);
    }

    std::string my_role;
    {
        Statement m;
        if (!m.prepare(db_.handle(),
                       "SELECT role FROM group_membership_periods "
                       "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        m.bind_int64(1, group_id);
        m.bind_int64(2, user_id);
        if (m.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::Forbidden;
            res.error_code = "FORBIDDEN";
            res.error_message = "You are not an active member of this group";
            return res;
        }
        my_role = m.col_text(0);
    }

    auto members = active_group_member_ids(group_id);
    if (my_role == "owner" && members.size() > 1) {
        res.status = StoreStatus::Conflict;
        res.error_code = "OWNER_TRANSFER_REQUIRED";
        res.error_message =
            "Last owner cannot leave while other members remain; transfer ownership or delete group";
        return res;
    }

    const std::int64_t max_msg_id = current_max_message_id();
    Statement close_m;
    if (!close_m.prepare(db_.handle(),
                         "UPDATE group_membership_periods "
                         "SET end_at_message_id = ?, left_at_ms = ? "
                         "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                         err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    close_m.bind_int64(1, max_msg_id);
    close_m.bind_int64(2, now_ms);
    close_m.bind_int64(3, group_id);
    close_m.bind_int64(4, user_id);
    if (close_m.step(err) == Statement::StepResult::Error) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    // Cancel any undelivered messages in this group for the leaving user
    Statement cancel_r;
    if (!cancel_r.prepare(db_.handle(),
                          "UPDATE message_recipients SET cancelled = 1 "
                          "WHERE recipient_id = ? AND status = 0 AND cancelled = 0 "
                          "AND message_id IN (SELECT id FROM messages WHERE group_id = ?);",
                          err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    cancel_r.bind_int64(1, user_id);
    cancel_r.bind_int64(2, group_id);
    if (cancel_r.step(err) == Statement::StepResult::Error) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    bool deleted = false;
    if (my_role == "owner" && members.size() == 1) {
        Statement del_g;
        if (!del_g.prepare(db_.handle(), "UPDATE groups SET deleted_at_ms = ? WHERE id = ?;", err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        del_g.bind_int64(1, now_ms);
        del_g.bind_int64(2, group_id);
        if (del_g.step(err) == Statement::StepResult::Error) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        Statement rev;
        if (rev.prepare(db_.handle(),
                        "UPDATE group_invitations SET status = 'revoked', updated_at_ms = ? "
                        "WHERE group_id = ? AND status = 'pending';",
                        err)) {
            rev.bind_int64(1, now_ms);
            rev.bind_int64(2, group_id);
            rev.step(err);
        }
        deleted = true;
    }

    auto remaining = active_group_member_ids(group_id);
    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }

    res.status = StoreStatus::Ok;
    res.group_id = group_id;
    res.group_name = group_name;
    res.group_deleted = deleted;
    res.notify_user_ids = std::move(remaining);
    return res;
}

ActionResult Store::remove_group_member(std::int64_t actor_id,
                                        const std::string& group_canonical,
                                        const std::string& target_canonical,
                                        std::int64_t now_ms) {
    ActionResult res;
    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    std::int64_t group_id = 0;
    std::string group_name;
    {
        Statement g;
        if (!g.prepare(db_.handle(),
                       "SELECT id, name FROM groups WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        g.bind_text(1, group_canonical);
        if (g.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "GROUP_NOT_FOUND";
            res.error_message = "Group does not exist";
            return res;
        }
        group_id = g.col_int64(0);
        group_name = g.col_text(1);
    }

    std::string actor_role;
    {
        Statement r;
        if (!r.prepare(db_.handle(),
                       "SELECT role FROM group_membership_periods "
                       "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        r.bind_int64(1, group_id);
        r.bind_int64(2, actor_id);
        if (r.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::Forbidden;
            res.error_code = "FORBIDDEN";
            res.error_message = "Not an active member of this group";
            return res;
        }
        actor_role = r.col_text(0);
        if (actor_role != "owner" && actor_role != "admin") {
            res.status = StoreStatus::Forbidden;
            res.error_code = "FORBIDDEN";
            res.error_message = "Only owners or admins can remove members";
            return res;
        }
    }

    auto target_opt = find_user_by_canonical(target_canonical);
    if (!target_opt) {
        res.status = StoreStatus::NotFound;
        res.error_code = "USER_NOT_FOUND";
        res.error_message = "Target user does not exist";
        return res;
    }
    if (target_opt->id == actor_id) {
        res.status = StoreStatus::InvalidInput;
        res.error_code = "VALIDATION_ERROR";
        res.error_message = "Use leave command to leave the group yourself";
        return res;
    }

    std::string target_role;
    {
        Statement tr;
        if (!tr.prepare(db_.handle(),
                        "SELECT role FROM group_membership_periods "
                        "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                        err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        tr.bind_int64(1, group_id);
        tr.bind_int64(2, target_opt->id);
        if (tr.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "NOT_A_MEMBER";
            res.error_message = "Target user is not an active member of this group";
            return res;
        }
        target_role = tr.col_text(0);
    }

    if (target_role == "owner" || (actor_role == "admin" && target_role == "admin")) {
        res.status = StoreStatus::Forbidden;
        res.error_code = "FORBIDDEN";
        res.error_message = "Insufficient role to remove target user";
        return res;
    }

    const std::int64_t max_msg_id = current_max_message_id();
    Statement close_m;
    if (!close_m.prepare(db_.handle(),
                         "UPDATE group_membership_periods "
                         "SET end_at_message_id = ?, left_at_ms = ? "
                         "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                         err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    close_m.bind_int64(1, max_msg_id);
    close_m.bind_int64(2, now_ms);
    close_m.bind_int64(3, group_id);
    close_m.bind_int64(4, target_opt->id);
    if (close_m.step(err) == Statement::StepResult::Error) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    // Stop pending group delivery to removed member immediately
    Statement cancel_r;
    if (!cancel_r.prepare(db_.handle(),
                          "UPDATE message_recipients SET cancelled = 1 "
                          "WHERE recipient_id = ? AND status = 0 AND cancelled = 0 "
                          "AND message_id IN (SELECT id FROM messages WHERE group_id = ?);",
                          err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    cancel_r.bind_int64(1, target_opt->id);
    cancel_r.bind_int64(2, group_id);
    if (cancel_r.step(err) == Statement::StepResult::Error) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    auto notify = active_group_member_ids(group_id);
    notify.push_back(target_opt->id);

    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }

    res.status = StoreStatus::Ok;
    res.group_id = group_id;
    res.group_name = group_name;
    res.target_user_id = target_opt->id;
    res.target_username = target_opt->username;
    res.notify_user_ids = std::move(notify);
    return res;
}

ActionResult Store::transfer_group_ownership(std::int64_t actor_id,
                                             const std::string& group_canonical,
                                             const std::string& target_canonical,
                                             std::int64_t /*now_ms*/) {
    ActionResult res;
    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    std::int64_t group_id = 0;
    std::string group_name;
    std::int64_t owner_id = 0;
    {
        Statement g;
        if (!g.prepare(db_.handle(),
                       "SELECT id, name, owner_user_id FROM groups "
                       "WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        g.bind_text(1, group_canonical);
        if (g.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "GROUP_NOT_FOUND";
            res.error_message = "Group does not exist";
            return res;
        }
        group_id = g.col_int64(0);
        group_name = g.col_text(1);
        owner_id = g.col_int64(2);
    }

    if (owner_id != actor_id) {
        res.status = StoreStatus::Forbidden;
        res.error_code = "FORBIDDEN";
        res.error_message = "Only the current group owner can transfer ownership";
        return res;
    }

    auto target_opt = find_user_by_canonical(target_canonical);
    if (!target_opt) {
        res.status = StoreStatus::NotFound;
        res.error_code = "USER_NOT_FOUND";
        res.error_message = "Target user does not exist";
        return res;
    }
    if (target_opt->id == actor_id) {
        res.status = StoreStatus::InvalidInput;
        res.error_code = "VALIDATION_ERROR";
        res.error_message = "You are already the owner";
        return res;
    }

    {
        Statement chk;
        if (!chk.prepare(db_.handle(),
                         "SELECT 1 FROM group_membership_periods "
                         "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                         err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        chk.bind_int64(1, group_id);
        chk.bind_int64(2, target_opt->id);
        if (chk.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::Forbidden;
            res.error_code = "NOT_A_MEMBER";
            res.error_message = "Target user must be an active member of the group";
            return res;
        }
    }

    {
        Statement u1;
        if (!u1.prepare(db_.handle(),
                        "UPDATE group_membership_periods SET role = 'admin' "
                        "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                        err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        u1.bind_int64(1, group_id);
        u1.bind_int64(2, actor_id);
        if (u1.step(err) == Statement::StepResult::Error) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
    }
    {
        Statement u2;
        if (!u2.prepare(db_.handle(),
                        "UPDATE group_membership_periods SET role = 'owner' "
                        "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                        err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        u2.bind_int64(1, group_id);
        u2.bind_int64(2, target_opt->id);
        if (u2.step(err) == Statement::StepResult::Error) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
    }
    {
        Statement ug;
        if (!ug.prepare(db_.handle(), "UPDATE groups SET owner_user_id = ? WHERE id = ?;", err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        ug.bind_int64(1, target_opt->id);
        ug.bind_int64(2, group_id);
        if (ug.step(err) == Statement::StepResult::Error) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
    }

    auto notify = active_group_member_ids(group_id);
    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }

    res.status = StoreStatus::Ok;
    res.group_id = group_id;
    res.group_name = group_name;
    res.target_user_id = target_opt->id;
    res.target_username = target_opt->username;
    res.notify_user_ids = std::move(notify);
    return res;
}

ActionResult Store::set_group_member_role(std::int64_t actor_id,
                                          const std::string& group_canonical,
                                          const std::string& target_canonical,
                                          const std::string& new_role,
                                          std::int64_t /*now_ms*/) {
    ActionResult res;
    if (new_role != "admin" && new_role != "member") {
        res.status = StoreStatus::InvalidInput;
        res.error_code = "VALIDATION_ERROR";
        res.error_message = "Role must be 'admin' or 'member'";
        return res;
    }

    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    std::int64_t group_id = 0;
    std::string group_name;
    std::int64_t owner_id = 0;
    {
        Statement g;
        if (!g.prepare(db_.handle(),
                       "SELECT id, name, owner_user_id FROM groups "
                       "WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        g.bind_text(1, group_canonical);
        if (g.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "GROUP_NOT_FOUND";
            res.error_message = "Group does not exist";
            return res;
        }
        group_id = g.col_int64(0);
        group_name = g.col_text(1);
        owner_id = g.col_int64(2);
    }

    if (owner_id != actor_id) {
        res.status = StoreStatus::Forbidden;
        res.error_code = "FORBIDDEN";
        res.error_message = "Only group owner can promote or demote admins";
        return res;
    }

    auto target_opt = find_user_by_canonical(target_canonical);
    if (!target_opt) {
        res.status = StoreStatus::NotFound;
        res.error_code = "USER_NOT_FOUND";
        res.error_message = "Target user does not exist";
        return res;
    }
    if (target_opt->id == actor_id) {
        res.status = StoreStatus::InvalidInput;
        res.error_code = "VALIDATION_ERROR";
        res.error_message = "Cannot change owner's own role without transferring ownership";
        return res;
    }

    Statement upd;
    if (!upd.prepare(db_.handle(),
                     "UPDATE group_membership_periods SET role = ? "
                     "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                     err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    upd.bind_text(1, new_role);
    upd.bind_int64(2, group_id);
    upd.bind_int64(3, target_opt->id);
    if (upd.step(err) == Statement::StepResult::Error) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (db_.changes() == 0) {
        res.status = StoreStatus::NotFound;
        res.error_code = "NOT_A_MEMBER";
        res.error_message = "Target user is not an active member";
        return res;
    }

    auto notify = active_group_member_ids(group_id);
    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }

    res.status = StoreStatus::Ok;
    res.group_id = group_id;
    res.group_name = group_name;
    res.target_user_id = target_opt->id;
    res.target_username = target_opt->username;
    res.notify_user_ids = std::move(notify);
    return res;
}

ActionResult Store::delete_group(std::int64_t actor_id,
                                 const std::string& group_canonical,
                                 std::int64_t now_ms) {
    ActionResult res;
    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    std::int64_t group_id = 0;
    std::string group_name;
    std::int64_t owner_id = 0;
    {
        Statement g;
        if (!g.prepare(db_.handle(),
                       "SELECT id, name, owner_user_id FROM groups "
                       "WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        g.bind_text(1, group_canonical);
        if (g.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "GROUP_NOT_FOUND";
            res.error_message = "Group does not exist";
            return res;
        }
        group_id = g.col_int64(0);
        group_name = g.col_text(1);
        owner_id = g.col_int64(2);
    }

    if (owner_id != actor_id) {
        res.status = StoreStatus::Forbidden;
        res.error_code = "FORBIDDEN";
        res.error_message = "Only the group owner can delete the group";
        return res;
    }

    auto notify = active_group_member_ids(group_id);
    const std::int64_t max_msg_id = current_max_message_id();

    Statement del_g;
    if (!del_g.prepare(db_.handle(), "UPDATE groups SET deleted_at_ms = ? WHERE id = ?;", err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    del_g.bind_int64(1, now_ms);
    del_g.bind_int64(2, group_id);
    if (del_g.step(err) == Statement::StepResult::Error) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    Statement close_all;
    if (!close_all.prepare(db_.handle(),
                           "UPDATE group_membership_periods "
                           "SET end_at_message_id = ?, left_at_ms = ? "
                           "WHERE group_id = ? AND left_at_ms IS NULL;",
                           err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    close_all.bind_int64(1, max_msg_id);
    close_all.bind_int64(2, now_ms);
    close_all.bind_int64(3, group_id);
    if (close_all.step(err) == Statement::StepResult::Error) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    Statement rev;
    if (rev.prepare(db_.handle(),
                    "UPDATE group_invitations SET status = 'revoked', updated_at_ms = ? "
                    "WHERE group_id = ? AND status = 'pending';",
                    err)) {
        rev.bind_int64(1, now_ms);
        rev.bind_int64(2, group_id);
        rev.step(err);
    }

    Statement cancel_all;
    if (cancel_all.prepare(db_.handle(),
                           "UPDATE message_recipients SET cancelled = 1 "
                           "WHERE status = 0 AND cancelled = 0 "
                           "AND message_id IN (SELECT id FROM messages WHERE group_id = ?);",
                           err)) {
        cancel_all.bind_int64(1, group_id);
        cancel_all.step(err);
    }

    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }

    res.status = StoreStatus::Ok;
    res.group_id = group_id;
    res.group_name = group_name;
    res.group_deleted = true;
    res.notify_user_ids = std::move(notify);
    return res;
}

std::vector<GroupInfo> Store::list_user_groups(std::int64_t user_id) {
    std::vector<GroupInfo> out;
    Statement stmt;
    std::string err;
    const char* sql = R"SQL(
SELECT g.id,
       g.name,
       ou.username,
       p.role,
       (SELECT COUNT(*) FROM group_membership_periods p2
        WHERE p2.group_id = g.id AND p2.left_at_ms IS NULL) AS member_count,
       (SELECT COUNT(*) FROM message_recipients r
        JOIN messages m ON m.id = r.message_id
        WHERE r.recipient_id = ? AND r.status < 2 AND r.cancelled = 0 AND m.group_id = g.id) AS unread_count
FROM groups g
JOIN group_membership_periods p ON p.group_id = g.id
JOIN users ou ON ou.id = g.owner_user_id
WHERE p.user_id = ? AND p.left_at_ms IS NULL AND g.deleted_at_ms IS NULL
ORDER BY g.name COLLATE NOCASE ASC;
)SQL";
    if (!stmt.prepare(db_.handle(), sql, err)) return out;
    stmt.bind_int64(1, user_id);
    stmt.bind_int64(2, user_id);
    while (stmt.step(err) == Statement::StepResult::Row) {
        GroupInfo gi;
        gi.id = stmt.col_int64(0);
        gi.name = stmt.col_text(1);
        gi.owner_username = stmt.col_text(2);
        gi.my_role = stmt.col_text(3);
        gi.member_count = stmt.col_int(4);
        gi.unread_count = stmt.col_int(5);
        out.push_back(std::move(gi));
    }
    return out;
}

std::vector<GroupInviteInfo> Store::list_pending_invites(std::int64_t user_id) {
    std::vector<GroupInviteInfo> out;
    Statement stmt;
    std::string err;
    const char* sql = R"SQL(
SELECT g.name, u.username, i.created_at_ms
FROM group_invitations i
JOIN groups g ON g.id = i.group_id
JOIN users u ON u.id = i.invited_by_user_id
WHERE i.invited_user_id = ? AND i.status = 'pending' AND g.deleted_at_ms IS NULL
ORDER BY i.created_at_ms ASC;
)SQL";
    if (!stmt.prepare(db_.handle(), sql, err)) return out;
    stmt.bind_int64(1, user_id);
    while (stmt.step(err) == Statement::StepResult::Row) {
        GroupInviteInfo info;
        info.group_name = stmt.col_text(0);
        info.invited_by = stmt.col_text(1);
        info.created_at_ms = stmt.col_int64(2);
        out.push_back(std::move(info));
    }
    return out;
}

ActionResult Store::list_group_members(std::int64_t actor_id,
                                       const std::string& group_canonical,
                                       std::vector<GroupMemberInfo>& out_members) {
    out_members.clear();
    ActionResult res;
    std::string err;

    std::int64_t group_id = 0;
    std::string group_name;
    {
        Statement g;
        if (!g.prepare(db_.handle(),
                       "SELECT id, name FROM groups WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        g.bind_text(1, group_canonical);
        if (g.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "GROUP_NOT_FOUND";
            res.error_message = "Group does not exist";
            return res;
        }
        group_id = g.col_int64(0);
        group_name = g.col_text(1);
    }

    {
        Statement chk;
        if (!chk.prepare(db_.handle(),
                         "SELECT 1 FROM group_membership_periods "
                         "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                         err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        chk.bind_int64(1, group_id);
        chk.bind_int64(2, actor_id);
        if (chk.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::Forbidden;
            res.error_code = "FORBIDDEN";
            res.error_message = "Only active group members can list members";
            return res;
        }
    }

    Statement stmt;
    if (!stmt.prepare(db_.handle(),
                      "SELECT u.id, u.username, p.role, p.joined_at_ms "
                      "FROM group_membership_periods p "
                      "JOIN users u ON u.id = p.user_id "
                      "WHERE p.group_id = ? AND p.left_at_ms IS NULL "
                      "ORDER BY CASE p.role WHEN 'owner' THEN 0 WHEN 'admin' THEN 1 ELSE 2 END, u.username COLLATE NOCASE ASC;",
                      err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    stmt.bind_int64(1, group_id);
    while (stmt.step(err) == Statement::StepResult::Row) {
        GroupMemberInfo mi;
        mi.user_id = stmt.col_int64(0);
        mi.username = stmt.col_text(1);
        mi.role = stmt.col_text(2);
        mi.joined_at_ms = stmt.col_int64(3);
        out_members.push_back(std::move(mi));
    }

    res.status = StoreStatus::Ok;
    res.group_id = group_id;
    res.group_name = group_name;
    return res;
}

std::vector<MessageRecord> Store::get_pending_deliveries(std::int64_t user_id) {
    std::vector<MessageRecord> out;
    Statement stmt;
    std::string err;
    const char* sql = R"SQL(
SELECT m.id,
       m.sender_id,
       su.username,
       m.client_message_id,
       m.conv_type,
       COALESCE(m.peer_user_id, 0),
       COALESCE(pu.username, ''),
       COALESCE(m.group_id, 0),
       COALESCE(g.name, ''),
       m.body,
       m.created_at_ms,
       r.status
FROM message_recipients r
JOIN messages m ON m.id = r.message_id
JOIN users su ON su.id = m.sender_id
LEFT JOIN users pu ON pu.id = m.peer_user_id
LEFT JOIN groups g ON g.id = m.group_id
WHERE r.recipient_id = ?
  AND r.status = 0
  AND r.cancelled = 0
  AND (
      m.conv_type = 'private'
      OR (
          g.deleted_at_ms IS NULL
          AND EXISTS (
              SELECT 1 FROM group_membership_periods p
              WHERE p.group_id = m.group_id
                AND p.user_id = r.recipient_id
                AND p.left_at_ms IS NULL
                AND m.id > p.start_after_message_id
          )
      )
  )
ORDER BY m.id ASC;
)SQL";
    if (!stmt.prepare(db_.handle(), sql, err)) return out;
    stmt.bind_int64(1, user_id);
    while (stmt.step(err) == Statement::StepResult::Row) {
        MessageRecord rec;
        rec.id = stmt.col_int64(0);
        rec.sender_id = stmt.col_int64(1);
        rec.sender_username = stmt.col_text(2);
        rec.client_message_id = stmt.col_text(3);
        rec.conv_type = stmt.col_text(4);
        rec.peer_user_id = stmt.col_int64(5);
        rec.peer_username = stmt.col_text(6);
        rec.group_id = stmt.col_int64(7);
        rec.group_name = stmt.col_text(8);
        rec.body = stmt.col_text(9);
        rec.created_at_ms = stmt.col_int64(10);
        rec.delivery_status = stmt.col_int(11);
        out.push_back(std::move(rec));
    }
    return out;
}

BatchDeliveredResult Store::mark_delivered_in_tx(std::int64_t recipient_id,
                                                   const std::vector<std::int64_t>& message_ids,
                                                   std::int64_t now_ms) {
    BatchDeliveredResult res;
    if (message_ids.empty()) return res;

    std::string err;
    auto recip_opt = find_user_by_id(recipient_id);
    const std::string recip_name = recip_opt ? recip_opt->username : "";

    if (!prepare_once(hot_.mark_deliv_sel,
                      "SELECT m.sender_id, m.conv_type, COALESCE(su.username, ''), COALESCE(g.name, ''), r.status "
                      "FROM message_recipients r "
                      "JOIN messages m ON m.id = r.message_id "
                      "JOIN users su ON su.id = m.sender_id "
                      "LEFT JOIN groups g ON g.id = m.group_id "
                      "WHERE r.message_id = ? AND r.recipient_id = ? AND r.cancelled = 0;",
                      err) ||
        !prepare_once(hot_.mark_deliv_upd,
                      "UPDATE message_recipients SET status = 1, delivered_at_ms = ? "
                      "WHERE message_id = ? AND recipient_id = ? AND cancelled = 0 AND status < 1;",
                      err)) {
        res.ok = false;
        res.error_message = err;
        return res;
    }

    for (std::int64_t msg_id : message_ids) {
        std::int64_t sender_id = 0;
        std::string conv_type;
        std::string group_name;
        int cur_status = 0;
        {
            StatementResetGuard sel_guard(hot_.mark_deliv_sel);
            hot_.mark_deliv_sel.bind_int64(1, msg_id);
            hot_.mark_deliv_sel.bind_int64(2, recipient_id);
            const auto step_res = hot_.mark_deliv_sel.step(err);
            if (step_res == Statement::StepResult::Error) {
                res.ok = false;
                res.error_message = err;
                res.transitions.clear();
                return res;
            }
            if (step_res != Statement::StepResult::Row) continue;

            sender_id = hot_.mark_deliv_sel.col_int64(0);
            conv_type = hot_.mark_deliv_sel.col_text(1);
            group_name = hot_.mark_deliv_sel.col_text(3);
            cur_status = hot_.mark_deliv_sel.col_int(4);
        }
        if (cur_status >= 1) continue;

        StatementResetGuard upd_guard(hot_.mark_deliv_upd);
        hot_.mark_deliv_upd.bind_int64(1, now_ms);
        hot_.mark_deliv_upd.bind_int64(2, msg_id);
        hot_.mark_deliv_upd.bind_int64(3, recipient_id);
        const auto upd_res = hot_.mark_deliv_upd.step(err);
        if (upd_res == Statement::StepResult::Error) {
            res.ok = false;
            res.error_message = err;
            res.transitions.clear();
            return res;
        }
        if (db_.changes() > 0) {
            ReceiptTransition t;
            t.message_id = msg_id;
            t.sender_id = sender_id;
            t.conv_type = conv_type;
            t.target = (conv_type == "private") ? recip_name : group_name;
            t.recipient_username = recip_name;
            t.new_status = 1;
            t.updated_at_ms = now_ms;
            res.transitions.push_back(std::move(t));
        }
    }
    return res;
}

std::vector<ReceiptTransition> Store::mark_delivered(std::int64_t recipient_id,
                                                     const std::vector<std::int64_t>& message_ids,
                                                     std::int64_t now_ms) {
    if (message_ids.empty()) return {};

    std::string err;
    Transaction tx(db_);
    if (!tx.begin_immediate(err)) return {};

    BatchDeliveredResult res = mark_delivered_in_tx(recipient_id, message_ids, now_ms);
    if (!res.ok) {
        tx.rollback();
        return {};
    }

    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        tx.rollback();
        return {};
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }
    return res.transitions;
}

bool Store::execute_write_batch(const std::vector<BatchWriteItem>& items,
                                std::vector<BatchWriteResult>& out_results,
                                std::string& out_commit_err) {
    out_commit_err.clear();
    out_results.clear();
    out_results.resize(items.size());
    if (items.empty()) return true;

    auto fail_all = [&](const std::string& err_msg) {
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (items[i].kind == BatchWriteItem::Kind::PrivateMessage) {
                out_results[i].priv = StoredMessageResult{};
                out_results[i].priv.status = StoreStatus::InternalError;
                out_results[i].priv.error_code = "DB_ERROR";
                out_results[i].priv.error_message = err_msg;
            } else {
                out_results[i].deliv.transitions.clear();
                out_results[i].deliv.ok = false;
                out_results[i].deliv.error_message = err_msg;
            }
        }
    };

    Transaction tx(db_);
    if (!tx.begin_immediate(out_commit_err)) {
        fail_all(out_commit_err);
        return false;
    }

    const bool use_savepoints = items.size() > 1;
    for (std::size_t i = 0; i < items.size(); ++i) {
        std::string sp_err;
        if (use_savepoints && !db_.savepoint(sp_err)) {
            if (items[i].kind == BatchWriteItem::Kind::PrivateMessage) {
                out_results[i].priv.status = StoreStatus::InternalError;
                out_results[i].priv.error_code = "DB_ERROR";
                out_results[i].priv.error_message = sp_err;
            } else {
                out_results[i].deliv.ok = false;
                out_results[i].deliv.error_message = sp_err;
            }
            continue;
        }

        if (items[i].kind == BatchWriteItem::Kind::PrivateMessage) {
            const auto& req = items[i].priv;
            out_results[i].priv = store_private_message_in_tx(req.sender_id,
                                                              req.client_message_id,
                                                              req.recipient_canonical,
                                                              req.body,
                                                              req.body_sha256,
                                                              req.now_ms);
            if (use_savepoints) {
                const auto st = out_results[i].priv.status;
                if (st != StoreStatus::Ok && st != StoreStatus::Duplicate) {
                    db_.rollback_to_savepoint();
                } else {
                    db_.release_savepoint(sp_err);
                }
            } else if (out_results[i].priv.status != StoreStatus::Ok &&
                       out_results[i].priv.status != StoreStatus::Duplicate) {
                tx.rollback();
                return true;
            }
        } else {
            const auto& req = items[i].deliv;
            out_results[i].deliv =
                mark_delivered_in_tx(req.recipient_id, req.message_ids, req.now_ms);
            if (use_savepoints) {
                if (!out_results[i].deliv.ok) {
                    db_.rollback_to_savepoint();
                } else {
                    db_.release_savepoint(sp_err);
                }
            } else if (!out_results[i].deliv.ok) {
                tx.rollback();
                return true;
            }
        }
    }

    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(out_commit_err)) {
        tx.rollback();
        fail_all(out_commit_err);
        return false;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }
    return true;
}

ActionResult Store::mark_conversation_read(std::int64_t reader_id,
                                           const std::string& conv_type,
                                           const std::string& target_canonical,
                                           std::int64_t up_to_message_id,
                                           std::int64_t now_ms,
                                           std::vector<ReceiptTransition>& out_transitions) {
    out_transitions.clear();
    ActionResult res;
    std::string err;

    Transaction tx(db_);
    if (!tx.begin_immediate(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    auto reader_opt = find_user_by_id(reader_id);
    const std::string reader_name = reader_opt ? reader_opt->username : "";

    std::int64_t peer_id = 0;
    std::int64_t group_id = 0;
    std::string target_display;

    if (conv_type == "private") {
        auto peer_opt = find_user_by_canonical(target_canonical);
        if (!peer_opt) {
            res.status = StoreStatus::NotFound;
            res.error_code = "USER_NOT_FOUND";
            res.error_message = "User not found";
            return res;
        }
        peer_id = peer_opt->id;
        target_display = peer_opt->username;
    } else if (conv_type == "group") {
        Statement g;
        if (!g.prepare(db_.handle(),
                       "SELECT id, name FROM groups WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                       err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        g.bind_text(1, target_canonical);
        if (g.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::NotFound;
            res.error_code = "GROUP_NOT_FOUND";
            res.error_message = "Group does not exist";
            return res;
        }
        group_id = g.col_int64(0);
        target_display = g.col_text(1);

        Statement mem;
        if (!mem.prepare(db_.handle(),
                         "SELECT 1 FROM group_membership_periods "
                         "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                         err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        mem.bind_int64(1, group_id);
        mem.bind_int64(2, reader_id);
        if (mem.step(err) != Statement::StepResult::Row) {
            res.status = StoreStatus::Forbidden;
            res.error_code = "FORBIDDEN";
            res.error_message = "Only active group members can mark group messages read";
            return res;
        }
    } else {
        res.status = StoreStatus::InvalidInput;
        res.error_code = "VALIDATION_ERROR";
        res.error_message = "conversation_type must be 'private' or 'group'";
        return res;
    }

    const std::int64_t cap_id =
        (up_to_message_id > 0) ? up_to_message_id : current_max_message_id();

    Statement sel;
    if (conv_type == "private") {
        if (!sel.prepare(db_.handle(),
                         "SELECT r.message_id, m.sender_id "
                         "FROM message_recipients r "
                         "JOIN messages m ON m.id = r.message_id "
                         "WHERE r.recipient_id = ? AND r.cancelled = 0 AND r.status < 2 "
                         "AND m.conv_type = 'private' AND m.sender_id = ? AND m.peer_user_id = ? "
                         "AND m.id <= ? ORDER BY m.id ASC;",
                         err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        sel.bind_int64(1, reader_id);
        sel.bind_int64(2, peer_id);
        sel.bind_int64(3, reader_id);
        sel.bind_int64(4, cap_id);
    } else {
        if (!sel.prepare(db_.handle(),
                         "SELECT r.message_id, m.sender_id "
                         "FROM message_recipients r "
                         "JOIN messages m ON m.id = r.message_id "
                         "WHERE r.recipient_id = ? AND r.cancelled = 0 AND r.status < 2 "
                         "AND m.conv_type = 'group' AND m.group_id = ? AND m.id <= ? "
                         "ORDER BY m.id ASC;",
                         err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        sel.bind_int64(1, reader_id);
        sel.bind_int64(2, group_id);
        sel.bind_int64(3, cap_id);
    }

    std::vector<std::pair<std::int64_t, std::int64_t>> to_update;
    while (sel.step(err) == Statement::StepResult::Row) {
        to_update.emplace_back(sel.col_int64(0), sel.col_int64(1));
    }

    Statement upd;
    if (!upd.prepare(db_.handle(),
                     "UPDATE message_recipients "
                     "SET status = 2, delivered_at_ms = COALESCE(delivered_at_ms, ?), read_at_ms = ? "
                     "WHERE message_id = ? AND recipient_id = ? AND cancelled = 0 AND status < 2;",
                     err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }

    for (const auto& [msg_id, sender_id] : to_update) {
        upd.reset();
        upd.bind_int64(1, now_ms);
        upd.bind_int64(2, now_ms);
        upd.bind_int64(3, msg_id);
        upd.bind_int64(4, reader_id);
        if (upd.step(err) != Statement::StepResult::Error && db_.changes() > 0) {
            ReceiptTransition t;
            t.message_id = msg_id;
            t.sender_id = sender_id;
            t.conv_type = conv_type;
            t.target = (conv_type == "private") ? reader_name : target_display;
            t.recipient_username = reader_name;
            t.new_status = 2;
            t.updated_at_ms = now_ms;
            out_transitions.push_back(std::move(t));
        }
    }

    const auto tx_commit_start = cx::common::steady_now_us();
    if (!tx.commit(err)) {
        res.status = StoreStatus::InternalError;
        res.error_code = "DB_ERROR";
        res.error_message = err;
        return res;
    }
    if (metrics_) {
        const auto dt = cx::common::steady_now_us() - tx_commit_start;
        if (dt >= 0) metrics_->record_db_tx_commit_us(static_cast<std::uint64_t>(dt));
    }
    res.status = StoreStatus::Ok;
    res.group_id = group_id;
    res.group_name = target_display;
    return res;
}

HistoryResult Store::fetch_history(std::int64_t requester_id,
                                   const std::string& conv_type,
                                   const std::string& target_canonical,
                                   std::int64_t before_id,
                                   int limit) {
    HistoryResult res;
    std::string err;
    const int capped_limit = std::clamp(limit <= 0 ? 50 : limit, 1, 100);
    const std::int64_t cursor_id = (before_id > 0) ? before_id : INT64_MAX;

    if (conv_type == "private") {
        auto peer_opt = find_user_by_canonical(target_canonical);
        if (!peer_opt) {
            res.status = StoreStatus::NotFound;
            res.error_code = "USER_NOT_FOUND";
            res.error_message = "User not found";
            return res;
        }
        Statement stmt;
        const char* sql = R"SQL(
SELECT m.id,
       m.sender_id,
       su.username,
       m.client_message_id,
       m.conv_type,
       COALESCE(m.peer_user_id, 0),
       COALESCE(pu.username, ''),
       m.body,
       m.created_at_ms,
       COALESCE((SELECT MIN(r.status) FROM message_recipients r
                 WHERE r.message_id = m.id AND r.cancelled = 0), 0)
FROM messages m
JOIN users su ON su.id = m.sender_id
LEFT JOIN users pu ON pu.id = m.peer_user_id
WHERE m.conv_type = 'private'
  AND ((m.sender_id = ? AND m.peer_user_id = ?) OR (m.sender_id = ? AND m.peer_user_id = ?))
  AND m.id < ?
ORDER BY m.id DESC
LIMIT ?;
)SQL";
        if (!stmt.prepare(db_.handle(), sql, err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        stmt.bind_int64(1, requester_id);
        stmt.bind_int64(2, peer_opt->id);
        stmt.bind_int64(3, peer_opt->id);
        stmt.bind_int64(4, requester_id);
        stmt.bind_int64(5, cursor_id);
        stmt.bind_int(6, capped_limit + 1);

        while (stmt.step(err) == Statement::StepResult::Row) {
            MessageRecord rec;
            rec.id = stmt.col_int64(0);
            rec.sender_id = stmt.col_int64(1);
            rec.sender_username = stmt.col_text(2);
            rec.client_message_id = stmt.col_text(3);
            rec.conv_type = stmt.col_text(4);
            rec.peer_user_id = stmt.col_int64(5);
            rec.peer_username = stmt.col_text(6);
            rec.body = stmt.col_text(7);
            rec.created_at_ms = stmt.col_int64(8);
            rec.delivery_status = stmt.col_int(9);
            res.messages.push_back(std::move(rec));
        }
    } else if (conv_type == "group") {
        std::int64_t group_id = 0;
        std::string group_name;
        {
            Statement g;
            if (!g.prepare(db_.handle(),
                           "SELECT id, name FROM groups WHERE name_canonical = ? AND deleted_at_ms IS NULL;",
                           err)) {
                res.status = StoreStatus::InternalError;
                res.error_code = "DB_ERROR";
                res.error_message = err;
                return res;
            }
            g.bind_text(1, target_canonical);
            if (g.step(err) != Statement::StepResult::Row) {
                res.status = StoreStatus::NotFound;
                res.error_code = "GROUP_NOT_FOUND";
                res.error_message = "Group does not exist";
                return res;
            }
            group_id = g.col_int64(0);
            group_name = g.col_text(1);
        }

        // Must currently be an active member to view group history
        {
            Statement mem;
            if (!mem.prepare(db_.handle(),
                             "SELECT 1 FROM group_membership_periods "
                             "WHERE group_id = ? AND user_id = ? AND left_at_ms IS NULL;",
                             err)) {
                res.status = StoreStatus::InternalError;
                res.error_code = "DB_ERROR";
                res.error_message = err;
                return res;
            }
            mem.bind_int64(1, group_id);
            mem.bind_int64(2, requester_id);
            if (mem.step(err) != Statement::StepResult::Row) {
                res.status = StoreStatus::Forbidden;
                res.error_code = "FORBIDDEN";
                res.error_message = "Access to group history denied: not an active member";
                return res;
            }
        }

        // Filter strictly to messages sent during any of requester's membership periods
        Statement stmt;
        const char* sql = R"SQL(
SELECT m.id,
       m.sender_id,
       su.username,
       m.client_message_id,
       m.conv_type,
       m.group_id,
       ?,
       m.body,
       m.created_at_ms,
       COALESCE((SELECT MIN(r.status) FROM message_recipients r
                 WHERE r.message_id = m.id AND r.cancelled = 0), 2)
FROM messages m
JOIN users su ON su.id = m.sender_id
WHERE m.conv_type = 'group'
  AND m.group_id = ?
  AND m.id < ?
  AND EXISTS (
      SELECT 1 FROM group_membership_periods p
      WHERE p.group_id = m.group_id
        AND p.user_id = ?
        AND m.id > p.start_after_message_id
        AND (p.end_at_message_id IS NULL OR m.id <= p.end_at_message_id)
  )
ORDER BY m.id DESC
LIMIT ?;
)SQL";
        if (!stmt.prepare(db_.handle(), sql, err)) {
            res.status = StoreStatus::InternalError;
            res.error_code = "DB_ERROR";
            res.error_message = err;
            return res;
        }
        stmt.bind_text(1, group_name);
        stmt.bind_int64(2, group_id);
        stmt.bind_int64(3, cursor_id);
        stmt.bind_int64(4, requester_id);
        stmt.bind_int(5, capped_limit + 1);

        while (stmt.step(err) == Statement::StepResult::Row) {
            MessageRecord rec;
            rec.id = stmt.col_int64(0);
            rec.sender_id = stmt.col_int64(1);
            rec.sender_username = stmt.col_text(2);
            rec.client_message_id = stmt.col_text(3);
            rec.conv_type = stmt.col_text(4);
            rec.group_id = stmt.col_int64(5);
            rec.group_name = stmt.col_text(6);
            rec.body = stmt.col_text(7);
            rec.created_at_ms = stmt.col_int64(8);
            rec.delivery_status = stmt.col_int(9);
            res.messages.push_back(std::move(rec));
        }
    } else {
        res.status = StoreStatus::InvalidInput;
        res.error_code = "VALIDATION_ERROR";
        res.error_message = "conversation_type must be 'private' or 'group'";
        return res;
    }

    if (static_cast<int>(res.messages.size()) > capped_limit) {
        res.has_more = true;
        res.messages.pop_back();
    }
    std::reverse(res.messages.begin(), res.messages.end());
    if (!res.messages.empty()) {
        res.next_before_id = res.messages.front().id;
    }
    res.status = StoreStatus::Ok;
    return res;
}

std::vector<ConversationSummary> Store::get_conversations_summary(std::int64_t user_id) {
    std::vector<ConversationSummary> out;
    std::string err;

    // 1. Private conversations
    {
        Statement stmt;
        const char* sql = R"SQL(
WITH peer_msgs AS (
    SELECT CASE WHEN m.sender_id = ? THEN m.peer_user_id ELSE m.sender_id END AS other_id,
           m.id AS msg_id,
           m.sender_id,
           m.body,
           m.created_at_ms
    FROM messages m
    WHERE m.conv_type = 'private' AND (m.sender_id = ? OR m.peer_user_id = ?)
),
latest AS (
    SELECT other_id, MAX(msg_id) AS max_id FROM peer_msgs GROUP BY other_id
)
SELECT u.username,
       l.max_id,
       su.username,
       m.body,
       m.created_at_ms,
       (SELECT COUNT(*) FROM message_recipients r
        JOIN messages pm ON pm.id = r.message_id
        WHERE r.recipient_id = ? AND r.status < 2 AND r.cancelled = 0
          AND pm.conv_type = 'private' AND pm.sender_id = u.id AND pm.peer_user_id = ?) AS unread
FROM latest l
JOIN messages m ON m.id = l.max_id
JOIN users u ON u.id = l.other_id
JOIN users su ON su.id = m.sender_id
ORDER BY l.max_id DESC;
)SQL";
        if (stmt.prepare(db_.handle(), sql, err)) {
            stmt.bind_int64(1, user_id);
            stmt.bind_int64(2, user_id);
            stmt.bind_int64(3, user_id);
            stmt.bind_int64(4, user_id);
            stmt.bind_int64(5, user_id);
            while (stmt.step(err) == Statement::StepResult::Row) {
                ConversationSummary s;
                s.conv_type = "private";
                s.target = stmt.col_text(0);
                s.last_message_id = stmt.col_int64(1);
                s.last_sender = stmt.col_text(2);
                std::string prev = stmt.col_text(3);
                if (prev.size() > 120) {
                    prev.resize(120);
                    while (!prev.empty() && (static_cast<unsigned char>(prev.back()) & 0xC0u) == 0x80u) {
                        prev.pop_back();
                    }
                    prev += "...";
                }
                s.last_preview = std::move(prev);
                s.last_timestamp_ms = stmt.col_int64(4);
                s.unread_count = stmt.col_int(5);
                out.push_back(std::move(s));
            }
        }
    }

    // 2. Active group conversations
    {
        auto groups = list_user_groups(user_id);
        Statement latest_g;
        if (latest_g.prepare(db_.handle(),
                             "SELECT m.id, su.username, m.body, m.created_at_ms "
                             "FROM messages m "
                             "JOIN users su ON su.id = m.sender_id "
                             "WHERE m.conv_type = 'group' AND m.group_id = ? "
                             "AND EXISTS ("
                             "  SELECT 1 FROM group_membership_periods p "
                             "  WHERE p.group_id = m.group_id AND p.user_id = ? "
                             "    AND m.id > p.start_after_message_id "
                             "    AND (p.end_at_message_id IS NULL OR m.id <= p.end_at_message_id)"
                             ") ORDER BY m.id DESC LIMIT 1;",
                             err)) {
            for (const auto& g : groups) {
                ConversationSummary s;
                s.conv_type = "group";
                s.target = g.name;
                s.role = g.my_role;
                s.unread_count = g.unread_count;
                latest_g.reset();
                latest_g.bind_int64(1, g.id);
                latest_g.bind_int64(2, user_id);
                if (latest_g.step(err) == Statement::StepResult::Row) {
                    s.last_message_id = latest_g.col_int64(0);
                    s.last_sender = latest_g.col_text(1);
                    std::string prev = latest_g.col_text(2);
                    if (prev.size() > 120) {
                        prev.resize(120);
                        while (!prev.empty() &&
                               (static_cast<unsigned char>(prev.back()) & 0xC0u) == 0x80u) {
                            prev.pop_back();
                        }
                        prev += "...";
                    }
                    s.last_preview = std::move(prev);
                    s.last_timestamp_ms = latest_g.col_int64(3);
                }
                out.push_back(std::move(s));
            }
        }
    }

    return out;
}

}  // namespace cx::db
