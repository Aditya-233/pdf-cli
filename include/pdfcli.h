#pragma once
#define _GNU_SOURCE 1
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <mupdf/fitz.h>

#define MAX_TABS 10
#define MIN_ZOOM_PCT 20
#define MAX_ZOOM_PCT 500
#define DEFAULT_ZOOM_PCT 100
#define PDFCLI_STORE_BUDGET (16 * 1024 * 1024)

typedef enum { FIT_WIDTH = 0, FIT_PAGE = 1 } fit_mode_t;
typedef enum { SEARCH_OK = 0, SEARCH_TRUNCATED, SEARCH_ERROR } search_status_t;

enum {
    KEY_EOF = -1, KEY_NONE = 0, KEY_CTRL_C = 3, KEY_CTRL_W = 23, KEY_ESC = 27,
    KEY_UP = 1000, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_PGUP, KEY_PGDN,
    KEY_HOME, KEY_END, KEY_WHEEL_UP, KEY_WHEEL_DOWN, KEY_MOUSE_LEFT,
    KEY_CTRL_TAB, KEY_CTRL_SHIFT_TAB,
    KEY_CTRL_1 = 1101, KEY_CTRL_2, KEY_CTRL_3, KEY_CTRL_4, KEY_CTRL_5,
    KEY_CTRL_6, KEY_CTRL_7, KEY_CTRL_8, KEY_CTRL_9, KEY_CTRL_0,
    KEY_RESIZE = 1200
};

typedef struct {
    char *title;
    int page;
    int level;
} toc_item_t;

typedef struct {
    int page;
    fz_rect rect;
} search_hit_t;

struct pdf_page_cache;

typedef struct {
    fz_context *ctx;
    fz_document *doc;
    int page_count;
    struct pdf_page_cache *page_cache;
} pdf_doc_t;

typedef struct {
    char *path;
    char *name;
    pdf_doc_t *doc;
    int page_count;
    float *page_pw;
    float *page_ph;
    int64_t *page_y;
    int *page_h;
    int64_t total_h;
    int64_t virtual_y;
    int64_t max_scroll;
    int64_t virtual_x;
    int64_t max_scroll_x;
    int zoom_pct;
    fit_mode_t fit;
    bool dark;
    int last_w;
    int last_h;
    int last_zoom_pct;
    fit_mode_t last_fit;
    bool layout_dirty;
    char search_query[64];
    search_hit_t *search_hits;
    size_t search_hit_count;
    size_t search_hit_idx;
} tab_t;

// PDF Engine (src/pdf.c)
[[nodiscard]] pdf_doc_t *pdf_open(const char *path);
void pdf_close(pdf_doc_t *doc);
void pdf_release_cache(pdf_doc_t *doc);
[[nodiscard]] fz_rect pdf_page_bounds(pdf_doc_t *doc, int page);
bool pdf_render_page_slice(pdf_doc_t *doc, int page, double scale, int sx, int sy, int vw, int vh, fz_pixmap *dst, int dst_x, int dst_y);
[[nodiscard]] fz_pixmap *pdf_render_viewport(pdf_doc_t *doc, int page, double scale, int scroll_y, int vw, int vh, bool dark);
[[nodiscard]] toc_item_t *pdf_get_toc(pdf_doc_t *doc, size_t *out_count);
void pdf_free_toc(toc_item_t *items, size_t count);
[[nodiscard]] search_hit_t *pdf_search_text(pdf_doc_t *doc, const char *needle, size_t *out_count, search_status_t *out_status);
void pdf_free_search(search_hit_t *hits);

// Terminal I/O & Key Parsing (src/term.c)
bool term_enter_raw(void);
void term_restore(void);
void term_sync_begin(void);
void term_sync_end(void);
void term_get_size(int *cols, int *rows, int *px_w, int *px_h);
int  term_read_key(int timeout_ms, int *mouse_col, int *mouse_row);

// Sixel Graphics (src/sixel.c)
bool sixel_draw(const fz_pixmap *pix, int col, int row);
void sixel_free_buffers(void);

// Utilities (src/util.c)
size_t sanitize_terminal_string(const char *src, char *dst, size_t dst_size);
int utf8_codepoint_width(uint32_t cp);
int utf8_str_width(const char *s);
size_t utf8_truncate_by_width(const char *src, int max_cols, char *dst, size_t dst_size);
int checked_scale_to_int(double base, double scale, int min_val, int max_val);

// App Navigation & Rendering Hooks (src/main.c)
void tab_set_scroll(tab_t *t, int64_t y);
int  tab_active_page(const tab_t *t);
void tab_scroll_to_hit(tab_t *t, size_t hit_idx, int px_w, int content_h_px);
void app_render_frame(tab_t *tabs, int tab_count, int active_tab, bool show_hud);

// UI Overlays & Prompts (src/ui.c)
void ui_render_top_hud(const tab_t *tabs, int tab_count, int active_tab, int cols);
int  ui_find_tab_by_col(const tab_t *tabs, int tab_count, int active_tab, int cols, int col);
void ui_show_toc_modal(tab_t *tabs, int tab_count, int active_tab, bool show_hud);
void ui_show_search_prompt(tab_t *tabs, int tab_count, int active_tab, bool show_hud);
void ui_show_page_jump_prompt(tab_t *tabs, int tab_count, int active_tab, bool show_hud);
