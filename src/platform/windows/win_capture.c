/*
 * win_capture.c
 *
 * Multi-monitor DXGI/GDI desktop capture and DWM extended-frame window snapping.
 */

#include "win_media.h"
#include <assert.h>
#include <dwmapi.h>
#include <stdlib.h>
#include <string.h>
#include <uiautomationclient.h>

static void cancel_snap(win_context_t *win);

/* A warmed device holds no desktop frame. Duplication exists only during capture. */
typedef struct {
    HMONITOR monitor;
    IDXGIOutput1 *output;
    ID3D11Device *device;
    bool use_gdi;
} gpu_output_t;

static struct {
    SRWLOCK lock;
    PTP_WORK worker;
    LONG enabled;
    HMODULE dxgi, d3d;
    IDXGIFactory1 *factory;
    gpu_output_t outputs[SNIP_MAX_DISPLAYS];
    int32_t count;
} gpu;

static const GUID kFactory1 = { 0x770aae78, 0xf26f, 0x4dba, { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };
static const GUID kOutput1 = { 0x00cddea8, 0x939b, 0x4b83, { 0xa3, 0x40, 0xa6, 0x85, 0x22, 0x66, 0x66, 0xcc } };
static const GUID kTexture2D = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };
static const GUID kDevice3 = { 0x6007896c, 0x3244, 0x4afd, { 0xbf, 0x18, 0xa6, 0xd3, 0xbe, 0xda, 0x50, 0x23 } };

/* Drop device references after a topology change or a switch back to GDI. */
static void release_gpu(void) {
    while (gpu.count > 0) {
        gpu_output_t *item = &gpu.outputs[--gpu.count];
        IDXGIOutput1_Release(item->output);
        ID3D11Device_Release(item->device);
    }
    if (gpu.factory) IDXGIFactory1_Release(gpu.factory);
    if (gpu.d3d) FreeLibrary(gpu.d3d);
    if (gpu.dxgi) FreeLibrary(gpu.dxgi);
    gpu.factory = NULL;
    gpu.d3d = gpu.dxgi = NULL;
}

/* One hardware device per adapter, shared across attached displays. */
static void build_gpu(void) {
    gpu.dxgi = LoadLibraryExW(L"dxgi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    gpu.d3d = LoadLibraryExW(L"d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!gpu.dxgi || !gpu.d3d) return;
    HRESULT (WINAPI *create_factory)(REFIID, void **) = (void *)GetProcAddress(gpu.dxgi, "CreateDXGIFactory1");
    PFN_D3D11_CREATE_DEVICE create_device = (void *)GetProcAddress(gpu.d3d, "D3D11CreateDevice");
    if (!create_factory || !create_device || FAILED(create_factory(&kFactory1, (void **)&gpu.factory))) return;

    for (UINT ai = 0; gpu.count < SNIP_MAX_DISPLAYS; ai++) {
        IDXGIAdapter1 *adapter = NULL;
        if (FAILED(IDXGIFactory1_EnumAdapters1(gpu.factory, ai, &adapter))) break;
        ID3D11Device *device = NULL;
        DXGI_ADAPTER_DESC1 info;
        bool hardware = SUCCEEDED(IDXGIAdapter1_GetDesc1(adapter, &info)) && !(info.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
        for (UINT oi = 0; hardware && gpu.count < SNIP_MAX_DISPLAYS; oi++) {
            IDXGIOutput *output = NULL;
            if (FAILED(IDXGIAdapter1_EnumOutputs(adapter, oi, &output))) break;
            DXGI_OUTPUT_DESC desc;
            if (SUCCEEDED(IDXGIOutput_GetDesc(output, &desc)) && desc.AttachedToDesktop) {
                if (!device) {
                    create_device((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                  NULL, 0, D3D11_SDK_VERSION, &device, NULL, NULL);
                }
                gpu_output_t *item = &gpu.outputs[gpu.count];
                if (device && SUCCEEDED(IDXGIOutput_QueryInterface(output, &kOutput1, (void **)&item->output))) {
                    item->monitor = desc.Monitor;
                    item->device = device;
                    item->use_gdi = false;
                    ID3D11Device_AddRef(device);
                    gpu.count++;
                }
            }
            IDXGIOutput_Release(output);
        }
        if (device) ID3D11Device_Release(device);
        IDXGIAdapter1_Release(adapter);
    }
}

/* Never make a hotkey wait for the graphics driver to initialize. */
static void CALLBACK prepare_gpu(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work) {
    (void)instance;
    (void)context;
    (void)work;
    AcquireSRWLockExclusive(&gpu.lock);
    release_gpu();
    if (InterlockedCompareExchange(&gpu.enabled, 0, 0)) {
        build_gpu();
        if (!gpu.count) release_gpu();
    }
    ReleaseSRWLockExclusive(&gpu.lock);
}

void win_capture_set_fast(bool fast) {
    if (InterlockedExchange(&gpu.enabled, fast) == (LONG)fast) return;
    if (!gpu.worker) gpu.worker = CreateThreadpoolWork(prepare_gpu, NULL, NULL);
    if (gpu.worker) SubmitThreadpoolWork(gpu.worker);
}

void win_capture_shutdown(void) {
    if (gpu.worker) {
        WaitForThreadpoolWorkCallbacks(gpu.worker, TRUE);
        CloseThreadpoolWork(gpu.worker);
        gpu.worker = NULL;
    }
    release_gpu();
}

static HBITMAP create_topdown_dib(int32_t width, int32_t height, uint32_t **out_pixels);

/* Only GDI and the tone-mapped HDR preview need a separate bitmap. */
static bool ensure_bitmap(win_display_slot_t *slot) {
    if (!slot->screen_dib) {
        slot->screen_stride = slot->pixel_width;
        slot->screen_dib = create_topdown_dib(slot->pixel_width, slot->pixel_height, &slot->screen_pixels);
    }
    return slot->screen_dib != NULL;
}

static void release_staging(win_display_slot_t *slot) {
    if (!slot->staging) return;
    ID3D11DeviceContext_Unmap(slot->reader, (ID3D11Resource *)slot->staging, 0);
    ID3D11Texture2D_Release(slot->staging);
    ID3D11DeviceContext_Release(slot->reader);
    FreeLibrary(slot->d3d);
    slot->staging = NULL;
    slot->reader = NULL;
    slot->d3d = NULL;
    slot->screen_pixels = NULL;
}

/* For SDR, the mapped staging texture is the frozen screenshot. The duplication
 * and its desktop frame can be released immediately, even while editing. */
static bool read_texture(ID3D11Device *device, ID3D11Texture2D *texture, win_display_slot_t *slot,
                         UINT white, bool preserve) {
    int w = slot->pixel_width, h = slot->pixel_height;
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(texture, &desc);
    DXGI_FORMAT format = white ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    if (desc.Format != format || desc.Width != (UINT)w || desc.Height != (UINT)h) return false;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | (white ? 0 : D3D11_CPU_ACCESS_WRITE);
    ID3D11Texture2D *stage = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(device, &desc, NULL, &stage))) return false;

    ID3D11DeviceContext *ctx = NULL;
    ID3D11Device_GetImmediateContext(device, &ctx);
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stage, (ID3D11Resource *)texture);
    D3D11_MAPPED_SUBRESOURCE map;
    bool ok = false;
    D3D11_MAP access = white ? D3D11_MAP_READ : D3D11_MAP_READ_WRITE;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stage, 0, access, 0, &map))) {
        if (white && map.RowPitch / 8 >= (UINT)w && !shot_hdr_blank(map.pData, map.RowPitch, w, h) &&
            ensure_bitmap(slot)) {
            HdrTransfer *table = NULL;
            ok = shot_scrgb_to_bgra(&table, slot->screen_pixels, w, map.pData, map.RowPitch, w, h, white);
            if (ok && preserve) slot->hdr_pixels = shot_copy_hdr(map.pData, map.RowPitch, w, h);
            free(table);
        } else if (!white && map.RowPitch % 4 == 0 && map.RowPitch / 4 >= (UINT)w &&
                   GetModuleHandleExW(0, L"d3d11.dll", &slot->d3d)) {
            /* A display change can rebuild the device list before we close. */
            slot->reader = ctx;
            slot->staging = stage;
            slot->screen_pixels = map.pData;
            slot->screen_stride = (int32_t)(map.RowPitch / 4);
            return true;
        }
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stage, 0);
    }
    ID3D11Texture2D_Release(stage);
    ID3D11DeviceContext_Release(ctx);
    return ok;
}

/* Some virtual adapters report a successful readback but return opaque black.
 * Normal desktops leave this loop at the first colored pixel. */
static bool has_color(const win_display_slot_t *slot) {
    for (int y = 0; y < slot->pixel_height; y++) {
        const uint32_t *p = slot->screen_pixels + (size_t)y * slot->screen_stride;
        for (int x = 0; x < slot->pixel_width; x++)
            if (p[x] & 0xffffff) return true;
    }
    return false;
}

#define BLANK_DESKTOP MAKE_HRESULT(SEVERITY_SUCCESS, FACILITY_ITF, 0x201)

