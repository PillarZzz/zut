/*
 * win_translate.c
 *
 * In-place screenshot translation engine:
 *   1. Geometric paragraph/block grouping on local PP-OCRv6 layout boxes
 *   2. Perimeter dominant background sampling, gradient/blur erasure, ink extraction
 *   3. Streaming OpenAI-compatible WinHTTP client (DeepSeek Flash, Qwen-MT, OpenAI, Gemini, Ollama)
 *   4. Auto-fit GDI anti-aliased rendering + selectable translated text layout generation
 */

#include "win_platform.h"
#include <winhttp.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline int clampi(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint32_t bgra_to_rgb(uint32_t px) {
    return px & 0x00FFFFFFu;
}

static inline int rgb_r(uint32_t rgb) { return (int)((rgb >> 16) & 0xFFu); }
static inline int rgb_g(uint32_t rgb) { return (int)((rgb >> 8) & 0xFFu); }
static inline int rgb_b(uint32_t rgb) { return (int)(rgb & 0xFFu); }

static inline int rgb_dist(uint32_t a, uint32_t b) {
    return abs(rgb_r(a) - rgb_r(b)) + abs(rgb_g(a) - rgb_g(b)) + abs(rgb_b(a) - rgb_b(b));
}

static inline int rgb_luma(uint32_t rgb) {
    return (299 * rgb_r(rgb) + 587 * rgb_g(rgb) + 114 * rgb_b(rgb)) / 1000;
}

static inline bool is_cjk(WCHAR c) {
    return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) ||
           (c >= 0xF900 && c <= 0xFAFF);
}

static inline bool is_kana_hangul(WCHAR c) {
    return (c >= 0x3040 && c <= 0x30FF) || (c >= 0xAC00 && c <= 0xD7AF);
}

static inline bool is_translatable_char(WCHAR c) {
    if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z')) return true;
    if (is_cjk(c) || is_kana_hangul(c)) return true;
    if (c >= 0x00C0 && c <= 0x024F) return true; /* Latin Extended */
    if (c >= 0x0400 && c <= 0x04FF) return true; /* Cyrillic */
    if (c >= 0x0370 && c <= 0x03FF) return true; /* Greek */
    return false;
}

static bool has_translatable_wide(const WCHAR *s, int n) {
    int letters = 0;
    for (int i = 0; i < n; ++i) {
        if (is_translatable_char(s[i])) {
            if (++letters >= 1) return true;
        }
    }
    return false;
}

static bool starts_with_bullet(const WCHAR *s, int n) {
    int i = 0;
    while (i < n && (s[i] == L' ' || s[i] == L'\t')) ++i;
    if (i >= n) return false;
    WCHAR c = s[i];
    if (c == 0x2022 || c == 0x00B7 || c == 0x25AA || c == 0x25B8 || c == 0x25CF ||
        c == 0x25CB || c == 0x2023 || c == 0x2043 || c == 0x2219) return true;
    if ((c == L'-' || c == L'*' || c == L'+') && i + 1 < n && s[i + 1] == L' ') return true;
    if (c >= L'0' && c <= L'9') {
        int j = i;
        while (j < n && j - i < 3 && s[j] >= L'0' && s[j] <= L'9') ++j;
        if (j < n && (s[j] == L'.' || s[j] == L')' || s[j] == 0x3001) &&
            (j + 1 >= n || s[j + 1] == L' ' || is_cjk(s[j + 1]))) return true;
    }
    return false;
}

static bool ends_with_sentence_stop(const WCHAR *s, int n) {
    while (n > 0 && (s[n - 1] == L' ' || s[n - 1] == L'\t')) --n;
    if (n <= 0) return false;
    WCHAR c = s[n - 1];
    return c == L'.' || c == L'!' || c == L'?' || c == L':' ||
           c == 0x3002 || c == 0xFF01 || c == 0xFF1F || c == 0xFF1A;
}

/* Quantized 4-bit-per-channel peak cluster to find exact pristine background RGB. */
typedef struct {
    uint16_t hist[4096];
    uint32_t sum_r[4096];
    uint32_t sum_g[4096];
    uint32_t sum_b[4096];
    uint32_t total;
} color_hist_t;

static void hist_add(color_hist_t *h, uint32_t rgb) {
    int r = rgb_r(rgb), g = rgb_g(rgb), b = rgb_b(rgb);
    int idx = ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4);
    if (h->hist[idx] < 65535) {
        h->hist[idx]++;
        h->sum_r[idx] += (uint32_t)r;
        h->sum_g[idx] += (uint32_t)g;
        h->sum_b[idx] += (uint32_t)b;
        h->total++;
    }
}

static uint32_t hist_dominant(const color_hist_t *h, float *out_inlier_ratio) {
    if (!h->total) {
        if (out_inlier_ratio) *out_inlier_ratio = 1.0f;
        return 0xFFFFFFu;
    }
    int best_idx = 0;
    uint32_t best_cnt = 0;
    for (int i = 0; i < 4096; ++i) {
        if (h->hist[i] > best_cnt) {
            best_cnt = h->hist[i];
            best_idx = i;
        }
    }
    int br = (best_idx >> 8) & 15;
    int bg = (best_idx >> 4) & 15;
    int bb = best_idx & 15;
    uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
    for (int dr = -1; dr <= 1; ++dr) {
        int r = br + dr;
        if (r < 0 || r > 15) continue;
        for (int dg = -1; dg <= 1; ++dg) {
            int g = bg + dg;
            if (g < 0 || g > 15) continue;
            for (int db = -1; db <= 1; ++db) {
                int b = bb + db;
                if (b < 0 || b > 15) continue;
                int k = (r << 8) | (g << 4) | b;
                cnt += h->hist[k];
                sr += h->sum_r[k];
                sg += h->sum_g[k];
                sb += h->sum_b[k];
            }
        }
    }
    if (!cnt) {
        if (out_inlier_ratio) *out_inlier_ratio = 0.0f;
        return 0xFFFFFFu;
    }
    if (out_inlier_ratio) *out_inlier_ratio = (float)cnt / (float)h->total;
    uint32_t mr = (uint32_t)(sr / cnt);
    uint32_t mg = (uint32_t)(sg / cnt);
    uint32_t mb = (uint32_t)(sb / cnt);
    return (mr << 16) | (mg << 8) | mb;
}

static bool point_in_other_line(const win_ocr_line_rec_t *lines, uint32_t count,
                                int skip_block_start, int skip_block_end,
                                const int *line_to_block, int my_block, int x, int y) {
    (void)skip_block_start;
    (void)skip_block_end;
    for (uint32_t i = 0; i < count; ++i) {
        if (line_to_block && line_to_block[i] == my_block) continue;
        if (x >= lines[i].left - 1 && x < lines[i].right + 1 &&
            y >= lines[i].top - 1 && y < lines[i].bottom + 1)
            return true;
    }
    return false;
}

static uint32_t sample_line_bg(const uint32_t *px, int w, int h, const win_ocr_line_rec_t *ln) {
    color_hist_t *hist = calloc(1, sizeof(*hist));
    if (!hist) return 0xFFFFFFu;
    int x0 = clampi(ln->left - 2, 0, w - 1);
    int x1 = clampi(ln->right + 2, 0, w - 1);
    int step = max(1, (x1 - x0) / 48);
    int ys[4] = { ln->top - 2, ln->top - 1, ln->bottom, ln->bottom + 1 };
    for (int yi = 0; yi < 4; ++yi) {
        int y = ys[yi];
        if (y < 0 || y >= h) continue;
        const uint32_t *row = px + (size_t)y * (size_t)w;
        for (int x = x0; x <= x1; x += step) hist_add(hist, bgra_to_rgb(row[x]));
    }
    int y0 = clampi(ln->top, 0, h - 1);
    int y1 = clampi(ln->bottom - 1, 0, h - 1);
    int xs[2] = { ln->left - 2, ln->right + 1 };
    for (int xi = 0; xi < 2; ++xi) {
        int x = xs[xi];
        if (x < 0 || x >= w) continue;
        for (int y = y0; y <= y1; y += max(1, (y1 - y0) / 8))
            hist_add(hist, bgra_to_rgb(px[(size_t)y * (size_t)w + x]));
    }
    uint32_t rgb = hist_dominant(hist, NULL);
    free(hist);
    return rgb;
}

/* Check if a strong horizontal separator rule exists between two lines. */
static bool has_divider_between(const uint32_t *px, int w, int h,
                                int x0, int x1, int y0, int y1, uint32_t bg_rgb) {
    if (y1 - y0 < 3 || x1 - x0 < 12) return false;
    x0 = clampi(x0, 0, w - 1);
    x1 = clampi(x1, 0, w - 1);
    int span = x1 - x0 + 1;
    int step = max(1, span / 40);
    for (int y = clampi(y0 + 1, 0, h - 1); y < clampi(y1, 0, h); ++y) {
        const uint32_t *row = px + (size_t)y * (size_t)w;
        int total = 0, diff = 0;
        for (int x = x0; x <= x1; x += step) {
            total++;
            if (rgb_dist(bgra_to_rgb(row[x]), bg_rgb) > 36) diff++;
        }
        if (total > 0 && diff * 100 >= total * 70) return true;
    }
    return false;
}

typedef struct {
    RECT rc;
    RECT last_rc;
    int last_ink_top;
    int last_ink_bot;
    int line_indices[64];
    int line_count;
    int height_sum;
    uint32_t bg_rgb;
    uint32_t fg_rgb;
    bool vertical;
    bool closed;
} group_build_t;

static char *wide_to_utf8_alloc(const WCHAR *ws, int wlen) {
    if (!ws || wlen <= 0) return _strdup("");
    int need = WideCharToMultiByte(CP_UTF8, 0, ws, wlen, NULL, 0, NULL, NULL);
    if (need <= 0) return _strdup("");
    char *out = malloc((size_t)need + 1);
    if (!out) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, ws, wlen, out, need, NULL, NULL);
    out[need] = 0;
    return out;
}

static WCHAR *utf8_to_wide_alloc(const char *s, int len) {
    if (!s || len <= 0) {
        WCHAR *e = calloc(1, sizeof(WCHAR));
        return e;
    }
    int need = MultiByteToWideChar(CP_UTF8, 0, s, len, NULL, 0);
    if (need <= 0) {
        WCHAR *e = calloc(1, sizeof(WCHAR));
        return e;
    }
    WCHAR *out = malloc(((size_t)need + 1) * sizeof(WCHAR));
    if (!out) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, s, len, out, need);
    out[need] = 0;
    return out;
}

static bool is_latin_ascender_or_upper(WCHAR c) {
    if (c >= L'A' && c <= L'Z') return true;
    if (c >= L'0' && c <= L'9') return true;
    return c == L'b' || c == L'd' || c == L'f' || c == L'h' || c == L'k' || c == L'l' || c == L't' ||
           c == L'i' || c == L'j' || c == L'!' || c == L'?' || c == L'(' || c == L')' || c == L'[' ||
           c == L']' || c == L'/' || c == L'@' || c == L'#' || c == L'$' || c == L'%';
}

static bool has_cjk_wide(const WCHAR *s, int n) {
    for (int i = 0; i < n; ++i) {
        if (is_cjk(s[i]) || is_kana_hangul(s[i])) return true;
    }
    return false;
}

static bool is_leading_symbol_char(WCHAR c) {
    if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9')) return false;
    if (is_cjk(c) || is_kana_hangul(c)) return false;
    if (c == L'@' || c == L'#' || c == L'$' || c == L'(' || c == L'[' || c == L'{' ||
        c == L'"' || c == L'\'' || c == L'/' || c == L'\\' || c == L'<' || c == L'-' || c == L'+')
        return false;
    return true;
}

typedef struct {
    RECT rc;
    int ink_top;
    int ink_bot;
    uint32_t fg_rgb;
    int trim_chars;
    bool has_left_icon;
} refined_line_t;

/*
 * Tighten an OCR line's horizontal bounds to actual ink pixels, eliminating
 * DBNet horizontal unclip overshoot and detaching adjacent UI icons/checkmarks
 * (e.g. "(✓)   Inspect...") so icons are never erased or overlapped.
 * Also extracts tight vertical ink span, core foreground color, and whether an
 * isolated graphic bullet/icon sits immediately to the left of the text.
 */
