#include "cx/gui/chat_window.hpp"

#include "cx/common/time_util.hpp"
#include "cx/gui/group_dialog.hpp"

#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMetaObject>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSplitter>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace cx::gui {

ComposerEdit::ComposerEdit(QWidget* parent) : QPlainTextEdit(parent) {
    setMaximumHeight(88);
    setPlaceholderText("Type a message... (Enter to send, Shift+Enter for new line)");
}

void ComposerEdit::keyPressEvent(QKeyEvent* event) {
    if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) &&
        !(event->modifiers() & Qt::ShiftModifier)) {
        event->accept();
        emit sendRequested();
        return;
    }
    QPlainTextEdit::keyPressEvent(event);
}

ChatWindow::ChatWindow(cx::common::ClientConfig initial_cfg, QWidget* parent)
    : QMainWindow(parent), config_(std::move(initial_cfg)) {
    setWindowTitle("ConnectX Desktop");
    resize(980, 660);
    setup_ui();

    connect(this, &ChatWindow::connectionStateChangedSig, this, &ChatWindow::handleConnectionState,
            Qt::QueuedConnection);
    connect(this, &ChatWindow::authOkSig, this, &ChatWindow::handleAuthOk, Qt::QueuedConnection);
    connect(this, &ChatWindow::chatMessageSig, this, &ChatWindow::handleChatMessage,
            Qt::QueuedConnection);
    connect(this, &ChatWindow::broadcastMessageSig, this, &ChatWindow::handleBroadcastMessage,
            Qt::QueuedConnection);
    connect(this, &ChatWindow::presenceEventSig, this, &ChatWindow::handlePresenceEvent,
            Qt::QueuedConnection);
    connect(this, &ChatWindow::groupEventSig, this, &ChatWindow::handleGroupEvent,
            Qt::QueuedConnection);
    connect(this, &ChatWindow::receiptUpdateSig, this, &ChatWindow::handleReceiptUpdate,
            Qt::QueuedConnection);
    connect(this, &ChatWindow::sessionReplacedSig, this, &ChatWindow::handleSessionReplaced,
            Qt::QueuedConnection);
    connect(this, &ChatWindow::asyncErrorSig, this, &ChatWindow::handleAsyncError,
            Qt::QueuedConnection);
}

ChatWindow::~ChatWindow() {
    if (client_) {
        client_->disconnect();
    }
}

