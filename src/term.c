#include "pdfcli.h"
#include "trace.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static const char TERM_CLEANUP_SEQ[] = "\033]111\007\033[?2026l\033[?7h\033[?1006l\033[?1000l\033[?25h\033[?1049l";
static const char TERM_REINIT_SEQ[]  = "\033[?1049h\033[?7l\033[?25l\033[?1000h\033[?1006h";

static struct termios s_orig_termios;
static volatile sig_atomic_t s_raw_active = 0, s_resized = 0, s_suspended = 0, s_needs_reenter = 0;

#define IN_BUF_CAP 1024
static unsigned char s_in_buf[IN_BUF_CAP];
static size_t s_in_len = 0;

static void in_buf_consume(size_t n) {
    if (n >= s_in_len) s_in_len = 0;
    else { memmove(s_in_buf, s_in_buf + n, s_in_len - n); s_in_len -= n; }
}

static struct termios make_raw_termios(struct termios base) {
    base.c_iflag &= (tcflag_t)~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    base.c_oflag &= (tcflag_t)~OPOST;
    base.c_cflag |= CS8;
    base.c_lflag &= (tcflag_t)~(ECHO | ICANON | IEXTEN | ISIG);
    base.c_cc[VMIN] = 0;
    base.c_cc[VTIME] = 0;
    return base;
}

static void on_sigwinch(int sig) { (void)sig; s_resized = 1; }

static void restore_and_reraise(int sig, bool suspend) {
    if (s_raw_active) {
        (void)write(STDOUT_FILENO, TERM_CLEANUP_SEQ, sizeof(TERM_CLEANUP_SEQ) - 1);
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &s_orig_termios);
        s_raw_active = 0;
        if (suspend) s_suspended = 1;
    }
    struct sigaction sa = { .sa_handler = SIG_DFL };
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, nullptr);
    raise(sig);
}

static void on_term_signal(int sig) { restore_and_reraise(sig, false); }
static void on_sigtstp(int sig) { restore_and_reraise(sig, true); }
static void on_sigcont(int sig) { (void)sig; if (s_suspended) { s_suspended = 0; s_needs_reenter = 1; s_resized = 1; } }

static void block_term_signals(sigset_t *oldset) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT); sigaddset(&set, SIGTERM); sigaddset(&set, SIGHUP);
    sigaddset(&set, SIGWINCH); sigaddset(&set, SIGTSTP);
    sigprocmask(SIG_BLOCK, &set, oldset);
}

bool term_enter_raw(void) {
    if (s_raw_active) return true;
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return false;

    sigset_t oldset;
    block_term_signals(&oldset);
    if (tcgetattr(STDIN_FILENO, &s_orig_termios) < 0) { sigprocmask(SIG_SETMASK, &oldset, nullptr); return false; }

    struct termios raw = make_raw_termios(s_orig_termios);
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) < 0) { sigprocmask(SIG_SETMASK, &oldset, nullptr); return false; }

    const char init_seq[] = "\033[?1049h\033[?7l\033[?25l\033[?1000h\033[?1006h\033]11;#181818\007";
    (void)write(STDOUT_FILENO, init_seq, sizeof(init_seq) - 1);

    struct sigaction sa = {0};
    sa.sa_handler = on_term_signal;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGINT); sigaddset(&sa.sa_mask, SIGTERM); sigaddset(&sa.sa_mask, SIGHUP);
    sigaction(SIGINT, &sa, nullptr); sigaction(SIGTERM, &sa, nullptr); sigaction(SIGHUP, &sa, nullptr);

    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_sigwinch; sa.sa_flags = SA_RESTART; sigaction(SIGWINCH, &sa, nullptr);
    sa.sa_handler = on_sigtstp;  sa.sa_flags = 0;          sigaction(SIGTSTP, &sa, nullptr);
    sa.sa_handler = on_sigcont;  sa.sa_flags = SA_RESTART; sigaction(SIGCONT, &sa, nullptr);

    s_raw_active = 1;
    sigprocmask(SIG_SETMASK, &oldset, nullptr);
    return true;
}

void term_restore(void) {
    if (!s_raw_active) return;
    sigset_t oldset;
    block_term_signals(&oldset);
    (void)write(STDOUT_FILENO, TERM_CLEANUP_SEQ, sizeof(TERM_CLEANUP_SEQ) - 1);
    (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &s_orig_termios);
    s_raw_active = 0;
    sigprocmask(SIG_SETMASK, &oldset, nullptr);
}