static refined_line_t refine_ocr_line_rect(const uint32_t *px, int w, int h,
                                           const win_ocr_line_rec_t *ln,
                                           const win_ocr_char_span_t *spans,
                                           const WCHAR *chars, uint32_t bg_rgb) {
    RECT cur = {
        clampi(ln->left, 0, w), clampi(ln->top, 0, h),
        clampi(ln->right, 0, w), clampi(ln->bottom, 0, h)
    };
    refined_line_t res = { cur, cur.top, cur.bottom, rgb_luma(bg_rgb) < 135 ? 0xF5F5F5u : 0x1A1A1Au, 0, false };
    int cw = cur.right - cur.left;
    int ch = cur.bottom - cur.top;
    if (ln->vertical || cw < 6 || ch < 6) return res;

    int max_d = 0;
    for (int y = cur.top; y < cur.bottom; ++y) {
        const uint32_t *row = px + (size_t)y * (size_t)w;
        for (int x = cur.left; x < cur.right; ++x) {
            int d = rgb_dist(bgra_to_rgb(row[x]), bg_rgb);
            if (d > max_d) max_d = d;
        }
    }
    if (max_d < 36) return res;

    int ink_t = max(24, max_d * 30 / 100);
    int *col_cnt = calloc((size_t)cw, sizeof(int));
    if (!col_cnt) return res;
    for (int y = cur.top; y < cur.bottom; ++y) {
        const uint32_t *row = px + (size_t)y * (size_t)w;
        for (int i = 0; i < cw; ++i) {
            if (rgb_dist(bgra_to_rgb(row[cur.left + i]), bg_rgb) >= ink_t) col_cnt[i]++;
        }
    }

    /* 1. Trim empty background columns on both sides. */
    int l0 = 0, r0 = cw - 1;
    while (l0 < r0 && col_cnt[l0] == 0) l0++;
    while (r0 > l0 && col_cnt[r0] == 0) r0--;

    /* 2. Use CTC span[0].a and gap analysis to detach clipped leading UI icons. */
    int nch = (int)ln->char_count;
    const WCHAR *s = chars + ln->char_offset;
    const win_ocr_char_span_t *sp = spans ? (spans + ln->char_offset) : NULL;

    /* Find first occupied run [l0..e0] and gap before next run s1. */
    int e0 = l0;
    while (e0 <= r0 && col_cnt[e0] > 0) e0++;
    e0--;
    int s1 = e0 + 1;
    while (s1 <= r0 && col_cnt[s1] == 0) s1++;

    if (s1 <= r0) {
        int blob_w = e0 - l0 + 1;
        int gap_w = s1 - e0 - 1;
        int rest_w = r0 - s1 + 1;
        /* Rough text height from the main body [s1..r0] to scale gap threshold cleanly. */
        int body_top = cur.bottom, body_bot = cur.top;
        for (int y = cur.top; y < cur.bottom; ++y) {
            const uint32_t *row = px + (size_t)y * (size_t)w;
            int cnt = 0;
            for (int i = s1; i <= r0; ++i) {
                if (rgb_dist(bgra_to_rgb(row[cur.left + i]), bg_rgb) >= ink_t) cnt++;
            }
            if (cnt >= 2) {
                if (y < body_top) body_top = y;
                if (y > body_bot) body_bot = y;
            }
        }
        int rough_h = (body_bot >= body_top) ? max(8, body_bot - body_top + 1) : ch;

        /* Check if CTC first word has no early space (e.g. "Inspect...", not "I am..."). */
        bool first_word_long = (nch >= 2 && s[0] != L' ' && s[1] != L' ' && !is_cjk(s[0]));
        bool ctc_starts_after_gap = (sp && nch > 0 && sp[0].a >= cur.left + e0 + max(2, gap_w / 3));

        if (blob_w <= max(24, rough_h * 145 / 100) && rest_w >= max(16, rough_h * 120 / 100)) {
            if ((gap_w >= max(6, rough_h * 45 / 100) && (first_word_long || ctc_starts_after_gap)) ||
                (gap_w >= max(9, rough_h * 68 / 100) && nch >= 3 && is_leading_symbol_char(s[0]) && s[1] == L' ')) {
                l0 = s1;
                res.has_left_icon = true;
                if (nch >= 3 && is_leading_symbol_char(s[0]) && s[1] == L' ') {
                    int skip = 1;
                    while (skip < nch && s[skip] == L' ') skip++;
                    res.trim_chars = skip;
                }
            }
        }
    }

    /* 3. Mirror check on right edge if DBNet unclipped into an adjacent trailing icon. */
    int er = r0;
    while (er >= l0 && col_cnt[er] > 0) er--;
    er++;
    int sr = er - 1;
    while (sr >= l0 && col_cnt[sr] == 0) sr--;
    if (sr >= l0 && sp && nch > 0) {
        int blob_w = r0 - er + 1;
        int gap_w = er - sr - 1;
        bool last_word_long = (nch >= 2 && s[nch - 1] != L' ' && s[nch - 2] != L' ' && !is_cjk(s[nch - 1]));
        bool ctc_ends_before_gap = (sp[nch - 1].b <= cur.left + sr + max(2, gap_w / 3));
        if (blob_w <= max(24, ch * 125 / 100) && gap_w >= max(6, ch * 45 / 100) &&
            (last_word_long || ctc_ends_before_gap)) {
            r0 = sr;
        }
    }

    free(col_cnt);
    if (r0 > l0 + 2) {
        cur.left += l0;
        cur.right = cur.left + (r0 - l0 + 1);
    }
    res.rc = cur;

    /* 4. Measure tight vertical ink bounds and core foreground RGB inside refined text rect. */
    int tmax_d = 0;
    for (int y = cur.top; y < cur.bottom; ++y) {
        const uint32_t *row = px + (size_t)y * (size_t)w;
        for (int x = cur.left; x < cur.right; ++x) {
            int d = rgb_dist(bgra_to_rgb(row[x]), bg_rgb);
            if (d > tmax_d) tmax_d = d;
        }
    }
    int t_det = max(24, tmax_d * 32 / 100);
    int t_core = max(38, tmax_d * 80 / 100);
    int itop = cur.bottom, ibot = cur.top;
    uint64_t sr_ = 0, sg_ = 0, sb_ = 0, sc_ = 0;
    for (int y = cur.top; y < cur.bottom; ++y) {
        const uint32_t *row = px + (size_t)y * (size_t)w;
        int rcnt = 0;
        for (int x = cur.left; x < cur.right; ++x) {
            uint32_t c = bgra_to_rgb(row[x]);
            int d = rgb_dist(c, bg_rgb);
            if (d >= t_det) rcnt++;
            if (d >= t_core) {
                sr_ += (uint32_t)rgb_r(c);
                sg_ += (uint32_t)rgb_g(c);
                sb_ += (uint32_t)rgb_b(c);
                sc_++;
            }
        }
        if (rcnt >= 2) {
            if (y < itop) itop = y;
            if (y > ibot) ibot = y;
        }
    }
    if (ibot >= itop) {
        res.ink_top = itop;
        res.ink_bot = ibot + 1;
    }
    if (sc_ >= 4) {
        res.fg_rgb = (((uint32_t)(sr_ / sc_)) << 16) |
                     (((uint32_t)(sg_ / sc_)) << 8) |
                     ((uint32_t)(sb_ / sc_));
    }

    /* 5. Probe just outside cur.left for a standalone list icon/checkbox/bullet (e.g. "(✓)" or "(::)"). */
    if (!res.has_left_icon && cur.left > 12) {
        int th = max(8, res.ink_bot - res.ink_top);
        int probe_l = max(0, cur.left - min(60, th * 3));
        int probe_r = cur.left - 1;
        int gap_cols = 0, icon_cols = 0, after_icon_gap = 0;
        int state = 0; /* 0=gap before text, 1=icon blob, 2=margin before icon */
        for (int x = probe_r; x >= probe_l; --x) {
            bool has_px = false;
            for (int y = res.ink_top; y < res.ink_bot; ++y) {
                if (rgb_dist(bgra_to_rgb(px[(size_t)y * (size_t)w + x]), bg_rgb) >= 32) {
                    has_px = true;
                    break;
                }
            }
            if (state == 0) {
                if (!has_px) gap_cols++;
                else if (gap_cols >= 4) { state = 1; icon_cols = 1; }
                else break;
            } else if (state == 1) {
                if (has_px) icon_cols++;
                else { state = 2; after_icon_gap = 1; }
            } else {
                if (!has_px) {
                    after_icon_gap++;
                    if (after_icon_gap >= 4) break;
                } else {
                    /* Allow small internal gaps inside multi-dot icons like "(::)" */
                    if (after_icon_gap <= 5 && icon_cols + after_icon_gap < th * 14 / 10) {
                        icon_cols += after_icon_gap + 1;
                        after_icon_gap = 0;
                        state = 1;
                    } else break;
                }
            }
        }
        if (state == 2 && after_icon_gap >= 3 && icon_cols >= 4 && icon_cols <= max(28, th * 16 / 10)) {
            res.has_left_icon = true;
        }
    }

    return res;
}

static int cmp_int_asc(const void *a, const void *b) {
    int va = *(const int *)a, vb = *(const int *)b;
    return (va > vb) - (va < vb);
}

