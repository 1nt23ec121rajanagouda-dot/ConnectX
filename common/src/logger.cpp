#include "cx/common/logger.hpp"

#include "cx/common/time_util.hpp"

#include <iostream>

namespace cx::common {

namespace {
const char* level_to_str(LogLevel lvl) {
    switch (lvl) {
        case LogLevel::Debug:
            return "debug";
        case LogLevel::Info:
            return "info";
        case LogLevel::Warn:
            return "warn";
        case LogLevel::Error:
            return "error";
    }
    return "info";
}
}  // namespace

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

void Logger::set_level(LogLevel level) {
    std::lock_guard<std::mutex> lock(mu_);
    min_level_ = level;
}

void Logger::set_level_from_string(std::string_view level) {
    if (level == "debug") {
        set_level(LogLevel::Debug);
    } else if (level == "warn") {
        set_level(LogLevel::Warn);
    } else if (level == "error") {
        set_level(LogLevel::Error);
    } else {
        set_level(LogLevel::Info);
    }
}

void Logger::set_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mu_);
    enabled_ = enabled;
}

void Logger::log(LogLevel level,
                 std::string_view event,
                 std::string_view request_id,
                 double latency_ms,
                 std::string_view outcome,
                 const nlohmann::json& fields) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!enabled_ || static_cast<int>(level) < static_cast<int>(min_level_)) {
        return;
    }

    nlohmann::json record{
        {"ts", format_utc_iso8601(now_utc_ms())},
        {"level", level_to_str(level)},
        {"event", event},
    };
    if (!request_id.empty()) {
        record["request_id"] = request_id;
    }
    if (latency_ms >= 0.0) {
        record["latency_ms"] = latency_ms;
    }
    if (!outcome.empty()) {
        record["outcome"] = outcome;
    }
    if (fields.is_object()) {
        for (const auto& [k, v] : fields.items()) {
            record[k] = v;
        }
    }

    std::clog << record.dump() << '\n';
}

}  // namespace cx::common
