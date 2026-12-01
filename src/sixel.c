#include "pdfcli.h"
#include "trace.h"
#include <limits.h>
#include <string.h>

#define SIXEL_MAX_COLORS 256
#define SIXEL_LUT_SIZE 32768

// Reusable heap buffers (zero per-frame malloc churn after warmup)
static unsigned char *s_cbuf = nullptr;
static size_t s_cbuf_cap = 0;
static unsigned char *s_indexed = nullptr;
static size_t s_indexed_cap = 0;
static unsigned char *s_band_bits = nullptr;
static size_t s_band_bits_cap = 0;
static char *s_outbuf = nullptr;
static size_t s_outbuf_cap = 0;

// Reusable static quantizer & cached palette/LUT state (zero heap allocations)
static uint32_t s_hist[SIXEL_LUT_SIZE];
static uint32_t s_sum_r[SIXEL_LUT_SIZE];
static uint32_t s_sum_g[SIXEL_LUT_SIZE];
static uint32_t s_sum_b[SIXEL_LUT_SIZE];
static uint16_t s_used_bins[SIXEL_LUT_SIZE];
static uint16_t s_lut[SIXEL_LUT_SIZE];
static uint8_t s_palette[SIXEL_MAX_COLORS * 3];
static int s_num_colors = 0;
static bool s_palette_valid = false;
static uint8_t s_cached_bg_r = 0;
static uint8_t s_cached_bg_g = 0;
static uint8_t s_cached_bg_b = 0;
static size_t s_cached_comp = 0;

void sixel_free_buffers(void) {
    free(s_cbuf);
    s_cbuf = nullptr;
    s_cbuf_cap = 0;
    free(s_indexed);
    s_indexed = nullptr;
    s_indexed_cap = 0;
    free(s_band_bits);
    s_band_bits = nullptr;
    s_band_bits_cap = 0;
    free(s_outbuf);
    s_outbuf = nullptr;
    s_outbuf_cap = 0;
    s_palette_valid = false;
    s_num_colors = 0;
}

static inline uint16_t rgb15_key(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((uint16_t)(r >> 3) << 10) | ((uint16_t)(g >> 3) << 5) | (uint16_t)(b >> 3));
}

static uint8_t find_nearest_palette(uint8_t r, uint8_t g, uint8_t b, int num_colors) {
    int best_d = INT_MAX;
    uint8_t best_i = 0;
    for (int c = 0; c < num_colors; c++) {
        int dr = (int)r - (int)s_palette[c * 3 + 0];
        int dg = (int)g - (int)s_palette[c * 3 + 1];
        int db = (int)b - (int)s_palette[c * 3 + 2];
        int d = dr * dr + dg * dg + db * db;
        if (d < best_d) {
            best_d = d;
            best_i = (uint8_t)c;
            if (d == 0) break;
        }
    }
    return best_i;
}

typedef struct {
    int start;
    int end;
    uint64_t count;
    int rmin, rmax;
    int gmin, gmax;
    int bmin, bmax;
} color_box_t;

static void box_update_bounds(color_box_t *box) {
    int rmin = 31, rmax = 0;
    int gmin = 31, gmax = 0;
    int bmin = 31, bmax = 0;
    uint64_t total = 0;
    for (int i = box->start; i < box->end; i++) {
        uint16_t k = s_used_bins[i];
        int r = (k >> 10) & 31;
        int g = (k >> 5) & 31;
        int b = k & 31;
        if (r < rmin) rmin = r;
        if (r > rmax) rmax = r;
        if (g < gmin) gmin = g;
        if (g > gmax) gmax = g;
        if (b < bmin) bmin = b;
        if (b > bmax) bmax = b;
        total += s_hist[k];
    }
    box->rmin = rmin; box->rmax = rmax;
    box->gmin = gmin; box->gmax = gmax;
    box->bmin = bmin; box->bmax = bmax;
    box->count = total;
}

static inline int bin_channel(uint16_t k, int ch) {
    if (ch == 0) return (k >> 10) & 31;
    if (ch == 1) return (k >> 5) & 31;
    return k & 31;
}

