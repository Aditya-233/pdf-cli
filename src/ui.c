#include "pdfcli.h"
#include "trace.h"
#include <errno.h>
#include <string.h>

static int format_tab_label(const tab_t *tab, int index, bool active, char *out, size_t out_sz) {
    char safe[64], trunc[32];
    sanitize_terminal_string(tab->name, safe, sizeof(safe));
    utf8_truncate_by_width(safe, 14, trunc, sizeof(trunc));
    snprintf(out, out_sz, " %d: %s%s ", index + 1, trunc, active ? "*" : "");
    return utf8_str_width(out);
}

void ui_render_top_hud(const tab_t *tabs, int tab_count, int active_tab, int cols) {
    if (tab_count <= 0 || active_tab < 0 || active_tab >= tab_count || cols < 10) return;
    printf("\033[1;1H\033[2m\033[K");

    int cur_col = 1;
    for (int i = 0; i < tab_count && cur_col < cols - 32; i++) {
        bool is_act = (i == active_tab);
        char lbl[64];
        int w = format_tab_label(&tabs[i], i, is_act, lbl, sizeof(lbl));
        if (cur_col + w >= cols - 30) break;
        printf(is_act ? "\033[1;7m%s\033[0m\033[2m" : "\033[0;2m%s\033[0m\033[2m", lbl);
        cur_col += w;
    }

    const tab_t *act = &tabs[active_tab];
    char info[256];
    int len = snprintf(info, sizeof(info), " | Page %d/%d | %d%% | %s%s",
                       tab_active_page(act) + 1, act->page_count, act->zoom_pct,
                       act->fit == FIT_WIDTH ? "Width" : "Page", act->dark ? " | Dark" : "");

    if (act->search_query[0] != '\0' && len > 0 && (size_t)len < sizeof(info)) {
        char safe_q[32], trunc_q[32];
        sanitize_terminal_string(act->search_query, safe_q, sizeof(safe_q));
        utf8_truncate_by_width(safe_q, 20, trunc_q, sizeof(trunc_q));
        if (act->search_hit_count > 0) {
            snprintf(info + len, sizeof(info) - (size_t)len, " | [%zu/%zu] \"%s\"",
                     act->search_hit_idx + 1, act->search_hit_count, trunc_q);
        } else {
            snprintf(info + len, sizeof(info) - (size_t)len, " | [No match] \"%s\"", trunc_q);
        }
    }

    if (cols > utf8_str_width(info)) {
        printf("%s\033[0m", info);
    } else {
        char trunc_info[256];
        utf8_truncate_by_width(info, cols - 1, trunc_info, sizeof(trunc_info));
        printf("%s\033[0m", trunc_info);
    }
}

int ui_find_tab_by_col(const tab_t *tabs, int tab_count, int active_tab, int cols, int col) {
    int cur_col = 1;
    for (int i = 0; i < tab_count && cur_col < cols - 32; i++) {
        char lbl[64];
        int w = format_tab_label(&tabs[i], i, i == active_tab, lbl, sizeof(lbl));
        if (cur_col + w >= cols - 30) break;
        if (col >= cur_col && col < cur_col + w) return i;
        cur_col += w;
    }
    return -1;
}

static void print_bar_row(int row, int cols, const char *bg, const char *lfg, const char *rfg,
                          const char *left, const char *right, const char *short_l, const char *short_r) {
    int lw = utf8_str_width(left), rw = utf8_str_width(right);
    if (lw + rw > cols) {
        left = short_l;
        right = short_r;
        lw = utf8_str_width(left);
        rw = utf8_str_width(right);
    }
    int pad = cols - lw - rw;
    if (pad < 0) pad = 0;
    printf("\033[%d;1H%s%s%s%*s%s%s\033[0m", row, bg, lfg, left, pad, "", rfg, right);
}

