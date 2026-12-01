#include "pdfcli.h"
#include "trace.h"
#include <malloc.h>
#include <math.h>
#include <string.h>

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

static void dummy_warning_cb(void *user, const char *msg) { (void)user; (void)msg; }

static void cache_drop_entry(fz_context *ctx, struct pdf_page_cache *c, int idx) {
    if (!ctx || !c || idx < 0 || idx >= PDF_PAGE_CACHE_SLOTS) return;
    pdf_cache_entry_t *e = &c->entries[idx];
    if (e->pix) { fz_drop_pixmap(ctx, e->pix); e->pix = nullptr; }
    c->total_bytes = (c->total_bytes >= e->bytes) ? (c->total_bytes - e->bytes) : 0;
    *e = (pdf_cache_entry_t){ .page = -1 };
}

static void cache_clear_all(fz_context *ctx, struct pdf_page_cache *c) {
    if (!ctx || !c) return;
    for (int i = 0; i < PDF_PAGE_CACHE_SLOTS; i++) cache_drop_entry(ctx, c, i);
    c->total_bytes = 0;
}

static pdf_cache_entry_t *cache_find(struct pdf_page_cache *c, int page, double scale) {
    if (!c) return nullptr;
    for (int i = 0; i < PDF_PAGE_CACHE_SLOTS; i++) {
        pdf_cache_entry_t *e = &c->entries[i];
        if (e->pix && e->page == page && fabs(e->scale - scale) <= 1e-6) {
            e->last_used = ++c->tick;
            return e;
        }
    }
    return nullptr;
}

static int cache_select_slot(fz_context *ctx, struct pdf_page_cache *c, size_t needed) {
    if (!ctx || !c || needed > PDF_PAGE_CACHE_MAX_BYTES) return -1;
    while (c->total_bytes + needed > PDF_PAGE_CACHE_MAX_BYTES) {
        int lru = -1;
        uint64_t best = UINT64_MAX;
        for (int i = 0; i < PDF_PAGE_CACHE_SLOTS; i++) {
            if (c->entries[i].pix && c->entries[i].last_used < best) { best = c->entries[i].last_used; lru = i; }
        }
        if (lru < 0) break;
        cache_drop_entry(ctx, c, lru);
    }
    for (int i = 0; i < PDF_PAGE_CACHE_SLOTS; i++) {
        if (!c->entries[i].pix) return i;
    }
    int lru = 0;
    for (int i = 1; i < PDF_PAGE_CACHE_SLOTS; i++) {
        if (c->entries[i].last_used < c->entries[lru].last_used) lru = i;
    }
    cache_drop_entry(ctx, c, lru);
    return lru;
}

static void blit_cached_slice(const fz_pixmap *src, int sx, int sy, int vw, int vh,
                              fz_pixmap *dst, int dst_x, int dst_y) {
    if (sx < 0 || sy < 0 || sx + vw > src->w || sy + vh > src->h) {
        size_t rb = (size_t)vw * (size_t)dst->n;
        for (int y = 0; y < vh; y++) {
            memset(dst->samples + (ptrdiff_t)(dst_y + y) * dst->stride + (ptrdiff_t)dst_x * dst->n, 0xFF, rb);
        }
    }
    int x0 = (sx < 0) ? 0 : sx, y0 = (sy < 0) ? 0 : sy;
    int x1 = (sx + vw > src->w) ? src->w : (sx + vw);
    int y1 = (sy + vh > src->h) ? src->h : (sy + vh);
    if (x1 <= x0 || y1 <= y0) return;

    int dx = dst_x + (x0 - sx), dy = dst_y + (y0 - sy);
    size_t cb = (size_t)(x1 - x0) * (size_t)src->n;
    for (int y = 0; y < y1 - y0; y++) {
        memcpy(dst->samples + (ptrdiff_t)(dy + y) * dst->stride + (ptrdiff_t)dx * dst->n,
               src->samples + (ptrdiff_t)(y0 + y) * src->stride + (ptrdiff_t)x0 * src->n, cb);
    }
}