/* Reuse the recorder's HDR transfer and honor the driver's protected-content mask. */
static HRESULT capture_output(gpu_output_t *item, win_display_slot_t *slot, bool preserve, bool *hdr) {
    DXGI_OUTPUT_DESC desc;
    if (FAILED(IDXGIOutput1_GetDesc(item->output, &desc)) ||
        desc.Monitor != item->monitor || !EqualRect(&slot->monitor_rect, &desc.DesktopCoordinates)) return DXGI_ERROR_ACCESS_LOST;
    int mode = shot_output_mode((IDXGIOutput *)item->output, desc.DeviceName);
    *hdr = mode == SHOT_COLOR_HDR;
    if (desc.Rotation != DXGI_MODE_ROTATION_IDENTITY || mode == SHOT_COLOR_GDI ||
        (!*hdr && item->use_gdi)) return S_FALSE;

    IDXGIOutputDuplication *dup = NULL;
    UINT white = 0;
    if (*hdr) {
        white = shot_hdr_duplicate(item->output, item->device, desc.DeviceName, &dup);
        if (!white) return S_FALSE;
    } else {
        HRESULT hr = IDXGIOutput1_DuplicateOutput(item->output, (IUnknown *)item->device, &dup);
        if (FAILED(hr)) return hr;
    }

    DXGI_OUTDUPL_FRAME_INFO frame;
    IDXGIResource *resource;
    /* Allow one refresh on 30 Hz displays, with no delay when a frame is ready. */
    HRESULT hr = win_first_frame(dup, 36, &frame, &resource);
    if (SUCCEEDED(hr)) {
        ID3D11Texture2D *texture = NULL;
        bool ok = resource && SUCCEEDED(IDXGIResource_QueryInterface(resource, &kTexture2D, (void **)&texture)) &&
                  read_texture(item->device, texture, slot, white, preserve);
        if (texture) ID3D11Texture2D_Release(texture);
        if (resource) IDXGIResource_Release(resource);
        IDXGIOutputDuplication_ReleaseFrame(dup);
        hr = ok ? S_OK : frame.ProtectedContentMaskedOut ? E_ABORT : S_FALSE;
        if (ok && !white && !frame.ProtectedContentMaskedOut && !has_color(slot)) {
            release_staging(slot);
            hr = BLANK_DESKTOP;
        }
    }
    IDXGIOutputDuplication_Release(dup);
    return hr;
}

/* GDI remains available if the device is cold, rotated, or temporarily unavailable. */
static HRESULT capture_fast(win_display_slot_t *slot, bool *hdr) {
    bool preserve = snip_core_settings().hdr_output && !snip_core_picker_mode();
    HRESULT hr = S_FALSE;
    bool known = false;
    if (gpu.enabled && TryAcquireSRWLockExclusive(&gpu.lock)) {
        if (gpu.factory && !IDXGIFactory1_IsCurrent(gpu.factory)) {
            hr = DXGI_ERROR_ACCESS_LOST;
        } else {
            for (int32_t i = 0; i < gpu.count; i++) {
                if (gpu.outputs[i].monitor == slot->monitor) {
                    hr = capture_output(&gpu.outputs[i], slot, preserve, hdr);
                    known = hr != DXGI_ERROR_ACCESS_LOST;
                    break;
                }
            }
        }
        ReleaseSRWLockExclusive(&gpu.lock);
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_ACCESS_LOST) {
        SubmitThreadpoolWork(gpu.worker);
    }
    /* A cold device or explicit GDI mode must never be labeled as an FP16 source.
     * WGC verifies that this monitor is HDR before opening a capture session. */
    if (hr != S_OK && hr != E_ABORT && (*hdr || (preserve && !known))) {
        HdrWgc *wgc = shot_wgc_open(slot->monitor, *hdr);
        if (wgc) {
            Img img = { .w = slot->pixel_width, .h = slot->pixel_height,
                        .hdr_out = preserve ? &slot->hdr_pixels : NULL };
            if (ensure_bitmap(slot)) img.px = slot->screen_pixels;
            if (img.px && shot_wgc_read(wgc, &img, &slot->monitor_rect, 100, false)) {
                *hdr = true;
                hr = S_OK;
            }
            shot_wgc_close(wgc);
        }
    }
    return hr;
}

/* Flush the driver's deferred staging allocations after a capture, off the drag path. */
static void trim_gpu(void) {
    if (!TryAcquireSRWLockExclusive(&gpu.lock)) return;
    for (int32_t i = 0; i < gpu.count; i++) {
        ID3D11Device *device = gpu.outputs[i].device;
        if (i && device == gpu.outputs[i - 1].device) continue;
        ID3D11DeviceContext *ctx = NULL;
        ID3D11Device_GetImmediateContext(device, &ctx);
        ID3D11DeviceContext_Flush(ctx);
        ID3D11DeviceContext_Release(ctx);
        IDXGIDevice3 *dx = NULL;
        if (SUCCEEDED(ID3D11Device_QueryInterface(device, &kDevice3, (void **)&dx))) {
            IDXGIDevice3_Trim(dx);
            IDXGIDevice3_Release(dx);
        }
    }
    ReleaseSRWLockExclusive(&gpu.lock);
}

typedef HRESULT(WINAPI *pfn_get_dpi_for_monitor_t)(HMONITOR, int, UINT *, UINT *);

/* Query per-monitor DPI scale factor via dynamically loaded shcore.dll. */
static float query_monitor_scale(HMONITOR monitor) {
    static pfn_get_dpi_for_monitor_t get_dpi = NULL;
    static bool probed = false;
    if (!probed) {
        probed = true;
        HMODULE shcore = LoadLibraryExW(L"shcore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (shcore != NULL) {
            get_dpi = (pfn_get_dpi_for_monitor_t)(void *)GetProcAddress(shcore, "GetDpiForMonitor");
        }
    }
    if (get_dpi != NULL) {
        UINT dpi_x = 96;
        UINT dpi_y = 96;
        if (SUCCEEDED(get_dpi(monitor, 0, &dpi_x, &dpi_y)) && dpi_x >= 96) {
            return (float)dpi_x / 96.0f;
        }
    }
    return 1.0f;
}

