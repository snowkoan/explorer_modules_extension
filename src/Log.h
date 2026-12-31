#pragma once

#include <windows.h>

namespace Log {
enum class Level {
    Critical,
    Error,
    Warn,
    Info,
    Trace
};

// Messages above this level are discarded. Their arguments are still evaluated, so guard expensive ones with
// `if constexpr (Log::IsEnabled(level))`.
constexpr Level kMaxLogLevel = Level::Info;

constexpr bool IsEnabled(Level level) {
    return level <= kMaxLogLevel;
}

namespace details {
void Write(Level level, const wchar_t* format, ...);
} // namespace details

// printf-style message to the debugger output, prefixed with [ExplorerModules].
template <typename... Args>
void Write(Level level, const wchar_t* format, Args... args) {
    if (IsEnabled(level)) {
        details::Write(level, format, args...);
    }
}
} // namespace Log