[[nodiscard]] pdf_doc_t *pdf_open(const char *path) {
    if (!path || !*path) return nullptr;
    TRACE_SPAN_BEGIN(t_open);
    fz_context *ctx = fz_new_context(nullptr, nullptr, PDFCLI_STORE_BUDGET);
    fz_document *doc = nullptr;
    int page_count = 0, needs_pwd = 0;
    fz_var(doc); fz_var(page_count); fz_var(needs_pwd);
    if (!ctx) goto fail;

    fz_set_warning_callback(ctx, dummy_warning_cb, nullptr);
    fz_set_error_callback(ctx, dummy_warning_cb, nullptr);

    fz_try(ctx) {
        fz_register_document_handler(ctx, &pdf_document_handler);
        doc = fz_open_document(ctx, path);
    } fz_catch(ctx) { doc = nullptr; }
    if (!doc) goto fail;

    fz_try(ctx) {
        needs_pwd = fz_needs_password(ctx, doc);
        if (needs_pwd && fz_authenticate_password(ctx, doc, "")) needs_pwd = 0;
    } fz_catch(ctx) { needs_pwd = 1; }
    if (needs_pwd) {
        char safe[256]; sanitize_terminal_string(path, safe, sizeof(safe));
        fprintf(stderr, "Error: PDF '%s' is encrypted and requires a password.\n", safe);
        goto fail;
    }

    fz_try(ctx) { page_count = fz_count_pages(ctx, doc); } fz_catch(ctx) { page_count = 0; }
    if (page_count <= 0) {
        char safe[256]; sanitize_terminal_string(path, safe, sizeof(safe));
        fprintf(stderr, "Error: PDF '%s' has 0 readable pages or corrupted page tree.\n", safe);
        goto fail;
    }

    pdf_doc_t *p = (pdf_doc_t *)calloc(1, sizeof(pdf_doc_t));
    if (!p) goto fail;
    p->page_cache = (struct pdf_page_cache *)calloc(1, sizeof(struct pdf_page_cache));
    if (p->page_cache) {
        for (int i = 0; i < PDF_PAGE_CACHE_SLOTS; i++) p->page_cache->entries[i].page = -1;
    }
    p->ctx = ctx; p->doc = doc; p->page_count = page_count;
    TRACE_SPAN_END(t_open, "pdf", "pdf.open", "\"page_count\":%d", page_count);
    return p;

fail:
    if (doc && ctx) fz_drop_document(ctx, doc);
    if (ctx) fz_drop_context(ctx);
    TRACE_SPAN_END(t_open, "pdf", "pdf.open", "\"page_count\":%d", 0);
    return nullptr;
}

void pdf_release_cache(pdf_doc_t *p) {
    if (!p || !p->ctx) return;
    if (p->page_cache) cache_clear_all(p->ctx, p->page_cache);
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
    const fz_rect fb = { 0.0f, 0.0f, 612.0f, 792.0f };
    if (isnan(b.x0) || isinf(b.x0) || isnan(b.x1) || isinf(b.x1) ||
        isnan(b.y0) || isinf(b.y0) || isnan(b.y1) || isinf(b.y1) ||
        b.x1 <= b.x0 || b.y1 <= b.y0) return fb;
    float w = b.x1 - b.x0, h = b.y1 - b.y0;
    return (w < 1.0f || w > 50000.0f || h < 1.0f || h > 50000.0f) ? fb : b;
}

[[nodiscard]] fz_rect pdf_page_bounds(pdf_doc_t *p, int page) {
    const fz_rect fb = { 0.0f, 0.0f, 612.0f, 792.0f };
    if (!p || !p->ctx || !p->doc || page < 0 || page >= p->page_count) return (fz_rect){0};
    TRACE_SPAN_BEGIN(t_bounds);
    fz_rect b = fb;
    fz_page *pg = nullptr;
    fz_var(pg); fz_var(b);
    fz_try(p->ctx) {
        pg = fz_load_page(p->ctx, p->doc, page);
        if (pg) b = sanitize_page_bounds(fz_bound_page(p->ctx, pg));
    } fz_always(p->ctx) {
        if (pg) { fz_drop_page(p->ctx, pg); pg = nullptr; }
    } fz_catch(p->ctx) { b = fb; }
    TRACE_SPAN_END(t_bounds, "pdf", "pdf.page_bounds", "\"page\":%d", page);
    return b;
}

