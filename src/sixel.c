#include "pdfcli.h"
#include "trace.h"
#include <limits.h>
#include <string.h>

#define SIXEL_MAX_COLORS 256
#define SIXEL_LUT_SIZE 32768

static unsigned char *s_cbuf = nullptr, *s_indexed = nullptr, *s_band_bits = nullptr;
static char *s_outbuf = nullptr;
static size_t s_cbuf_cap = 0, s_indexed_cap = 0, s_band_bits_cap = 0, s_outbuf_cap = 0;

static uint32_t s_hist[SIXEL_LUT_SIZE], s_sum_r[SIXEL_LUT_SIZE], s_sum_g[SIXEL_LUT_SIZE], s_sum_b[SIXEL_LUT_SIZE];
static uint16_t s_used_bins[SIXEL_LUT_SIZE], s_lut[SIXEL_LUT_SIZE];
static uint8_t s_palette[SIXEL_MAX_COLORS * 3];
static int s_num_colors = 0;
static bool s_palette_valid = false;
static uint8_t s_cached_bg[3] = {0};
static size_t s_cached_comp = 0;

void sixel_free_buffers(void) {
    free(s_cbuf); free(s_indexed); free(s_band_bits); free(s_outbuf);
    s_cbuf = s_indexed = s_band_bits = nullptr; s_outbuf = nullptr;
    s_cbuf_cap = s_indexed_cap = s_band_bits_cap = s_outbuf_cap = 0;
    s_palette_valid = false; s_num_colors = 0;
}

static inline uint16_t rgb15_key(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((uint16_t)(r >> 3) << 10) | ((uint16_t)(g >> 3) << 5) | (uint16_t)(b >> 3));
}

static inline int bin_ch(uint16_t k, int ch) {
    return (ch == 0) ? ((k >> 10) & 31) : ((ch == 1) ? ((k >> 5) & 31) : (k & 31));
}

static uint8_t find_nearest_palette(uint8_t r, uint8_t g, uint8_t b, int num_colors) {
    int best_d = INT_MAX;
    uint8_t best_i = 0;
    for (int c = 0; c < num_colors; c++) {
        int dr = (int)r - (int)s_palette[c * 3 + 0];
        int dg = (int)g - (int)s_palette[c * 3 + 1];
        int db = (int)b - (int)s_palette[c * 3 + 2];
        int d = dr * dr + dg * dg + db * db;
        if (d < best_d) { best_d = d; best_i = (uint8_t)c; if (d == 0) break; }
    }
    return best_i;
}

typedef struct { int start, end, rmin, rmax, gmin, gmax, bmin, bmax; } color_box_t;

static void box_update_bounds(color_box_t *box) {
    int r0 = 31, r1 = 0, g0 = 31, g1 = 0, b0 = 31, b1 = 0;
    for (int i = box->start; i < box->end; i++) {
        uint16_t k = s_used_bins[i];
        int r = (k >> 10) & 31, g = (k >> 5) & 31, b = k & 31;
        if (r < r0) r0 = r;
        if (r > r1) r1 = r;
        if (g < g0) g0 = g;
        if (g > g1) g1 = g;
        if (b < b0) b0 = b;
        if (b > b1) b1 = b;
    }
    box->rmin = r0; box->rmax = r1; box->gmin = g0; box->gmax = g1; box->bmin = b0; box->bmax = b1;
}

static int partition_bins(int start, int end, int ch, int thr) {
    int l = start, r = end - 1;
    while (l <= r) {
        while (l <= r && bin_ch(s_used_bins[l], ch) <= thr) l++;
        while (l <= r && bin_ch(s_used_bins[r], ch) > thr) r--;
        if (l < r) { uint16_t t = s_used_bins[l]; s_used_bins[l++] = s_used_bins[r]; s_used_bins[r--] = t; }
    }
    return l;
}

