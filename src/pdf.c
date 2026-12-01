#include "pdfcli.h"
#include "trace.h"
#include <string.h>
#include <math.h>
#include <malloc.h>

extern const fz_document_handler pdf_document_handler;

#define PDF_PAGE_CACHE_SLOTS 3
#define PDF_PAGE_CACHE_MAX_DIM 4096
#define PDF_PAGE_CACHE_MAX_ENTRY_BYTES (16U * 1024U * 1024U)
#define PDF_PAGE_CACHE_MAX_BYTES (32U * 1024U * 1024U)

typedef struct {
    int page;
    double scale;
    fz_pixmap *pix;
    size_t bytes;
    uint64_t last_used;
} pdf_cache_entry_t;

struct pdf_page_cache {
    pdf_cache_entry_t entries[PDF_PAGE_CACHE_SLOTS];
    size_t total_bytes;
    uint64_t tick;
};

static void dummy_warning_cb(void *user, const char *msg) {
    (void)user;
    (void)msg;
}

static void cache_drop_entry(fz_context *ctx, struct pdf_page_cache *cache, int idx) {
    if (!ctx || !cache || idx < 0 || idx >= PDF_PAGE_CACHE_SLOTS) return;
    pdf_cache_entry_t *e = &cache->entries[idx];
    if (e->pix) {
        fz_drop_pixmap(ctx, e->pix);
        e->pix = nullptr;
    }
    if (cache->total_bytes >= e->bytes) {
        cache->total_bytes -= e->bytes;
    } else {
        cache->total_bytes = 0;
    }
    e->page = -1;
    e->scale = 0.0;
    e->bytes = 0;
    e->last_used = 0;
}

static void cache_clear_all(fz_context *ctx, struct pdf_page_cache *cache) {
    if (!ctx || !cache) return;
    for (int i = 0; i < PDF_PAGE_CACHE_SLOTS; i++) {
        cache_drop_entry(ctx, cache, i);
    }
    cache->total_bytes = 0;
}

static pdf_cache_entry_t *cache_find(struct pdf_page_cache *cache, int page, double scale) {
    if (!cache) return nullptr;
    for (int i = 0; i < PDF_PAGE_CACHE_SLOTS; i++) {
        pdf_cache_entry_t *e = &cache->entries[i];
        if (e->pix && e->page == page && fabs(e->scale - scale) <= 1e-6) {
            e->last_used = ++cache->tick;
            return e;
        }
    }
    return nullptr;
}

static int cache_select_slot(fz_context *ctx, struct pdf_page_cache *cache, size_t needed_bytes) {
    if (!ctx || !cache || needed_bytes > PDF_PAGE_CACHE_MAX_BYTES) return -1;

    // Evict least-recently-used entries until byte budget allows needed_bytes
    while (cache->total_bytes + needed_bytes > PDF_PAGE_CACHE_MAX_BYTES) {
        int lru = -1;
        uint64_t best_tick = UINT64_MAX;
        for (int i = 0; i < PDF_PAGE_CACHE_SLOTS; i++) {
            if (cache->entries[i].pix && cache->entries[i].last_used < best_tick) {
                best_tick = cache->entries[i].last_used;
                lru = i;
            }
        }
        if (lru < 0) break;
        cache_drop_entry(ctx, cache, lru);
    }

    // Prefer an empty slot
    for (int i = 0; i < PDF_PAGE_CACHE_SLOTS; i++) {
        if (!cache->entries[i].pix) return i;
    }

    // Otherwise evict LRU slot
    int lru = 0;
    for (int i = 1; i < PDF_PAGE_CACHE_SLOTS; i++) {
        if (cache->entries[i].last_used < cache->entries[lru].last_used) {
            lru = i;
        }
    }
    cache_drop_entry(ctx, cache, lru);
    return lru;
}