static void analyze_block_style(const uint32_t *px, int w, int h,
                                const win_ocr_line_rec_t *all_lines, uint32_t all_count,
                                const int *line_to_block, int blk_idx,
                                const win_tr_plan_t *plan, win_tr_block_t *blk) {
    color_hist_t *h_all = calloc(1, sizeof(*h_all));
    color_hist_t *h_top = calloc(1, sizeof(*h_top));
    color_hist_t *h_bot = calloc(1, sizeof(*h_bot));
    if (!h_all || !h_top || !h_bot) {
        free(h_all); free(h_top); free(h_bot);
        blk->bg_top = blk->bg_bot = 0xFFFFFFu;
        blk->fg_rgb = 0x1A1A1Au;
        blk->weight = 400;
        blk->visual_cap_h = max(10, blk->avg_line_h * 68 / 100);
        blk->visual_cy = (blk->rc.top + blk->rc.bottom) / 2;
        return;
    }

    int rx0 = clampi(blk->rc.left - 3, 0, w - 1);
    int rx1 = clampi(blk->rc.right + 2, 0, w - 1);
    int ry0 = clampi(blk->rc.top - 3, 0, h - 1);
    int ry1 = clampi(blk->rc.bottom + 2, 0, h - 1);
    int step_x = max(1, (rx1 - rx0) / 80);
    int step_y = max(1, (ry1 - ry0) / 48);

    for (int off = 1; off <= 3; ++off) {
        int yt = blk->rc.top - off;
        if (yt >= 0 && yt < h) {
            const uint32_t *row = px + (size_t)yt * (size_t)w;
            for (int x = rx0; x <= rx1; x += step_x) {
                if (point_in_other_line(all_lines, all_count, 0, 0, line_to_block, blk_idx, x, yt)) continue;
                uint32_t c = bgra_to_rgb(row[x]);
                hist_add(h_all, c);
                hist_add(h_top, c);
            }
        }
        int yb = blk->rc.bottom - 1 + off;
        if (yb >= 0 && yb < h) {
            const uint32_t *row = px + (size_t)yb * (size_t)w;
            for (int x = rx0; x <= rx1; x += step_x) {
                if (point_in_other_line(all_lines, all_count, 0, 0, line_to_block, blk_idx, x, yb)) continue;
                uint32_t c = bgra_to_rgb(row[x]);
                hist_add(h_all, c);
                hist_add(h_bot, c);
            }
        }
        int xl = blk->rc.left - off;
        if (xl >= 0 && xl < w) {
            for (int y = ry0; y <= ry1; y += step_y) {
                if (point_in_other_line(all_lines, all_count, 0, 0, line_to_block, blk_idx, xl, y)) continue;
                hist_add(h_all, bgra_to_rgb(px[(size_t)y * (size_t)w + xl]));
            }
        }
        int xr = blk->rc.right - 1 + off;
        if (xr >= 0 && xr < w) {
            for (int y = ry0; y <= ry1; y += step_y) {
                if (point_in_other_line(all_lines, all_count, 0, 0, line_to_block, blk_idx, xr, y)) continue;
                hist_add(h_all, bgra_to_rgb(px[(size_t)y * (size_t)w + xr]));
            }
        }
    }

    float inlier = 1.0f, inlier_t = 1.0f, inlier_b = 1.0f;
    uint32_t bg = hist_dominant(h_all, &inlier);
    uint32_t bg_t = h_top->total >= 4 ? hist_dominant(h_top, &inlier_t) : bg;
    uint32_t bg_b = h_bot->total >= 4 ? hist_dominant(h_bot, &inlier_b) : bg;

    /* Treat gentle vertical gradients as clean; high perimeter variance as complex photo/texture. */
    if (inlier < 0.62f && (inlier_t < 0.68f || inlier_b < 0.68f)) {
        blk->is_complex = true;
        blk->bg_top = bg;
        blk->bg_bot = bg;
    } else if (rgb_dist(bg_t, bg_b) <= 68 && inlier_t >= 0.68f && inlier_b >= 0.68f) {
        blk->is_complex = false;
        blk->bg_top = bg_t;
        blk->bg_bot = bg_b;
    } else {
        blk->is_complex = (inlier < 0.58f);
        blk->bg_top = bg;
        blk->bg_bot = bg;
    }

    /*
     * Measure exact per-line typography metrics directly from source pixels:
     *   - tight cap/ideograph vertical span [ink_top .. body_bot]
     *   - pristine core foreground color (top-15% stroke-center pixels, immune to AA dilution)
     *   - exact stem stroke width ratio (horizontal run length / cap_h) for Light/Regular/Semibold/Bold
     */
    int max_d = 0;
    for (int li = 0; li < blk->line_count; ++li) {
        RECT lr = plan->line_rects[blk->line_start + li];
        int lx0 = clampi(lr.left, 0, w - 1), lx1 = clampi(lr.right - 1, 0, w - 1);
        int ly0 = clampi(lr.top, 0, h - 1), ly1 = clampi(lr.bottom - 1, 0, h - 1);
        for (int y = ly0; y <= ly1; ++y) {
            const uint32_t *row = px + (size_t)y * (size_t)w;
            for (int x = lx0; x <= lx1; ++x) {
                int d = rgb_dist(bgra_to_rgb(row[x]), bg);
                if (d > max_d) max_d = d;
            }
        }
    }

    int core_thresh = max(42, max_d * 82 / 100);
    int stroke_thresh = max(32, max_d * 52 / 100);
    int detect_thresh = max(24, max_d * 32 / 100);

    /* Accumulate pristine foreground ink RGB from core stroke centers (no 4-bit bin blurring). */
    uint64_t fg_sr = 0, fg_sg = 0, fg_sb = 0, fg_cnt = 0;
    for (int pass = 0; pass < 2 && fg_cnt < 12; ++pass) {
        int th = (pass == 0) ? core_thresh : max(34, max_d * 68 / 100);
        fg_sr = fg_sg = fg_sb = fg_cnt = 0;
        for (int li = 0; li < blk->line_count; ++li) {
            RECT lr = plan->line_rects[blk->line_start + li];
            int lx0 = clampi(lr.left, 0, w - 1), lx1 = clampi(lr.right - 1, 0, w - 1);
            int ly0 = clampi(lr.top, 0, h - 1), ly1 = clampi(lr.bottom - 1, 0, h - 1);
            for (int y = ly0; y <= ly1; ++y) {
                const uint32_t *row = px + (size_t)y * (size_t)w;
                for (int x = lx0; x <= lx1; ++x) {
                    uint32_t c = bgra_to_rgb(row[x]);
                    if (rgb_dist(c, bg) >= th) {
                        fg_sr += (uint32_t)rgb_r(c);
                        fg_sg += (uint32_t)rgb_g(c);
                        fg_sb += (uint32_t)rgb_b(c);
                        fg_cnt++;
                    }
                }
            }
        }
    }

    uint32_t fg;
    if (fg_cnt >= 4) {
        fg = (((uint32_t)(fg_sr / fg_cnt)) << 16) |
             (((uint32_t)(fg_sg / fg_cnt)) << 8) |
             ((uint32_t)(fg_sb / fg_cnt));
    } else {
        fg = rgb_luma(bg) < 135 ? 0xF5F5F5u : 0x1A1A1Au;
    }
    if (abs(rgb_luma(fg) - rgb_luma(bg)) < 56 && rgb_dist(fg, bg) < 100) {
        fg = rgb_luma(bg) < 135 ? 0xF5F5F5u : 0x1A1A1Au;
    }
    blk->fg_rgb = fg;

    /* Analyze source script (CJK vs Latin & whether ascenders/uppercase exist). */
    bool has_asc = false;
    int cjk_chars = 0, lat_chars = 0;
    if (blk->src_utf8) {
        WCHAR *sw = utf8_to_wide_alloc(blk->src_utf8, (int)strlen(blk->src_utf8));
        if (sw) {
            for (const WCHAR *p = sw; *p; ++p) {
                if (is_cjk(*p) || is_kana_hangul(*p)) { cjk_chars++; has_asc = true; }
                else if ((*p >= L'A' && *p <= L'Z') || (*p >= L'a' && *p <= L'z')) {
                    lat_chars++;
                    if (is_latin_ascender_or_upper(*p)) has_asc = true;
                } else if (is_latin_ascender_or_upper(*p)) {
                    has_asc = true;
                }
            }
            free(sw);
        }
    }
    blk->src_cjk = (cjk_chars > 0 && cjk_chars * 3 >= lat_chars);

    int cap_hs[64];
    int cap_n = 0;
    int line_cys[64];
    int cy_n = 0;
    int tight_top = blk->rc.bottom, tight_bot = blk->rc.top;
    double run_sum = 0.0;
    int run_cnt = 0;

    for (int li = 0; li < blk->line_count && li < 64; ++li) {
        RECT lr = plan->line_rects[blk->line_start + li];
        int lx0 = clampi(lr.left, 0, w - 1), lx1 = clampi(lr.right - 1, 0, w - 1);
        int ly0 = clampi(lr.top, 0, h - 1), ly1 = clampi(lr.bottom - 1, 0, h - 1);
        int lh = ly1 - ly0 + 1;
        if (lh <= 0 || lx1 <= lx0) continue;

        int *rcnt = calloc((size_t)lh, sizeof(int));
        if (!rcnt) continue;
        int peak = 0;
        for (int y = ly0; y <= ly1; ++y) {
            const uint32_t *row = px + (size_t)y * (size_t)w;
            int cnt = 0;
            for (int x = lx0; x <= lx1; ++x) {
                if (rgb_dist(bgra_to_rgb(row[x]), bg) >= detect_thresh) cnt++;
            }
            rcnt[y - ly0] = cnt;
            if (cnt > peak) peak = cnt;
        }
        if (peak >= 2) {
            int thr_top = max(2, peak * 11 / 100);
            int thr_body = max(2, peak * 30 / 100);
            int itop = -1, ibot = -1, btop = -1, bbot = -1;
            for (int j = 0; j < lh; ++j) {
                if (rcnt[j] >= thr_top) {
                    if (itop < 0) itop = j;
                    ibot = j;
                }
                if (rcnt[j] >= thr_body) {
                    if (btop < 0) btop = j;
                    bbot = j;
                }
            }
            if (itop >= 0 && bbot >= itop) {
                int y_cap_top = ly0 + itop;
                int y_base = ly0 + bbot;
                int y_ink_bot = ly0 + max(ibot, bbot);
                if (y_cap_top < tight_top) tight_top = y_cap_top;
                if (y_ink_bot + 1 > tight_bot) tight_bot = y_ink_bot + 1;

                int ch_meas = y_base - y_cap_top + 1;
                if (!blk->src_cjk && !has_asc && btop >= 0 && (btop - itop) <= 1) {
                    /* All-lowercase without ascenders: x-height is ~73% of cap-height. */
                    ch_meas = (ch_meas * 136 + 50) / 100;
                }
                cap_hs[cap_n++] = max(7, ch_meas);
                line_cys[cy_n++] = (y_cap_top + y_base) / 2;

                /* Measure horizontal stem stroke run lengths in the middle x-height/body band. */
                int band_y0 = ly0 + (btop >= 0 ? btop : itop) + max(1, (bbot - (btop >= 0 ? btop : itop)) / 5);
                int band_y1 = ly0 + bbot - max(1, (bbot - (btop >= 0 ? btop : itop)) / 5);
                int max_stem = max(3, ch_meas * 52 / 100);
                for (int y = band_y0; y <= band_y1; ++y) {
                    const uint32_t *row = px + (size_t)y * (size_t)w;
                    int r = 0;
                    for (int x = lx0; x <= lx1; ++x) {
                        if (rgb_dist(bgra_to_rgb(row[x]), bg) >= stroke_thresh) {
                            r++;
                        } else if (r > 0) {
                            if (r <= max_stem) { run_sum += (double)r; run_cnt++; }
                            r = 0;
                        }
                    }
                    if (r > 0 && r <= max_stem) { run_sum += (double)r; run_cnt++; }
                }
            }
        }
        free(rcnt);
    }

    if (cap_n > 0) {
        qsort(cap_hs, (size_t)cap_n, sizeof(int), cmp_int_asc);
        blk->visual_cap_h = cap_hs[cap_n / 2];
    } else {
        blk->visual_cap_h = max(9, blk->avg_line_h * 64 / 100);
    }
    if (cy_n > 0) {
        blk->visual_cy = line_cys[0];
        if (cy_n >= 2) {
            int pitch_sum = 0;
            for (int k = 1; k < cy_n; ++k) pitch_sum += max(8, line_cys[k] - line_cys[k - 1]);
            blk->line_pitch = pitch_sum / (cy_n - 1);
        } else {
            blk->line_pitch = blk->avg_line_h;
        }
    } else {
        blk->visual_cy = (blk->rc.top + blk->rc.bottom) / 2;
        blk->line_pitch = blk->avg_line_h;
    }

    /* Classify optical font weight from stem-width / cap-height ratio. */
    double stem_ratio = (run_cnt >= 6 && blk->visual_cap_h > 0)
                        ? (run_sum / (double)run_cnt) / (double)blk->visual_cap_h
                        : 0.16;
    if (blk->src_cjk) {
        if (stem_ratio >= 0.185) blk->weight = 700;
        else if (stem_ratio >= 0.150) blk->weight = 600;
        else if (stem_ratio <= 0.095) blk->weight = 300;
        else blk->weight = 400;
    } else {
        /* Measured on real UI text: Light <=0.118, Regular ~0.14-0.172, Semibold >=0.176, Bold >=0.218 */
        if (stem_ratio >= 0.218) blk->weight = 700;
        else if (stem_ratio >= 0.176) blk->weight = 600;
        else if (stem_ratio <= 0.118) blk->weight = 300;
        else blk->weight = 400;
    }
    blk->bold = (blk->weight >= 600);

    /* Detect alignment (left / center / right). */
    blk->align = 0;
    if (blk->line_count >= 2) {
        int min_l = INT_MAX, max_l = INT_MIN;
        int min_r = INT_MAX, max_r = INT_MIN;
        int min_c = INT_MAX, max_c = INT_MIN;
        for (int li = 0; li < blk->line_count; ++li) {
            RECT lr = plan->line_rects[blk->line_start + li];
            int cx = (lr.left + lr.right) / 2;
            if (lr.left < min_l) min_l = lr.left;
            if (lr.left > max_l) max_l = lr.left;
            if (lr.right < min_r) min_r = lr.right;
            if (lr.right > max_r) max_r = lr.right;
            if (cx < min_c) min_c = cx;
            if (cx > max_c) max_c = cx;
        }
        int sl = max_l - min_l, sc = max_c - min_c, sr = max_r - min_r;
        int min_spread = max(10, blk->avg_line_h / 2);
        if (sl >= min_spread && sr >= min_spread && sc * 2 < sl && sc <= max(10, blk->avg_line_h)) blk->align = 1;
        else if (sl >= min_spread && sr * 2 < sl && sr <= max(8, blk->avg_line_h / 2)) blk->align = 2;
    } else if (!blk->is_complex && blk->line_count == 1) {
        /* Detect centered button/pill labels by checking symmetric uniform-color padding. */
        int mid_y = clampi(blk->visual_cy, 0, h - 1);
        int max_probe = min(140, max(24, (blk->rc.right - blk->rc.left)));
        int pl = 0, pr = 0;
        for (int dx = 2; dx <= max_probe; ++dx) {
            int x = blk->rc.left - dx;
            if (x < 0 || point_in_other_line(all_lines, all_count, 0, 0, line_to_block, blk_idx, x, mid_y)) break;
            if (rgb_dist(bgra_to_rgb(px[(size_t)mid_y * (size_t)w + x]), bg) > 26) break;
            pl = dx;
        }
        for (int dx = 2; dx <= max_probe; ++dx) {
            int x = blk->rc.right - 1 + dx;
            if (x >= w || point_in_other_line(all_lines, all_count, 0, 0, line_to_block, blk_idx, x, mid_y)) break;
            if (rgb_dist(bgra_to_rgb(px[(size_t)mid_y * (size_t)w + x]), bg) > 26) break;
            pr = dx;
        }
        if (pl >= 10 && pr >= 10 && pl < max_probe && pr < max_probe &&
            abs(pl - pr) <= max(6, min(pl, pr) / 3)) {
            int pad = min(pl, pr) - 3;
            if (pad > 0) {
                blk->align = 1;
                blk->rc.left = max(0, blk->rc.left - pad);
                blk->rc.right = min(w, blk->rc.right + pad);
            }
        }
    }

    /* Probe safe empty margin rightward and downward for slight text expansion. */
    int bw = max(1, blk->rc.right - blk->rc.left);
    int bh = max(1, blk->rc.bottom - blk->rc.top);
    int max_er = min(w - 2 - blk->rc.right, min(140, max(36, bw / 2)));
    int er = 0;
    if (!blk->is_complex && max_er > 4) {
        int y_lo = clampi(blk->rc.top + 2, 0, h - 1);
        int y_hi = clampi(blk->rc.bottom - 2, 0, h - 1);
        int sy = max(1, (y_hi - y_lo) / 6);
        for (int dx = 1; dx <= max_er; ++dx) {
            int x = blk->rc.right + dx;
            bool clear = true;
            for (int y = y_lo; y <= y_hi; y += sy) {
                if (point_in_other_line(all_lines, all_count, 0, 0, line_to_block, blk_idx, x + 4, y) ||
                    rgb_dist(bgra_to_rgb(px[(size_t)y * (size_t)w + x]), bg) > 28) {
                    clear = false;
                    break;
                }
            }
            if (!clear) break;
            er = dx;
        }
    }
    blk->expand_r = er;

    int max_eb = min(h - 2 - blk->rc.bottom, min(96, max(20, bh / 2)));
    int eb = 0;
    if (!blk->is_complex && max_eb > 4) {
        int x_lo = clampi(blk->rc.left + 2, 0, w - 1);
        int x_hi = clampi(blk->rc.right - 2, 0, w - 1);
        int sx = max(1, (x_hi - x_lo) / 10);
        for (int dy = 1; dy <= max_eb; ++dy) {
            int y = blk->rc.bottom + dy;
            bool clear = true;
            for (int x = x_lo; x <= x_hi; x += sx) {
                if (point_in_other_line(all_lines, all_count, 0, 0, line_to_block, blk_idx, x, y + 4) ||
                    rgb_dist(bgra_to_rgb(px[(size_t)y * (size_t)w + x]), bg) > 28) {
                    clear = false;
                    break;
                }
            }
            if (!clear) break;
            eb = dy;
        }
    }
    blk->expand_b = eb;

    /* Compute safe erase box hugging refined text bounds without bleeding into left icons. */
    int etop = (tight_top < tight_bot) ? min(blk->rc.top, tight_top) : blk->rc.top;
    int ebot = (tight_top < tight_bot) ? max(blk->rc.bottom, tight_bot) : blk->rc.bottom;
    blk->erase_rc = (RECT){
        clampi(blk->rc.left - 1, 0, w),
        clampi(etop - 2, 0, h),
        clampi(blk->rc.right + 2, 0, w),
        clampi(ebot + 2, 0, h),
    };
    blk->drawn_rc = blk->rc;

    free(h_all);
    free(h_top);
    free(h_bot);
}

