/*
 * win_platform.h
 *
 * Internal declarations shared across the Win32 C11 platform backend.
 */

#ifndef SNIP_WIN_PLATFORM_H
#define SNIP_WIN_PLATFORM_H

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include "snip_core.h"

/* The caller keeps the converted text for the duration of the Win32 call.
 * Neither shared translation buffers nor window-owned pointers are retained. */
typedef wchar_t win_label_t[160];
const wchar_t *win_label(win_label_t dst, const char *english);
const wchar_t *win_ui_face(void);
void win_notice_clear(void);
void win_notice(const WCHAR *text, UINT duration_ms);
void win_notice_saved(const char *title, const WCHAR *path, const RECT *monitor);
void win_notice_anchor(void);
bool win_capture_stem(wchar_t *out);
int win_capture_folder(wchar_t *path, const char *folder);
uint32_t win_system_language(void);

#define WIN_MAX_PINS 32
#define BAND_HEIGHT 64
#define WM_OCR_INSTALLED (WM_APP + 41)
#define WM_OCR_READY (WM_APP + 12)
#define WM_UPDATE_READY (WM_APP + 14)
#define WM_TRANSLATE_EVENT (WM_APP + 42)
#define WM_TRANSLATE_TEST (WM_APP + 43)

/* Retained layer state stored per display on Windows. */
typedef struct {
    bool visible;
    bool prev_visible;
    bool is_solid;
    bool dirty;
    uint8_t opacity;
    uint32_t solid_bgra;
    snip_rect_t frame;
    snip_rect_t prev_frame;
    snip_rect_t dirty_rect;
    uint32_t *pixels;
    int32_t width;
    int32_t height;
} win_layer_t;

/* Per-monitor capture and overlay window state on Windows. */
typedef struct {
    HMONITOR monitor;
    RECT monitor_rect;
    float scale_factor;
    int32_t pixel_width;
    int32_t pixel_height;
    HBITMAP screen_dib;
    HBITMAP editor_dib;
    uint32_t *screen_pixels;
    int32_t screen_stride;
    struct ID3D11Texture2D *staging;
    struct ID3D11DeviceContext *reader;
    HMODULE d3d;
    uint16_t *hdr_pixels;
    uint32_t *back_pixels;
    HWND overlay_hwnd;
    int32_t display_index;
    wchar_t high_surrogate;
    bool dragging;
    snip_point_t corners[4];
    bool rotated;
    win_layer_t layers[SNIP_LAYER_COUNT];
} win_display_slot_t;

/* Global state for the Windows platform backend. */
typedef struct {
    HINSTANCE instance;
    HWND daemon_hwnd;
    int32_t display_count;
    int32_t captured_count;
    bool first_frame;
    HWND picker_popup;
    win_display_slot_t slots[SNIP_MAX_DISPLAYS];
    RECT snap_windows[SNIP_MAX_SNAP_RECTS * 2];
    HWND snap_handles[SNIP_MAX_SNAP_RECTS * 2];
    int32_t snap_mode;
    int32_t snap_count;
    HWND pin_windows[WIN_MAX_PINS];
    int32_t pin_count;
    bool pins_hidden;
    HWND prefs_hwnd;
    struct win_ocr_job *ocr_job;
    bool ocr_downloading, ocr_delivering;
    LARGE_INTEGER qpc_freq;
} win_context_t;

/* Monitor capture and DWM window snap functions (win_capture.c). */
void win_capture_set_fast(bool fast);
void win_capture_shutdown(void);
bool win_capture_begin(void *ctx, snip_display_list_t *out_displays);
bool win_picker_sample(void *ctx, int32_t display, snip_rect_t rect, uint32_t *pixels);
bool win_capture_map_cpu(void *ctx, int32_t display_index, snip_display_t *display);
void win_capture_end(void *ctx);
void win_snap_query_async(void *ctx,
                          int32_t display_index,
                          snip_point_t point,
                          snip_snap_callback_t callback,
                          void *user_data);

/* Overlay window creation and retained layer compositing (win_compositor.c). */
bool win_overlay_register_class(HINSTANCE instance);
bool win_overlay_open(win_context_t *win);
void win_overlay_close(win_context_t *win);
bool win_confirm_exit(void *ctx);
bool win_hdr_output(void *ctx, const uint8_t *png, size_t length, int32_t mode,
                    const uint32_t *bgra, int32_t width, int32_t height);