static void blit_cached_slice(const fz_pixmap *src, int sx, int sy, int vw, int vh,
                              fz_pixmap *dst, int dst_x, int dst_y) {
    // Only fill destination region with white when requested slice extends outside src bounds
    bool fully_inside = (sx >= 0 && sy >= 0 && sx + vw <= src->w && sy + vh <= src->h);
    if (!fully_inside) {
        size_t row_bytes = (size_t)vw * (size_t)dst->n;
        for (int y = 0; y < vh; y++) {
            unsigned char *drow = dst->samples + (ptrdiff_t)(dst_y + y) * dst->stride + (ptrdiff_t)dst_x * dst->n;
            memset(drow, 0xFF, row_bytes);
        }
    }

    int copy_x0 = (sx < 0) ? 0 : sx;
    int copy_y0 = (sy < 0) ? 0 : sy;
    int copy_x1 = (sx + vw > src->w) ? src->w : (sx + vw);
    int copy_y1 = (sy + vh > src->h) ? src->h : (sy + vh);
    if (copy_x1 <= copy_x0 || copy_y1 <= copy_y0) return;

    int copy_w = copy_x1 - copy_x0;
    int copy_h = copy_y1 - copy_y0;
    int dx_off = dst_x + (copy_x0 - sx);
    int dy_off = dst_y + (copy_y0 - sy);
    size_t copy_bytes = (size_t)copy_w * (size_t)src->n;

    for (int y = 0; y < copy_h; y++) {
        const unsigned char *srow = src->samples + (ptrdiff_t)(copy_y0 + y) * src->stride + (ptrdiff_t)copy_x0 * src->n;
        unsigned char *drow = dst->samples + (ptrdiff_t)(dy_off + y) * dst->stride + (ptrdiff_t)dx_off * dst->n;
        memcpy(drow, srow, copy_bytes);
    }
}

[[nodiscard]] pdf_doc_t *pdf_open(const char *path) {
    if (!path || !*path) return nullptr;
    TRACE_SPAN_BEGIN(t_open);
    // Bounded MuPDF context store budget to prevent memory runaway while avoiding image decode thrashing
    fz_context *ctx = fz_new_context(nullptr, nullptr, PDFCLI_STORE_BUDGET);
    if (!ctx) {
        TRACE_SPAN_END(t_open, "pdf", "pdf.open", "\"page_count\":%d", 0);
        return nullptr;
    }

    fz_set_warning_callback(ctx, dummy_warning_cb, nullptr);
    fz_set_error_callback(ctx, dummy_warning_cb, nullptr);

    fz_document *doc = nullptr;
    fz_var(doc);

    fz_try(ctx) {
        fz_register_document_handler(ctx, &pdf_document_handler);
        doc = fz_open_document(ctx, path);
    } fz_catch(ctx) {
        doc = nullptr;
    }

    if (!doc) {
        fz_drop_context(ctx);
        TRACE_SPAN_END(t_open, "pdf", "pdf.open", "\"page_count\":%d", 0);
        return nullptr;
    }

    // Check encryption / password requirements
    int needs_pwd = 0;
    fz_var(needs_pwd);
    fz_try(ctx) {
        needs_pwd = fz_needs_password(ctx, doc);
        if (needs_pwd) {
            // Attempt blank password authentication
            if (fz_authenticate_password(ctx, doc, "")) {
                needs_pwd = 0;
            }
        }
    } fz_catch(ctx) {
        needs_pwd = 1;
    }

    if (needs_pwd) {
        char safe_path[256];
        sanitize_terminal_string(path, safe_path, sizeof(safe_path));
        fprintf(stderr, "Error: PDF '%s' is encrypted and requires a password.\n", safe_path);
        fz_drop_document(ctx, doc);
        fz_drop_context(ctx);
        TRACE_SPAN_END(t_open, "pdf", "pdf.open", "\"page_count\":%d", 0);
        return nullptr;
    }

    // Check page count
    int page_count = 0;
    fz_var(page_count);
    fz_try(ctx) {
        page_count = fz_count_pages(ctx, doc);
    } fz_catch(ctx) {
        page_count = 0;
    }

    if (page_count <= 0) {
        char safe_path[256];
        sanitize_terminal_string(path, safe_path, sizeof(safe_path));
        fprintf(stderr, "Error: PDF '%s' has 0 readable pages or corrupted page tree.\n", safe_path);
        fz_drop_document(ctx, doc);
        fz_drop_context(ctx);
        TRACE_SPAN_END(t_open, "pdf", "pdf.open", "\"page_count\":%d", 0);
        return nullptr;
    }

    pdf_doc_t *p = (pdf_doc_t *)calloc(1, sizeof(pdf_doc_t));
    if (!p) {
        fz_drop_document(ctx, doc);
        fz_drop_context(ctx);
        TRACE_SPAN_END(t_open, "pdf", "pdf.open", "\"page_count\":%d", 0);
        return nullptr;
    }

    p->page_cache = (struct pdf_page_cache *)calloc(1, sizeof(struct pdf_page_cache));
    if (p->page_cache) {
        for (int i = 0; i < PDF_PAGE_CACHE_SLOTS; i++) {
            p->page_cache->entries[i].page = -1;
        }
    }

    p->ctx = ctx;
    p->doc = doc;
    p->page_count = page_count;
    TRACE_SPAN_END(t_open, "pdf", "pdf.open", "\"page_count\":%d", page_count);
    return p;
}