static bool can_reuse_cached_palette(const unsigned char *samples, int w, int h, size_t comp,
                                     uint8_t bg_r, uint8_t bg_g, uint8_t bg_b) {
    if (!s_palette_valid || s_num_colors <= 0 || comp != s_cached_comp) return false;
    if (bg_r != s_cached_bg[0] || bg_g != s_cached_bg[1] || bg_b != s_cached_bg[2]) return false;

    size_t total = (size_t)w * (size_t)h, step = (total / 512U > 0U) ? (total / 512U) : 1U;
    int fg = 0, misses = 0;
    for (size_t i = 0; i < total; i += step) {
        uint8_t r = samples[i * comp];
        uint8_t g = (comp >= 3U) ? samples[i * comp + 1] : r;
        uint8_t b = (comp >= 3U) ? samples[i * comp + 2] : r;
        if (r == bg_r && g == bg_g && b == bg_b) continue;
        fg++;
        uint16_t key = rgb15_key(r, g, b);
        uint8_t idx = (s_lut[key] & 0x8000U) ? (uint8_t)(s_lut[key] & 0xFFU) : find_nearest_palette(r, g, b, s_num_colors);
        int dr = (int)r - (int)s_palette[idx * 3], dg = (int)g - (int)s_palette[idx * 3 + 1], db = (int)b - (int)s_palette[idx * 3 + 2];
        if (dr * dr + dg * dg + db * db > 256 && ++misses > 2) return false;
    }
    return (fg == 0 || misses * 50 <= fg);
}

static int build_adaptive_palette(const unsigned char *samples, int w, int h, size_t comp,
                                  uint8_t bg_r, uint8_t bg_g, uint8_t bg_b) {
    int sx = (w >= 64) ? 2 : 1, sy = (h >= 64) ? 2 : 1;
    uint16_t bg_key = rgb15_key(bg_r, bg_g, bg_b);
    int used = 0;

    for (int y = 0; y < h; y += sy) {
        const unsigned char *row = samples + (size_t)y * (size_t)w * comp;
        for (int x = 0; x < w; x += sx) {
            uint8_t r = row[(size_t)x * comp];
            uint8_t g = (comp >= 3U) ? row[(size_t)x * comp + 1] : r;
            uint8_t b = (comp >= 3U) ? row[(size_t)x * comp + 2] : r;
            uint16_t k = rgb15_key(r, g, b);
            if (k == bg_key && r == bg_r && g == bg_g && b == bg_b) continue;
            if (s_hist[k] == 0) s_used_bins[used++] = k;
            s_hist[k]++; s_sum_r[k] += r; s_sum_g[k] += g; s_sum_b[k] += b;
        }
    }

    memset(s_lut, 0, sizeof(s_lut));
    int nc = 1;
    s_palette[0] = bg_r; s_palette[1] = bg_g; s_palette[2] = bg_b;
    s_lut[bg_key] = 0x8000U;

    const int max_fg = SIXEL_MAX_COLORS - 1;
    if (used > 0 && used <= max_fg) {
        for (int i = 0; i < used; i++) {
            uint16_t k = s_used_bins[i];
            uint32_t c = s_hist[k] ? s_hist[k] : 1;
            s_palette[nc * 3 + 0] = (uint8_t)(s_sum_r[k] / c);
            s_palette[nc * 3 + 1] = (uint8_t)(s_sum_g[k] / c);
            s_palette[nc * 3 + 2] = (uint8_t)(s_sum_b[k] / c);
            s_lut[k] = (uint16_t)(0x8000U | (uint16_t)nc++);
        }
    } else if (used > max_fg) {
        color_box_t boxes[SIXEL_MAX_COLORS] = {0};
        int bc = 1;
        boxes[0] = (color_box_t){ .start = 0, .end = used };
        box_update_bounds(&boxes[0]);

        while (bc < max_fg) {
            int best = -1;
            uint64_t best_sc = 0;
            for (int i = 0; i < bc; i++) {
                int nb = boxes[i].end - boxes[i].start;
                if (nb < 2) continue;
                int dr = boxes[i].rmax - boxes[i].rmin, dg = boxes[i].gmax - boxes[i].gmin, db = boxes[i].bmax - boxes[i].bmin;
                int span = (dr > dg) ? ((dr > db) ? dr : db) : ((dg > db) ? dg : db);
                if (span <= 0) continue;
                uint64_t sc = (uint64_t)span * (uint64_t)span * (uint64_t)nb;
                if (sc > best_sc) { best_sc = sc; best = i; }
            }
            if (best < 0) break;

            color_box_t *b = &boxes[best];
            int dr = b->rmax - b->rmin, dg = b->gmax - b->gmin, db = b->bmax - b->bmin;
            int ch = (dg >= dr && dg >= db) ? 1 : ((dr >= db) ? 0 : 2);
            int thr = (ch == 1) ? (b->gmin + b->gmax) / 2 : ((ch == 0) ? (b->rmin + b->rmax) / 2 : (b->bmin + b->bmax) / 2);
            int mid = partition_bins(b->start, b->end, ch, thr);
            if (mid <= b->start || mid >= b->end) mid = b->start + (b->end - b->start) / 2;

            color_box_t right = { .start = mid, .end = b->end };
            b->end = mid;
            box_update_bounds(b);
            box_update_bounds(&right);
            boxes[bc++] = right;
        }

        for (int i = 0; i < bc; i++) {
            uint64_t sr = 0, sg = 0, sb = 0, tot = 0;
            for (int j = boxes[i].start; j < boxes[i].end; j++) {
                uint16_t k = s_used_bins[j];
                sr += s_sum_r[k]; sg += s_sum_g[k]; sb += s_sum_b[k]; tot += s_hist[k];
                s_lut[k] = (uint16_t)(0x8000U | (uint16_t)nc);
            }
            if (tot == 0) tot = 1;
            s_palette[nc * 3 + 0] = (uint8_t)(sr / tot);
            s_palette[nc * 3 + 1] = (uint8_t)(sg / tot);
            s_palette[nc * 3 + 2] = (uint8_t)(sb / tot);
            nc++;
        }
    }

    for (int i = 0; i < used; i++) {
        uint16_t k = s_used_bins[i];
        s_hist[k] = s_sum_r[k] = s_sum_g[k] = s_sum_b[k] = 0;
    }
    s_num_colors = nc; s_palette_valid = (nc > 0);
    s_cached_bg[0] = bg_r; s_cached_bg[1] = bg_g; s_cached_bg[2] = bg_b; s_cached_comp = comp;
    return nc;
}

