#include "host/log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* The host may use stdio (it is not the core's hot path, and a log sink is
   exactly where a direct write belongs). A fixed buffer keeps a log call
   allocation-free so it works from a crash handler too (M9). */

static LogSink g_sink;

static const char* level_name(LogLevel l) {
    switch (l) {
    case LOG_TRACE: return "trace";
    case LOG_DEBUG: return "debug";
    case LOG_INFO:  return "info";
    case LOG_WARN:  return "warn";
    case LOG_ERROR: return "error";
    }
    return "?";
}

void log_sink_stderr(void* user, LogLevel level, Str channel, Str msg) {
    (void)user;
    fprintf(stderr, "[%s] %.*s: %.*s\n", level_name(level), (int)channel.len, channel.ptr,
            (int)msg.len, msg.ptr);
}

void log_init(LogSink sink) {
    g_sink = sink;
    if (g_sink.fn == NULL) g_sink.fn = log_sink_stderr;
}

void log_set_min(LogLevel level) { g_sink.min = level; }

void log_msg(LogLevel level, const char* channel, const char* fmt, ...) {
    if (g_sink.fn == NULL || level < g_sink.min) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    Str msg;
    msg.ptr = buf;
    msg.len = (usize)n < sizeof buf ? (usize)n : sizeof buf - 1;
    Str ch;
    ch.ptr = channel;
    ch.len = strlen(channel);
    g_sink.fn(g_sink.user, level, ch, msg);
}
