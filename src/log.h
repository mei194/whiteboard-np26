// Debug logging, enabled with the environment variable WB_DEBUG=1.
#pragma once

#include <cstdio>
#include <cstdlib>

namespace wb {
inline bool debugEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("WB_DEBUG");
        return v && *v && *v != '0';
    }();
    return on;
}
}  // namespace wb

#define WBLOG(...)                                   \
    do {                                             \
        if (wb::debugEnabled()) {                    \
            std::fprintf(stderr, "[wb] " __VA_ARGS__); \
            std::fputc('\n', stderr);                \
        }                                            \
    } while (0)