// Partition s_used_bins[start..end) around channel value <= threshold in O(n)
static int partition_bins_by_threshold(int start, int end, int ch, int threshold) {
    int left = start;
    int right = end - 1;
    while (left <= right) {
        while (left <= right && bin_channel(s_used_bins[left], ch) <= threshold) {
            left++;
        }
        while (left <= right && bin_channel(s_used_bins[right], ch) > threshold) {
            right--;
        }
        if (left < right) {
            uint16_t tmp = s_used_bins[left];
            s_used_bins[left] = s_used_bins[right];
            s_used_bins[right] = tmp;
            left++;
            right--;
        }
    }
    return left;
}

// Fast probe: reuse cached palette only when non-background pixels are tightly matched
static bool can_reuse_cached_palette(const unsigned char *samples, int w, int h, size_t comp,
                                     uint8_t bg_r, uint8_t bg_g, uint8_t bg_b) {
    if (!s_palette_valid || s_num_colors <= 0 || comp != s_cached_comp) return false;
    if (bg_r != s_cached_bg_r || bg_g != s_cached_bg_g || bg_b != s_cached_bg_b) return false;

    size_t total_px = (size_t)w * (size_t)h;
    size_t step = total_px / 512U;
    if (step < 1U) step = 1U;

    int fg_probed = 0;
    int misses = 0;
    for (size_t i = 0; i < total_px; i += step) {
        uint8_t r = samples[i * comp];
        uint8_t g = (comp >= 3U) ? samples[i * comp + 1] : r;
        uint8_t b = (comp >= 3U) ? samples[i * comp + 2] : r;
        if (r == bg_r && g == bg_g && b == bg_b) continue;

        fg_probed++;
        uint16_t key = rgb15_key(r, g, b);
        uint8_t idx = (s_lut[key] & 0x8000U)
                          ? (uint8_t)(s_lut[key] & 0xFFU)
                          : find_nearest_palette(r, g, b, s_num_colors);
        int dr = (int)r - (int)s_palette[idx * 3 + 0];
        int dg = (int)g - (int)s_palette[idx * 3 + 1];
        int db = (int)b - (int)s_palette[idx * 3 + 2];
        if (dr * dr + dg * dg + db * db > 256) {
            misses++;
            if (misses > 2) return false;
        }
    }
    if (fg_probed == 0) return true;
    return (misses * 50 <= fg_probed); // <= 2% foreground mismatch
}