bool win_choose_color(void *ctx, uint32_t *rgb);
snip_layer_handle_t win_layer_get(void *ctx, int32_t display_index, snip_layer_kind_t kind);
void win_layer_bind_texture(void *ctx, snip_layer_handle_t layer, void *tex, int32_t w, int32_t h);
void win_layer_set_solid(void *ctx, snip_layer_handle_t layer, uint32_t premul_bgra);
void win_layer_upload_dirty(void *ctx,
                            snip_layer_handle_t layer,
                            snip_rect_t dirty_rect,
                            const uint32_t *pixels_bgra,
                            int32_t full_width,
                            int32_t full_height,
                            int32_t stride_pixels);
void win_layer_set_box(void *ctx,
                       snip_layer_handle_t layer,
                       snip_rect_t frame,
                       uint8_t opacity,
                       bool visible);
void win_layer_commit(void *ctx);

/* Native GDI text measurement and rasterization (win_text.c). */
void win_text_reset(void);
snip_size_t win_text_measure(void *ctx, const snip_font_t *font, const char *text_utf8, size_t len);
void win_text_rasterize(void *ctx,
                        const snip_font_t *font,
                        const char *text_utf8,
                        size_t len,
                        uint8_t *alpha_buf,
                        int32_t width,
                        int32_t height,
                        int32_t stride_bytes);
void win_ime_set_caret(void *ctx, int32_t display_index, snip_rect_t caret_rect);

/* Clipboard, BMP/file saving, Pin windows, and Win32 Prefs (win_io.c). */
bool win_clipboard_write_image(void *ctx, const uint32_t *px, int32_t w, int32_t h, int32_t stride);
bool win_clipboard_write_text(void *ctx, const char *text_utf8, size_t len);
bool win_image_save_file(void *ctx,
                         const char *path_utf8,
                         snip_image_format_t format,
                         const uint32_t *px,
                         int32_t w,
                         int32_t h,
                         int32_t stride);
bool win_image_save_dialog(void *ctx,
                           const char *default_name_utf8,
                           const uint32_t *px,
                           int32_t w,
                           int32_t h,
                           int32_t stride);
bool win_pin_create(void *ctx,
                    int32_t display_index,
                    snip_rect_t frame,
                    const uint32_t *px,
                    int32_t w,
                    int32_t h,
                    int32_t stride);
bool win_pin_translate_create(void *ctx,
                              int32_t display_index,
                              snip_rect_t frame,
                              const uint32_t *px,
                              int32_t w,
                              int32_t h,
                              int32_t stride);
void win_pin_toggle_all(void *ctx);
void win_pin_set_borders_hidden(win_context_t *win, bool hidden);
bool win_pin_clipboard(win_context_t *win);
void win_settings_show(void *ctx, const snip_pref_schema_t *schema);
bool win_ocr_key(MSG *msg);
void win_ocr_panel(void *ctx, int32_t display, snip_rect_t region, const char *text, size_t len);
void win_ocr_show_result(void *ctx, const char *text_utf8, size_t text_len);
bool win_ocr_recognize_async(void *ctx,
                             const uint32_t *px,
                             int32_t w,
                             int32_t h,
                             int32_t stride,
                             snip_ocr_callback_t callback,
                             void *user_data);
typedef struct {
    int32_t left, top, right, bottom;
    int32_t row;
    uint32_t char_offset;
    uint32_t char_count;
    uint8_t vertical;
    uint8_t pad[3];
} win_ocr_line_rec_t;

typedef struct {
    int32_t a, b;
} win_ocr_char_span_t;

typedef struct {
    uint32_t line_count;
    uint32_t char_count;
} win_ocr_layout_t;

static inline const win_ocr_line_rec_t *win_ocr_layout_lines(const win_ocr_layout_t *l) {
    return (const win_ocr_line_rec_t *)(l + 1);
}
static inline const win_ocr_char_span_t *win_ocr_layout_spans(const win_ocr_layout_t *l) {
    return (const win_ocr_char_span_t *)(win_ocr_layout_lines(l) + l->line_count);
}
static inline const WCHAR *win_ocr_layout_chars(const win_ocr_layout_t *l) {
    return (const WCHAR *)(win_ocr_layout_spans(l) + l->char_count);
}
static inline size_t win_ocr_layout_bytes(uint32_t lines, uint32_t chars) {
    return sizeof(win_ocr_layout_t) +
           (size_t)lines * sizeof(win_ocr_line_rec_t) +
           (size_t)chars * sizeof(win_ocr_char_span_t) +
           ((size_t)chars + 1) * sizeof(WCHAR);
}