void ui_show_toc_modal(tab_t *tabs, int tab_count, int active_tab, bool show_hud) {
    if (tab_count <= 0 || active_tab < 0 || active_tab >= tab_count) return;
    TRACE_SPAN_BEGIN(t_toc_modal);
    tab_t *t = &tabs[active_tab];
    size_t toc_cnt = 0;
    toc_item_t *toc = pdf_get_toc(t->doc, &toc_cnt);
    if (!toc || toc_cnt == 0) {
        pdf_free_toc(toc, toc_cnt);
        TRACE_SPAN_END(t_toc_modal, "ui", "show_toc_modal");
        return;
    }

    int sel = 0, best_p = -1, cur_p = tab_active_page(t);
    for (size_t i = 0; i < toc_cnt; i++) {
        if (toc[i].page <= cur_p && toc[i].page > best_p) {
            best_p = toc[i].page;
            sel = (int)i;
        }
    }

    int offset = 0;
    bool needs_redraw = true, needs_clear = true;

    while (true) {
        int cols = 0, rows = 0;
        term_get_size(&cols, &rows, nullptr, nullptr);
        if (cols < 10) cols = 10;
        if (rows < 3) rows = 3;

        int top = (rows >= 2) ? 2 : 1;
        int bottom = (rows >= 3) ? (rows - 1) : rows;
        int max_v = (bottom - top + 1 > 0) ? (bottom - top + 1) : 1;

        if (sel < 0) sel = 0;
        if (sel >= (int)toc_cnt) sel = (int)toc_cnt - 1;
        if (sel < offset) offset = sel;
        if (sel >= offset + max_v) offset = sel - max_v + 1;
        if (offset + max_v > (int)toc_cnt) offset = (int)toc_cnt - max_v;
        if (offset < 0) offset = 0;

        if (needs_redraw) {
            bool d = t->dark;
            const char *hdr_bg = d ? "\033[48;2;34;34;37m" : "\033[48;2;230;232;236m";
            const char *hdr_fg = d ? "\033[1;38;2;255;255;255m" : "\033[1;38;2;20;20;20m";
            const char *hdr_hi = d ? "\033[0;38;2;160;160;165m" : "\033[0;38;2;85;85;90m";
            const char *n_bg   = d ? "\033[48;2;18;18;18m" : "\033[48;2;255;255;255m";
            const char *n_fg   = d ? "\033[38;2;230;230;230m" : "\033[38;2;24;24;24m";
            const char *n_pg   = d ? "\033[38;2;140;140;140m" : "\033[38;2;110;110;110m";
            const char *s_bg   = d ? "\033[48;2;42;72;118m" : "\033[48;2;30;95;185m";
            const char *s_pg   = d ? "\033[1;38;2;190;220;255m" : "\033[1;38;2;220;235;255m";
            const char *f_bg   = d ? "\033[48;2;26;26;29m" : "\033[48;2;236;238;242m";
            const char *f_fg   = d ? "\033[38;2;210;210;215m" : "\033[38;2;50;50;55m";
            const char *f_hi   = d ? "\033[38;2;140;140;145m" : "\033[38;2;100;100;105m";

            term_sync_begin();
            if (needs_clear) {
                printf("\033]11;%s\007\033[2J\033[H", d ? "#000000" : "#ffffff");
                needs_clear = false;
            }

            if (rows >= 2) {
                char hl[128];
                snprintf(hl, sizeof(hl), "  Table of Contents (%zu items)", toc_cnt);
                print_bar_row(1, cols, hdr_bg, hdr_fg, hdr_hi,
                              hl, "Enter: Jump | Esc/q: Cancel  ", "  Table of Contents", "Esc: Cancel  ");
            }

            for (int i = 0; i < max_v; i++) {
                int idx = offset + i;
                printf("\033[%d;1H", top + i);
                if (idx >= (int)toc_cnt) {
                    printf("%s%*s\033[0m", n_bg, cols, "");
                    continue;
                }
                bool is_sel = (idx == sel);
                int indent = (toc[idx].level - 1) * 2;
                if (indent < 0) indent = 0;
                if (indent > 16) indent = 16;

                char pbuf[32], safe_t[512], trunc_t[512];
                snprintf(pbuf, sizeof(pbuf), " (p. %d)  ", toc[idx].page + 1);
                int plen = utf8_str_width(pbuf);
                int avail = cols - 3 - indent - plen;
                if (avail < 0) avail = 0;

                sanitize_terminal_string(toc[idx].title, safe_t, sizeof(safe_t));
                utf8_truncate_by_width(safe_t, avail, trunc_t, sizeof(trunc_t));
                int rpad = cols - 3 - indent - utf8_str_width(trunc_t) - plen;
                if (rpad < 0) rpad = 0;

                printf("%s%s%s%*s%s%*s%s%s\033[0m",
                       is_sel ? s_bg : n_bg, is_sel ? "\033[1;38;2;255;255;255m" : n_fg,
                       is_sel ? " > " : "   ", indent, "", trunc_t, rpad, "",
                       is_sel ? s_pg : n_pg, pbuf);
            }

            if (rows >= 3) {
                char fl[128], sl[64];
                int pct = (toc_cnt > 1) ? (int)((double)sel / (double)(toc_cnt - 1) * 100.0 + 0.5) : 100;
                snprintf(fl, sizeof(fl), "  Item %d of %zu (%d%%)", sel + 1, toc_cnt, pct);
                snprintf(sl, sizeof(sl), "  %d/%zu", sel + 1, toc_cnt);
                print_bar_row(rows, cols, f_bg, f_fg, f_hi,
                              fl, "j/k, Wheel: Select | PgUp/PgDn: Scroll  ", sl, "Enter: Jump  ");
            }
            term_sync_end();
            needs_redraw = false;
        }

        int mcol = 0, mrow = 0;
        int k = term_read_key(500, &mcol, &mrow);
        if (k == KEY_NONE) continue;
        if (k == KEY_EOF || k == 'q' || k == 't' || k == 'T' || k == KEY_ESC || k == KEY_CTRL_C) break;

        switch (k) {
            case 'j': case KEY_DOWN: case KEY_WHEEL_DOWN:
                if (sel < (int)toc_cnt - 1) { sel++; needs_redraw = true; }
                break;
            case 'k': case KEY_UP: case KEY_WHEEL_UP:
                if (sel > 0) { sel--; needs_redraw = true; }
                break;
            case KEY_PGDN: case ' ': case 'd':
                sel = (sel + max_v < (int)toc_cnt) ? (sel + max_v) : (int)toc_cnt - 1;
                needs_redraw = true;
                break;
            case KEY_PGUP: case 'u':
                sel = (sel >= max_v) ? (sel - max_v) : 0;
                needs_redraw = true;
                break;
            case KEY_HOME: case 'g': sel = 0; needs_redraw = true; break;
            case KEY_END: case 'G': sel = (int)toc_cnt - 1; needs_redraw = true; break;
            case 'D': t->dark = !t->dark; needs_clear = needs_redraw = true; break;
            case 'r': needs_clear = needs_redraw = true; break;
            case KEY_MOUSE_LEFT:
                if (mrow >= top && mrow <= bottom) {
                    int clicked = offset + (mrow - top);
                    if (clicked >= 0 && clicked < (int)toc_cnt) {
                        if (clicked == sel) {
                            int p = toc[sel].page;
                            if (p >= 0 && p < t->page_count && t->page_y) tab_set_scroll(t, t->page_y[p]);
                            goto done;
                        }
                        sel = clicked;
                        needs_redraw = true;
                    }
                } else if (mrow == 1 && rows >= 2 && mcol > cols - 16) {
                    goto done;
                }
                break;
            case '\r': case '\n': {
                int p = toc[sel].page;
                if (p >= 0 && p < t->page_count && t->page_y) tab_set_scroll(t, t->page_y[p]);
                goto done;
            }
            default: break;
        }
    }

done:
    term_sync_begin();
    printf("\033[2J\033[H");
    term_sync_end();
    pdf_free_toc(toc, toc_cnt);
    app_render_frame(tabs, tab_count, active_tab, show_hud);
    TRACE_SPAN_END(t_toc_modal, "ui", "show_toc_modal");
}

