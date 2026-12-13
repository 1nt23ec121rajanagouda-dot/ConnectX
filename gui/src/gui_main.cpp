#include "cx/common/config.hpp"
#include "cx/gui/chat_window.hpp"

#include <QApplication>
#include <csignal>
#include <iostream>
#include <string>

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);
    QApplication app(argc, argv);

    cx::common::ClientConfig cfg;
    QString title = "ConnectX Desktop";

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need_val = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << '\n';
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--config") {
            std::string err;
            cx::common::ClientConfig::load_from_file(need_val("--config"), cfg, err);
        } else if (arg == "--host") {
            cfg.host = need_val("--host");
        } else if (arg == "--port") {
            cfg.port = static_cast<std::uint16_t>(std::stoi(need_val("--port")));
        } else if (arg == "--ca") {
            cfg.ca_cert_file = need_val("--ca");
        } else if (arg == "--hostname") {
            cfg.server_hostname = need_val("--hostname");
        } else if (arg == "--title") {
            title = QString::fromStdString(need_val("--title"));
        }
    }

    cx::gui::ChatWindow win(cfg);
    win.setWindowTitle(title);
    win.show();
    return app.exec();
}
