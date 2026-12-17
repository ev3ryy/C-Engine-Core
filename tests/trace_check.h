#ifndef TESTS_TRACE_CHECK_H
#define TESTS_TRACE_CHECK_H

#include <string.h>

#include "base/types.h"

/* A minimal JSON reader for the profiler's Chrome Trace output (ROADMAP M3:
   "parse our own output with a minimal in-tree validator, no external
   dependency"). Outside the core budget. It validates the syntax strictly —
   object/array structure, string escapes, numbers — and collects the events
   of the top-level "traceEvents" array. It understands nothing of Chrome
   Trace beyond what the exporter emits, which is the point: the test asserts
   exactly on our own format. */

typedef struct TraceEvent {
    char name[64];
    char ph;      /* 'X' complete, 'B' begin, 'E' end, 'M' metadata */
    b32  has_ts;
    u64  ts;
    b32  has_dur;
    u64  dur;
    b32  has_tid;
    u64  tid;
    b32  has_arg;
    u64  arg;
} TraceEvent;

#define TRACE_EVENTS_MAX 16384

typedef struct TraceList {
    TraceEvent  ev[TRACE_EVENTS_MAX];
    u32         count;
    b32         ok;
    const char* err;
} TraceList;

/* ---- lexer ---- */

typedef struct TraceParser {
    const char* p;
    const char* end;
    TraceList*  out;
} TraceParser;

static inline void trace_fail(TraceParser* t, const char* msg) {
    if (t->out->ok) {
        t->out->ok = 0;
        t->out->err = msg;
    }
}

static inline void trace_ws(TraceParser* t) {
    while (t->p < t->end && (*t->p == ' ' || *t->p == '\t' || *t->p == '\n' || *t->p == '\r')) {
        ++t->p;
    }
}

static inline b32 trace_eat(TraceParser* t, char c) {
    trace_ws(t);
    if (t->p < t->end && *t->p == c) {
        ++t->p;
        return 1;
    }
    return 0;
}

/* Reads a JSON string into buf (truncating past cap-1), handling the escapes
   the exporter writes and rejecting any it does not know. */
static inline b32 trace_string(TraceParser* t, char* buf, usize cap) {
    trace_ws(t);
    if (t->p >= t->end || *t->p != '"') return 0;
    ++t->p;
    usize n = 0;
    while (t->p < t->end) {
        const unsigned char c = (unsigned char)*t->p++;
        if (c == '"') {
            buf[n < cap ? n : cap - 1] = '\0';
            return 1;
        }
        if (c < 0x20) return 0; /* raw control byte: invalid JSON */
        if (c == '\\') {
            if (t->p >= t->end) return 0;
            const char e = *t->p++;
            char d = 0;
            switch (e) {
            case '"': d = '"'; break;
            case '\\': d = '\\'; break;
            case '/': d = '/'; break;
            case 'b': d = '\b'; break;
            case 'f': d = '\f'; break;
            case 'n': d = '\n'; break;
            case 'r': d = '\r'; break;
            case 't': d = '\t'; break;
            case 'u': {
                u32 cp = 0;
                for (int i = 0; i < 4; ++i) {
                    if (t->p >= t->end) return 0;
                    const char h = *t->p++;
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (u32)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (u32)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (u32)(h - 'A' + 10);
                    else return 0;
                }
                /* The exporter only escapes control bytes below 0x20, which
                   are one byte in UTF-8. */
                if (cp > 0x7F) return 0;
                d = (char)cp;
                break;
            }
            default: return 0;
            }
            if (n < cap) buf[n] = d;
            ++n;
            continue;
        }
        if (n < cap) buf[n] = (char)c;
        ++n;
    }
    return 0;
}