typedef void (*win_ocr_layout_callback_t)(win_ocr_layout_t *layout, bool ok, void *user_data);
bool win_ocr_layout_async(win_context_t *win,
                          const uint32_t *px,
                          int32_t w,
                          int32_t h,
                          int32_t stride,
                          win_ocr_layout_callback_t callback,
                          void *user_data);
void win_pin_ocr_pump(win_context_t *win);
void win_ocr_complete(win_context_t *win);
bool win_ocr_packed(void);
bool win_ocr_installed(void);
bool win_ocr_download(BYTE *data, DWORD max, DWORD *size);
void win_ocr_manage(win_context_t *win, bool install);
void win_ocr_refresh(win_context_t *win);
void win_ocr_prepare(win_context_t *win);
void win_ocr_stop(void);
int win_ocr_child(const char *handle);
typedef void (__cdecl *win_ocr_line_t)(void *, int, int, int, int, const char *, int);
typedef void (__cdecl *win_ocr_layout_line_t)(void *, int, int, int, int, int, uint8_t,
                                              const WCHAR *, const int32_t *, int);
bool win_ocr_offline(const uint32_t *pixels, int width, int height, win_ocr_line_t emit, void *ctx);
bool win_ocr_offline_layout(const uint32_t *pixels, int width, int height, win_ocr_layout_line_t emit, void *ctx);
void win_long_capture_start(void *ctx, int32_t display_index, snip_rect_t region);
bool win_long_active(void);
void win_long_cancel(void);
int win_record_state(void);
void win_update_start(win_context_t *win, bool install);
void win_update_finish(win_context_t *win);
void win_update_resume(void);
void win_record_command(bool stop);
void win_record_shutdown(void);
void win_record_start(void *ctx, int32_t display_index, snip_rect_t region, bool as_gif);
const WCHAR *win_config_name(void);
void win_apply_preferences(void);
WCHAR *win_process_name(DWORD pid, WCHAR path[MAX_PATH]);
bool win_use_config_directory(const WCHAR *dir);
size_t win_config_path(void *ctx, char *out_path, size_t out_cap);

/* In-place screenshot translation (win_translate.c). */
typedef struct {
    RECT rc;
    RECT erase_rc;
    RECT drawn_rc;
    int line_start;
    int line_count;
    int avg_line_h;
    int visual_cap_h;
    int visual_cy;
    int line_pitch;
    int drawn_font_h;
    uint32_t bg_top;
    uint32_t bg_bot;
    uint32_t fg_rgb;
    int align;
    int weight;        /* 300=Light, 400=Regular, 600=Semibold, 700=Bold */
    int expand_r;
    int expand_b;
    bool is_complex;
    bool bold;
    bool src_cjk;
    bool vertical;
    bool translated;
    char *src_utf8;
    WCHAR *dst_wide;
} win_tr_block_t;

typedef struct {
    win_tr_block_t *blocks;
    RECT *line_rects;
    int block_count;
    int line_rect_count;
    int done_count;
} win_tr_plan_t;

typedef struct win_tr_job win_tr_job_t;

typedef struct {
    HWND target_pin;
    uint32_t gen;
    int block_index;   /* >=0: block update; -1: job finished */
    bool ok;
    int elapsed_ms;
    WCHAR *text;       /* owned by event when block_index >= 0 */
    char error[128];
} win_tr_event_t;

win_tr_plan_t *win_tr_build_plan(const uint32_t *bgra, int w, int h, const win_ocr_layout_t *layout);
void win_tr_free_plan(win_tr_plan_t *plan);
void win_tr_paint_block(const uint32_t *orig_px, HBITMAP dst_dib, uint32_t *dst_px,
                        int w, int h, win_tr_plan_t *plan, int block_idx);
win_ocr_layout_t *win_tr_build_layout(const win_tr_plan_t *plan, int w, int h);
win_tr_job_t *win_tr_start_job(HWND daemon_hwnd, HWND target_pin, uint32_t gen,
                               const win_tr_plan_t *plan, const snip_translate_config_t *cfg);
void win_tr_cancel_job(win_tr_job_t *job);
void win_tr_test_connection(HWND daemon_hwnd, const snip_translate_config_t *cfg);
void win_pin_handle_translate_event(win_context_t *win, win_tr_event_t *ev);
void win_translate_handle_test_event(win_context_t *win, win_tr_event_t *ev);

#endif /* SNIP_WIN_PLATFORM_H */
