#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include "trace.h"

#define TEST_CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAILED: %s (at %s:%d)\n", (msg), __FILE__, __LINE__); \
        exit(1); \
    } \
} while (0)

#ifdef PDFCLI_TRACE

static void test_json_escape(void) {
    char buf[128];

    // Standard escapes: quote, backslash, newline, CR, tab, and control chars < 0x20
    const char *input = "a\"b\\c\nd\re\tf\x01g\x1fh";
    size_t len = trace_json_escape(input, buf, sizeof(buf));
    const char *expected = "a\\\"b\\\\c\\nd\\re\\tf\\u0001g\\u001fh";
    TEST_CHECK(strcmp(buf, expected) == 0, "trace_json_escape should escape quotes, backslashes, whitespace, and control chars");
    TEST_CHECK(len == strlen(expected), "trace_json_escape should return written byte count");

    // Truncation should never split a multi-byte escape sequence
    char small[6];
    size_t slen = trace_json_escape("ab\"cd", small, sizeof(small));
    TEST_CHECK(strcmp(small, "ab\\\"c") == 0, "small buffer should fit complete escape");
    TEST_CHECK(slen == 5, "small buffer length should be 5");

    char tiny[4];
    size_t tlen = trace_json_escape("ab\"cd", tiny, sizeof(tiny));
    TEST_CHECK(strcmp(tiny, "ab") == 0, "tiny buffer should not write partial escape");
    TEST_CHECK(tlen == 2, "tiny buffer length should be 2");

    // Null/zero edge cases
    TEST_CHECK(trace_json_escape("abc", nullptr, 10) == 0, "nullptr dst should return 0");
    TEST_CHECK(trace_json_escape("abc", buf, 0) == 0, "zero dst_size should return 0");
    buf[0] = 'X';
    TEST_CHECK(trace_json_escape(nullptr, buf, sizeof(buf)) == 0, "nullptr src should return 0");
    TEST_CHECK(buf[0] == '\0', "nullptr src should NUL-terminate dst");
}

static void test_unset_trace_file(void) {
    unsetenv("PDFCLI_TRACE_FILE");
    trace_init();
    TRACE_SPAN_BEGIN(t0);
    TRACE_EVENT("test", "unset_event", "\"ok\":%d", 1);
    TRACE_MEM_SNAPSHOT("unset_snap");
    TRACE_SPAN_END(t0, "test", "unset_span", "\"val\":%d", 2);
    trace_shutdown();

    // Unwritable path should also disable tracing silently without crashing
    TEST_CHECK(setenv("PDFCLI_TRACE_FILE", "/nonexistent_dir_pdfcli_trace/out.jsonl", 1) == 0, "setenv unwritable path");
    trace_init();
    TRACE_SPAN_BEGIN(t1);
    TRACE_EVENT("test", "unwritable_event");
    TRACE_SPAN_END(t1, "test", "unwritable_span");
    trace_shutdown();
    unsetenv("PDFCLI_TRACE_FILE");
}

static void test_buffered_jsonl_output(void) {
    char tmpl[] = "/tmp/pdfcli_test_trace_XXXXXX";
    int fd = mkstemp(tmpl);
    TEST_CHECK(fd >= 0, "mkstemp should succeed");
    close(fd);

    TEST_CHECK(setenv("PDFCLI_TRACE_FILE", tmpl, 1) == 0, "setenv PDFCLI_TRACE_FILE should succeed");

    trace_init();

    TRACE_SPAN_BEGIN(t0);
    TRACE_SPAN_END(t0, "pdf", "pdf.open", "\"page_count\":%d", 42);

    trace_mem_snapshot("startup");

    // Emit >300 KB of events to force >256 KB buffer flush
    const size_t num_events = 1800;
    char payload[180];
    memset(payload, 'A', sizeof(payload) - 1);
    payload[sizeof(payload) - 1] = '\0';

    for (size_t i = 0; i < num_events; i++) {
        trace_write_event("bench", "bulk.event", "\"idx\":%zu,\"pad\":\"%s\"", i, payload);
    }

    trace_shutdown();
    unsetenv("PDFCLI_TRACE_FILE");

    FILE *fp = fopen(tmpl, "rb");
    TEST_CHECK(fp != nullptr, "trace output file should be readable");
    TEST_CHECK(fseek(fp, 0, SEEK_END) == 0, "fseek should succeed");
    long file_size = ftell(fp);
    TEST_CHECK(file_size > 300 * 1024L, "trace output should exceed 300 KB");
    rewind(fp);

    bool saw_pdf_open = false;
    bool saw_mem_snapshot = false;
    size_t bulk_count = 0;
    size_t line_count = 0;

    char line[4096];
    while (fgets(line, (int)sizeof(line), fp) != nullptr) {
        size_t l = strlen(line);
        TEST_CHECK(l >= 2 && line[l - 1] == '\n', "each JSONL line must end with newline");
        line[l - 1] = '\0';
        l--;
        TEST_CHECK(line[0] == '{' && line[l - 1] == '}', "each line must be framed as a JSON object");

        if (strstr(line, "\"cat\":\"pdf\"") != nullptr &&
            strstr(line, "\"name\":\"pdf.open\"") != nullptr &&
            strstr(line, "\"ts_us\":") != nullptr &&
            strstr(line, "\"dur_us\":") != nullptr) {
            saw_pdf_open = true;
        }
        if (strstr(line, "\"name\":\"mem.snapshot\"") != nullptr &&
            strstr(line, "\"label\":\"startup\"") != nullptr &&
            strstr(line, "\"uordblks\":") != nullptr &&
            strstr(line, "\"hblkhd\":") != nullptr) {
            saw_mem_snapshot = true;
        }
        if (strstr(line, "\"name\":\"bulk.event\"") != nullptr) {
            bulk_count++;
        }
        line_count++;
    }

    fclose(fp);
    unlink(tmpl);

    TEST_CHECK(saw_pdf_open, "trace should contain pdf.open span with ts_us and dur_us");
    TEST_CHECK(saw_mem_snapshot, "trace should contain startup mem.snapshot with uordblks and hblkhd");
    TEST_CHECK(bulk_count == num_events, "all bulk events should be flushed without loss");
    TEST_CHECK(line_count == num_events + 2, "total JSONL lines should match emitted spans + events");
}

#endif // PDFCLI_TRACE

static void test_macros_compile_and_run(void) {
    TRACE_INIT();
    TRACE_SPAN_BEGIN(span_var);
    TRACE_EVENT("macro", "macro.ev", "\"n\":%d", 7);
    TRACE_EVENT("macro", "macro.ev_noargs");
    TRACE_MEM_SNAPSHOT("macro_snap");
    TRACE_SPAN_END(span_var, "macro", "macro.span", "\"ok\":%d", 1);
    TRACE_SPAN_BEGIN(span_noargs);
    TRACE_SPAN_END(span_noargs, "macro", "macro.noargs", nullptr);
    TRACE_SPAN_BEGIN(span_3arg);
    TRACE_SPAN_END(span_3arg, "macro", "macro.3arg");
    TRACE_SHUTDOWN();
}

int main(void) {
#ifdef PDFCLI_TRACE
    test_json_escape();
    test_unset_trace_file();
    test_buffered_jsonl_output();
#endif
    test_macros_compile_and_run();
    printf("test_trace passed!\n");
    return 0;
}