/* Harmonize sibling list items / columns so identical UI rows share exact x-alignment, size & shade. */
static void harmonize_peer_blocks(win_tr_plan_t *plan, int w) {
    if (!plan || plan->block_count < 2) return;
    int n = plan->block_count;

    /* 1. Align left margins of stacked left-aligned blocks within 5px of each other. */
    bool *used = calloc((size_t)n, sizeof(bool));
    if (used) {
        for (int i = 0; i < n; ++i) {
            if (used[i] || plan->blocks[i].align != 0 || plan->blocks[i].vertical) continue;
            int idxs[64], xs[64], cnt = 0;
            idxs[cnt] = i; xs[cnt] = plan->blocks[i].rc.left; cnt++;
            used[i] = true;
            int ref_x = plan->blocks[i].rc.left;
            int ref_h = plan->blocks[i].visual_cap_h;
            for (int j = i + 1; j < n && cnt < 64; ++j) {
                if (used[j] || plan->blocks[j].align != 0 || plan->blocks[j].vertical) continue;
                int dx = abs(plan->blocks[j].rc.left - ref_x);
                int dh = abs(plan->blocks[j].visual_cap_h - ref_h);
                if (dx <= 5 && dh * 100 <= max(1, ref_h) * 25) {
                    idxs[cnt] = j;
                    xs[cnt] = plan->blocks[j].rc.left;
                    cnt++;
                    used[j] = true;
                }
            }
            if (cnt >= 2) {
                qsort(xs, (size_t)cnt, sizeof(int), cmp_int_asc);
                int target_x = xs[cnt / 2];
                for (int k = 0; k < cnt; ++k) {
                    win_tr_block_t *b = &plan->blocks[idxs[k]];
                    int shift = target_x - b->rc.left;
                    b->rc.left = clampi(target_x, 0, w - 4);
                    if (shift < 0) b->erase_rc.left = min(b->erase_rc.left, max(0, target_x - 1));
                    b->drawn_rc.left = b->rc.left;
                }
            }
        }
        memset(used, 0, (size_t)n * sizeof(bool));

        /* 2. Harmonize near-identical visual_cap_h values (within ±12%) across peer blocks. */
        for (int i = 0; i < n; ++i) {
            if (used[i]) continue;
            int idxs[64], hs[64], cnt = 0;
            idxs[cnt] = i; hs[cnt] = plan->blocks[i].visual_cap_h; cnt++;
            used[i] = true;
            int ref_h = plan->blocks[i].visual_cap_h;
            for (int j = i + 1; j < n && cnt < 64; ++j) {
                if (used[j]) continue;
                if (abs(plan->blocks[j].visual_cap_h - ref_h) * 100 <= max(1, ref_h) * 12) {
                    idxs[cnt] = j;
                    hs[cnt] = plan->blocks[j].visual_cap_h;
                    cnt++;
                    used[j] = true;
                }
            }
            if (cnt >= 2) {
                qsort(hs, (size_t)cnt, sizeof(int), cmp_int_asc);
                int med = hs[cnt / 2];
                for (int k = 0; k < cnt; ++k) plan->blocks[idxs[k]].visual_cap_h = med;
            }
        }
        memset(used, 0, (size_t)n * sizeof(bool));

        /* 3. Harmonize near-identical ink colors (rgb_dist <= 28) on matching backgrounds. */
        for (int i = 0; i < n; ++i) {
            if (used[i]) continue;
            int idxs[64], cnt = 0;
            uint32_t sr = rgb_r(plan->blocks[i].fg_rgb);
            uint32_t sg = rgb_g(plan->blocks[i].fg_rgb);
            uint32_t sb = rgb_b(plan->blocks[i].fg_rgb);
            idxs[cnt++] = i;
            used[i] = true;
            for (int j = i + 1; j < n && cnt < 64; ++j) {
                if (used[j]) continue;
                if (rgb_dist(plan->blocks[j].bg_top, plan->blocks[i].bg_top) <= 32 &&
                    rgb_dist(plan->blocks[j].fg_rgb, plan->blocks[i].fg_rgb) <= 28) {
                    idxs[cnt++] = j;
                    sr += (uint32_t)rgb_r(plan->blocks[j].fg_rgb);
                    sg += (uint32_t)rgb_g(plan->blocks[j].fg_rgb);
                    sb += (uint32_t)rgb_b(plan->blocks[j].fg_rgb);
                    used[j] = true;
                }
            }
            if (cnt >= 2) {
                uint32_t avg = ((sr / (uint32_t)cnt) << 16) | ((sg / (uint32_t)cnt) << 8) | (sb / (uint32_t)cnt);
                for (int k = 0; k < cnt; ++k) plan->blocks[idxs[k]].fg_rgb = avg;
            }
        }
        free(used);
    }
}

win_tr_plan_t *win_tr_build_plan(const uint32_t *bgra, int w, int h, const win_ocr_layout_t *layout) {
    if (!bgra || w <= 0 || h <= 0 || !layout || !layout->line_count) return NULL;
    uint32_t n = layout->line_count;
    const win_ocr_line_rec_t *lines = win_ocr_layout_lines(layout);
    const win_ocr_char_span_t *spans = win_ocr_layout_spans(layout);
    const WCHAR *chars = win_ocr_layout_chars(layout);

    uint32_t *line_bgs = malloc((size_t)n * sizeof(uint32_t));
    refined_line_t *refined = calloc((size_t)n, sizeof(*refined));
    group_build_t *groups = calloc((size_t)n, sizeof(*groups));
    int *line_to_group = malloc((size_t)n * sizeof(int));
    if (!line_bgs || !refined || !groups || !line_to_group) {
        free(line_bgs); free(refined); free(groups); free(line_to_group);
        return NULL;
    }

    for (uint32_t i = 0; i < n; ++i) {
        line_bgs[i] = sample_line_bg(bgra, w, h, &lines[i]);
        refined[i] = refine_ocr_line_rect(bgra, w, h, &lines[i], spans, chars, line_bgs[i]);
        line_to_group[i] = -1;
    }

    int gcount = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const win_ocr_line_rec_t *ln = &lines[i];
        if (!ln->char_count) continue;
        RECT cur = refined[i].rc;
        int cur_h = max(1, cur.bottom - cur.top);
        int cur_ink_h = max(6, refined[i].ink_bot - refined[i].ink_top);
        int tr = refined[i].trim_chars;
        const WCHAR *cur_s = chars + ln->char_offset + tr;
        int cur_slen = max(0, (int)ln->char_count - tr);
        int best_g = -1;

        if (!ln->vertical && !refined[i].has_left_icon) {
            bool cur_bullet = starts_with_bullet(cur_s, cur_slen);
            for (int gi = gcount - 1; gi >= 0; --gi) {
                group_build_t *g = &groups[gi];
                if (g->vertical || g->closed || g->line_count >= 64) continue;
                int last_li = g->line_indices[g->line_count - 1];
                const win_ocr_line_rec_t *prev = &lines[last_li];
                if (prev->row == ln->row) continue; /* side-by-side columns */

                int prev_h = max(1, g->last_rc.bottom - g->last_rc.top);
                int prev_ink_h = max(6, g->last_ink_bot - g->last_ink_top);
                int lh = min(prev_h, cur_h), lh_max = max(prev_h, cur_h);
                if (lh_max * 100 > lh * 140) continue;

                int ink_lh = min(prev_ink_h, cur_ink_h);
                int dy_ink = refined[i].ink_top - g->last_ink_bot;
                if (dy_ink < -(ink_lh * 30 / 100) || dy_ink > max(6, ink_lh * 90 / 100)) continue;

                int ov_l = max(g->rc.left, cur.left);
                int ov_r = min(g->rc.right, cur.right);
                if (ov_r - ov_l < max(4, lh / 2)) continue;

                int gw = max(1, g->rc.right - g->rc.left);
                int left_diff = abs(cur.left - g->rc.left);
                int right_diff = abs(cur.right - g->rc.right);
                int center_diff = abs((cur.left + cur.right) / 2 - (g->rc.left + g->rc.right) / 2);
                bool first_indent = (g->line_count == 1 && g->rc.left > cur.left &&
                                     g->rc.left - cur.left <= max(24, lh * 26 / 10) &&
                                     right_diff <= max(24, lh * 2));
                bool align_ok = (left_diff <= max(14, lh * 115 / 100)) || first_indent ||
                                (center_diff <= max(14, lh * 95 / 100)) ||
                                (right_diff <= max(14, lh));
                if (!align_ok) continue;
                if (cur_bullet) continue;

                const WCHAR *prev_s = chars + prev->char_offset + refined[last_li].trim_chars;
                int prev_slen = max(0, (int)prev->char_count - refined[last_li].trim_chars);
                int prev_w = max(1, g->last_rc.right - g->last_rc.left);
                if (g->line_count >= 1 && ends_with_sentence_stop(prev_s, prev_slen) &&
                    prev_w * 100 < gw * 72) continue;

                if (rgb_dist(g->bg_rgb, line_bgs[i]) > 48) continue;
                /* Never merge lines with distinct text ink colors (e.g. muted item + bright active item). */
                if (rgb_dist(g->fg_rgb, refined[i].fg_rgb) > 54) continue;
                if (has_divider_between(bgra, w, h, ov_l, ov_r, g->last_ink_bot, refined[i].ink_top, g->bg_rgb))
                    continue;

                best_g = gi;
                break;
            }
        }

        if (best_g >= 0) {
            group_build_t *g = &groups[best_g];
            g->line_indices[g->line_count++] = (int)i;
            g->last_rc = cur;
            g->last_ink_top = refined[i].ink_top;
            g->last_ink_bot = refined[i].ink_bot;
            g->rc.left = min(g->rc.left, cur.left);
            g->rc.top = min(g->rc.top, cur.top);
            g->rc.right = max(g->rc.right, cur.right);
            g->rc.bottom = max(g->rc.bottom, cur.bottom);
            g->height_sum += cur_h;
            line_to_group[i] = best_g;
        } else {
            group_build_t *g = &groups[gcount];
            g->rc = cur;
            g->last_rc = cur;
            g->last_ink_top = refined[i].ink_top;
            g->last_ink_bot = refined[i].ink_bot;
            g->line_indices[0] = (int)i;
            g->line_count = 1;
            g->height_sum = cur_h;
            g->bg_rgb = line_bgs[i];
            g->fg_rgb = refined[i].fg_rgb;
            g->vertical = ln->vertical != 0;
            line_to_group[i] = gcount;
            gcount++;
        }
    }

    win_tr_plan_t *plan = calloc(1, sizeof(*plan));
    if (!plan) {
        free(line_bgs); free(refined); free(groups); free(line_to_group);
        return NULL;
    }
    int max_blocks = min(gcount, 128);
    plan->blocks = calloc((size_t)max(1, max_blocks), sizeof(win_tr_block_t));
    plan->line_rects = calloc((size_t)n, sizeof(RECT));
    int *line_to_block = malloc((size_t)n * sizeof(int));
    if (!plan->blocks || !plan->line_rects || !line_to_block) {
        free(line_to_block);
        win_tr_free_plan(plan);
        free(line_bgs); free(refined); free(groups); free(line_to_group);
        return NULL;
    }
    for (uint32_t i = 0; i < n; ++i) line_to_block[i] = -1;

    for (int gi = 0; gi < gcount && plan->block_count < 128; ++gi) {
        group_build_t *g = &groups[gi];
        /* Join constituent OCR lines into one natural paragraph string. */
        size_t cap = 4;
        for (int k = 0; k < g->line_count; ++k) cap += lines[g->line_indices[k]].char_count + 2;
        WCHAR *joined = malloc(cap * sizeof(WCHAR));
        if (!joined) continue;
        int jn = 0;
        for (int k = 0; k < g->line_count; ++k) {
            int li = g->line_indices[k];
            const win_ocr_line_rec_t *ln = &lines[li];
            int tr = refined[li].trim_chars;
            const WCHAR *s = chars + ln->char_offset + tr;
            int len = max(0, (int)ln->char_count - tr);
            if (jn > 0 && len > 0) {
                WCHAR prev_c = joined[jn - 1];
                WCHAR next_c = s[0];
                if (prev_c == L'-' && next_c >= L'a' && next_c <= L'z') {
                    jn--; /* de-hyphenate wrapped English word */
                } else if (!is_cjk(prev_c) && !is_cjk(next_c) && prev_c != L' ' && next_c != L' ') {
                    joined[jn++] = L' ';
                }
            }
            if (len > 0) {
                memcpy(joined + jn, s, (size_t)len * sizeof(WCHAR));
                jn += len;
            }
        }
        joined[jn] = 0;

        if (!has_translatable_wide(joined, jn)) {
            free(joined);
            continue;
        }
        char *utf8 = wide_to_utf8_alloc(joined, jn);
        free(joined);
        if (!utf8) continue;

        int bi = plan->block_count++;
        win_tr_block_t *blk = &plan->blocks[bi];
        blk->rc = g->rc;
        blk->line_start = plan->line_rect_count;
        blk->line_count = g->line_count;
        blk->avg_line_h = max(8, g->height_sum / max(1, g->line_count));
        blk->vertical = g->vertical;
        blk->src_utf8 = utf8;
        for (int k = 0; k < g->line_count; ++k) {
            int li = g->line_indices[k];
            plan->line_rects[plan->line_rect_count++] = refined[li].rc;
            line_to_block[li] = bi;
        }
    }

    for (int bi = 0; bi < plan->block_count; ++bi) {
        analyze_block_style(bgra, w, h, lines, n, line_to_block, bi, plan, &plan->blocks[bi]);
    }
    harmonize_peer_blocks(plan, w);

    free(line_to_block);
    free(line_bgs);
    free(refined);
    free(groups);
    free(line_to_group);

    if (!plan->block_count) {
        win_tr_free_plan(plan);
        return NULL;
    }
    return plan;
}