void pdf_release_cache(pdf_doc_t *p) {
    if (!p || !p->ctx) return;
    if (p->page_cache) {
        cache_clear_all(p->ctx, p->page_cache);
    }
    fz_empty_store(p->ctx);
}

void pdf_close(pdf_doc_t *p) {
    if (!p) return;
    if (p->page_cache) {
        if (p->ctx) cache_clear_all(p->ctx, p->page_cache);
        free(p->page_cache);
        p->page_cache = nullptr;
    }
    if (p->doc && p->ctx) fz_drop_document(p->ctx, p->doc);
    if (p->ctx) fz_drop_context(p->ctx);
    free(p);
}

static fz_rect sanitize_page_bounds(fz_rect b) {
    const fz_rect fallback_rect = { .x0 = 0.0f, .y0 = 0.0f, .x1 = 612.0f, .y1 = 792.0f };
    if (isnan(b.x0) || isinf(b.x0) || isnan(b.x1) || isinf(b.x1) ||
        isnan(b.y0) || isinf(b.y0) || isnan(b.y1) || isinf(b.y1) ||
        b.x1 <= b.x0 || b.y1 <= b.y0) {
        return fallback_rect;
    }
    float w = b.x1 - b.x0;
    float h = b.y1 - b.y0;
    if (w < 1.0f || w > 50000.0f || h < 1.0f || h > 50000.0f) {
        return fallback_rect;
    }
    return b;
}

[[nodiscard]] fz_rect pdf_page_bounds(pdf_doc_t *p, int page) {
    const fz_rect fallback_rect = { .x0 = 0.0f, .y0 = 0.0f, .x1 = 612.0f, .y1 = 792.0f };
    if (!p || !p->ctx || !p->doc || page < 0 || page >= p->page_count) return (fz_rect){0};

    TRACE_SPAN_BEGIN(t_bounds);
    fz_rect b = fallback_rect;
    fz_page *pg = nullptr;
    fz_var(pg);
    fz_var(b);

    fz_try(p->ctx) {
        pg = fz_load_page(p->ctx, p->doc, page);
        if (pg) {
            b = sanitize_page_bounds(fz_bound_page(p->ctx, pg));
        }
    } fz_always(p->ctx) {
        if (pg) {
            fz_drop_page(p->ctx, pg);
            pg = nullptr;
        }
    } fz_catch(p->ctx) {
        b = fallback_rect;
    }

    TRACE_SPAN_END(t_bounds, "pdf", "pdf.page_bounds", "\"page\":%d", page);
    return b;
}