static bool outbuf_reserve(size_t needed) {
    if (needed <= s_outbuf_cap) return true;
    size_t cap = s_outbuf_cap ? s_outbuf_cap : (256U * 1024U);
    while (cap < needed) cap = (cap > SIZE_MAX / 2U) ? needed : (cap * 2U);
    char *nb = (char *)realloc(s_outbuf, cap);
    if (!nb) return false;
    s_outbuf = nb; s_outbuf_cap = cap;
    return true;
}

static inline void append_uint(char *buf, size_t *pos, unsigned int val) {
    char tmp[12];
    int n = 0;
    do { tmp[n++] = (char)('0' + (val % 10U)); val /= 10U; } while (val > 0U);
    size_t p = *pos;
    while (n > 0) buf[p++] = tmp[--n];
    *pos = p;
}

static bool encode_sixel_fast(const unsigned char *indexed, int w, int h, int num_colors, size_t *out_bytes) {
    size_t bneed = (size_t)SIXEL_MAX_COLORS * (size_t)w;
    if (bneed > s_band_bits_cap) {
        unsigned char *nb = (unsigned char *)realloc(s_band_bits, bneed);
        if (!nb) return false;
        s_band_bits = nb; s_band_bits_cap = bneed;
    }
    if (!outbuf_reserve(64U + (size_t)num_colors * 24U)) return false;

    size_t pos = 0;
    memcpy(s_outbuf, "\033Pq\"1;1;", 8); pos = 8;
    append_uint(s_outbuf, &pos, (unsigned int)w); s_outbuf[pos++] = ';';
    append_uint(s_outbuf, &pos, (unsigned int)h);

    for (int c = 0; c < num_colors; c++) {
        s_outbuf[pos++] = '#'; append_uint(s_outbuf, &pos, (unsigned int)c);
        s_outbuf[pos++] = ';'; s_outbuf[pos++] = '2'; s_outbuf[pos++] = ';';
        append_uint(s_outbuf, &pos, ((unsigned int)s_palette[c * 3 + 0] * 100U + 127U) / 255U); s_outbuf[pos++] = ';';
        append_uint(s_outbuf, &pos, ((unsigned int)s_palette[c * 3 + 1] * 100U + 127U) / 255U); s_outbuf[pos++] = ';';
        append_uint(s_outbuf, &pos, ((unsigned int)s_palette[c * 3 + 2] * 100U + 127U) / 255U);
    }

    int color_slot[SIXEL_MAX_COLORS];
    for (int i = 0; i < SIXEL_MAX_COLORS; i++) color_slot[i] = -1;
    uint8_t active[SIXEL_MAX_COLORS] = {0};
    int min_x[SIXEL_MAX_COLORS] = {0}, max_x[SIXEL_MAX_COLORS] = {0};

    for (int y = 0; y < h; y += 6) {
        int bh = (y + 6 <= h) ? 6 : (h - y), ac = 0;
        for (int r = 0; r < bh; r++) {
            uint8_t bit = (uint8_t)(1U << (unsigned int)r);
            const unsigned char *row = indexed + (size_t)(y + r) * (size_t)w;
            for (int x = 0; x < w; x++) {
                uint8_t c = row[x];
                int slot = color_slot[c];
                if (slot < 0) {
                    slot = ac++;
                    color_slot[c] = slot; active[slot] = c;
                    memset(s_band_bits + (size_t)slot * (size_t)w, 0, (size_t)w);
                    min_x[slot] = max_x[slot] = x;
                } else {
                    if (x < min_x[slot]) min_x[slot] = x;
                    if (x > max_x[slot]) max_x[slot] = x;
                }
                s_band_bits[(size_t)slot * (size_t)w + (size_t)x] |= bit;
            }
        }

        if (!outbuf_reserve(pos + (size_t)ac * (16U + (size_t)w) + 16U)) return false;
        char *ob = s_outbuf;
        for (int slot = 0; slot < ac; slot++) {
            uint8_t c = active[slot];
            color_slot[c] = -1;
            ob[pos++] = '#'; append_uint(ob, &pos, (unsigned int)c);

            int x0 = min_x[slot], x1 = max_x[slot];
            if (x0 >= 4) { ob[pos++] = '!'; append_uint(ob, &pos, (unsigned int)x0); ob[pos++] = '?'; }
            else { for (int k = 0; k < x0; k++) ob[pos++] = '?'; }

            const unsigned char *bits = s_band_bits + (size_t)slot * (size_t)w;
            for (int x = x0; x <= x1; ) {
                unsigned char v = bits[x];
                int run = 1;
                while (x + run <= x1 && bits[x + run] == v) run++;
                char ch = (char)(v + 63U);
                if (run >= 4) { ob[pos++] = '!'; append_uint(ob, &pos, (unsigned int)run); ob[pos++] = ch; }
                else { for (int k = 0; k < run; k++) ob[pos++] = ch; }
                x += run;
            }
            if (slot + 1 < ac) ob[pos++] = '$';
        }
        if (y + 6 < h) ob[pos++] = '-';
    }

    if (!outbuf_reserve(pos + 4U)) return false;
    s_outbuf[pos++] = '\033'; s_outbuf[pos++] = '\\';
    size_t written = fwrite(s_outbuf, 1, pos, stdout);
    if (out_bytes) *out_bytes = written;
    return (written == pos);
}