bool pdf_render_page_slice(pdf_doc_t *p, int page, double scale, int sx, int sy, int vw, int vh,
                           fz_pixmap *dst, int dst_x, int dst_y) {
    if (!p || !p->ctx || !p->doc || page < 0 || page >= p->page_count || !dst || !dst->samples || vw <= 0 || vh <= 0)
        return false;
    if (dst->w <= 0 || dst->h <= 0 || dst_x < 0 || dst_y < 0 || dst_x > dst->w || vw > dst->w - dst_x ||
        dst_y > dst->h || vh > dst->h - dst_y) return false;
    if (isnan(scale) || isinf(scale) || scale <= 0.0001 || scale > 10000.0) return false;

    TRACE_SPAN_BEGIN(t_slice);
    if (p->page_cache && dst->n == 3 && dst->alpha == 0) {
        pdf_cache_entry_t *hit = cache_find(p->page_cache, page, scale);
        if (hit && hit->pix && hit->pix->samples) {
            blit_cached_slice(hit->pix, sx, sy, vw, vh, dst, dst_x, dst_y);
            TRACE_SPAN_END(t_slice, "pdf", "pdf.render_page_slice",
                           "\"page\":%d,\"vw\":%d,\"vh\":%d,\"scale\":%.3f,\"cache_hit\":1", page, vw, vh, scale);
            return true;
        }
    }

    bool ok = false;
    fz_page *pg = nullptr;
    fz_device *dev = nullptr;
    fz_pixmap *sub = nullptr, *cpix = nullptr;
    fz_var(pg); fz_var(dev); fz_var(sub); fz_var(cpix); fz_var(ok);

    fz_try(p->ctx) {
        pg = fz_load_page(p->ctx, p->doc, page);
        if (pg) {
            fz_rect b = sanitize_page_bounds(fz_bound_page(p->ctx, pg));
            int fw = checked_scale_to_int((double)(b.x1 - b.x0), scale, 1, 1000000);
            int fh = checked_scale_to_int((double)(b.y1 - b.y0), scale, 1, 1000000);
            size_t ebytes = (fw > 0 && fh > 0 && fw <= PDF_PAGE_CACHE_MAX_DIM && fh <= PDF_PAGE_CACHE_MAX_DIM)
                                ? ((size_t)fw * (size_t)fh * 3U) : (PDF_PAGE_CACHE_MAX_ENTRY_BYTES + 1U);

            if (p->page_cache && dst->n == 3 && dst->alpha == 0 && ebytes <= PDF_PAGE_CACHE_MAX_ENTRY_BYTES) {
                int slot = cache_select_slot(p->ctx, p->page_cache, ebytes);
                if (slot >= 0) {
                    cpix = fz_new_pixmap_with_bbox(p->ctx, fz_device_rgb(p->ctx), fz_make_irect(0, 0, fw, fh), nullptr, 0);
                    if (cpix) {
                        fz_clear_pixmap_with_value(p->ctx, cpix, 0xFF);
                        fz_matrix ctm = fz_concat(fz_translate(-b.x0, -b.y0), fz_scale((float)scale, (float)scale));
                        dev = fz_new_draw_device(p->ctx, ctm, cpix);
                        if (dev) {
                            fz_run_page(p->ctx, pg, dev, fz_identity, nullptr);
                            fz_close_device(p->ctx, dev);
                            fz_drop_device(p->ctx, dev);
                            dev = nullptr;

                            pdf_cache_entry_t *e = &p->page_cache->entries[slot];
                            *e = (pdf_cache_entry_t){ page, scale, cpix, ebytes, ++p->page_cache->tick };
                            p->page_cache->total_bytes += ebytes;
                            cpix = nullptr;
                            blit_cached_slice(e->pix, sx, sy, vw, vh, dst, dst_x, dst_y);
                            ok = true;
                        }
                    }
                }
            }

            if (!ok) {
                fz_matrix ctm = fz_concat(fz_translate(-b.x0, -b.y0),
                                          fz_concat(fz_scale((float)scale, (float)scale), fz_translate((float)-sx, (float)-sy)));
                unsigned char *reg = dst->samples + (ptrdiff_t)dst_y * dst->stride + (ptrdiff_t)dst_x * dst->n;
                sub = fz_new_pixmap_with_data(p->ctx, dst->colorspace, vw, vh, nullptr, dst->alpha, (int)dst->stride, reg);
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
    } fz_catch(p->ctx) { ok = false; }

    TRACE_SPAN_END(t_slice, "pdf", "pdf.render_page_slice",
                   "\"page\":%d,\"vw\":%d,\"vh\":%d,\"scale\":%.3f,\"cache_hit\":0", page, vw, vh, scale);
    return ok;
}

[[nodiscard]] fz_pixmap *pdf_render_viewport(pdf_doc_t *p, int page, double scale, int scroll_y, int vw, int vh, bool dark) {
    if (!p || !p->ctx || !p->doc || page < 0 || page >= p->page_count || vw <= 0 || vh <= 0 || vw > 16384 || vh > 16384)
        return nullptr;
    fz_pixmap *pix = nullptr;
    fz_var(pix);
    fz_try(p->ctx) {
        pix = fz_new_pixmap_with_bbox(p->ctx, fz_device_rgb(p->ctx), fz_make_irect(0, 0, vw, vh), nullptr, 0);
    } fz_catch(p->ctx) { pix = nullptr; }
    if (!pix) return nullptr;

    fz_clear_pixmap_with_value(p->ctx, pix, 0xFF);
    if (!pdf_render_page_slice(p, page, scale, 0, scroll_y, vw, vh, pix, 0, 0)) {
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

static void walk_outline(fz_context *ctx, fz_document *doc, fz_outline *o, int lvl,
                         toc_item_t **arr, size_t *cnt, size_t *cap, int depth) {
    if (depth > 32 || *cnt >= 10000) return;
    for (; o && *cnt < 10000; o = o->next) {
        int page = fz_page_number_from_location(ctx, doc, fz_resolve_link(ctx, doc, o->uri, nullptr, nullptr));
        if (page >= 0) {
            if (*cnt >= *cap) {
                size_t nc = (*cap == 0) ? 32 : (*cap * 2);
                if (nc < *cap || nc > 10000) nc = 10000;
                if (nc <= *cnt) return;
                toc_item_t *na = (toc_item_t *)realloc(*arr, nc * sizeof(toc_item_t));
                if (!na) return;
                *arr = na; *cap = nc;
            }
            char *copy = strdup(o->title ? o->title : "(untitled)");
            if (!copy) copy = strdup("(untitled)");
            if (copy) { (*arr)[*cnt] = (toc_item_t){ copy, page, (lvl < 16) ? lvl : 16 }; (*cnt)++; }
        }
        if (o->down && depth < 32) walk_outline(ctx, doc, o->down, lvl + 1, arr, cnt, cap, depth + 1);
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
    fz_var(items); fz_var(cnt); fz_var(cap); fz_var(out);

    fz_try(p->ctx) {
        out = fz_load_outline(p->ctx, p->doc);
        if (out) walk_outline(p->ctx, p->doc, out, 1, &items, &cnt, &cap, 0);
    } fz_always(p->ctx) {
        if (out) { fz_drop_outline(p->ctx, out); out = nullptr; }
    } fz_catch(p->ctx) {
        pdf_free_toc(items, cnt); items = nullptr; cnt = 0;
    }
    *out_count = cnt;
    TRACE_SPAN_END(t_toc, "pdf", "pdf.get_toc", "\"items\":%zu", cnt);
    return items;
}

void pdf_free_toc(toc_item_t *items, size_t count) {
    if (!items) return;
    for (size_t i = 0; i < count; i++) free(items[i].title);
    free(items);
}

[[nodiscard]] search_hit_t *pdf_search_text(pdf_doc_t *p, const char *needle, size_t *out_count, search_status_t *out_status) {
    if (out_status) *out_status = SEARCH_OK;
    if (!out_count) return nullptr;
    *out_count = 0;
    if (!p || !p->ctx || !p->doc || !needle || !*needle) return nullptr;

    TRACE_SPAN_BEGIN(t_search);
    const size_t MAX_HITS = 2000;
    size_t cap = 32, cnt = 0;
    search_hit_t *hits = (search_hit_t *)malloc(cap * sizeof(search_hit_t));
    if (!hits) {
        if (out_status) *out_status = SEARCH_ERROR;
        TRACE_SPAN_END(t_search, "pdf", "pdf.search_text", "\"pages_scanned\":%d,\"hits\":%zu,\"status\":%d", 0, (size_t)0, (int)SEARCH_ERROR);
        return nullptr;
    }

#ifdef PDFCLI_TRACE
    int pages_scanned = 0;
    fz_var(pages_scanned);
#endif
    fz_page *pg = nullptr;
    fz_var(hits); fz_var(cap); fz_var(cnt); fz_var(pg);

    fz_try(p->ctx) {
        for (int idx = 0; idx < p->page_count && cnt < MAX_HITS; idx++) {
            pg = fz_load_page(p->ctx, p->doc, idx);
            if (!pg) continue;
#ifdef PDFCLI_TRACE
            pages_scanned++;
#endif
            int qcap = 64;
            fz_quad *quads = (fz_quad *)malloc((size_t)qcap * sizeof(fz_quad));
            if (!quads) {
                if (out_status) *out_status = SEARCH_ERROR;
                fz_drop_page(p->ctx, pg); pg = nullptr; break;
            }
            int n = fz_search_page(p->ctx, pg, needle, nullptr, quads, qcap);
            while (n == qcap && qcap < 8192) {
                fz_quad *nq = (fz_quad *)realloc(quads, (size_t)(qcap * 2) * sizeof(fz_quad));
                if (!nq) break;
                quads = nq; qcap *= 2;
                n = fz_search_page(p->ctx, pg, needle, nullptr, quads, qcap);
            }
            for (int m = 0; m < n && cnt < MAX_HITS; m++) {
                if (cnt >= cap) {
                    size_t nc = (cap * 2 > MAX_HITS || cap * 2 < cap) ? MAX_HITS : (cap * 2);
                    if (nc <= cnt) break;
                    search_hit_t *nh = (search_hit_t *)realloc(hits, nc * sizeof(search_hit_t));
                    if (!nh) { if (out_status) *out_status = SEARCH_ERROR; break; }
                    hits = nh; cap = nc;
                }
                hits[cnt++] = (search_hit_t){ idx, fz_rect_from_quad(quads[m]) };
            }
            if (cnt >= MAX_HITS && (idx + 1 < p->page_count || n > (int)cnt) && out_status) {
                *out_status = SEARCH_TRUNCATED;
            }
            free(quads);
            fz_drop_page(p->ctx, pg); pg = nullptr;
        }
    } fz_always(p->ctx) {
        if (pg) { fz_drop_page(p->ctx, pg); pg = nullptr; }
#if defined(__GLIBC__)
        TRACE_SPAN_BEGIN(t_trim);
        malloc_trim(0);
        TRACE_SPAN_END(t_trim, "pdf", "pdf.search_trim");
#endif
    } fz_catch(p->ctx) {
        if (out_status && *out_status == SEARCH_OK) *out_status = SEARCH_ERROR;
    }

    *out_count = cnt;
#ifdef PDFCLI_TRACE
    int st = out_status ? (int)(*out_status) : (int)SEARCH_OK;
#endif
    TRACE_SPAN_END(t_search, "pdf", "pdf.search_text", "\"pages_scanned\":%d,\"hits\":%zu,\"status\":%d", pages_scanned, cnt, st);
    return hits;
}

void pdf_free_search(search_hit_t *hits) { free(hits); }