static int build_adaptive_palette(const unsigned char *samples, int w, int h, size_t comp,
                                  uint8_t bg_r, uint8_t bg_g, uint8_t bg_b) {
    // Stride-2x2 sampling on large viewports (4x faster, captures every document/image color)
    int stride_x = (w >= 64) ? 2 : 1;
    int stride_y = (h >= 64) ? 2 : 1;

    uint16_t bg_key = rgb15_key(bg_r, bg_g, bg_b);
    int used_count = 0;

    for (int y = 0; y < h; y += stride_y) {
        const unsigned char *row = samples + (size_t)y * (size_t)w * comp;
        for (int x = 0; x < w; x += stride_x) {
            uint8_t r = row[(size_t)x * comp];
            uint8_t g = (comp >= 3U) ? row[(size_t)x * comp + 1] : r;
            uint8_t b = (comp >= 3U) ? row[(size_t)x * comp + 2] : r;
            uint16_t key = rgb15_key(r, g, b);
            // Exclude exact background bin from foreground boxes so it never pollutes foreground colors
            if (key == bg_key && r == bg_r && g == bg_g && b == bg_b) continue;
            if (s_hist[key] == 0) {
                s_used_bins[used_count++] = key;
            }
            s_hist[key]++;
            s_sum_r[key] += r;
            s_sum_g[key] += g;
            s_sum_b[key] += b;
        }
    }

    memset(s_lut, 0, sizeof(s_lut));

    // Reserve palette slot 0 for the exact background color
    int num_colors = 1;
    s_palette[0] = bg_r;
    s_palette[1] = bg_g;
    s_palette[2] = bg_b;
    s_lut[bg_key] = 0x8000U;

    const int max_fg_colors = SIXEL_MAX_COLORS - 1;

    if (used_count == 0) {
        // Solid background frame
    } else if (used_count <= max_fg_colors) {
        // Direct exact mapping: every present 15-bit foreground bin gets its own exact average RGB
        for (int i = 0; i < used_count; i++) {
            uint16_t k = s_used_bins[i];
            uint32_t cnt = s_hist[k];
            if (cnt == 0) cnt = 1;
            s_palette[num_colors * 3 + 0] = (uint8_t)(s_sum_r[k] / cnt);
            s_palette[num_colors * 3 + 1] = (uint8_t)(s_sum_g[k] / cnt);
            s_palette[num_colors * 3 + 2] = (uint8_t)(s_sum_b[k] / cnt);
            s_lut[k] = (uint16_t)(0x8000U | (uint16_t)num_colors);
            num_colors++;
        }
    } else {
        // Geometric-midpoint median-cut over foreground 15-bit bins:
        // Splitting at (cmin + cmax) / 2 guarantees color-space span shrinks on every split
        // and prevents any high-population color from starving distinct accent colors.
        color_box_t boxes[SIXEL_MAX_COLORS] = {0};
        int box_count = 1;
        boxes[0].start = 0;
        boxes[0].end = used_count;
        box_update_bounds(&boxes[0]);

        while (box_count < max_fg_colors) {
            int best_box = -1;
            uint64_t best_score = 0;
            for (int i = 0; i < box_count; i++) {
                int nbins = boxes[i].end - boxes[i].start;
                if (nbins < 2) continue;
                int dr = boxes[i].rmax - boxes[i].rmin;
                int dg = boxes[i].gmax - boxes[i].gmin;
                int db = boxes[i].bmax - boxes[i].bmin;
                int span = (dr > dg) ? ((dr > db) ? dr : db) : ((dg > db) ? dg : db);
                if (span <= 0) continue;
                // Weight by squared color span * bin diversity so both wide hues and dense regions split cleanly
                uint64_t score = (uint64_t)span * (uint64_t)span * (uint64_t)nbins;
                if (score > best_score) {
                    best_score = score;
                    best_box = i;
                }
            }
            if (best_box < 0) break;

            color_box_t *b = &boxes[best_box];
            int dr = b->rmax - b->rmin;
            int dg = b->gmax - b->gmin;
            int db = b->bmax - b->bmin;
            int split_ch;
            int threshold;
            if (dg >= dr && dg >= db) {
                split_ch = 1;
                threshold = (b->gmin + b->gmax) / 2;
            } else if (dr >= db) {
                split_ch = 0;
                threshold = (b->rmin + b->rmax) / 2;
            } else {
                split_ch = 2;
                threshold = (b->bmin + b->bmax) / 2;
            }

            int mid = partition_bins_by_threshold(b->start, b->end, split_ch, threshold);
            if (mid <= b->start || mid >= b->end) {
                mid = b->start + (b->end - b->start) / 2;
            }

            color_box_t right = { .start = mid, .end = b->end };
            b->end = mid;
            box_update_bounds(b);
            box_update_bounds(&right);
            boxes[box_count++] = right;
        }

        for (int i = 0; i < box_count; i++) {
            uint64_t sr = 0, sg = 0, sb = 0, tot = 0;
            for (int j = boxes[i].start; j < boxes[i].end; j++) {
                uint16_t k = s_used_bins[j];
                sr += s_sum_r[k];
                sg += s_sum_g[k];
                sb += s_sum_b[k];
                tot += s_hist[k];
                s_lut[k] = (uint16_t)(0x8000U | (uint16_t)num_colors);
            }
            if (tot == 0) tot = 1;
            s_palette[num_colors * 3 + 0] = (uint8_t)(sr / tot);
            s_palette[num_colors * 3 + 1] = (uint8_t)(sg / tot);
            s_palette[num_colors * 3 + 2] = (uint8_t)(sb / tot);
            num_colors++;
        }
    }

    // Clear only the bins we touched so s_hist and sums stay all-zero for the next frame
    for (int i = 0; i < used_count; i++) {
        uint16_t k = s_used_bins[i];
        s_hist[k] = 0;
        s_sum_r[k] = 0;
        s_sum_g[k] = 0;
        s_sum_b[k] = 0;
    }

    s_num_colors = num_colors;
    s_palette_valid = (num_colors > 0);
    s_cached_bg_r = bg_r;
    s_cached_bg_g = bg_g;
    s_cached_bg_b = bg_b;
    s_cached_comp = comp;
    return num_colors;
}

