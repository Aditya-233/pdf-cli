#define _GNU_SOURCE 1
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define BENCH_MAX_TABS 10
#define BENCH_RECENT_CAP 4096

typedef enum {
    MODE_FULL = 0,
    MODE_QUICK = 1
} bench_mode_t;

typedef struct {
    const char *bin_path;
    const char *out_dir;
    int runs;
    bench_mode_t mode;
    bool multitab_only;
    bool single_only;
    bool no_trace;
    const char **pdfs;
    int pdf_count;
} bench_cfg_t;

typedef struct {
    int master_fd;
    bool in_sixel;
    bool sync_active;
    char esc_buf[16];
    size_t esc_len;
    char recent[BENCH_RECENT_CAP];
    size_t recent_len;
} pty_stream_t;

typedef struct {
    uint64_t ts_start_us;
    uint64_t ts_first_byte_us;
    uint64_t ts_sync_begin_us;
    uint64_t ts_sync_end_us;
    uint64_t ts_end_us;
    uint64_t latency_us;
    uint64_t ttfb_us;
    size_t bytes_total;
    size_t sixel_bytes;
    size_t ansi_bytes;
    int sync_count;
    bool timed_out;
    bool saw_toc_header;
    bool saw_restore;
} event_metrics_t;

typedef struct {
    char label[32];
    uint64_t ts_us;
    long vm_hwm_kb;
    long vm_rss_kb;
    long pss_kb;
    long rss_anon_kb;
    long rss_file_kb;
    uint64_t rchar;
    uint64_t wchar;
    uint64_t read_bytes;
} proc_sample_t;

typedef struct {
    int run_id;
    char doc[256];
    int exit_code;
    bool restore_verified;
    struct rusage ru;
    proc_sample_t samples[8];
    int sample_count;
    proc_sample_t peak;
} run_os_metrics_t;

