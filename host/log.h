#ifndef HOST_LOG_H
#define HOST_LOG_H

#include "base/types.h"

/* The log sink (CLAUDE.md section 5: no printf on hot paths). Levels are
   compile-time gated in release; everything below the level is dropped before
   the message is formatted. Plugin log channels are interned in the host at
   registration (M8); until then a channel is just a short constant string. */

typedef enum LogLevel {
    LOG_TRACE = 0,
    LOG_DEBUG,
    LOG_INFO,
    LOG_WARN,
    LOG_ERROR,
} LogLevel;

typedef void (*LogSinkFn)(void* user, LogLevel level, Str channel, Str msg);

typedef struct LogSink {
    LogSinkFn fn;
    void* user;
    LogLevel min;
} LogSink;

void log_init(LogSink sink);
void log_set_min(LogLevel level);

/* Formats through a fixed stack buffer: a log call never allocates, so it is
   safe from any thread and from the crash/hot-reload paths. */
void log_msg(LogLevel level, const char* channel, const char* fmt, ...);

/* Writes a line to stderr, prefixed with the level name; the default sink. */
void log_sink_stderr(void* user, LogLevel level, Str channel, Str msg);

#endif