void win_tr_free_plan(win_tr_plan_t *plan) {
    if (!plan) return;
    if (plan->blocks) {
        for (int i = 0; i < plan->block_count; ++i) {
            free(plan->blocks[i].src_utf8);
            free(plan->blocks[i].dst_wide);
        }
        free(plan->blocks);
    }
    free(plan->line_rects);
    free(plan);
}

/* ---------- In-Place Erasure & Anti-Aliased Typography Rendering ---------- */

static void erase_complex_backdrop(const uint32_t *orig_px, uint32_t *dst_px,
                                   int w, int h, RECT r, uint32_t bg_rgb) {
    int x0 = clampi(r.left, 0, w), y0 = clampi(r.top, 0, h);
    int x1 = clampi(r.right, 0, w), y1 = clampi(r.bottom, 0, h);
    int rw = x1 - x0, rh = y1 - y0;
    if (rw <= 0 || rh <= 0) return;

    uint32_t *tmp = malloc((size_t)rw * (size_t)rh * sizeof(uint32_t));
    if (!tmp) return;
    int rad = 5;
    /* Horizontal pass */
    for (int y = 0; y < rh; ++y) {
        const uint32_t *srow = orig_px + (size_t)(y0 + y) * (size_t)w;
        uint32_t *trow = tmp + (size_t)y * (size_t)rw;
        for (int x = 0; x < rw; ++x) {
            int gx = x0 + x;
            int a = clampi(gx - rad, 0, w - 1), b = clampi(gx + rad, 0, w - 1);
            int cnt = b - a + 1;
            uint32_t sr = 0, sg = 0, sb = 0;
            for (int k = a; k <= b; ++k) {
                uint32_t c = srow[k];
                sr += (c >> 16) & 0xFFu;
                sg += (c >> 8) & 0xFFu;
                sb += c & 0xFFu;
            }
            trow[x] = ((sr / (uint32_t)cnt) << 16) | ((sg / (uint32_t)cnt) << 8) | (sb / (uint32_t)cnt);
        }
    }
    /* Vertical pass + soft rounded pill tint */
    uint32_t br = (uint32_t)rgb_r(bg_rgb), bg = (uint32_t)rgb_g(bg_rgb), bb = (uint32_t)rgb_b(bg_rgb);
    float corner = (float)min(5, min(rw, rh) / 3);
    for (int y = 0; y < rh; ++y) {
        uint32_t *drow = dst_px + (size_t)(y0 + y) * (size_t)w;
        int ya = max(0, y - rad), yb = min(rh - 1, y + rad);
        int cnt = yb - ya + 1;
        for (int x = 0; x < rw; ++x) {
            /* Soft rounded rectangle mask */
            float dx = 0.0f, dy = 0.0f;
            if (x < corner) dx = corner - (float)x;
            else if (x > rw - 1 - corner) dx = (float)x - (rw - 1 - corner);
            if (y < corner) dy = corner - (float)y;
            else if (y > rh - 1 - corner) dy = (float)y - (rh - 1 - corner);
            if (dx > 0.0f && dy > 0.0f && (dx * dx + dy * dy) > corner * corner) continue;

            uint32_t sr = 0, sg = 0, sb = 0;
            for (int k = ya; k <= yb; ++k) {
                uint32_t c = tmp[(size_t)k * (size_t)rw + x];
                sr += (c >> 16) & 0xFFu;
                sg += (c >> 8) & 0xFFu;
                sb += c & 0xFFu;
            }
            sr /= (uint32_t)cnt;
            sg /= (uint32_t)cnt;
            sb /= (uint32_t)cnt;
            /* Blend 78% bg_rgb over blurred pixels */
            uint32_t or_ = (sr * 56u + br * 199u + 128u) >> 8;
            uint32_t og_ = (sg * 56u + bg * 199u + 128u) >> 8;
            uint32_t ob_ = (sb * 56u + bb * 199u + 128u) >> 8;
            drow[x0 + x] = 0xFF000000u | (or_ << 16) | (og_ << 8) | ob_;
        }
    }
    free(tmp);
}

static void erase_flat_gradient(const uint32_t *orig_px, uint32_t *dst_px,
                                int w, int h, RECT r, uint32_t bg_top, uint32_t bg_bot,
                                const win_tr_plan_t *plan, int self_idx) {
    int x0 = clampi(r.left, 0, w), y0 = clampi(r.top, 0, h);
    int x1 = clampi(r.right, 0, w), y1 = clampi(r.bottom, 0, h);
    int rh = max(1, y1 - y0 - 1);
    int tr = rgb_r(bg_top), tg = rgb_g(bg_top), tb = rgb_b(bg_top);
    int br = rgb_r(bg_bot), bg = rgb_g(bg_bot), bb = rgb_b(bg_bot);

    for (int y = y0; y < y1; ++y) {
        int dy = y - y0;
        uint32_t cr = (uint32_t)(tr + (br - tr) * dy / rh);
        uint32_t cg = (uint32_t)(tg + (bg - tg) * dy / rh);
        uint32_t cb = (uint32_t)(tb + (bb - tb) * dy / rh);
        uint32_t fill = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
        const uint32_t *orow = orig_px + (size_t)y * (size_t)w;
        uint32_t *drow = dst_px + (size_t)y * (size_t)w;
        bool edge_y = (y == y0 || y == y1 - 1);

        for (int x = x0; x < x1; ++x) {
            /* Never overwrite another already-painted block's interior box. */
            RECT self_rc = plan->blocks[self_idx].rc;
            bool in_self = (x >= self_rc.left && x < self_rc.right && y >= self_rc.top && y < self_rc.bottom);
            bool other = false;
            if (!in_self) {
                for (int bi = 0; bi < plan->block_count; ++bi) {
                    if (bi == self_idx) continue;
                    RECT ob = plan->blocks[bi].rc;
                    if (x >= ob.left && x < ob.right && y >= ob.top && y < ob.bottom) {
                        other = true;
                        break;
                    }
                }
            }
            if (other) continue;
            if (edge_y || x == x0 || x == x1 - 1) {
                /* 1px feathered blend at perimeter so erasure edges disappear. */
                uint32_t op = orow[x];
                uint32_t fr = (cr * 179u + ((op >> 16) & 0xFFu) * 76u + 128u) >> 8;
                uint32_t fg = (cg * 179u + ((op >> 8) & 0xFFu) * 76u + 128u) >> 8;
                uint32_t fb = (cb * 179u + (op & 0xFFu) * 76u + 128u) >> 8;
                drow[x] = 0xFF000000u | (fr << 16) | (fg << 8) | fb;
            } else {
                drow[x] = fill;
            }
        }
    }
}

static inline int tr_samples(int height_px) {
    return height_px <= 28 ? 3 : 1;
}