static uint64_t now_us(void) {
    struct timespec ts = {0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static const char *base_name_of(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

static void json_escape_print(FILE *f, const char *s) {
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            fputc('\\', f);
            fputc((int)c, f);
        } else if (c == '\n') {
            fputs("\\n", f);
        } else if (c == '\r') {
            fputs("\\r", f);
        } else if (c == '\t') {
            fputs("\\t", f);
        } else if (c < 0x20) {
            fprintf(f, "\\u%04x", (unsigned int)c);
        } else {
            fputc((int)c, f);
        }
    }
    fputc('"', f);
}

static bool ensure_dir(const char *path) {
    struct stat st = {0};
    if (stat(path, &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return false;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
    return true;
}

static void stream_init(pty_stream_t *st, int master_fd) {
    memset(st, 0, sizeof(*st));
    st->master_fd = master_fd;
}

static void stream_push_recent(pty_stream_t *st, char ch) {
    if (st->recent_len + 1 >= sizeof(st->recent)) {
        size_t keep = sizeof(st->recent) / 2;
        memmove(st->recent, st->recent + st->recent_len - keep, keep);
        st->recent_len = keep;
    }
    st->recent[st->recent_len++] = ch;
    st->recent[st->recent_len] = '\0';
}

static bool is_prefix_of(const char *buf, size_t len, const char *target) {
    size_t tlen = strlen(target);
    if (len > tlen) return false;
    return memcmp(buf, target, len) == 0;
}

static void stream_feed_byte(pty_stream_t *st, unsigned char uc, uint64_t ts, event_metrics_t *ev) {
    char ch = (char)uc;
    ev->bytes_total++;
    if (ev->ts_first_byte_us == 0) {
        ev->ts_first_byte_us = ts;
    }

    if (st->in_sixel) {
        ev->sixel_bytes++;
        if (st->esc_len == 0 && ch == '\033') {
            st->esc_buf[0] = ch;
            st->esc_len = 1;
        } else if (st->esc_len == 1) {
            if (ch == '\\') {
                st->in_sixel = false;
                st->esc_len = 0;
            } else if (ch == '\033') {
                st->esc_buf[0] = ch;
                st->esc_len = 1;
            } else {
                st->esc_len = 0;
            }
        }
        return;
    }

    stream_push_recent(st, ch);

    if (st->esc_len == 0) {
        if (ch == '\033') {
            st->esc_buf[0] = ch;
            st->esc_len = 1;
        } else {
            ev->ansi_bytes++;
        }
        return;
    }

    st->esc_buf[st->esc_len++] = ch;
    if (st->esc_len == 3 && memcmp(st->esc_buf, "\033Pq", 3) == 0) {
        st->in_sixel = true;
        st->esc_len = 0;
        ev->sixel_bytes += 3;
        return;
    }
    if (st->esc_len == 8 && memcmp(st->esc_buf, "\033[?2026h", 8) == 0) {
        st->sync_active = true;
        st->esc_len = 0;
        ev->ansi_bytes += 8;
        if (ev->ts_sync_begin_us == 0) {
            ev->ts_sync_begin_us = ts;
        }
        return;
    }
    if (st->esc_len == 8 && memcmp(st->esc_buf, "\033[?2026l", 8) == 0) {
        st->sync_active = false;
        st->esc_len = 0;
        ev->ansi_bytes += 8;
        ev->ts_sync_end_us = ts;
        ev->sync_count++;
        return;
    }

    if (is_prefix_of(st->esc_buf, st->esc_len, "\033Pq") ||
        is_prefix_of(st->esc_buf, st->esc_len, "\033[?2026h") ||
        is_prefix_of(st->esc_buf, st->esc_len, "\033[?2026l")) {
        return;
    }

    // Mismatch: flush pending esc_buf except possibly the newest byte if it starts a new ESC
    if (ch == '\033') {
        ev->ansi_bytes += (st->esc_len - 1);
        st->esc_buf[0] = '\033';
        st->esc_len = 1;
    } else {
        ev->ansi_bytes += st->esc_len;
        st->esc_len = 0;
    }
}

static void stream_flush_pending_esc(pty_stream_t *st, event_metrics_t *ev) {
    if (st->esc_len > 0 && !st->in_sixel) {
        ev->ansi_bytes += st->esc_len;
        st->esc_len = 0;
    }
}

static bool write_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static void drain_quiet(pty_stream_t *st, event_metrics_t *ev, int quiet_ms, int max_ms) {
    uint64_t start = now_us();
    uint64_t last_rx = start;
    unsigned char buf[65536];

    while (true) {
        uint64_t now = now_us();
        if ((int)((now - start) / 1000ULL) >= max_ms) break;
        int since_rx = (int)((now - last_rx) / 1000ULL);
        if (since_rx >= quiet_ms) break;

        int wait_ms = quiet_ms - since_rx;
        if (wait_ms > 20) wait_ms = 20;

        struct pollfd pfd = { .fd = st->master_fd, .events = POLLIN, .revents = 0 };
        int ret = poll(&pfd, 1, wait_ms);
        if (ret < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ret == 0) continue;
        if (pfd.revents & POLLIN) {
            ssize_t n = read(st->master_fd, buf, sizeof(buf));
            if (n <= 0) break;
            uint64_t rx_ts = now_us();
            last_rx = rx_ts;
            for (ssize_t i = 0; i < n; i++) {
                stream_feed_byte(st, buf[i], rx_ts, ev);
            }
        } else if (pfd.revents & (POLLHUP | POLLERR)) {
            break;
        }
    }
}

static void wait_for_sync(pty_stream_t *st, event_metrics_t *ev, int expected_syncs, int timeout_ms, bool allow_quiet_finish) {
    uint64_t timeout_us = (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * UINT64_C(1000);
    uint64_t deadline = ev->ts_start_us + timeout_us;
    unsigned char buf[65536];
    bool eof = false;

    while (ev->sync_count < expected_syncs && !eof) {
        uint64_t now = now_us();
        if (now >= deadline) {
            ev->timed_out = true;
            break;
        }
        int rem_ms = (int)((deadline - now) / 1000ULL);
        if (rem_ms < 1) rem_ms = 1;
        if (rem_ms > 50) rem_ms = 50;

        struct pollfd pfd = { .fd = st->master_fd, .events = POLLIN, .revents = 0 };
        int ret = poll(&pfd, 1, rem_ms);
        if (ret < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ret == 0) continue;
        if (pfd.revents & POLLIN) {
            ssize_t n = read(st->master_fd, buf, sizeof(buf));
            if (n <= 0) {
                eof = true;
                break;
            }
            uint64_t rx_ts = now_us();
            for (ssize_t i = 0; i < n; i++) {
                stream_feed_byte(st, buf[i], rx_ts, ev);
            }
        } else if (pfd.revents & (POLLHUP | POLLERR)) {
            eof = true;
            break;
        }
    }

    if (ev->sync_count >= expected_syncs) {
        drain_quiet(st, ev, 5, 25);
    } else if (allow_quiet_finish) {
        ev->timed_out = false;
    }

    stream_flush_pending_esc(st, ev);
    ev->ts_end_us = now_us();
    if (ev->ts_first_byte_us > 0) {
        ev->ttfb_us = ev->ts_first_byte_us - ev->ts_start_us;
    }
    if (ev->ts_sync_end_us >= ev->ts_start_us && ev->ts_sync_end_us > 0) {
        ev->latency_us = ev->ts_sync_end_us - ev->ts_start_us;
    } else {
        ev->latency_us = ev->ts_end_us - ev->ts_start_us;
    }
    if (strstr(st->recent, "Table of Contents") != nullptr) {
        ev->saw_toc_header = true;
    }
    if (strstr(st->recent, "\033[?1049l") != nullptr && strstr(st->recent, "\033]111\007") != nullptr) {
        ev->saw_restore = true;
    }
}

static void emit_pty_event(FILE *f, int run_id, const char *doc, const char *scenario, const char *action, const event_metrics_t *ev) {
    fprintf(f, "{\"run_id\":%d,\"doc\":", run_id);
    json_escape_print(f, doc);
    fprintf(f, ",\"scenario\":");
    json_escape_print(f, scenario);
    fprintf(f, ",\"action\":");
    json_escape_print(f, action);
    fprintf(f,
            ",\"ts_start_us\":%llu,\"ts_sync_begin_us\":%llu,\"ts_sync_end_us\":%llu,"
            "\"latency_us\":%llu,\"ttfb_us\":%llu,\"bytes_total\":%zu,"
            "\"sixel_bytes\":%zu,\"ansi_bytes\":%zu,\"timed_out\":%s}\n",
            (unsigned long long)ev->ts_start_us,
            (unsigned long long)ev->ts_sync_begin_us,
            (unsigned long long)ev->ts_sync_end_us,
            (unsigned long long)ev->latency_us,
            (unsigned long long)ev->ttfb_us,
            ev->bytes_total,
            ev->sixel_bytes,
            ev->ansi_bytes,
            ev->timed_out ? "true" : "false");
}

static event_metrics_t run_key_sync(pty_stream_t *st, FILE *log_f, int run_id, const char *doc,
                                    const char *scenario, const char *action,
                                    const char *seq, size_t seq_len,
                                    int expected_syncs, int timeout_ms, bool allow_quiet_finish) {
    event_metrics_t ev = {0};
    st->recent_len = 0;
    st->recent[0] = '\0';
    ev.ts_start_us = now_us();
    (void)write_all(st->master_fd, seq, seq_len);
    if (expected_syncs > 0) {
        wait_for_sync(st, &ev, expected_syncs, timeout_ms, allow_quiet_finish);
    } else {
        drain_quiet(st, &ev, 20, timeout_ms);
        stream_flush_pending_esc(st, &ev);
        ev.ts_end_us = now_us();
        if (ev.ts_first_byte_us > 0) ev.ttfb_us = ev.ts_first_byte_us - ev.ts_start_us;
        ev.latency_us = ev.ts_end_us - ev.ts_start_us;
    }
    emit_pty_event(log_f, run_id, doc, scenario, action, &ev);
    return ev;
}

static event_metrics_t run_key_exit(pty_stream_t *st, FILE *log_f, int run_id, const char *doc,
                                    const char *scenario, const char *action,
                                    const char *seq, size_t seq_len, int timeout_ms) {
    event_metrics_t ev = {0};
    st->recent_len = 0;
    st->recent[0] = '\0';
    ev.ts_start_us = now_us();
    (void)write_all(st->master_fd, seq, seq_len);

    uint64_t timeout_us = (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * UINT64_C(1000);
    uint64_t deadline = ev.ts_start_us + timeout_us;
    unsigned char buf[65536];
    bool eof = false;

    while (!eof) {
        uint64_t now = now_us();
        if (now >= deadline) {
            ev.timed_out = true;
            break;
        }
        int rem_ms = (int)((deadline - now) / 1000ULL);
        if (rem_ms < 1) rem_ms = 1;
        if (rem_ms > 50) rem_ms = 50;

        struct pollfd pfd = { .fd = st->master_fd, .events = POLLIN, .revents = 0 };
        int ret = poll(&pfd, 1, rem_ms);
        if (ret < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ret == 0) continue;
        if (pfd.revents & POLLIN) {
            ssize_t n = read(st->master_fd, buf, sizeof(buf));
            if (n <= 0) {
                eof = true;
                break;
            }
            uint64_t rx_ts = now_us();
            for (ssize_t i = 0; i < n; i++) {
                stream_feed_byte(st, buf[i], rx_ts, &ev);
            }
        } else if (pfd.revents & (POLLHUP | POLLERR)) {
            eof = true;
            break;
        }
    }

    stream_flush_pending_esc(st, &ev);
    ev.ts_end_us = now_us();
    if (ev.ts_first_byte_us > 0) {
        ev.ttfb_us = ev.ts_first_byte_us - ev.ts_start_us;
    }
    ev.latency_us = ev.ts_end_us - ev.ts_start_us;
    if (strstr(st->recent, "\033[?1049l") != nullptr && strstr(st->recent, "\033]111\007") != nullptr) {
        ev.saw_restore = true;
    }
    emit_pty_event(log_f, run_id, doc, scenario, action, &ev);
    return ev;
}

static event_metrics_t run_cstr_sync(pty_stream_t *st, FILE *log_f, int run_id, const char *doc,
                                     const char *scenario, const char *action,
                                     const char *seq, int expected_syncs, int timeout_ms) {
    return run_key_sync(st, log_f, run_id, doc, scenario, action, seq, strlen(seq), expected_syncs, timeout_ms, false);
}

static bool parse_proc_long(const char *path, const char *key, long *out_val) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[512];
    size_t klen = strlen(key);
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) == 0) {
            char *p = line + klen;
            while (*p == ' ' || *p == '\t') p++;
            errno = 0;
            char *endp = nullptr;
            long v = strtol(p, &endp, 10);
            if (errno == 0 && endp != p) {
                *out_val = v;
                found = true;
            }
            break;
        }
    }
    fclose(f);
    return found;
}

static bool parse_proc_u64(const char *path, const char *key, uint64_t *out_val) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[512];
    size_t klen = strlen(key);
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) == 0) {
            char *p = line + klen;
            while (*p == ' ' || *p == '\t') p++;
            errno = 0;
            char *endp = nullptr;
            unsigned long long v = strtoull(p, &endp, 10);
            if (errno == 0 && endp != p) {
                *out_val = (uint64_t)v;
                found = true;
            }
            break;
        }
    }
    fclose(f);
    return found;
}