bool pdf_render_page_slice(pdf_doc_t *p, int page, double scale, int sx, int sy, int vw, int vh, fz_pixmap *dst, int dst_x, int dst_y) {
    if (!p || !p->ctx || !p->doc || page < 0 || page >= p->page_count || !dst || !dst->samples || vw <= 0 || vh <= 0)
        return false;

    // Checked bounds without signed integer overflow
    if (dst->w <= 0 || dst->h <= 0 || dst_x < 0 || dst_y < 0) return false;
    if (dst_x > dst->w || vw > dst->w - dst_x) return false;
    if (dst_y > dst->h || vh > dst->h - dst_y) return false;

    // Scale range & finiteness check
    if (isnan(scale) || isinf(scale) || scale <= 0.0001 || scale > 10000.0) return false;

    TRACE_SPAN_BEGIN(t_slice);

    // Fast path: check LRU rendered-page pixmap cache
    if (p->page_cache && dst->n == 3 && dst->alpha == 0) {
        pdf_cache_entry_t *hit = cache_find(p->page_cache, page, scale);
        if (hit && hit->pix && hit->pix->samples) {
            blit_cached_slice(hit->pix, sx, sy, vw, vh, dst, dst_x, dst_y);
            TRACE_SPAN_END(t_slice, "pdf", "pdf.render_page_slice",
                           "\"page\":%d,\"vw\":%d,\"vh\":%d,\"scale\":%.3f,\"cache_hit\":1",
                           page, vw, vh, scale);
            return true;
        }
    }

    bool ok = false;
    fz_page *pg = nullptr;
    fz_device *dev = nullptr;
    fz_pixmap *sub = nullptr;
    fz_pixmap *cpix = nullptr;
    fz_var(pg);
    fz_var(dev);
    fz_var(sub);
    fz_var(cpix);
    fz_var(ok);

    fz_try(p->ctx) {
        pg = fz_load_page(p->ctx, p->doc, page);
        if (pg) {
            fz_rect b = sanitize_page_bounds(fz_bound_page(p->ctx, pg));
            int full_w = checked_scale_to_int((double)(b.x1 - b.x0), scale, 1, 1000000);
            int full_h = checked_scale_to_int((double)(b.y1 - b.y0), scale, 1, 1000000);

            bool can_cache = (p->page_cache != nullptr && dst->n == 3 && dst->alpha == 0 &&
                              full_w > 0 && full_h > 0 &&
                              full_w <= PDF_PAGE_CACHE_MAX_DIM && full_h <= PDF_PAGE_CACHE_MAX_DIM);
            size_t entry_bytes = 0;
            if (can_cache) {
                entry_bytes = (size_t)full_w * (size_t)full_h * 3U;
                if (entry_bytes > PDF_PAGE_CACHE_MAX_ENTRY_BYTES) {
                    can_cache = false;
                }
            }

            if (can_cache) {
                int slot = cache_select_slot(p->ctx, p->page_cache, entry_bytes);
                if (slot >= 0) {
                    cpix = fz_new_pixmap_with_bbox(p->ctx, fz_device_rgb(p->ctx),
                                                   fz_make_irect(0, 0, full_w, full_h), nullptr, 0);
                    if (cpix) {
                        fz_clear_pixmap_with_value(p->ctx, cpix, 0xFF);
                        fz_matrix ctm = fz_concat(fz_translate(-b.x0, -b.y0),
                                                  fz_scale((float)scale, (float)scale));
                        dev = fz_new_draw_device(p->ctx, ctm, cpix);
                        if (dev) {
                            fz_run_page(p->ctx, pg, dev, fz_identity, nullptr);
                            fz_close_device(p->ctx, dev);
                            fz_drop_device(p->ctx, dev);
                            dev = nullptr;

                            pdf_cache_entry_t *e = &p->page_cache->entries[slot];
                            e->page = page;
                            e->scale = scale;
                            e->pix = cpix;
                            e->bytes = entry_bytes;
                            e->last_used = ++p->page_cache->tick;
                            p->page_cache->total_bytes += entry_bytes;
                            cpix = nullptr; // Ownership transferred to cache

                            blit_cached_slice(e->pix, sx, sy, vw, vh, dst, dst_x, dst_y);
                            ok = true;
                        }
                    }
                }
            }

            if (!ok) {
                fz_matrix ctm = fz_concat(fz_translate(-b.x0, -b.y0),
                                          fz_concat(fz_scale((float)scale, (float)scale),
                                                    fz_translate((float)-sx, (float)-sy)));

                unsigned char *region = dst->samples + (ptrdiff_t)dst_y * dst->stride + (ptrdiff_t)dst_x * dst->n;
                sub = fz_new_pixmap_with_data(p->ctx, dst->colorspace, vw, vh, nullptr, dst->alpha, (int)dst->stride, region);
                if (sub) {
                    fz_clear_pixmap_with_value(p->ctx, sub, 0xFF);
                    dev = fz_new_draw_device(p->ctx, ctm, sub);
                    if (dev) {
                        fz_run_page(p->ctx, pg, dev, fz_identity, nullptr);
                        fz_close_device(p->ctx, dev);
                        ok = true;
                    }
                }
            }
        }
    } fz_always(p->ctx) {
        if (dev) { fz_drop_device(p->ctx, dev); dev = nullptr; }
        if (sub) { fz_drop_pixmap(p->ctx, sub); sub = nullptr; }
        if (cpix) { fz_drop_pixmap(p->ctx, cpix); cpix = nullptr; }
        if (pg) { fz_drop_page(p->ctx, pg); pg = nullptr; }
    } fz_catch(p->ctx) {
        ok = false;
    }

    TRACE_SPAN_END(t_slice, "pdf", "pdf.render_page_slice",
                   "\"page\":%d,\"vw\":%d,\"vh\":%d,\"scale\":%.3f,\"cache_hit\":0",
                   page, vw, vh, scale);
    return ok;
}