static bool prompt_input(const char *prompt, char *buf, size_t maxlen) {
    if (!prompt || !buf || maxlen == 0) return false;
    int rows = 0;
    term_get_size(nullptr, &rows, nullptr, nullptr);
    if (rows < 1) rows = 24;

    size_t len = 0;
    buf[0] = '\0';
    fputs("\033[?25h", stdout);

    bool submitted = false;
    while (true) {
        printf("\033[%d;1H\033[7m %s%s \033[0m\033[K", rows, prompt, buf);
        fflush(stdout);

        int ch = term_read_key(500, nullptr, nullptr);
        if (ch == KEY_NONE) continue;
        if (ch == KEY_RESIZE) {
            term_get_size(nullptr, &rows, nullptr, nullptr);
            if (rows < 1) rows = 24;
            continue;
        }
        if (ch == KEY_EOF || ch == KEY_ESC || ch == KEY_CTRL_C) { buf[0] = '\0'; break; }
        if (ch == '\r' || ch == '\n') { submitted = true; break; }

        if ((ch == 127 || ch == 8) && len > 0) {
            size_t i = len;
            while (i > 0 && ((unsigned char)buf[i - 1] & 0xC0) == 0x80) i--;
            if (i > 0) i--;
            len = i;
            buf[len] = '\0';
        } else if (ch >= 32 && ch <= 126 && len + 1 < maxlen) {
            buf[len++] = (char)ch;
            buf[len] = '\0';
        } else if (ch >= 0xC2 && ch <= 0xF4) {
            int need = (ch < 0xE0) ? 1 : ((ch < 0xF0) ? 2 : 3);
            if (len + (size_t)need + 1 < maxlen) {
                char seq[4] = { (char)ch, 0, 0, 0 };
                bool valid = true;
                for (int b = 1; b <= need; b++) {
                    int cb = term_read_key(25, nullptr, nullptr);
                    if (cb >= 0x80 && cb <= 0xBF) seq[b] = (char)cb;
                    else { valid = false; break; }
                }
                if (valid) {
                    for (int b = 0; b <= need; b++) buf[len++] = seq[b];
                    buf[len] = '\0';
                }
            }
        }
    }

    fputs("\033[?25l", stdout);
    fflush(stdout);
    return submitted;
}

