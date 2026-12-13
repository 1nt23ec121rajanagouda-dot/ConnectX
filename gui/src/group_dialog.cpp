#include "cx/gui/group_dialog.hpp"

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMetaObject>
#include <QPushButton>
#include <QVBoxLayout>

namespace cx::gui {

GroupDialog::GroupDialog(std::shared_ptr<cx::client::ClientCore> client,
                         QString active_group,
                         QWidget* parent)
    : QDialog(parent), client_(std::move(client)), active_group_(std::move(active_group)) {
    setWindowTitle("ConnectX Groups & Permissions");
    resize(660, 460);

    auto* root = new QVBoxLayout(this);

    auto* lists_row = new QHBoxLayout();
    auto* left_col = new QVBoxLayout();
    left_col->addWidget(new QLabel("Your Groups"));
    groups_list_ = new QListWidget();
    left_col->addWidget(groups_list_);

    left_col->addWidget(new QLabel("Pending Invitations"));
    invites_list_ = new QListWidget();
    invites_list_->setMaximumHeight(110);
    left_col->addWidget(invites_list_);

    auto* inv_btns = new QHBoxLayout();
    auto* accept_btn = new QPushButton("Accept Invite");
    auto* decline_btn = new QPushButton("Decline Invite");
    inv_btns->addWidget(accept_btn);
    inv_btns->addWidget(decline_btn);
    left_col->addLayout(inv_btns);
    lists_row->addLayout(left_col, 1);

    auto* right_col = new QVBoxLayout();
    right_col->addWidget(new QLabel("Active Group Members"));
    members_list_ = new QListWidget();
    right_col->addWidget(members_list_);
    lists_row->addLayout(right_col, 1);
    root->addLayout(lists_row);

    auto* form_row = new QHBoxLayout();
    group_name_edit_ = new QLineEdit(active_group_);
    group_name_edit_->setPlaceholderText("Group name (e.g. team)");
    target_user_edit_ = new QLineEdit();
    target_user_edit_->setPlaceholderText("Username (e.g. Rahul)");
    form_row->addWidget(group_name_edit_);
    form_row->addWidget(target_user_edit_);
    root->addLayout(form_row);

    auto* btn_row1 = new QHBoxLayout();
    auto* create_btn = new QPushButton("Create Group");
    auto* invite_btn = new QPushButton("Invite User");
    auto* promote_btn = new QPushButton("Promote Admin");
    auto* demote_btn = new QPushButton("Demote Member");
    btn_row1->addWidget(create_btn);
    btn_row1->addWidget(invite_btn);
    btn_row1->addWidget(promote_btn);
    btn_row1->addWidget(demote_btn);
    root->addLayout(btn_row1);

    auto* btn_row2 = new QHBoxLayout();
    auto* remove_btn = new QPushButton("Remove Member");
    auto* transfer_btn = new QPushButton("Transfer Ownership");
    auto* leave_btn = new QPushButton("Leave Group");
    auto* delete_btn = new QPushButton("Delete Group");
    auto* refresh_btn = new QPushButton("Refresh");
    btn_row2->addWidget(remove_btn);
    btn_row2->addWidget(transfer_btn);
    btn_row2->addWidget(leave_btn);
    btn_row2->addWidget(delete_btn);
    btn_row2->addWidget(refresh_btn);
    root->addLayout(btn_row2);

    status_label_ = new QLabel();
    status_label_->setTextFormat(Qt::PlainText);
    root->addWidget(status_label_);

    connect(groups_list_, &QListWidget::currentTextChanged, this, [this](const QString& txt) {
        const int idx = txt.indexOf(" (");
        const QString gname = (idx > 0) ? txt.left(idx) : txt;
        if (!gname.isEmpty()) {
            group_name_edit_->setText(gname);
            refresh_members();
        }
    });
    connect(refresh_btn, &QPushButton::clicked, this, &GroupDialog::refresh_groups);
    connect(create_btn, &QPushButton::clicked, this, &GroupDialog::on_create_group);
    connect(invite_btn, &QPushButton::clicked, this, &GroupDialog::on_invite_user);
    connect(accept_btn, &QPushButton::clicked, this, &GroupDialog::on_accept_invite);
    connect(decline_btn, &QPushButton::clicked, this, &GroupDialog::on_decline_invite);
    connect(remove_btn, &QPushButton::clicked, this, &GroupDialog::on_remove_member);
    connect(transfer_btn, &QPushButton::clicked, this, &GroupDialog::on_transfer_owner);
    connect(promote_btn, &QPushButton::clicked, this, &GroupDialog::on_promote_admin);
    connect(demote_btn, &QPushButton::clicked, this, &GroupDialog::on_demote_member);
    connect(leave_btn, &QPushButton::clicked, this, &GroupDialog::on_leave_group);
    connect(delete_btn, &QPushButton::clicked, this, &GroupDialog::on_delete_group);

    refresh_groups();
}

void GroupDialog::set_status(const QString& text, bool is_error) {
    status_label_->setText(text);
    status_label_->setStyleSheet(is_error ? "color: #dc2626;" : "color: #16a34a;");
}

void GroupDialog::refresh_groups() {
    client_->send_request({{"type", "GROUP_LIST"}}, [this](const cx::client::RpcResponse& r) {
        QMetaObject::invokeMethod(
            this,
            [this, r]() {
                if (!r.ok) {
                    set_status(QString::fromStdString(r.message), true);
                    return;
                }
                groups_list_->clear();
                for (const auto& g : r.payload["groups"]) {
                    const QString line = QString("%1 (%2, %3 members)")
                                             .arg(QString::fromStdString(g.value("name", "")))
                                             .arg(QString::fromStdString(g.value("role", "")))
                                             .arg(g.value("member_count", 0));
                    groups_list_->addItem(line);
                }
                invites_list_->clear();
                for (const auto& inv : r.payload["pending_invites"]) {
                    const QString line = QString("%1 (from %2)")
                                             .arg(QString::fromStdString(inv.value("group", "")))
                                             .arg(QString::fromStdString(inv.value("invited_by", "")));
                    invites_list_->addItem(line);
                }
                if (!group_name_edit_->text().trimmed().isEmpty()) {
                    refresh_members();
                }
            },
            Qt::QueuedConnection);
    });
}

void GroupDialog::refresh_members() {
    const std::string g = group_name_edit_->text().trimmed().toStdString();
    if (g.empty()) return;
    client_->send_request({{"type", "GROUP_MEMBERS"}, {"group", g}},
                          [this](const cx::client::RpcResponse& r) {
                              QMetaObject::invokeMethod(
                                  this,
                                  [this, r]() {
                                      members_list_->clear();
                                      if (!r.ok) return;
                                      for (const auto& m : r.payload["members"]) {
                                          members_list_->addItem(
                                              QString("%1 [%2]")
                                                  .arg(QString::fromStdString(
                                                      m.value("username", "")))
                                                  .arg(QString::fromStdString(
                                                      m.value("role", ""))));
                                      }
                                  },
                                  Qt::QueuedConnection);
                          });
}

void GroupDialog::on_create_group() {
    const std::string g = group_name_edit_->text().trimmed().toStdString();
    client_->send_request({{"type", "GROUP_CREATE"}, {"group", g}},
                          [this](const cx::client::RpcResponse& r) {
                              QMetaObject::invokeMethod(
                                  this,
                                  [this, r]() {
                                      set_status(r.ok ? "Group created" : QString::fromStdString(r.message),
                                                 !r.ok);
                                      refresh_groups();
                                  },
                                  Qt::QueuedConnection);
                          });
}

void GroupDialog::on_invite_user() {
    const std::string g = group_name_edit_->text().trimmed().toStdString();
    const std::string u = target_user_edit_->text().trimmed().toStdString();
    client_->send_request({{"type", "GROUP_INVITE"}, {"group", g}, {"username", u}},
                          [this](const cx::client::RpcResponse& r) {
                              QMetaObject::invokeMethod(
                                  this,
                                  [this, r]() {
                                      set_status(r.ok ? "Invitation sent" : QString::fromStdString(r.message),
                                                 !r.ok);
                                  },
                                  Qt::QueuedConnection);
                          });
}

void GroupDialog::on_accept_invite() {
    QString g = group_name_edit_->text().trimmed();
    if (auto* item = invites_list_->currentItem()) {
        const QString txt = item->text();
        const int idx = txt.indexOf(" (");
        g = (idx > 0) ? txt.left(idx) : txt;
        group_name_edit_->setText(g);
    }
    client_->send_request({{"type", "GROUP_ACCEPT"}, {"group", g.toStdString()}},
                          [this](const cx::client::RpcResponse& r) {
                              QMetaObject::invokeMethod(
                                  this,
                                  [this, r]() {
                                      set_status(r.ok ? "Joined group" : QString::fromStdString(r.message),
                                                 !r.ok);
                                      refresh_groups();
                                  },
                                  Qt::QueuedConnection);
                          });
}

void GroupDialog::on_decline_invite() {
    QString g = group_name_edit_->text().trimmed();
    if (auto* item = invites_list_->currentItem()) {
        const QString txt = item->text();
        const int idx = txt.indexOf(" (");
        g = (idx > 0) ? txt.left(idx) : txt;
    }
    client_->send_request({{"type", "GROUP_DECLINE"}, {"group", g.toStdString()}},
                          [this](const cx::client::RpcResponse& r) {
                              QMetaObject::invokeMethod(
                                  this,
                                  [this, r]() {
                                      set_status(r.ok ? "Declined invite" : QString::fromStdString(r.message),
                                                 !r.ok);
                                      refresh_groups();
                                  },
                                  Qt::QueuedConnection);
                          });
}

void GroupDialog::on_remove_member() {
    const std::string g = group_name_edit_->text().trimmed().toStdString();
    const std::string u = target_user_edit_->text().trimmed().toStdString();
    client_->send_request({{"type", "GROUP_REMOVE"}, {"group", g}, {"username", u}},
                          [this](const cx::client::RpcResponse& r) {
                              QMetaObject::invokeMethod(
                                  this,
                                  [this, r]() {
                                      set_status(r.ok ? "Member removed" : QString::fromStdString(r.message),
                                                 !r.ok);
                                      refresh_groups();
                                  },
                                  Qt::QueuedConnection);
                          });
}

void GroupDialog::on_transfer_owner() {
    const std::string g = group_name_edit_->text().trimmed().toStdString();
    const std::string u = target_user_edit_->text().trimmed().toStdString();
    client_->send_request({{"type", "GROUP_TRANSFER_OWNER"}, {"group", g}, {"username", u}},
                          [this](const cx::client::RpcResponse& r) {
                              QMetaObject::invokeMethod(
                                  this,
                                  [this, r]() {
                                      set_status(r.ok ? "Ownership transferred"
                                                      : QString::fromStdString(r.message),
                                                 !r.ok);
                                      refresh_groups();
                                  },
                                  Qt::QueuedConnection);
                          });
}

void GroupDialog::on_promote_admin() {
    const std::string g = group_name_edit_->text().trimmed().toStdString();
    const std::string u = target_user_edit_->text().trimmed().toStdString();
    client_->send_request(
        {{"type", "GROUP_SET_ROLE"}, {"group", g}, {"username", u}, {"role", "admin"}},
        [this](const cx::client::RpcResponse& r) {
            QMetaObject::invokeMethod(
                this,
                [this, r]() {
                    set_status(r.ok ? "Promoted to admin" : QString::fromStdString(r.message), !r.ok);
                    refresh_groups();
                },
                Qt::QueuedConnection);
        });
}

void GroupDialog::on_demote_member() {
    const std::string g = group_name_edit_->text().trimmed().toStdString();
    const std::string u = target_user_edit_->text().trimmed().toStdString();
    client_->send_request(
        {{"type", "GROUP_SET_ROLE"}, {"group", g}, {"username", u}, {"role", "member"}},
        [this](const cx::client::RpcResponse& r) {
            QMetaObject::invokeMethod(
                this,
                [this, r]() {
                    set_status(r.ok ? "Demoted to member" : QString::fromStdString(r.message), !r.ok);
                    refresh_groups();
                },
                Qt::QueuedConnection);
        });
}

void GroupDialog::on_leave_group() {
    const std::string g = group_name_edit_->text().trimmed().toStdString();
    client_->send_request({{"type", "GROUP_LEAVE"}, {"group", g}},
                          [this](const cx::client::RpcResponse& r) {
                              QMetaObject::invokeMethod(
                                  this,
                                  [this, r]() {
                                      set_status(r.ok ? "Left group" : QString::fromStdString(r.message),
                                                 !r.ok);
                                      refresh_groups();
                                  },
                                  Qt::QueuedConnection);
                          });
}

void GroupDialog::on_delete_group() {
    const std::string g = group_name_edit_->text().trimmed().toStdString();
    client_->send_request({{"type", "GROUP_DELETE"}, {"group", g}},
                          [this](const cx::client::RpcResponse& r) {
                              QMetaObject::invokeMethod(
                                  this,
                                  [this, r]() {
                                      set_status(r.ok ? "Group deleted" : QString::fromStdString(r.message),
                                                 !r.ok);
                                      refresh_groups();
                                  },
                                  Qt::QueuedConnection);
                          });
}

}  // namespace cx::gui