[[nodiscard]] fz_pixmap *pdf_render_viewport(pdf_doc_t *p, int page, double scale, int scroll_y, int vw, int vh, bool dark) {
    if (!p || !p->ctx || !p->doc || page < 0 || page >= p->page_count || vw <= 0 || vh <= 0) return nullptr;
    if (vw > 16384 || vh > 16384) return nullptr;

    fz_pixmap *pix = nullptr;
    fz_var(pix);

    fz_try(p->ctx) {
        pix = fz_new_pixmap_with_bbox(p->ctx, fz_device_rgb(p->ctx), fz_make_irect(0, 0, vw, vh), nullptr, 0);
    } fz_catch(p->ctx) {
        pix = nullptr;
    }

    if (!pix) return nullptr;

    fz_clear_pixmap_with_value(p->ctx, pix, 0xFF);
    bool slice_ok = pdf_render_page_slice(p, page, scale, 0, scroll_y, vw, vh, pix, 0, 0);
    if (!slice_ok) {
        fz_drop_pixmap(p->ctx, pix);
        return nullptr;
    }

    if (dark) {
        for (int y = 0; y < pix->h; y++) {
            unsigned char *row = pix->samples + (size_t)y * (size_t)pix->stride;
            int rb = pix->w * 3;
            #pragma GCC ivdep
            for (int x = 0; x < rb; x++) row[x] = (unsigned char)(255 - row[x]);
        }
    }

    return pix;
}

static void walk_outline(fz_context *ctx, fz_document *doc, fz_outline *o, int lvl, toc_item_t **arr, size_t *cnt, size_t *cap, int depth) {
    const int MAX_OUTLINE_DEPTH = 32;
    const size_t MAX_OUTLINE_ITEMS = 10000;

    if (depth > MAX_OUTLINE_DEPTH || *cnt >= MAX_OUTLINE_ITEMS) return;

    for (; o && *cnt < MAX_OUTLINE_ITEMS; o = o->next) {
        fz_location loc = fz_resolve_link(ctx, doc, o->uri, nullptr, nullptr);
        int page = fz_page_number_from_location(ctx, doc, loc);
        if (page >= 0) {
            if (*cnt >= *cap) {
                size_t new_cap = (*cap == 0) ? 32 : (*cap * 2);
                if (new_cap < *cap || new_cap > MAX_OUTLINE_ITEMS) new_cap = MAX_OUTLINE_ITEMS;
                if (new_cap <= *cnt) return;

                toc_item_t *new_arr = (toc_item_t *)realloc(*arr, new_cap * sizeof(toc_item_t));
                if (!new_arr) {
                    return;
                }
                *arr = new_arr;
                *cap = new_cap;
            }

            const char *raw_title = o->title ? o->title : "(untitled)";
            char *title_copy = strdup(raw_title);
            if (!title_copy) {
                title_copy = strdup("(untitled)");
            }

            if (title_copy) {
                (*arr)[*cnt].title = title_copy;
                (*arr)[*cnt].page = page;
                (*arr)[*cnt].level = (lvl < 16) ? lvl : 16;
                (*cnt)++;
            }
        }

        if (o->down && depth < MAX_OUTLINE_DEPTH) {
            walk_outline(ctx, doc, o->down, lvl + 1, arr, cnt, cap, depth + 1);
        }
    }
}

[[nodiscard]] toc_item_t *pdf_get_toc(pdf_doc_t *p, size_t *out_count) {
    if (!out_count) return nullptr;
    *out_count = 0;
    if (!p || !p->ctx || !p->doc) return nullptr;

    TRACE_SPAN_BEGIN(t_toc);
    toc_item_t *items = nullptr;
    size_t cnt = 0, cap = 0;
    fz_outline *out = nullptr;
    fz_var(items);
    fz_var(cnt);
    fz_var(cap);
    fz_var(out);

    fz_try(p->ctx) {
        out = fz_load_outline(p->ctx, p->doc);
        if (out) {
            walk_outline(p->ctx, p->doc, out, 1, &items, &cnt, &cap, 0);
        }
    } fz_always(p->ctx) {
        if (out) {
            fz_drop_outline(p->ctx, out);
            out = nullptr;
        }
    } fz_catch(p->ctx) {
        pdf_free_toc(items, cnt);
        items = nullptr;
        cnt = 0;
    }

    *out_count = cnt;
    TRACE_SPAN_END(t_toc, "pdf", "pdf.get_toc", "\"items\":%zu", cnt);
    return items;
}

void pdf_free_toc(toc_item_t *items, size_t count) {
    if (!items) return;
    for (size_t i = 0; i < count; i++) {
        free(items[i].title);
    }
    free(items);
}