static inline b32 trace_number(TraceParser* t, u64* out) {
    trace_ws(t);
    if (t->p >= t->end || *t->p < '0' || *t->p > '9') return 0;
    u64 v = 0;
    while (t->p < t->end && *t->p >= '0' && *t->p <= '9') {
        v = v * 10 + (u64)(*t->p - '0');
        ++t->p;
    }
    /* The exporter writes integers only; a fraction or exponent is a bug. */
    if (t->p < t->end && (*t->p == '.' || *t->p == 'e' || *t->p == 'E')) return 0;
    *out = v;
    return 1;
}

static inline b32 trace_skip_value(TraceParser* t, int depth);

static inline b32 trace_object(TraceParser* t, int depth, TraceEvent* ev);

/* Parses one value; when ev is non-null the object is an event to fill. */
static inline b32 trace_value(TraceParser* t, int depth, TraceEvent* ev) {
    trace_ws(t);
    if (t->p >= t->end) return 0;
    const char c = *t->p;
    if (c == '{') return trace_object(t, depth + 1, ev);
    if (c == '[') {
        ++t->p;
        trace_ws(t);
        if (trace_eat(t, ']')) return 1;
        for (;;) {
            if (!trace_skip_value(t, depth + 1)) return 0;
            if (trace_eat(t, ',')) continue;
            return trace_eat(t, ']');
        }
    }
    if (c == '"') {
        char tmp[8];
        return trace_string(t, tmp, sizeof tmp);
    }
    if (c == 't') {
        if (t->end - t->p >= 4 && t->p[1] == 'r' && t->p[2] == 'u' && t->p[3] == 'e') {
            t->p += 4;
            return 1;
        }
        return 0;
    }
    if (c == 'f') {
        if (t->end - t->p >= 5 && memcmp(t->p + 1, "alse", 4) == 0) {
            t->p += 5;
            return 1;
        }
        return 0;
    }
    if (c == 'n') {
        if (t->end - t->p >= 4 && memcmp(t->p + 1, "ull", 3) == 0) {
            t->p += 4;
            return 1;
        }
        return 0;
    }
    u64 dummy;
    return trace_number(t, &dummy);
}

static inline b32 trace_skip_value(TraceParser* t, int depth) {
    return depth > 64 ? 0 : trace_value(t, depth, NULL);
}

/* ---- events ---- */

static inline void trace_fill_event(TraceParser* t, TraceEvent* ev, const char* key) {
    if (key[0] == 'n' && key[1] == 'a' && key[2] == 'm' && key[3] == 'e' && key[4] == '\0') {
        if (!trace_string(t, ev->name, sizeof ev->name)) trace_fail(t, "bad name");
    } else if (key[0] == 'p' && key[1] == 'h' && key[2] == '\0') {
        char ph[4] = { 0 };
        if (!trace_string(t, ph, sizeof ph) || ph[1] != '\0') trace_fail(t, "bad ph");
        ev->ph = ph[0];
    } else if (key[0] == 't' && key[1] == 's' && key[2] == '\0') {
        ev->has_ts = trace_number(t, &ev->ts);
        if (!ev->has_ts) trace_fail(t, "bad ts");
    } else if (key[0] == 'd' && key[1] == 'u' && key[2] == 'r' && key[3] == '\0') {
        ev->has_dur = trace_number(t, &ev->dur);
        if (!ev->has_dur) trace_fail(t, "bad dur");
    } else if (key[0] == 't' && key[1] == 'i' && key[2] == 'd' && key[3] == '\0') {
        ev->has_tid = trace_number(t, &ev->tid);
        if (!ev->has_tid) trace_fail(t, "bad tid");
    } else if (key[0] == 'a' && key[1] == 'r' && key[2] == 'g' && key[3] == 's' && key[4] == '\0') {
        /* args: at least {"arg": number}; other keys are skipped. */
        if (!trace_eat(t, '{')) trace_fail(t, "bad args");
        for (;;) {
            char k[32] = { 0 };
            if (!trace_string(t, k, sizeof k) || !trace_eat(t, ':')) {
                trace_fail(t, "bad args key");
                break;
            }
            if (k[0] == 'a' && k[1] == 'r' && k[2] == 'g' && k[3] == '\0') {
                ev->has_arg = trace_number(t, &ev->arg);
                if (!ev->has_arg) trace_fail(t, "bad arg");
            } else if (!trace_skip_value(t, 1)) {
                trace_fail(t, "bad args value");
            }
            if (trace_eat(t, ',')) continue;
            if (!trace_eat(t, '}')) trace_fail(t, "unterminated args");
            break;
        }
    } else if (!trace_skip_value(t, 1)) {
        trace_fail(t, "bad value");
    }
}