/* Create a top-down 32bpp BGRA DIB section and return its bitmap and pixels. */
static HBITMAP create_topdown_dib(int32_t width, int32_t height, uint32_t **out_pixels) {
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(NULL, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (bmp != NULL && out_pixels != NULL) {
        *out_pixels = (uint32_t *)bits;
    }
    return bmp;
}

typedef struct {
    win_context_t *win;
    snip_display_list_t *out_list;
    HDC screen_dc;
} enum_monitor_ctx_t;

/* The live picker has a single small surface, shared across monitors. Keep a
 * separate HDR session only for the monitor currently under the pointer. */
static struct {
    HDC dc;
    HBITMAP dib;
    uint32_t *pixels;
    HMONITOR monitor;
    HdrWgc *hdr;
} picker;

static void close_picker(void) {
    shot_wgc_close(picker.hdr);
    if (picker.dc) DeleteDC(picker.dc);
    if (picker.dib) DeleteObject(picker.dib);
    memset(&picker, 0, sizeof(picker));
}

static bool open_picker(void) {
    picker.dc = CreateCompatibleDC(NULL);
    picker.dib = create_topdown_dib(25, 19, &picker.pixels);
    if (picker.dc && picker.dib && SelectObject(picker.dc, picker.dib)) return true;
    close_picker();
    return false;
}

bool win_picker_sample(void *ctx, int32_t display, snip_rect_t rect, uint32_t *pixels) {
    win_context_t *win = ctx;
    if (!pixels || display < 0 || display >= win->display_count) return false;
    win_display_slot_t *slot = &win->slots[display];
    int w = rect.right - rect.left, h = rect.bottom - rect.top;
    if (w < 1 || h < 1 || w > 25 || h > 19 || rect.left < 0 || rect.top < 0 ||
        rect.right > slot->pixel_width || rect.bottom > slot->pixel_height) return false;
    if (!picker.dc) {
        if (!slot->screen_pixels) return false;
        for (int i = 0; i < h; i++) {
            const uint32_t *row = slot->screen_pixels + (size_t)(rect.top + i) * slot->screen_stride + rect.left;
            for (int j = 0; j < w; j++) *pixels++ = row[j] | 0xff000000u;
        }
        return true;
    }
    int x = slot->monitor_rect.left + rect.left, y = slot->monitor_rect.top + rect.top;
    if (picker.monitor != slot->monitor) {
        shot_wgc_close(picker.hdr);
        picker.monitor = slot->monitor;
        picker.hdr = shot_wgc_open(slot->monitor, false);
    }
    if (picker.hdr) {
        RECT area = { x, y, x + w, y + h };
        Img img = {.px = pixels, .w = w, .h = h};
        if (shot_wgc_read(picker.hdr, &img, &area, 16, false)) return true;
    }
    HDC screen = GetDC(NULL);
    if (!screen) return false;
    bool ok = BitBlt(picker.dc, 0, 0, w, h, screen, x, y, SRCCOPY | CAPTUREBLT) != FALSE;
    ReleaseDC(NULL, screen);
    if (!ok || !GdiFlush()) return false;
    for (int row = 0; row < h; row++) {
        memcpy(pixels + row * w, picker.pixels + row * 25, (size_t)w * 4);
    }
    return true;
}

/* Release the captured image and compositor scratch without losing the monitor origin. */
static void release_bitmaps(win_display_slot_t *slot) {
    release_staging(slot);
    if (slot->screen_dib != NULL) DeleteObject(slot->screen_dib);
    if (slot->editor_dib) DeleteObject(slot->editor_dib);
    else free(slot->back_pixels);
    slot->editor_dib = NULL;
    free(slot->hdr_pixels);
    slot->hdr_pixels = NULL;
    slot->screen_dib = NULL;
    slot->screen_pixels = slot->back_pixels = NULL;
}

/* Capture each active monitor into one top-down BGRA surface. */
static BOOL CALLBACK enum_monitor_proc(HMONITOR monitor, HDC hdc, LPRECT rect, LPARAM lparam) {
    (void)hdc;
    enum_monitor_ctx_t *ectx = (enum_monitor_ctx_t *)lparam;
    win_context_t *win = ectx->win;
    if (win->display_count >= SNIP_MAX_DISPLAYS) {
        return FALSE;
    }

    int32_t width = rect->right - rect->left;
    int32_t height = rect->bottom - rect->top;
    if (width <= 0 || height <= 0) {
        return TRUE;
    }

    win_display_slot_t *slot = &win->slots[win->display_count];
    memset(slot, 0, sizeof(*slot));
    slot->monitor = monitor;
    slot->display_index = win->display_count;
    slot->monitor_rect = *rect;
    slot->scale_factor = query_monitor_scale(monitor);
    slot->pixel_width = width;
    slot->pixel_height = height;

    snip_display_t *out = &ectx->out_list->displays[win->display_count];
    bool hdr = false;
    HRESULT hr = S_FALSE;
    if (picker.dc) goto describe;
    slot->back_pixels = (uint32_t *)malloc((size_t)max(width, height) * BAND_HEIGHT * sizeof(uint32_t));
    if (!slot->back_pixels) return TRUE;
    hr = capture_fast(slot, &hdr);
    if (hr != S_OK) {
        HDC dc = CreateCompatibleDC(ectx->screen_dc);
        bool captured = hr != E_ABORT && dc && ensure_bitmap(slot) && SelectObject(dc, slot->screen_dib) &&
                        BitBlt(dc, 0, 0, width, height, ectx->screen_dc, rect->left, rect->top, SRCCOPY | CAPTUREBLT);
        if (captured) GdiFlush();
        if (dc) DeleteDC(dc);
        if (!captured) {
            release_bitmaps(slot);
            return TRUE;
        }
        /* Only bypass this output if GDI disproves the black DXGI frame.
         * Switching engines or reconnecting the display resets this decision. */
        if (hr == BLANK_DESKTOP && has_color(slot) &&
            TryAcquireSRWLockExclusive(&gpu.lock)) {
            for (int32_t i = 0; i < gpu.count; i++) {
                if (gpu.outputs[i].monitor == monitor) gpu.outputs[i].use_gdi = true;
            }
            ReleaseSRWLockExclusive(&gpu.lock);
        }
    }

describe:
    memset(out, 0, sizeof(*out));
    out->display_id = win->display_count;
    out->bounds.left = rect->left;
    out->bounds.top = rect->top;
    out->bounds.right = rect->right;
    out->bounds.bottom = rect->bottom;
    out->scale_factor = slot->scale_factor;
    out->pixel_width = width;
    out->pixel_height = height;
    out->stride_pixels = slot->screen_stride;
    out->pixels_bgra = hdr && hr == S_OK ? slot->screen_pixels : NULL;
    out->native_texture = (void *)slot->screen_pixels;
    out->is_hdr = hdr && hr == S_OK;
    out->hdr_rgba16f = slot->hdr_pixels;
    out->hdr_stride_pixels = slot->hdr_pixels ? width : 0;

    win->display_count++;
    return TRUE;
}

/* Capture all monitors and open borderless overlay windows. */
bool win_capture_begin(void *ctx, snip_display_list_t *out_displays) {
    assert(ctx != NULL);
    assert(out_displays != NULL);
    win_context_t *win = (win_context_t *)ctx;
    if (win->display_count != 0) return false;
    win_notice_clear();
    win->snap_count = -1;
    win->snap_mode = snip_core_settings().detect_mode;
    if (snip_core_picker_mode() == 2 && open_picker()) {
        enum_monitor_ctx_t live = {win, out_displays, NULL};
        EnumDisplayMonitors(NULL, NULL, enum_monitor_proc, (LPARAM)&live);
        uint32_t probe;
        if (win->display_count && win_overlay_open(win) &&
            win_picker_sample(win, 0, (snip_rect_t){0, 0, 1, 1}, &probe)) {
            out_displays->count = win->display_count;
            return true;
        }
        /* Unsupported display affinity, an unavailable tile, or a remote
         * desktop without composition falls back to the normal frozen image. */
        win_capture_end(win);
    }
    enum_monitor_ctx_t ectx = { win, out_displays, GetDC(NULL) };
    if (ectx.screen_dc == NULL) return false;
    win_pin_set_borders_hidden(win, true);
    EnumDisplayMonitors(NULL, NULL, enum_monitor_proc, (LPARAM)&ectx);
    ReleaseDC(NULL, ectx.screen_dc);
    if (win->display_count == 0) {
        win_pin_set_borders_hidden(win, false);
        return false;
    }

    if (!win_overlay_open(win)) {
        win_capture_end(win);
        return false;
    }
    POINT cursor;
    if (!snip_core_picker_mode() && GetCursorPos(&cursor)) {
        out_displays->cursor = (snip_point_t){cursor.x, cursor.y};
        out_displays->has_cursor = true;
    }
    win->captured_count = win->display_count;
    out_displays->count = win->display_count;
    return true;
}

/* The compositor uses RGB only. Normalize desktop alpha once, when the core
 * actually needs opaque pixels for annotation or output, never on F1. */
bool win_capture_map_cpu(void *ctx, int32_t display_index, snip_display_t *display) {
    assert(ctx != NULL);
    assert(display != NULL);
    win_context_t *win = (win_context_t *)ctx;
    if (display_index < 0 || display_index >= win->display_count) {
        return false;
    }
    win_display_slot_t *slot = &win->slots[display_index];
    if (!slot->screen_pixels) return false;
    for (int y = 0; y < slot->pixel_height; ++y) {
        uint32_t *row = slot->screen_pixels + (size_t)y * slot->screen_stride;
        for (int x = 0; x < slot->pixel_width; ++x) row[x] |= 0xff000000u;
    }
    display->pixels_bgra = slot->screen_pixels;
    display->stride_pixels = slot->screen_stride;
    return true;
}

/* Destroy overlay windows and free captured monitor bitmaps. */
void win_capture_end(void *ctx) {
    assert(ctx != NULL);
    win_context_t *win = (win_context_t *)ctx;
    cancel_snap(win);
    win_overlay_close(win);
    win_pin_set_borders_hidden(win, false);
    if (picker.dc) close_picker();
    win_text_reset();

    for (int32_t i = 0; i < win->display_count; i++) {
        win_display_slot_t *slot = &win->slots[i];
        release_bitmaps(slot);
        for (int32_t k = 0; k < SNIP_LAYER_COUNT; k++) {
            if (slot->layers[k].pixels != NULL) {
                free(slot->layers[k].pixels);
                slot->layers[k].pixels = NULL;
            }
        }
    }
    win->display_count = 0;
    GdiFlush();
    trim_gpu();
}

static bool window_bounds(HWND hwnd, RECT *bounds) {
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, bounds, sizeof(*bounds))) ||
           GetWindowRect(hwnd, bounds);
}

/* Take one front-to-back DWM snapshot for the lifetime of the frozen screenshot. */
static BOOL CALLBACK snap_enum_proc(HWND hwnd, LPARAM lparam) {
    win_context_t *win = (win_context_t *)lparam;
    if (win->snap_count >= (int32_t)ARRAYSIZE(win->snap_windows)) {
        return FALSE;
    }
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }

    /* Keep the app's own pins and Preferences, but ignore capture overlays. */
    for (int32_t i = 0; i < win->display_count; ++i)
        if (hwnd == win->slots[i].overlay_hwnd) return TRUE;
    WCHAR name[16];
    if (GetClassNameW(hwnd, name, ARRAYSIZE(name)) &&
        (!lstrcmpW(name, L"Progman") || !lstrcmpW(name, L"WorkerW"))) return TRUE;

    /* A transparent desktop mask may be first in z-order even though the
     * pointer belongs to the window underneath. Keep translucent windows. */
    LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TRANSPARENT) return TRUE;
    if (ex & WS_EX_LAYERED) {
        BYTE alpha;
        DWORD flags;
        if (GetLayeredWindowAttributes(hwnd, NULL, &alpha, &flags) &&
            (flags & LWA_ALPHA) && !alpha) return TRUE;
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return TRUE;
    }

    RECT r;
    if (window_bounds(hwnd, &r) && !IsRectEmpty(&r)) {
        win->snap_handles[win->snap_count] = hwnd;
        win->snap_windows[win->snap_count++] = r;
    }
    return TRUE;
}

/* The native chain is ready on the first frame. One worker follows the latest
 * point, caching siblings as well as hits while the captured window is frozen. */
#define SNAP_TIMER 0x534e
#define SNAP_NODES 1024

typedef struct {
    HWND target;
    DWORD pid;
    RECT bounds;
    POINT point;
    LONG generation;
} snap_request_t;

typedef struct {
    RECT rects[SNAP_NODES];
    int count;
} snap_elements_t;

typedef struct {
    snip_rect_t rects[SNIP_MAX_SNAP_RECTS];
    int count;
} snap_chain_t;

static struct {
    const win_context_t *win;
    snap_request_t request;
    snap_chain_t native;
    snap_chain_t visual;
    snap_elements_t cached;
    RECT monitor;
    RECT target_bounds;
    int32_t target_index;
    int32_t display;
    snip_snap_callback_t callback;
    void *user;
    POINT vis_point;
    int32_t vis_display;
    bool vis_valid;
    ULONGLONG last_move_ms;
    bool armed, retried;
} pending;

/* The UI thread owns running except while phase is 1. The worker publishes
 * only screen rectangles. A cancelled capture never leaves a callback on it. */
