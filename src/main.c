#include "pdfcli.h"
#include "trace.h"
#include <malloc.h>
#include <math.h>
#include <string.h>

typedef struct {
    double scale;
    int px_w;
    int px_h;
    int slice_w;
    int sx;
    int dst_x;
    int64_t page_y0;
} page_geom_t;

static const char *get_base_name(const char *path) {
    if (!path) return "document.pdf";
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static int calc_content_h_px(int rows, int px_h, bool show_hud) {
    int crows = rows - (show_hud ? 1 : 0);
    if (crows < 1) crows = 1;
    int ch = (int)((double)crows * ((double)px_h / (rows > 0 ? rows : 24)) + 0.5);
    if (ch < 1) ch = 1;
    if (ch > 16384) ch = 16384;
    return ch;
}

static void ensure_page_bounds(tab_t *t, int page) {
    if (!t || page < 0 || page >= t->page_count) return;
    if (t->page_pw[page] > 0.0f && t->page_ph[page] > 0.0f) return;

    fz_rect b = pdf_page_bounds(t->doc, page);
    float w = b.x1 - b.x0, h = b.y1 - b.y0;
    if (w < 1.0f || w > 50000.0f) w = 612.0f;
    if (h < 1.0f || h > 50000.0f) h = 792.0f;
    if (t->page_pw[page] != w || t->page_ph[page] != h) t->layout_dirty = true;
    t->page_pw[page] = w;
    t->page_ph[page] = h;
}

static page_geom_t compute_page_geom(const tab_t *t, int page, int vp_w, int vp_h) {
    float pw = (t->page_pw && t->page_pw[page] > 0.0f) ? t->page_pw[page] : 612.0f;
    float ph = (t->page_ph && t->page_ph[page] > 0.0f) ? t->page_ph[page] : 792.0f;
    double zoom = (double)t->zoom_pct / 100.0;
    double scale = (t->fit == FIT_WIDTH)
                       ? ((double)vp_w / (double)pw) * zoom
                       : fmin((double)vp_w / (double)pw, (double)vp_h / (double)ph) * zoom;

    page_geom_t g = {0};
    g.scale = scale;
    g.px_w = checked_scale_to_int((double)pw, scale, 1, 1000000);
    g.px_h = checked_scale_to_int((double)ph, scale, 1, 1000000);
    g.slice_w = (g.px_w <= vp_w) ? g.px_w : vp_w;
    if (g.px_w <= vp_w) {
        g.dst_x = (vp_w - g.px_w) / 2;
        g.sx = 0;
    } else {
        int sx = (int)t->virtual_x;
        if (sx + g.slice_w > g.px_w) sx = g.px_w - g.slice_w;
        if (sx < 0) sx = 0;
        g.sx = sx;
        g.dst_x = 0;
    }
    int64_t y0 = t->page_y ? t->page_y[page] : 0;
    g.page_y0 = (t->fit != FIT_WIDTH && g.px_h < vp_h) ? (y0 + (vp_h - g.px_h) / 2) : y0;
    return g;
}

void tab_set_scroll(tab_t *t, int64_t y) {
    if (!t) return;
    if (y > t->max_scroll) y = t->max_scroll;
    if (y < 0) y = 0;
    t->virtual_y = y;
}

int tab_active_page(const tab_t *t) {
    if (!t || !t->page_y || !t->page_h || t->page_count <= 0) return 0;
    int64_t v_top = t->virtual_y;
    int64_t v_bot = v_top + (t->last_h > 0 ? t->last_h : 600);
    int best = 0;
    int64_t max_vis = -1;
    for (int i = 0; i < t->page_count; i++) {
        int64_t p_top = t->page_y[i], p_bot = p_top + t->page_h[i];
        if (p_bot <= v_top) continue;
        if (p_top >= v_bot) break;
        int64_t vis = ((p_bot < v_bot) ? p_bot : v_bot) - ((p_top > v_top) ? p_top : v_top);
        if (vis > max_vis) { max_vis = vis; best = i; }
    }
    return best;
}

static int find_first_visible_page(const tab_t *t, int64_t vy) {
    if (!t || !t->page_y || !t->page_h || t->page_count <= 0) return 0;
    int low = 0, high = t->page_count - 1, ans = 0;
    while (low <= high) {
        int mid = low + (high - low) / 2;
        if (t->page_y[mid] + t->page_h[mid] > vy) { ans = mid; high = mid - 1; }
        else low = mid + 1;
    }
    return ans;
}

static void step_page(tab_t *t, int dir) {
    if (!t || !t->page_y || t->page_count <= 0) return;
    if (dir > 0) {
        for (int i = 0; i < t->page_count; i++) {
            if (t->page_y[i] > t->virtual_y + 10) { tab_set_scroll(t, t->page_y[i]); return; }
        }
        tab_set_scroll(t, t->max_scroll);
    } else {
        for (int i = t->page_count - 1; i >= 0; i--) {
            if (t->page_y[i] < t->virtual_y - 10) { tab_set_scroll(t, t->page_y[i]); return; }
        }
        tab_set_scroll(t, 0);
    }
}

static bool update_tab_layout(tab_t *t, int total_w, int content_h) {
    if (!t || t->page_count <= 0 || total_w <= 0 || content_h <= 0) return false;

    if (!t->layout_dirty && t->page_y && t->page_h && t->last_w == total_w &&
        t->last_h == content_h && t->last_zoom_pct == t->zoom_pct && t->last_fit == t->fit) {
        tab_set_scroll(t, t->virtual_y);
        return true;
    }
    t->layout_dirty = false;

    if (!t->page_y || !t->page_h) {
        int64_t *ny = (int64_t *)malloc(sizeof(int64_t) * (size_t)t->page_count);
        int *nh = (int *)malloc(sizeof(int) * (size_t)t->page_count);
        if (!ny || !nh) { free(ny); free(nh); return false; }
        t->page_y = ny;
        t->page_h = nh;
        t->last_w = t->last_h = 0;
    }

    int cur_p = 0;
    double rel_off = 0.0;
    bool has_prev = (t->last_w > 0 && t->last_h > 0 && t->page_h[0] > 0);
    if (has_prev) {
        cur_p = find_first_visible_page(t, t->virtual_y);
        if (t->page_h[cur_p] > 0) {
            rel_off = (double)(t->virtual_y - t->page_y[cur_p]) / (double)t->page_h[cur_p];
            if (rel_off < 0.0) rel_off = 0.0;
            if (rel_off > 1.0) rel_off = 1.0;
        }
    }

    ensure_page_bounds(t, 0);
    float def_pw = (t->page_pw && t->page_pw[0] > 0.0f) ? t->page_pw[0] : 612.0f;
    float def_ph = (t->page_ph && t->page_ph[0] > 0.0f) ? t->page_ph[0] : 792.0f;
    double zoom = (double)t->zoom_pct / 100.0;

    int64_t cur_y = 0;
    int max_pw = 0;
    for (int i = 0; i < t->page_count; i++) {
        float pw = (t->page_pw && t->page_pw[i] > 0.0f) ? t->page_pw[i] : def_pw;
        float ph = (t->page_ph && t->page_ph[i] > 0.0f) ? t->page_ph[i] : def_ph;
        double scale = (t->fit == FIT_WIDTH)
                           ? ((double)total_w / (double)pw) * zoom
                           : fmin((double)total_w / (double)pw, (double)content_h / (double)ph) * zoom;
        int ph_px = checked_scale_to_int((double)ph, scale, 1, 1000000);
        int pw_px = checked_scale_to_int((double)pw, scale, 1, 1000000);
        if (pw_px > max_pw) max_pw = pw_px;

        t->page_y[i] = cur_y;
        int slot = (t->fit == FIT_WIDTH || ph_px >= content_h) ? ph_px : content_h;
        t->page_h[i] = slot;
        cur_y += slot;
        if (i < t->page_count - 1 && (t->fit == FIT_WIDTH || ph_px >= content_h)) cur_y += 12;
    }

    t->total_h = cur_y;
    t->max_scroll = (cur_y > content_h) ? (cur_y - content_h) : 0;
    t->max_scroll_x = (max_pw > total_w) ? (max_pw - total_w) : 0;

    if (has_prev) {
        t->virtual_y = (t->fit != t->last_fit)
                           ? t->page_y[cur_p]
                           : (t->page_y[cur_p] + (int64_t)(rel_off * (double)t->page_h[cur_p] + 0.5));
    }
    tab_set_scroll(t, t->virtual_y);
    if (t->virtual_x > t->max_scroll_x) t->virtual_x = t->max_scroll_x;
    if (t->virtual_x < 0) t->virtual_x = 0;

    t->last_w = total_w;
    t->last_h = content_h;
    t->last_zoom_pct = t->zoom_pct;
    t->last_fit = t->fit;
    return true;
}

static fz_pixmap *s_vpix = nullptr;
static int s_vpix_w = 0, s_vpix_h = 0;
static fz_context *s_vpix_ctx = nullptr;

static void main_free_buffers(void) {
    if (s_vpix && s_vpix_ctx) {
        fz_drop_pixmap(s_vpix_ctx, s_vpix);
        s_vpix = nullptr;
        s_vpix_w = s_vpix_h = 0;
        s_vpix_ctx = nullptr;
    }
}

static void draw_search_highlights(fz_pixmap *vpix, const tab_t *t, int px_w, int content_h_px) {
    if (!vpix || !vpix->samples || !t || !t->search_hits || t->search_hit_count == 0) return;

    for (size_t h = 0; h < t->search_hit_count; h++) {
        int p = t->search_hits[h].page;
        if (p < 0 || p >= t->page_count) continue;
        int64_t y0 = t->page_y[p], y1 = y0 + t->page_h[p];
        if (y1 <= t->virtual_y || y0 >= t->virtual_y + content_h_px) continue;

        page_geom_t g = compute_page_geom(t, p, px_w, content_h_px);
        fz_rect hr = t->search_hits[h].rect;
        int bx0 = g.dst_x + (int)((double)hr.x0 * g.scale) - g.sx;
        int bx1 = g.dst_x + (int)((double)hr.x1 * g.scale + 0.999) - g.sx;
        int by0 = (int)(g.page_y0 + (int64_t)((double)hr.y0 * g.scale) - t->virtual_y);
        int by1 = (int)(g.page_y0 + (int64_t)((double)hr.y1 * g.scale + 0.999) - t->virtual_y);

        if (bx0 < 0) bx0 = 0;
        if (bx1 > vpix->w) bx1 = vpix->w;
        if (by0 < 0) by0 = 0;
        if (by1 > vpix->h) by1 = vpix->h;
        if (bx1 <= bx0 || by1 <= by0) continue;

        bool active = (h == t->search_hit_idx);
        unsigned char hr_c = active ? 255 : 220, hg_c = active ? 215 : 180;
        for (int y = by0; y < by1; y++) {
            unsigned char *row = vpix->samples + (size_t)y * (size_t)vpix->stride;
            for (int x = bx0; x < bx1; x++) {
                if (active && (y <= by0 + 1 || y >= by1 - 2 || x <= bx0 + 1 || x >= bx1 - 2)) {
                    row[x * 3 + 0] = 255; row[x * 3 + 1] = 69; row[x * 3 + 2] = 0;
                } else {
                    row[x * 3 + 0] = (unsigned char)((row[x * 3 + 0] + hr_c) >> 1);
                    row[x * 3 + 1] = (unsigned char)((row[x * 3 + 1] + hg_c) >> 1);
                    row[x * 3 + 2] = (unsigned char)(row[x * 3 + 2] >> 1);
                }
            }
        }
    }
}

void tab_scroll_to_hit(tab_t *t, size_t hit_idx, int px_w, int content_h_px) {
    if (!t || !t->search_hits || hit_idx >= t->search_hit_count || !t->page_y || !t->page_h) return;
    int p = t->search_hits[hit_idx].page;
    if (p < 0 || p >= t->page_count) return;
    ensure_page_bounds(t, p);
    page_geom_t g = compute_page_geom(t, p, px_w, content_h_px);
    fz_rect r = t->search_hits[hit_idx].rect;
    int64_t mid_y = g.page_y0 + (int64_t)(((double)r.y0 + (double)r.y1) * 0.5 * g.scale);
    tab_set_scroll(t, mid_y - content_h_px / 2);

    if (g.px_w > px_w) {
        int64_t vx = (int64_t)(((double)r.x0 + (double)r.x1) * 0.5 * g.scale) - px_w / 2;
        if (vx < 0) vx = 0;
        if (vx > t->max_scroll_x) vx = t->max_scroll_x;
        t->virtual_x = vx;
    }
}

void app_render_frame(tab_t *tabs, int tab_count, int active_tab, bool show_hud) {
    if (tab_count <= 0 || active_tab < 0 || active_tab >= tab_count) return;
    TRACE_SPAN_BEGIN(t_frame);
    tab_t *t = &tabs[active_tab];

    int cols = 0, rows = 0, px_w = 0, px_h = 0;
    term_get_size(&cols, &rows, &px_w, &px_h);
    if (cols < 10 || rows < 3) {
        printf("\033[1;1HTerminal too small (min 10x3)");
        fflush(stdout);
        TRACE_SPAN_END(t_frame, "render", "render.frame");
        return;
    }
    if (px_w > 16384) px_w = 16384;
    int content_h_px = calc_content_h_px(rows, px_h, show_hud);

    TRACE_SPAN_BEGIN(t_layout);
    bool layout_ok = update_tab_layout(t, px_w, content_h_px);
    TRACE_SPAN_END(t_layout, "layout", "layout.update_tab");
    if (!layout_ok || !t->page_y || !t->page_h) {
        TRACE_SPAN_END(t_frame, "render", "render.frame");
        return;
    }

    term_sync_begin();
    printf("\033]11;%s\007", t->dark ? "#000000" : "#181818");

    fz_context *ctx = t->doc->ctx;
    TRACE_SPAN_BEGIN(t_valloc);
    if (!s_vpix || s_vpix_w != px_w || s_vpix_h != content_h_px || s_vpix_ctx != ctx) {
        main_free_buffers();
        fz_try(ctx) {
            s_vpix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), fz_make_irect(0, 0, px_w, content_h_px), nullptr, 0);
            s_vpix_w = px_w; s_vpix_h = content_h_px; s_vpix_ctx = ctx;
        } fz_catch(ctx) {
            s_vpix = nullptr; s_vpix_w = s_vpix_h = 0; s_vpix_ctx = nullptr;
        }
    }
    TRACE_SPAN_END(t_valloc, "render", "render.vpix_alloc");

    if (s_vpix) {
        TRACE_SPAN_BEGIN(t_vclear);
        fz_clear_pixmap_with_value(ctx, s_vpix, t->dark ? 0xFF : 0x18);
        TRACE_SPAN_END(t_vclear, "render", "render.vpix_clear");

        TRACE_SPAN_BEGIN(t_pages);
#ifdef PDFCLI_TRACE
        int pages_drawn = 0;
#endif
        int start_page = find_first_visible_page(t, t->virtual_y);
        for (int i = start_page; i < t->page_count; i++) {
            int64_t y0 = t->page_y[i], y1 = y0 + t->page_h[i];
            if (y1 <= t->virtual_y) continue;
            if (y0 >= t->virtual_y + content_h_px) break;

            ensure_page_bounds(t, i);
            page_geom_t g = compute_page_geom(t, i, px_w, content_h_px);
            int64_t v0 = (t->virtual_y > g.page_y0) ? t->virtual_y : g.page_y0;
            int64_t v1 = (t->virtual_y + content_h_px < g.page_y0 + g.px_h)
                             ? (t->virtual_y + content_h_px)
                             : (g.page_y0 + g.px_h);
            if (v1 <= v0) continue;

            if (pdf_render_page_slice(t->doc, i, g.scale, g.sx, (int)(v0 - g.page_y0), g.slice_w,
                                      (int)(v1 - v0), s_vpix, g.dst_x, (int)(v0 - t->virtual_y))) {
#ifdef PDFCLI_TRACE
                pages_drawn++;
#endif
            }
        }
        TRACE_SPAN_END(t_pages, "render", "render.pages", "\"pages_drawn\":%d", pages_drawn);

        TRACE_SPAN_BEGIN(t_hl);
        draw_search_highlights(s_vpix, t, px_w, content_h_px);
        TRACE_SPAN_END(t_hl, "render", "render.search_highlights");

        TRACE_SPAN_BEGIN(t_dark);
        if (t->dark) {
            for (int y = 0; y < s_vpix->h; y++) {
                unsigned char *row = s_vpix->samples + (size_t)y * (size_t)s_vpix->stride;
                int rb = s_vpix->w * 3;
#pragma GCC ivdep
                for (int x = 0; x < rb; x++) row[x] = (unsigned char)(255 - row[x]);
            }
        }
        TRACE_SPAN_END(t_dark, "render", "render.dark_invert");

        sixel_draw(s_vpix, 1, show_hud ? 2 : 1);
    }

    TRACE_SPAN_BEGIN(t_hud);
    if (show_hud) ui_render_top_hud(tabs, tab_count, active_tab, cols);
    TRACE_SPAN_END(t_hud, "render", "render.top_hud");
    term_sync_end();
    TRACE_SPAN_END(t_frame, "render", "render.frame");
}