void ui_show_search_prompt(tab_t *tabs, int tab_count, int active_tab, bool show_hud) {
    TRACE_SPAN_BEGIN(t_search_prompt);
    tab_t *t = &tabs[active_tab];
    char query[64] = {0};
    if (prompt_input("Search:", query, sizeof(query))) {
        pdf_free_search(t->search_hits);
        t->search_hits = nullptr;
        t->search_hit_count = 0;
        t->search_hit_idx = 0;

        if (query[0] == '\0') {
            t->search_query[0] = '\0';
        } else {
            char safe_q[sizeof(t->search_query)];
            sanitize_terminal_string(query, safe_q, sizeof(safe_q));
            snprintf(t->search_query, sizeof(t->search_query), "%s", safe_q);

            search_status_t status = SEARCH_OK;
            t->search_hits = pdf_search_text(t->doc, query, &t->search_hit_count, &status);
            if (t->search_hit_count > 0) {
                int cur_p = tab_active_page(t);
                for (size_t i = 0; i < t->search_hit_count; i++) {
                    if (t->search_hits[i].page >= cur_p) { t->search_hit_idx = i; break; }
                }
                int cols = 0, rows = 0, px_w = 0, px_h = 0;
                term_get_size(&cols, &rows, &px_w, &px_h);
                int crows = rows - (show_hud ? 1 : 0);
                if (crows < 1) crows = 1;
                int ch = (int)((double)crows * ((double)px_h / (rows > 0 ? rows : 24)) + 0.5);
                tab_scroll_to_hit(t, t->search_hit_idx, px_w, ch);
            }
        }
    }
    app_render_frame(tabs, tab_count, active_tab, show_hud);
    TRACE_SPAN_END(t_search_prompt, "ui", "show_search_prompt");
}

void ui_show_page_jump_prompt(tab_t *tabs, int tab_count, int active_tab, bool show_hud) {
    TRACE_SPAN_BEGIN(t_jump_prompt);
    tab_t *t = &tabs[active_tab];
    char num[16] = {0}, prompt[32];
    snprintf(prompt, sizeof(prompt), "Go to page (1-%d):", t->page_count);
    if (prompt_input(prompt, num, sizeof(num)) && num[0] != '\0') {
        errno = 0;
        char *endptr = nullptr;
        long p = strtol(num, &endptr, 10);
        if (errno == 0 && endptr != num && *endptr == '\0' && p >= 1 && p <= t->page_count && t->page_y) {
            tab_set_scroll(t, t->page_y[p - 1]);
        }
    }
    app_render_frame(tabs, tab_count, active_tab, show_hud);
    TRACE_SPAN_END(t_jump_prompt, "ui", "show_page_jump_prompt");
}