static HFONT create_tr_font_ex(int height_px, int weight, int scale, bool target_cjk, bool *out_synth_semi) {
    if (out_synth_semi) *out_synth_semi = false;
    const WCHAR *face = target_cjk ? L"Microsoft YaHei UI" : L"Segoe UI";
    int gdi_weight = FW_NORMAL;
    if (target_cjk) {
        if (weight <= 320) gdi_weight = FW_LIGHT;
        else if (weight <= 520) gdi_weight = FW_NORMAL;
        else if (weight <= 640) {
            gdi_weight = FW_NORMAL;
            if (out_synth_semi) *out_synth_semi = true;
        } else {
            gdi_weight = FW_BOLD;
        }
    } else {
        if (weight <= 320) gdi_weight = FW_LIGHT;
        else if (weight <= 520) gdi_weight = FW_NORMAL;
        else if (weight <= 640) gdi_weight = FW_SEMIBOLD;
        else gdi_weight = FW_BOLD;
    }
    return CreateFontW(-(height_px * scale), 0, 0, 0, gdi_weight, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}

static int tr_optical_base_fh(const win_tr_block_t *blk, bool dst_cjk) {
    int cap = blk->visual_cap_h > 0 ? blk->visual_cap_h : max(9, blk->avg_line_h * 64 / 100);
    float raw;
    if (dst_cjk) {
        /* Microsoft YaHei UI CJK body is ~79-80% of em; matches original cap-height optically 1:1. */
        raw = (float)cap / 0.79f;
    } else if (blk->src_cjk) {
        raw = (float)cap * 1.15f;
    } else {
        raw = (float)cap / 0.72f;
    }
    int max_fh = min(96, max(12, blk->avg_line_h * 112 / 100));
    return clampi((int)(raw + 0.5f), 11, max_fh);
}

typedef struct {
    int offset;
    int len;
    int width_px;
    int x;
    int y;
} tr_wrapped_line_t;

typedef struct {
    tr_wrapped_line_t *lines;
    int count;
    int cap;
    int cell_h;
    int line_step;
    int total_h;
    int max_w;
    int vis_mid_offset; /* optical vertical center inside a single line cell (1x px) */
} tr_line_layout_t;

static void tr_layout_free(tr_line_layout_t *ly) {
    free(ly->lines);
    memset(ly, 0, sizeof(*ly));
}

static bool tr_layout_push(tr_line_layout_t *ly, int off, int len, int width_px) {
    if (ly->count == ly->cap) {
        int nc = ly->cap ? ly->cap * 2 : 8;
        tr_wrapped_line_t *nl = realloc(ly->lines, (size_t)nc * sizeof(*nl));
        if (!nl) return false;
        ly->lines = nl;
        ly->cap = nc;
    }
    ly->lines[ly->count++] = (tr_wrapped_line_t){ off, len, width_px, 0, 0 };
    if (width_px > ly->max_w) ly->max_w = width_px;
    return true;
}

/* Measure and wrap text identically for both 3x AA rendering and live text selection. */
static bool tr_measure_wrap(HDC dc, const WCHAR *s, int total, int fh, int weight,
                            bool dst_cjk, bool single_line, int max_w_px, int pitch_hint,
                            tr_line_layout_t *out) {
    memset(out, 0, sizeof(*out));
    int S = tr_samples(fh);
    HFONT f = create_tr_font_ex(fh, weight, S, dst_cjk, NULL);
    if (!f) return false;
    HGDIOBJ of = SelectObject(dc, f);
    TEXTMETRICW tm = {0};
    GetTextMetricsW(dc, &tm);

    int cell_h = max(fh, (int)((tm.tmHeight + S - 1) / S));
    int line_step = max(cell_h, (int)((tm.tmHeight + tm.tmExternalLeading + S - 1) / S));
    if (pitch_hint > cell_h && pitch_hint <= cell_h * 145 / 100) line_step = pitch_hint;
    int vis_mid_s = dst_cjk
        ? ((int)(tm.tmInternalLeading * 65 / 100) + (int)tm.tmAscent + (int)(tm.tmDescent * 22 / 100)) / 2
        : ((int)tm.tmInternalLeading + (int)tm.tmAscent) / 2;
    out->cell_h = cell_h;
    out->line_step = line_step;
    out->vis_mid_offset = (vis_mid_s + S / 2) / S;

    int max_w_s = max_w_px > 0 ? max_w_px * S : INT_MAX / 2;
    int pos = 0;
    while (pos < total) {
        if (s[pos] == L'\r' || s[pos] == L'\n') { pos++; continue; }
        int seg_end = pos;
        while (seg_end < total && s[seg_end] != L'\r' && s[seg_end] != L'\n') seg_end++;
        int seg_len = seg_end - pos;
        int off = 0;
        while (off < seg_len) {
            int rem = seg_len - off;
            int fit = 0;
            SIZE sz = {0};
            if (single_line) {
                fit = rem;
                GetTextExtentPoint32W(dc, s + pos + off, rem, &sz);
            } else {
                if (!GetTextExtentExPointW(dc, s + pos + off, rem, max_w_s, &fit, NULL, &sz)) {
                    fit = rem;
                    GetTextExtentPoint32W(dc, s + pos + off, rem, &sz);
                }
                if (fit <= 0) fit = 1;
                /* Word boundary backtrack for ASCII words */
                if (off + fit < seg_len) {
                    int wb = fit;
                    while (wb > 1 && s[pos + off + wb - 1] != L' ' &&
                           s[pos + off + wb - 1] < 0x2E80 && s[pos + off + wb] < 0x2E80) {
                        wb--;
                    }
                    if (wb > 1 && s[pos + off + wb - 1] == L' ') fit = wb;
                }
                /* Trim trailing space width on wrapped lines */
                int draw_len = fit;
                while (draw_len > 1 && s[pos + off + draw_len - 1] == L' ') draw_len--;
                GetTextExtentPoint32W(dc, s + pos + off, draw_len, &sz);
                if (!tr_layout_push(out, pos + off, draw_len, (int)((sz.cx + S - 1) / S))) break;
                off += fit;
                while (off < seg_len && s[pos + off] == L' ') off++;
                continue;
            }
            if (!tr_layout_push(out, pos + off, fit, (int)((sz.cx + S - 1) / S))) break;
            off += fit;
        }
        pos = seg_end;
    }

    if (out->count > 0) {
        out->total_h = (out->count - 1) * out->line_step + out->cell_h;
    }
    SelectObject(dc, of);
    DeleteObject(f);
    return out->count > 0;
}

static void tr_position_lines(const win_tr_block_t *blk, RECT draw_rc, bool single_line,
                              tr_line_layout_t *ly) {
    int box_w = max(1, draw_rc.right - draw_rc.left);
    int start_y;
    if (single_line && ly->count == 1 && blk->visual_cy > 0) {
        /* Align translated optical glyph center directly onto original line's visual center. */
        start_y = blk->visual_cy - ly->vis_mid_offset;
    } else {
        int box_h = max(1, draw_rc.bottom - draw_rc.top);
        start_y = draw_rc.top + max(0, (box_h - ly->total_h) / 2);
    }
    for (int i = 0; i < ly->count; ++i) {
        int lw = ly->lines[i].width_px;
        int lx = draw_rc.left;
        if (blk->align == 1) lx = draw_rc.left + (box_w - lw) / 2;
        else if (blk->align == 2) lx = draw_rc.right - lw;
        ly->lines[i].x = lx;
        ly->lines[i].y = start_y + i * ly->line_step;
    }
}

/* Render wrapped lines with 3x supersampled outline AA + gamma-aware alpha blending. */
static void render_tr_lines_aa(uint32_t *dst_px, int w, int h,
                               const win_tr_block_t *blk, const tr_line_layout_t *ly,
                               int fh, bool dst_cjk) {
    if (!ly->count) return;
    int S = tr_samples(fh);
    bool synth_semi = false;
    HFONT font = create_tr_font_ex(fh, blk->weight, S, dst_cjk, &synth_semi);
    if (!font) return;

    /* Compute tight destination bounding box across all laid-out lines. */
    int bx0 = INT_MAX, by0 = INT_MAX, bx1 = INT_MIN, by1 = INT_MIN;
    for (int i = 0; i < ly->count; ++i) {
        int lx0 = ly->lines[i].x - 2;
        int ly0 = ly->lines[i].y - 1;
        int lx1 = ly->lines[i].x + ly->lines[i].width_px + 4;
        int ly1 = ly->lines[i].y + ly->cell_h + 2;
        if (lx0 < bx0) bx0 = lx0;
        if (ly0 < by0) by0 = ly0;
        if (lx1 > bx1) bx1 = lx1;
        if (ly1 > by1) by1 = ly1;
    }
    bx0 = clampi(bx0, 0, w);
    by0 = clampi(by0, 0, h);
    bx1 = clampi(bx1, bx0, w);
    by1 = clampi(by1, by0, h);
    int rw = bx1 - bx0, rh = by1 - by0;
    if (rw <= 0 || rh <= 0) { DeleteObject(font); return; }

    int sw = rw * S, sh = rh * S;
    HDC mdc = CreateCompatibleDC(NULL);
    if (!mdc) { DeleteObject(font); return; }

    BITMAPINFO bmi = {0};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = sw;
    bmi.bmiHeader.biHeight = -sh;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    uint32_t *bits = NULL;
    HBITMAP dib = CreateDIBSection(mdc, &bmi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        DeleteDC(mdc);
        DeleteObject(font);
        return;
    }

    HGDIOBJ ob = SelectObject(mdc, dib);
    HGDIOBJ of = SelectObject(mdc, font);
    memset(bits, 0, (size_t)sw * (size_t)sh * sizeof(uint32_t));
    SetBkMode(mdc, TRANSPARENT);
    SetTextColor(mdc, RGB(255, 255, 255));

    for (int i = 0; i < ly->count; ++i) {
        int gx = (ly->lines[i].x - bx0) * S;
        int gy = (ly->lines[i].y - by0) * S;
        ExtTextOutW(mdc, gx, gy, 0, NULL, blk->dst_wide + ly->lines[i].offset, (UINT)ly->lines[i].len, NULL);
    }
    GdiFlush();

    /* Build gamma-compensated alpha LUT matching DirectWrite/CoreText optical weight. */
    uint8_t lut[256];
    bool light_on_dark = rgb_luma(blk->fg_rgb) > rgb_luma(blk->bg_top);
    float gamma = light_on_dark ? 0.78f : 0.94f;
    lut[0] = 0;
    lut[255] = 255;
    for (int i = 1; i < 255; ++i) {
        int v = (int)(powf((float)i / 255.0f, gamma) * 255.0f + 0.5f);
        lut[i] = (uint8_t)clampi(v, 0, 255);
    }

    uint32_t fr = (uint32_t)rgb_r(blk->fg_rgb);
    uint32_t fg = (uint32_t)rgb_g(blk->fg_rgb);
    uint32_t fb = (uint32_t)rgb_b(blk->fg_rgb);
    int S2 = S * S;

    for (int y = 0; y < rh; ++y) {
        uint32_t *drow = dst_px + (size_t)(by0 + y) * (size_t)w + bx0;
        for (int x = 0; x < rw; ++x) {
            uint32_t sum = 0;
            for (int sy = 0; sy < S; ++sy) {
                int py = y * S + sy;
                const uint32_t *srow = bits + (size_t)py * (size_t)sw;
                const uint32_t *srow_u = (py > 0) ? (bits + (size_t)(py - 1) * (size_t)sw) : srow;
                for (int sx = 0; sx < S; ++sx) {
                    int px_i = x * S + sx;
                    uint32_t v = srow[px_i] & 0xFFu;
                    if (synth_semi && S == 3 && v < 255u) {
                        /* True optical Semibold (~580) for Microsoft YaHei UI via 1-subpixel soft dilation. */
                        uint32_t nb = 0;
                        if (px_i > 0) nb = max(nb, srow[px_i - 1] & 0xFFu);
                        if (px_i + 1 < sw) nb = max(nb, srow[px_i + 1] & 0xFFu);
                        nb = max(nb, srow_u[px_i] & 0xFFu);
                        uint32_t boosted = v + ((nb * 205u) >> 8);
                        v = boosted > 255u ? 255u : boosted;
                    }
                    sum += v;
                }
            }
            uint32_t cov = (sum + (uint32_t)(S2 / 2)) / (uint32_t)S2;
            if (!cov) continue;
            uint32_t a = lut[cov > 255u ? 255u : cov];
            uint32_t inv = 255u - a;
            uint32_t dst = drow[x];
            uint32_t dr = (dst >> 16) & 0xFFu;
            uint32_t dg = (dst >> 8) & 0xFFu;
            uint32_t db = dst & 0xFFu;
            uint32_t or_ = (fr * a + dr * inv + 127u) / 255u;
            uint32_t og_ = (fg * a + dg * inv + 127u) / 255u;
            uint32_t ob_ = (fb * a + db * inv + 127u) / 255u;
            drow[x] = 0xFF000000u | (or_ << 16) | (og_ << 8) | ob_;
        }
    }

    SelectObject(mdc, of);
    SelectObject(mdc, ob);
    DeleteObject(dib);
    DeleteDC(mdc);
    DeleteObject(font);
}

void win_tr_paint_block(const uint32_t *orig_px, HBITMAP dst_dib, uint32_t *dst_px,
                        int w, int h, win_tr_plan_t *plan, int block_idx) {
    (void)dst_dib;
    if (!orig_px || !dst_px || !plan || block_idx < 0 || block_idx >= plan->block_count)
        return;
    win_tr_block_t *blk = &plan->blocks[block_idx];
    if (!blk->dst_wide || !*blk->dst_wide) return;

    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) return;

    int box_w = max(8, blk->rc.right - blk->rc.left);
    int box_h = max(8, blk->rc.bottom - blk->rc.top);
    int len = lstrlenW(blk->dst_wide);
    bool dst_cjk = has_cjk_wide(blk->dst_wide, len);
    bool has_newline = wcschr(blk->dst_wide, L'\n') != NULL;
    int base_fh = tr_optical_base_fh(blk, dst_cjk);

    int chosen_fh = base_fh;
    RECT draw_rc = blk->rc;
    bool single_line = (blk->line_count == 1 && !has_newline);
    tr_line_layout_t best_ly = {0};

    if (single_line) {
        int max_w = box_w + blk->expand_r;
        tr_line_layout_t probe = {0};
        tr_measure_wrap(dc, blk->dst_wide, len, base_fh, blk->weight, dst_cjk, true, max_w, 0, &probe);
        int mw = probe.max_w;

        if (mw <= box_w) {
            chosen_fh = base_fh;
            best_ly = probe;
        } else if (mw <= max_w) {
            chosen_fh = base_fh;
            draw_rc.right = min(w - 1, blk->rc.left + mw + 2);
            best_ly = probe;
        } else {
            tr_layout_free(&probe);
            /* Try shrinking gently down to 72% before wrapping to 2 lines. */
            int min_single = max(10, base_fh * 72 / 100);
            bool fit = false;
            for (int fh = base_fh - 1; fh >= min_single; --fh) {
                tr_line_layout_t p2 = {0};
                if (tr_measure_wrap(dc, blk->dst_wide, len, fh, blk->weight, dst_cjk, true, max_w, 0, &p2) &&
                    p2.max_w <= max_w) {
                    chosen_fh = fh;
                    if (p2.max_w > box_w) draw_rc.right = min(w - 1, blk->rc.left + p2.max_w + 2);
                    best_ly = p2;
                    fit = true;
                    break;
                }
                tr_layout_free(&p2);
            }
            if (!fit) {
                single_line = false;
                draw_rc.right = min(w - 1, blk->rc.left + max_w);
                draw_rc.bottom = min(h - 1, blk->rc.bottom + blk->expand_b);
            }
        }
    }

    if (!single_line) {
        int allow_w = max(box_w, (draw_rc.right - draw_rc.left));
        if (blk->line_count >= 2 && blk->expand_r > 0) {
            allow_w = box_w + min(blk->expand_r, 18);
            draw_rc.right = min(w - 1, blk->rc.left + allow_w);
        }
        int allow_h = max(box_h, (blk->rc.bottom - blk->rc.top) + blk->expand_b);
        int lo = max(9, base_fh * 48 / 100), hi = base_fh;
        chosen_fh = lo;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            tr_line_layout_t probe = {0};
            bool ok = tr_measure_wrap(dc, blk->dst_wide, len, mid, blk->weight, dst_cjk, false,
                                      allow_w, blk->line_pitch, &probe);
            int mh = probe.total_h;
            tr_layout_free(&probe);
            if (ok && mh <= allow_h) {
                chosen_fh = mid;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        tr_measure_wrap(dc, blk->dst_wide, len, chosen_fh, blk->weight, dst_cjk, false,
                        allow_w, blk->line_pitch, &best_ly);
        draw_rc.bottom = min(min(h - 1, blk->rc.bottom + blk->expand_b),
                             max(blk->rc.bottom, blk->rc.top + best_ly.total_h + 2));
    }

    tr_position_lines(blk, draw_rc, single_line, &best_ly);

    /* Compute tight erase rect covering original ink and final placed lines without invading left icons. */
    int tx0 = draw_rc.left, ty0 = draw_rc.top, tx1 = draw_rc.right, ty1 = draw_rc.bottom;
    for (int i = 0; i < best_ly.count; ++i) {
        if (best_ly.lines[i].x < tx0) tx0 = best_ly.lines[i].x;
        if (best_ly.lines[i].y < ty0) ty0 = best_ly.lines[i].y;
        if (best_ly.lines[i].x + best_ly.lines[i].width_px > tx1) tx1 = best_ly.lines[i].x + best_ly.lines[i].width_px;
        if (best_ly.lines[i].y + best_ly.cell_h > ty1) ty1 = best_ly.lines[i].y + best_ly.cell_h;
    }
    RECT erase = {
        min(blk->erase_rc.left, clampi(tx0 - 1, 0, w)),
        min(blk->erase_rc.top, clampi(ty0 - 1, 0, h)),
        max(blk->erase_rc.right, clampi(tx1 + 2, 0, w)),
        max(blk->erase_rc.bottom, clampi(ty1 + 2, 0, h)),
    };
    GdiFlush();
    if (blk->is_complex) {
        erase_complex_backdrop(orig_px, dst_px, w, h, erase, blk->bg_top);
    } else {
        erase_flat_gradient(orig_px, dst_px, w, h, erase, blk->bg_top, blk->bg_bot, plan, block_idx);
    }

    render_tr_lines_aa(dst_px, w, h, blk, &best_ly, chosen_fh, dst_cjk);

    tr_layout_free(&best_ly);
    DeleteDC(dc);

    blk->drawn_rc = draw_rc;
    blk->drawn_font_h = chosen_fh;
    blk->translated = true;
}

/* Build selectable character-span layout matching the painted translated text 1:1. */
win_ocr_layout_t *win_tr_build_layout(const win_tr_plan_t *plan, int w, int h) {
    if (!plan || !plan->block_count) return NULL;
    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) return NULL;

    win_ocr_line_rec_t *lns = NULL;
    win_ocr_char_span_t *sps = NULL;
    WCHAR *chs = NULL;
    uint32_t lcnt = 0, lcap = 0, ccnt = 0, ccap = 0;
    int row_id = 0;

    for (int bi = 0; bi < plan->block_count; ++bi) {
        const win_tr_block_t *blk = &plan->blocks[bi];
        if (!blk->translated || !blk->dst_wide || !*blk->dst_wide) continue;
        const WCHAR *s = blk->dst_wide;
        int total = lstrlenW(s);
        bool dst_cjk = has_cjk_wide(s, total);
        int fh = blk->drawn_font_h > 0 ? blk->drawn_font_h : tr_optical_base_fh(blk, dst_cjk);
        bool single = (blk->line_count == 1 && !wcschr(s, L'\n'));
        int box_w = max(8, blk->drawn_rc.right - blk->drawn_rc.left);

        tr_line_layout_t ly = {0};
        if (!tr_measure_wrap(dc, s, total, fh, blk->weight, dst_cjk, single, box_w, blk->line_pitch, &ly)) {
            tr_layout_free(&ly);
            continue;
        }
        tr_position_lines(blk, blk->drawn_rc, single, &ly);

        int S = tr_samples(fh);
        HFONT font = create_tr_font_ex(fh, blk->weight, S, dst_cjk, NULL);
        HGDIOBJ of = font ? SelectObject(dc, font) : NULL;

        for (int li = 0; li < ly.count; ++li) {
            int fit = ly.lines[li].len;
            int off = ly.lines[li].offset;
            if (fit <= 0) continue;
            int *dx = malloc((size_t)fit * sizeof(int));
            if (!dx) continue;
            int got = 0;
            SIZE sz = {0};
            GetTextExtentExPointW(dc, s + off, fit, INT_MAX / 2, &got, dx, &sz);
            int lx = clampi(ly.lines[li].x, 0, max(0, w - 1));
            int ly0 = clampi(ly.lines[li].y, 0, max(0, h - 1));
            int ly1 = clampi(ly.lines[li].y + ly.cell_h, ly0 + 1, h);
            int line_w = max(1, ly.lines[li].width_px);

            if (lcnt == lcap) {
                uint32_t nc = lcap ? lcap * 2 : 32;
                win_ocr_line_rec_t *ml = realloc(lns, (size_t)nc * sizeof(*ml));
                if (!ml) { free(dx); break; }
                lns = ml; lcap = nc;
            }
            uint32_t need = ccnt + (uint32_t)fit;
            if (need > ccap) {
                uint32_t nc = max(need, ccap ? ccap * 2 : 256);
                win_ocr_char_span_t *ms = realloc(sps, (size_t)nc * sizeof(*ms));
                WCHAR *mc = realloc(chs, ((size_t)nc + 1) * sizeof(WCHAR));
                if (!ms || !mc) {
                    if (ms) sps = ms;
                    if (mc) chs = mc;
                    free(dx);
                    break;
                }
                sps = ms; chs = mc; ccap = nc;
            }
            lns[lcnt++] = (win_ocr_line_rec_t){
                .left = lx, .top = ly0, .right = clampi(lx + line_w, lx + 1, w), .bottom = ly1,
                .row = row_id++, .char_offset = ccnt, .char_count = (uint32_t)fit,
                .vertical = 0, .pad = {0, 0, 0}
            };
            for (int k = 0; k < fit; ++k) {
                int prev_x = k > 0 ? (dx[k - 1] + S / 2) / S : 0;
                int next_x = (dx[k] + S / 2) / S;
                sps[ccnt + (uint32_t)k] = (win_ocr_char_span_t){
                    .a = clampi(lx + prev_x, 0, w),
                    .b = clampi(lx + max(prev_x + 1, next_x), 0, w)
                };
                chs[ccnt + (uint32_t)k] = s[off + k];
            }
            ccnt += (uint32_t)fit;
            chs[ccnt] = 0;
            free(dx);
        }

        if (of) SelectObject(dc, of);
        if (font) DeleteObject(font);
        tr_layout_free(&ly);
    }
    DeleteDC(dc);

    win_ocr_layout_t *out = NULL;
    if (lcnt > 0) {
        size_t bytes = win_ocr_layout_bytes(lcnt, ccnt);
        out = malloc(bytes);
        if (out) {
            out->line_count = lcnt;
            out->char_count = ccnt;
            memcpy((void *)win_ocr_layout_lines(out), lns, (size_t)lcnt * sizeof(win_ocr_line_rec_t));
            memcpy((void *)win_ocr_layout_spans(out), sps, (size_t)ccnt * sizeof(win_ocr_char_span_t));
            memcpy((void *)win_ocr_layout_chars(out), chs, ((size_t)ccnt + 1) * sizeof(WCHAR));
        }
    }
    free(lns);
    free(sps);
    free(chs);
    return out;
}