static void free_tab(tab_t *t) {
    if (!t) return;
    if (t->doc) pdf_close(t->doc);
    free(t->path);
    free(t->name);
    free(t->page_pw);
    free(t->page_ph);
    free(t->page_y);
    free(t->page_h);
    pdf_free_search(t->search_hits);
    memset(t, 0, sizeof(*t));
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

static void print_help(void) {
    puts("pdf-cli (C23) - Fast Sixel Terminal PDF Viewer\n\n"
         "Usage: pdf-cli [options] [--] <file1.pdf> [file2.pdf ...]\n\n"
         "Options:\n"
         "  -h, --help             Show this help message and exit\n"
         "  -v, --version          Show version and license information\n"
         "  -d, --dark             Start in dark mode (inverted colors)\n"
         "  --                     End of options marker\n\n"
         "Controls:\n"
         "  j/k, Arrows, Wheel     Continuous scroll\n"
         "  d/u, Space, PgDn/PgUp  Scroll down/up (~35%)\n"
         "  h/l, Left/Right        Pan horizontally (or prev/next page)\n"
         "  Home/<, End/>/G        Jump to start / end\n"
         "  n/J, p/N/K             Next / previous page or search match\n"
         "  i, g, f, D, T, /       HUD / Go to page / Fit / Dark / TOC / Search\n"
         "  +, -, 0                Zoom in / out / reset (20%-500%)\n"
         "  1..9, 0, [/], Ctrl+W   Switch / cycle / close tabs\n"
         "  r, q, Ctrl+C           Refresh / Quit");
}

int main(int argc, char **argv) {
    TRACE_INIT();
    bool dark_default = false;
    int first_file_idx = 1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { print_help(); return 0; }
        if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) {
            puts("pdf-cli version 0.2.0 (C23 ISO/IEC 9899:2024)");
            puts("Static libraries: MuPDF 1.28.0 (AGPLv3), libsixel 1.10.5 (MIT)");
            puts("License: MIT (pdf-cli original work)");
            return 0;
        }
        if (!strcmp(argv[i], "-d") || !strcmp(argv[i], "--dark")) { dark_default = true; first_file_idx = i + 1; continue; }
        if (!strcmp(argv[i], "--")) { first_file_idx = i + 1; break; }
        if (argv[i][0] == '-') {
            char safe_opt[64];
            sanitize_terminal_string(argv[i], safe_opt, sizeof(safe_opt));
            fprintf(stderr, "pdf-cli: unrecognized option '%s'\nTry 'pdf-cli --help' for more information.\n", safe_opt);
            return 1;
        }
        first_file_idx = i;
        break;
    }

    if (first_file_idx >= argc) {
        fprintf(stderr, "pdf-cli: missing PDF file argument.\nTry 'pdf-cli --help' for more information.\n");
        return 1;
    }

    tab_t tabs[MAX_TABS] = {0};
    int tab_count = 0;

    for (int i = first_file_idx; i < argc; i++) {
        char safe_path[256];
        sanitize_terminal_string(argv[i], safe_path, sizeof(safe_path));
        if (tab_count >= MAX_TABS) {
            fprintf(stderr, "pdf-cli: warning: maximum of %d tabs reached; skipping '%s'\n", MAX_TABS, safe_path);
            continue;
        }
        pdf_doc_t *doc = pdf_open(argv[i]);
        if (!doc) { fprintf(stderr, "Warning: failed to open PDF '%s'\n", safe_path); continue; }

        tab_t *t = &tabs[tab_count];
        t->path = strdup(argv[i]);
        t->name = strdup(get_base_name(argv[i]));
        t->doc = doc;
        t->page_count = doc->page_count;
        t->page_pw = (float *)calloc((size_t)t->page_count, sizeof(float));
        t->page_ph = (float *)calloc((size_t)t->page_count, sizeof(float));
        if (!t->path || !t->name || !t->page_pw || !t->page_ph) {
            fprintf(stderr, "Error: out of memory initializing tab for '%s'\n", safe_path);
            free_tab(t);
            continue;
        }
        t->zoom_pct = DEFAULT_ZOOM_PCT;
        t->fit = FIT_WIDTH;
        t->dark = dark_default;
        tab_count++;
    }

    if (tab_count == 0) { fprintf(stderr, "Error: no valid PDF documents opened.\n"); return 1; }
    TRACE_MEM_SNAPSHOT("startup");

    if (!term_enter_raw()) {
        fprintf(stderr, "Error: failed to initialize raw terminal mode.\n");
        for (int i = 0; i < tab_count; i++) free_tab(&tabs[i]);
        return 1;
    }
    atexit(term_restore);

    int active_tab = 0;
    bool show_hud = false;
    app_render_frame(tabs, tab_count, active_tab, show_hud);

    while (tab_count > 0) {
        int mcol = 0, mrow = 0;
        TRACE_SPAN_BEGIN(t_input);
        int key = term_read_key(500, &mcol, &mrow);
        TRACE_SPAN_END(t_input, "input", "input.read_key", "\"key\":%d", key);
        if (key == KEY_NONE) continue;

        int cols = 0, rows = 0, px_w = 0, px_h = 0;
        term_get_size(&cols, &rows, &px_w, &px_h);
        if (px_w > 16384) px_w = 16384;

        bool need_redraw = false, should_exit = false;
        for (int coalesced = 0; ; coalesced++) {
            if (key == KEY_EOF || key == 'q' || key == KEY_CTRL_C) { should_exit = true; break; }

            int prev_tab = active_tab;
            tab_t *t = &tabs[active_tab];
            int ch = calc_content_h_px(rows, px_h, show_hud);
            int step_line = (int)(((double)px_h / (rows > 0 ? rows : 24)) * 3.0);
            if (step_line < 24) step_line = 24;
            int wstep = (int)(ch * 0.15); if (wstep < 40) wstep = 40;
            int step_pg = (int)(ch * 0.35); if (step_pg < 50) step_pg = 50;

            bool key_redraw = true, stop_drain = false, layout_changed = false;

            switch (key) {
                case KEY_ESC:
                    if (show_hud) { show_hud = false; layout_changed = true; } else key_redraw = false;
                    break;
                case 'i': show_hud = !show_hud; layout_changed = true; break;
                case KEY_MOUSE_LEFT:
                    if (show_hud && mrow == 1) {
                        int hit = ui_find_tab_by_col(tabs, tab_count, active_tab, cols, mcol);
                        if (hit >= 0 && hit < tab_count && hit != active_tab) active_tab = hit;
                        else key_redraw = false;
                    } else if (show_hud) { show_hud = false; layout_changed = true; }
                    else key_redraw = false;
                    break;
                case KEY_CTRL_1: case KEY_CTRL_2: case KEY_CTRL_3: case KEY_CTRL_4: case KEY_CTRL_5:
                case KEY_CTRL_6: case KEY_CTRL_7: case KEY_CTRL_8: case KEY_CTRL_9:
                    if (key - KEY_CTRL_1 < tab_count) active_tab = key - KEY_CTRL_1;
                    else key_redraw = false;
                    break;
                case KEY_CTRL_0:
                    if (tab_count >= 10) active_tab = 9; else key_redraw = false;
                    break;
                case '1': case '2': case '3': case '4': case '5':
                case '6': case '7': case '8': case '9':
                    if (tab_count > 1 && key - '1' < tab_count) active_tab = key - '1';
                    else key_redraw = false;
                    break;
                case KEY_CTRL_TAB: case ']': case KEY_PGDN:
                    if (key == KEY_PGDN && t->virtual_y < t->max_scroll) tab_set_scroll(t, t->virtual_y + step_pg);
                    else if (tab_count > 1 && key != KEY_PGDN) active_tab = (active_tab + 1) % tab_count;
                    else tab_set_scroll(t, t->virtual_y + step_pg);
                    break;
                case KEY_CTRL_SHIFT_TAB: case '[':
                    if (tab_count > 1) active_tab = (active_tab + tab_count - 1) % tab_count;
                    else key_redraw = false;
                    break;
                case KEY_CTRL_W:
                    main_free_buffers();
                    free_tab(&tabs[active_tab]);
                    for (int i = active_tab; i < tab_count - 1; i++) tabs[i] = tabs[i + 1];
                    memset(&tabs[tab_count - 1], 0, sizeof(tab_t));
                    if (--tab_count == 0) { should_exit = true; stop_drain = true; break; }
                    if (active_tab >= tab_count) active_tab = tab_count - 1;
                    need_redraw = true;
                    stop_drain = true;
                    break;
                case KEY_WHEEL_DOWN:
                    if (show_hud && mrow == 1 && tab_count > 1) active_tab = (active_tab + 1) % tab_count;
                    else tab_set_scroll(t, t->virtual_y + wstep);
                    break;
                case KEY_WHEEL_UP:
                    if (show_hud && mrow == 1 && tab_count > 1) active_tab = (active_tab + tab_count - 1) % tab_count;
                    else tab_set_scroll(t, t->virtual_y - wstep);
                    break;
                case 'j': case KEY_DOWN: tab_set_scroll(t, t->virtual_y + step_line); break;
                case 'k': case KEY_UP:   tab_set_scroll(t, t->virtual_y - step_line); break;
                case 'h': case KEY_LEFT:
                    if (t->max_scroll_x > 0) { t->virtual_x -= 40; if (t->virtual_x < 0) t->virtual_x = 0; }
                    else step_page(t, -1);
                    break;
                case 'l': case KEY_RIGHT:
                    if (t->max_scroll_x > 0) { t->virtual_x += 40; if (t->virtual_x > t->max_scroll_x) t->virtual_x = t->max_scroll_x; }
                    else step_page(t, 1);
                    break;
                case ' ': case 'd': tab_set_scroll(t, t->virtual_y + step_pg); break;
                case KEY_PGUP: case 'u': tab_set_scroll(t, t->virtual_y - step_pg); break;
                case KEY_HOME: case '<': tab_set_scroll(t, 0); break;
                case KEY_END: case 'G': case '>': tab_set_scroll(t, t->max_scroll); break;
                case 'n': case 'J':
                    if (t->search_hit_count > 0) {
                        t->search_hit_idx = (t->search_hit_idx + 1) % t->search_hit_count;
                        tab_scroll_to_hit(t, t->search_hit_idx, px_w, ch);
                    } else step_page(t, 1);
                    break;
                case 'p': case 'N': case 'K':
                    if (t->search_hit_count > 0) {
                        t->search_hit_idx = (t->search_hit_idx + t->search_hit_count - 1) % t->search_hit_count;
                        tab_scroll_to_hit(t, t->search_hit_idx, px_w, ch);
                    } else step_page(t, -1);
                    break;
                case 'f': t->fit = (t->fit == FIT_WIDTH) ? FIT_PAGE : FIT_WIDTH; layout_changed = true; break;
                case 'D': t->dark = !t->dark; break;
                case '+': case '=': if (t->zoom_pct < MAX_ZOOM_PCT) { t->zoom_pct += 10; layout_changed = true; } break;
                case '-': case '_': if (t->zoom_pct > MIN_ZOOM_PCT) { t->zoom_pct -= 10; layout_changed = true; } break;
                case '0': case 'z': case 'Z': t->zoom_pct = DEFAULT_ZOOM_PCT; layout_changed = true; break;
                case 'g':
                    tab_set_scroll(t, t->virtual_y);
                    ui_show_page_jump_prompt(tabs, tab_count, active_tab, show_hud);
                    need_redraw = key_redraw = false; stop_drain = true;
                    break;
                case 'T':
                    tab_set_scroll(t, t->virtual_y);
                    ui_show_toc_modal(tabs, tab_count, active_tab, show_hud);
                    need_redraw = key_redraw = false; stop_drain = true;
                    break;
                case '/':
                    tab_set_scroll(t, t->virtual_y);
                    ui_show_search_prompt(tabs, tab_count, active_tab, show_hud);
                    need_redraw = key_redraw = false; stop_drain = true;
                    break;
                case KEY_RESIZE:
                    term_get_size(&cols, &rows, &px_w, &px_h);
                    if (px_w > 16384) px_w = 16384;
                    layout_changed = true;
                    break;
                case 'r': break;
                default: key_redraw = false; break;
            }

            if (should_exit) break;
            if (active_tab != prev_tab && prev_tab >= 0 && prev_tab < tab_count && tabs[prev_tab].doc) {
                pdf_release_cache(tabs[prev_tab].doc);
                layout_changed = true;
            }
            if (key_redraw) need_redraw = true;
            tab_set_scroll(&tabs[active_tab], tabs[active_tab].virtual_y);

            if (stop_drain || coalesced >= 128) break;
            mcol = mrow = 0;
            int next_key = term_read_key(0, &mcol, &mrow);
            if (next_key == KEY_NONE) break;
            if (layout_changed) update_tab_layout(&tabs[active_tab], px_w, calc_content_h_px(rows, px_h, show_hud));
            key = next_key;
        }

        if (should_exit) break;
        if (need_redraw) app_render_frame(tabs, tab_count, active_tab, show_hud);
    }

    TRACE_SPAN_BEGIN(t_shutdown);
    term_restore();
    main_free_buffers();
    for (int i = 0; i < tab_count; i++) free_tab(&tabs[i]);
    sixel_free_buffers();
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
    TRACE_SPAN_END(t_shutdown, "app", "app.shutdown");
    TRACE_MEM_SNAPSHOT("shutdown");
    TRACE_SHUTDOWN();
    return 0;
}