static struct {
    snap_request_t request;
    snap_elements_t found;
    bool expired;
} running;
static volatile LONG snap_generation, snap_phase;

static void cancel_snap(win_context_t *win) {
    pending.request.generation = InterlockedIncrement(&snap_generation);
    if (pending.armed) KillTimer(win->daemon_hwnd, SNAP_TIMER);
    pending.armed = false;
    pending.request.target = NULL;
    pending.cached.count = 0;
    pending.visual.count = 0;
    pending.vis_valid = false;
}

static int64_t snap_area(snip_rect_t r) {
    return (int64_t)(r.right - r.left) * (r.bottom - r.top);
}

/* Reject sub-elements of a background window that are covered or sliced across by
 * strictly-in-front windows snap_windows[0 .. target_idx - 1]. */
static bool is_occluded_by_foreground(const win_context_t *win, int32_t target_idx, RECT r, int max_pct) {
    if (!win || target_idx <= 0) return false;
    int64_t area = (int64_t)(r.right - r.left) * (int64_t)(r.bottom - r.top);
    if (area <= 0) return true;
    int64_t total_ov = 0;
    for (int32_t k = 0; k < target_idx && k < win->snap_count; ++k) {
        RECT ov;
        if (!IntersectRect(&ov, &r, &win->snap_windows[k])) continue;
        int ow = ov.right - ov.left;
        int oh = ov.bottom - ov.top;
        if (ow <= 3 || oh <= 3) continue;
        if (max_pct <= 0) return true;
        int64_t oa = (int64_t)ow * (int64_t)oh;
        if (ow >= 18 && oh >= 18 && oa * 100 >= area * max_pct) return true;
        total_ov += oa;
        if (total_ov * 100 >= area * max_pct) return true;
    }
    return false;
}

/* Keep the smallest candidates and reserve the client, window and screen at
 * the end of the chain even when many UI elements share a point. */
static void add_snap(snap_chain_t *chain, RECT r) {
    if (!PtInRect(&r, pending.request.point)) return;
    int x = pending.monitor.left, y = pending.monitor.top;
    snip_rect_t local = {r.left - x, r.top - y, r.right - x, r.bottom - y};
    if (local.right - local.left < 8 || local.bottom - local.top < 8) return;
    int64_t area = snap_area(local);
    int i = 0;
    while (i < chain->count) {
        snip_rect_t *p = &chain->rects[i];
        if (abs(p->left - local.left) <= 4 && abs(p->top - local.top) <= 4 &&
            abs(p->right - local.right) <= 4 && abs(p->bottom - local.bottom) <= 4) {
            /* Keep the slightly larger outer box when inner/outer edges of a border collide. */
            if (area > snap_area(*p)) *p = local;
            return;
        }
        if (snap_area(*p) > area) break;
        i++;
    }
    int end = chain->count;
    if (end == SNIP_MAX_SNAP_RECTS) {
        end -= 4;
        if (i > end) return;
    } else chain->count++;
    memmove(chain->rects + i + 1, chain->rects + i, (size_t)(end - i) * sizeof(local));
    chain->rects[i] = local;
}

/* ---------- Pure-Pixel Visual Shape / Card / Image Box Detector ---------- */

static inline int vis_rgb_diff(uint32_t a, uint32_t b) {
    int dr = (int)((a >> 16) & 255u) - (int)((b >> 16) & 255u);
    int dg = (int)((a >> 8) & 255u) - (int)((b >> 8) & 255u);
    int db = (int)(a & 255u) - (int)(b & 255u);
    return (dr < 0 ? -dr : dr) + (dg < 0 ? -dg : dg) + (db < 0 ? -db : db);
}

static inline int vis_luma(uint32_t c) {
    return (299 * (int)((c >> 16) & 255u) + 587 * (int)((c >> 8) & 255u) + 114 * (int)(c & 255u)) / 1000;
}

static inline int vis_h_edge(const uint32_t *px, int stride, int x, int y) {
    const uint32_t *r0 = px + (size_t)(y - 1) * (size_t)stride;
    const uint32_t *r1 = r0 + stride;
    const uint32_t *r2 = r1 + stride;
    int d1 = vis_rgb_diff(r1[x], r0[x]);
    int d2 = vis_rgb_diff(r2[x], r0[x]);
    return d1 > d2 ? d1 : d2;
}

static inline int vis_v_edge(const uint32_t *px, int stride, int x, int y) {
    const uint32_t *r = px + (size_t)y * (size_t)stride;
    int d1 = vis_rgb_diff(r[x], r[x - 1]);
    int d2 = vis_rgb_diff(r[x + 1], r[x - 1]);
    return d1 > d2 ? d1 : d2;
}

/* Require a straight UI edge (strong normal gradient AND at least one parallel track smooth along tangent),
 * rejecting chaotic artwork/illustration/photo textures inside icons or portraits. */
static inline bool vis_h_ui_edge(const uint32_t *px, int stride, int img_w, int img_h, int x, int y, int thr) {
    int gn = vis_h_edge(px, stride, x, y);
    if (gn < thr) return false;
    if (x < 2 || x + 2 >= img_w || y < 2 || y + 2 >= img_h) return true;
    int tlim = max(22, gn * 62 / 100);
    const uint32_t *r_mid = px + (size_t)y * (size_t)stride;
    if (vis_rgb_diff(r_mid[x - 2], r_mid[x + 2]) <= tlim) return true;
    const uint32_t *r_up = px + (size_t)(y - 2) * (size_t)stride;
    if (vis_rgb_diff(r_up[x - 2], r_up[x + 2]) <= tlim) return true;
    const uint32_t *r_dn = px + (size_t)(y + 2) * (size_t)stride;
    if (vis_rgb_diff(r_dn[x - 2], r_dn[x + 2]) <= tlim) return true;
    return false;
}

static inline bool vis_v_ui_edge(const uint32_t *px, int stride, int img_w, int img_h, int x, int y, int thr) {
    int gn = vis_v_edge(px, stride, x, y);
    if (gn < thr) return false;
    if (x < 2 || x + 2 >= img_w || y < 2 || y + 2 >= img_h) return true;
    int tlim = max(22, gn * 62 / 100);
    const uint32_t *ru = px + (size_t)(y - 2) * (size_t)stride;
    const uint32_t *rd = px + (size_t)(y + 2) * (size_t)stride;
    if (vis_rgb_diff(ru[x], rd[x]) <= tlim) return true;
    if (vis_rgb_diff(ru[x - 2], rd[x - 2]) <= tlim) return true;
    if (vis_rgb_diff(ru[x + 2], rd[x + 2]) <= tlim) return true;
    return false;
}

typedef struct { int pos, a, b; } vis_seg_t;

static int vis_trace_h(const uint32_t *px, int stride, int img_w, int img_h,
                       int x0, int y, int min_x, int max_x, int cont_t, int *out_l, int *out_r) {
    int lx = x0, gap = 0;
    for (int x = x0 - 1; x >= min_x; --x) {
        if (vis_h_ui_edge(px, stride, img_w, img_h, x, y, cont_t)) { lx = x; gap = 0; }
        else if (++gap > 2) break;
    }
    int rx = x0; gap = 0;
    for (int x = x0 + 1; x <= max_x; ++x) {
        if (vis_h_ui_edge(px, stride, img_w, img_h, x, y, cont_t)) { rx = x; gap = 0; }
        else if (++gap > 2) break;
    }
    *out_l = lx;
    *out_r = rx;
    return rx - lx + 1;
}

static int vis_trace_v(const uint32_t *px, int stride, int img_w, int img_h,
                       int x, int y0, int min_y, int max_y, int cont_t, int *out_t, int *out_b) {
    int ty = y0, gap = 0;
    for (int y = y0 - 1; y >= min_y; --y) {
        if (vis_v_ui_edge(px, stride, img_w, img_h, x, y, cont_t)) { ty = y; gap = 0; }
        else if (++gap > 2) break;
    }
    int by = y0; gap = 0;
    for (int y = y0 + 1; y <= max_y; ++y) {
        if (vis_v_ui_edge(px, stride, img_w, img_h, x, y, cont_t)) { by = y; gap = 0; }
        else if (++gap > 2) break;
    }
    *out_t = ty;
    *out_b = by;
    return by - ty + 1;
}

typedef struct {
    bool active;
    uint32_t out_avg;
    uint32_t in_avg;
    uint32_t edge_avg;
    int out_var;
    int in_var;
    int edge_var;
    int luma_step; /* in_luma - out_luma */
} vis_side_stats_t;

static uint32_t vis_avg_rgb(const uint32_t *arr, int n, int *out_var) {
    if (n <= 0) { if (out_var) *out_var = 999; return 0; }
    int sr = 0, sg = 0, sb = 0;
    for (int i = 0; i < n; ++i) {
        sr += (int)((arr[i] >> 16) & 255u);
        sg += (int)((arr[i] >> 8) & 255u);
        sb += (int)(arr[i] & 255u);
    }
    uint32_t avg = ((uint32_t)(sr / n) << 16) | ((uint32_t)(sg / n) << 8) | (uint32_t)(sb / n);
    if (out_var) {
        int vd = 0;
        for (int i = 0; i < n; ++i) vd += vis_rgb_diff(arr[i], avg);
        *out_var = vd / n;
    }
    return avg;
}

/* Verify that [l, t, r, b] is a genuine 4-sided closed UI shape (card, button,
 * portrait frame, or bordered panel). Every side MUST be a real, continuous,
 * straight drawn border — never a synthetic search-radius or window-clip cutoff. */