static void sample_proc(pid_t pid, const char *label, run_os_metrics_t *om) {
    if (om->sample_count >= (int)(sizeof(om->samples) / sizeof(om->samples[0]))) return;
    proc_sample_t *s = &om->samples[om->sample_count++];
    memset(s, 0, sizeof(*s));
    snprintf(s->label, sizeof(s->label), "%s", label);
    s->ts_us = now_us();

    char path[128];
    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    (void)parse_proc_long(path, "VmHWM:", &s->vm_hwm_kb);
    (void)parse_proc_long(path, "VmRSS:", &s->vm_rss_kb);
    (void)parse_proc_long(path, "RssAnon:", &s->rss_anon_kb);
    (void)parse_proc_long(path, "RssFile:", &s->rss_file_kb);

    snprintf(path, sizeof(path), "/proc/%d/smaps_rollup", (int)pid);
    (void)parse_proc_long(path, "Pss:", &s->pss_kb);

    snprintf(path, sizeof(path), "/proc/%d/io", (int)pid);
    (void)parse_proc_u64(path, "rchar:", &s->rchar);
    (void)parse_proc_u64(path, "wchar:", &s->wchar);
    (void)parse_proc_u64(path, "read_bytes:", &s->read_bytes);

    if (s->vm_hwm_kb > om->peak.vm_hwm_kb) om->peak.vm_hwm_kb = s->vm_hwm_kb;
    if (s->vm_rss_kb > om->peak.vm_rss_kb) om->peak.vm_rss_kb = s->vm_rss_kb;
    if (s->pss_kb > om->peak.pss_kb) om->peak.pss_kb = s->pss_kb;
    if (s->rss_anon_kb > om->peak.rss_anon_kb) om->peak.rss_anon_kb = s->rss_anon_kb;
    if (s->rss_file_kb > om->peak.rss_file_kb) om->peak.rss_file_kb = s->rss_file_kb;
    if (s->rchar > om->peak.rchar) om->peak.rchar = s->rchar;
    if (s->wchar > om->peak.wchar) om->peak.wchar = s->wchar;
    if (s->read_bytes > om->peak.read_bytes) om->peak.read_bytes = s->read_bytes;
}

static pid_t spawn_viewer(const bench_cfg_t *cfg, const char *trace_file, const char *const *pdfs, int pdf_count,
                          int *out_master, struct winsize ws) {
    int master = -1, slave = -1;
    if (openpty(&master, &slave, nullptr, nullptr, &ws) < 0) {
        perror("openpty");
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        close(master);
        close(slave);
        return -1;
    }

    if (pid == 0) {
        close(master);
        setsid();
        (void)ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (slave > STDERR_FILENO) close(slave);

        if (trace_file && trace_file[0] != '\0') {
            setenv("PDFCLI_TRACE_FILE", trace_file, 1);
        } else {
            unsetenv("PDFCLI_TRACE_FILE");
        }
        setenv("TERM", "foot", 1);

        char *argv_exec[BENCH_MAX_TABS + 3];
        int idx = 0;
        argv_exec[idx++] = (char *)(uintptr_t)cfg->bin_path;
        for (int i = 0; i < pdf_count && i < BENCH_MAX_TABS; i++) {
            argv_exec[idx++] = (char *)(uintptr_t)pdfs[i];
        }
        argv_exec[idx] = nullptr;

        execvp(cfg->bin_path, argv_exec);
        _exit(127);
    }

    close(slave);
    *out_master = master;
    return pid;
}

