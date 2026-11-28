#pragma once
// Optional application sink; pure C++ users retain stderr diagnostics without Qt.
#include <atomic>
#include <cstdio>

namespace subtitle::diagnostic {
using Sink = void (*)(const char *);
inline std::atomic<Sink> sink{nullptr};
inline void log(const char *line) noexcept
{
    try {
        if (const auto output = sink.load(std::memory_order_acquire)) output(line);
        else std::fprintf(stderr, "%s\n", line);
    } catch (...) {} // Diagnostics must not change the write result.
}
} // namespace subtitle::diagnostic
