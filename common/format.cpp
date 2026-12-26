#include <cstdio>

#include <fmt/format.h>

#ifdef _WIN32
#include <io.h>
#endif

#include "common/format.h"

namespace ag {

void detail::vprint(FILE *file, fmt::string_view fmt, fmt::format_args args, bool newline) {
    fmt::memory_buffer buffer;
    fmt::vformat_to(fmt::appender(buffer), fmt, args);
    if (newline) {
        buffer.push_back('\n');
    }
#ifdef _WIN32
    // fmt writes to a Windows console with `WriteConsoleW()`, so that UTF-8 text shows correctly. Keep this behavior.
    if (_isatty(_fileno(file))) {
        fmt::print(file, "{}", fmt::string_view{buffer.data(), buffer.size()});
        return;
    }
#endif
    // Ignore the result: there is nowhere to report the error to.
    (void) std::fwrite(buffer.data(), 1, buffer.size(), file);
}

} // namespace ag
