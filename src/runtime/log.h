#pragma once

#include <cstdarg>

// printf-style format checking. MinGW's plain `printf` format is Microsoft's old one, without %zu or %lld; the
// formatting itself is C99 (the UCRT's, or MinGW's own), so check against that.
#if defined(__MINGW32__) && !defined(__clang__)
#define DT_PRINTF_FORMAT(fmt, args) __attribute__((format(gnu_printf, fmt, args)))
#else
#define DT_PRINTF_FORMAT(fmt, args) __attribute__((format(printf, fmt, args)))
#endif

namespace dtlog
{
// Messages go to the log file if one was opened with --log, otherwise to stderr.
void Open(const char* path);
void Write(const char* fmt, ...) DT_PRINTF_FORMAT(1, 2);
void WriteV(const char* fmt, va_list args);
// Also write every Important message to `path` (the session log; flushed per message, so it survives a crash).
void Mirror(const char* path);
// Always goes to stderr as well as the log file (and the mirror).
void Important(const char* fmt, ...) DT_PRINTF_FORMAT(1, 2);
void Flush();
} // namespace dtlog