static bool outbuf_reserve(size_t needed) {
    if (needed <= s_outbuf_cap) return true;
    size_t new_cap = (s_outbuf_cap == 0) ? (256U * 1024U) : s_outbuf_cap;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2U) {
            new_cap = needed;
            break;
        }
        new_cap *= 2U;
    }
    char *nb = (char *)realloc(s_outbuf, new_cap);
    if (!nb) return false;
    s_outbuf = nb;
    s_outbuf_cap = new_cap;
    return true;
}

static inline void outbuf_append_uint(char *buf, size_t *pos, unsigned int val) {
    char tmp[12];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (val % 10U));
        val /= 10U;
    } while (val > 0U);
    size_t p = *pos;
    while (n > 0) {
        buf[p++] = tmp[--n];
    }
    *pos = p;
}

static bool encode_sixel_fast(const unsigned char *indexed, int w, int h, int num_colors, size_t *out_bytes) {
    size_t band_needed = (size_t)SIXEL_MAX_COLORS * (size_t)w;
    if (band_needed > s_band_bits_cap) {
        unsigned char *nb = (unsigned char *)realloc(s_band_bits, band_needed);
        if (!nb) return false;
        s_band_bits = nb;
        s_band_bits_cap = band_needed;
    }

    // Reserve initial header + palette room
    size_t header_est = 64U + (size_t)num_colors * 24U;
    if (!outbuf_reserve(header_est)) return false;

    size_t pos = 0;
    // DCS Sixel introducer (\033Pq) + raster attributes ("1;1;w;h)
    s_outbuf[pos++] = '\033';
    s_outbuf[pos++] = 'P';
    s_outbuf[pos++] = 'q';
    s_outbuf[pos++] = '"';
    s_outbuf[pos++] = '1';
    s_outbuf[pos++] = ';';
    s_outbuf[pos++] = '1';
    s_outbuf[pos++] = ';';
    outbuf_append_uint(s_outbuf, &pos, (unsigned int)w);
    s_outbuf[pos++] = ';';
    outbuf_append_uint(s_outbuf, &pos, (unsigned int)h);

    // Emit palette definitions: #<c>;2;<r%>;<g%>;<b%>
    for (int c = 0; c < num_colors; c++) {
        unsigned int rp = ((unsigned int)s_palette[c * 3 + 0] * 100U + 127U) / 255U;
        unsigned int gp = ((unsigned int)s_palette[c * 3 + 1] * 100U + 127U) / 255U;
        unsigned int bp = ((unsigned int)s_palette[c * 3 + 2] * 100U + 127U) / 255U;
        s_outbuf[pos++] = '#';
        outbuf_append_uint(s_outbuf, &pos, (unsigned int)c);
        s_outbuf[pos++] = ';';
        s_outbuf[pos++] = '2';
        s_outbuf[pos++] = ';';
        outbuf_append_uint(s_outbuf, &pos, rp);
        s_outbuf[pos++] = ';';
        outbuf_append_uint(s_outbuf, &pos, gp);
        s_outbuf[pos++] = ';';
        outbuf_append_uint(s_outbuf, &pos, bp);
    }

    int color_slot[SIXEL_MAX_COLORS];
    for (int i = 0; i < SIXEL_MAX_COLORS; i++) color_slot[i] = -1;

    uint8_t active_colors[SIXEL_MAX_COLORS] = {0};
    int min_x[SIXEL_MAX_COLORS] = {0};
    int max_x[SIXEL_MAX_COLORS] = {0};

    for (int y = 0; y < h; y += 6) {
        int bh = (y + 6 <= h) ? 6 : (h - y);
        int active_count = 0;

        // Single pass over the 6-row band: accumulate per-active-color bitmasks and exact X spans
        for (int r = 0; r < bh; r++) {
            uint8_t bit = (uint8_t)(1U << (unsigned int)r);
            const unsigned char *row = indexed + (size_t)(y + r) * (size_t)w;
            for (int x = 0; x < w; x++) {
                uint8_t c = row[x];
                int slot = color_slot[c];
                if (slot < 0) {
                    slot = active_count++;
                    color_slot[c] = slot;
                    active_colors[slot] = c;
                    memset(s_band_bits + (size_t)slot * (size_t)w, 0, (size_t)w);
                    min_x[slot] = x;
                    max_x[slot] = x;
                } else {
                    if (x < min_x[slot]) min_x[slot] = x;
                    if (x > max_x[slot]) max_x[slot] = x;
                }
                s_band_bits[(size_t)slot * (size_t)w + (size_t)x] |= bit;
            }
        }

        // Worst-case bytes for this band: active_count * (16 + w) + 16
        size_t band_worst = (size_t)active_count * (16U + (size_t)w) + 16U;
        if (!outbuf_reserve(pos + band_worst)) return false;

        char *ob = s_outbuf;
        for (int slot = 0; slot < active_count; slot++) {
            uint8_t c = active_colors[slot];
            color_slot[c] = -1;

            ob[pos++] = '#';
            outbuf_append_uint(ob, &pos, (unsigned int)c);

            int x0 = min_x[slot];
            int x1 = max_x[slot];
            if (x0 >= 4) {
                ob[pos++] = '!';
                outbuf_append_uint(ob, &pos, (unsigned int)x0);
                ob[pos++] = '?';
            } else {
                for (int k = 0; k < x0; k++) ob[pos++] = '?';
            }

            const unsigned char *bits = s_band_bits + (size_t)slot * (size_t)w;
            int x = x0;
            while (x <= x1) {
                unsigned char v = bits[x];
                int run = 1;
                while (x + run <= x1 && bits[x + run] == v) {
                    run++;
                }
                char ch = (char)(v + 63U);
                if (run >= 4) {
                    ob[pos++] = '!';
                    outbuf_append_uint(ob, &pos, (unsigned int)run);
                    ob[pos++] = ch;
                } else {
                    for (int k = 0; k < run; k++) ob[pos++] = ch;
                }
                x += run;
            }

            if (slot + 1 < active_count) {
                ob[pos++] = '$';
            }
        }

        if (y + 6 < h) {
            ob[pos++] = '-';
        }
    }

    if (!outbuf_reserve(pos + 4U)) return false;
    s_outbuf[pos++] = '\033';
    s_outbuf[pos++] = '\\';

    size_t written = fwrite(s_outbuf, 1, pos, stdout);
    if (out_bytes) *out_bytes = written;
    return (written == pos);
}