static void finish_child(pid_t pid, int master_fd, run_os_metrics_t *om) {
    close(master_fd);
    int status = 0;
    struct rusage ru = {0};
    if (wait4(pid, &status, 0, &ru) >= 0) {
        om->ru = ru;
        if (WIFEXITED(status)) {
            om->exit_code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            om->exit_code = 128 + WTERMSIG(status);
        } else {
            om->exit_code = 1;
        }
    } else {
        om->exit_code = -1;
    }
}

static bool run_single_pdf(const bench_cfg_t *cfg, int run_id, const char *pdf_path, const char *doc,
                           FILE *pty_log, run_os_metrics_t *om) {
    memset(om, 0, sizeof(*om));
    om->run_id = run_id;
    snprintf(om->doc, sizeof(om->doc), "%.255s", doc);

    char trace_path[PATH_MAX] = {0};
    if (!cfg->no_trace) {
        snprintf(trace_path, sizeof(trace_path), "%.3800s/app_trace_%.255s_run%d.jsonl", cfg->out_dir, doc, run_id);
    }

    struct winsize ws = { .ws_row = 48, .ws_col = 160, .ws_xpixel = 1440, .ws_ypixel = 900 };
    int master = -1;
    uint64_t t_fork = now_us();
    pid_t pid = spawn_viewer(cfg, trace_path, &pdf_path, 1, &master, ws);
    if (pid < 0) return false;

    pty_stream_t st;
    stream_init(&st, master);

    // S01: Cold Startup & Initial Render
    event_metrics_t s01 = {0};
    s01.ts_start_us = t_fork;
    wait_for_sync(&st, &s01, 1, 30000, false);
    emit_pty_event(pty_log, run_id, doc, "S01", "startup", &s01);
    sample_proc(pid, "after_S01", om);

    bool quick = (cfg->mode == MODE_QUICK);

    // S02: Continuous Line Scroll
    int j_cnt = quick ? 5 : 30;
    int k_cnt = quick ? 2 : 10;
    int arr_cnt = quick ? 1 : 3;
    int ss3_cnt = quick ? 1 : 2;
    for (int i = 0; i < j_cnt; i++) run_cstr_sync(&st, pty_log, run_id, doc, "S02", "j", "j", 1, 5000);
    for (int i = 0; i < k_cnt; i++) run_cstr_sync(&st, pty_log, run_id, doc, "S02", "k", "k", 1, 5000);
    for (int i = 0; i < arr_cnt; i++) run_cstr_sync(&st, pty_log, run_id, doc, "S02", "KEY_DOWN", "\033[B", 1, 5000);
    for (int i = 0; i < arr_cnt; i++) run_cstr_sync(&st, pty_log, run_id, doc, "S02", "KEY_UP", "\033[A", 1, 5000);
    for (int i = 0; i < ss3_cnt; i++) run_cstr_sync(&st, pty_log, run_id, doc, "S02", "SS3_DOWN", "\033OB", 1, 5000);
    for (int i = 0; i < ss3_cnt; i++) run_cstr_sync(&st, pty_log, run_id, doc, "S02", "SS3_UP", "\033OA", 1, 5000);

    // S03: Page-Step & Jump Scroll
    run_cstr_sync(&st, pty_log, run_id, doc, "S03", "Space", " ", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S03", "d", "d", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S03", "PgDn", "\033[6~", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S03", "u", "u", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S03", "PgUp", "\033[5~", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S03", "G", "G", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S03", "Home", "\033[H", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S03", "n", "n", 1, 5000);
    if (!quick) run_cstr_sync(&st, pty_log, run_id, doc, "S03", "J", "J", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S03", "p", "p", 1, 5000);
    if (!quick) {
        run_cstr_sync(&st, pty_log, run_id, doc, "S03", "N", "N", 1, 5000);
        run_cstr_sync(&st, pty_log, run_id, doc, "S03", "K", "K", 1, 5000);
    }

    // S04: Zoom & Horizontal Panning
    int zoom_steps = quick ? 2 : 3;
    for (int i = 0; i < zoom_steps; i++) run_cstr_sync(&st, pty_log, run_id, doc, "S04", "zoom_in", "+", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S04", "pan_right_l", "l", 1, 5000);
    if (!quick) run_cstr_sync(&st, pty_log, run_id, doc, "S04", "pan_right_arrow", "\033[C", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S04", "pan_left_h", "h", 1, 5000);
    if (!quick) run_cstr_sync(&st, pty_log, run_id, doc, "S04", "pan_left_arrow", "\033[D", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S04", "zoom_out", "-", 1, 5000);
    if (!quick) run_cstr_sync(&st, pty_log, run_id, doc, "S04", "zoom_out2", "-", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S04", "zoom_reset", "0", 1, 5000);

    // S05: Fit Mode & Dark Mode Toggles
    run_cstr_sync(&st, pty_log, run_id, doc, "S05", "fit_page", "f", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S05", "fit_width", "f", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S05", "dark_on", "D", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S05", "dark_scroll_j", "j", 1, 5000);
    if (!quick) {
        run_cstr_sync(&st, pty_log, run_id, doc, "S05", "dark_zoom_in", "+", 1, 5000);
        run_cstr_sync(&st, pty_log, run_id, doc, "S05", "dark_zoom_j", "j", 1, 5000);
        run_cstr_sync(&st, pty_log, run_id, doc, "S05", "dark_zoom_reset", "0", 1, 5000);
    }
    run_cstr_sync(&st, pty_log, run_id, doc, "S05", "dark_off", "D", 1, 5000);
    sample_proc(pid, "after_S05", om);

    // S06: Mouse Interaction (SGR & X10)
    run_cstr_sync(&st, pty_log, run_id, doc, "S06", "sgr_wheel_down", "\033[<65;40;20M", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S06", "sgr_wheel_up", "\033[<64;40;20M", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S06", "hud_on_for_mouse", "i", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S06", "sgr_click_hud", "\033[<0;5;1M", 0, 80);
    run_cstr_sync(&st, pty_log, run_id, doc, "S06", "sgr_wheel_hud", "\033[<65;5;1M", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S06", "sgr_click_viewport_hide_hud", "\033[<0;40;20M", 1, 5000);
    const char x10_wheel_down[6] = { '\033', '[', 'M', (char)(32 + 65), (char)(32 + 40), (char)(32 + 20) };
    run_key_sync(&st, pty_log, run_id, doc, "S06", "x10_wheel_down", x10_wheel_down, sizeof(x10_wheel_down), 1, 5000, false);

    // S07: HUD & Refresh
    run_cstr_sync(&st, pty_log, run_id, doc, "S07", "hud_on", "i", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S07", "hud_off", "i", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S07", "hud_on_esc", "i", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S07", "esc_dismiss_hud", "\033", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S07", "esc_noop", "\033", 0, 80);
    run_cstr_sync(&st, pty_log, run_id, doc, "S07", "refresh_r", "r", 1, 5000);

    // S08: Page Jump Modal
    run_cstr_sync(&st, pty_log, run_id, doc, "S08", "jump_open", "g", 0, 120);
    run_cstr_sync(&st, pty_log, run_id, doc, "S08", "jump_digit_2", "2", 0, 80);
    run_cstr_sync(&st, pty_log, run_id, doc, "S08", "jump_backspace", "\x7f", 0, 80);
    run_cstr_sync(&st, pty_log, run_id, doc, "S08", "jump_digit_2_again", "2", 0, 80);
    run_cstr_sync(&st, pty_log, run_id, doc, "S08", "jump_submit", "\r", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S08", "jump_open_cancel", "g", 0, 120);
    run_cstr_sync(&st, pty_log, run_id, doc, "S08", "jump_esc", "\033", 1, 5000);

    // S09: Full-Document Text Search
    run_cstr_sync(&st, pty_log, run_id, doc, "S09", "search_open", "/", 0, 120);
    run_cstr_sync(&st, pty_log, run_id, doc, "S09", "search_type_the", "the", 0, 100);
    run_cstr_sync(&st, pty_log, run_id, doc, "S09", "search_submit", "\r", 1, 20000);
    int n_hits = quick ? 2 : 5;
    int p_hits = quick ? 1 : 2;
    for (int i = 0; i < n_hits; i++) run_cstr_sync(&st, pty_log, run_id, doc, "S09", "search_next_n", "n", 1, 5000);
    for (int i = 0; i < p_hits; i++) run_cstr_sync(&st, pty_log, run_id, doc, "S09", "search_prev_p", "p", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S09", "search_clear_open", "/", 0, 120);
    run_cstr_sync(&st, pty_log, run_id, doc, "S09", "search_clear_submit", "\r", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S09", "search_cancel_open", "/", 0, 120);
    run_cstr_sync(&st, pty_log, run_id, doc, "S09", "search_cancel_esc", "\033", 1, 5000);
    sample_proc(pid, "after_S09", om);

    // S10: Table of Contents Modal (graceful on 0-item TOC)
    event_metrics_t toc_ev = run_key_sync(&st, pty_log, run_id, doc, "S10", "toc_open", "T", 1, 1, 500, true);
    if (toc_ev.sync_count > 0 || toc_ev.saw_toc_header) {
        run_key_sync(&st, pty_log, run_id, doc, "S10", "toc_j", "j", 1, 1, 250, true);
        run_key_sync(&st, pty_log, run_id, doc, "S10", "toc_k", "k", 1, 1, 250, true);
        run_key_sync(&st, pty_log, run_id, doc, "S10", "toc_pgdn", "\033[6~", 4, 1, 250, true);
        run_key_sync(&st, pty_log, run_id, doc, "S10", "toc_G", "G", 1, 1, 250, true);
        run_key_sync(&st, pty_log, run_id, doc, "S10", "toc_g", "g", 1, 1, 250, true);
        run_cstr_sync(&st, pty_log, run_id, doc, "S10", "toc_dark_D", "D", 1, 5000);
        run_cstr_sync(&st, pty_log, run_id, doc, "S10", "toc_dark_restore", "D", 1, 5000);
        run_cstr_sync(&st, pty_log, run_id, doc, "S10", "toc_jump_enter", "\r", 2, 5000);
        run_cstr_sync(&st, pty_log, run_id, doc, "S10", "toc_reopen", "T", 1, 5000);
        run_cstr_sync(&st, pty_log, run_id, doc, "S10", "toc_esc", "\033", 2, 5000);
    }

    // S12: Terminal Resize (SIGWINCH)
    struct winsize ws_small = { .ws_row = 24, .ws_col = 80, .ws_xpixel = 720, .ws_ypixel = 432 };
    event_metrics_t r1 = {0};
    st.recent_len = 0;
    st.recent[0] = '\0';
    r1.ts_start_us = now_us();
    (void)ioctl(master, TIOCSWINSZ, &ws_small);
    wait_for_sync(&st, &r1, 1, 200, true);
    emit_pty_event(pty_log, run_id, doc, "S12", "resize_80x24", &r1);

    if (!quick) {
        struct winsize ws_large = { .ws_row = 60, .ws_col = 200, .ws_xpixel = 1800, .ws_ypixel = 1080 };
        event_metrics_t r2 = {0};
        st.recent_len = 0;
        st.recent[0] = '\0';
        r2.ts_start_us = now_us();
        (void)ioctl(master, TIOCSWINSZ, &ws_large);
        wait_for_sync(&st, &r2, 1, 200, true);
        emit_pty_event(pty_log, run_id, doc, "S12", "resize_200x60", &r2);

        struct winsize ws_med = { .ws_row = 36, .ws_col = 120, .ws_xpixel = 1080, .ws_ypixel = 648 };
        event_metrics_t r3 = {0};
        st.recent_len = 0;
        st.recent[0] = '\0';
        r3.ts_start_us = now_us();
        (void)ioctl(master, TIOCSWINSZ, &ws_med);
        wait_for_sync(&st, &r3, 1, 200, true);
        emit_pty_event(pty_log, run_id, doc, "S12", "resize_120x36", &r3);
    }

    // Resize mid-prompt
    run_cstr_sync(&st, pty_log, run_id, doc, "S12", "resize_prompt_open", "g", 0, 120);
    struct winsize ws_mid = { .ws_row = 30, .ws_col = 100, .ws_xpixel = 900, .ws_ypixel = 540 };
    event_metrics_t r_mid = {0};
    st.recent_len = 0;
    st.recent[0] = '\0';
    r_mid.ts_start_us = now_us();
    (void)ioctl(master, TIOCSWINSZ, &ws_mid);
    drain_quiet(&st, &r_mid, 30, 150);
    stream_flush_pending_esc(&st, &r_mid);
    r_mid.ts_end_us = now_us();
    if (r_mid.ts_first_byte_us > 0) {
        r_mid.ttfb_us = r_mid.ts_first_byte_us - r_mid.ts_start_us;
    }
    r_mid.latency_us = r_mid.ts_end_us - r_mid.ts_start_us;
    emit_pty_event(pty_log, run_id, doc, "S12", "resize_mid_prompt", &r_mid);
    run_cstr_sync(&st, pty_log, run_id, doc, "S12", "resize_prompt_esc", "\033", 1, 5000);

    event_metrics_t r_back = {0};
    st.recent_len = 0;
    st.recent[0] = '\0';
    r_back.ts_start_us = now_us();
    (void)ioctl(master, TIOCSWINSZ, &ws);
    wait_for_sync(&st, &r_back, 1, 200, true);
    emit_pty_event(pty_log, run_id, doc, "S12", "resize_restore_160x48", &r_back);

    // S13: Rapid Held-Key Burst
    int burst_n = quick ? 15 : 50;
    int s13_drain_max_ms = burst_n * 600;
    if (s13_drain_max_ms < 30000) s13_drain_max_ms = 30000;
    event_metrics_t s13 = {0};
    st.recent_len = 0;
    st.recent[0] = '\0';
    s13.ts_start_us = now_us();
    for (int i = 0; i < burst_n; i++) {
        (void)write_all(master, "j", 1);
    }
    wait_for_sync(&st, &s13, 1, 10000, false);
    drain_quiet(&st, &s13, 300, s13_drain_max_ms);
    stream_flush_pending_esc(&st, &s13);
    s13.ts_end_us = now_us();
    if (s13.ts_first_byte_us > 0) {
        s13.ttfb_us = s13.ts_first_byte_us - s13.ts_start_us;
    }
    s13.latency_us = s13.ts_end_us - s13.ts_start_us;
    emit_pty_event(pty_log, run_id, doc, "S13", "rapid_j_burst", &s13);

    sample_proc(pid, "before_S14", om);

    // S14: Clean Shutdown ('q')
    event_metrics_t s14 = run_key_exit(&st, pty_log, run_id, doc, "S14", "quit_q", "q", 1, 5000);
    om->restore_verified = s14.saw_restore;
    if (s14.timed_out) {
        (void)kill(pid, SIGTERM);
    }
    finish_child(pid, master, om);
    return om->exit_code == 0 && !s14.timed_out;
}

static bool run_multitab(const bench_cfg_t *cfg, int run_id, FILE *pty_log, run_os_metrics_t *om) {
    const char *doc = "multitab";
    memset(om, 0, sizeof(*om));
    om->run_id = run_id;
    snprintf(om->doc, sizeof(om->doc), "%s", doc);

    const char *tab_pdfs[BENCH_MAX_TABS];
    for (int i = 0; i < BENCH_MAX_TABS; i++) {
        tab_pdfs[i] = cfg->pdfs[i % cfg->pdf_count];
    }

    char trace_path[PATH_MAX] = {0};
    if (!cfg->no_trace) {
        snprintf(trace_path, sizeof(trace_path), "%s/app_trace_multitab_run%d.jsonl", cfg->out_dir, run_id);
    }

    struct winsize ws = { .ws_row = 48, .ws_col = 160, .ws_xpixel = 1440, .ws_ypixel = 900 };
    int master = -1;
    uint64_t t_fork = now_us();
    pid_t pid = spawn_viewer(cfg, trace_path, tab_pdfs, BENCH_MAX_TABS, &master, ws);
    if (pid < 0) return false;

    pty_stream_t st;
    stream_init(&st, master);

    event_metrics_t s01 = {0};
    s01.ts_start_us = t_fork;
    wait_for_sync(&st, &s01, 1, 30000, false);
    emit_pty_event(pty_log, run_id, doc, "S11", "multitab_startup", &s01);
    sample_proc(pid, "after_S01_10tabs", om);

    // 1..9
    for (int t = 1; t <= 9; t++) {
        char seq[2] = { (char)('0' + t), '\0' };
        char act[32];
        snprintf(act, sizeof(act), "tab_key_%d", t);
        run_cstr_sync(&st, pty_log, run_id, doc, "S11", act, seq, 1, 5000);
    }

    // 0 (zoom reset in main loop) & Ctrl+0 (tab 10)
    run_cstr_sync(&st, pty_log, run_id, doc, "S11", "key_0", "0", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S11", "ctrl_0_csiu", "\033[48;5u", 1, 5000);

    // Ctrl+1..9 via CSI-u
    for (int t = 1; t <= 9; t++) {
        char seq[16], act[32];
        snprintf(seq, sizeof(seq), "\033[%d;5u", 48 + t);
        snprintf(act, sizeof(act), "ctrl_%d_csiu", t);
        run_cstr_sync(&st, pty_log, run_id, doc, "S11", act, seq, 1, 5000);
    }

    // Ctrl+1..9 via modifyOtherKeys
    int mok_max = (cfg->mode == MODE_QUICK) ? 3 : 9;
    for (int t = 1; t <= mok_max; t++) {
        char seq[24], act[32];
        snprintf(seq, sizeof(seq), "\033[27;5;%d~", 48 + t);
        snprintf(act, sizeof(act), "ctrl_%d_mok", t);
        run_cstr_sync(&st, pty_log, run_id, doc, "S11", act, seq, 1, 5000);
    }

    // ], [, Ctrl+Tab, Ctrl+Shift+Tab
    run_cstr_sync(&st, pty_log, run_id, doc, "S11", "next_tab_bracket", "]", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S11", "prev_tab_bracket", "[", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S11", "ctrl_tab", "\033[9;5u", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S11", "ctrl_shift_tab", "\033[Z", 1, 5000);

    // Row 1 HUD mouse wheel & click
    run_cstr_sync(&st, pty_log, run_id, doc, "S11", "hud_on", "i", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S11", "hud_wheel_down", "\033[<65;5;1M", 1, 5000);
    run_cstr_sync(&st, pty_log, run_id, doc, "S11", "hud_wheel_up", "\033[<64;5;1M", 1, 5000);
    run_key_sync(&st, pty_log, run_id, doc, "S11", "hud_click_row1", "\033[<0;25;1M", 10, 1, 500, true);

    sample_proc(pid, "before_ctrl_w", om);

    // Ctrl+W closing 10 tabs down to exit
    for (int i = 0; i < BENCH_MAX_TABS - 1; i++) {
        char act[32];
        snprintf(act, sizeof(act), "ctrl_w_%d", i + 1);
        run_cstr_sync(&st, pty_log, run_id, doc, "S11", act, "\x17", 1, 5000);
    }
    event_metrics_t last_w = run_key_exit(&st, pty_log, run_id, doc, "S11", "ctrl_w_exit", "\x17", 1, 5000);
    om->restore_verified = last_w.saw_restore;
    if (last_w.timed_out) {
        (void)kill(pid, SIGTERM);
    }
    finish_child(pid, master, om);
    return om->exit_code == 0 && !last_w.timed_out;
}

static bool run_ctrl_c_verify(const bench_cfg_t *cfg, int run_id, FILE *pty_log, run_os_metrics_t *om) {
    const char *doc = "ctrl_c_verify";
    memset(om, 0, sizeof(*om));
    om->run_id = run_id;
    snprintf(om->doc, sizeof(om->doc), "%s", doc);

    char trace_path[PATH_MAX] = {0};
    if (!cfg->no_trace) {
        snprintf(trace_path, sizeof(trace_path), "%s/app_trace_%s_run%d.jsonl", cfg->out_dir, doc, run_id);
    }

    struct winsize ws = { .ws_row = 48, .ws_col = 160, .ws_xpixel = 1440, .ws_ypixel = 900 };
    int master = -1;
    uint64_t t_fork = now_us();
    pid_t pid = spawn_viewer(cfg, trace_path, &cfg->pdfs[0], 1, &master, ws);
    if (pid < 0) return false;

    pty_stream_t st;
    stream_init(&st, master);

    event_metrics_t s01 = {0};
    s01.ts_start_us = t_fork;
    wait_for_sync(&st, &s01, 1, 30000, false);
    emit_pty_event(pty_log, run_id, doc, "S14", "ctrl_c_startup", &s01);
    sample_proc(pid, "before_ctrl_c", om);

    event_metrics_t s14 = run_key_exit(&st, pty_log, run_id, doc, "S14", "quit_ctrl_c", "\x03", 1, 5000);
    om->restore_verified = s14.saw_restore;
    if (s14.timed_out) {
        (void)kill(pid, SIGTERM);
    }
    finish_child(pid, master, om);
    return om->exit_code == 0 && !s14.timed_out;
}

static void write_os_metrics_json(const char *path, const run_os_metrics_t *runs, int count) {
    FILE *f = fopen(path, "w");
    if (!f) {
        perror("fopen os_metrics.json");
        return;
    }
    fprintf(f, "{\n  \"runs\": [\n");
    for (int i = 0; i < count; i++) {
        const run_os_metrics_t *r = &runs[i];
        int64_t utime_us = (int64_t)r->ru.ru_utime.tv_sec * 1000000LL + (int64_t)r->ru.ru_utime.tv_usec;
        int64_t stime_us = (int64_t)r->ru.ru_stime.tv_sec * 1000000LL + (int64_t)r->ru.ru_stime.tv_usec;

        fprintf(f, "    {\n");
        fprintf(f, "      \"run_id\": %d,\n", r->run_id);
        fprintf(f, "      \"doc\": ");
        json_escape_print(f, r->doc);
        fprintf(f, ",\n");
        fprintf(f, "      \"exit_code\": %d,\n", r->exit_code);
        fprintf(f, "      \"restore_verified\": %s,\n", r->restore_verified ? "true" : "false");
        fprintf(f, "      \"rusage\": {\n");
        fprintf(f, "        \"ru_utime_us\": %lld,\n", (long long)utime_us);
        fprintf(f, "        \"ru_stime_us\": %lld,\n", (long long)stime_us);
        fprintf(f, "        \"ru_maxrss_kb\": %ld,\n", r->ru.ru_maxrss);
        fprintf(f, "        \"ru_minflt\": %ld,\n", r->ru.ru_minflt);
        fprintf(f, "        \"ru_majflt\": %ld,\n", r->ru.ru_majflt);
        fprintf(f, "        \"ru_nvcsw\": %ld,\n", r->ru.ru_nvcsw);
        fprintf(f, "        \"ru_nivcsw\": %ld,\n", r->ru.ru_nivcsw);
        fprintf(f, "        \"ru_inblock\": %ld,\n", r->ru.ru_inblock);
        fprintf(f, "        \"ru_oublock\": %ld\n", r->ru.ru_oublock);
        fprintf(f, "      },\n");
        fprintf(f, "      \"proc_peak\": {\n");
        fprintf(f, "        \"vm_hwm_kb\": %ld,\n", r->peak.vm_hwm_kb);
        fprintf(f, "        \"vm_rss_kb\": %ld,\n", r->peak.vm_rss_kb);
        fprintf(f, "        \"pss_kb\": %ld,\n", r->peak.pss_kb);
        fprintf(f, "        \"rss_anon_kb\": %ld,\n", r->peak.rss_anon_kb);
        fprintf(f, "        \"rss_file_kb\": %ld,\n", r->peak.rss_file_kb);
        fprintf(f, "        \"rchar\": %llu,\n", (unsigned long long)r->peak.rchar);
        fprintf(f, "        \"wchar\": %llu,\n", (unsigned long long)r->peak.wchar);
        fprintf(f, "        \"read_bytes\": %llu\n", (unsigned long long)r->peak.read_bytes);
        fprintf(f, "      },\n");
        fprintf(f, "      \"proc_samples\": [\n");
        for (int j = 0; j < r->sample_count; j++) {
            const proc_sample_t *s = &r->samples[j];
            fprintf(f, "        {\"label\": ");
            json_escape_print(f, s->label);
            fprintf(f,
                    ", \"ts_us\": %llu, \"vm_hwm_kb\": %ld, \"vm_rss_kb\": %ld, "
                    "\"pss_kb\": %ld, \"rss_anon_kb\": %ld, \"rss_file_kb\": %ld, "
                    "\"rchar\": %llu, \"wchar\": %llu, \"read_bytes\": %llu}%s\n",
                    (unsigned long long)s->ts_us, s->vm_hwm_kb, s->vm_rss_kb,
                    s->pss_kb, s->rss_anon_kb, s->rss_file_kb,
                    (unsigned long long)s->rchar, (unsigned long long)s->wchar,
                    (unsigned long long)s->read_bytes,
                    (j + 1 < r->sample_count) ? "," : "");
        }
        fprintf(f, "      ]\n");
        fprintf(f, "    }%s\n", (i + 1 < count) ? "," : "");
    }
    fprintf(f, "  ]\n}\n");
    fclose(f);
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [--bin <path>] [--out-dir <dir>] [--runs <N>] [--mode full|quick] [--multitab-only] [--single-only] [--no-trace] <pdf1> [pdf2 ...]\n",
            prog);
}

int main(int argc, char **argv) {
    bench_cfg_t cfg = {
        .bin_path = "build/pdf-cli-bench",
        .out_dir = "/tmp/bench_sim",
        .runs = 3,
        .mode = MODE_FULL,
        .multitab_only = false,
        .single_only = false,
        .no_trace = false,
        .pdfs = nullptr,
        .pdf_count = 0
    };

    const char *pdfs[64];
    bool runs_set = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--bin") == 0 && i + 1 < argc) {
            cfg.bin_path = argv[++i];
        } else if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) {
            cfg.out_dir = argv[++i];
        } else if (strcmp(argv[i], "--runs") == 0 && i + 1 < argc) {
            cfg.runs = atoi(argv[++i]);
            if (cfg.runs < 1) cfg.runs = 1;
            runs_set = true;
        } else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "quick") == 0) {
                cfg.mode = MODE_QUICK;
                if (!runs_set) cfg.runs = 1;
            } else if (strcmp(argv[i], "full") == 0) {
                cfg.mode = MODE_FULL;
            } else {
                fprintf(stderr, "Invalid --mode: %s\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--multitab-only") == 0) {
            cfg.multitab_only = true;
        } else if (strcmp(argv[i], "--single-only") == 0) {
            cfg.single_only = true;
        } else if (strcmp(argv[i], "--no-trace") == 0) {
            cfg.no_trace = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        } else if (cfg.pdf_count < 64) {
            pdfs[cfg.pdf_count++] = argv[i];
        }
    }

    if (cfg.pdf_count == 0) {
        fprintf(stderr, "Error: at least one PDF path is required.\n");
        print_usage(argv[0]);
        return 1;
    }
    cfg.pdfs = pdfs;

    if (!ensure_dir(cfg.out_dir)) {
        fprintf(stderr, "Error: failed to create out-dir '%s'\n", cfg.out_dir);
        return 1;
    }

    char pty_path[PATH_MAX];
    snprintf(pty_path, sizeof(pty_path), "%s/pty_events.jsonl", cfg.out_dir);
    FILE *pty_log = fopen(pty_path, "w");
    if (!pty_log) {
        perror("fopen pty_events.jsonl");
        return 1;
    }

    int max_os_runs = (cfg.multitab_only ? 0 : cfg.pdf_count * cfg.runs) + cfg.runs + 1;
    run_os_metrics_t *os_runs = calloc((size_t)max_os_runs, sizeof(run_os_metrics_t));
    if (!os_runs) {
        fclose(pty_log);
        fprintf(stderr, "Out of memory\n");
        return 1;
    }

    char doc_names[64][256];
    for (int p = 0; p < cfg.pdf_count; p++) {
        const char *base = base_name_of(cfg.pdfs[p]);
        int dup_count = 0;
        for (int q = 0; q < cfg.pdf_count; q++) {
            if (strcmp(base, base_name_of(cfg.pdfs[q])) == 0) {
                dup_count++;
            }
        }
        if (dup_count > 1 || strcmp(base, "multitab") == 0 || strcmp(base, "ctrl_c_verify") == 0) {
            snprintf(doc_names[p], sizeof(doc_names[p]), "%d_%.240s", p, base);
        } else {
            snprintf(doc_names[p], sizeof(doc_names[p]), "%.255s", base);
        }
    }

    int os_count = 0;
    bool all_ok = true;

    if (!cfg.multitab_only) {
        for (int p = 0; p < cfg.pdf_count; p++) {
            for (int r = 1; r <= cfg.runs; r++) {
                if (!run_single_pdf(&cfg, r, cfg.pdfs[p], doc_names[p], pty_log, &os_runs[os_count++])) {
                    all_ok = false;
                }
            }
        }
    }

    if (!cfg.single_only) {
        for (int r = 1; r <= cfg.runs; r++) {
            if (!run_multitab(&cfg, r, pty_log, &os_runs[os_count++])) {
                all_ok = false;
            }
        }

        if (!run_ctrl_c_verify(&cfg, 1, pty_log, &os_runs[os_count++])) {
            all_ok = false;
        }
    }

    fclose(pty_log);

    char os_path[PATH_MAX];
    snprintf(os_path, sizeof(os_path), "%s/os_metrics.json", cfg.out_dir);
    write_os_metrics_json(os_path, os_runs, os_count);
    free(os_runs);

    return all_ok ? 0 : 1;
}