[[nodiscard]] search_hit_t *pdf_search_text(pdf_doc_t *p, const char *needle, size_t *out_count, search_status_t *out_status) {
    if (out_status) *out_status = SEARCH_OK;
    if (!out_count) return nullptr;
    *out_count = 0;
    if (!p || !p->ctx || !p->doc || !needle || !*needle) return nullptr;

    TRACE_SPAN_BEGIN(t_search);
    const size_t MAX_SEARCH_HITS = 2000;
    size_t cap = 32;
    search_hit_t *hits = (search_hit_t *)malloc(cap * sizeof(search_hit_t));
    if (!hits) {
        if (out_status) *out_status = SEARCH_ERROR;
#ifdef PDFCLI_TRACE
        int st_err = (int)SEARCH_ERROR;
        TRACE_SPAN_END(t_search, "pdf", "pdf.search_text", "\"pages_scanned\":%d,\"hits\":%zu,\"status\":%d", 0, (size_t)0, st_err);
#endif
        return nullptr;
    }

#ifdef PDFCLI_TRACE
    int pages_scanned = 0;
#endif
    size_t cnt = 0;
    fz_page *pg = nullptr;
    fz_var(hits);
    fz_var(cap);
    fz_var(cnt);
    fz_var(pg);
#ifdef PDFCLI_TRACE
    fz_var(pages_scanned);
#endif

    fz_try(p->ctx) {
        for (int pg_idx = 0; pg_idx < p->page_count && cnt < MAX_SEARCH_HITS; pg_idx++) {
            pg = fz_load_page(p->ctx, p->doc, pg_idx);
            if (!pg) continue;
#ifdef PDFCLI_TRACE
            pages_scanned++;
#endif

            int quad_cap = 64;
            fz_quad *quads = (fz_quad *)malloc((size_t)quad_cap * sizeof(fz_quad));
            if (!quads) {
                if (out_status) *out_status = SEARCH_ERROR;
                fz_drop_page(p->ctx, pg);
                pg = nullptr;
                break;
            }

            int n = fz_search_page(p->ctx, pg, needle, nullptr, quads, quad_cap);
            while (n == quad_cap && quad_cap < 8192) {
                int new_qcap = quad_cap * 2;
                fz_quad *nq = (fz_quad *)realloc(quads, (size_t)new_qcap * sizeof(fz_quad));
                if (!nq) break;
                quads = nq;
                quad_cap = new_qcap;
                n = fz_search_page(p->ctx, pg, needle, nullptr, quads, quad_cap);
            }

            for (int m = 0; m < n && cnt < MAX_SEARCH_HITS; m++) {
                if (cnt >= cap) {
                    size_t new_cap = cap * 2;
                    if (new_cap < cap || new_cap > MAX_SEARCH_HITS) new_cap = MAX_SEARCH_HITS;
                    if (new_cap <= cnt) break;

                    search_hit_t *new_hits = (search_hit_t *)realloc(hits, new_cap * sizeof(search_hit_t));
                    if (!new_hits) {
                        if (out_status) *out_status = SEARCH_ERROR;
                        break;
                    }
                    hits = new_hits;
                    cap = new_cap;
                }
                hits[cnt].page = pg_idx;
                hits[cnt].rect = fz_rect_from_quad(quads[m]);
                cnt++;
            }

            if (cnt >= MAX_SEARCH_HITS && (pg_idx + 1 < p->page_count || n > (int)cnt)) {
                if (out_status) *out_status = SEARCH_TRUNCATED;
            }

            free(quads);
            fz_drop_page(p->ctx, pg);
            pg = nullptr;
        }
    } fz_always(p->ctx) {
        if (pg) {
            fz_drop_page(p->ctx, pg);
            pg = nullptr;
        }
#if defined(__GLIBC__)
        TRACE_SPAN_BEGIN(t_trim);
        malloc_trim(0);
        TRACE_SPAN_END(t_trim, "pdf", "pdf.search_trim");
#endif
    } fz_catch(p->ctx) {
        if (out_status && *out_status == SEARCH_OK) {
            *out_status = SEARCH_ERROR;
        }
    }

    *out_count = cnt;
#ifdef PDFCLI_TRACE
    int st = out_status ? (int)(*out_status) : (int)SEARCH_OK;
#endif
    TRACE_SPAN_END(t_search, "pdf", "pdf.search_text", "\"pages_scanned\":%d,\"hits\":%zu,\"status\":%d", pages_scanned, cnt, st);
    return hits;
}

void pdf_free_search(search_hit_t *hits) {
    free(hits);
}
