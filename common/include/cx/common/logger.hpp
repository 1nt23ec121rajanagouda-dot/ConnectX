#pragma once

#include <cstdint>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace cx::common {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

class Logger {
public:
    static Logger& instance();

    void set_level(LogLevel level);
    void set_level_from_string(std::string_view level);
    void set_enabled(bool enabled);

    void log(LogLevel level,
             std::string_view event,
             std::string_view request_id = "",
             double latency_ms = -1.0,
             std::string_view outcome = "",
             const nlohmann::json& fields = nlohmann::json::object());

private:
    Logger() = default;
    std::mutex mu_;
    LogLevel min_level_ = LogLevel::Info;
    bool enabled_ = true;
};

}  // namespace cx::common
