#pragma once
// Scratch instrumentation: opt-in timing and lifecycle trace on stderr,
// enabled with NIX_CI_EVAL_TRACE=1. Not part of the tool's contract.

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

namespace nixcieval {

inline bool traceEnabled() {
    static const bool enabled = [] {
        const char * value = std::getenv("NIX_CI_EVAL_TRACE");
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();
    return enabled;
}

inline std::chrono::steady_clock::time_point & traceEpoch() {
    static std::chrono::steady_clock::time_point epoch =
        std::chrono::steady_clock::now();
    return epoch;
}

inline double traceElapsed() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                         traceEpoch())
        .count();
}

inline void trace(const char * format, ...) {
    if (!traceEnabled()) {
        return;
    }
    char message[1024];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    fprintf(stderr, "[trace %8.3f pid=%d] %s\n", traceElapsed(), (int)getpid(),
            message);
    fflush(stderr);
}

} // namespace nixcieval