static bool vis_verify_box(const uint32_t *px, int stride, int img_w, int img_h,
                           int min_x, int max_x, int min_y, int max_y,
                           int l, int t, int r, int b, int cx, int cy) {
    int bw = r - l, bh = b - t;
    if (bw < 40 || bh < 24 || (int64_t)bw * bh < 1400) return false;
    if (l < min_x || t < min_y || r > max_x || b > max_y) return false;
    if (cx < l || cx >= r || cy < t || cy >= b) return false;

    /* Tight corner inset: accommodates rounded corners up to ~12px without masking
     * dead gaps between interior icons and outer card walls. */
    int ci = min(10, min(bw / 6, bh / 6));
    int x0 = l + ci, x1 = r - ci;
    int y0 = t + ci, y1 = b - ci;
    if (x1 <= x0 + 8 || y1 <= y0 + 6) return false;

    const int SAMPLES = 24;
    const int CONT_T = 20;
    int hits[4] = {0};
    int run_miss[4] = {0}, max_miss[4] = {0};
    bool end_a[4] = {false}, end_b[4] = {false};

    for (int i = 0; i < SAMPLES; ++i) {
        int x = x0 + (x1 - x0) * i / (SAMPLES - 1);
        int y = y0 + (y1 - y0) * i / (SAMPLES - 1);

        {
            bool ok = vis_h_ui_edge(px, stride, img_w, img_h, x, t, CONT_T) ||
                      (t > 1 && vis_h_ui_edge(px, stride, img_w, img_h, x, t - 1, CONT_T)) ||
                      (t + 1 < img_h - 1 && vis_h_ui_edge(px, stride, img_w, img_h, x, t + 1, CONT_T));
            if (ok) { hits[0]++; run_miss[0] = 0; if (i == 0) end_a[0] = true; if (i == SAMPLES - 1) end_b[0] = true; }
            else if (++run_miss[0] > max_miss[0]) max_miss[0] = run_miss[0];
        }
        {
            bool ok = vis_h_ui_edge(px, stride, img_w, img_h, x, b, CONT_T) ||
                      (b > 1 && vis_h_ui_edge(px, stride, img_w, img_h, x, b - 1, CONT_T)) ||
                      (b + 1 < img_h - 1 && vis_h_ui_edge(px, stride, img_w, img_h, x, b + 1, CONT_T));
            if (ok) { hits[1]++; run_miss[1] = 0; if (i == 0) end_a[1] = true; if (i == SAMPLES - 1) end_b[1] = true; }
            else if (++run_miss[1] > max_miss[1]) max_miss[1] = run_miss[1];
        }
        {
            bool ok = vis_v_ui_edge(px, stride, img_w, img_h, l, y, CONT_T) ||
                      (l > 1 && vis_v_ui_edge(px, stride, img_w, img_h, l - 1, y, CONT_T)) ||
                      (l + 1 < img_w - 1 && vis_v_ui_edge(px, stride, img_w, img_h, l + 1, y, CONT_T));
            if (ok) { hits[2]++; run_miss[2] = 0; if (i == 0) end_a[2] = true; if (i == SAMPLES - 1) end_b[2] = true; }
            else if (++run_miss[2] > max_miss[2]) max_miss[2] = run_miss[2];
        }
        {
            bool ok = vis_v_ui_edge(px, stride, img_w, img_h, r, y, CONT_T) ||
                      (r > 1 && vis_v_ui_edge(px, stride, img_w, img_h, r - 1, y, CONT_T)) ||
                      (r + 1 < img_w - 1 && vis_v_ui_edge(px, stride, img_w, img_h, r + 1, y, CONT_T));
            if (ok) { hits[3]++; run_miss[3] = 0; if (i == 0) end_a[3] = true; if (i == SAMPLES - 1) end_b[3] = true; }
            else if (++run_miss[3] > max_miss[3]) max_miss[3] = run_miss[3];
        }
    }

    for (int s = 0; s < 4; ++s) {
        if (!end_a[s] || !end_b[s]) return false;
        if (hits[s] < 21 || max_miss[s] > 1) return false;
    }

    /* Surround, border-stroke, and contrast-polarity coherence across all 4 sides.
     * Eliminates negative-space gaps between neighboring icons/portraits and
     * chaotic game artwork / illustration false positives. */
    vis_side_stats_t st[4] = {0};
    const int CS = 10;
    uint32_t ob[10], ib[10], eb[10];

    {
        int yo = max(0, t - 3), yi = min(img_h - 1, t + 3);
        for (int i = 0; i < CS; ++i) {
            int x = x0 + (x1 - x0) * i / (CS - 1);
            ob[i] = px[(size_t)yo * (size_t)stride + x];
            ib[i] = px[(size_t)yi * (size_t)stride + x];
            eb[i] = px[(size_t)t * (size_t)stride + x];
        }
        st[0].active = true;
        st[0].out_avg = vis_avg_rgb(ob, CS, &st[0].out_var);
        st[0].in_avg = vis_avg_rgb(ib, CS, &st[0].in_var);
        st[0].edge_avg = vis_avg_rgb(eb, CS, &st[0].edge_var);
        st[0].luma_step = vis_luma(st[0].in_avg) - vis_luma(st[0].out_avg);
    }
    {
        int yo = min(img_h - 1, b + 3), yi = max(0, b - 3);
        for (int i = 0; i < CS; ++i) {
            int x = x0 + (x1 - x0) * i / (CS - 1);
            ob[i] = px[(size_t)yo * (size_t)stride + x];
            ib[i] = px[(size_t)yi * (size_t)stride + x];
            eb[i] = px[(size_t)b * (size_t)stride + x];
        }
        st[1].active = true;
        st[1].out_avg = vis_avg_rgb(ob, CS, &st[1].out_var);
        st[1].in_avg = vis_avg_rgb(ib, CS, &st[1].in_var);
        st[1].edge_avg = vis_avg_rgb(eb, CS, &st[1].edge_var);
        st[1].luma_step = vis_luma(st[1].in_avg) - vis_luma(st[1].out_avg);
    }
    {
        int xo = max(0, l - 3), xi = min(img_w - 1, l + 3);
        for (int i = 0; i < CS; ++i) {
            int y = y0 + (y1 - y0) * i / (CS - 1);
            ob[i] = px[(size_t)y * (size_t)stride + xo];
            ib[i] = px[(size_t)y * (size_t)stride + xi];
            eb[i] = px[(size_t)y * (size_t)stride + l];
        }
        st[2].active = true;
        st[2].out_avg = vis_avg_rgb(ob, CS, &st[2].out_var);
        st[2].in_avg = vis_avg_rgb(ib, CS, &st[2].in_var);
        st[2].edge_avg = vis_avg_rgb(eb, CS, &st[2].edge_var);
        st[2].luma_step = vis_luma(st[2].in_avg) - vis_luma(st[2].out_avg);
    }
    {
        int xo = min(img_w - 1, r + 3), xi = max(0, r - 3);
        for (int i = 0; i < CS; ++i) {
            int y = y0 + (y1 - y0) * i / (CS - 1);
            ob[i] = px[(size_t)y * (size_t)stride + xo];
            ib[i] = px[(size_t)y * (size_t)stride + xi];
            eb[i] = px[(size_t)y * (size_t)stride + r];
        }
        st[3].active = true;
        st[3].out_avg = vis_avg_rgb(ob, CS, &st[3].out_var);
        st[3].in_avg = vis_avg_rgb(ib, CS, &st[3].in_var);
        st[3].edge_avg = vis_avg_rgb(eb, CS, &st[3].edge_var);
        st[3].luma_step = vis_luma(st[3].in_avg) - vis_luma(st[3].out_avg);
    }

    bool uniform_outer = true;
    bool uniform_border = true;
    bool uniform_inner = true;
    bool pos_pol = true, neg_pol = true;
    int max_out_var = 0, max_in_var = 0;
    for (int a = 0; a < 4; ++a) {
        if (st[a].out_var > max_out_var) max_out_var = st[a].out_var;
        if (st[a].in_var > max_in_var) max_in_var = st[a].in_var;
        if (st[a].out_var > 34) uniform_outer = false;
        if (st[a].edge_var > 38) uniform_border = false;
        if (st[a].in_var > 30) uniform_inner = false;
        if (st[a].luma_step < 10) pos_pol = false;
        if (st[a].luma_step > -10) neg_pol = false;
        for (int c = a + 1; c < 4; ++c) {
            if (vis_rgb_diff(st[a].out_avg, st[c].out_avg) > 44) uniform_outer = false;
            if (vis_rgb_diff(st[a].edge_avg, st[c].edge_avg) > 46) uniform_border = false;
            if (vis_rgb_diff(st[a].in_avg, st[c].in_avg) > 38) uniform_inner = false;
        }
    }
    if (uniform_border && max_out_var > 48 && max_in_var > 38) uniform_border = false;

    /* Require coherent outer canvas (cards/portraits/buttons on uniform bg), OR coherent
     * drawn border stroke all around, OR uniform-fill container with consistent contrast polarity. */
    if (!(uniform_outer || uniform_border || (uniform_inner && (pos_pol || neg_pol))))
        return false;

    /* If top & bottom borders continue straight past l or r (a T-junction inside a wider card),
     * that vertical edge MUST physically meet both top and bottom borders (within 4px) rather
     * than floating inside the card like an icon/portrait. Same symmetrically for horizontal edges. */
    if (l > min_x + 14 &&
        vis_h_ui_edge(px, stride, img_w, img_h, l - 10, t, CONT_T) &&
        vis_h_ui_edge(px, stride, img_w, img_h, l - 10, b, CONT_T)) {
        bool touch_t = vis_v_ui_edge(px, stride, img_w, img_h, l, t + 3, CONT_T) ||
                       vis_v_ui_edge(px, stride, img_w, img_h, l, t + 4, CONT_T);
        bool touch_b = vis_v_ui_edge(px, stride, img_w, img_h, l, b - 3, CONT_T) ||
                       vis_v_ui_edge(px, stride, img_w, img_h, l, b - 4, CONT_T);
        if (!touch_t || !touch_b) return false;
    }
    if (r + 14 < max_x &&
        vis_h_ui_edge(px, stride, img_w, img_h, r + 10, t, CONT_T) &&
        vis_h_ui_edge(px, stride, img_w, img_h, r + 10, b, CONT_T)) {
        bool touch_t = vis_v_ui_edge(px, stride, img_w, img_h, r, t + 3, CONT_T) ||
                       vis_v_ui_edge(px, stride, img_w, img_h, r, t + 4, CONT_T);
        bool touch_b = vis_v_ui_edge(px, stride, img_w, img_h, r, b - 3, CONT_T) ||
                       vis_v_ui_edge(px, stride, img_w, img_h, r, b - 4, CONT_T);
        if (!touch_t || !touch_b) return false;
    }
    if (t > min_y + 14 &&
        vis_v_ui_edge(px, stride, img_w, img_h, l, t - 10, CONT_T) &&
        vis_v_ui_edge(px, stride, img_w, img_h, r, t - 10, CONT_T)) {
        bool touch_l = vis_h_ui_edge(px, stride, img_w, img_h, l + 3, t, CONT_T) ||
                       vis_h_ui_edge(px, stride, img_w, img_h, l + 4, t, CONT_T);
        bool touch_r = vis_h_ui_edge(px, stride, img_w, img_h, r - 3, t, CONT_T) ||
                       vis_h_ui_edge(px, stride, img_w, img_h, r - 4, t, CONT_T);
        if (!touch_l || !touch_r) return false;
    }
    if (b + 14 < max_y &&
        vis_v_ui_edge(px, stride, img_w, img_h, l, b + 10, CONT_T) &&
        vis_v_ui_edge(px, stride, img_w, img_h, r, b + 10, CONT_T)) {
        bool touch_l = vis_h_ui_edge(px, stride, img_w, img_h, l + 3, b, CONT_T) ||
                       vis_h_ui_edge(px, stride, img_w, img_h, l + 4, b, CONT_T);
        bool touch_r = vis_h_ui_edge(px, stride, img_w, img_h, r - 3, b, CONT_T) ||
                       vis_h_ui_edge(px, stride, img_w, img_h, r - 4, b, CONT_T);
        if (!touch_l || !touch_r) return false;
    }
    return true;
}

