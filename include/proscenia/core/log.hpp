#pragma once

#include <cstdint>
#include <functional>
#include <string_view>

namespace proscenia {

enum class LogLevel : int32_t {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warning = 3,
    Error = 4,
};

using LogSink = std::function<void(LogLevel, std::string_view)>;

void set_log_sink(LogSink sink);
void log_message(LogLevel level, std::string_view message);

} // namespace proscenia