bool sixel_draw(const fz_pixmap *pix, int col, int row) {
    if (!pix || !pix->samples || pix->w <= 0 || pix->h <= 0) return false;
    if (pix->w > 16384 || pix->h > 16384) return false;
    if (pix->n <= 0 || pix->n > 4) return false;

    // Check multiplication overflow
    size_t total_px = (size_t)pix->w * (size_t)pix->h;
    if (total_px > SIZE_MAX / 4U) return false;

    if (row > 0 && col > 0) printf("\033[%d;%dH", row, col);
    else if (col > 0) printf("\033[%dG", col);

    // Normalize input to RGB888 (comp = 3) or G8 (comp = 1)
    size_t comp = (pix->n >= 3) ? 3U : 1U;
    bool ok = false;

    const unsigned char *samples = nullptr;
    bool needs_conversion = (pix->n == 4 || pix->n == 2 || pix->stride != (ptrdiff_t)pix->w * (ptrdiff_t)pix->n);

    TRACE_SPAN_BEGIN(t_conv);
    if (needs_conversion) {
        size_t needed = total_px * comp;
        if (needed > s_cbuf_cap) {
            unsigned char *nb = (unsigned char *)realloc(s_cbuf, needed);
            if (!nb) {
                TRACE_SPAN_END(t_conv, "sixel", "sixel.convert_rgb", "\"comp\":%zu", comp);
                goto cleanup;
            }
            s_cbuf = nb;
            s_cbuf_cap = needed;
        }

        for (int y = 0; y < pix->h; y++) {
            const unsigned char *src_row = pix->samples + (size_t)y * (size_t)pix->stride;
            unsigned char *dst_row = s_cbuf + (size_t)y * ((size_t)pix->w * comp);

            if (pix->n == 4) {
                for (int x = 0; x < pix->w; x++) {
                    dst_row[x * 3 + 0] = src_row[x * 4 + 0];
                    dst_row[x * 3 + 1] = src_row[x * 4 + 1];
                    dst_row[x * 3 + 2] = src_row[x * 4 + 2];
                }
            } else if (pix->n == 3) {
                memcpy(dst_row, src_row, (size_t)pix->w * 3U);
            } else if (pix->n == 2) {
                for (int x = 0; x < pix->w; x++) {
                    dst_row[x] = src_row[x * 2 + 0];
                }
            } else {
                memcpy(dst_row, src_row, (size_t)pix->w);
            }
        }
        samples = s_cbuf;
    } else {
        samples = pix->samples;
    }
    TRACE_SPAN_END(t_conv, "sixel", "sixel.convert_rgb", "\"comp\":%zu", comp);

    uint8_t bg_r = samples[0];
    uint8_t bg_g = (comp >= 3U) ? samples[1] : bg_r;
    uint8_t bg_b = (comp >= 3U) ? samples[2] : bg_r;

    TRACE_SPAN_BEGIN(t_dither);
    int num_colors = 0;
    if (can_reuse_cached_palette(samples, pix->w, pix->h, comp, bg_r, bg_g, bg_b)) {
        num_colors = s_num_colors;
    } else {
        num_colors = build_adaptive_palette(samples, pix->w, pix->h, comp, bg_r, bg_g, bg_b);
    }
    TRACE_SPAN_END(t_dither, "sixel", "sixel.dither_init", "\"colors\":%d", num_colors);
    if (num_colors <= 0) goto cleanup;

    if (total_px > s_indexed_cap) {
        unsigned char *ni = (unsigned char *)realloc(s_indexed, total_px);
        if (!ni) goto cleanup;
        s_indexed = ni;
        s_indexed_cap = total_px;
    }

    TRACE_SPAN_BEGIN(t_quant);
#ifdef PDFCLI_TRACE
    size_t bg_hits = 0;
    size_t lut_hits = 0;
    size_t lut_misses = 0;
#endif
    uint8_t bg_idx = 0; // Palette slot 0 is always the exact background color

    if (comp == 3U) {
        const unsigned char *p = samples;
        for (size_t i = 0; i < total_px; i++, p += 3) {
            uint8_t r = p[0];
            uint8_t g = p[1];
            uint8_t b = p[2];

            if (r == bg_r && g == bg_g && b == bg_b) {
                s_indexed[i] = bg_idx;
#ifdef PDFCLI_TRACE
                bg_hits++;
#endif
                continue;
            }

            uint16_t key = rgb15_key(r, g, b);
            uint16_t entry = s_lut[key];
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
    } else {
        for (size_t i = 0; i < total_px; i++) {
            uint8_t r = samples[i];
            if (r == bg_r) {
                s_indexed[i] = bg_idx;
#ifdef PDFCLI_TRACE
                bg_hits++;
#endif
                continue;
            }
            uint16_t key = rgb15_key(r, r, r);
            uint16_t entry = s_lut[key];
            if (entry & 0x8000U) {
                s_indexed[i] = (uint8_t)(entry & 0xFFU);
#ifdef PDFCLI_TRACE
                lut_hits++;
#endif
            } else {
                uint8_t bi = find_nearest_palette(r, r, r, num_colors);
                s_lut[key] = (uint16_t)(0x8000U | (uint16_t)bi);
                s_indexed[i] = bi;
#ifdef PDFCLI_TRACE
                lut_misses++;
#endif
            }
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
    if (fflush(stdout) != 0 || ferror(stdout)) {
        ok = false;
    }
    TRACE_SPAN_END(t_fflush, "sixel", "sixel.fflush");
    return ok;
}