void ChatWindow::setup_ui() {
    setStyleSheet(R"(
        QMainWindow { background-color: #0f172a; color: #f8fafc; }
        QLabel { color: #e2e8f0; }
        QLineEdit, QPlainTextEdit, QListWidget {
            background-color: #1e293b; color: #f8fafc;
            border: 1px solid #334155; border-radius: 6px; padding: 6px;
        }
        QPushButton {
            background-color: #2563eb; color: #ffffff;
            border: none; border-radius: 6px; padding: 7px 14px; font-weight: 600;
        }
        QPushButton:hover { background-color: #1d4ed8; }
        QPushButton:disabled { background-color: #334155; color: #94a3b8; }
    )");

    root_stack_ = new QStackedWidget(this);
    setCentralWidget(root_stack_);

    // Page 0: Sign-In Screen
    auto* auth_page = new QWidget();
    auto* auth_outer = new QVBoxLayout(auth_page);
    auth_outer->addStretch();

    auto* card = new QFrame();
    card->setMaximumWidth(420);
    card->setStyleSheet("QFrame { background-color: #1e293b; border-radius: 12px; padding: 18px; }");
    auto* card_layout = new QVBoxLayout(card);

    auto* title = new QLabel("ConnectX");
    title->setStyleSheet("font-size: 24px; font-weight: 700; color: #60a5fa;");
    title->setAlignment(Qt::AlignCenter);
    auto* subtitle = new QLabel("Verified TLS Real-Time Messaging");
    subtitle->setAlignment(Qt::AlignCenter);
    subtitle->setStyleSheet("color: #94a3b8; margin-bottom: 10px;");
    card_layout->addWidget(title);
    card_layout->addWidget(subtitle);

    auto* form = new QFormLayout();
    host_edit_ = new QLineEdit(QString::fromStdString(config_.host));
    port_edit_ = new QLineEdit(QString::number(config_.port));
    ca_edit_ = new QLineEdit(QString::fromStdString(config_.ca_cert_file));
    hostname_edit_ = new QLineEdit(QString::fromStdString(config_.server_hostname));
    user_edit_ = new QLineEdit();
    user_edit_->setPlaceholderText("e.g. Raj");
    pass_edit_ = new QLineEdit();
    pass_edit_->setEchoMode(QLineEdit::Password);
    pass_edit_->setPlaceholderText("Min 4 chars (Argon2id)");

    form->addRow("Server Host", host_edit_);
    form->addRow("Server Port", port_edit_);
    form->addRow("CA Cert", ca_edit_);
    form->addRow("TLS Hostname", hostname_edit_);
    form->addRow("Username", user_edit_);
    form->addRow("Password", pass_edit_);
    card_layout->addLayout(form);

    auto* btn_row = new QHBoxLayout();
    login_btn_ = new QPushButton("Sign In");
    register_btn_ = new QPushButton("Register");
    register_btn_->setStyleSheet("background-color: #0f766e;");
    btn_row->addWidget(login_btn_);
    btn_row->addWidget(register_btn_);
    card_layout->addLayout(btn_row);

    auth_status_label_ = new QLabel();
    auth_status_label_->setTextFormat(Qt::PlainText);
    auth_status_label_->setWordWrap(true);
    card_layout->addWidget(auth_status_label_);

    auto* center_row = new QHBoxLayout();
    center_row->addStretch();
    center_row->addWidget(card);
    center_row->addStretch();
    auth_outer->addLayout(center_row);
    auth_outer->addStretch();
    root_stack_->addWidget(auth_page);

    // Page 1: Main Chat Workspace
    auto* main_page = new QWidget();
    auto* main_vbox = new QVBoxLayout(main_page);
    main_vbox->setContentsMargins(0, 0, 0, 0);

    reconnect_banner_ = new QLabel();
    reconnect_banner_->setTextFormat(Qt::PlainText);
    reconnect_banner_->setAlignment(Qt::AlignCenter);
    reconnect_banner_->setStyleSheet(
        "background-color: #b45309; color: #ffffff; padding: 6px; font-weight: 600;");
    reconnect_banner_->hide();
    main_vbox->addWidget(reconnect_banner_);

    auto* splitter = new QSplitter(Qt::Horizontal);
    main_vbox->addWidget(splitter, 1);

    // Sidebar
    auto* sidebar = new QWidget();
    sidebar->setMinimumWidth(250);
    sidebar->setMaximumWidth(320);
    auto* side_layout = new QVBoxLayout(sidebar);

    auto* me_row = new QHBoxLayout();
    me_label_ = new QLabel("User");
    me_label_->setTextFormat(Qt::PlainText);
    me_label_->setStyleSheet("font-weight: 700; font-size: 15px;");
    auto* logout_btn = new QPushButton("Logout");
    logout_btn->setStyleSheet("background-color: #475569; padding: 4px 10px;");
    me_row->addWidget(me_label_, 1);
    me_row->addWidget(logout_btn);
    side_layout->addLayout(me_row);

    online_label_ = new QLabel("Online: -");
    online_label_->setTextFormat(Qt::PlainText);
    online_label_->setWordWrap(true);
    online_label_->setStyleSheet("color: #34d399; font-size: 12px;");
    side_layout->addWidget(online_label_);

    auto* dm_row = new QHBoxLayout();
    dm_target_edit_ = new QLineEdit();
    dm_target_edit_->setPlaceholderText("Username for DM...");
    auto* dm_btn = new QPushButton("+ DM");
    dm_row->addWidget(dm_target_edit_, 1);
    dm_row->addWidget(dm_btn);
    side_layout->addLayout(dm_row);

    auto* groups_btn = new QPushButton("Manage Groups & Invites");
    groups_btn->setStyleSheet("background-color: #334155;");
    side_layout->addWidget(groups_btn);

    conv_list_ = new QListWidget();
    side_layout->addWidget(conv_list_, 1);
    splitter->addWidget(sidebar);

    // Chat Panel
    chat_stack_ = new QStackedWidget();
    splitter->addWidget(chat_stack_);
    splitter->setStretchFactor(1, 1);

    auto* empty_widget = new QWidget();
    auto* empty_layout = new QVBoxLayout(empty_widget);
    auto* empty_lbl = new QLabel(
        "Select a conversation from the sidebar,\nstart a DM, or open Manage Groups.");
    empty_lbl->setAlignment(Qt::AlignCenter);
    empty_lbl->setStyleSheet("color: #94a3b8; font-size: 15px;");
    empty_layout->addWidget(empty_lbl);
    chat_stack_->addWidget(empty_widget);

    auto* active_widget = new QWidget();
    auto* active_layout = new QVBoxLayout(active_widget);

    auto* hdr_row = new QHBoxLayout();
    auto* hdr_text_col = new QVBoxLayout();
    chat_header_label_ = new QLabel();
    chat_header_label_->setTextFormat(Qt::PlainText);
    chat_header_label_->setStyleSheet("font-size: 16px; font-weight: 700;");
    chat_sub_label_ = new QLabel();
    chat_sub_label_->setTextFormat(Qt::PlainText);
    chat_sub_label_->setStyleSheet("color: #94a3b8; font-size: 12px;");
    hdr_text_col->addWidget(chat_header_label_);
    hdr_text_col->addWidget(chat_sub_label_);
    hdr_row->addLayout(hdr_text_col, 1);

    load_older_btn_ = new QPushButton("Load Older");
    load_older_btn_->setStyleSheet("background-color: #334155;");
    hdr_row->addWidget(load_older_btn_);
    active_layout->addLayout(hdr_row);

    chat_state_banner_ = new QLabel();
    chat_state_banner_->setTextFormat(Qt::PlainText);
    chat_state_banner_->hide();
    active_layout->addWidget(chat_state_banner_);

    msg_scroll_ = new QScrollArea();
    msg_scroll_->setWidgetResizable(true);
    msg_scroll_->setStyleSheet("QScrollArea { border: none; background-color: #0b1220; }");
    msg_container_ = new QWidget();
    msg_layout_ = new QVBoxLayout(msg_container_);
    msg_layout_->addStretch();
    msg_scroll_->setWidget(msg_container_);
    active_layout->addWidget(msg_scroll_, 1);

    auto* comp_row = new QHBoxLayout();
    composer_ = new ComposerEdit();
    send_btn_ = new QPushButton("Send");
    comp_row->addWidget(composer_, 1);
    comp_row->addWidget(send_btn_);
    active_layout->addLayout(comp_row);

    chat_stack_->addWidget(active_widget);
    root_stack_->addWidget(main_page);

    connect(login_btn_, &QPushButton::clicked, this, &ChatWindow::on_login_clicked);
    connect(register_btn_, &QPushButton::clicked, this, &ChatWindow::on_register_clicked);
    connect(pass_edit_, &QLineEdit::returnPressed, this, &ChatWindow::on_login_clicked);
    connect(logout_btn, &QPushButton::clicked, this, &ChatWindow::on_logout_clicked);
    connect(dm_btn, &QPushButton::clicked, this, &ChatWindow::on_start_dm_clicked);
    connect(dm_target_edit_, &QLineEdit::returnPressed, this, &ChatWindow::on_start_dm_clicked);
    connect(groups_btn, &QPushButton::clicked, this, &ChatWindow::on_open_groups_clicked);
    connect(conv_list_, &QListWidget::currentItemChanged, this, &ChatWindow::on_conversation_selected);
    connect(composer_, &ComposerEdit::sendRequested, this, &ChatWindow::on_send_clicked);
    connect(send_btn_, &QPushButton::clicked, this, &ChatWindow::on_send_clicked);
    connect(load_older_btn_, &QPushButton::clicked, this, &ChatWindow::on_load_older_clicked);
}

void ChatWindow::wire_client_callbacks() {
    cx::client::ClientCallbacks cbs;
    cbs.on_connection_state = [this](cx::client::ConnectionState st, const std::string& detail) {
        emit connectionStateChangedSig(static_cast<int>(st), QString::fromStdString(detail));
    };
    cbs.on_auth_ok = [this](const nlohmann::json& j) {
        emit authOkSig(QString::fromStdString(j.dump()));
    };
    cbs.on_chat_message = [this](const nlohmann::json& j) {
        emit chatMessageSig(QString::fromStdString(j.dump()));
    };
    cbs.on_broadcast = [this](const nlohmann::json& j) {
        emit broadcastMessageSig(QString::fromStdString(j.dump()));
    };
    cbs.on_presence = [this](const nlohmann::json& j) {
        emit presenceEventSig(QString::fromStdString(j.dump()));
    };
    cbs.on_group_event = [this](const nlohmann::json& j) {
        emit groupEventSig(QString::fromStdString(j.dump()));
    };
    cbs.on_receipt_update = [this](const nlohmann::json& j) {
        emit receiptUpdateSig(QString::fromStdString(j.dump()));
    };
    cbs.on_session_replaced = [this](const std::string& reason) {
        emit sessionReplacedSig(QString::fromStdString(reason));
    };
    cbs.on_async_error = [this](const std::string& c, const std::string& m) {
        emit asyncErrorSig(QString::fromStdString(c), QString::fromStdString(m));
    };
    client_->set_callbacks(std::move(cbs));
}

void ChatWindow::set_auth_busy(bool busy, const QString& status, bool is_error) {
    login_btn_->setEnabled(!busy);
    register_btn_->setEnabled(!busy);
    auth_status_label_->setText(status);
    auth_status_label_->setStyleSheet(is_error ? "color: #f87171;" : "color: #93c5fd;");
}

void ChatWindow::ensure_client_connected(std::function<void()> on_connected) {
    config_.host = host_edit_->text().trimmed().toStdString();
    config_.port = static_cast<std::uint16_t>(port_edit_->text().toUInt());
    config_.ca_cert_file = ca_edit_->text().trimmed().toStdString();
    config_.server_hostname = hostname_edit_->text().trimmed().toStdString();

    if (client_) {
        client_->disconnect();
    }
    client_ = std::make_shared<cx::client::ClientCore>(config_);
    wire_client_callbacks();

    set_auth_busy(true, "Establishing verified TLS connection...");
    client_->connect([this, on_connected = std::move(on_connected)](bool ok, const std::string& err) {
        QMetaObject::invokeMethod(
            this,
            [this, ok, err, on_connected]() {
                if (!ok) {
                    set_auth_busy(false, "TLS connection failed: " + QString::fromStdString(err), true);
                    return;
                }
                is_connected_ = true;
                on_connected();
            },
            Qt::QueuedConnection);
    });
}

void ChatWindow::on_login_clicked() {
    const std::string u = user_edit_->text().trimmed().toStdString();
    const std::string p = pass_edit_->text().toStdString();
    if (u.empty() || p.empty()) {
        set_auth_busy(false, "Enter username and password", true);
        return;
    }
    ensure_client_connected([this, u, p]() {
        set_auth_busy(true, "Authenticating...");
        client_->login(u, p, [this](const cx::client::RpcResponse& r) {
            QMetaObject::invokeMethod(
                this,
                [this, r]() {
                    if (!r.ok) {
                        set_auth_busy(false, QString::fromStdString(r.message), true);
                    }
                },
                Qt::QueuedConnection);
        });
    });
}

void ChatWindow::on_register_clicked() {
    const std::string u = user_edit_->text().trimmed().toStdString();
    const std::string p = pass_edit_->text().toStdString();
    if (u.empty() || p.empty()) {
        set_auth_busy(false, "Enter username and password to register", true);
        return;
    }
    ensure_client_connected([this, u, p]() {
        set_auth_busy(true, "Hashing password (Argon2id) & registering...");
        client_->register_user(u, p, [this](const cx::client::RpcResponse& r) {
            QMetaObject::invokeMethod(
                this,
                [this, r]() {
                    if (r.ok) {
                        set_auth_busy(false, "Registered! Click Sign In to continue.");
                    } else {
                        set_auth_busy(false, QString::fromStdString(r.message), true);
                    }
                },
                Qt::QueuedConnection);
        });
    });
}

void ChatWindow::on_logout_clicked() {
    if (client_) {
        client_->logout();
        client_->disconnect();
    }
    authenticated_ = false;
    is_connected_ = false;
    my_username_.clear();
    conversations_.clear();
    active_conv_key_.clear();
    root_stack_->setCurrentIndex(0);
    set_auth_busy(false, "Signed out.");
}

QString ChatWindow::conv_key(const std::string& conv_type, const std::string& target) const {
    return QString::fromStdString(conv_type + ":" + target);
}

ConversationModel& ChatWindow::get_or_create_conv(const std::string& conv_type,
                                                  const std::string& target) {
    const QString k = conv_key(conv_type, target);
    auto it = conversations_.find(k);
    if (it == conversations_.end()) {
        ConversationModel m;
        m.conv_type = conv_type;
        m.target = target;
        it = conversations_.emplace(k, std::move(m)).first;
    }
    return it->second;
}

void ChatWindow::handleConnectionState(int state, const QString& detail) {
    const auto st = static_cast<cx::client::ConnectionState>(state);
    is_connected_ = (st == cx::client::ConnectionState::Connected);
    if (authenticated_) {
        if (st == cx::client::ConnectionState::Connected) {
            reconnect_banner_->hide();
            composer_->setEnabled(true);
            send_btn_->setEnabled(true);
        } else {
            reconnect_banner_->setText("Offline / " + detail);
            reconnect_banner_->show();
            composer_->setEnabled(false);
            send_btn_->setEnabled(false);
        }
    }
}

void ChatWindow::handleAuthOk(const QString& payload_json) {
    const auto auth = nlohmann::json::parse(payload_json.toStdString(), nullptr, false);
    if (auth.is_discarded()) return;

    authenticated_ = true;
    is_connected_ = true;
    my_username_ = auth.value("username", "");
    set_auth_busy(false, "");
    me_label_->setText(QString::fromStdString(my_username_));
    reconnect_banner_->hide();
    composer_->setEnabled(true);
    send_btn_->setEnabled(true);
    root_stack_->setCurrentIndex(1);

    online_users_.clear();
    if (auth.contains("online_users") && auth["online_users"].is_array()) {
        for (const auto& u : auth["online_users"]) {
            online_users_.push_back(u.get<std::string>());
        }
    }
    QStringList ulist;
    for (const auto& u : online_users_) ulist << QString::fromStdString(u);
    online_label_->setText("Online: " + (ulist.isEmpty() ? "-" : ulist.join(", ")));

    // Always expose transient broadcast channel
    get_or_create_conv("broadcast", "All Online Users");

    if (auth.contains("conversations") && auth["conversations"].is_array()) {
        for (const auto& c : auth["conversations"]) {
            auto& model = get_or_create_conv(c.value("conversation_type", "private"),
                                             c.value("target", ""));
            model.unread_count = c.value("unread_count", 0);
        }
    }
    if (auth.contains("groups") && auth["groups"].is_array()) {
        for (const auto& g : auth["groups"]) {
            auto& model = get_or_create_conv("group", g.value("name", ""));
            model.unread_count = g.value("unread_count", 0);
        }
    }

    rebuild_sidebar();
    if (!active_conv_key_.isEmpty() && conversations_.count(active_conv_key_)) {
        auto& active = conversations_.at(active_conv_key_);
        if (active.conv_type != "broadcast") {
            fetch_conversation_history(active.conv_type, active.target, 0);
        }
    }
}

void ChatWindow::rebuild_sidebar() {
    const QString prev = active_conv_key_;
    conv_list_->blockSignals(true);
    conv_list_->clear();

    for (const auto& [k, c] : conversations_) {
        QString label;
        if (c.conv_type == "broadcast") {
            label = "# Broadcast (transient)";
        } else if (c.conv_type == "group") {
            label = QString("# %1").arg(QString::fromStdString(c.target));
        } else {
            label = QString("@ %1").arg(QString::fromStdString(c.target));
        }
        if (c.unread_count > 0) {
            label += QString("  [%1]").arg(c.unread_count);
        }
        auto* item = new QListWidgetItem(label);
        item->setData(Qt::UserRole, k);
        conv_list_->addItem(item);
        if (k == prev) {
            conv_list_->setCurrentItem(item);
        }
    }
    conv_list_->blockSignals(false);
}

void ChatWindow::on_start_dm_clicked() {
    const std::string target = dm_target_edit_->text().trimmed().toStdString();
    if (target.empty()) return;
    dm_target_edit_->clear();
    get_or_create_conv("private", target);
    const QString key = conv_key("private", target);
    active_conv_key_ = key;
    rebuild_sidebar();
    for (int i = 0; i < conv_list_->count(); ++i) {
        if (conv_list_->item(i)->data(Qt::UserRole).toString() == key) {
            conv_list_->setCurrentRow(i);
            break;
        }
    }
}

void ChatWindow::on_open_groups_clicked() {
    std::string active_g;
    if (!active_conv_key_.isEmpty() && conversations_.count(active_conv_key_)) {
        const auto& c = conversations_.at(active_conv_key_);
        if (c.conv_type == "group") active_g = c.target;
    }
    GroupDialog dlg(client_, QString::fromStdString(active_g), this);
    dlg.exec();

    // Refresh conversation sidebar after dialog closes
    client_->send_request({{"type", "SYNC_STATE"}}, [this](const cx::client::RpcResponse& r) {
        if (!r.ok) return;
        QMetaObject::invokeMethod(
            this,
            [this, r]() {
                if (r.payload.contains("groups") && r.payload["groups"].is_array()) {
                    for (const auto& g : r.payload["groups"]) {
                        auto& m = get_or_create_conv("group", g.value("name", ""));
                        m.unread_count = g.value("unread_count", 0);
                    }
                    rebuild_sidebar();
                }
            },
            Qt::QueuedConnection);
    });
}

void ChatWindow::on_conversation_selected(QListWidgetItem* current, QListWidgetItem*) {
    if (!current) {
        chat_stack_->setCurrentIndex(0);
        return;
    }
    active_conv_key_ = current->data(Qt::UserRole).toString();
    if (!conversations_.count(active_conv_key_)) return;

    chat_stack_->setCurrentIndex(1);
    auto& c = conversations_.at(active_conv_key_);
    render_active_conversation();

    if (c.conv_type != "broadcast") {
        if (!c.history_loaded) {
            fetch_conversation_history(c.conv_type, c.target, 0);
        }
        if (c.unread_count > 0) {
            mark_active_read();
        }
    }
}

void ChatWindow::fetch_conversation_history(const std::string& conv_type,
                                            const std::string& target,
                                            std::int64_t before_id) {
    chat_state_banner_->setText("Loading message history...");
    chat_state_banner_->setStyleSheet("color: #93c5fd; padding: 4px;");
    chat_state_banner_->show();

    const QString key = conv_key(conv_type, target);
    client_->fetch_history(conv_type, target, before_id, 50,
                           [this, key, before_id](const cx::client::RpcResponse& r) {
                               QMetaObject::invokeMethod(
                                   this,
                                   [this, key, before_id, r]() {
                                       if (!r.ok) {
                                           chat_state_banner_->setText(
                                               "History load failed: " +
                                               QString::fromStdString(r.message));
                                           chat_state_banner_->setStyleSheet(
                                               "color: #f87171; padding: 4px;");
                                           chat_state_banner_->show();
                                           return;
                                       }
                                       chat_state_banner_->hide();
                                       if (!conversations_.count(key)) return;
                                       auto& model = conversations_.at(key);
                                       model.history_loaded = true;
                                       model.has_more = r.payload.value("has_more", false);
                                       model.next_before_id =
                                           r.payload.value("next_before_id", std::int64_t{0});

                                       std::vector<UiMessage> loaded;
                                       for (const auto& item : r.payload["messages"]) {
                                           UiMessage m;
                                           m.message_id = item.value("message_id", std::int64_t{0});
                                           m.client_message_id =
                                               item.value("client_message_id", "");
                                           m.from = item.value("from", "");
                                           m.text = item.value("text", "");
                                           m.timestamp_ms =
                                               item.value("timestamp_ms", std::int64_t{0});
                                           m.timestamp_utc = item.value("timestamp_utc", "");
                                           m.delivery_status = item.value("delivery_status", 0);
                                           m.is_mine = (m.from == my_username_);
                                           loaded.push_back(std::move(m));
                                       }

                                       if (before_id == 0) {
                                           // Merge with any messages received live since connect
                                           for (const auto& existing : model.messages) {
                                               bool dup = false;
                                               for (const auto& l : loaded) {
                                                   if (l.message_id == existing.message_id &&
                                                       l.message_id > 0) {
                                                       dup = true;
                                                       break;
                                                   }
                                               }
                                               if (!dup) loaded.push_back(existing);
                                           }
                                           model.messages = std::move(loaded);
                                       } else {
                                           loaded.insert(loaded.end(),
                                                         model.messages.begin(),
                                                         model.messages.end());
                                           model.messages = std::move(loaded);
                                       }

                                       if (key == active_conv_key_) {
                                           render_active_conversation();
                                           mark_active_read();
                                       }
                                   },
                                   Qt::QueuedConnection);
                           });
}

void ChatWindow::mark_active_read() {
    if (active_conv_key_.isEmpty() || !conversations_.count(active_conv_key_)) return;
    auto& c = conversations_.at(active_conv_key_);
    if (c.conv_type == "broadcast") return;

    std::int64_t max_id = 0;
    for (const auto& m : c.messages) {
        if (m.message_id > max_id) max_id = m.message_id;
    }
    c.unread_count = 0;
    rebuild_sidebar();
    client_->mark_read(c.conv_type, c.target, max_id);
}

void ChatWindow::render_active_conversation() {
    if (active_conv_key_.isEmpty() || !conversations_.count(active_conv_key_)) {
        chat_stack_->setCurrentIndex(0);
        return;
    }
    const auto& c = conversations_.at(active_conv_key_);
    if (c.conv_type == "broadcast") {
        chat_header_label_->setText("# Broadcast Channel");
        chat_sub_label_->setText("Transient messages sent to currently connected users only");
        load_older_btn_->hide();
    } else if (c.conv_type == "group") {
        chat_header_label_->setText(QString("# %1").arg(QString::fromStdString(c.target)));
        chat_sub_label_->setText("Durable group chat (membership-period gated)");
        load_older_btn_->setVisible(c.has_more);
    } else {
        chat_header_label_->setText(QString("@ %1").arg(QString::fromStdString(c.target)));
        chat_sub_label_->setText("Durable private chat");
        load_older_btn_->setVisible(c.has_more);
    }

    // Clear old bubble widgets
    while (QLayoutItem* item = msg_layout_->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }
    msg_layout_->addStretch();

    for (const auto& m : c.messages) {
        append_message_bubble(m);
    }

    QTimer::singleShot(0, this, [this]() {
        msg_scroll_->verticalScrollBar()->setValue(msg_scroll_->verticalScrollBar()->maximum());
    });
}

void ChatWindow::append_message_bubble(const UiMessage& m) {
    auto* row = new QHBoxLayout();
    auto* bubble = new QFrame();
    bubble->setMaximumWidth(520);
    if (m.is_mine) {
        bubble->setStyleSheet(
            "QFrame { background-color: #1d4ed8; border-radius: 10px; padding: 8px; }");
    } else {
        bubble->setStyleSheet(
            "QFrame { background-color: #1e293b; border-radius: 10px; padding: 8px; }");
    }

    auto* b_layout = new QVBoxLayout(bubble);
    b_layout->setSpacing(3);

    if (!m.is_mine) {
        auto* sender_lbl = new QLabel(QString::fromStdString(m.from));
        sender_lbl->setTextFormat(Qt::PlainText);
        sender_lbl->setStyleSheet("color: #60a5fa; font-weight: 700; font-size: 12px;");
        b_layout->addWidget(sender_lbl);
    }

    // Plain-text rendering prevents HTML/rich-text injection from incoming message bodies.
    auto* body_lbl = new QLabel(QString::fromStdString(m.text));
    body_lbl->setTextFormat(Qt::PlainText);
    body_lbl->setWordWrap(true);
    body_lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
    body_lbl->setStyleSheet("color: #f8fafc; font-size: 13px;");
    b_layout->addWidget(body_lbl);

    QString meta = QString::fromStdString(m.timestamp_utc.empty() ? "pending" : m.timestamp_utc);
    if (m.is_transient) {
        meta += " | transient";
    } else if (m.is_mine) {
        if (m.delivery_status < 0) meta += " | ◷";
        else if (m.delivery_status == 0) meta += " | ✓ Stored";
        else if (m.delivery_status == 1) meta += " | ✓✓ Delivered";
        else meta += " | ✓✓ Read";
    }
    auto* meta_lbl = new QLabel(meta);
    meta_lbl->setTextFormat(Qt::PlainText);
    meta_lbl->setStyleSheet("color: #cbd5e1; font-size: 10px;");
    b_layout->addWidget(meta_lbl);

    if (m.is_mine) {
        row->addStretch();
        row->addWidget(bubble);
    } else {
        row->addWidget(bubble);
        row->addStretch();
    }

    auto* wrapper = new QWidget();
    wrapper->setLayout(row);
    msg_layout_->addWidget(wrapper);
}

void ChatWindow::on_load_older_clicked() {
    if (active_conv_key_.isEmpty() || !conversations_.count(active_conv_key_)) return;
    const auto& c = conversations_.at(active_conv_key_);
    if (c.has_more && c.next_before_id > 0) {
        fetch_conversation_history(c.conv_type, c.target, c.next_before_id);
    }
}

void ChatWindow::on_send_clicked() {
    if (!is_connected_ || active_conv_key_.isEmpty() || !conversations_.count(active_conv_key_)) {
        return;
    }
    const QString text = composer_->toPlainText().trimmed();
    if (text.isEmpty()) return;
    composer_->clear();

    auto& c = conversations_.at(active_conv_key_);
    const std::string body = text.toStdString();

    if (c.conv_type == "broadcast") {
        client_->send_broadcast(body, [this](const cx::client::RpcResponse& r) {
            if (!r.ok) {
                emit asyncErrorSig(QString::fromStdString(r.code),
                                   QString::fromStdString(r.message));
            }
        });
        return;
    }

    const std::string cid = client_->next_client_message_id();
    UiMessage optimistic;
    optimistic.client_message_id = cid;
    optimistic.from = my_username_;
    optimistic.text = body;
    optimistic.timestamp_ms = cx::common::now_utc_ms();
    optimistic.timestamp_utc = cx::common::format_utc_iso8601(optimistic.timestamp_ms);
    optimistic.delivery_status = -1;
    optimistic.is_mine = true;
    c.messages.push_back(optimistic);
    render_active_conversation();

    const QString key = active_conv_key_;
    auto on_ack = [this, key, cid](const cx::client::RpcResponse& r) {
        QMetaObject::invokeMethod(
            this,
            [this, key, cid, r]() {
                if (!conversations_.count(key)) return;
                auto& conv = conversations_.at(key);
                if (!r.ok) {
                    chat_state_banner_->setText("Send failed: " + QString::fromStdString(r.message));
                    chat_state_banner_->setStyleSheet("color: #f87171; padding: 4px;");
                    chat_state_banner_->show();
                    return;
                }
                for (auto& m : conv.messages) {
                    if (m.client_message_id == cid) {
                        m.message_id = r.payload.value("message_id", std::int64_t{0});
                        m.timestamp_utc = r.payload.value("timestamp_utc", m.timestamp_utc);
                        if (m.delivery_status < 0) m.delivery_status = 0;
                        break;
                    }
                }
                if (key == active_conv_key_) {
                    render_active_conversation();
                }
            },
            Qt::QueuedConnection);
    };

    if (c.conv_type == "private") {
        client_->send_private(c.target, body, cid, std::move(on_ack));
    } else {
        client_->send_group(c.target, body, cid, std::move(on_ack));
    }
}

void ChatWindow::handleChatMessage(const QString& payload_json) {
    const auto msg = nlohmann::json::parse(payload_json.toStdString(), nullptr, false);
    if (msg.is_discarded()) return;

    const std::string type = msg.value("type", "");
    const std::string ctype = (type == "PRIVATE_MESSAGE") ? "private" : "group";
    const std::string target = (ctype == "private")
                                   ? ((msg.value("from", "") == my_username_) ? msg.value("to", "")
                                                                            : msg.value("from", ""))
                                   : msg.value("group", "");

    auto& conv = get_or_create_conv(ctype, target);
    const std::int64_t mid = msg.value("message_id", std::int64_t{0});
    for (const auto& existing : conv.messages) {
        if (existing.message_id == mid && mid > 0) return;
    }

    UiMessage um;
    um.message_id = mid;
    um.client_message_id = msg.value("client_message_id", "");
    um.from = msg.value("from", "");
    um.text = msg.value("text", "");
    um.timestamp_ms = msg.value("timestamp_ms", std::int64_t{0});
    um.timestamp_utc = msg.value("timestamp_utc", "");
    um.delivery_status = msg.value("delivery_status", 1);
    um.is_mine = (um.from == my_username_);
    conv.messages.push_back(std::move(um));

    const QString key = conv_key(ctype, target);
    if (key == active_conv_key_ && root_stack_->currentIndex() == 1) {
        render_active_conversation();
        mark_active_read();
    } else {
        conv.unread_count += 1;
        rebuild_sidebar();
    }
}

void ChatWindow::handleBroadcastMessage(const QString& payload_json) {
    const auto msg = nlohmann::json::parse(payload_json.toStdString(), nullptr, false);
    if (msg.is_discarded()) return;

    auto& conv = get_or_create_conv("broadcast", "All Online Users");
    UiMessage um;
    um.from = msg.value("from", "");
    um.text = msg.value("text", "");
    um.timestamp_ms = msg.value("timestamp_ms", std::int64_t{0});
    um.timestamp_utc = msg.value("timestamp_utc", "");
    um.is_mine = (um.from == my_username_);
    um.is_transient = true;
    conv.messages.push_back(std::move(um));

    const QString key = conv_key("broadcast", "All Online Users");
    if (key == active_conv_key_) {
        render_active_conversation();
    } else {
        conv.unread_count += 1;
        rebuild_sidebar();
    }
}

void ChatWindow::handlePresenceEvent(const QString& payload_json) {
    const auto ev = nlohmann::json::parse(payload_json.toStdString(), nullptr, false);
    if (ev.is_discarded()) return;
    if (ev.contains("online_users") && ev["online_users"].is_array()) {
        online_users_.clear();
        for (const auto& u : ev["online_users"]) {
            online_users_.push_back(u.get<std::string>());
        }
    } else {
        const std::string uname = ev.value("username", "");
        const std::string kind = ev.value("event", "");
        if (!uname.empty()) {
            online_users_.erase(std::remove(online_users_.begin(), online_users_.end(), uname),
                                online_users_.end());
            if (kind == "online") {
                online_users_.push_back(uname);
            }
        }
    }
    QStringList ulist;
    for (const auto& u : online_users_) {
        ulist << QString::fromStdString(u);
    }
    online_label_->setText("Online: " + (ulist.isEmpty() ? "-" : ulist.join(", ")));
}

void ChatWindow::handleGroupEvent(const QString& payload_json) {
    const auto ev = nlohmann::json::parse(payload_json.toStdString(), nullptr, false);
    if (ev.is_discarded()) return;
    const std::string action = ev.value("event", "");
    const std::string grp = ev.value("group", "");
    if (action == "removed" && ev.value("target", "") == my_username_) {
        conversations_.erase(conv_key("group", grp));
        if (active_conv_key_ == conv_key("group", grp)) {
            active_conv_key_.clear();
            chat_stack_->setCurrentIndex(0);
        }
        rebuild_sidebar();
    } else if (action == "deleted") {
        conversations_.erase(conv_key("group", grp));
        if (active_conv_key_ == conv_key("group", grp)) {
            active_conv_key_.clear();
            chat_stack_->setCurrentIndex(0);
        }
        rebuild_sidebar();
    } else if (action == "invited") {
        chat_state_banner_->setText(
            QString("Invited to group '%1' by %2 — open Manage Groups to accept.")
                .arg(QString::fromStdString(grp))
                .arg(QString::fromStdString(ev.value("actor", ""))));
        chat_state_banner_->setStyleSheet("color: #34d399; padding: 4px;");
        chat_state_banner_->show();
    }
}

void ChatWindow::handleReceiptUpdate(const QString& payload_json) {
    const auto r = nlohmann::json::parse(payload_json.toStdString(), nullptr, false);
    if (r.is_discarded()) return;
    const std::int64_t mid = r.value("message_id", std::int64_t{0});
    const std::string ctype = r.value("conversation_type", "");
    const std::string target = r.value("target", "");
    const std::string st = r.value("status", "");
    const int new_val = (st == "READ") ? 2 : 1;

    const QString key = conv_key(ctype, target);
    if (!conversations_.count(key)) return;
    auto& conv = conversations_.at(key);
    for (auto& m : conv.messages) {
        if (m.message_id == mid && m.delivery_status < new_val) {
            m.delivery_status = new_val;
        }
    }
    if (key == active_conv_key_) {
        render_active_conversation();
    }
}

void ChatWindow::handleSessionReplaced(const QString& reason) {
    authenticated_ = false;
    is_connected_ = false;
    root_stack_->setCurrentIndex(0);
    set_auth_busy(false, "Disconnected: " + reason, true);
}

void ChatWindow::handleAsyncError(const QString& code, const QString& message) {
    chat_state_banner_->setText(code + ": " + message);
    chat_state_banner_->setStyleSheet("color: #f87171; padding: 4px;");
    chat_state_banner_->show();
}

}  // namespace cx::gui
