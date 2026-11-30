#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "trace.h"

#ifdef PDFCLI_TRACE

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TRACE_BUF_SIZE (256u * 1024u)

static char s_buf[TRACE_BUF_SIZE];
static size_t s_buf_used = 0;
static int s_fd = -1;
static bool s_enabled = false;
static bool s_atexit_registered = false;
static struct timespec s_t0 = {0, 0};

static void trace_write_fd(const char *data, size_t len) {
    size_t off = 0;
    while (off < len && s_fd >= 0) {
        ssize_t n = write(s_fd, data + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static void trace_flush(void) {
    if (s_fd >= 0 && s_buf_used > 0) {
        trace_write_fd(s_buf, s_buf_used);
        s_buf_used = 0;
    }
}

static void trace_append_line(const char *line, size_t len) {
    if (len == 0) {
        return;
    }
    if (s_buf_used + len > sizeof(s_buf)) {
        trace_flush();
    }
    if (len <= sizeof(s_buf)) {
        memcpy(s_buf + s_buf_used, line, len);
        s_buf_used += len;
    } else {
        trace_write_fd(line, len);
    }
}

void trace_init(void) {
    if (s_enabled) {
        return;
    }
    const char *path = getenv("PDFCLI_TRACE_FILE");
    if (!path || path[0] == '\0') {
        s_enabled = false;
        return;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        s_enabled = false;
        return;
    }
    s_fd = fd;
    s_buf_used = 0;
    clock_gettime(CLOCK_MONOTONIC, &s_t0);
    s_enabled = true;
    if (!s_atexit_registered) {
        if (atexit(trace_shutdown) == 0) {
            s_atexit_registered = true;
        }
    }
}

void trace_shutdown(void) {
    if (!s_enabled && s_fd < 0) {
        return;
    }
    trace_flush();
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_buf_used = 0;
    s_enabled = false;
}

uint64_t trace_now_us(void) {
    if (!s_enabled) {
        return 0;
    }
    struct timespec now = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    int64_t sec = (int64_t)now.tv_sec - (int64_t)s_t0.tv_sec;
    int64_t nsec = (int64_t)now.tv_nsec - (int64_t)s_t0.tv_nsec;
    if (nsec < 0) {
        sec -= 1;
        nsec += 1000000000LL;
    }
    if (sec < 0) {
        return 0;
    }
    return (uint64_t)sec * 1000000ULL + (uint64_t)(nsec / 1000LL);
}

size_t trace_json_escape(const char *src, char *dst, size_t dst_size) {
    if (!dst || dst_size == 0) {
        return 0;
    }
    if (!src) {
        dst[0] = '\0';
        return 0;
    }
    static const char hex[] = "0123456789abcdef";
    size_t out = 0;
    for (size_t i = 0; src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        const char *esc = nullptr;
        char ubuf[7];
        size_t need = 1;

        switch (c) {
            case '"':  esc = "\\\""; need = 2; break;
            case '\\': esc = "\\\\"; need = 2; break;
            case '\n': esc = "\\n";  need = 2; break;
            case '\r': esc = "\\r";  need = 2; break;
            case '\t': esc = "\\t";  need = 2; break;
            default:
                if (c < 0x20) {
                    ubuf[0] = '\\';
                    ubuf[1] = 'u';
                    ubuf[2] = '0';
                    ubuf[3] = '0';
                    ubuf[4] = hex[(c >> 4) & 0x0f];
                    ubuf[5] = hex[c & 0x0f];
                    ubuf[6] = '\0';
                    esc = ubuf;
                    need = 6;
                }
                break;
        }

        if (out + need >= dst_size) {
            break;
        }
        if (esc) {
            memcpy(dst + out, esc, need);
            out += need;
        } else {
            dst[out++] = (char)c;
        }
    }
    dst[out] = '\0';
    return out;
}

TRACE_PRINTF_ATTR(7, 0)
static void trace_emit_record(char ph, const char *cat, const char *name,
                              uint64_t ts_us, bool has_dur, uint64_t dur_us,
                              const char *args_json_fmt, va_list ap) {
    if (!s_enabled) {
        return;
    }

    char cat_esc[128];
    char name_esc[256];
    trace_json_escape(cat ? cat : "unknown", cat_esc, sizeof(cat_esc));
    trace_json_escape(name ? name : "unknown", name_esc, sizeof(name_esc));

    char args_buf[2048];
    bool has_args = false;
    if (args_json_fmt && args_json_fmt[0] != '\0') {
        int an = vsnprintf(args_buf, sizeof(args_buf), args_json_fmt, ap);
        if (an >= 0 && (size_t)an < sizeof(args_buf)) {
            has_args = (an > 0);
        }
    }

    char line[4096];
    int ln = 0;
    if (has_dur && has_args) {
        ln = snprintf(line, sizeof(line),
                      "{\"ph\":\"%c\",\"cat\":\"%s\",\"name\":\"%s\",\"ts_us\":%" PRIu64 ",\"dur_us\":%" PRIu64 ",\"args\":{%s}}\n",
                      ph, cat_esc, name_esc, ts_us, dur_us, args_buf);
    } else if (has_dur) {
        ln = snprintf(line, sizeof(line),
                      "{\"ph\":\"%c\",\"cat\":\"%s\",\"name\":\"%s\",\"ts_us\":%" PRIu64 ",\"dur_us\":%" PRIu64 "}\n",
                      ph, cat_esc, name_esc, ts_us, dur_us);
    } else if (has_args) {
        ln = snprintf(line, sizeof(line),
                      "{\"ph\":\"%c\",\"cat\":\"%s\",\"name\":\"%s\",\"ts_us\":%" PRIu64 ",\"args\":{%s}}\n",
                      ph, cat_esc, name_esc, ts_us, args_buf);
    } else {
        ln = snprintf(line, sizeof(line),
                      "{\"ph\":\"%c\",\"cat\":\"%s\",\"name\":\"%s\",\"ts_us\":%" PRIu64 "}\n",
                      ph, cat_esc, name_esc, ts_us);
    }

    if (ln > 0 && (size_t)ln < sizeof(line)) {
        trace_append_line(line, (size_t)ln);
    }
}

void trace_write_span(const char *cat, const char *name, uint64_t ts_us, uint64_t dur_us,
                      const char *args_json_fmt, ...) {
    if (!s_enabled) {
        return;
    }
    va_list ap;
    va_start(ap, args_json_fmt);
    trace_emit_record('X', cat, name, ts_us, true, dur_us, args_json_fmt, ap);
    va_end(ap);
}

void trace_write_event(const char *cat, const char *name, const char *args_json_fmt, ...) {
    if (!s_enabled) {
        return;
    }
    uint64_t ts_us = trace_now_us();
    va_list ap;
    va_start(ap, args_json_fmt);
    trace_emit_record('i', cat, name, ts_us, false, 0, args_json_fmt, ap);
    va_end(ap);
}

void trace_mem_snapshot(const char *label) {
    if (!s_enabled) {
        return;
    }
    char label_esc[256];
    trace_json_escape(label ? label : "snapshot", label_esc, sizeof(label_esc));
    struct mallinfo2 mi = mallinfo2();
    trace_write_event("mem", "mem.snapshot",
                      "\"label\":\"%s\",\"arena\":%zu,\"ordblks\":%zu,\"hblks\":%zu,\"hblkhd\":%zu,\"uordblks\":%zu,\"fordblks\":%zu,\"keepcost\":%zu",
                      label_esc, mi.arena, mi.ordblks, mi.hblks, mi.hblkhd,
                      mi.uordblks, mi.fordblks, mi.keepcost);
}

#else

typedef int trace_unused_dummy_t;

#endif