void term_sync_begin(void) { fputs("\033[?2026h", stdout); }
void term_sync_end(void) { fputs("\033[?2026l", stdout); fflush(stdout); }

void term_get_size(int *cols, int *rows, int *px_w, int *px_h) {
    TRACE_SPAN_BEGIN(t_size);
    struct winsize ws = {0};
    int c = 80, r = 24, pw = 720, ph = 432;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        c = ws.ws_col; r = ws.ws_row;
        pw = ws.ws_xpixel > 0 ? (int)ws.ws_xpixel : ((int)ws.ws_col * 9);
        ph = ws.ws_ypixel > 0 ? (int)ws.ws_ypixel : ((int)ws.ws_row * 18);
    }
    if (cols) *cols = c;
    if (rows) *rows = r;
    if (px_w) *px_w = pw;
    if (px_h) *px_h = ph;
    TRACE_SPAN_END(t_size, "term", "term.get_size", "\"cols\":%d,\"rows\":%d,\"px_w\":%d,\"px_h\":%d", c, r, pw, ph);
}

static int fill_in_buf(int timeout_ms) {
    if (s_in_len >= sizeof(s_in_buf)) return 1;
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
    int ret = poll(&pfd, 1, timeout_ms);
    if (ret < 0) return (errno == EINTR) ? 0 : -1;
    if (ret == 0) return 0;
    if (pfd.revents & POLLIN) {
        ssize_t n = read(STDIN_FILENO, s_in_buf + s_in_len, sizeof(s_in_buf) - s_in_len);
        if (n > 0) { s_in_len += (size_t)n; return 1; }
        return (n < 0 && errno == EINTR) ? 0 : -1;
    }
    return (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) ? -1 : 0;
}

static int map_ctrl_key(int k) {
    if (k >= '1' && k <= '9') return KEY_CTRL_1 + (k - '1');
    if (k == '0' || k == 48) return KEY_CTRL_0;
    if (k == 9 || k == '\t') return KEY_CTRL_TAB;
    if (k == 'w' || k == 'W') return KEY_CTRL_W;
    return KEY_NONE;
}