/* Detect high-confidence 4-sided bordered cards, rounded containers, buttons, and
 * portrait frames directly from frozen desktop pixels (< 1.5 ms). */
static void visual_snap_detect(const win_context_t *win, int32_t target_idx,
                               const win_display_slot_t *slot, RECT clip_screen, POINT pt_screen,
                               snap_chain_t *chain) {
    if (!slot || !slot->screen_pixels || slot->pixel_width < 48 || slot->pixel_height < 48) return;
    int ox = slot->monitor_rect.left, oy = slot->monitor_rect.top;
    int cx = pt_screen.x - ox, cy = pt_screen.y - oy;
    int img_w = slot->pixel_width, img_h = slot->pixel_height;
    int stride = slot->screen_stride;
    const uint32_t *px = slot->screen_pixels;

    int min_x = max(1, max(clip_screen.left - ox, cx - 1200));
    int max_x = min(img_w - 2, min(clip_screen.right - ox - 1, cx + 1200));
    int min_y = max(1, max(clip_screen.top - oy, cy - 900));
    int max_y = min(img_h - 2, min(clip_screen.bottom - oy - 1, cy + 900));
    if (cx <= min_x + 4 || cx >= max_x - 4 || cy <= min_y + 4 || cy >= max_y - 4) return;

    const int EDGE_T = 24;
    const int CONT_T = 20;
    vis_seg_t tops[48], bots[48], lefts[48], rights[48];
    int ntop = 0, nbot = 0, nleft = 0, nright = 0;

    for (int dir = -1; dir <= 1; dir += 2) {
        vis_seg_t *dst = dir < 0 ? tops : bots;
        int *cnt = dir < 0 ? &ntop : &nbot;
        int y = cy + dir * 4;
        int end = dir < 0 ? min_y : max_y;
        while ((dir < 0 ? y >= end : y <= end) && *cnt < 48) {
            int probe_x = -1;
            int offsets[3] = { 0, -5, 5 };
            for (int k = 0; k < 3; ++k) {
                int x = cx + offsets[k];
                if (x >= min_x && x <= max_x && vis_h_ui_edge(px, stride, img_w, img_h, x, y, EDGE_T)) {
                    probe_x = x;
                    break;
                }
            }
            if (probe_x >= 0) {
                int lx, rx;
                int span = vis_trace_h(px, stride, img_w, img_h, probe_x, y, min_x, max_x, CONT_T, &lx, &rx);
                if (span >= 36 && lx <= cx + 6 && rx >= cx - 6) {
                    if (*cnt > 0 && abs(dst[*cnt - 1].pos - y) <= 3 &&
                        abs(dst[*cnt - 1].a - lx) <= 8 && abs(dst[*cnt - 1].b - rx) <= 8) {
                        if (span > dst[*cnt - 1].b - dst[*cnt - 1].a + 1)
                            dst[*cnt - 1] = (vis_seg_t){y, lx, rx};
                    } else {
                        dst[(*cnt)++] = (vis_seg_t){y, lx, rx};
                    }
                    y += dir * 2;
                    continue;
                }
            }
            y += dir;
        }
    }

    for (int dir = -1; dir <= 1; dir += 2) {
        vis_seg_t *dst = dir < 0 ? lefts : rights;
        int *cnt = dir < 0 ? &nleft : &nright;
        int x = cx + dir * 4;
        int end = dir < 0 ? min_x : max_x;
        while ((dir < 0 ? x >= end : x <= end) && *cnt < 48) {
            int probe_y = -1;
            int offsets[3] = { 0, -5, 5 };
            for (int k = 0; k < 3; ++k) {
                int y = cy + offsets[k];
                if (y >= min_y && y <= max_y && vis_v_ui_edge(px, stride, img_w, img_h, x, y, EDGE_T)) {
                    probe_y = y;
                    break;
                }
            }
            if (probe_y >= 0) {
                int ty, by;
                int span = vis_trace_v(px, stride, img_w, img_h, x, probe_y, min_y, max_y, CONT_T, &ty, &by);
                if (span >= 24 && ty <= cy + 6 && by >= cy - 6) {
                    if (*cnt > 0 && abs(dst[*cnt - 1].pos - x) <= 3 &&
                        abs(dst[*cnt - 1].a - ty) <= 8 && abs(dst[*cnt - 1].b - by) <= 8) {
                        if (span > dst[*cnt - 1].b - dst[*cnt - 1].a + 1)
                            dst[*cnt - 1] = (vis_seg_t){x, ty, by};
                    } else {
                        dst[(*cnt)++] = (vis_seg_t){x, ty, by};
                    }
                    x += dir * 2;
                    continue;
                }
            }
            x += dir;
        }
    }

    if ((ntop == 0 || nbot == 0) && (nleft == 0 || nright == 0)) return;

    int64_t clip_area = (int64_t)(clip_screen.right - clip_screen.left) *
                        (int64_t)(clip_screen.bottom - clip_screen.top);
    snap_chain_t cand = {0};

    /* Pass A: Pair matching real horizontal top/bottom borders and snap corners to real vertical borders. */
    for (int ti = 0; ti < ntop && cand.count < 16; ++ti) {
        for (int bi = 0; bi < nbot && cand.count < 16; ++bi) {
            int t = tops[ti].pos, b = bots[bi].pos;
            int bh = b - t;
            if (bh < 24) continue;
            int ctol = min(24, max(8, bh / 4));
            if (abs(tops[ti].a - bots[bi].a) > ctol || abs(tops[ti].b - bots[bi].b) > ctol) continue;
            int l = min(tops[ti].a, bots[bi].a);
            int r = max(tops[ti].b, bots[bi].b);
            bool found_l = false, found_r = false;
            for (int li = 0; li < nleft; ++li) {
                if (lefts[li].pos <= l + 6 && lefts[li].pos >= l - ctol &&
                    lefts[li].a <= t + ctol && lefts[li].b >= b - ctol) {
                    l = lefts[li].pos;
                    found_l = true;
                    break;
                }
            }
            if (!found_l && l > min_x + 2) {
                int mid_y = (t + b) / 2;
                int lo = max(min_x, l - ctol), hi = min(max_x, l + 6);
                for (int x = hi; x >= lo; --x) {
                    if (vis_v_ui_edge(px, stride, img_w, img_h, x, mid_y, CONT_T)) {
                        int ty, by;
                        if (vis_trace_v(px, stride, img_w, img_h, x, mid_y, min_y, max_y, CONT_T, &ty, &by) >= bh / 2 &&
                            ty <= t + ctol && by >= b - ctol) {
                            l = x;
                            break;
                        }
                    }
                }
            }
            for (int ri = 0; ri < nright; ++ri) {
                if (rights[ri].pos >= r - 6 && rights[ri].pos <= r + ctol &&
                    rights[ri].a <= t + ctol && rights[ri].b >= b - ctol) {
                    r = rights[ri].pos;
                    found_r = true;
                    break;
                }
            }
            if (!found_r && r < max_x - 2) {
                int mid_y = (t + b) / 2;
                int lo = max(min_x, r - 6), hi = min(max_x, r + ctol);
                for (int x = lo; x <= hi; ++x) {
                    if (vis_v_ui_edge(px, stride, img_w, img_h, x, mid_y, CONT_T)) {
                        int ty, by;
                        if (vis_trace_v(px, stride, img_w, img_h, x, mid_y, min_y, max_y, CONT_T, &ty, &by) >= bh / 2 &&
                            ty <= t + ctol && by >= b - ctol) {
                            r = x;
                            break;
                        }
                    }
                }
            }
            int64_t area = (int64_t)(r - l) * (int64_t)(b - t);
            if (clip_area > 0 && area * 100 >= clip_area * 92) continue;
            if (vis_verify_box(px, stride, img_w, img_h, min_x, max_x, min_y, max_y, l, t, r, b, cx, cy)) {
                RECT sr = {ox + l, oy + t, ox + r + 1, oy + b + 1};
                RECT clipped;
                if (IntersectRect(&clipped, &sr, &clip_screen) &&
                    !is_occluded_by_foreground(win, target_idx, clipped, 0))
                    add_snap(&cand, clipped);
            }
        }
    }

    /* Pass B: Pair matching real vertical left/right borders and snap corners to real horizontal borders. */
    for (int li = 0; li < nleft && cand.count < 20; ++li) {
        for (int ri = 0; ri < nright && cand.count < 20; ++ri) {
            int l = lefts[li].pos, r = rights[ri].pos;
            int bw = r - l;
            if (bw < 40) continue;
            int ctol = min(24, max(8, bw / 4));
            if (abs(lefts[li].a - rights[ri].a) > ctol || abs(lefts[li].b - rights[ri].b) > ctol) continue;
            int t = min(lefts[li].a, rights[ri].a);
            int b = max(lefts[li].b, rights[ri].b);
            for (int ti = 0; ti < ntop; ++ti) {
                if (tops[ti].pos <= t + 6 && tops[ti].pos >= t - ctol &&
                    tops[ti].a <= l + ctol && tops[ti].b >= r - ctol) {
                    t = tops[ti].pos;
                    break;
                }
            }
            for (int bi = 0; bi < nbot; ++bi) {
                if (bots[bi].pos >= b - 6 && bots[bi].pos <= b + ctol &&
                    bots[bi].a <= l + ctol && bots[bi].b >= r - ctol) {
                    b = bots[bi].pos;
                    break;
                }
            }
            int64_t area = (int64_t)(r - l) * (int64_t)(b - t);
            if (clip_area > 0 && area * 100 >= clip_area * 92) continue;
            if (vis_verify_box(px, stride, img_w, img_h, min_x, max_x, min_y, max_y, l, t, r, b, cx, cy)) {
                RECT sr = {ox + l, oy + t, ox + r + 1, oy + b + 1};
                RECT clipped;
                if (IntersectRect(&clipped, &sr, &clip_screen) &&
                    !is_occluded_by_foreground(win, target_idx, clipped, 0))
                    add_snap(&cand, clipped);
            }
        }
    }

    /* Emit only a clean, well-nested visual hierarchy (at most 3 distinct levels). */
    int kept = 0;
    snip_rect_t prev_kept = {0};
    for (int i = 0; i < cand.count && kept < 3; ++i) {
        snip_rect_t cur = cand.rects[i];
        if (kept > 0) {
            if (cur.left > prev_kept.left + 2 || cur.top > prev_kept.top + 2 ||
                cur.right < prev_kept.right - 2 || cur.bottom < prev_kept.bottom - 2)
                continue;
            if (snap_area(cur) * 100 < snap_area(prev_kept) * 125) continue;
        }
        RECT sr = {ox + cur.left, oy + cur.top, ox + cur.right, oy + cur.bottom};
        add_snap(chain, sr);
        prev_kept = cur;
        kept++;
    }
}

