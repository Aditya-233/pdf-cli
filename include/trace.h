#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef PDFCLI_TRACE

#if defined(__GNUC__) || defined(__clang__)
#define TRACE_PRINTF_ATTR(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#define TRACE_PRINTF_ATTR(fmt_idx, arg_idx)
#endif

/** Initialize tracing from PDFCLI_TRACE_FILE if set; silently no-ops otherwise. */
void trace_init(void);

/** Flush buffered trace records and close the trace file. */
void trace_shutdown(void);

/** Return monotonic microseconds elapsed since trace_init(), or 0 if disabled. */
uint64_t trace_now_us(void);

/** Emit a complete duration span ("ph":"X") with optional printf-formatted JSON args body. */
TRACE_PRINTF_ATTR(5, 6)
void trace_write_span(const char *cat, const char *name, uint64_t ts_us, uint64_t dur_us, const char *args_json_fmt, ...);

/** Emit an instant event ("ph":"i") with optional printf-formatted JSON args body. */
TRACE_PRINTF_ATTR(3, 4)
void trace_write_event(const char *cat, const char *name, const char *args_json_fmt, ...);

/** Sample glibc mallinfo2() counters and emit a "mem.snapshot" event. */
void trace_mem_snapshot(const char *label);

/** JSON-escape src into dst (NUL-terminated), returning bytes written excluding NUL. */
size_t trace_json_escape(const char *src, char *dst, size_t dst_size);

#define TRACE__CAT_IMPL(a, b) a##b
#define TRACE__CAT(a, b) TRACE__CAT_IMPL(a, b)
#define TRACE__SECOND(a, b, ...) b
#define TRACE__IS_NONEMPTY(...) TRACE__SECOND(__VA_OPT__(0, 1,) 0, 0)
#define TRACE__ARGS_OR_NULL_0(...) nullptr
#define TRACE__ARGS_OR_NULL_1(...) __VA_ARGS__
#define TRACE__ARGS_OR_NULL(...) \
    TRACE__CAT(TRACE__ARGS_OR_NULL_, TRACE__IS_NONEMPTY(__VA_ARGS__))(__VA_ARGS__)

#define TRACE_INIT() trace_init()
#define TRACE_SHUTDOWN() trace_shutdown()
#define TRACE_SPAN_BEGIN(var) uint64_t var = trace_now_us()
#define TRACE_SPAN_END(var, cat, name, ...) \
    do { \
        uint64_t trace_end_us_ = trace_now_us(); \
        uint64_t trace_dur_us_ = (trace_end_us_ >= (var)) ? (trace_end_us_ - (var)) : 0; \
        trace_write_span((cat), (name), (var), trace_dur_us_, TRACE__ARGS_OR_NULL(__VA_ARGS__)); \
    } while (0)
#define TRACE_EVENT(cat, name, ...) \
    trace_write_event((cat), (name), TRACE__ARGS_OR_NULL(__VA_ARGS__))
#define TRACE_MEM_SNAPSHOT(label) trace_mem_snapshot((label))

#else

#define TRACE_INIT() ((void)0)
#define TRACE_SHUTDOWN() ((void)0)
#define TRACE_SPAN_BEGIN(var) ((void)0)
#define TRACE_SPAN_END(var, cat, name, ...) ((void)0)
#define TRACE_EVENT(cat, name, ...) ((void)0)
#define TRACE_MEM_SNAPSHOT(label) ((void)0)

#endif