/* ---------- Streaming OpenAI-Compatible WinHTTP Translation Client ---------- */

typedef struct {
    char *data;
    size_t len, cap;
} sbuf_t;

static bool sb_reserve(sbuf_t *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return true;
    size_t nc = b->cap ? b->cap * 2 : 512;
    while (nc < b->len + extra + 1) nc *= 2;
    char *p = realloc(b->data, nc);
    if (!p) return false;
    b->data = p;
    b->cap = nc;
    return true;
}

static bool sb_addn(sbuf_t *b, const char *s, size_t n) {
    if (!sb_reserve(b, n)) return false;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
    return true;
}

static bool sb_adds(sbuf_t *b, const char *s) {
    return sb_addn(b, s, strlen(s));
}

static bool sb_add_json_str(sbuf_t *b, const char *s) {
    if (!sb_addn(b, "\"", 1)) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        unsigned char c = *p;
        if (c == '"') { if (!sb_addn(b, "\\\"", 2)) return false; }
        else if (c == '\\') { if (!sb_addn(b, "\\\\", 2)) return false; }
        else if (c == '\n') { if (!sb_addn(b, "\\n", 2)) return false; }
        else if (c == '\r') { if (!sb_addn(b, "\\r", 2)) return false; }
        else if (c == '\t') { if (!sb_addn(b, "\\t", 2)) return false; }
        else if (c < 0x20) {
            char esc[8];
            int n = snprintf(esc, sizeof(esc), "\\u%04x", c);
            if (!sb_addn(b, esc, (size_t)n)) return false;
        } else {
            if (!sb_addn(b, (const char *)p, 1)) return false;
        }
    }
    return sb_addn(b, "\"", 1);
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void sb_add_utf8_cp(sbuf_t *out, uint32_t cp) {
    char tmp[4];
    int n = 0;
    if (cp < 0x80) {
        tmp[n++] = (char)cp;
    } else if (cp < 0x800) {
        tmp[n++] = (char)(0xC0 | (cp >> 6));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        tmp[n++] = (char)(0xE0 | (cp >> 12));
        tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        tmp[n++] = (char)(0xF0 | (cp >> 18));
        tmp[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    }
    sb_addn(out, tmp, (size_t)n);
}

/* Extract the JSON string value for key "content" (ignoring "reasoning_content"). */
static bool json_extract_content(const char *json, size_t len, sbuf_t *out) {
    const char *p = json, *end = json + len;
    while (p < end) {
        const char *q = strstr(p, "\"content\"");
        if (!q || q >= end) return false;
        /* Skip keys like "reasoning_content" */
        if (q > json && (q[-1] == '_' || (q[-1] >= 'a' && q[-1] <= 'z'))) {
            p = q + 9;
            continue;
        }
        const char *c = q + 9;
        while (c < end && (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n')) c++;
        if (c >= end || *c != ':') { p = c; continue; }
        c++;
        while (c < end && (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n')) c++;
        if (c >= end) return false;
        if (*c != '"') { p = c; continue; }
        c++; /* opening quote */
        while (c < end && *c != '"') {
            if (*c == '\\' && c + 1 < end) {
                c++;
                switch (*c) {
                    case '"':  sb_addn(out, "\"", 1); break;
                    case '\\': sb_addn(out, "\\", 1); break;
                    case '/':  sb_addn(out, "/", 1); break;
                    case 'n':  sb_addn(out, "\n", 1); break;
                    case 'r':  sb_addn(out, "\r", 1); break;
                    case 't':  sb_addn(out, "\t", 1); break;
                    case 'u':
                        if (c + 4 < end) {
                            int h0 = hex_val(c[1]), h1 = hex_val(c[2]), h2 = hex_val(c[3]), h3 = hex_val(c[4]);
                            if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                                uint32_t u = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                                c += 4;
                                if (u >= 0xD800 && u <= 0xDBFF && c + 6 < end && c[1] == '\\' && c[2] == 'u') {
                                    int l0 = hex_val(c[3]), l1 = hex_val(c[4]), l2 = hex_val(c[5]), l3 = hex_val(c[6]);
                                    if (l0 >= 0 && l1 >= 0 && l2 >= 0 && l3 >= 0) {
                                        uint32_t lo = (uint32_t)((l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
                                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                            u = 0x10000u + (((u - 0xD800u) << 10) | (lo - 0xDC00u));
                                            c += 6;
                                        }
                                    }
                                }
                                sb_add_utf8_cp(out, u);
                            }
                        }
                        break;
                    default: sb_addn(out, c, 1); break;
                }
                c++;
            } else {
                sb_addn(out, c, 1);
                c++;
            }
        }
        return true;
    }
    return false;
}

static const char *resolve_target_language(int target_lang, char **blocks_utf8, int block_count) {
    switch (target_lang) {
        case 1: return "Simplified Chinese";
        case 2: return "English";
        case 3: return "Japanese";
        case 4: return "Korean";
        case 5: return "Traditional Chinese";
        default: break;
    }
    /* Auto-detect ZH <-> EN based on source script proportions. */
    int cjk = 0, kana_hangul = 0, latin = 0;
    for (int i = 0; i < block_count; ++i) {
        WCHAR *ws = utf8_to_wide_alloc(blocks_utf8[i], (int)strlen(blocks_utf8[i]));
        if (!ws) continue;
        for (const WCHAR *p = ws; *p; ++p) {
            if (is_cjk(*p)) cjk++;
            else if (is_kana_hangul(*p)) kana_hangul++;
            else if ((*p >= L'A' && *p <= L'Z') || (*p >= L'a' && *p <= L'z')) latin++;
        }
        free(ws);
    }
    if (kana_hangul >= 2) return "Simplified Chinese";
    if (cjk > 0 && cjk * 100 >= (cjk + latin) * 45) return "English";
    return "Simplified Chinese";
}

struct win_tr_job {
    HWND daemon_hwnd;
    HWND target_pin;
    uint32_t gen;
    int block_count;
    char **src_blocks;
    int target_lang;
    char url[512];
    char model[128];
    char api_key[512];
    bool is_test;
    volatile LONG cancel;
    volatile LONG refs;
};

static void job_release(win_tr_job_t *j) {
    if (!j) return;
    if (InterlockedDecrement(&j->refs) == 0) {
        if (j->src_blocks) {
            for (int i = 0; i < j->block_count; ++i) free(j->src_blocks[i]);
            free(j->src_blocks);
        }
        free(j);
    }
}

void win_tr_cancel_job(win_tr_job_t *job) {
    if (!job) return;
    InterlockedExchange(&job->cancel, 1);
    job_release(job);
}

static bool emit_parsed_line(win_tr_job_t *j, const char *line, size_t len, int *delivered) {
    while (len > 0 && (line[0] == ' ' || line[0] == '\t' || line[0] == '\r')) { line++; len--; }
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t')) len--;
    if (len < 3) return false;

    int idx = -1;
    const char *text = NULL;
    if (line[0] == '[') {
        char *endp = NULL;
        long v = strtol(line + 1, &endp, 10);
        if (endp && endp > line + 1 && endp < line + len && *endp == ']') {
            idx = (int)v;
            text = endp + 1;
        }
    }
    if (idx < 0 || idx >= j->block_count || !text) return false;
    while (text < line + len && (*text == ' ' || *text == '\t' || *text == ':')) text++;
    size_t tlen = (size_t)((line + len) - text);
    if (!tlen) return false;

    /* Convert literal "\n" escapes emitted by the prompt format into real line breaks. */
    sbuf_t clean = {0};
    for (size_t i = 0; i < tlen; ++i) {
        if (text[i] == '\\' && i + 1 < tlen && text[i + 1] == 'n') {
            sb_addn(&clean, "\n", 1);
            i++;
        } else {
            sb_addn(&clean, text + i, 1);
        }
    }
    WCHAR *wide = utf8_to_wide_alloc(clean.data ? clean.data : "", (int)clean.len);
    free(clean.data);
    if (!wide) return false;

    win_tr_event_t *ev = calloc(1, sizeof(*ev));
    if (!ev) { free(wide); return false; }
    ev->target_pin = j->target_pin;
    ev->gen = j->gen;
    ev->block_index = idx;
    ev->ok = true;
    ev->text = wide;
    if (!PostMessageW(j->daemon_hwnd, WM_TRANSLATE_EVENT, 0, (LPARAM)ev)) {
        free(ev->text);
        free(ev);
        return false;
    }
    (*delivered)++;
    return true;
}

static bool parse_endpoint_url(const char *url_utf8, WCHAR host[256], WCHAR path[512],
                               INTERNET_PORT *port, bool *is_https) {
    char normalized[600];
    size_t ulen = strlen(url_utf8);
    if (!ulen || ulen >= 500) return false;
    strcpy(normalized, url_utf8);
    while (ulen > 0 && normalized[ulen - 1] == '/') normalized[--ulen] = 0;
    /* Convenience: append /chat/completions if user entered a base URL like https://api.deepseek.com/v1 */
    if (!strstr(normalized, "/completions")) {
        strcat(normalized, "/chat/completions");
    }
    WCHAR wurl[600];
    if (!MultiByteToWideChar(CP_UTF8, 0, normalized, -1, wurl, ARRAYSIZE(wurl))) return false;

    URL_COMPONENTSW uc = {0};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 512;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) return false;
    if (uc.nScheme != INTERNET_SCHEME_HTTPS && uc.nScheme != INTERNET_SCHEME_HTTP) return false;
    *is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    *port = uc.nPort;
    if (!path[0]) lstrcpyW(path, L"/chat/completions");
    return host[0] != 0;
}

static DWORD WINAPI translate_worker(void *arg) {
    win_tr_job_t *j = arg;
    ULONGLONG t0 = GetTickCount64();
    bool ok = false;
    int delivered = 0;
    char err[128] = {0};

    WCHAR host[256] = {0}, path[512] = {0};
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    bool is_https = true;
    HINTERNET session = NULL, conn = NULL, req = NULL;
    sbuf_t body = {0}, sse_buf = {0}, content_buf = {0}, raw_buf = {0};

    if (!parse_endpoint_url(j->url, host, path, &port, &is_https)) {
        snprintf(err, sizeof(err), "Invalid API URL");
        goto finish;
    }

    /* Build OpenAI-compatible JSON payload. */
    const char *mdl = j->model[0] ? j->model : "deepseek-flash";
    bool is_deepseek = (strstr(j->url, "deepseek") != NULL || strstr(mdl, "deepseek") != NULL);
    sb_adds(&body, "{\"model\":");
    sb_add_json_str(&body, mdl);
    if (is_deepseek) sb_adds(&body, ",\"thinking\":{\"type\":\"disabled\"}");
    sb_adds(&body, ",\"temperature\":0.1,\"stream\":");
    sb_adds(&body, j->is_test ? "false" : "true");
    if (j->is_test) sb_adds(&body, ",\"max_tokens\":16");
    sb_adds(&body, ",\"messages\":[{\"role\":\"system\",\"content\":");
    if (j->is_test) {
        sb_add_json_str(&body, "Reply with OK.");
    } else {
        const char *lang = resolve_target_language(j->target_lang, j->src_blocks, j->block_count);
        char sys[512];
        snprintf(sys, sizeof(sys),
                 "You are a fast, precise UI and document translator. Translate every numbered block [i] "
                 "into %s. Keep UI labels concise so they fit the original layout; preserve code identifiers, "
                 "shortcuts, and numbers. Output ONLY lines formatted as [i] <translation> (escape internal "
                 "newlines as \\n), one line per block in order, with zero commentary or markdown.",
                 lang);
        sb_add_json_str(&body, sys);
    }
    sb_adds(&body, "},{\"role\":\"user\",\"content\":");
    if (j->is_test) {
        sb_add_json_str(&body, "ping");
    } else {
        sbuf_t user = {0};
        for (int i = 0; i < j->block_count; ++i) {
            char prefix[24];
            snprintf(prefix, sizeof(prefix), "[%d] ", i);
            sb_adds(&user, prefix);
            sb_adds(&user, j->src_blocks[i]);
            if (i + 1 < j->block_count) sb_addn(&user, "\n", 1);
        }
        sb_add_json_str(&body, user.data ? user.data : "");
        free(user.data);
    }
    sb_adds(&body, "}]}");

    session = WinHttpOpen(L"zut", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
    if (!session) { snprintf(err, sizeof(err), "WinHttpOpen failed"); goto finish; }
    WinHttpSetTimeouts(session, 10000, 10000, 15000, 45000);
    conn = WinHttpConnect(session, host, port, 0);
    if (!conn) { snprintf(err, sizeof(err), "Connection failed"); goto finish; }
    req = WinHttpOpenRequest(conn, L"POST", path, NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!req) { snprintf(err, sizeof(err), "Request failed"); goto finish; }

    WCHAR hdrs[1024];
    if (j->api_key[0]) {
        WCHAR wkey[512];
        MultiByteToWideChar(CP_UTF8, 0, j->api_key, -1, wkey, ARRAYSIZE(wkey));
        _snwprintf(hdrs, ARRAYSIZE(hdrs),
                   L"Content-Type: application/json; charset=utf-8\r\n"
                   L"Accept: text/event-stream, application/json\r\n"
                   L"Authorization: Bearer %s\r\n", wkey);
    } else {
        lstrcpynW(hdrs,
                  L"Content-Type: application/json; charset=utf-8\r\n"
                  L"Accept: text/event-stream, application/json\r\n",
                  ARRAYSIZE(hdrs));
    }

    if (InterlockedCompareExchange(&j->cancel, 0, 0)) goto finish;
    if (!WinHttpSendRequest(req, hdrs, (DWORD)-1, body.data, (DWORD)body.len, (DWORD)body.len, 0) ||
        !WinHttpReceiveResponse(req, NULL)) {
        snprintf(err, sizeof(err), "HTTP send/recv error (%lu)", GetLastError());
        goto finish;
    }

    DWORD status = 0, slen = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &slen, NULL);
    if (status < 200 || status >= 300) {
        snprintf(err, sizeof(err), "HTTP %lu", (unsigned long)status);
        goto finish;
    }

    if (j->is_test) {
        char buf[1024];
        DWORD got = 0;
        if (WinHttpReadData(req, buf, sizeof(buf) - 1, &got) && got > 0) ok = true;
        else ok = true; /* HTTP 200 already confirmed */
        goto finish;
    }

    bool saw_sse = false;
    char chunk[4096];
    DWORD got = 0;
    while (!InterlockedCompareExchange(&j->cancel, 0, 0) &&
           WinHttpReadData(req, chunk, sizeof(chunk), &got) && got > 0) {
        sb_addn(&sse_buf, chunk, got);
        if (!saw_sse && raw_buf.len < 512 * 1024) sb_addn(&raw_buf, chunk, got);

        /* Process complete SSE lines. */
        size_t start = 0;
        for (size_t i = 0; i < sse_buf.len; ++i) {
            if (sse_buf.data[i] != '\n') continue;
            size_t llen = i - start;
            const char *ln = sse_buf.data + start;
            while (llen > 0 && ln[llen - 1] == '\r') llen--;
            start = i + 1;

            if (llen >= 5 && !strncmp(ln, "data:", 5)) {
                saw_sse = true;
                const char *payload = ln + 5;
                size_t plen = llen - 5;
                while (plen > 0 && *payload == ' ') { payload++; plen--; }
                if (plen >= 6 && !strncmp(payload, "[DONE]", 6)) continue;

                size_t before = content_buf.len;
                if (json_extract_content(payload, plen, &content_buf) && content_buf.len > before) {
                    /* Emit any complete "[i] ..." lines immediately for live streaming UX! */
                    size_t cstart = 0;
                    for (size_t k = 0; k < content_buf.len; ++k) {
                        if (content_buf.data[k] == '\n') {
                            emit_parsed_line(j, content_buf.data + cstart, k - cstart, &delivered);
                            cstart = k + 1;
                        }
                    }
                    if (cstart > 0) {
                        size_t rem = content_buf.len - cstart;
                        if (rem > 0) memmove(content_buf.data, content_buf.data + cstart, rem);
                        content_buf.len = rem;
                        content_buf.data[rem] = 0;
                    }
                }
            }
        }
        if (start > 0) {
            size_t rem = sse_buf.len - start;
            if (rem > 0) memmove(sse_buf.data, sse_buf.data + start, rem);
            sse_buf.len = rem;
            sse_buf.data[rem] = 0;
        }
    }

    if (InterlockedCompareExchange(&j->cancel, 0, 0)) goto finish;

    if (!saw_sse && raw_buf.len > 0) {
        /* Fallback for non-streaming endpoints returning a single JSON object. */
        content_buf.len = 0;
        if (json_extract_content(raw_buf.data, raw_buf.len, &content_buf) && content_buf.len > 0) {
            size_t cstart = 0;
            for (size_t k = 0; k <= content_buf.len; ++k) {
                if (k == content_buf.len || content_buf.data[k] == '\n') {
                    emit_parsed_line(j, content_buf.data + cstart, k - cstart, &delivered);
                    cstart = k + 1;
                }
            }
        }
    } else if (content_buf.len > 0) {
        emit_parsed_line(j, content_buf.data, content_buf.len, &delivered);
    }
    ok = (delivered > 0);
    if (!ok && !err[0]) snprintf(err, sizeof(err), "Empty translation response");

finish:
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    free(body.data);
    free(sse_buf.data);
    free(content_buf.data);
    free(raw_buf.data);

    if (!InterlockedCompareExchange(&j->cancel, 0, 0)) {
        win_tr_event_t *ev = calloc(1, sizeof(*ev));
        if (ev) {
            ev->target_pin = j->target_pin;
            ev->gen = j->gen;
            ev->block_index = -1;
            ev->ok = ok;
            ev->elapsed_ms = (int)(GetTickCount64() - t0);
            lstrcpynA(ev->error, err, ARRAYSIZE(ev->error));
            if (!PostMessageW(j->daemon_hwnd, j->is_test ? WM_TRANSLATE_TEST : WM_TRANSLATE_EVENT, 0, (LPARAM)ev))
                free(ev);
        }
    }
    job_release(j);
    return 0;
}

win_tr_job_t *win_tr_start_job(HWND daemon_hwnd, HWND target_pin, uint32_t gen,
                               const win_tr_plan_t *plan, const snip_translate_config_t *cfg) {
    if (!daemon_hwnd || !plan || !plan->block_count || !cfg || !cfg->url || !*cfg->url) return NULL;
    win_tr_job_t *j = calloc(1, sizeof(*j));
    if (!j) return NULL;
    j->daemon_hwnd = daemon_hwnd;
    j->target_pin = target_pin;
    j->gen = gen;
    j->block_count = plan->block_count;
    j->target_lang = cfg->target_lang;
    j->refs = 2; /* caller + worker thread */
    lstrcpynA(j->url, cfg->url, ARRAYSIZE(j->url));
    lstrcpynA(j->model, cfg->model ? cfg->model : "", ARRAYSIZE(j->model));
    lstrcpynA(j->api_key, cfg->api_key ? cfg->api_key : "", ARRAYSIZE(j->api_key));

    j->src_blocks = calloc((size_t)plan->block_count, sizeof(char *));
    if (!j->src_blocks) { free(j); return NULL; }
    for (int i = 0; i < plan->block_count; ++i) {
        j->src_blocks[i] = _strdup(plan->blocks[i].src_utf8 ? plan->blocks[i].src_utf8 : "");
        if (!j->src_blocks[i]) {
            j->refs = 1;
            job_release(j);
            return NULL;
        }
    }
    HANDLE th = CreateThread(NULL, 0, translate_worker, j, 0, NULL);
    if (!th) {
        j->refs = 1;
        job_release(j);
        return NULL;
    }
    CloseHandle(th);
    return j;
}

void win_tr_test_connection(HWND daemon_hwnd, const snip_translate_config_t *cfg) {
    if (!daemon_hwnd || !cfg || !cfg->url || !*cfg->url) return;
    win_tr_job_t *j = calloc(1, sizeof(*j));
    if (!j) return;
    j->daemon_hwnd = daemon_hwnd;
    j->is_test = true;
    j->refs = 1;
    lstrcpynA(j->url, cfg->url, ARRAYSIZE(j->url));
    lstrcpynA(j->model, cfg->model ? cfg->model : "", ARRAYSIZE(j->model));
    lstrcpynA(j->api_key, cfg->api_key ? cfg->api_key : "", ARRAYSIZE(j->api_key));
    HANDLE th = CreateThread(NULL, 0, translate_worker, j, 0, NULL);
    if (th) CloseHandle(th);
    else free(j);
}
