#pragma once
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define COUNTOF(a) ((int)ARRAYSIZE(a))
#define MINI(a, b) ((a) < (b) ? (a) : (b))
#define MAXI(a, b) ((a) > (b) ? (a) : (b))
#define CLAMPI(x, lo, hi) MINI(MAXI(x, lo), hi)

typedef struct { WCHAR *p; int n, cap; } Str;
typedef struct { int32_t a, b; } OcrSpan;
typedef struct { OcrSpan *p; int n, cap; } Spans;
void *mem_alloc(size_t n);
void *mem_grow(void *p, size_t n);
void mem_free(void *p);
void str_free(Str *s);
void str_addn(Str *s, const WCHAR *text, int n);
void spans_free(Spans *s);
bool spans_addn(Spans *s, const OcrSpan *items, int n);

typedef struct {
    RECT rc;       /* where the line is in the picture */
    float score;   /* how sure the model is, 0..1 */
    int text, len; /* its characters: chars.p[text .. text + len) */
    int row;       /* lines side by side share a row; rows count from the top */
    uint8_t vertical; /* 1 when spans measure Y instead of X */
} OcrLine;

typedef struct {
    OcrLine *line; /* in reading order */
    int n;
    Str chars;
    Spans spans;
} OcrOut;

void ocr_free(OcrOut *o);

static inline bool ocr_text_append(Str *s, const WCHAR *text, int length)
{
    int before = s->n;
    str_addn(s, text, length);
    return s->n - before == length;
}
