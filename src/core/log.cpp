#include "proscenia/core/log.hpp"

#include <cstdio>
#include <mutex>

namespace proscenia {

namespace {
std::mutex g_log_mutex;
LogSink g_log_sink;

const char* level_tag(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info: return "INFO";
        case LogLevel::Warning: return "WARN";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO";
}
} // namespace

void set_log_sink(LogSink sink) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    g_log_sink = std::move(sink);
}

void log_message(LogLevel level, std::string_view message) {
    LogSink sink;
    {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        sink = g_log_sink;
    }
    if (sink) {
        sink(level, message);
        return;
    }
    std::fprintf(stderr, "[proscenia][%s] %.*s\n", level_tag(level), static_cast<int>(message.size()),
                 message.data());
}

} // namespace proscenia
