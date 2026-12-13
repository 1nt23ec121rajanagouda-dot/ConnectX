#pragma once

#include "cx/client/client_core.hpp"
#include "cx/common/config.hpp"

#include <QMainWindow>
#include <QPlainTextEdit>
#include <cstdint>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <QString>
#include <vector>

class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QPushButton;
class QScrollArea;
class QStackedWidget;
class QVBoxLayout;

namespace cx::gui {

class ComposerEdit : public QPlainTextEdit {
    Q_OBJECT
public:
    explicit ComposerEdit(QWidget* parent = nullptr);

signals:
    void sendRequested();

protected:
    void keyPressEvent(QKeyEvent* event) override;
};

struct UiMessage {
    std::int64_t message_id = 0;
    std::string client_message_id;
    std::string from;
    std::string text;
    std::int64_t timestamp_ms = 0;
    std::string timestamp_utc;
    int delivery_status = 0;  // -1=sending, 0=STORED, 1=DELIVERED, 2=READ
    bool is_mine = false;
    bool is_transient = false;
};

struct ConversationModel {
    std::string conv_type;  // "private" | "group" | "broadcast"
    std::string target;
    int unread_count = 0;
    bool history_loaded = false;
    bool has_more = false;
    std::int64_t next_before_id = 0;
    std::vector<UiMessage> messages;
};

class ChatWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit ChatWindow(cx::common::ClientConfig initial_cfg, QWidget* parent = nullptr);
    ~ChatWindow() override;

signals:
    void connectionStateChangedSig(int state, const QString& detail);
    void authOkSig(const QString& payload_json);
    void chatMessageSig(const QString& payload_json);
    void broadcastMessageSig(const QString& payload_json);
    void presenceEventSig(const QString& payload_json);
    void groupEventSig(const QString& payload_json);
    void receiptUpdateSig(const QString& payload_json);
    void sessionReplacedSig(const QString& reason);
    void asyncErrorSig(const QString& code, const QString& message);

private slots:
    void on_login_clicked();
    void on_register_clicked();
    void on_logout_clicked();
    void on_start_dm_clicked();
    void on_open_groups_clicked();
    void on_conversation_selected(QListWidgetItem* current, QListWidgetItem* previous);
    void on_send_clicked();
    void on_load_older_clicked();

    void handleConnectionState(int state, const QString& detail);
    void handleAuthOk(const QString& payload_json);
    void handleChatMessage(const QString& payload_json);
    void handleBroadcastMessage(const QString& payload_json);
    void handlePresenceEvent(const QString& payload_json);
    void handleGroupEvent(const QString& payload_json);
    void handleReceiptUpdate(const QString& payload_json);
    void handleSessionReplaced(const QString& reason);
    void handleAsyncError(const QString& code, const QString& message);

private:
    void setup_ui();
    void wire_client_callbacks();
    void ensure_client_connected(std::function<void()> on_connected);
    QString conv_key(const std::string& conv_type, const std::string& target) const;
    ConversationModel& get_or_create_conv(const std::string& conv_type, const std::string& target);
    void rebuild_sidebar();
    void render_active_conversation();
    void append_message_bubble(const UiMessage& m);
    void fetch_conversation_history(const std::string& conv_type,
                                    const std::string& target,
                                    std::int64_t before_id);
    void mark_active_read();
    void set_auth_busy(bool busy, const QString& status, bool is_error = false);

    cx::common::ClientConfig config_;
    std::shared_ptr<cx::client::ClientCore> client_;
    std::string my_username_;
    bool authenticated_ = false;
    bool is_connected_ = false;

    std::vector<std::string> online_users_;
    std::map<QString, ConversationModel> conversations_;
    QString active_conv_key_;

    // Root pages
    QStackedWidget* root_stack_ = nullptr;

    // Sign-in page widgets
    QLineEdit* host_edit_ = nullptr;
    QLineEdit* port_edit_ = nullptr;
    QLineEdit* ca_edit_ = nullptr;
    QLineEdit* hostname_edit_ = nullptr;
    QLineEdit* user_edit_ = nullptr;
    QLineEdit* pass_edit_ = nullptr;
    QPushButton* login_btn_ = nullptr;
    QPushButton* register_btn_ = nullptr;
    QLabel* auth_status_label_ = nullptr;

    // Chat workspace widgets
    QLabel* reconnect_banner_ = nullptr;
    QLabel* me_label_ = nullptr;
    QLabel* online_label_ = nullptr;
    QLineEdit* dm_target_edit_ = nullptr;
    QListWidget* conv_list_ = nullptr;

    QStackedWidget* chat_stack_ = nullptr;
    QLabel* chat_header_label_ = nullptr;
    QLabel* chat_sub_label_ = nullptr;
    QPushButton* load_older_btn_ = nullptr;
    QLabel* chat_state_banner_ = nullptr;
    QScrollArea* msg_scroll_ = nullptr;
    QWidget* msg_container_ = nullptr;
    QVBoxLayout* msg_layout_ = nullptr;
    ComposerEdit* composer_ = nullptr;
    QPushButton* send_btn_ = nullptr;
};

}  // namespace cx::gui