static int term_read_key_impl(int timeout_ms, int *mouse_col, int *mouse_row) {
    if (s_needs_reenter) {
        s_needs_reenter = 0;
        struct termios raw = make_raw_termios(s_orig_termios);
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &raw);
        (void)write(STDOUT_FILENO, TERM_REINIT_SEQ, sizeof(TERM_REINIT_SEQ) - 1);
        s_raw_active = 1;
    }
    if (s_resized) { s_resized = 0; return KEY_RESIZE; }

    if (s_in_len == 0) {
        if (fill_in_buf(timeout_ms) < 0) return KEY_EOF;
        if (s_in_len == 0) return KEY_NONE;
    }
    if (s_in_buf[0] != '\033') { int ch = (int)s_in_buf[0]; in_buf_consume(1); return ch; }

    if (s_in_len == 1) {
        if (fill_in_buf(25) < 0) return KEY_EOF;
        if (s_in_len == 1) { in_buf_consume(1); return KEY_ESC; }
    }
    if (s_in_buf[1] >= '1' && s_in_buf[1] <= '9') { int k = KEY_CTRL_1 + (s_in_buf[1] - '1'); in_buf_consume(2); return k; }
    if (s_in_buf[1] == '0') { in_buf_consume(2); return KEY_CTRL_0; }

    if (s_in_buf[1] == 'O') {
        if (s_in_len < 3) fill_in_buf(25);
        if (s_in_len < 3) { in_buf_consume(s_in_len); return KEY_NONE; }
        char c = (char)s_in_buf[2];
        in_buf_consume(3);
        switch (c) {
            case 'H': return KEY_HOME; case 'F': return KEY_END;
            case 'A': return KEY_UP;   case 'B': return KEY_DOWN;
            case 'C': return KEY_RIGHT; case 'D': return KEY_LEFT;
            default: return KEY_NONE;
        }
    }

    if (s_in_buf[1] == '[' && s_in_len >= 3 && s_in_buf[2] == 'M') {
        while (s_in_len < 6 && fill_in_buf(25) > 0) {}
        if (s_in_len < 6) { in_buf_consume(s_in_len); return KEY_NONE; }
        int btn = (unsigned char)s_in_buf[3] - 32;
        int col = (unsigned char)s_in_buf[4] - 32;
        int row = (unsigned char)s_in_buf[5] - 32;
        in_buf_consume(6);
        if (col >= 1 && col <= 4096 && row >= 1 && row <= 4096) {
            if (mouse_col) *mouse_col = col;
            if (mouse_row) *mouse_row = row;
            int bc = btn & 0x43;
            if (bc == 64) return KEY_WHEEL_UP;
            if (bc == 65) return KEY_WHEEL_DOWN;
            if (bc == 0)  return KEY_MOUSE_LEFT;
        }
        return KEY_NONE;
    }

    if (s_in_buf[1] == '[') {
        size_t term_pos = 0;
        for (int tries = 0; tries < 4; tries++) {
            for (size_t i = 2; i < s_in_len; i++) {
                if (s_in_buf[i] >= 0x40 && s_in_buf[i] <= 0x7E) { term_pos = i; break; }
            }
            if (term_pos > 0 || s_in_len >= sizeof(s_in_buf) || fill_in_buf(25) <= 0) break;
        }
        if (term_pos == 0) {
            if (s_in_len > 1) { in_buf_consume(s_in_len); return KEY_NONE; }
            in_buf_consume(1); return KEY_ESC;
        }

        char seq[128];
        size_t seq_len = (term_pos + 1 < sizeof(seq)) ? (term_pos + 1) : (sizeof(seq) - 1);
        memcpy(seq, s_in_buf, seq_len); seq[seq_len] = '\0';
        in_buf_consume(term_pos + 1);

        if (seq[2] == '<') {
            int btn = 0, col = 0, row = 0; char type = 0;
            if (sscanf(seq + 3, "%d;%d;%d%c", &btn, &col, &row, &type) >= 4 &&
                col >= 1 && col <= 4096 && row >= 1 && row <= 4096 && btn >= 0 && btn <= 255 && type == 'M') {
                if (mouse_col) *mouse_col = col;
                if (mouse_row) *mouse_row = row;
                int bc = btn & ~0x1C;
                if (bc == 64) return KEY_WHEEL_UP;
                if (bc == 65) return KEY_WHEEL_DOWN;
                if (bc == 0)  return KEY_MOUSE_LEFT;
            }
            return KEY_NONE;
        }

        char fin = seq[seq_len - 1];
        if (seq_len == 3) {
            switch (fin) {
                case 'A': return KEY_UP;   case 'B': return KEY_DOWN;
                case 'C': return KEY_RIGHT; case 'D': return KEY_LEFT;
                case 'H': return KEY_HOME; case 'F': return KEY_END;
                case 'Z': return KEY_CTRL_SHIFT_TAB;
                default: break;
            }
        }
        if (fin == '~' && seq_len == 4) {
            switch (seq[2]) {
                case '1': return KEY_HOME; case '4': return KEY_END;
                case '5': return KEY_PGUP; case '6': return KEY_PGDN;
                default: break;
            }
        }

        int p1 = 0, p2 = 0, p3 = 0;
        int m = sscanf(seq + 2, "%d;%d;%d", &p1, &p2, &p3);
        if (fin == 'u' && m >= 2) {
            if (p2 == 5) {
                if (p1 == 5 || p1 == 53) return KEY_PGUP;
                if (p1 == 6 || p1 == 54) return KEY_PGDN;
                return map_ctrl_key(p1);
            }
            if (p2 == 6 && (p1 == 9 || p1 == '\t')) return KEY_CTRL_SHIFT_TAB;
        } else if (fin == '~' && m == 3 && p1 == 27 && p2 == 5) {
            return map_ctrl_key(p3);
        } else if (fin == '~' && m >= 2 && p2 == 5) {
            if (p1 == 5) return KEY_PGUP;
            if (p1 == 6) return KEY_PGDN;
            return map_ctrl_key(p1);
        } else if (fin == 'I' && m >= 2 && p1 == 1) {
            if (p2 == 5) return KEY_CTRL_TAB;
            if (p2 == 6) return KEY_CTRL_SHIFT_TAB;
        }
        return KEY_NONE;
    }

    in_buf_consume(1);
    return KEY_NONE;
}

int term_read_key(int timeout_ms, int *mouse_col, int *mouse_row) {
    TRACE_SPAN_BEGIN(t_key);
    int key = term_read_key_impl(timeout_ms, mouse_col, mouse_row);
    TRACE_SPAN_END(t_key, "term", "term.read_key", "\"key\":%d", key);
    return key;
}