static inline b32 trace_object(TraceParser* t, int depth, TraceEvent* ev) {
    if (depth > 64) return 0;
    if (!trace_eat(t, '{')) return 0;
    trace_ws(t);
    if (trace_eat(t, '}')) return 1;
    for (;;) {
        char key[64];
        if (!trace_string(t, key, sizeof key) || !trace_eat(t, ':')) return 0;
        if (ev != NULL) trace_fill_event(t, ev, key);
        else if (!trace_skip_value(t, depth)) return 0;
        if (trace_eat(t, ',')) continue;
        return trace_eat(t, '}');
    }
}

static inline void trace_parse(Str json, TraceList* out) {
    TraceParser t;
    out->count = 0;
    out->ok = 1;
    out->err = NULL;
    t.p = json.ptr;
    t.end = json.ptr + json.len;
    t.out = out;

    if (!trace_eat(&t, '{')) {
        trace_fail(&t, "not an object");
        return;
    }
    for (;;) {
        char key[64];
        if (!trace_string(&t, key, sizeof key) || !trace_eat(&t, ':')) {
            out->ok = 0;
            out->err = "bad top-level member";
            return;
        }
        const b32 events = key[0] == 't' && key[1] == 'r' && key[2] == 'a' && key[3] == 'c' &&
                           key[4] == 'e' && key[5] == 'E' && key[6] == 'v' && key[7] == 'e' &&
                           key[8] == 'n' && key[9] == 't' && key[10] == 's' && key[11] == '\0';
        if (events) {
            if (!trace_eat(&t, '[')) {
                trace_fail(&t, "traceEvents is not an array");
                return;
            }
            trace_ws(&t);
            if (!trace_eat(&t, ']')) {
                for (;;) {
                    TraceEvent* ev = out->count < TRACE_EVENTS_MAX ? &out->ev[out->count] : NULL;
                    if (ev != NULL) {
                        memset(ev, 0, sizeof *ev);
                        ev->ph = '\0';
                    }
                    if (!trace_object(&t, 1, ev)) {
                        trace_fail(&t, "bad event");
                        return;
                    }
                    if (ev != NULL) ++out->count;
                    if (trace_eat(&t, ',')) continue;
                    if (!trace_eat(&t, ']')) trace_fail(&t, "unterminated traceEvents");
                    break;
                }
            }
        } else if (!trace_skip_value(&t, 1)) {
            trace_fail(&t, "bad top-level value");
            return;
        }
        if (trace_eat(&t, ',')) continue;
        if (!trace_eat(&t, '}')) trace_fail(&t, "unterminated top level");
        break;
    }
    trace_ws(&t);
    if (out->ok && t.p != t.end) {
        out->ok = 0;
        out->err = "trailing bytes";
    }
}

/* ---- queries ---- */

static inline u32 trace_count_ph(const TraceList* l, char ph) {
    u32 n = 0;
    for (u32 i = 0; i < l->count; ++i) {
        if (l->ev[i].ph == ph) ++n;
    }
    return n;
}

/* X events named `name`. */
static inline u32 trace_count_named(const TraceList* l, const char* name) {
    u32 n = 0;
    for (u32 i = 0; i < l->count; ++i) {
        if (l->ev[i].ph == 'X' && strcmp(l->ev[i].name, name) == 0) ++n;
    }
    return n;
}

#endif