bool sixel_draw(const fz_pixmap *pix, int col, int row) {
    if (!pix || !pix->samples || pix->w <= 0 || pix->h <= 0 || pix->w > 16384 || pix->h > 16384 || pix->n <= 0 || pix->n > 4)
        return false;
    size_t total_px = (size_t)pix->w * (size_t)pix->h;
    if (total_px > SIZE_MAX / 4U) return false;

    if (row > 0 && col > 0) printf("\033[%d;%dH", row, col);
    else if (col > 0) printf("\033[%dG", col);

    size_t comp = (pix->n >= 3) ? 3U : 1U;
    bool ok = false;
    const unsigned char *samples = pix->samples;

    TRACE_SPAN_BEGIN(t_conv);
    if (pix->n == 4 || pix->n == 2 || pix->stride != (ptrdiff_t)pix->w * (ptrdiff_t)pix->n) {
        size_t need = total_px * comp;
        if (need > s_cbuf_cap) {
            unsigned char *nb = (unsigned char *)realloc(s_cbuf, need);
            if (!nb) { TRACE_SPAN_END(t_conv, "sixel", "sixel.convert_rgb", "\"comp\":%zu", comp); goto cleanup; }
            s_cbuf = nb; s_cbuf_cap = need;
        }
        for (int y = 0; y < pix->h; y++) {
            const unsigned char *sr = pix->samples + (size_t)y * (size_t)pix->stride;
            unsigned char *dr = s_cbuf + (size_t)y * ((size_t)pix->w * comp);
            if (pix->n == 4) {
                for (int x = 0; x < pix->w; x++) { dr[x * 3] = sr[x * 4]; dr[x * 3 + 1] = sr[x * 4 + 1]; dr[x * 3 + 2] = sr[x * 4 + 2]; }
            } else if (pix->n == 2) {
                for (int x = 0; x < pix->w; x++) dr[x] = sr[x * 2];
            } else {
                memcpy(dr, sr, (size_t)pix->w * comp);
            }
        }
        samples = s_cbuf;
    }
    TRACE_SPAN_END(t_conv, "sixel", "sixel.convert_rgb", "\"comp\":%zu", comp);

    uint8_t bg_r = samples[0], bg_g = (comp >= 3U) ? samples[1] : bg_r, bg_b = (comp >= 3U) ? samples[2] : bg_r;

    TRACE_SPAN_BEGIN(t_dither);
    int num_colors = can_reuse_cached_palette(samples, pix->w, pix->h, comp, bg_r, bg_g, bg_b)
                         ? s_num_colors
                         : build_adaptive_palette(samples, pix->w, pix->h, comp, bg_r, bg_g, bg_b);
    TRACE_SPAN_END(t_dither, "sixel", "sixel.dither_init", "\"colors\":%d", num_colors);
    if (num_colors <= 0) goto cleanup;

    if (total_px > s_indexed_cap) {
        unsigned char *ni = (unsigned char *)realloc(s_indexed, total_px);
        if (!ni) goto cleanup;
        s_indexed = ni; s_indexed_cap = total_px;
    }

    TRACE_SPAN_BEGIN(t_quant);
#ifdef PDFCLI_TRACE
    size_t bg_hits = 0, lut_hits = 0, lut_misses = 0;
#endif
    const unsigned char *p = samples;
    for (size_t i = 0; i < total_px; i++, p += comp) {
        uint8_t r = p[0], g = (comp >= 3U) ? p[1] : r, b = (comp >= 3U) ? p[2] : r;
        if (r == bg_r && g == bg_g && b == bg_b) {
            s_indexed[i] = 0;
#ifdef PDFCLI_TRACE
            bg_hits++;
#endif
            continue;
        }
        uint16_t key = rgb15_key(r, g, b), entry = s_lut[key];
        if (entry & 0x8000U) {
            s_indexed[i] = (uint8_t)(entry & 0xFFU);
#ifdef PDFCLI_TRACE
            lut_hits++;
#endif
        } else {
            uint8_t bi = find_nearest_palette(r, g, b, num_colors);
            s_lut[key] = (uint16_t)(0x8000U | (uint16_t)bi);
            s_indexed[i] = bi;
#ifdef PDFCLI_TRACE
            lut_misses++;
#endif
        }
    }
    TRACE_SPAN_END(t_quant, "sixel", "sixel.quantize_lut",
                   "\"total_px\":%zu,\"bg_hits\":%zu,\"lut_hits\":%zu,\"lut_misses\":%zu",
                   total_px, bg_hits, lut_hits, lut_misses);

    TRACE_SPAN_BEGIN(t_enc);
    size_t encoded_bytes = 0;
    ok = encode_sixel_fast(s_indexed, pix->w, pix->h, num_colors, &encoded_bytes);
    TRACE_SPAN_END(t_enc, "sixel", "sixel.encode", "\"bytes\":%zu", encoded_bytes);

cleanup:
    TRACE_SPAN_BEGIN(t_fflush);
    if (fflush(stdout) != 0 || ferror(stdout)) ok = false;
    TRACE_SPAN_END(t_fflush, "sixel", "sixel.fflush");
    return ok;
}
