#pragma once

#include "cx/client/client_core.hpp"

#include <QDialog>
#include <memory>
#include <string>

class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;

namespace cx::gui {

class GroupDialog : public QDialog {
    Q_OBJECT
public:
    explicit GroupDialog(std::shared_ptr<cx::client::ClientCore> client,
                         QString active_group,
                         QWidget* parent = nullptr);

private slots:
    void refresh_groups();
    void refresh_members();
    void on_create_group();
    void on_invite_user();
    void on_accept_invite();
    void on_decline_invite();
    void on_remove_member();
    void on_transfer_owner();
    void on_promote_admin();
    void on_demote_member();
    void on_leave_group();
    void on_delete_group();

private:
    void set_status(const QString& text, bool is_error = false);

    std::shared_ptr<cx::client::ClientCore> client_;
    QString active_group_;

    QListWidget* groups_list_ = nullptr;
    QListWidget* invites_list_ = nullptr;
    QListWidget* members_list_ = nullptr;
    QLineEdit* group_name_edit_ = nullptr;
    QLineEdit* target_user_edit_ = nullptr;
    QLabel* status_label_ = nullptr;
};

}  // namespace cx::gui