static bool rects_nest_cleanly(snip_rect_t a, snip_rect_t b) {
    bool a_in_b = (a.left >= b.left - 3 && a.top >= b.top - 3 && a.right <= b.right + 3 && a.bottom <= b.bottom + 3);
    bool b_in_a = (b.left >= a.left - 3 && b.top >= a.top - 3 && b.right <= a.right + 3 && b.bottom <= a.bottom + 3);
    return a_in_b || b_in_a;
}

static void show_snap(void) {
    snap_chain_t chain = pending.native;
    snap_chain_t uia = {0};
    RECT tb = {0};
    int64_t target_area = 0;
    if (pending.target_index >= 0 && IntersectRect(&tb, &pending.target_bounds, &pending.monitor)) {
        target_area = (int64_t)(tb.right - tb.left) * (int64_t)(tb.bottom - tb.top);
    }
    for (int i = 0; i < pending.cached.count; ++i) {
        RECT r;
        if (PtInRect(&pending.cached.rects[i], pending.request.point) &&
            IntersectRect(&r, &pending.cached.rects[i], &pending.monitor)) {
            int64_t ra = (int64_t)(r.right - r.left) * (int64_t)(r.bottom - r.top);
            bool is_sub = (target_area <= 0 || ra * 100 < target_area * 92);
            if (is_sub && is_occluded_by_foreground(pending.win, pending.target_index, r, 5))
                continue;
            add_snap(&uia, r);
            add_snap(&chain, r);
        }
    }
    /* Strictly UIA-first: when UIA already resolves a specific semantic control/panel
     * (< 65% of the target window), trust UIA without letting raw pixel boxes undercut it.
     * Fall back to high-confidence 4-sided visual shapes only when UIA yields nothing or
     * only a large viewport/document container. */
    bool uia_specific = (uia.count > 0 && target_area > 0 &&
                         snap_area(uia.rects[0]) * 100 < target_area * 65);
    if (!uia_specific) {
        int ox = pending.monitor.left, oy = pending.monitor.top;
        for (int i = 0; i < pending.visual.count; ++i) {
            snip_rect_t vr = pending.visual.rects[i];
            if (uia.count > 0 && !rects_nest_cleanly(vr, uia.rects[0])) continue;
            RECT sr = {ox + vr.left, oy + vr.top, ox + vr.right, oy + vr.bottom};
            if (is_occluded_by_foreground(pending.win, pending.target_index, sr, 0)) continue;
            add_snap(&chain, sr);
        }
    }
    pending.callback(pending.display, chain.rects, chain.count, pending.user);
}

typedef struct {
    IUIAutomationCondition *all;
    IUIAutomationCacheRequest *cache;
    IUIAutomationElement *branches[SNAP_NODES];
    ULONGLONG deadline;
    int visited, count;
} snap_search_t;

static bool search_more(const snap_search_t *s) {
    return s->visited < SNAP_NODES && GetTickCount64() < s->deadline &&
           InterlockedCompareExchange(&snap_generation, 0, 0) == running.request.generation;
}

/* UIA has structural nodes with no bounds and multiple overlapping branches.
 * Get each level in one call, then follow every possible branch under the point.
 * Only count branches we actually descend into so large DOM sibling lists don't
 * starve deep cards/buttons/images inside web pages. */
static void search_children(snap_search_t *s, IUIAutomationElement *parent, int depth) {
    if (depth >= 40 || !search_more(s)) return;
    IUIAutomationElementArray *list = NULL;
    if (FAILED(IUIAutomationElement_FindAllBuildCache(parent, TreeScope_Children, s->all, s->cache, &list)) ||
        !list) return;
    int n = 0;
    IUIAutomationElementArray_get_Length(list, &n);
    int limit = min(n, 2048);
    int first = s->count;
    for (int i = 0; i < limit && search_more(s); ++i) {
        IUIAutomationElement *el = NULL;
        if (FAILED(IUIAutomationElementArray_GetElement(list, i, &el)) || !el) continue;
        RECT bounds = {0}, r;
        BOOL off = FALSE, control = FALSE;
        CONTROLTYPEID type = 0;
        IUIAutomationElement_get_CachedIsOffscreen(el, &off);
        IUIAutomationElement_get_CachedBoundingRectangle(el, &bounds);
        bool hit = !off && (IsRectEmpty(&bounds) || PtInRect(&bounds, running.request.point));
        if (!off && IntersectRect(&r, &running.request.bounds, &bounds) &&
            r.right - r.left >= 32 && r.bottom - r.top >= 24 &&
            running.found.count < SNAP_NODES) {
            IUIAutomationElement_get_CachedIsControlElement(el, &control);
            IUIAutomationElement_get_CachedControlType(el, &type);
            int rw = r.right - r.left, rh = r.bottom - r.top;
            bool skip_type = (type == UIA_ToolTipControlTypeId ||
                              type == UIA_SeparatorControlTypeId ||
                              type == UIA_TextControlTypeId ||
                              type == UIA_HyperlinkControlTypeId ||
                              type == UIA_ThumbControlTypeId);
            bool web_container = (type == UIA_ImageControlTypeId && rw >= 48 && rh >= 48) ||
                                 ((rw >= 96 && rh >= 56) &&
                                  (type == UIA_GroupControlTypeId || type == UIA_PaneControlTypeId ||
                                   type == UIA_DocumentControlTypeId || type == UIA_ListItemControlTypeId ||
                                   type == UIA_TableControlTypeId));
            if (!skip_type && (control || web_container))
                running.found.rects[running.found.count++] = r;
        }
        if (hit && s->count < SNAP_NODES) {
            s->visited++;
            s->branches[s->count++] = el;
        } else {
            IUIAutomationElement_Release(el);
        }
    }
    IUIAutomationElementArray_Release(list);
    for (int i = first; i < s->count; ++i) {
        search_children(s, s->branches[i], depth + 1);
        IUIAutomationElement_Release(s->branches[i]);
    }
    s->count = first;
}

static bool target_unchanged(const snap_request_t *q) {
    DWORD pid = 0;
    RECT r;
    return GetWindowThreadProcessId(q->target, &pid) && pid == q->pid &&
           window_bounds(q->target, &r) && EqualRect(&r, &q->bounds);
}

/* The overlay wins a desktop hit test. Start at the captured top-level window,
 * including providers which expose controls outside the native child HWND. */
static void snap_elements(void) {
    static const GUID cls = {0xe22ad333, 0xb25f, 0x460c, {0x83,0xd0,0x05,0x81,0x10,0x73,0x95,0xc9}};
    static const GUID iid = {0x34723aff, 0x0c9d, 0x49d0, {0x98,0x96,0x7a,0xb5,0x2d,0xf8,0xcd,0x8a}};
    static const PROPERTYID properties[] = {UIA_BoundingRectanglePropertyId, UIA_IsOffscreenPropertyId,
                                            UIA_IsControlElementPropertyId, UIA_ControlTypePropertyId};
    IUIAutomation2 *uia = NULL;
    IUIAutomationElement *root = NULL;
    snap_search_t s = {0};
    if (!target_unchanged(&running.request) ||
        FAILED(CoCreateInstance(&cls, NULL, CLSCTX_INPROC_SERVER, &iid, (void **)&uia))) return;
    if (FAILED(IUIAutomation2_put_ConnectionTimeout(uia, 200)) ||
        FAILED(IUIAutomation2_put_TransactionTimeout(uia, 200)) ||
        FAILED(IUIAutomation2_CreateTrueCondition(uia, &s.all)) ||
        FAILED(IUIAutomation2_CreateCacheRequest(uia, &s.cache))) goto done;
    for (size_t i = 0; i < ARRAYSIZE(properties); ++i)
        if (FAILED(IUIAutomationCacheRequest_AddProperty(s.cache, properties[i]))) goto done;
    s.deadline = GetTickCount64() + 220;
    if (SUCCEEDED(IUIAutomation2_ElementFromHandle(uia, running.request.target, &root)) && root)
        search_children(&s, root, 0);
    running.expired = GetTickCount64() >= s.deadline;
done:
    if (root) IUIAutomationElement_Release(root);
    if (s.cache) IUIAutomationCacheRequest_Release(s.cache);
    if (s.all) IUIAutomationCondition_Release(s.all);
    IUIAutomation2_Release(uia);
}

static void CALLBACK query_elements(PTP_CALLBACK_INSTANCE instance, void *ctx) {
    (void)instance;
    (void)ctx;
    running.found.count = 0;
    running.expired = false;
    if (SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED))) {
        snap_elements();
        CoUninitialize();
    }
    if (!target_unchanged(&running.request)) running.found.count = 0;
    InterlockedExchange(&snap_phase, 2);
}

static void CALLBACK snap_timer(HWND hwnd, UINT msg, UINT_PTR id, DWORD time) {
    (void)msg;
    (void)time;
    if (!pending.armed) return;
    LONG phase = InterlockedCompareExchange(&snap_phase, 0, 2);
    if (phase == 1) return;
    bool changed = false;
    if (phase == 2 && pending.request.generation == running.request.generation) {
        size_t bytes = (size_t)running.found.count * sizeof(RECT);
        if (pending.cached.count != running.found.count || memcmp(pending.cached.rects, running.found.rects, bytes)) {
            pending.cached.count = running.found.count;
            memcpy(pending.cached.rects, running.found.rects, bytes);
            changed = true;
        }
        if (pending.request.point.x == running.request.point.x && pending.request.point.y == running.request.point.y) {
            /* A cold provider can spend its whole budget creating the tree.
             * Retry once at rest, never poll an unresponsive window forever. */
            if (running.expired && !pending.retried) pending.retried = true;
            else {
                KillTimer(hwnd, id);
                pending.armed = false;
            }
        }
    }
    if (pending.armed) {
        /* Wait briefly while the pointer is actively sweeping so UIA doesn't flash stale mid-sweep boxes. */
        if (GetTickCount64() - pending.last_move_ms < 35) return;
        running.request = pending.request;
        InterlockedExchange(&snap_phase, 1);
        if (!TrySubmitThreadpoolCallback(query_elements, NULL, NULL)) {
            InterlockedExchange(&snap_phase, 0);
            KillTimer(hwnd, id);
            pending.armed = false;
        }
    }
    if (changed) show_snap();
}

/* Clip each child to its parent's client, including mirrored windows. */
static RECT native_controls(const win_context_t *win, int32_t target_idx, HWND parent, RECT clip) {
    RECT innermost = clip;
    for (int depth = 0; depth < 16; depth++) {
        RECT client, bounds;
        if (!GetClientRect(parent, &client)) break;
        SetLastError(0);
        if (!MapWindowPoints(parent, NULL, (POINT *)&client, 2) && GetLastError()) break;
        if (!IntersectRect(&clip, &clip, &client) || !PtInRect(&clip, pending.request.point)) break;
        if (!depth && !is_occluded_by_foreground(win, target_idx, clip, 5)) {
            add_snap(&pending.native, clip);
            innermost = clip;
        }
        POINT local = pending.request.point;
        SetLastError(0);
        if (!MapWindowPoints(NULL, parent, &local, 1) && GetLastError()) break;
        HWND child = ChildWindowFromPointEx(parent, local, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
        if (!child || child == parent || !GetWindowRect(child, &bounds) ||
            !IntersectRect(&clip, &clip, &bounds) || !PtInRect(&clip, pending.request.point)) break;
        if (!is_occluded_by_foreground(win, target_idx, clip, 5)) {
            add_snap(&pending.native, clip);
            innermost = clip;
        }
        parent = child;
    }
    return innermost;
}

void win_snap_query_async(void *ctx,
                          int32_t display_index,
                          snip_point_t point,
                          snip_snap_callback_t callback,
                          void *user_data) {
    win_context_t *win = ctx;
    if (!win || !callback || display_index < 0 || display_index >= win->display_count) return;
    if (win->snap_count < 0) {
        win->snap_count = 0;
        EnumWindows(snap_enum_proc, (LPARAM)win);
    }
    RECT m = win->slots[display_index].monitor_rect;
    POINT pt = {m.left + point.x, m.top + point.y};
    snap_request_t *q = &pending.request;
    bool moved = q->point.x != pt.x || q->point.y != pt.y;
    q->point = pt;
    pending.win = win;
    pending.monitor = m;
    pending.display = display_index;
    pending.callback = callback;
    pending.user = user_data;
    pending.native.count = 0;
    pending.target_index = -1;
    memset(&pending.target_bounds, 0, sizeof(pending.target_bounds));
    add_snap(&pending.native, m);
    HWND target = NULL;
    RECT target_bounds = {0};
    RECT vis_clip = {0};
    bool want_visual = false;
    int32_t hit_index = -1;
    for (int i = 0; i < win->snap_count; i++) {
        RECT r;
        if (!PtInRect(&win->snap_windows[i], pt) || !IntersectRect(&r, &m, &win->snap_windows[i])) continue;
        add_snap(&pending.native, r);
        hit_index = i;
        target_bounds = win->snap_windows[i];
        if (win->snap_mode == 1) break;
        HWND hwnd = win->snap_handles[i];
        vis_clip = native_controls(win, i, hwnd, r);
        want_visual = true;
        if (win->snap_mode == 2 && win->daemon_hwnd && GetWindowThreadProcessId(hwnd, &q->pid) &&
            q->pid != GetCurrentProcessId()) {
            target = hwnd;
            q->bounds = win->snap_windows[i];
        }
        break;
    }
    pending.target_index = hit_index;
    pending.target_bounds = target_bounds;
    /* Invalidate UIA cache only on a different window. Restarting the timer for every
     * pixel of motion would prevent any result until the mouse stopped. */
    if (q->target != target) {
        cancel_snap(win);
        q->target = target;
        q->bounds = target_bounds;
        moved = true;
    }
    if (want_visual) {
        /* Reuse recent visual snap across <=3px hand tremor to avoid boundary flicker. */
        bool reuse_vis = pending.vis_valid && pending.vis_display == display_index &&
                         abs(pt.x - pending.vis_point.x) <= 3 && abs(pt.y - pending.vis_point.y) <= 3;
        if (reuse_vis && pending.visual.count > 0) {
            snip_rect_t top_v = pending.visual.rects[0];
            int lx = pt.x - m.left, ly = pt.y - m.top;
            if (lx < top_v.left || lx >= top_v.right || ly < top_v.top || ly >= top_v.bottom)
                reuse_vis = false;
        }
        if (!reuse_vis) {
            pending.visual.count = 0;
            visual_snap_detect(win, hit_index, &win->slots[display_index], vis_clip, pt, &pending.visual);
            pending.vis_point = pt;
            pending.vis_display = display_index;
            pending.vis_valid = true;
        }
    } else {
        pending.visual.count = 0;
        pending.vis_valid = false;
    }
    if (moved) pending.last_move_ms = GetTickCount64();
    if (target && moved) {
        pending.retried = false;
        if (!pending.armed) pending.armed = SetTimer(win->daemon_hwnd, SNAP_TIMER, 45, snap_timer) != 0;
    }
    show_snap();
}
