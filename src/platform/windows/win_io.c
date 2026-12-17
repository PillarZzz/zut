/*
 * win_io.c
 *
 * Clipboard CF_DIB, on-demand WIC PNG/JPEG + BMP export, floating Pin windows,
 * OCR result panel, scrolling Long Screenshot UI, and 2-pane unified Win32 Prefs.
 */

#define COBJMACROS
#include "win_platform.h"
#include <assert.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wincodec.h>
#include <uxtheme.h>

void win_apply_preferences(void);
void win_refresh_appearance(void);

/* Local COM GUID copies so we avoid static uuid/windowscodecs linkage bloat. */
static const GUID kClsidWicFactory = {
    0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a }
};
static const GUID kIidWicFactory = {
    0xec5ec8a9, 0xc395, 0x4314, { 0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70 }
};
static const GUID kFmtPng = {
    0x1b7cfaf4, 0x713f, 0x473c, { 0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf }
};
static const GUID kFmtJpeg = {
    0x19e4a5aa, 0x5662, 0x4fc5, { 0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57 }
};
static const GUID kPix32Bgra = {
    0x6fddc324, 0x4e03, 0x4bfe, { 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f }
};
static const GUID kPix24Bgr = {
    0x6fddc324, 0x4e03, 0x4bfe, { 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0c }
};

/* Build the compatibility bitmap before taking ownership of the clipboard. */
static HGLOBAL clipboard_dib(const uint32_t *px, int32_t w, int32_t h, int32_t stride) {
    if (!px || w <= 0 || h <= 0 || stride < w || (UINT)w > UINT32_MAX / 4 / (UINT)h) return NULL;

    size_t row_bytes = (size_t)w * 4;
    size_t dib_size = sizeof(BITMAPINFOHEADER) + row_bytes * (size_t)h;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, dib_size);
    if (mem == NULL) return NULL;

    uint8_t *dst = (uint8_t *)GlobalLock(mem);
    if (dst == NULL) {
        GlobalFree(mem);
        return NULL;
    }

    BITMAPINFOHEADER *hdr = (BITMAPINFOHEADER *)dst;
    memset(hdr, 0, sizeof(*hdr));
    hdr->biSize = sizeof(BITMAPINFOHEADER);
    hdr->biWidth = w;
    hdr->biHeight = h;
    hdr->biPlanes = 1;
    hdr->biBitCount = 32;
    hdr->biCompression = BI_RGB;
    hdr->biSizeImage = (DWORD)(row_bytes * (size_t)h);

    /* Store bottom-up rows for maximum compatibility across Windows apps. */
    uint8_t *out_rows = dst + sizeof(BITMAPINFOHEADER);
    for (int32_t y = 0; y < h; y++) {
        memcpy(out_rows + (size_t)(h - 1 - y) * row_bytes,
               px + (size_t)y * (size_t)stride,
               row_bytes);
    }
    GlobalUnlock(mem);
    return mem;
}

/* Publish PNG first for HDR-aware apps, with CF_DIB for older paste targets. */
static bool publish_image(win_context_t *win, HGLOBAL dib, const uint8_t *png, size_t size) {
    if (!dib) return false;
    HGLOBAL native = NULL;
    UINT format = 0;
    if (png) {
        format = RegisterClipboardFormatW(L"PNG");
        native = GlobalAlloc(GMEM_MOVEABLE, size);
        void *dst = native ? GlobalLock(native) : NULL;
        if (!dst) {
            if (native) GlobalFree(native);
            GlobalFree(dib);
            return false;
        }
        memcpy(dst, png, size);
        GlobalUnlock(native);
    }
    if ((!png || format) && OpenClipboard(win ? win->daemon_hwnd : GetActiveWindow())) {
        if (EmptyClipboard()) {
            if (native && SetClipboardData(format, native)) native = NULL;
            if (SetClipboardData(CF_DIB, dib)) dib = NULL;
        }
        CloseClipboard();
    }
    if (native) GlobalFree(native);
    if (dib) GlobalFree(dib);
    return !native && !dib;
}

/* Write a top-down BGRA image onto the Windows clipboard as CF_DIB. */
bool win_clipboard_write_image(void *ctx, const uint32_t *px, int32_t w, int32_t h, int32_t stride) {
    return publish_image(ctx, clipboard_dib(px, w, h, stride), NULL, 0);
}

/* Write UTF-8 text onto the Windows clipboard as CF_UNICODETEXT. */
/* One transient window for action feedback. Never take focus or consume
 * a click, even while a capture or a recording is active. */
static HWND notice;
static POINT ocr_anchor;
static HFONT notice_font, detail_font;
static WCHAR notice_detail[512];
static RECT notice_title, notice_body;
static UINT notice_trim;

static LRESULT CALLBACK notice_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER || msg == WM_CLOSE) {
        DestroyWindow(hwnd);
        return 0;
    }
    if (msg == WM_DESTROY) {
        DeleteObject(notice_font);
        DeleteObject(detail_font);
        notice_font = detail_font = NULL;
        SecureZeroMemory(notice_detail, sizeof(notice_detail));
        notice = NULL;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT r;
        GetClientRect(hwnd, &r);
        SetDCBrushColor(dc, RGB(32,32,32));
        FillRect(dc, &r, GetStockObject(DC_BRUSH));
        SelectObject(dc, notice_font);
        SetTextColor(dc, RGB(255,255,255));
        SetBkMode(dc, TRANSPARENT);
        wchar_t text[512];
        int n = GetWindowTextW(hwnd, text, ARRAYSIZE(text));
        UINT flags = DT_CENTER | DT_NOPREFIX | DT_SINGLELINE;
        DrawTextW(dc, text, n, &notice_title, flags | DT_END_ELLIPSIS);
        if (notice_detail[0]) {
            SelectObject(dc, detail_font);
            SetTextColor(dc, RGB(176,176,176));
            DrawTextW(dc, notice_detail, -1, &notice_body, flags | notice_trim);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* Drain a previous notice only when present. A normal first frame
 * must never incur a compositor round trip. */
void win_notice_clear(void) {
    if (!notice) return;
    DestroyWindow(notice);
    DwmFlush();
}

/* Keep the anchor for the single pending OCR request. A user may
 * move the pointer to another display while the worker is running. */
static POINT capture_anchor(void) {
    snip_point_t p;
    if (snip_core_selection_center(&p)) return (POINT){p.x, p.y};
    POINT at = {0};
    GetCursorPos(&at);
    return at;
}

void win_notice_anchor(void) {
    ocr_anchor = capture_anchor();
}

static HFONT notice_face(int height, int dpi) {
    return CreateFontW(-MulDiv(height, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, 0, win_ui_face());
}

static void show_notice(POINT pt, const WCHAR *text, const WCHAR *detail, bool corner, UINT duration_ms) {
    if (notice) DestroyWindow(notice);
    if (!text || !*text) return;
    MONITORINFO mi = {.cbSize = sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi)) return;
    WNDCLASSW cls = {.lpfnWndProc = notice_proc, .hInstance = GetModuleHandleW(NULL),
                     .lpszClassName = L"zut.notice"};
    RegisterClassW(&cls);
    notice = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED,
        cls.lpszClassName, text, WS_POPUP, pt.x, pt.y, 1, 1, NULL, NULL, cls.hInstance, NULL);
    if (!notice) return;
    /* WS_EX_TRANSPARENT alone only changes paint order. Layered
     * transparency also lets clicks reach other applications. */
    if (!SetLayeredWindowAttributes(notice, 0, 235, LWA_ALPHA)) {
        DestroyWindow(notice);
        return;
    }
    if (win_record_state() > 0) SetWindowDisplayAffinity(notice, WDA_EXCLUDEFROMCAPTURE);
    int dpi = GetDpiForWindow(notice);
    int pad = MulDiv(16, dpi, 96);
    notice_font = notice_face(13, dpi);
    HDC dc = GetDC(notice);
    HGDIOBJ old = SelectObject(dc, notice_font);
    SIZE sz = {0}, body = {0};
    GetTextExtentPoint32W(dc, text, lstrlenW(text), &sz);
    if (detail && *detail) {
        lstrcpynW(notice_detail, detail, ARRAYSIZE(notice_detail));
        for (WCHAR *p = notice_detail; *p; ++p) if (*p < L' ') *p = L' ';
        detail_font = notice_face(11, dpi);
        SelectObject(dc, detail_font);
        GetTextExtentPoint32W(dc, notice_detail, lstrlenW(notice_detail), &body);
        notice_trim = corner ? DT_PATH_ELLIPSIS : DT_END_ELLIPSIS;
    }
    SelectObject(dc, old);
    ReleaseDC(notice, dc);
    RECT r = mi.rcWork;
    int limit = MulDiv(360, dpi, 96);
    int w = min(min(max(sz.cx, body.cx), limit) + 2 * pad, r.right - r.left);
    int gap = body.cy ? MulDiv(3, dpi, 96) : 0;
    int h = sz.cy + body.cy + gap + pad;
    notice_title = (RECT){pad / 2, pad / 2, w - pad / 2, h};
    notice_body = notice_title;
    notice_body.top += sz.cy + gap;
    int x = corner ? r.right - w - pad : pt.x - w / 2;
    int y = corner ? r.bottom - h - pad : pt.y - h / 2;
    SetWindowRgn(notice, CreateRoundRectRgn(0, 0, w + 1, h + 1, pad, pad), FALSE);
    SetWindowPos(notice, HWND_TOPMOST, max(r.left, min(x, r.right-w)), max(r.top, min(y, r.bottom-h)),
                 w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (duration_ms && !SetTimer(notice, 1, duration_ms, NULL)) DestroyWindow(notice);
}

void win_notice(const WCHAR *text, UINT duration_ms) {
    show_notice(ocr_anchor, text, NULL, false, duration_ms);
}

void win_notice_saved(const char *title, const WCHAR *path, const RECT *monitor) {
    POINT at = monitor ? (POINT){monitor->left, monitor->top} : capture_anchor();
    win_label_t text;
    show_notice(at, win_label(text, title), path, true, monitor ? 3000 : path ? 2000 : 4000);
}

/* Take the short preview before ownership of the movable block
 * passes to the clipboard. Do not put private text in the window title. */
static bool publish_text(HWND hwnd, HGLOBAL mem, const WCHAR *buf, const POINT *at) {
    WCHAR preview[ARRAYSIZE(notice_detail)];
    bool ready = buf != NULL;
    if (at && ready) lstrcpynW(preview, buf, ARRAYSIZE(preview));
    if (ready) GlobalUnlock(mem);
    bool ok = false;
    if (ready && OpenClipboard(hwnd)) {
        ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, mem);
        CloseClipboard();
    }
    if (!ok && mem) GlobalFree(mem);
    if (at) {
        win_label_t title;
        show_notice(*at, win_label(title, ok ? "Copied" : "Copy failed"),
                    ok ? preview : NULL, false, ok ? 1500 : 3000);
    }
    return ok;
}

bool win_clipboard_write_text(void *ctx, const char *text_utf8, size_t len) {
    win_context_t *win = (win_context_t *)ctx;
    if (text_utf8 == NULL || len == 0) return false;

    int wlen = MultiByteToWideChar(CP_UTF8, 0, text_utf8, (int)len, NULL, 0);
    if (wlen <= 0) return false;

    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (size_t)(wlen + 1) * sizeof(wchar_t));
    if (mem == NULL) return false;
    wchar_t *buf = (wchar_t *)GlobalLock(mem);
    if (buf == NULL) {
        GlobalFree(mem);
        return false;
    }
    MultiByteToWideChar(CP_UTF8, 0, text_utf8, (int)len, buf, wlen);
    buf[wlen] = L'\0';
    return publish_text(win ? win->daemon_hwnd : GetActiveWindow(), mem, buf,
                        win && win->ocr_delivering ? &ocr_anchor : NULL);
}

/* Encode BGRA pixels to PNG or JPEG via lazily loaded Windows Imaging Component. */
static bool save_via_wic(const wchar_t *wpath,
                         const GUID *container_fmt,
                         const uint32_t *px,
                         int32_t w,
                         int32_t h,
                         int32_t stride) {
    HRESULT hr_co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapEncoder *encoder = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    bool ok = false;

    if (SUCCEEDED(CoCreateInstance(&kClsidWicFactory, NULL, CLSCTX_INPROC_SERVER, &kIidWicFactory, (void **)&factory)) &&
        factory != NULL) {
        if (SUCCEEDED(IWICImagingFactory_CreateStream(factory, &stream)) &&
            SUCCEEDED(IWICStream_InitializeFromFilename(stream, wpath, GENERIC_WRITE)) &&
            SUCCEEDED(IWICImagingFactory_CreateEncoder(factory, container_fmt, NULL, &encoder)) &&
            SUCCEEDED(IWICBitmapEncoder_Initialize(encoder, (IStream *)stream, WICBitmapEncoderNoCache)) &&
            SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(encoder, &frame, NULL)) &&
            SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, NULL)) &&
            SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, (UINT)w, (UINT)h))) {
            WICPixelFormatGUID pix_fmt = kPix32Bgra;
            if (SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &pix_fmt))) {
                HRESULT write = E_FAIL;
                if (IsEqualGUID(&pix_fmt, &kPix32Bgra)) {
                    UINT step = (UINT)stride * 4;
                    write = IWICBitmapFrameEncode_WritePixels(frame, (UINT)h, step, step * (UINT)h, (BYTE *)px);
                } else if (IsEqualGUID(&pix_fmt, &kPix24Bgr)) {
                    /* JPEG negotiates 24bpp BGR. Convert one row at a time. */
                    BYTE *row = malloc((size_t)w * 3);
                    if (row) {
                        for (int y = 0; y < h; y++) {
                            snip_core_bgra_to_bgr24(row, px + (size_t)y * stride, w);
                            write = IWICBitmapFrameEncode_WritePixels(frame, 1, (UINT)w * 3, (UINT)w * 3, row);
                            if (FAILED(write)) break;
                        }
                        free(row);
                    }
                }
                ok = SUCCEEDED(write) && SUCCEEDED(IWICBitmapFrameEncode_Commit(frame)) &&
                     SUCCEEDED(IWICBitmapEncoder_Commit(encoder));
            }
        }
    }

    if (frame != NULL) IWICBitmapFrameEncode_Release(frame);
    if (encoder != NULL) IWICBitmapEncoder_Release(encoder);
    if (stream != NULL) IWICStream_Release(stream);
    if (factory != NULL) IWICImagingFactory_Release(factory);
    if (SUCCEEDED(hr_co)) CoUninitialize();
    return ok;
}

/* Write BGRA pixels directly as a 32bpp BMP image (zero external deps). */
static bool save_bmp_direct(const wchar_t *wpath, const uint32_t *px, int32_t w, int32_t h, int32_t stride) {
    HANDLE file = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;

    DWORD row_bytes = (DWORD)w * 4;
    DWORD img_bytes = row_bytes * (DWORD)h;
    BITMAPFILEHEADER fh;
    memset(&fh, 0, sizeof(fh));
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fh.bfSize = fh.bfOffBits + img_bytes;

    BITMAPINFOHEADER ih;
    memset(&ih, 0, sizeof(ih));
    ih.biSize = sizeof(BITMAPINFOHEADER);
    ih.biWidth = w;
    ih.biHeight = h;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = img_bytes;

    DWORD written = 0;
    WriteFile(file, &fh, sizeof(fh), &written, NULL);
    WriteFile(file, &ih, sizeof(ih), &written, NULL);
    for (int32_t y = h - 1; y >= 0; y--) {
        WriteFile(file, px + (size_t)y * (size_t)stride, row_bytes, &written, NULL);
    }
    CloseHandle(file);
    return true;
}

/* Build a safe timestamped base name from the app active when capture began. */
static wchar_t g_app_prefix[72];

void win_remember_app(void) {
    g_app_prefix[0] = 0;
    snip_settings_t prefs = snip_core_settings();
    if (!prefs.app_prefix) return;
    HWND foreground = GetForegroundWindow();
    if (!foreground) return;
    wchar_t name[MAX_PATH] = {0};
    const wchar_t *start = name;
    if (prefs.app_title) {
        GetWindowTextW(foreground, name, MAX_PATH);
    } else {
        DWORD pid;
        if (!GetWindowThreadProcessId(foreground, &pid)) return;
        start = win_process_name(pid, name);
        if (!start) return;
        int n = lstrlenW(name);
        if (n > 4 && lstrcmpiW(name + n - 4, L".exe") == 0) name[n - 4] = 0;
    }
    int count = 0;
    while (*start && count < 68) {
        wchar_t ch = *start++;
        if (ch < 32 || wcschr(L"<>:\"/\\|?*", ch) || (!count && ch == L'.')) continue;
        g_app_prefix[count++] = ch;
    }
    if (count && IS_HIGH_SURROGATE(g_app_prefix[count - 1])) --count;
    if (count) g_app_prefix[count++] = L'_';
    g_app_prefix[count] = 0;
}

bool win_capture_stem(wchar_t *out) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    uint16_t date[] = {t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond};
    char stem[64];
    if (!snip_core_file_stem(date, stem, sizeof(stem))) return false;
    lstrcpyW(out, g_app_prefix);
    int n = lstrlenW(out);
    return MultiByteToWideChar(CP_UTF8, 0, stem, -1, out + n, MAX_PATH - n) > 1;
}

int win_capture_folder(wchar_t *path, const char *folder) {
    int n = MultiByteToWideChar(CP_UTF8, 0, folder, -1, path, MAX_PATH - 1) - 1;
    if (n <= 0) return 0;
    if (path[n - 1] != L'\\' && path[n - 1] != L'/') path[n++] = L'\\';
    path[n] = 0;
    return n;
}

/* Reserve a fresh file with CREATE_NEW so rapid captures cannot overwrite one another. */
static bool reserve_capture_name(wchar_t *path, snip_image_format_t format, HANDLE *reserved) {
    wchar_t name[MAX_PATH];
    if (!win_capture_stem(name)) return false;
    const wchar_t *ext = format == SNIP_FORMAT_JPEG ? L"jpg" : format == SNIP_FORMAT_BMP ? L"bmp" : L"png";
    int n = win_capture_folder(path, snip_core_output_dir(false));
    if (!n || n + lstrlenW(name) + 12 >= MAX_PATH) return false;
    for (int i = 0; i < 1000; i++) {
        lstrcpyW(path + n, name);
        int end = lstrlenW(path);
        if (i) _snwprintf(path + end, MAX_PATH - end, L"_%d", i);
        lstrcatW(path, L".");
        lstrcatW(path, ext);
        HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE) {
            if (reserved) *reserved = file;
            else CloseHandle(file);
            return true;
        }
        if (GetLastError() != ERROR_FILE_EXISTS) break;
    }
    return false;
}

/* An empty path requests automatic naming. Never silently save BMP data as PNG. */
bool win_image_save_file(void *ctx,
                         const char *path_utf8,
                         snip_image_format_t format,
                         const uint32_t *px,
                         int32_t w,
                         int32_t h,
                         int32_t stride) {
    (void)ctx;
    if (!path_utf8 || !px || w <= 0 || h <= 0 || stride < w) return false;
    wchar_t wpath[MAX_PATH];
    if (!*path_utf8) {
        if (!reserve_capture_name(wpath, format, NULL)) {
            win_notice_saved("Save failed", NULL, NULL);
            return false;
        }
    } else if (!MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, wpath, MAX_PATH)) {
        return false;
    }

    bool ok = format == SNIP_FORMAT_BMP ? save_bmp_direct(wpath, px, w, h, stride) :
        save_via_wic(wpath, format == SNIP_FORMAT_JPEG ? &kFmtJpeg : &kFmtPng, px, w, h, stride);
    if (!*path_utf8) {
        if (!ok) DeleteFileW(wpath);
        win_notice_saved(ok ? "Saved" : "Save failed", wpath, NULL);
    }
    return ok;
}

static bool choose_image_path(wchar_t *path_buf, const char *default_name_utf8, bool hdr) {
    bool jpeg = !hdr && snip_core_settings().save_jpeg;
    wchar_t name[MAX_PATH];
    if (default_name_utf8 && *default_name_utf8) {
        if (!MultiByteToWideChar(CP_UTF8, 0, default_name_utf8, -1, name, MAX_PATH - 4)) return false;
    } else if (!win_capture_stem(name)) {
        lstrcpyW(name, L"zut");
    }
    /* The shell can prefer a recent folder to lpstrInitialDir. Pass the full name. */
    int n = 0;
    const char *folders[] = {snip_core_last_dir(), snip_core_output_dir(false)};
    for (int i = 0; i < 2; i++) {
        n = win_capture_folder(path_buf, folders[i]);
        if (n && n + lstrlenW(name) + 4 < MAX_PATH && GetFileAttributesW(path_buf) != INVALID_FILE_ATTRIBUTES) break;
        n = 0;
    }
    lstrcpyW(path_buf + n, name);
    lstrcatW(path_buf, jpeg ? L".jpg" : L".png");

    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFilter = hdr ? L"HDR PNG (*.png)\0*.png\0" :
        L"PNG (*.png)\0*.png\0JPEG (*.jpg)\0*.jpg;*.jpeg\0BMP (*.bmp)\0*.bmp\0";
    ofn.nFilterIndex = jpeg ? 2 : 1;
    ofn.lpstrDefExt = jpeg ? L"jpg" : L"png";
    ofn.lpstrFile = path_buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetSaveFileNameW(&ofn) != FALSE;
}

/* Only successful manual saves affect the next Save As dialog. */
static void remember_directory(wchar_t *path) {
    WCHAR *end = wcsrchr(path, L'\\');
    if (!end) return;
    if (end == path + 2 && path[1] == L':') end++;
    *end = 0;
    char dir[MAX_PATH * 3];
    if (WideCharToMultiByte(CP_UTF8, 0, path, -1, dir, sizeof(dir), NULL, NULL)) snip_core_set_last_dir(dir);
}

/* Show native Win32 save dialog supporting PNG, JPEG, and BMP export. */
bool win_image_save_dialog(void *ctx,
                           const char *default_name_utf8,
                           const uint32_t *px,
                           int32_t w,
                           int32_t h,
                           int32_t stride) {
    wchar_t path_buf[MAX_PATH];
    if (!choose_image_path(path_buf, default_name_utf8, false)) return false;

    char utf8[MAX_PATH * 3];
    if (WideCharToMultiByte(CP_UTF8, 0, path_buf, -1, utf8, sizeof(utf8), NULL, NULL) <= 0) {
        return false;
    }

    snip_image_format_t fmt = SNIP_FORMAT_PNG;
    const wchar_t *extension = wcsrchr(path_buf, L'.');
    if (extension && (!lstrcmpiW(extension, L".jpg") || !lstrcmpiW(extension, L".jpeg"))) fmt = SNIP_FORMAT_JPEG;
    else if (extension && !lstrcmpiW(extension, L".bmp")) fmt = SNIP_FORMAT_BMP;
    else if (!extension || lstrcmpiW(extension, L".png")) return false;
    if (!win_image_save_file(ctx, utf8, fmt, px, w, h, stride)) return false;
    remember_directory(path_buf);
    return true;
}

/* Write automatic captures to the reserved file. A chosen destination is
 * replaced only after a successful write in the same directory. */
static bool save_hdr_png(const wchar_t *path, HANDLE file, const uint8_t *png, size_t size) {
    wchar_t temp[MAX_PATH];
    bool replace = file == NULL;
    if (replace) {
        const wchar_t *ext = wcsrchr(path, L'.');
        const wchar_t *slash = wcsrchr(path, L'\\');
        if (!ext || lstrcmpiW(ext, L".png") || !slash || slash - path + 29 >= MAX_PATH) return false;
        size_t n = slash + 1 - path;
        memcpy(temp, path, n * sizeof(wchar_t));
        _snwprintf(temp + n, MAX_PATH - n, L"~sn%08lx%08lx.tmp", GetCurrentProcessId(), GetTickCount());
        file = CreateFileW(temp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file == INVALID_HANDLE_VALUE) return false;
    }
    DWORD written = 0;
    bool ok = size <= MAXDWORD && WriteFile(file, png, (DWORD)size, &written, NULL) && written == size;
    if (!CloseHandle(file)) ok = false;
    if (ok && replace) ok = MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING) != FALSE;
    if (!ok) DeleteFileW(replace ? temp : path);
    return ok;
}

bool win_hdr_output(void *ctx, const uint8_t *png, size_t length, int32_t mode,
                    const uint32_t *bgra, int32_t width, int32_t height) {
    static bool warned;
    win_label_t text;
    const char *message;
    if (mode == 3) {
        if (warned) return true;
        warned = true;
        message = "No HDR frame was available. This image will be exported in SDR.";
    } else if (mode == 4) {
        message = "Could not encode the HDR image.";
    } else if (!png || !length) {
        return false;
    } else if (mode == 2) {
        if (publish_image(ctx, clipboard_dib(bgra, width, height, width), png, length)) return true;
        message = "Could not copy the HDR image.";
    } else {
        wchar_t path[MAX_PATH];
        HANDLE file = NULL;
        bool ready;
        if (mode == 1) {
            ready = choose_image_path(path, "", true);
            if (!ready && !CommDlgExtendedError()) return false;
        } else if (mode == 0) {
            ready = reserve_capture_name(path, SNIP_FORMAT_PNG, &file);
        } else {
            return false;
        }
        if (ready && save_hdr_png(path, file, png, length)) {
            if (mode == 1) remember_directory(path);
            else win_notice_saved("Saved", path, NULL);
            return true;
        }
        message = "Could not save the HDR image.";
    }
    MessageBoxW(GetActiveWindow(), win_label(text, message), L"zut",
                MB_OK | MB_TOPMOST | (mode == 3 ? MB_ICONINFORMATION : MB_ICONERROR));
    return mode == 3;
}

/* A pin owns the unscaled image. Windows holds the last submitted layer.
 * Share a single scratch DIB across all pins on the UI thread. */
typedef struct {
    HBITMAP dib;
    uint32_t *pixels;
    int w, h;
} pin_bitmap_t;

enum { PIN_OCR_NONE = 0, PIN_OCR_PENDING, PIN_OCR_RUNNING, PIN_OCR_DONE };

typedef struct {
    int line;
    int ch;
} pin_text_pos_t;

typedef struct {
    win_context_t *win;
    HWND hwnd;
    pin_bitmap_t image;
    RECT bounds, view;
    float zoom, start_zoom;
    int opacity, wheel[2], corner;
    bool topmost, dragging, coarse, saving;
    POINT start, anchor;
    wchar_t badge[32];
    win_ocr_layout_t *text_layout;
    uint8_t ocr_state;
    uint32_t ocr_gen;
    bool selecting, has_sel;
    pin_text_pos_t sel_anchor, sel_active;
    DWORD last_click_tick;
    POINT last_click_pt;
    int click_streak;
    pin_bitmap_t orig_image;
    pin_bitmap_t trans_image;
    win_ocr_layout_t *orig_layout;
    win_ocr_layout_t *trans_layout;
    win_tr_plan_t *tr_plan;
    win_tr_job_t *tr_job;
    uint32_t tr_gen;
    bool tr_pending_after_ocr;
    bool tr_running;
    bool has_translation;
    bool showing_orig;
} win_pin_data_t;

static pin_bitmap_t pin_stage;
static HWND stage_owner, editing_pin;
static snip_rect_t editing_frame;
static bool g_hide_pin_borders;
enum { PIN_BADGE = 1, PIN_REFINE };
enum { PIN_COPY = 1, PIN_SAVE, PIN_EDIT, PIN_OCR, PIN_TRANSLATE, PIN_TOGGLE_TR, PIN_COPY_TR,
       PIN_RESET, PIN_TOP_ALL, PIN_TOP, PIN_CLOSE, PIN_CLOSE_ALL, PIN_PREFS, PIN_COPY_IMAGE, PIN_TRANSFORM = 20 };

static bool present_pin(win_pin_data_t *p, RECT bounds, bool coarse);
static void pin_status(win_pin_data_t *p, const wchar_t *text);
static void pin_status_ms(win_pin_data_t *p, const wchar_t *text, UINT ms);
static void pin_launch_translation(win_pin_data_t *p);
static void pin_begin_translate(win_pin_data_t *p);
static void pin_toggle_translation(win_pin_data_t *p);
static void pin_copy_all_translation(win_pin_data_t *p);
static void pin_clear_translation(win_pin_data_t *p);

typedef struct {
    win_context_t *win;
    HWND hwnd;
    uint32_t gen;
} pin_ocr_req_t;

static inline bool pin_pos_less(pin_text_pos_t a, pin_text_pos_t b) {
    return a.line < b.line || (a.line == b.line && a.ch < b.ch);
}

static inline bool pin_pos_equal(pin_text_pos_t a, pin_text_pos_t b) {
    return a.line == b.line && a.ch == b.ch;
}

static void pin_clear_sel(win_pin_data_t *p) {
    p->selecting = false;
    p->has_sel = false;
    p->sel_anchor = (pin_text_pos_t){-1, 0};
    p->sel_active = (pin_text_pos_t){-1, 0};
}

static void pin_screen_to_image(const win_pin_data_t *p, POINT pt, double *ix, double *iy) {
    int bw = max(1, p->bounds.right - p->bounds.left);
    int bh = max(1, p->bounds.bottom - p->bounds.top);
    *ix = (double)(pt.x - p->bounds.left) * (double)p->image.w / (double)bw;
    *iy = (double)(pt.y - p->bounds.top) * (double)p->image.h / (double)bh;
}

static void pin_line_bounds(const win_ocr_layout_t *l, uint32_t li, int *x0, int *y0, int *x1, int *y1) {
    const win_ocr_line_rec_t *ln = &win_ocr_layout_lines(l)[li];
    const win_ocr_char_span_t *sp = win_ocr_layout_spans(l) + ln->char_offset;
    if (ln->vertical) {
        *x0 = ln->left;
        *x1 = ln->right;
        *y0 = ln->char_count ? min(ln->top, sp[0].a) : ln->top;
        *y1 = ln->char_count ? max(ln->bottom, sp[ln->char_count - 1].b) : ln->bottom;
    } else {
        *x0 = ln->char_count ? min(ln->left, sp[0].a) : ln->left;
        *x1 = ln->char_count ? max(ln->right, sp[ln->char_count - 1].b) : ln->right;
        *y0 = ln->top;
        *y1 = ln->bottom;
    }
}

static int pin_caret_in_line(const win_ocr_layout_t *l, uint32_t li, double ix, double iy) {
    const win_ocr_line_rec_t *ln = &win_ocr_layout_lines(l)[li];
    const win_ocr_char_span_t *sp = win_ocr_layout_spans(l) + ln->char_offset;
    double coord = ln->vertical ? iy : ix;
    for (uint32_t i = 0; i < ln->char_count; ++i) {
        double mid = 0.5 * ((double)sp[i].a + (double)sp[i].b);
        if (coord < mid) return (int)i;
    }
    return (int)ln->char_count;
}

/* True when screen point pt hovers over a recognized text line on the pin. */
static bool pin_hit_text(const win_pin_data_t *p, POINT pt, pin_text_pos_t *out) {
    const win_ocr_layout_t *l = p->text_layout;
    if (!l || !l->line_count) return false;
    double ix, iy;
    pin_screen_to_image(p, pt, &ix, &iy);
    double inv_zoom = p->zoom > 0.05f ? 1.0 / (double)p->zoom : 20.0;
    double pad_x = max(2.0, min(8.0, 3.0 * inv_zoom));
    double pad_y = max(1.0, min(6.0, 2.0 * inv_zoom));
    int best = -1;
    double best_dist = 1e30;
    for (uint32_t i = 0; i < l->line_count; ++i) {
        int x0, y0, x1, y1;
        pin_line_bounds(l, i, &x0, &y0, &x1, &y1);
        if (ix >= (double)x0 - pad_x && ix <= (double)x1 + pad_x &&
            iy >= (double)y0 - pad_y && iy <= (double)y1 + pad_y) {
            double cx = 0.5 * ((double)x0 + (double)x1);
            double cy = 0.5 * ((double)y0 + (double)y1);
            double dy = iy - cy;
            double dx = (ix < x0) ? (x0 - ix) : (ix > x1 ? ix - x1 : 0.0);
            double dist = dy * dy * 4.0 + dx * dx + (ix - cx) * (ix - cx) * 1e-4;
            if (dist < best_dist) {
                best_dist = dist;
                best = (int)i;
            }
        }
    }
    if (best < 0) return false;
    if (out) {
        out->line = best;
        out->ch = pin_caret_in_line(l, (uint32_t)best, ix, iy);
    }
    return true;
}

/* Map any drag point (including inter-line whitespace or margins) to the nearest caret. */
static pin_text_pos_t pin_nearest_caret(const win_pin_data_t *p, POINT pt) {
    const win_ocr_layout_t *l = p->text_layout;
    if (!l || !l->line_count) return (pin_text_pos_t){-1, 0};
    double ix, iy;
    pin_screen_to_image(p, pt, &ix, &iy);
    int best = 0;
    double best_score = 1e30;
    for (uint32_t i = 0; i < l->line_count; ++i) {
        int x0, y0, x1, y1;
        pin_line_bounds(l, i, &x0, &y0, &x1, &y1);
        double dy = (iy < y0) ? (y0 - iy) : (iy > y1 ? iy - y1 : 0.0);
        double dx = (ix < x0) ? (x0 - ix) : (ix > x1 ? ix - x1 : 0.0);
        double mid_y = 0.5 * ((double)y0 + (double)y1);
        double score = dy * dy * 16.0 + dx * dx + (iy - mid_y) * (iy - mid_y) * 0.05;
        if (score < best_score) {
            best_score = score;
            best = (int)i;
        }
    }
    return (pin_text_pos_t){best, pin_caret_in_line(l, (uint32_t)best, ix, iy)};
}

static int pin_char_class(WCHAR c) {
    if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') return 0;
    if ((c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') ||
        c == L'_' || c == L'-' || c == L'.') return 1;
    if (c >= 0x4E00 && c <= 0x9FFF) return 2;
    return 3;
}

static void pin_select_word(win_pin_data_t *p, pin_text_pos_t pos) {
    const win_ocr_layout_t *l = p->text_layout;
    if (!l || pos.line < 0 || (uint32_t)pos.line >= l->line_count) return;
    const win_ocr_line_rec_t *ln = &win_ocr_layout_lines(l)[pos.line];
    if (!ln->char_count) return;
    const WCHAR *chars = win_ocr_layout_chars(l) + ln->char_offset;
    int idx = min(max(pos.ch, 0), (int)ln->char_count - 1);
    if (pos.ch > 0 && pos.ch == (int)ln->char_count) idx = (int)ln->char_count - 1;
    int cls = pin_char_class(chars[idx]);
    int a = idx, b = idx + 1;
    if (cls == 1 || cls == 2) {
        while (a > 0 && pin_char_class(chars[a - 1]) == cls) --a;
        while (b < (int)ln->char_count && pin_char_class(chars[b]) == cls) ++b;
    }
    p->sel_anchor = (pin_text_pos_t){pos.line, a};
    p->sel_active = (pin_text_pos_t){pos.line, b};
    p->has_sel = b > a;
}

static void pin_select_line(win_pin_data_t *p, int line) {
    const win_ocr_layout_t *l = p->text_layout;
    if (!l || line < 0 || (uint32_t)line >= l->line_count) return;
    const win_ocr_line_rec_t *ln = &win_ocr_layout_lines(l)[line];
    p->sel_anchor = (pin_text_pos_t){line, 0};
    p->sel_active = (pin_text_pos_t){line, (int)ln->char_count};
    p->has_sel = ln->char_count > 0;
}

static void pin_select_all_text(win_pin_data_t *p) {
    const win_ocr_layout_t *l = p->text_layout;
    if (!l || !l->line_count) return;
    uint32_t last = l->line_count - 1;
    p->sel_anchor = (pin_text_pos_t){0, 0};
    p->sel_active = (pin_text_pos_t){(int)last, (int)win_ocr_layout_lines(l)[last].char_count};
    p->has_sel = l->char_count > 0;
}

static bool pin_copy_selected_text(win_pin_data_t *p) {
    const win_ocr_layout_t *l = p->text_layout;
    if (!p->has_sel || !l || !l->line_count) return false;
    pin_text_pos_t s = p->sel_anchor, e = p->sel_active;
    if (pin_pos_less(e, s)) { pin_text_pos_t t = s; s = e; e = t; }
    if (s.line < 0 || e.line < 0 || (uint32_t)e.line >= l->line_count || pin_pos_equal(s, e)) return false;

    const win_ocr_line_rec_t *lines = win_ocr_layout_lines(l);
    const WCHAR *chars = win_ocr_layout_chars(l);
    size_t cap = 2;
    for (int li = s.line; li <= e.line; ++li) cap += lines[li].char_count + 2;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, cap * sizeof(WCHAR));
    if (!mem) return false;
    WCHAR *buf = GlobalLock(mem);
    if (!buf) { GlobalFree(mem); return false; }

    size_t n = 0;
    int prev_li = -1;
    for (int li = s.line; li <= e.line; ++li) {
        const win_ocr_line_rec_t *ln = &lines[li];
        int c0 = li == s.line ? max(0, min(s.ch, (int)ln->char_count)) : 0;
        int c1 = li == e.line ? max(0, min(e.ch, (int)ln->char_count)) : (int)ln->char_count;
        if (c1 <= c0) continue;
        if (prev_li >= 0) {
            const win_ocr_line_rec_t *prev = &lines[prev_li];
            if (ln->row == prev->row) {
                int gap = ln->left - prev->right;
                int h = max(1, prev->bottom - prev->top);
                buf[n++] = gap > h * 3 / 2 ? L'\t' : L' ';
            } else {
                buf[n++] = L'\r';
                buf[n++] = L'\n';
            }
        }
        memcpy(buf + n, chars + ln->char_offset + c0, (size_t)(c1 - c0) * sizeof(WCHAR));
        n += (size_t)(c1 - c0);
        prev_li = li;
    }
    buf[n] = 0;
    if (!n) {
        GlobalUnlock(mem);
        GlobalFree(mem);
        return false;
    }
    bool ok = publish_text(p->hwnd, mem, buf, NULL);
    win_label_t text;
    pin_status(p, win_label(text, ok ? "Copied" : "Copy failed"));
    return ok;
}

static void pin_blend_selection(const win_pin_data_t *p, uint32_t *stage_px, int stage_stride,
                                int view_w, int view_h, RECT img_rect) {
    const win_ocr_layout_t *l = p->text_layout;
    if (!stage_px || !p->has_sel || !l || !l->line_count) return;
    pin_text_pos_t s = p->sel_anchor, e = p->sel_active;
    if (pin_pos_less(e, s)) { pin_text_pos_t t = s; s = e; e = t; }
    if (s.line < 0 || e.line < 0 || (uint32_t)e.line >= l->line_count || pin_pos_equal(s, e)) return;

    const win_ocr_line_rec_t *lines = win_ocr_layout_lines(l);
    const win_ocr_char_span_t *spans = win_ocr_layout_spans(l);
    int bw = max(1, img_rect.right - img_rect.left);
    int bh = max(1, img_rect.bottom - img_rect.top);
    int iw = max(1, p->image.w), ih = max(1, p->image.h);
    int clip_l = max(0, img_rect.left), clip_t = max(0, img_rect.top);
    int clip_r = min(view_w, img_rect.right), clip_b = min(view_h, img_rect.bottom);

    for (int li = s.line; li <= e.line; ++li) {
        const win_ocr_line_rec_t *ln = &lines[li];
        int c0 = li == s.line ? max(0, min(s.ch, (int)ln->char_count)) : 0;
        int c1 = li == e.line ? max(0, min(e.ch, (int)ln->char_count)) : (int)ln->char_count;
        if (c1 <= c0) continue;
        const win_ocr_char_span_t *sp = spans + ln->char_offset;
        int lx0, ly0, lx1, ly1;
        if (ln->vertical) {
            lx0 = ln->left;
            lx1 = ln->right;
            ly0 = sp[c0].a;
            ly1 = sp[c1 - 1].b;
        } else {
            lx0 = sp[c0].a;
            lx1 = sp[c1 - 1].b;
            ly0 = ln->top;
            ly1 = ln->bottom;
        }
        int dx0 = max(clip_l, img_rect.left + MulDiv(lx0, bw, iw));
        int dy0 = max(clip_t, img_rect.top + MulDiv(ly0, bh, ih));
        int dx1 = min(clip_r, img_rect.left + MulDiv(lx1, bw, iw));
        int dy1 = min(clip_b, img_rect.top + MulDiv(ly1, bh, ih));
        if (dx1 <= dx0 || dy1 <= dy0) continue;
        for (int y = dy0; y < dy1; ++y) {
            uint32_t *row = stage_px + (size_t)y * (size_t)stage_stride;
            for (int x = dx0; x < dx1; ++x) {
                uint32_t px = row[x];
                uint32_t b = ((px & 0xFFu) * 163u + 255u * 92u + 128u) >> 8;
                uint32_t g = (((px >> 8) & 0xFFu) * 163u + 140u * 92u + 128u) >> 8;
                uint32_t r = (((px >> 16) & 0xFFu) * 163u + 26u * 92u + 128u) >> 8;
                row[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
    }
}

static win_pin_data_t *pin_data(HWND hwnd);

static void pin_ocr_layout_done(win_ocr_layout_t *layout, bool ok, void *user_data) {
    pin_ocr_req_t *req = user_data;
    win_context_t *win = req->win;
    HWND target = req->hwnd;
    uint32_t gen = req->gen;
    free(req);

    win_pin_data_t *p = NULL;
    for (int i = 0; i < win->pin_count; ++i) {
        if (win->pin_windows[i] == target) {
            p = pin_data(target);
            break;
        }
    }
    if (!p || p->ocr_gen != gen) {
        free(layout);
        return;
    }
    if (p->orig_layout) free(p->orig_layout);
    else if (p->text_layout && p->text_layout != p->trans_layout) free(p->text_layout);
    p->orig_layout = (ok && layout && layout->line_count) ? layout : NULL;
    if (!p->orig_layout) free(layout);
    if (!p->has_translation || p->showing_orig) p->text_layout = p->orig_layout;
    p->ocr_state = ok ? PIN_OCR_DONE : PIN_OCR_NONE;
    if (p->tr_pending_after_ocr) {
        p->tr_pending_after_ocr = false;
        if (p->orig_layout) {
            pin_launch_translation(p);
        } else {
            p->tr_running = false;
            win_label_t msg;
            pin_status_ms(p, win_label(msg, "No text was recognized."), 1800);
        }
    }
    if (p->text_layout && IsWindowVisible(target)) {
        POINT pt;
        if (GetCursorPos(&pt) && WindowFromPoint(pt) == target) {
            SendMessageW(target, WM_SETCURSOR, (WPARAM)target, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        }
    }
}

void win_pin_ocr_pump(win_context_t *win) {
    if (!win || win->ocr_job || !snip_core_settings().ocr_enabled) return;
    if (!win_ocr_installed() && !win_ocr_packed()) return;
    for (int i = 0; i < win->pin_count; ++i) {
        HWND hwnd = win->pin_windows[i];
        win_pin_data_t *p = pin_data(hwnd);
        if (!p || p->ocr_state != PIN_OCR_PENDING) continue;
        const pin_bitmap_t *src = p->orig_image.dib ? &p->orig_image : &p->image;
        if (!src->pixels) continue;
        pin_ocr_req_t *req = malloc(sizeof(*req));
        if (!req) return;
        *req = (pin_ocr_req_t){win, hwnd, p->ocr_gen};
        p->ocr_state = PIN_OCR_RUNNING;
        if (!win_ocr_layout_async(win, src->pixels, src->w, src->h, src->w, pin_ocr_layout_done, req)) {
            free(req);
            p->ocr_state = PIN_OCR_NONE;
        }
        return;
    }
}

static void pin_schedule_ocr(win_pin_data_t *p) {
    if (p->orig_layout) free(p->orig_layout);
    else if (p->text_layout && p->text_layout != p->trans_layout) free(p->text_layout);
    p->orig_layout = NULL;
    if (!p->has_translation || p->showing_orig) p->text_layout = NULL;
    pin_clear_sel(p);
    p->ocr_gen++;
    if (snip_core_settings().ocr_enabled && (win_ocr_installed() || win_ocr_packed())) {
        p->ocr_state = PIN_OCR_PENDING;
        win_pin_ocr_pump(p->win);
    } else {
        p->ocr_state = PIN_OCR_NONE;
    }
}

static win_pin_data_t *pin_data(HWND hwnd) {
    return (win_pin_data_t *)(intptr_t)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
}

static bool pin_bitmap(pin_bitmap_t *out, int w, int h) {
    if (w <= 0 || h <= 0 || (unsigned)w > UINT32_MAX / 4 / (unsigned)h) return false;
    BITMAPINFO bmi = {0};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    out->w = w;
    out->h = h;
    out->dib = CreateDIBSection(NULL, &bmi, DIB_RGB_COLORS, (void **)&out->pixels, NULL, 0);
    return out->dib != NULL;
}

static void release_stage(void) {
    if (pin_stage.dib) DeleteObject(pin_stage.dib);
    pin_stage = (pin_bitmap_t){0};
    stage_owner = NULL;
}

/* Large zooms stage only the visible intersection, never a 16000 x 16000 surface. */
static RECT pin_view(RECT r) {
    int w = r.right - r.left, h = r.bottom - r.top;
    int sw = GetSystemMetrics(SM_CXVIRTUALSCREEN), sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (w <= sw && h <= sh && (int64_t)w * h < 1024 * 1024) return r;
    int x = GetSystemMetrics(SM_XVIRTUALSCREEN), y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    RECT screen = {x, y, x + sw, y + sh}, view;
    if (IntersectRect(&view, &r, &screen)) return view;
    return (RECT){r.left, r.top, r.left + 1, r.top + 1};
}

static bool draw_pin_image(win_pin_data_t *p, HDC dst, RECT r, bool coarse) {
    int w = r.right - r.left, h = r.bottom - r.top;
    HDC src = CreateCompatibleDC(NULL);
    if (!src) return false;
    SelectObject(src, p->image.dib);
    BOOL ok;
    if (w == p->image.w && h == p->image.h) {
        ok = BitBlt(dst, r.left, r.top, w, h, src, 0, 0, SRCCOPY);
    } else {
        SetStretchBltMode(dst, coarse || w >= p->image.w ? COLORONCOLOR : HALFTONE);
        SetBrushOrgEx(dst, r.left, r.top, NULL);
        ok = StretchBlt(dst, r.left, r.top, w, h, src, 0, 0, p->image.w, p->image.h, SRCCOPY);
    }
    DeleteDC(src);
    return ok != FALSE;
}

static bool draw_pin(win_pin_data_t *p, HDC dst, RECT r, bool coarse,
                     uint32_t *stage_px, int stage_stride, int view_w, int view_h) {
    if (!draw_pin_image(p, dst, r, coarse)) return false;
    if (stage_px && p->has_sel) {
        GdiFlush();
        pin_blend_selection(p, stage_px, stage_stride, view_w, view_h, r);
    }
    HBRUSH brush = GetStockObject(DC_BRUSH);
    if (!g_hide_pin_borders) {
        SetDCBrushColor(dst, GetForegroundWindow() == p->hwnd ? RGB(34, 197, 94) : RGB(128, 128, 128));
        FrameRect(dst, &r, brush);
    }
    if (*p->badge) {
        int pad = MulDiv(6, GetDpiForWindow(p->hwnd), 96);
        HFONT font = CreateFontW(-2 * pad, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                0, 0, ANTIALIASED_QUALITY, DEFAULT_PITCH, win_ui_face());
        HGDIOBJ old = font ? SelectObject(dst, font) : NULL;
        SIZE sz = {0};
        GetTextExtentPoint32W(dst, p->badge, lstrlenW(p->badge), &sz);
        RECT label = {max(0, r.left), max(0, r.top), 0, 0};
        label.right = min(r.right, label.left + sz.cx + pad * 2);
        label.bottom = min(r.bottom, label.top + sz.cy + pad);
        SetDCBrushColor(dst, RGB(32, 32, 32));
        FillRect(dst, &label, brush);
        SetBkMode(dst, TRANSPARENT);
        SetTextColor(dst, RGB(255, 255, 255));
        DrawTextW(dst, p->badge, -1, &label, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        if (old) SelectObject(dst, old);
        if (font) DeleteObject(font);
    }
    return true;
}

/* Commit geometry and pixels in one operation so a resize cannot leave an old outline. */
static bool present_pin(win_pin_data_t *p, RECT bounds, bool coarse) {
    RECT view = pin_view(bounds);
    SIZE size = {view.right - view.left, view.bottom - view.top};
    if (!pin_stage.dib || pin_stage.w < size.cx || pin_stage.h < size.cy) {
        release_stage();
        if (!pin_bitmap(&pin_stage, (size.cx + 63) & ~63, (size.cy + 63) & ~63)) return false;
    }
    bool large = (int64_t)pin_stage.w * pin_stage.h >= 1024 * 1024;
    bool timer = (large || coarse) && SetTimer(p->hwnd, PIN_REFINE, 120, NULL);
    if (!timer) coarse = false;
    if (large) stage_owner = p->hwnd;
    RECT image = bounds;
    OffsetRect(&image, -view.left, -view.top);
    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) return false;
    SelectObject(dc, pin_stage.dib);
    IntersectClipRect(dc, 0, 0, size.cx, size.cy);
    bool drawn = draw_pin(p, dc, image, coarse, pin_stage.pixels, pin_stage.w, size.cx, size.cy);
    POINT position = {view.left, view.top}, origin = {0};
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, (BYTE)(p->opacity * 255 / 100), 0};
    BOOL ok = drawn && UpdateLayeredWindow(p->hwnd, NULL, &position, &size, dc, &origin, 0, &blend, ULW_ALPHA);
    DeleteDC(dc);
    if (large && !timer) release_stage();
    if (ok) {
        p->bounds = bounds;
        p->view = view;
        p->coarse = coarse;
    }
    return ok != FALSE;
}

static void move_pin(win_pin_data_t *p, int x, int y) {
    RECT bounds = p->bounds, shifted = p->view;
    int dx = x - bounds.left, dy = y - bounds.top;
    if (!dx && !dy) return;
    OffsetRect(&bounds, dx, dy);
    OffsetRect(&shifted, dx, dy);
    RECT view = pin_view(bounds);
    if (!EqualRect(&view, &shifted)) {
        present_pin(p, bounds, p->coarse);
    } else if (SetWindowPos(p->hwnd, NULL, view.left, view.top, 0, 0, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE)) {
        p->bounds = bounds;
        p->view = view;
    }
}

static void pin_status_ms(win_pin_data_t *p, const wchar_t *text, UINT ms) {
    lstrcpynW(p->badge, text, ARRAYSIZE(p->badge));
    if (ms) SetTimer(p->hwnd, PIN_BADGE, ms, NULL);
    else KillTimer(p->hwnd, PIN_BADGE);
    present_pin(p, p->bounds, p->coarse);
}

static void pin_status(win_pin_data_t *p, const wchar_t *text) {
    pin_status_ms(p, text, 900);
}

static bool is_local_endpoint(const char *url) {
    return url && (strstr(url, "127.0.0.1") != NULL || strstr(url, "localhost") != NULL);
}

static void pin_clear_translation(win_pin_data_t *p) {
    if (p->tr_job) {
        win_tr_cancel_job(p->tr_job);
        p->tr_job = NULL;
    }
    win_tr_free_plan(p->tr_plan);
    p->tr_plan = NULL;
    p->tr_gen++;
    p->tr_pending_after_ocr = false;
    p->tr_running = false;
    p->has_translation = false;
    p->showing_orig = false;
    if (p->trans_layout) {
        if (p->text_layout == p->trans_layout) p->text_layout = p->orig_layout;
        free(p->trans_layout);
        p->trans_layout = NULL;
    }
    if (p->orig_image.dib) {
        /* Transfer active bitmap ownership back to p->image and destroy the other copy. */
        if (p->image.dib == p->trans_image.dib) {
            if (p->orig_image.dib) DeleteObject(p->orig_image.dib);
        } else {
            if (p->trans_image.dib) DeleteObject(p->trans_image.dib);
        }
        p->orig_image = (pin_bitmap_t){0};
        p->trans_image = (pin_bitmap_t){0};
    }
}

static void pin_launch_translation(win_pin_data_t *p) {
    if (!p || !p->orig_layout) return;
    const pin_bitmap_t *src = p->orig_image.dib ? &p->orig_image : &p->image;
    if (!src->pixels) return;

    snip_translate_config_t cfg = snip_core_translate_config();
    if ((!cfg.api_key || !*cfg.api_key) && !is_local_endpoint(cfg.url)) {
        p->tr_running = false;
        win_label_t msg;
        pin_status_ms(p, win_label(msg, "Set API key in Preferences first."), 2200);
        snip_core_prefs_set_page(5);
        snip_core_on_action(SNIP_ACTION_OPEN_SETTINGS);
        return;
    }

    if (p->tr_job) {
        win_tr_cancel_job(p->tr_job);
        p->tr_job = NULL;
    }
    win_tr_free_plan(p->tr_plan);
    p->tr_plan = win_tr_build_plan(src->pixels, src->w, src->h, p->orig_layout);
    if (!p->tr_plan || !p->tr_plan->block_count) {
        win_tr_free_plan(p->tr_plan);
        p->tr_plan = NULL;
        p->tr_running = false;
        win_label_t msg;
        pin_status_ms(p, win_label(msg, "No text was recognized."), 1800);
        return;
    }

    if (!p->orig_image.dib) {
        p->orig_image = p->image;
        if (!pin_bitmap(&p->trans_image, p->orig_image.w, p->orig_image.h)) {
            p->orig_image = (pin_bitmap_t){0};
            win_tr_free_plan(p->tr_plan);
            p->tr_plan = NULL;
            p->tr_running = false;
            return;
        }
    }
    memcpy(p->trans_image.pixels, p->orig_image.pixels,
           (size_t)p->orig_image.w * (size_t)p->orig_image.h * sizeof(uint32_t));
    p->showing_orig = false;
    p->has_translation = false;
    p->image = p->trans_image;
    p->tr_gen++;
    p->tr_running = true;

    win_label_t msg;
    pin_status_ms(p, win_label(msg, "Translating…"), 0);
    p->tr_job = win_tr_start_job(p->win->daemon_hwnd, p->hwnd, p->tr_gen, p->tr_plan, &cfg);
    if (!p->tr_job) {
        p->tr_running = false;
        pin_status_ms(p, win_label(msg, "Translation failed"), 2000);
    }
}

static void pin_begin_translate(win_pin_data_t *p) {
    if (!p || p->saving) return;
    win_label_t msg;
    if (!win_ocr_installed() && !win_ocr_packed()) {
        pin_status_ms(p, win_label(msg, "Install OCR in Preferences first."), 2200);
        return;
    }
    snip_translate_config_t cfg = snip_core_translate_config();
    if ((!cfg.api_key || !*cfg.api_key) && !is_local_endpoint(cfg.url)) {
        pin_status_ms(p, win_label(msg, "Set API key in Preferences first."), 2200);
        snip_core_prefs_set_page(5);
        snip_core_on_action(SNIP_ACTION_OPEN_SETTINGS);
        return;
    }
    if (p->ocr_state == PIN_OCR_DONE && p->orig_layout) {
        pin_launch_translation(p);
        return;
    }
    p->tr_pending_after_ocr = true;
    p->tr_running = true;
    pin_status_ms(p, win_label(msg, "Translating…"), 0);
    if (p->ocr_state == PIN_OCR_NONE) {
        p->ocr_state = PIN_OCR_PENDING;
        win_pin_ocr_pump(p->win);
    }
}

static void pin_toggle_translation(win_pin_data_t *p) {
    if (!p || !p->has_translation || !p->orig_image.dib || !p->trans_image.dib) return;
    p->showing_orig = !p->showing_orig;
    pin_clear_sel(p);
    p->image = p->showing_orig ? p->orig_image : p->trans_image;
    p->text_layout = p->showing_orig ? p->orig_layout : (p->trans_layout ? p->trans_layout : p->orig_layout);
    win_label_t msg;
    pin_status_ms(p, win_label(msg, p->showing_orig ? "Original" : "Translation"), 750);
}

static void pin_copy_all_translation(win_pin_data_t *p) {
    if (!p || !p->tr_plan || !p->tr_plan->block_count) return;
    size_t cap = 4;
    for (int i = 0; i < p->tr_plan->block_count; ++i) {
        if (p->tr_plan->blocks[i].dst_wide) cap += (size_t)lstrlenW(p->tr_plan->blocks[i].dst_wide) + 2;
    }
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, cap * sizeof(WCHAR));
    if (!mem) return;
    WCHAR *buf = GlobalLock(mem);
    if (!buf) { GlobalFree(mem); return; }
    size_t n = 0;
    for (int i = 0; i < p->tr_plan->block_count; ++i) {
        const WCHAR *s = p->tr_plan->blocks[i].dst_wide;
        if (!s || !*s) continue;
        if (n) { buf[n++] = L'\r'; buf[n++] = L'\n'; }
        int len = lstrlenW(s);
        memcpy(buf + n, s, (size_t)len * sizeof(WCHAR));
        n += (size_t)len;
    }
    buf[n] = 0;
    if (!n) { GlobalUnlock(mem); GlobalFree(mem); return; }
    bool ok = publish_text(p->hwnd, mem, buf, NULL);
    win_label_t msg;
    pin_status(p, win_label(msg, ok ? "Copied" : "Copy failed"));
}

void win_pin_handle_translate_event(win_context_t *win, win_tr_event_t *ev) {
    if (!ev) return;
    win_pin_data_t *p = NULL;
    if (win) {
        for (int i = 0; i < win->pin_count; ++i) {
            if (win->pin_windows[i] == ev->target_pin) {
                p = pin_data(ev->target_pin);
                break;
            }
        }
    }
    if (!p || p->tr_gen != ev->gen) {
        free(ev->text);
        free(ev);
        return;
    }
    win_label_t msg;
    if (ev->block_index >= 0) {
        if (p->tr_plan && ev->block_index < p->tr_plan->block_count && ev->text && p->orig_image.dib && p->trans_image.dib) {
            win_tr_block_t *blk = &p->tr_plan->blocks[ev->block_index];
            bool first_time = !blk->translated;
            free(blk->dst_wide);
            blk->dst_wide = ev->text;
            ev->text = NULL;
            win_tr_paint_block(p->orig_image.pixels, p->trans_image.dib, p->trans_image.pixels,
                               p->orig_image.w, p->orig_image.h, p->tr_plan, ev->block_index);
            if (first_time) p->tr_plan->done_count++;
            p->has_translation = true;
            if (!p->showing_orig) p->image = p->trans_image;
            if (p->tr_plan->done_count < p->tr_plan->block_count) {
                wchar_t prog[48];
                wsprintfW(prog, win_label(msg, "Translating %d/%d…"),
                          p->tr_plan->done_count, p->tr_plan->block_count);
                pin_status_ms(p, prog, 0);
            } else {
                present_pin(p, p->bounds, p->coarse);
            }
        }
        free(ev->text);
        free(ev);
        return;
    }

    /* Job completion event */
    if (p->tr_job) {
        win_tr_cancel_job(p->tr_job);
        p->tr_job = NULL;
    }
    p->tr_running = false;
    if (ev->ok && p->has_translation && p->tr_plan && p->orig_image.dib) {
        if (p->trans_layout) {
            if (p->text_layout == p->trans_layout) p->text_layout = NULL;
            free(p->trans_layout);
        }
        p->trans_layout = win_tr_build_layout(p->tr_plan, p->orig_image.w, p->orig_image.h);
        if (!p->showing_orig) {
            p->image = p->trans_image;
            p->text_layout = p->trans_layout ? p->trans_layout : p->orig_layout;
        }
        pin_status_ms(p, win_label(msg, "Translated · Tab toggles"), 1800);
    } else {
        pin_status_ms(p, win_label(msg, "Translation failed"), 2200);
    }
    free(ev);
}

void win_translate_handle_test_event(win_context_t *win, win_tr_event_t *ev) {
    (void)win;
    if (!ev) return;
    win_label_t msg;
    if (ev->ok) {
        WCHAR buf[96];
        wsprintfW(buf, win_label(msg, "API connected (%d ms)"), ev->elapsed_ms);
        win_notice(buf, 2600);
    } else {
        win_notice(win_label(msg, "API connection failed"), 3200);
    }
    free(ev);
}

static void zoom_pin(win_pin_data_t *p, float z, POINT anchor) {
    z = min(z, 16.0f);
    if (z < 0.05f) z = 0.05f;
    z = min(z, 16000.0f / max(p->image.w, p->image.h));
    RECT old = p->bounds;
    int w = max(8, (int)(p->image.w * z + 0.5f)), h = max(8, (int)(p->image.h * z + 0.5f));
    int x = anchor.x - MulDiv(anchor.x - old.left, w, old.right - old.left);
    int y = anchor.y - MulDiv(anchor.y - old.top, h, old.bottom - old.top);
    wsprintfW(p->badge, L"%d%%", (int)(z * 100 + 0.5f));
    SetTimer(p->hwnd, PIN_BADGE, 900, NULL);
    if (present_pin(p, (RECT){x, y, x + w, y + h}, w < p->image.w)) p->zoom = z;
}

static void pin_top(win_pin_data_t *p, bool top) {
    p->topmost = top;
    SetWindowPos(p->hwnd, top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void win_pin_set_top(win_context_t *win, bool top) {
    for (int i = 0; i < win->pin_count; ++i) {
        win_pin_data_t *p = pin_data(win->pin_windows[i]);
        if (p && p->topmost != top) pin_top(p, top);
    }
}

/* Hide all pin borders before taking a desktop capture so aligned pins never leak borders into screenshots. */
void win_pin_set_borders_hidden(win_context_t *win, bool hidden) {
    if (g_hide_pin_borders == hidden) return;
    g_hide_pin_borders = hidden;
    if (!win || !win->pin_count) return;
    bool any = false;
    for (int i = 0; i < win->pin_count; ++i) {
        HWND hwnd = win->pin_windows[i];
        if (!IsWindowVisible(hwnd)) continue;
        win_pin_data_t *p = pin_data(hwnd);
        if (p) {
            present_pin(p, p->bounds, false);
            any = true;
        }
    }
    if (any) {
        GdiFlush();
        if (hidden) {
            DwmFlush();
            DwmFlush();
        }
    }
}

/* Replace only after the new surface has been accepted by Windows. */
static bool replace_pin(win_pin_data_t *p, pin_bitmap_t image) {
    pin_clear_translation(p);
    pin_bitmap_t old = p->image;
    RECT bounds = p->bounds;
    if (old.w != image.w || old.h != image.h) {
        int w = bounds.bottom - bounds.top, h = bounds.right - bounds.left;
        int x = bounds.left + (h - w) / 2, y = bounds.top + (w - h) / 2;
        bounds = (RECT){x, y, x + w, y + h};
    }
    p->image = image;
    p->badge[0] = 0;
    if (!present_pin(p, bounds, false)) {
        p->image = old;
        DeleteObject(image.dib);
        return false;
    }
    DeleteObject(old.dib);
    pin_schedule_ocr(p);
    return true;
}

static void transform_pin(win_pin_data_t *p, unsigned op) {
    bool turn = op == SNIP_PIN_CW || op == SNIP_PIN_CCW;
    int w = p->image.w, h = p->image.h;
    pin_bitmap_t next;
    if (p->saving || !pin_bitmap(&next, turn ? h : w, turn ? w : h)) return;
    if (!snip_core_pin_transform(next.pixels, p->image.pixels, w, h, op)) {
        DeleteObject(next.dib);
        return;
    }
    replace_pin(p, next);
}

/* Only the pin and controls have alpha. The desktop behind them stays live. */
bool win_pin_capture_begin(void *ctx, snip_display_list_t *list) {
    if (!editing_pin) return win_capture_begin(ctx, list);
    win_context_t *win = ctx;
    win_pin_data_t *p = pin_data(editing_pin);
    HMONITOR monitor = MonitorFromWindow(editing_pin, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info = { .cbSize = sizeof(info) };
    if (!p || win->display_count || !GetMonitorInfoW(monitor, &info)) return false;
    int w = info.rcMonitor.right - info.rcMonitor.left, h = info.rcMonitor.bottom - info.rcMonitor.top;
    snip_rect_t box = editing_frame;
    if (box.right > w || box.bottom > h) return false;
    pin_bitmap_t canvas, editor;
    if (!pin_bitmap(&canvas, w, h)) return false;
    memset(canvas.pixels, 0, (size_t)w * h * sizeof(uint32_t));
    HDC dc = CreateCompatibleDC(NULL);
    RECT dst = {box.left, box.top, box.right, box.bottom};
    bool ok = dc && SelectObject(dc, canvas.dib) && draw_pin_image(p, dc, dst, false) && GdiFlush();
    if (dc) DeleteDC(dc);
    if (!ok || !pin_bitmap(&editor, w, h)) {
        DeleteObject(canvas.dib);
        return false;
    }
    /* GDI may clear the alpha byte even for an opaque source. */
    for (int y = box.top; y < box.bottom; ++y)
        for (int x = box.left; x < box.right; ++x)
            canvas.pixels[(size_t)y * w + x] |= 0xff000000u;
    if (box.right - box.left != p->image.w || box.bottom - box.top != p->image.h) {
        list->pin_pixels = p->image.pixels;
        list->pin_size = (snip_size_t){p->image.w, p->image.h};
    }
    float scale = GetDpiForWindow(editing_pin) / 96.0f;
    win->slots[0] = (win_display_slot_t){
        .monitor = monitor, .monitor_rect = info.rcMonitor, .scale_factor = scale,
        .pixel_width = w, .pixel_height = h, .screen_dib = canvas.dib,
        .screen_pixels = canvas.pixels, .screen_stride = w, .back_pixels = editor.pixels, .editor_dib = editor.dib
    };
    list->displays[0] = (snip_display_t){
        .bounds = {info.rcMonitor.left, info.rcMonitor.top, info.rcMonitor.right, info.rcMonitor.bottom},
        .scale_factor = scale, .pixel_width = w, .pixel_height = h, .stride_pixels = w,
        .pixels_bgra = canvas.pixels, .native_texture = canvas.pixels
    };
    list->count = win->display_count = 1;
    if (win_overlay_open(win)) return true;
    win_capture_end(win);
    return false;
}

void win_pin_edit_end(void) {
    HWND hwnd = editing_pin;
    editing_pin = NULL;
    if (hwnd && pin_data(hwnd)) {
        ShowWindow(hwnd, SW_SHOWNA);
        SetForegroundWindow(hwnd);
    }
}

static void edit_pin(win_pin_data_t *p) {
    if (editing_pin || p->saving || p->dragging || snip_core_is_capturing()) return;
    MONITORINFO info = { .cbSize = sizeof(info) };
    if (!GetMonitorInfoW(MonitorFromWindow(p->hwnd, MONITOR_DEFAULTTONEAREST), &info)) return;
    RECT r = p->bounds;
    OffsetRect(&r, -info.rcMonitor.left, -info.rcMonitor.top);
    editing_frame = snip_core_pin_frame((snip_rect_t){r.left, r.top, r.right, r.bottom},
        info.rcMonitor.right - info.rcMonitor.left, info.rcMonitor.bottom - info.rcMonitor.top);
    editing_pin = p->hwnd;
    if (snip_core_pin_edit(editing_frame)) ShowWindow(p->hwnd, SW_HIDE);
    else win_pin_edit_end();
}

static void free_pin(win_pin_data_t *p) {
    if (p->tr_job) {
        win_tr_cancel_job(p->tr_job);
        p->tr_job = NULL;
    }
    win_tr_free_plan(p->tr_plan);
    if (p->orig_layout) free(p->orig_layout);
    else if (p->text_layout && p->text_layout != p->trans_layout) free(p->text_layout);
    free(p->trans_layout);
    if (p->orig_image.dib) {
        DeleteObject(p->orig_image.dib);
        if (p->trans_image.dib) DeleteObject(p->trans_image.dib);
    } else if (p->image.dib) {
        DeleteObject(p->image.dib);
    }
    free(p);
}

static void pin_command(win_pin_data_t *p, int cmd) {
    win_label_t text;
    win_context_t *win = p->win;
    switch (cmd) {
        case PIN_COPY: {
            if (p->has_sel && pin_copy_selected_text(p)) break;
            bool ok = win_clipboard_write_image(win, p->image.pixels, p->image.w, p->image.h, p->image.w);
            pin_status(p, win_label(text, ok ? "Copied" : "Copy failed"));
            break;
        }
        case PIN_COPY_IMAGE: {
            bool ok = win_clipboard_write_image(win, p->image.pixels, p->image.w, p->image.h, p->image.w);
            pin_status(p, win_label(text, ok ? "Copied" : "Copy failed"));
            break;
        }
        case PIN_SAVE: {
            /* A nested dialog may close the pin while still reading its image. */
            if (p->saving) break;
            p->saving = true;
            bool ok = win_image_save_dialog(win, "", p->image.pixels, p->image.w, p->image.h, p->image.w);
            p->saving = false;
            if (!p->hwnd) free_pin(p);
            else if (ok) pin_status(p, win_label(text, "Saved"));
            break;
        }
        case PIN_EDIT: edit_pin(p); break;
        case PIN_OCR:
            if (!snip_core_pin_ocr(p->image.pixels, p->image.w, p->image.h))
                pin_status(p, win_label(text, "OCR unavailable"));
            break;
        case PIN_TRANSLATE: pin_begin_translate(p); break;
        case PIN_TOGGLE_TR: pin_toggle_translation(p); break;
        case PIN_COPY_TR: pin_copy_all_translation(p); break;
        case PIN_RESET: zoom_pin(p, 1, (POINT){p->bounds.left, p->bounds.top}); break;
        case PIN_TOP_ALL:
            snip_core_pin_default(!snip_core_settings().pin_top);
            win_apply_preferences();
            if (win->prefs_hwnd) InvalidateRect(win->prefs_hwnd, NULL, FALSE);
            break;
        case PIN_TOP: pin_top(p, !p->topmost); break;
        case PIN_CLOSE: DestroyWindow(p->hwnd); break;
        case PIN_CLOSE_ALL:
            for (int i = win->pin_count - 1; i >= 0; --i) DestroyWindow(win->pin_windows[i]);
            break;
        case PIN_PREFS: snip_core_on_action(SNIP_ACTION_OPEN_SETTINGS); break;
        default:
            if (cmd > PIN_TRANSFORM && cmd <= PIN_TRANSFORM + SNIP_PIN_FLIP_Y) transform_pin(p, cmd - PIN_TRANSFORM);
            break;
    }
}

bool win_pin_hotkey(win_context_t *win, snip_hotkey_t key) {
    HWND active = GetForegroundWindow();
    for (int i = 0; i < win->pin_count; i++) {
        if (win->pin_windows[i] != active) continue;
        unsigned cmd = snip_core_pin_key(key.key, key.modifiers);
        win_pin_data_t *p = pin_data(active);
        if (!p || !cmd) return false;
        pin_command(p, cmd);
        return true;
    }
    return false;
}

static void append_pin_key(HMENU menu, UINT flags, int cmd, const wchar_t *name) {
    char binding[32];
    wchar_t label[96];
    snip_core_pin_label(cmd, binding);
    lstrcpynW(label, name, 60);
    if (*binding) {
        int n = lstrlenW(label);
        label[n++] = L'\t';
        MultiByteToWideChar(CP_UTF8, 0, binding, -1, label + n, 32);
    }
    AppendMenuW(menu, flags, cmd, label);
}

static void pin_menu(win_pin_data_t *p, POINT point) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    win_label_t text;
    UINT edit = MF_STRING | (p->saving || snip_core_is_capturing() ? MF_GRAYED : 0);
    snip_settings_t prefs = snip_core_settings();
    if (p->has_sel) {
        append_pin_key(menu, MF_STRING, PIN_COPY, win_label(text, "Copy selected text"));
        AppendMenuW(menu, MF_STRING, PIN_COPY_IMAGE, win_label(text, "Copy image"));
    } else {
        append_pin_key(menu, MF_STRING, PIN_COPY, win_label(text, "Copy"));
    }
    append_pin_key(menu, MF_STRING | (p->saving ? MF_GRAYED : 0), PIN_SAVE,
                   win_label(text, "Save..."));
    AppendMenuW(menu, edit, PIN_EDIT, win_label(text, "Edit\tSpace"));
    if (prefs.ocr_enabled) {
        AppendMenuW(menu, MF_STRING, PIN_OCR, win_label(text, "Recognize and copy"));
        AppendMenuW(menu, MF_STRING | (p->tr_running ? MF_GRAYED : 0), PIN_TRANSLATE,
                    win_label(text, "Translate in place"));
        if (p->has_translation) {
            AppendMenuW(menu, MF_STRING, PIN_TOGGLE_TR,
                        win_label(text, p->showing_orig ? "Show translation\tTab" : "Show original\tTab"));
            AppendMenuW(menu, MF_STRING, PIN_COPY_TR, win_label(text, "Copy translated text"));
        }
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    HMENU transforms = CreatePopupMenu();
    if (transforms) {
        AppendMenuW(transforms, MF_STRING, PIN_TRANSFORM + SNIP_PIN_CW,
                    win_label(text, "Rotate right 90°"));
        AppendMenuW(transforms, MF_STRING, PIN_TRANSFORM + SNIP_PIN_CCW,
                    win_label(text, "Rotate left 90°"));
        AppendMenuW(transforms, MF_STRING, PIN_TRANSFORM + SNIP_PIN_FLIP_X,
                    win_label(text, "Flip horizontally"));
        AppendMenuW(transforms, MF_STRING, PIN_TRANSFORM + SNIP_PIN_FLIP_Y,
                    win_label(text, "Flip vertically"));
        AppendMenuW(menu, MF_POPUP | edit, (UINT_PTR)transforms, win_label(text, "Rotate and flip"));
    }
    AppendMenuW(menu, MF_STRING | (p->zoom == 1 ? MF_GRAYED : 0), PIN_RESET,
                win_label(text, "Reset zoom (100%)"));
    AppendMenuW(menu, MF_STRING | (prefs.pin_top ? MF_CHECKED : 0), PIN_TOP_ALL,
                win_label(text, "All pins on top"));
    AppendMenuW(menu, MF_STRING | (p->topmost ? MF_CHECKED : 0), PIN_TOP,
                win_label(text, "Keep this pin on top"));
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, PIN_CLOSE, win_label(text, "Close\tEsc"));
    AppendMenuW(menu, MF_STRING, PIN_CLOSE_ALL, win_label(text, "Close All Pins"));
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, PIN_PREFS, win_label(text, "Preferences"));
    HWND hwnd = p->hwnd;
    SetForegroundWindow(hwnd);
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, point.x, point.y, 0, hwnd, NULL);
    DestroyMenu(menu);
    if (pin_data(hwnd) == p) pin_command(p, cmd);
}

enum { PIN_LEFT = 1, PIN_RIGHT = 2, PIN_UP = 4, PIN_DOWN = 8 };

static int pin_corner(win_pin_data_t *p, POINT pt) {
    RECT r = p->bounds;
    int grip = MulDiv(8, GetDpiForWindow(p->hwnd), 96);
    int dx = min(grip, (r.right - r.left) / 3), dy = min(grip, (r.bottom - r.top) / 3);
    int x = pt.x < r.left + dx ? PIN_LEFT : pt.x >= r.right - dx ? PIN_RIGHT : 0;
    int y = pt.y < r.top + dy ? PIN_UP : pt.y >= r.bottom - dy ? PIN_DOWN : 0;
    return x && y ? x | y : 0;
}

static LRESULT CALLBACK pin_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    win_pin_data_t *p = pin_data(hwnd);
    if (!p) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: ValidateRect(hwnd, NULL); return 0;
        case WM_PRINTCLIENT: {
            RECT r = p->bounds;
            OffsetRect(&r, -p->view.left, -p->view.top);
            draw_pin(p, (HDC)wp, r, p->coarse, NULL, 0, 0, 0);
            return 0;
        }
        case WM_ACTIVATE: PostMessageW(hwnd, WM_APP + 1, 0, 0); break;
        case WM_APP + 1:
            if (IsWindowVisible(hwnd)) present_pin(p, p->bounds, p->coarse);
            return 0;
        case WM_DPICHANGED: return 0;
        case WM_DISPLAYCHANGE: {
            RECT r = p->bounds;
            if (!MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) {
                MONITORINFO mi = { .cbSize = sizeof(mi) };
                if (GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi))
                    OffsetRect(&r, mi.rcWork.left - r.left, mi.rcWork.top - r.top);
            }
            present_pin(p, r, false);
            return 0;
        }
        case WM_SETCURSOR: {
            POINT pt;
            if (LOWORD(lp) != HTCLIENT || (!p->dragging && !p->selecting && !GetCursorPos(&pt))) break;
            if (p->selecting) {
                SetCursor(LoadCursorW(NULL, IDC_IBEAM));
                return TRUE;
            }
            int corner = p->dragging ? p->corner : pin_corner(p, pt);
            if (!corner && !p->dragging && !(GetKeyState(VK_MENU) < 0) && pin_hit_text(p, pt, NULL)) {
                SetCursor(LoadCursorW(NULL, IDC_IBEAM));
                return TRUE;
            }
            bool nw = corner == (PIN_LEFT | PIN_UP) || corner == (PIN_RIGHT | PIN_DOWN);
            SetCursor(LoadCursorW(NULL, !corner ? IDC_SIZEALL : nw ? IDC_SIZENWSE : IDC_SIZENESW));
            return TRUE;
        }
        case WM_LBUTTONDOWN: {
            SetForegroundWindow(hwnd);
            SetFocus(hwnd);
            POINT at = {(short)LOWORD(lp), (short)HIWORD(lp)};
            ClientToScreen(hwnd, &at);
            int corner = pin_corner(p, at);
            bool alt = (GetKeyState(VK_MENU) < 0);
            pin_text_pos_t hit = {-1, 0};
            if (!corner && !alt && pin_hit_text(p, at, &hit)) {
                DWORD now = GetTickCount();
                bool rapid = (now - p->last_click_tick) <= GetDoubleClickTime() &&
                             abs(at.x - p->last_click_pt.x) <= GetSystemMetrics(SM_CXDOUBLECLK) &&
                             abs(at.y - p->last_click_pt.y) <= GetSystemMetrics(SM_CYDOUBLECLK);
                p->click_streak = rapid ? (p->click_streak % 3) + 1 : 1;
                p->last_click_tick = now;
                p->last_click_pt = at;
                if (p->click_streak == 2) {
                    pin_select_word(p, hit);
                    p->selecting = false;
                } else if (p->click_streak == 3) {
                    pin_select_line(p, hit.line);
                    p->selecting = false;
                } else {
                    SetCapture(hwnd);
                    p->selecting = true;
                    if ((GetKeyState(VK_SHIFT) < 0) && p->sel_anchor.line >= 0) {
                        p->sel_active = hit;
                    } else {
                        p->sel_anchor = hit;
                        p->sel_active = hit;
                    }
                    p->has_sel = !pin_pos_equal(p->sel_anchor, p->sel_active);
                }
                present_pin(p, p->bounds, p->coarse);
                return 0;
            }
            p->click_streak = 0;
            if (p->has_sel) {
                pin_clear_sel(p);
                present_pin(p, p->bounds, p->coarse);
            }
            SetCapture(hwnd);
            p->dragging = true;
            p->start = at;
            p->corner = corner;
            p->start_zoom = p->zoom;
            p->anchor.x = p->corner & PIN_LEFT ? p->bounds.right : p->bounds.left;
            p->anchor.y = p->corner & PIN_UP ? p->bounds.bottom : p->bounds.top;
            return 0;
        }
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP:
            if (p->selecting) {
                POINT at = {(short)LOWORD(lp), (short)HIWORD(lp)};
                ClientToScreen(hwnd, &at);
                pin_text_pos_t next = pin_nearest_caret(p, at);
                if (!pin_pos_equal(next, p->sel_active)) {
                    p->sel_active = next;
                    p->has_sel = !pin_pos_equal(p->sel_anchor, p->sel_active);
                    present_pin(p, p->bounds, p->coarse);
                }
                if (msg == WM_LBUTTONUP) {
                    p->selecting = false;
                    if (GetCapture() == hwnd) ReleaseCapture();
                }
                return 0;
            }
            if (p->dragging) {
                POINT at = {(short)LOWORD(lp), (short)HIWORD(lp)};
                ClientToScreen(hwnd, &at);
                int dx = at.x - p->start.x, dy = at.y - p->start.y;
                if (p->corner) {
                    float w = (float)p->image.w, h = (float)p->image.h;
                    if (p->corner & PIN_LEFT) dx = -dx;
                    if (p->corner & PIN_UP) dy = -dy;
                    float z = p->start_zoom + (dx * w + dy * h) / (w * w + h * h);
                    if (z != p->zoom) zoom_pin(p, z, p->anchor);
                } else move_pin(p, p->anchor.x + dx, p->anchor.y + dy);
                if (msg == WM_LBUTTONUP) ReleaseCapture();
            }
            return 0;
        case WM_CAPTURECHANGED: p->dragging = false; p->selecting = false; return 0;
        case WM_LBUTTONDBLCLK: {
            POINT at = {(short)LOWORD(lp), (short)HIWORD(lp)};
            ClientToScreen(hwnd, &at);
            pin_text_pos_t hit = {-1, 0};
            if (!pin_corner(p, at) && !(GetKeyState(VK_MENU) < 0) && pin_hit_text(p, at, &hit)) {
                p->click_streak = 2;
                p->last_click_tick = GetTickCount();
                p->last_click_pt = at;
                pin_select_word(p, hit);
                present_pin(p, p->bounds, p->coarse);
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int opacity = (LOWORD(wp) & MK_CONTROL) != 0;
            int delta = p->wheel[opacity] + GET_WHEEL_DELTA_WPARAM(wp);
            int steps = delta / WHEEL_DELTA;
            p->wheel[opacity] = delta % WHEEL_DELTA;
            if (!steps) return 0;
            if (opacity) {
                p->opacity = min(100, max(10, p->opacity + steps * 10));
                win_label_t format;
                wchar_t text[32];
                wsprintfW(text, win_label(format, "Opacity %d%%"), p->opacity);
                pin_status(p, text);
            } else {
                POINT pt = {(short)LOWORD(lp), (short)HIWORD(lp)};
                float z = snip_core_pin_zoom(p->zoom, steps, max(p->image.w, p->image.h));
                zoom_pin(p, z, pt);
            }
            return 0;
        }
        case WM_CONTEXTMENU: {
            POINT pt = {(short)LOWORD(lp), (short)HIWORD(lp)};
            if (pt.x == -1 && pt.y == -1) pt = (POINT){p->view.left, p->view.top};
            pin_menu(p, pt);
            return 0;
        }
        case WM_SYSKEYDOWN:
        case WM_KEYDOWN: {
            uint32_t mods = GetKeyState(VK_CONTROL) < 0 ? SNIP_MOD_CTRL : 0;
            if (GetKeyState(VK_SHIFT) < 0) mods |= SNIP_MOD_SHIFT;
            if (GetKeyState(VK_MENU) < 0) mods |= SNIP_MOD_ALT;
            unsigned cmd = snip_core_pin_key((uint32_t)wp, mods);
            if (wp == VK_ESCAPE) {
                if (p->has_sel) {
                    pin_clear_sel(p);
                    present_pin(p, p->bounds, p->coarse);
                } else {
                    DestroyWindow(hwnd);
                }
            } else if (wp == 'A' && mods == SNIP_MOD_CTRL && p->text_layout && p->text_layout->line_count) {
                pin_select_all_text(p);
                present_pin(p, p->bounds, p->coarse);
            } else if (wp == VK_TAB && !mods && !(lp & (1u << 30)) && p->has_translation) {
                pin_toggle_translation(p);
            } else if (wp == VK_SPACE && !mods && !(lp & (1u << 30))) edit_pin(p);
            else if (cmd) pin_command(p, cmd);
            else if (msg == WM_SYSKEYDOWN) break;
            return 0;
        }
        case WM_TIMER:
            if (wp == PIN_BADGE) {
                KillTimer(hwnd, PIN_BADGE);
                p->badge[0] = 0;
                present_pin(p, p->bounds, p->coarse);
            } else if (wp == PIN_REFINE) {
                if (p->coarse) present_pin(p, p->bounds, false);
                KillTimer(hwnd, PIN_REFINE);
                if (stage_owner == hwnd) release_stage();
            }
            return 0;
        case WM_NCDESTROY: {
            win_context_t *win = p->win;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            for (int i = 0; i < win->pin_count; ++i) {
                if (win->pin_windows[i] == hwnd) {
                    win->pin_windows[i] = win->pin_windows[--win->pin_count];
                    break;
                }
            }
            if (!win->pin_count || stage_owner == hwnd) release_stage();
            if (editing_pin == hwnd) {
                editing_pin = NULL;
                snip_core_cancel_capture();
            }
            p->hwnd = NULL;
            if (!p->saving) free_pin(p);
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* Takes ownership of the bitmap, including on window creation failure. */
static bool present_new_pin(win_context_t *win, int x, int y, pin_bitmap_t image, bool at_cursor) {
    if (win->pin_count >= WIN_MAX_PINS) {
        DeleteObject(image.dib);
        return false;
    }
    static ATOM cls;
    if (!cls) {
        WNDCLASSEXW wc = { .cbSize = sizeof(wc), .style = CS_DBLCLKS, .lpfnWndProc = pin_wnd_proc,
                          .hInstance = win->instance, .hCursor = LoadCursorW(NULL, IDC_SIZEALL),
                          .lpszClassName = L"zut.pin" };
        cls = RegisterClassExW(&wc);
    }
    win_pin_data_t *p = calloc(1, sizeof(*p));
    if (!p || !cls) {
        DeleteObject(image.dib);
        free(p);
        return false;
    }
    p->win = win;
    p->image = image;
    p->zoom = 1;
    p->opacity = 100;
    p->topmost = snip_core_settings().pin_top;
    int w = image.w, h = image.h;
    if (at_cursor) {
        POINT pt = {0};
        MONITORINFO info = { .cbSize = sizeof(info) };
        GetCursorPos(&pt);
        x = pt.x - w / 2;
        y = pt.y - h / 2;
        if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &info)) {
            RECT work = info.rcWork;
            float fit_x = 0.9f * (work.right - work.left) / w;
            float fit_y = 0.9f * (work.bottom - work.top) / h;
            p->zoom = min(1.0f, min(fit_x, fit_y));
            w = max(8, (int)(w * p->zoom + 0.5f));
            h = max(8, (int)(h * p->zoom + 0.5f));
            x = max(work.left, min(work.right - w, pt.x - w / 2));
            y = max(work.top, min(work.bottom - h, pt.y - h / 2));
        }
    }
    HWND hwnd = CreateWindowExW((p->topmost ? WS_EX_TOPMOST : 0) | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
                               MAKEINTATOM(cls), L"zut", WS_POPUP, x, y, 1, 1,
                               NULL, NULL, win->instance, NULL);
    if (!hwnd) {
        free_pin(p);
        return false;
    }
    p->hwnd = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)p);
    if (!present_pin(p, (RECT){x, y, x + w, y + h}, false)) {
        DestroyWindow(hwnd);
        return false;
    }
    win->pin_windows[win->pin_count++] = hwnd;
    win->pins_hidden = false;
    ShowWindow(hwnd, SW_SHOWNA);
    pin_schedule_ocr(p);
    return true;
}

/* Start each new pin at its captured physical size regardless of monitor DPI. */
bool win_pin_create(void *ctx, int32_t display_index, snip_rect_t frame, const uint32_t *px,
                    int32_t w, int32_t h, int32_t stride) {
    win_context_t *win = ctx;
    if (!win || !px || w <= 0 || h <= 0 || stride < w) return false;
    bool replacing = editing_pin && display_index == 0;
    if (!replacing && win->pin_count >= WIN_MAX_PINS) return false;
    pin_bitmap_t image;
    if (!pin_bitmap(&image, w, h)) return false;
    for (int32_t y = 0; y < h; ++y)
        memcpy(image.pixels + (size_t)y * w, px + (size_t)y * stride, (size_t)w * sizeof(uint32_t));
    if (replacing) {
        win_pin_data_t *p = pin_data(editing_pin);
        if (p && w == p->image.w && h == p->image.h) return replace_pin(p, image);
        DeleteObject(image.dib);
        return false;
    }
    int x = frame.left, y = frame.top;
    if (display_index >= 0 && display_index < win->captured_count) {
        x += win->slots[display_index].monitor_rect.left;
        y += win->slots[display_index].monitor_rect.top;
    }
    return present_new_pin(win, x, y, image, false);
}

bool win_pin_translate_create(void *ctx, int32_t display_index, snip_rect_t frame, const uint32_t *px,
                              int32_t w, int32_t h, int32_t stride) {
    win_context_t *win = ctx;
    if (!win_pin_create(ctx, display_index, frame, px, w, h, stride)) return false;
    if (win->pin_count > 0) {
        win_pin_data_t *p = pin_data(win->pin_windows[win->pin_count - 1]);
        if (p) pin_begin_translate(p);
    }
    return true;
}

/* Render clipboard text directly into the eventual pin image. */
static bool pin_text_card(pin_bitmap_t *out) {
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    const wchar_t *text = data ? GlobalLock(data) : NULL;
    if (!text) return false;
    size_t n = 0, cap = min(GlobalSize(data) / sizeof(wchar_t), 8192);
    while (n < cap && text[n]) ++n;
    HDC dc = CreateCompatibleDC(NULL);
    if (dc && n) {
        SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
        RECT box = {0, 0, 480, 600};
        UINT flags = DT_NOPREFIX | DT_WORDBREAK | DT_EDITCONTROL;
        DrawTextW(dc, text, (int)n, &box, flags | DT_CALCRECT);
        int w = min(480, box.right) + 28, h = min(600, box.bottom) + 24;
        if (pin_bitmap(out, w, h)) {
            SelectObject(dc, out->dib);
            PatBlt(dc, 0, 0, w, h, WHITENESS);
            SetRect(&box, 14, 12, w - 14, h - 12);
            DrawTextW(dc, text, (int)n, &box, flags);
            GdiFlush();
        }
    }
    if (dc) DeleteDC(dc);
    GlobalUnlock(data);
    return out->dib != NULL;
}

/* Skip the synthesized CF_BITMAP and a second full image for ordinary BGRA
 * DIBs. Leave bitfields, palettes and less common formats to GDI. */
static bool read_pin_dib(pin_bitmap_t *out) {
    HGLOBAL data = GetClipboardData(CF_DIB);
    size_t size = data ? GlobalSize(data) : 0;
    if (size < sizeof(BITMAPINFOHEADER)) return false;
    const BITMAPINFOHEADER *b = GlobalLock(data);
    if (!b) return false;
    bool ok = false;
    if (b->biSize == sizeof(*b) && b->biBitCount == 32 && b->biCompression == BI_RGB &&
        b->biPlanes == 1 && !b->biClrUsed && b->biWidth > 0 && b->biHeight && b->biHeight != INT32_MIN) {
        int w = b->biWidth, h = abs(b->biHeight);
        if ((size_t)w <= (size - sizeof(*b)) / 4 / h && pin_bitmap(out, w, h)) {
            const uint32_t *src = (const uint32_t *)(b + 1);
            for (int y = 0; y < h; ++y) {
                int row = b->biHeight > 0 ? h - 1 - y : y;
                memcpy(out->pixels + (size_t)y * w, src + (size_t)row * w, (size_t)w * 4);
            }
            ok = true;
        }
    }
    GlobalUnlock(data);
    return ok;
}

static bool read_pin_bitmap(pin_bitmap_t *out) {
    HBITMAP bmp = GetClipboardData(CF_BITMAP);
    BITMAP bm;
    if (!bmp || !GetObjectW(bmp, sizeof(bm), &bm) || !pin_bitmap(out, bm.bmWidth, bm.bmHeight)) return false;
    BITMAPINFO info = {0};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = out->w;
    info.bmiHeader.biHeight = -out->h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    HDC dc = GetDC(NULL);
    int rows = dc ? GetDIBits(dc, bmp, 0, (UINT)out->h, out->pixels, &info, DIB_RGB_COLORS) : 0;
    if (dc) ReleaseDC(NULL, dc);
    if (rows == out->h) return true;
    DeleteObject(out->dib);
    out->dib = NULL;
    return false;
}

/* Explorer can put a file on the clipboard without offering bitmap data. */
static bool read_pin_file(pin_bitmap_t *out, const wchar_t *path) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IWICImagingFactory *factory = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *convert = NULL;
    UINT w = 0, h = 0;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(&kClsidWicFactory, NULL, CLSCTX_INPROC_SERVER, &kIidWicFactory, (void **)&factory)) &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(factory, path, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(decoder, 0, &frame)) &&
        SUCCEEDED(IWICBitmapFrameDecode_GetSize(frame, &w, &h)) && w && h && w <= 128u * 1024 * 1024 / h &&
        SUCCEEDED(IWICImagingFactory_CreateFormatConverter(factory, &convert)) &&
        SUCCEEDED(IWICFormatConverter_Initialize(convert, (IWICBitmapSource *)frame, &kPix32Bgra, WICBitmapDitherTypeNone,
                                                NULL, 0, WICBitmapPaletteTypeCustom)) && pin_bitmap(out, (int)w, (int)h)) {
        ok = SUCCEEDED(IWICFormatConverter_CopyPixels(convert, NULL, w * 4, w * h * 4, (BYTE *)out->pixels));
        if (!ok) DeleteObject(out->dib);
    }
    if (convert) IWICFormatConverter_Release(convert);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (factory) IWICImagingFactory_Release(factory);
    if (SUCCEEDED(hr)) CoUninitialize();
    return ok;
}

/* Release the clipboard before decoding a file or opening a window. */
bool win_pin_clipboard(win_context_t *win) {
    if (!win || win->pin_count >= WIN_MAX_PINS || !OpenClipboard(win->daemon_hwnd)) return false;
    pin_bitmap_t image = {0};
    wchar_t path[MAX_PATH] = {0};
    bool ok = read_pin_dib(&image) || read_pin_bitmap(&image);
    if (!ok) {
        HDROP drop = GetClipboardData(CF_HDROP);
        if (drop && DragQueryFileW(drop, 0, NULL, 0) < MAX_PATH) DragQueryFileW(drop, 0, path, MAX_PATH);
        if (!*path && snip_core_settings().pin_text) ok = pin_text_card(&image);
    }
    CloseClipboard();
    if (!ok && *path) ok = read_pin_file(&image, path);
    if (!ok) return false;
    size_t count = (size_t)image.w * image.h;
    for (size_t i = 0; i < count; ++i) image.pixels[i] |= 0xff000000u;
    return present_new_pin(win, 0, 0, image, true);
}

/* Toggle visibility of all floating pin windows. */
void win_pin_toggle_all(void *ctx) {
    win_context_t *win = (win_context_t *)ctx;
    win->pins_hidden = !win->pins_hidden;
    for (int32_t i = 0; i < win->pin_count; i++) {
        if (win->pin_windows[i] != NULL) {
            ShowWindow(win->pin_windows[i], win->pins_hidden ? SW_HIDE : SW_SHOWNA);
        }
    }
}

/* A capture owns one non-activating panel. Pin and scroll results instead get
 * independent windows and never dismiss a newer capture. */
enum { OCR_EDIT = 1000, OCR_COPY, OCR_TABLE, OCR_MD };

typedef struct {
    HWND hwnd, owner, edit;
    HFONT font;
    UINT dpi;
    bool dark, table, markdown;
    POINT anchor;
    size_t len;
    char text[];
} ocr_view_t;

static HWND capture_ocr;
static ATOM ocr_class;

static int ocr_px(const ocr_view_t *v, int n) {
    return MulDiv(n, v->dpi, 96);
}

static void ocr_close(ocr_view_t *v, bool copied) {
    bool attached = v->hwnd == capture_ocr;
    HWND owner = v->owner;
    DestroyWindow(v->hwnd);
    if (!attached) return;
    if (copied) snip_core_ocr_copied();
    else {
        if (IsWindowVisible(owner)) SetForegroundWindow(owner);
        snip_core_ocr_dismiss();
    }
}

/* Copy the current editable text, including corrections made after recognition.
 * A busy clipboard leaves the text in place for another attempt. */
static void ocr_copy(ocr_view_t *v) {
    int n = GetWindowTextLengthW(v->edit);
    if (n <= 0) return;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, ((size_t)n + 1) * sizeof(wchar_t));
    wchar_t *text = mem ? GlobalLock(mem) : NULL;
    if (text && !GetWindowTextW(v->edit, text, n + 1)) {
        GlobalUnlock(mem);
        text = NULL;
    }
    if (publish_text(v->hwnd, mem, text, &v->anchor)) ocr_close(v, true);
    else MessageBeep(MB_ICONWARNING);
}

/* Set tab stops at actual cell widths, in the dialog units used by EDIT. */
static int ocr_tabs(ocr_view_t *v, const wchar_t *text) {
    int widths[64] = {0}, columns = 0, col = 0;
    SIZE alphabet = {0};
    HDC dc = GetDC(v->hwnd);
    HGDIOBJ old = SelectObject(dc, v->font);
    GetTextExtentPoint32W(dc, L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz", 52, &alphabet);
    for (const wchar_t *s = text; *s;) {
        const wchar_t *end = s + wcscspn(s, L"\t\r\n");
        if (col < 64 && end > s) {
            SIZE size = {0};
            GetTextExtentPoint32W(dc, s, (int)(end - s), &size);
            widths[col] = max(widths[col], min(size.cx, 32000));
            columns = max(columns, col + 1);
        }
        if (!*end) break;
        col = *end == '\t' ? col + 1 : 0;
        s = end + 1;
    }
    SelectObject(dc, old);
    ReleaseDC(v->hwnd, dc);
    int unit = max(1, (alphabet.cx / 26 + 1) / 2), x = 0;
    for (int i = 0; i < columns; ++i) {
        x += widths[i] + ocr_px(v, 16);
        widths[i] = (x * 4 + unit - 1) / unit;
    }
    SendMessageW(v->edit, EM_SETTABSTOPS, columns, (LPARAM)widths);
    return x;
}

static void ocr_layout(ocr_view_t *v) {
    RECT r;
    GetClientRect(v->hwnd, &r);
    int gap = ocr_px(v, 8), bar = ocr_px(v, 44), bh = ocr_px(v, 26);
    int x = r.right, y = r.bottom - (bar + bh) / 2;
    int w = max(1, min(ocr_px(v, 84), (r.right - 5 * gap) / 4));
    const int width[] = { w, min(ocr_px(v, 72), w), min(ocr_px(v, 104), w + gap) };
    const int ids[] = { OCR_COPY, OCR_TABLE, OCR_MD };
    for (size_t i = 0; i < ARRAYSIZE(ids); i++) {
        HWND button = GetDlgItem(v->hwnd, ids[i]);
        if (!button) continue;
        x -= gap + width[i];
        MoveWindow(button, x, y, width[i], bh, TRUE);
    }
    if (v->edit) MoveWindow(v->edit, gap, gap, max(1, r.right - gap - 1), max(1, r.bottom - bar - gap), TRUE);
}

/* Recreate only the edit control to switch between wrapping and a scrollable
 * table. Convert the core's LF to CRLF once for Win32. */
static int ocr_edit(ocr_view_t *v, bool table, bool markdown) {
    const char *src = v->text;
    char *md = NULL;
    size_t len = v->len;
    if (markdown) {
        size_t capacity = len * 6 + 128;
        md = malloc(capacity);
        if (md) len = snip_core_ocr_to_markdown(src, len, md, capacity);
        if (!md || !len) {
            free(md);
            return -1;
        }
        src = md;
    }
    wchar_t *text = malloc((len * 2 + 1) * sizeof(wchar_t));
    int count = text ? MultiByteToWideChar(CP_UTF8, 0, src, (int)len, text, (int)len) : 0;
    free(md);
    if (!text || (!count && len)) {
        free(text);
        return -1;
    }
    int n = count;
    for (int i = 0; i < count; ++i)
        if (text[i] == L'\n' && (!i || text[i - 1] != L'\r')) ++n;
    text[n] = 0;
    while (count) {
        wchar_t ch = text[--count];
        text[--n] = ch == L'\t' && !table ? L' ' : ch;
        if (ch == L'\n' && (!count || text[count - 1] != L'\r')) text[--n] = L'\r';
    }
    DWORD style = WS_CHILD | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | ES_NOHIDESEL;
    if (table) style |= WS_HSCROLL | ES_AUTOHSCROLL;
    HWND edit = CreateWindowExW(0, L"EDIT", NULL, style, 0, 0, 1, 1, v->hwnd,
                                (HMENU)(INT_PTR)OCR_EDIT, GetModuleHandleW(NULL), NULL);
    if (!edit) {
        free(text);
        return -1;
    }
    if (v->dark) SetWindowTheme(edit, L"DarkMode_Explorer", NULL);
    SendMessageW(edit, WM_SETFONT, (WPARAM)v->font, FALSE);
    SendMessageW(edit, EM_SETLIMITTEXT, 0, 0);
    if (!SetWindowTextW(edit, text)) {
        free(text);
        DestroyWindow(edit);
        return -1;
    }
    if (v->edit) DestroyWindow(v->edit);
    v->edit = edit;
    v->table = table;
    v->markdown = markdown;
    int width = table && !markdown ? ocr_tabs(v, text) : 0;
    free(text);
    HWND mark = GetDlgItem(v->hwnd, OCR_MD);
    if (mark) ShowWindow(mark, table ? SW_SHOWNA : SW_HIDE);
    ocr_layout(v);
    ShowWindow(edit, SW_SHOWNA);
    RedrawWindow(v->hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN);
    return width;
}

/* A side's free rectangle after reserving a gap around the obstacle. */
static RECT ocr_room(RECT bounds, RECT obstacle, int side, int gap) {
    switch (side) {
        case 0: bounds.left = max(bounds.left, obstacle.right + gap); break;
        case 1: bounds.right = min(bounds.right, obstacle.left - gap); break;
        case 2: bounds.top = max(bounds.top, obstacle.bottom + gap); break;
        case 3: bounds.bottom = min(bounds.bottom, obstacle.top - gap); break;
    }
    return bounds;
}

/* Prefer right, then left. A short selection's toolbar can extend past its
 * edge. Fit above or below the toolbar before covering any selected pixels. */
static RECT ocr_position(const win_display_slot_t *slot, RECT box, int w, int h, int gap, int least, int min_h) {
    RECT work = slot->monitor_rect;
    InflateRect(&work, -gap, -gap);
    RECT bar = {0}, badge = {0};
    const int layers[] = {SNIP_LAYER_TOOLBAR, SNIP_LAYER_PROPBAR, SNIP_LAYER_SIZE_BADGE};
    for (int i = 0; i < 3; ++i) {
        const win_layer_t *layer = &slot->layers[layers[i]];
        if (!layer->visible) continue;
        snip_rect_t f = layer->frame;
        RECT r = {f.left, f.top, f.right, f.bottom};
        OffsetRect(&r, slot->monitor_rect.left, slot->monitor_rect.top);
        if (layers[i] == SNIP_LAYER_SIZE_BADGE) badge = r;
        else UnionRect(&bar, &bar, &r);
    }
    bool has_bar = !IsRectEmpty(&bar), has_badge = !IsRectEmpty(&badge);
    w = min(w, work.right - work.left);
    h = min(h, work.bottom - work.top);
    for (int side = 0; side <= 5; ++side) {
        RECT space = ocr_room(work, box, side, gap);
        /* If the whole selection fills the screen, shorten the edit area
         * before covering a command or the dimensions label. */
        int limit = side == 5 ? 8 * gap : min_h;
        int min_w = side == 5 ? 28 * gap : least;
        for (int cut = 4; cut >= (has_bar ? 0 : 4); --cut) {
            RECT strip = ocr_room(space, bar, cut, gap);
            for (int edge = 4; edge >= (has_badge ? 0 : 4); --edge) {
                RECT area = ocr_room(strip, badge, edge, gap);
                int width = min(w, area.right - area.left), height = min(h, area.bottom - area.top);
                if (width < min(w, min_w) || height < min(h, limit)) continue;
                int x = side == 1 || side >= 4 ? area.right - width : box.left;
                int y = side == 3 ? area.bottom - height : box.top;
                x = min(area.right - width, max(area.left, x));
                y = min(area.bottom - height, max(area.top, y));
                RECT result = {x, y, x + width, y + height}, part;
                if (has_bar && IntersectRect(&part, &result, &bar)) continue;
                if (has_badge && IntersectRect(&part, &result, &badge)) continue;
                return result;
            }
        }
    }
    return (RECT){work.right - w, work.top, work.right, work.top + h};
}

static void ocr_font(ocr_view_t *v, UINT dpi) {
    HFONT font = CreateFontW(-MulDiv(14, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH, win_ui_face());
    v->dpi = dpi;
    if (!font) return;
    if (v->edit) SendMessageW(v->edit, WM_SETFONT, (WPARAM)font, FALSE);
    if (v->font) DeleteObject(v->font);
    v->font = font;
}

static LRESULT CALLBACK ocr_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ocr_view_t *v = (ocr_view_t *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!v) return DefWindowProcW(hwnd, msg, wp, lp);
    COLORREF bg = v->dark ? RGB(34, 34, 34) : RGB(255, 255, 255);
    COLORREF ink = v->dark ? RGB(241, 241, 241) : RGB(33, 33, 33);
    COLORREF bar = v->dark ? RGB(44, 44, 44) : RGB(243, 243, 243);
    switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_CTLCOLOREDIT:
            SetTextColor((HDC)wp, ink);
            SetBkColor((HDC)wp, bg);
            SetDCBrushColor((HDC)wp, bg);
            return (LRESULT)GetStockObject(DC_BRUSH);
        case WM_DRAWITEM: {
            DRAWITEMSTRUCT *d = (DRAWITEMSTRUCT *)lp;
            bool on = (d->CtlID == OCR_TABLE && v->table) || (d->CtlID == OCR_MD && v->markdown);
            bool pressed = (d->itemState & ODS_SELECTED) != 0;
            bool copy = d->CtlID == OCR_COPY && !(d->itemState & ODS_DISABLED);
            HDC dc = d->hDC;
            RECT r = d->rcItem;
            int saved = SaveDC(dc);
            SetDCBrushColor(dc, bar);
            FillRect(dc, &r, GetStockObject(DC_BRUSH));
            COLORREF accent = v->dark ? RGB(93, 169, 244) : RGB(0, 103, 192);
            SetDCBrushColor(dc, pressed ? (v->dark ? RGB(92, 92, 92) : RGB(203, 217, 229)) :
                                copy ? accent : on ? (v->dark ? RGB(37, 78, 110) : RGB(210, 234, 252)) : bg);
            SelectObject(dc, GetStockObject(DC_BRUSH));
            SelectObject(dc, GetStockObject(NULL_PEN));
            int radius = ocr_px(v, 8);
            RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
            SelectObject(dc, v->font);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, copy && !pressed ? (v->dark ? RGB(12, 20, 26) : RGB(255, 255, 255)) : ink);
            wchar_t label[32];
            GetWindowTextW(d->hwndItem, label, ARRAYSIZE(label));
            DrawTextW(dc, label, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            RestoreDC(dc, saved);
            return TRUE;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT r;
            GetClientRect(hwnd, &r);
            SetDCBrushColor(dc, bg);
            FillRect(dc, &r, GetStockObject(DC_BRUSH));
            r.top = r.bottom - ocr_px(v, 44);
            SetDCBrushColor(dc, bar);
            FillRect(dc, &r, GetStockObject(DC_BRUSH));
            if (!v->len) {
                HGDIOBJ old = SelectObject(dc, v->font);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, ink);
                r.left += ocr_px(v, 10);
                r.right -= ocr_px(v, 100);
                win_label_t text;
                DrawTextW(dc, win_label(text, "No text was recognized."), -1, &r,
                          DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS);
                SelectObject(dc, old);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SETCURSOR:
            /* Keep the capture owner's tool cursor out of the native EDIT
             * and its scrollbars. A detached result keeps window resize cursors. */
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursorW(NULL, (HWND)wp == v->edit ? IDC_IBEAM : IDC_ARROW));
                return TRUE;
            }
            if (v->owner) {
                SetCursor(LoadCursorW(NULL, LOWORD(lp) == HTCAPTION ? IDC_SIZEALL : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_NCHITTEST:
            if (v->owner && v->len) {
                POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)};
                ScreenToClient(hwnd, &p);
                RECT r;
                GetClientRect(hwnd, &r);
                if (p.y >= r.bottom - ocr_px(v, 44) &&
                    ChildWindowFromPointEx(hwnd, p, CWP_SKIPINVISIBLE) == hwnd) return HTCAPTION;
            }
            break;
        case WM_SIZE: ocr_layout(v); return 0;
        case WM_DPICHANGED: {
            RECT *r = (RECT *)lp;
            ocr_font(v, HIWORD(wp));
            SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == OCR_EDIT && HIWORD(wp) == EN_CHANGE) {
                EnableWindow(GetDlgItem(hwnd, OCR_COPY), GetWindowTextLengthW((HWND)lp) != 0);
                return 0;
            }
            if (HIWORD(wp) != BN_CLICKED) break;
            switch (LOWORD(wp)) {
                case OCR_COPY: ocr_copy(v); return 0;
                case OCR_TABLE: ocr_edit(v, !v->table, false); return 0;
                case OCR_MD: ocr_edit(v, true, !v->markdown); return 0;
            }
            break;
        case WM_CLOSE: ocr_close(v, false); return 0;
        case WM_NCDESTROY:
            if (capture_ocr == hwnd) capture_ocr = NULL;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            if (v->font) DeleteObject(v->font);
            free(v);
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* Scope accelerators to the active capture or its own OCR controls. */
bool win_ocr_key(MSG *msg) {
    if (msg->message != WM_KEYDOWN || !ocr_class) return false;
    HWND root = GetAncestor(msg->hwnd, GA_ROOT);
    HWND panel = root;
    if (capture_ocr && root) {
        HWND owner = GetWindow(capture_ocr, GW_OWNER);
        /* Keyboard focus can remain on the first overlay after a monitor change. */
        if (owner && GetClassLongPtrW(root, GCW_ATOM) == GetClassLongPtrW(owner, GCW_ATOM)) panel = capture_ocr;
    }
    if (!panel || GetClassLongPtrW(panel, GCW_ATOM) != ocr_class) return false;
    ocr_view_t *v = (ocr_view_t *)GetWindowLongPtrW(panel, GWLP_USERDATA);
    if (!v) return false;
    bool ctrl = GetKeyState(VK_CONTROL) < 0;
    if (msg->wParam == VK_ESCAPE) ocr_close(v, false);
    else if (msg->wParam == VK_RETURN && ctrl) ocr_copy(v);
    else if (msg->wParam == 'A' && ctrl && msg->hwnd == v->edit) SendMessageW(v->edit, EM_SETSEL, 0, -1);
    else if (msg->wParam == VK_TAB && GetDlgItem(panel, OCR_TABLE)) {
        if (!(msg->lParam & (1u << 30))) ocr_edit(v, true, v->table && !v->markdown);
    } else return false;
    return true;
}

static void ocr_open(win_context_t *win, win_display_slot_t *slot, snip_rect_t region, const char *text, size_t len) {
    if (!win || !text || len > 16 * 1024 * 1024) return;
    if (!ocr_class) {
        WNDCLASSEXW wc = { .cbSize = sizeof(wc), .style = CS_DROPSHADOW, .lpfnWndProc = ocr_wnd_proc,
                          .hInstance = win->instance, .hCursor = LoadCursorW(NULL, IDC_ARROW),
                          .lpszClassName = L"zut.ocr" };
        ocr_class = RegisterClassExW(&wc);
        if (!ocr_class) return;
    }
    HWND owner = slot ? slot->overlay_hwnd : NULL;
    win_label_t label;
    const wchar_t *title = win_label(label, "Recognized Text");
    UINT dpi = owner ? GetDpiForWindow(owner) : GetDpiForSystem();
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | (owner ? WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE : 0),
        MAKEINTATOM(ocr_class), title, WS_CLIPCHILDREN | (owner ? WS_POPUP : WS_OVERLAPPEDWINDOW),
        owner ? slot->monitor_rect.left : CW_USEDEFAULT, owner ? slot->monitor_rect.top : CW_USEDEFAULT,
        MulDiv(520, dpi, 96), MulDiv(340, dpi, 96), owner, NULL, win->instance, NULL);
    if (!hwnd) return;
    ocr_view_t *v = calloc(1, sizeof(*v) + len + 1);
    if (!v) {
        DestroyWindow(hwnd);
        return;
    }
    v->hwnd = hwnd;
    v->owner = owner;
    v->anchor = ocr_anchor;
    v->dark = snip_core_is_dark_theme();
    v->len = len;
    memcpy(v->text, text, len);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)v);
    ocr_font(v, dpi);
    int round = 2, dark = v->dark;
    DwmSetWindowAttribute(hwnd, 33, &round, sizeof(round));
    DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
    int gap = ocr_px(v, 8), least = ocr_px(v, 340), width = least;
    {
        bool table = memchr(text, '\t', len) != NULL;
        const char *labels[] = {"Copy", "Table", "Markdown"};
        for (int i = 0; i < (table ? 3 : 1); i++) {
            HWND button = CreateWindowExW(0, L"BUTTON", win_label(label, labels[i]), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                0, 0, 1, 1, hwnd, (HMENU)(INT_PTR)(OCR_COPY + i), win->instance, NULL);
            if (!button) {
                DestroyWindow(hwnd);
                return;
            }
        }
        int columns = ocr_edit(v, table, false);
        if (columns < 0) {
            DestroyWindow(hwnd);
            return;
        }
        width = max(least, min(ocr_px(v, 680), columns + ocr_px(v, 40)));
        if (!len) EnableWindow(GetDlgItem(hwnd, OCR_COPY), FALSE);
    }
    if (owner) {
        RECT box = {region.left, region.top, region.right, region.bottom};
        OffsetRect(&box, slot->monitor_rect.left, slot->monitor_rect.top);
        int height = max(ocr_px(v, 220), box.bottom - box.top);
        RECT pos = ocr_position(slot, box, width, height, gap, least, ocr_px(v, 220));
        capture_ocr = hwnd;
        SetWindowPos(hwnd, HWND_TOPMOST, pos.left, pos.top, pos.right - pos.left, pos.bottom - pos.top,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else {
        ShowWindow(hwnd, SW_SHOW);
        SetFocus(v->edit);
    }
}

void win_ocr_panel(void *ctx, int32_t display, snip_rect_t region, const char *text, size_t len) {
    if (capture_ocr) DestroyWindow(capture_ocr);
    win_context_t *win = ctx;
    if (!text || !win || display < 0 || display >= win->display_count || !win->slots[display].overlay_hwnd) return;
    if (len || win->ocr_delivering) ocr_open(win, &win->slots[display], region, text, len);
}

void win_ocr_show_result(void *ctx, const char *text, size_t len) {
    if (len) ocr_open(ctx, NULL, (snip_rect_t){0}, text, len);
}

/* The guide is outside the selected rectangle. Only the control panel receives
 * input; wheel events continue to reach the original application. */
static struct {
    win_context_t *win;
    HWND guide, preview, panel, target;
    DWORD pid;
    snip_long_bar_t bar;
    snip_rect_t region;
    int32_t display;
    RECT area;
    int w, h, thumb_w, thumb_h, quiet, previous, misses;
    POINT auto_pt;
    ULONGLONG last_step_ms, last_growth_ms;
    HDC dc;
    HBITMAP dib;
    uint32_t *pixels, *scratch;
    bool busy;
} scrolling;

static bool long_grab(void) {
    HDC screen = GetDC(NULL);
    if (!screen) return false;
    bool ok = BitBlt(scrolling.dc, 0, 0, scrolling.w, scrolling.h, screen,
                     scrolling.area.left, scrolling.area.top, SRCCOPY) != FALSE;
    ReleaseDC(NULL, screen);
    if (!ok || !GdiFlush()) return false;
    size_t count = (size_t)scrolling.w * scrolling.h;
    for (size_t i = 0; i < count; i++) scrolling.pixels[i] |= 0xff000000;
    return true;
}

static void long_hotkeys(bool enable) {
    HWND panel = scrolling.panel;
    if (!panel) return;
    if (enable) {
        RegisterHotKey(panel, SNIP_LONG_CANCEL, MOD_NOREPEAT, VK_ESCAPE);
        RegisterHotKey(panel, SNIP_LONG_COPY, MOD_NOREPEAT, VK_RETURN);
        RegisterHotKey(panel, SNIP_LONG_SAVE, MOD_NOREPEAT | MOD_CONTROL, 'S');
    } else {
        UnregisterHotKey(panel, SNIP_LONG_CANCEL);
        UnregisterHotKey(panel, SNIP_LONG_COPY);
        UnregisterHotKey(panel, SNIP_LONG_SAVE);
    }
}

bool win_long_active(void) {
    return scrolling.panel != NULL;
}

void win_long_cancel(void) {
    if (scrolling.busy) return;
    scrolling.busy = true;
    long_hotkeys(false);
    if (scrolling.panel) DestroyWindow(scrolling.panel);
    if (scrolling.guide) DestroyWindow(scrolling.guide);
    if (scrolling.preview) DestroyWindow(scrolling.preview);
    if (scrolling.dc) DeleteDC(scrolling.dc);
    if (scrolling.dib) DeleteObject(scrolling.dib);
    free(scrolling.scratch);
    snip_core_stitch_cancel();
    win_pin_set_borders_hidden(scrolling.win, false);
    memset(&scrolling, 0, sizeof(scrolling));
}

static void long_stop_auto(void) {
    if (scrolling.panel) {
        KillTimer(scrolling.panel, 2);
        KillTimer(scrolling.panel, 3);
    }
    if (scrolling.bar.automatic == 2) scrolling.bar.automatic = 1;
}

static bool long_begin_auto(void) {
    HWND panel = scrolling.panel;
    if (!panel || !scrolling.target || !IsWindow(scrolling.target)) return false;
    RECT r = scrolling.area;
    int pad_x = max(16, scrolling.w / 6);
    int pad_y = max(16, scrolling.h / 6);
    POINT pt = {r.left + scrolling.w / 2, r.top + scrolling.h / 2};
    POINT cur;
    if (GetCursorPos(&cur) &&
        cur.x >= r.left + pad_x && cur.x <= r.right - pad_x &&
        cur.y >= r.top + pad_y && cur.y <= r.bottom - pad_y &&
        GetAncestor(WindowFromPoint(cur), GA_ROOT) == scrolling.target) {
        pt = cur;
    } else {
        SetCursorPos(pt.x, pt.y);
    }
    if (GetForegroundWindow() != scrolling.target) {
        SetForegroundWindow(scrolling.target);
    }
    if (!SetTimer(panel, 2, 120, NULL)) return false;
    scrolling.auto_pt = pt;
    scrolling.misses = 0;
    scrolling.previous = scrolling.bar.rows;
    scrolling.last_step_ms = 0;
    scrolling.last_growth_ms = GetTickCount64();
    scrolling.bar.automatic = 2;
    return true;
}

/* Resume a cancelled Save As without losing rows or grabbing the dialog itself. */
static void long_command(int id) {
    HWND panel = scrolling.panel;
    if (!panel || scrolling.busy || !id) return;
    snip_long_bar_t *bar = &scrolling.bar;
    if (id == SNIP_LONG_AUTO) {
        if (bar->automatic == 2) {
            long_stop_auto();
        } else {
            KillTimer(panel, 3);
            long_begin_auto();
        }
        InvalidateRect(panel, NULL, FALSE);
        return;
    }
    if (id == SNIP_LONG_CANCEL) {
        win_long_cancel();
        return;
    }
    scrolling.busy = true;
    long_hotkeys(false);
    long_stop_auto();
    ShowWindow(panel, SW_HIDE);
    bool ok = snip_core_stitch_finish(id - 1, scrolling.display, scrolling.region);
    scrolling.busy = false;
    if (ok) {
        win_long_cancel();
    } else {
        ShowWindow(panel, SW_SHOWNA);
        long_hotkeys(true);
    }
}

/* Adaptive OS-level wheel scrolling via SendInput (works in Chrome, Edge,
 * Electron, WeChat, PDF, Office). Immediately yields whenever the user moves
 * the pointer, clicks, or switches windows. */
static void long_step(void) {
    snip_long_bar_t *bar = &scrolling.bar;
    if (bar->automatic != 2) return;
    POINT cur;
    if (!GetCursorPos(&cur) ||
        abs(cur.x - scrolling.auto_pt.x) > 14 || abs(cur.y - scrolling.auto_pt.y) > 14 ||
        (GetAsyncKeyState(VK_LBUTTON) < 0) || (GetAsyncKeyState(VK_RBUTTON) < 0) ||
        (GetAsyncKeyState(VK_MBUTTON) < 0)) {
        long_command(SNIP_LONG_AUTO);
        return;
    }
    POINT pt = scrolling.auto_pt;
    HWND child = WindowFromPoint(pt);
    HWND root = child ? GetAncestor(child, GA_ROOT) : NULL;
    DWORD pid = 0;
    if (!child || root != scrolling.target || root != GetForegroundWindow() ||
        !GetWindowThreadProcessId(root, &pid) || pid != scrolling.pid || bar->lost || bar->full) {
        long_command(SNIP_LONG_AUTO);
        return;
    }
    ULONGLONG now = GetTickCount64();
    if (scrolling.last_step_ms) {
        ULONGLONG since_step = now - scrolling.last_step_ms;
        if (since_step < 200) return;
        /* Let smooth-scroll animations settle before dispatching the next wheel step. */
        if (now - scrolling.last_growth_ms < 110 && since_step < 520) return;
        if (bar->rows == scrolling.previous) {
            scrolling.misses++;
        } else {
            scrolling.misses = 0;
            scrolling.previous = bar->rows;
        }
        if (scrolling.misses >= 3) {
            long_command(SNIP_LONG_AUTO);
            if (bar->rows == scrolling.h) {
                bar->automatic = 3;
                InvalidateRect(scrolling.panel, NULL, FALSE);
            }
            return;
        }
    }
    int notches = scrolling.h >= 900 ? 4 : scrolling.h >= 480 ? 3 : 2;
    INPUT input = {0};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = MOUSEEVENTF_WHEEL;
    input.mi.mouseData = (DWORD)(-notches * WHEEL_DELTA);
    if (!SendInput(1, &input, sizeof(input))) {
        if (!PostMessageW(child, WM_MOUSEWHEEL, MAKEWPARAM(0, (SHORT)(-notches * WHEEL_DELTA)), MAKELPARAM(pt.x, pt.y))) {
            long_command(SNIP_LONG_AUTO);
            if (bar->rows == scrolling.h) {
                bar->automatic = 3;
                InvalidateRect(scrolling.panel, NULL, FALSE);
            }
            return;
        }
    }
    scrolling.last_step_ms = now;
}

/* Refresh only after a successful read. Back off while the page is still. */
static void long_tick(void) {
    snip_long_bar_t old = scrolling.bar;
    if (old.full || !long_grab()) return;
    snip_core_stitch_feed(scrolling.pixels, scrolling.w);
    snip_long_bar_t *bar = &scrolling.bar;
    snip_core_stitch_bar(bar, -1, -1, NULL);
    if (bar->rows > old.rows) {
        scrolling.last_growth_ms = GetTickCount64();
        if (bar->automatic == 1) KillTimer(scrolling.panel, 3);
    }
    if (old.rows == bar->rows && old.position == bar->position && old.lost == bar->lost && old.full == bar->full) {
        if (++scrolling.quiet == 16) SetTimer(scrolling.panel, 1, 100, NULL);
        return;
    }
    if (scrolling.quiet >= 16) SetTimer(scrolling.panel, 1, 25, NULL);
    scrolling.quiet = 0;
    if (bar->full) KillTimer(scrolling.panel, 1);
    InvalidateRect(scrolling.panel, NULL, FALSE);
    if (scrolling.preview) InvalidateRect(scrolling.preview, NULL, FALSE);
}

static LRESULT CALLBACK long_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    snip_long_bar_t *bar = &scrolling.bar;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (hwnd == scrolling.guide) {
            SetDCBrushColor(dc, RGB(26, 140, 255));
            FillRect(dc, &ps.rcPaint, GetStockObject(DC_BRUSH));
        } else if (!scrolling.busy && scrolling.scratch) {
            int w = bar->width, h = bar->height;
            if (hwnd == scrolling.preview) {
                w = scrolling.thumb_w;
                h = scrolling.thumb_h;
                snip_core_stitch_preview(scrolling.scratch, w, h);
            } else {
                snip_core_stitch_bar(bar, -1, -1, scrolling.scratch);
            }
            BITMAPINFO info = {0};
            info.bmiHeader = (BITMAPINFOHEADER){sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
            SetDIBitsToDevice(dc, 0, 0, w, h, 0, 0, 0, h, scrolling.scratch, &info, DIB_RGB_COLORS);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_NCHITTEST && hwnd != scrolling.panel) return HTTRANSPARENT;
    if (hwnd != scrolling.panel || scrolling.busy) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
    case WM_TIMER:
        if (wp == 1) long_tick();
        if (wp == 2) long_step();
        if (wp == 3) {
            KillTimer(hwnd, 3);
            if (bar->automatic == 1 && !scrolling.busy && !bar->lost && !bar->full) {
                if (long_begin_auto()) InvalidateRect(hwnd, NULL, FALSE);
            }
        }
        return 0;
    case WM_HOTKEY:
        long_command((int)wp);
        return 0;
    case WM_CLOSE:
    case WM_DISPLAYCHANGE:
        win_long_cancel();
        return 0;
    case WM_MOUSELEAVE:
    case WM_CAPTURECHANGED:
        if (msg == WM_CAPTURECHANGED) bar->down = 0;
        bar->hover = 0;
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_MOUSEMOVE: {
        int hit = snip_core_stitch_bar(bar, (short)LOWORD(lp), (short)HIWORD(lp), NULL);
        if (hit != bar->hover || msg != WM_MOUSEMOVE) {
            bar->hover = hit;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        if (msg == WM_LBUTTONDOWN && hit) {
            bar->down = hit;
            SetCapture(hwnd);
        } else if (msg == WM_LBUTTONUP) {
            int down = bar->down;
            bar->down = 0;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (hit && down == hit) long_command(hit);
        } else if (msg == WM_MOUSEMOVE) {
            TRACKMOUSEEVENT track = { sizeof(track), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&track);
        }
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static HWND long_window(win_context_t *win, int x, int y, int w, int h, DWORD style) {
    return CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | style,
                           L"zut.long_bar", L"", WS_POPUP, x, y, w, h,
                           NULL, NULL, win->instance, NULL);
}

void win_long_capture_start(void *ctx, int32_t display_index, snip_rect_t region) {
    win_context_t *win = ctx;
    if (!win || scrolling.busy || display_index < 0 || display_index >= win->captured_count) return;
    if (scrolling.panel) win_long_cancel();
    win_display_slot_t *slot = &win->slots[display_index];
    RECT m = slot->monitor_rect;
    RECT r = {m.left + region.left, m.top + region.top, m.left + region.right, m.top + region.bottom};
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w < 16 || h < 16 || r.left < m.left || r.top < m.top || r.right > m.right || r.bottom > m.bottom) return;
    scrolling.win = win;
    scrolling.area = r;
    scrolling.w = w;
    scrolling.h = h;
    scrolling.region = region;
    scrolling.display = display_index;
    win_pin_set_borders_hidden(win, true);
    BITMAPINFO info = {0};
    info.bmiHeader = (BITMAPINFOHEADER){sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    scrolling.dib = CreateDIBSection(NULL, &info, DIB_RGB_COLORS, (void **)&scrolling.pixels, NULL, 0);
    scrolling.dc = CreateCompatibleDC(NULL);
    DwmFlush();
    if (!scrolling.dib || !scrolling.dc || !SelectObject(scrolling.dc, scrolling.dib) ||
        !long_grab() || !snip_core_stitch_begin(w, h, scrolling.pixels, w)) goto fail;

    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.hInstance = win->instance;
    wc.lpfnWndProc = long_proc;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = L"zut.long_bar";
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) goto fail;

    POINT center = {r.left + w / 2, r.top + h / 2};
    HWND target = GetAncestor(WindowFromPoint(center), GA_ROOT);
    if (target && GetWindowThreadProcessId(target, &scrolling.pid) && scrolling.pid != GetCurrentProcessId()) {
        scrolling.target = target;
        scrolling.bar.automatic = 1;
    }
    snip_long_bar_t *bar = &scrolling.bar;
    bar->scale = min(slot->scale_factor, (m.right - m.left) / 432.f);
    snip_core_stitch_bar(bar, -1, -1, NULL);
    int gap = max(4, (int)(8 * bar->scale));
    int edge = max(2, (int)(2 * bar->scale));
    int bx = max(m.left, min(r.right - bar->width, m.right - bar->width));
    int by = r.bottom + gap;
    if (by + bar->height > m.bottom) by = r.top - gap - bar->height;
    if (by < m.top) {
        by = max(m.top, min(m.bottom - bar->height, r.bottom - bar->height - gap));
        if (r.right + gap + bar->width <= m.right) bx = r.right + gap;
        else if (r.left - gap - bar->width >= m.left) bx = r.left - gap - bar->width;
    }
    scrolling.panel = long_window(win, bx, by, bar->width, bar->height, WS_EX_LAYERED);
    if (!scrolling.panel || !SetLayeredWindowAttributes(scrolling.panel, 0, 255, LWA_ALPHA)) goto fail;
    RECT rect = {bx, by, bx + bar->width, by + bar->height}, overlap;
    if (IntersectRect(&overlap, &r, &rect)) SetWindowDisplayAffinity(scrolling.panel, WDA_EXCLUDEFROMCAPTURE);
    scrolling.guide = long_window(win, r.left - edge, r.top - edge, w + 2 * edge, h + 2 * edge,
                                  WS_EX_LAYERED | WS_EX_TRANSPARENT);
    if (!scrolling.guide) goto fail;
    HRGN frame = CreateRectRgn(0, 0, w + 2 * edge, h + 2 * edge);
    HRGN inner = CreateRectRgn(edge, edge, w + edge, h + edge);
    bool framed = frame && inner && CombineRgn(frame, frame, inner, RGN_DIFF) != ERROR &&
                  SetWindowRgn(scrolling.guide, frame, FALSE);
    if (inner) DeleteObject(inner);
    if (!framed && frame) DeleteObject(frame);
    if (!framed || !SetLayeredWindowAttributes(scrolling.guide, 0, 255, LWA_ALPHA)) goto fail;

    int tw = min((int)(132 * bar->scale), max(m.right - r.right, r.left - m.left) - 2 * gap);
    int tx = r.right + gap + tw <= m.right ? r.right + gap : r.left - gap - tw;
    RECT strip = {tx, r.top, tx + tw, r.bottom};
    if (tw >= 48 && h >= 48 && !IntersectRect(&overlap, &strip, &rect)) {
        scrolling.preview = long_window(win, tx, r.top, tw, h, WS_EX_TRANSPARENT);
        scrolling.thumb_w = tw;
        scrolling.thumb_h = h;
    }
    size_t size = max((size_t)bar->width * bar->height, (size_t)scrolling.thumb_w * scrolling.thumb_h);
    scrolling.scratch = malloc(size * sizeof(uint32_t));
    if (!scrolling.scratch || !SetTimer(scrolling.panel, 1, 25, NULL)) goto fail;
    ShowWindow(scrolling.guide, SW_SHOWNA);
    if (scrolling.preview) ShowWindow(scrolling.preview, SW_SHOWNA);
    ShowWindow(scrolling.panel, SW_SHOWNA);
    long_hotkeys(true);
    if (scrolling.target && scrolling.bar.automatic == 1) {
        SetTimer(scrolling.panel, 3, 300, NULL);
    }
    return;
fail:
    win_long_cancel();
}

/* Thin Win32 canvas host for the shared custom-drawn Preferences UI + 320ms ink ripple. */
#define PREFS_RIPPLE_TIMER_ID 91

typedef struct {
    win_context_t *win;
    HBITMAP dib;
    HDC surface;
    uint32_t *pixels;
    int32_t w;
    int32_t h;
    bool timer_running;
    HWND apps;
    WNDPROC edit_proc;
    HFONT apps_font;
    UINT apps_dpi;
    HWND tr_edits[3];
    WNDPROC tr_procs[3];
    int32_t last_tr_preset;
} win_prefs_canvas_t;

static win_prefs_canvas_t g_prefs;

/* Monotonic timestamp in milliseconds using QPC for smooth 320ms ripple animation. */
static double win_prefs_now_ms(void) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_prefs.win != NULL && g_prefs.win->qpc_freq.QuadPart > 0) {
        return ((double)now.QuadPart * 1000.0) / (double)g_prefs.win->qpc_freq.QuadPart;
    }
    return (double)GetTickCount64();
}

/* Use the native folder browser and apply a changed selection immediately. */
static void choose_directory(uint32_t action) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    BROWSEINFOW info = {0};
    info.hwndOwner = g_prefs.win->prefs_hwnd;
    info.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    PIDLIST_ABSOLUTE folder = SHBrowseForFolderW(&info);
    if (folder) {
        wchar_t path[MAX_PATH];
        char utf8[MAX_PATH * 3];
        if (SHGetPathFromIDListW(folder, path) &&
            WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, sizeof(utf8), NULL, NULL)) {
            if (action == 11) {
                if (!win_use_config_directory(path)) {
                    win_label_t text;
                    MessageBoxW(info.hwndOwner, win_label(text,
                                "Could not change the configuration folder. The original file was kept."),
                                L"zut", MB_OK | MB_ICONWARNING);
                }
            } else snip_core_set_output_dir(action == 10, utf8);
        }
        CoTaskMemFree(folder);
    }
    if (SUCCEEDED(hr)) CoUninitialize();
}

/* Let the native edit handle IME, selection, clipboard and horizontal scrolling. */
static void apps_reset(void) {
    WCHAR value[1024];
    if (g_prefs.apps && MultiByteToWideChar(CP_UTF8, 0, snip_core_block_apps(), -1, value, ARRAYSIZE(value)))
        SetWindowTextW(g_prefs.apps, value);
}

static void apps_apply(void) {
    WCHAR value[1024];
    char text[1024];
    if (!g_prefs.apps) return;
    GetWindowTextW(g_prefs.apps, value, ARRAYSIZE(value));
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, text, sizeof(text), NULL, NULL) ||
        !snip_core_set_block_apps(text)) {
        MessageBeep(MB_ICONWARNING);
        SetFocus(g_prefs.apps);
        return;
    }
    apps_reset();
    win_apply_preferences();
    SetFocus(GetParent(g_prefs.apps));
}

static LRESULT CALLBACK apps_edit_proc(HWND hwnd, UINT msg, WPARAM key, LPARAM data) {
    if (msg == WM_SETFOCUS) {
        snip_core_prefs_blur();
        InvalidateRect(GetParent(hwnd), NULL, FALSE);
    } else if (msg == WM_CHAR) {
        if (key == 1) return SendMessageW(hwnd, EM_SETSEL, 0, -1);
        if (key == VK_RETURN) {
            apps_apply();
            return 0;
        }
        if (key == VK_ESCAPE) {
            apps_reset();
            SetFocus(GetParent(hwnd));
            return 0;
        }
    }
    return CallWindowProcW(g_prefs.edit_proc, hwnd, msg, key, data);
}

static void apps_layout(HWND parent, UINT dpi) {
    snip_rect_t r = snip_core_prefs_apps_rect();
    if (r.right <= r.left) {
        if (g_prefs.apps) {
            DestroyWindow(g_prefs.apps);
            DeleteObject(g_prefs.apps_font);
            g_prefs.apps = NULL;
            g_prefs.apps_font = NULL;
        }
        return;
    }
    if (!g_prefs.apps) {
        g_prefs.apps = CreateWindowExW(0, L"EDIT", NULL, WS_CHILD | ES_AUTOHSCROLL, 0, 0, 0, 0,
                                       parent, NULL, GetModuleHandleW(NULL), NULL);
        if (!g_prefs.apps) return;
        g_prefs.edit_proc = (WNDPROC)SetWindowLongPtrW(g_prefs.apps, GWLP_WNDPROC, (LONG_PTR)apps_edit_proc);
        SendMessageW(g_prefs.apps, EM_SETLIMITTEXT, 1023, 0);
        apps_reset();
    }
    if (!g_prefs.apps_font || g_prefs.apps_dpi != dpi) {
        HFONT font = CreateFontW(-MulDiv(14, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        SendMessageW(g_prefs.apps, WM_SETFONT, (WPARAM)font, FALSE);
        DeleteObject(g_prefs.apps_font);
        g_prefs.apps_font = font;
        g_prefs.apps_dpi = dpi;
    }
    int pad = MulDiv(8, dpi, 96), h = MulDiv(20, dpi, 96);
    SetWindowPos(g_prefs.apps, NULL, r.left + pad, (r.top + r.bottom - h) / 2, r.right - r.left - 2 * pad, h,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void tr_reset(void) {
    snip_translate_config_t cfg = snip_core_translate_config();
    g_prefs.last_tr_preset = cfg.preset;
    const char *vals[3] = { cfg.url ? cfg.url : "", cfg.model ? cfg.model : "", cfg.api_key ? cfg.api_key : "" };
    WCHAR wbuf[512];
    for (int i = 0; i < 3; ++i) {
        if (!g_prefs.tr_edits[i]) continue;
        if (MultiByteToWideChar(CP_UTF8, 0, vals[i], -1, wbuf, ARRAYSIZE(wbuf)))
            SetWindowTextW(g_prefs.tr_edits[i], wbuf);
    }
}

static bool tr_apply(bool notify) {
    if (!g_prefs.tr_edits[0] || !g_prefs.tr_edits[1] || !g_prefs.tr_edits[2]) return false;
    WCHAR wbuf[512];
    char u[512] = {0}, m[128] = {0}, k[512] = {0};
    GetWindowTextW(g_prefs.tr_edits[0], wbuf, ARRAYSIZE(wbuf));
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wbuf, -1, u, sizeof(u), NULL, NULL)) return false;
    GetWindowTextW(g_prefs.tr_edits[1], wbuf, ARRAYSIZE(wbuf));
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wbuf, -1, m, sizeof(m), NULL, NULL)) return false;
    GetWindowTextW(g_prefs.tr_edits[2], wbuf, ARRAYSIZE(wbuf));
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wbuf, -1, k, sizeof(k), NULL, NULL)) return false;
    if (!snip_core_set_translate_fields(u, m, k)) {
        MessageBeep(MB_ICONWARNING);
        return false;
    }
    tr_reset();
    if (notify) {
        win_label_t text;
        win_notice(win_label(text, "API settings saved"), 1600);
    }
    return true;
}

static LRESULT CALLBACK tr_edit_proc(HWND hwnd, UINT msg, WPARAM key, LPARAM data) {
    int idx = 0;
    for (int i = 0; i < 3; ++i) if (g_prefs.tr_edits[i] == hwnd) { idx = i; break; }
    if (msg == WM_SETFOCUS) {
        snip_core_prefs_blur();
        InvalidateRect(GetParent(hwnd), NULL, FALSE);
    } else if (msg == WM_CHAR) {
        if (key == 1) return SendMessageW(hwnd, EM_SETSEL, 0, -1);
        if (key == VK_TAB) {
            int next = (idx + ((GetKeyState(VK_SHIFT) < 0) ? 2 : 1)) % 3;
            if (g_prefs.tr_edits[next]) SetFocus(g_prefs.tr_edits[next]);
            return 0;
        }
        if (key == VK_RETURN) {
            if (tr_apply(true)) SetFocus(GetParent(hwnd));
            return 0;
        }
        if (key == VK_ESCAPE) {
            tr_reset();
            SetFocus(GetParent(hwnd));
            return 0;
        }
    }
    return CallWindowProcW(g_prefs.tr_procs[idx], hwnd, msg, key, data);
}

static void tr_layout(HWND parent, UINT dpi) {
    bool popup = snip_core_prefs_popup_open();
    if (!g_prefs.apps_font || g_prefs.apps_dpi != dpi) {
        HFONT font = CreateFontW(-MulDiv(14, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        if (font) {
            if (g_prefs.apps) SendMessageW(g_prefs.apps, WM_SETFONT, (WPARAM)font, FALSE);
            for (int i = 0; i < 3; ++i)
                if (g_prefs.tr_edits[i]) SendMessageW(g_prefs.tr_edits[i], WM_SETFONT, (WPARAM)font, FALSE);
            DeleteObject(g_prefs.apps_font);
            g_prefs.apps_font = font;
            g_prefs.apps_dpi = dpi;
        }
    }
    int pad = MulDiv(8, dpi, 96), h = MulDiv(20, dpi, 96);
    bool any_created = false;
    for (int i = 0; i < 3; ++i) {
        snip_rect_t r = snip_core_prefs_translate_rect(i);
        if (r.right <= r.left) {
            if (g_prefs.tr_edits[i]) {
                DestroyWindow(g_prefs.tr_edits[i]);
                g_prefs.tr_edits[i] = NULL;
                g_prefs.tr_procs[i] = NULL;
            }
            continue;
        }
        if (!g_prefs.tr_edits[i]) {
            DWORD style = WS_CHILD | ES_AUTOHSCROLL | (i == 2 ? ES_PASSWORD : 0);
            g_prefs.tr_edits[i] = CreateWindowExW(0, L"EDIT", NULL, style, 0, 0, 0, 0,
                                                  parent, NULL, GetModuleHandleW(NULL), NULL);
            if (!g_prefs.tr_edits[i]) continue;
            g_prefs.tr_procs[i] = (WNDPROC)SetWindowLongPtrW(g_prefs.tr_edits[i], GWLP_WNDPROC, (LONG_PTR)tr_edit_proc);
            SendMessageW(g_prefs.tr_edits[i], EM_SETLIMITTEXT, i == 1 ? 127 : 511, 0);
            if (g_prefs.apps_font) SendMessageW(g_prefs.tr_edits[i], WM_SETFONT, (WPARAM)g_prefs.apps_font, FALSE);
            any_created = true;
        }
        if (popup) {
            ShowWindow(g_prefs.tr_edits[i], SW_HIDE);
        } else {
            SetWindowPos(g_prefs.tr_edits[i], NULL, r.left + pad, (r.top + r.bottom - h) / 2,
                         r.right - r.left - 2 * pad, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
    }
    if (any_created) tr_reset();
}

/* Execute OS host actions triggered by Preferences canvas action buttons. */
static void win_prefs_handle_action(uint32_t act) {
    switch (act) {
        case 1:
            ShellExecuteW(NULL, L"open", L"https://github.com/MrTangLuyao/sniplite", NULL, NULL, SW_SHOWNORMAL);
            break;
        case 2: {
            wchar_t dir[MAX_PATH];
            lstrcpynW(dir, win_config_name(), MAX_PATH);
            wchar_t *slash = wcsrchr(dir, L'\\');
            if (slash) {
                slash[1] = 0;
                ShellExecuteW(NULL, L"open", dir, NULL, NULL, SW_SHOWNORMAL);
            }
            break;
        }
        case 3:
            if (*win_config_name()) ShellExecuteW(NULL, L"open", win_config_name(), NULL, NULL, SW_SHOWNORMAL);
            break;
        case 9:
        case 10:
        case 11:
            choose_directory(act);
            break;
        case 8:
        case 12:
            win_update_start(g_prefs.win, act == 12);
            break;
        case 16:
            apps_apply();
            break;
        case 17:
            apps_reset();
            break;
        case 18:
            tr_apply(true);
            break;
        case 19:
            tr_reset();
            break;
        case 20: {
            tr_apply(false);
            snip_translate_config_t tc = snip_core_translate_config();
            win_label_t text;
            if ((!tc.api_key || !*tc.api_key) && !is_local_endpoint(tc.url)) {
                win_notice(win_label(text, "Set API key in Preferences first."), 2200);
            } else {
                win_notice(win_label(text, "Testing API…"), 4000);
                win_tr_test_connection(g_prefs.win->daemon_hwnd, &tc);
            }
            break;
        }
        case 14:
        case 15:
            win_ocr_manage(g_prefs.win, act == 14);
            break;
        case 13:
            ShellExecuteW(NULL, L"open", L"https://github.com/MrTangLuyao/sniplite/releases/latest", NULL, NULL, SW_SHOWNORMAL);
            break;
        default:
            break;
    }
}

/* Ensure the top-down BGRA DIB matches client size and render one Preferences frame. */
static void win_prefs_render(HWND hwnd, HDC target_dc, bool pulse) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    int32_t w = rc.right - rc.left;
    int32_t h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    if (w != g_prefs.w || h != g_prefs.h || g_prefs.dib == NULL) {
        pulse = false;
        if (g_prefs.surface) DeleteDC(g_prefs.surface);
        g_prefs.surface = CreateCompatibleDC(target_dc);
        if (g_prefs.dib != NULL) DeleteObject(g_prefs.dib);
        BITMAPINFO bmi;
        memset(&bmi, 0, sizeof(bmi));
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        g_prefs.dib = CreateDIBSection(target_dc, &bmi, DIB_RGB_COLORS, (void **)&g_prefs.pixels, NULL, 0);
        if (g_prefs.dib && g_prefs.surface) SelectObject(g_prefs.surface, g_prefs.dib);
        g_prefs.w = w;
        g_prefs.h = h;
    }
    if (!g_prefs.surface || !g_prefs.dib || !g_prefs.pixels) return;

    static int previous_theme = -1;
    BOOL use_dark = snip_core_is_dark_theme() ? TRUE : FALSE;
    if (previous_theme != use_dark) {
        previous_theme = use_dark;
        DwmSetWindowAttribute(hwnd, 20, &use_dark, sizeof(use_dark));
    }

    UINT dpi = GetDpiForWindow(hwnd);
    float scale = (dpi > 0) ? ((float)dpi / 96.0f) : 1.0f;
    snip_rect_t dirty = { 0, 0, w, h };
    bool animating = snip_core_prefs_render(g_prefs.pixels, w, h, scale, win_prefs_now_ms(), pulse ? &dirty : NULL);

    if (!pulse) {
        apps_layout(hwnd, dpi);
        tr_layout(hwnd, dpi);
    }
    BitBlt(target_dc, dirty.left, dirty.top, dirty.right - dirty.left, dirty.bottom - dirty.top,
           g_prefs.surface, dirty.left, dirty.top, SRCCOPY);

    /* A 16ms interval can span two 15.6ms Windows timer ticks. The QPC
     * timestamp determines progress. Never change the system timer period. */
    if (animating) {
        if (!g_prefs.timer_running) {
            g_prefs.timer_running = SetTimer(hwnd, PREFS_RIPPLE_TIMER_ID, USER_TIMER_MINIMUM, NULL) != 0;
        }
    } else if (g_prefs.timer_running) {
        KillTimer(hwnd, PREFS_RIPPLE_TIMER_ID);
        g_prefs.timer_running = false;
    }
}

static const wchar_t *prefs_title(void) {
    static win_label_t text;
    return win_label(text, "zut Preferences");
}

/* Hit-test the current page, including the open popup and scroll offset. */
static void prefs_cursor(int x, int y) {
    LPCWSTR id = IDC_ARROW;
    switch (snip_core_prefs_cursor(x, y)) {
        case SNIP_CURSOR_HAND: id = IDC_HAND; break;
        case SNIP_CURSOR_TEXT: id = IDC_IBEAM; break;
        case SNIP_CURSOR_HELP: id = IDC_HELP; break;
        case SNIP_CURSOR_MOVE: id = IDC_SIZEALL; break;
        default: break;
    }
    SetCursor(LoadCursorW(NULL, id));
}

/* Use the monitor work area, not the desktop bounds. The default
 * cascaded origin can put the last controls behind the taskbar. */
static void fit_preferences(HWND hwnd, const RECT *suggested, UINT dpi) {
    RECT current;
    if (!suggested && !GetWindowRect(hwnd, &current)) return;
    const RECT *at = suggested ? suggested : &current;
    MONITORINFO info = {.cbSize = sizeof(info)};
    if (!GetMonitorInfoW(MonitorFromRect(at, MONITOR_DEFAULTTONEAREST), &info)) return;
    RECT work = info.rcWork;
    RECT r = {0, 0, MulDiv(714, dpi, 96), MulDiv(575, dpi, 96)};
    AdjustWindowRectExForDpi(&r, WS_CAPTION | WS_SYSMENU, FALSE, 0, dpi);
    int w = min(r.right - r.left, work.right - work.left);
    int h = min(r.bottom - r.top, work.bottom - work.top);
    int x = max(work.left, min(at->left, work.right - w));
    int y = max(work.top, min(at->top, work.bottom - h));
    SetWindowPos(hwnd, NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

/* Window procedure routing input & ripple animation frames to shared Zig PrefsUi. */
static LRESULT CALLBACK prefs_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_CTLCOLOREDIT: {
            bool dark = snip_core_is_dark_theme();
            HDC dc = (HDC)wparam;
            COLORREF field = dark ? RGB(47, 48, 48) : RGB(241, 241, 241);
            SetTextColor(dc, dark ? RGB(238, 239, 238) : RGB(32, 34, 33));
            SetBkColor(dc, field);
            SetDCBrushColor(dc, field);
            return (LRESULT)GetStockObject(DC_BRUSH);
        }
        case WM_SETCURSOR: {
            POINT pt;
            if (LOWORD(lparam) != HTCLIENT || !GetCursorPos(&pt) || !ScreenToClient(hwnd, &pt)) break;
            prefs_cursor(pt.x, pt.y);
            return TRUE;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            win_prefs_render(hwnd, dc, false);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_TIMER:
            if (wparam == PREFS_RIPPLE_TIMER_ID) {
                if (!g_prefs.timer_running || GetUpdateRect(hwnd, NULL, FALSE)) return 0;
                HDC dc = GetDC(hwnd);
                if (dc) {
                    win_prefs_render(hwnd, dc, true);
                    ReleaseDC(hwnd, dc);
                }
                return 0;
            }
            break;
        case WM_DPICHANGED:
            fit_preferences(hwnd, (const RECT *)lparam, HIWORD(wparam));
            return 0;
        case WM_SETTINGCHANGE:
            if (wparam == SPI_SETWORKAREA) fit_preferences(hwnd, NULL, GetDpiForWindow(hwnd));
            win_refresh_appearance();
            SetWindowTextW(hwnd, prefs_title());
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        case WM_SIZE:
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        case WM_MOUSEMOVE: {
            int32_t x = (int32_t)(short)LOWORD(lparam);
            int32_t y = (int32_t)(short)HIWORD(lparam);
            TRACKMOUSEEVENT track = { sizeof(track), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&track);
            if (GetCapture() == hwnd) {
                prefs_cursor(x, y);
                snip_core_prefs_mouse(SNIP_POINTER_MOVE, x, y, 0.0f, win_prefs_now_ms());
                InvalidateRect(hwnd, NULL, FALSE);
            } else if (snip_core_prefs_hover(x, y)) {
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            int32_t x = (int32_t)(short)LOWORD(lparam);
            int32_t y = (int32_t)(short)HIWORD(lparam);
            HWND focused = GetFocus();
            if (focused == g_prefs.apps || focused == g_prefs.tr_edits[0] ||
                focused == g_prefs.tr_edits[1] || focused == g_prefs.tr_edits[2]) SetFocus(hwnd);
            uint32_t prev_language = snip_core_language();
            uint32_t act = snip_core_prefs_mouse(SNIP_POINTER_DOWN, x, y, 0.0f, win_prefs_now_ms());
            if (prev_language != snip_core_language()) {
                SetWindowTextW(hwnd, prefs_title());
            }
            if (!act) SetCapture(hwnd);
            win_apply_preferences();
            InvalidateRect(hwnd, NULL, FALSE);
            if (act) {
                win_prefs_handle_action(act);
                if (act == 11) SetWindowTextW(hwnd, prefs_title());
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            int32_t x = (int32_t)(short)LOWORD(lparam);
            int32_t y = (int32_t)(short)HIWORD(lparam);
            snip_core_prefs_mouse(SNIP_POINTER_UP, x, y, 0.0f, win_prefs_now_ms());
            if (GetCapture() == hwnd) ReleaseCapture();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            float delta = (float)GET_WHEEL_DELTA_WPARAM(wparam) / 120.0f;
            snip_core_prefs_mouse(SNIP_POINTER_WHEEL, 0, 0, delta, win_prefs_now_ms());
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (GetCapture() != hwnd && snip_core_prefs_hover(-1, -1)) InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        case WM_CAPTURECHANGED:
            snip_core_prefs_mouse(SNIP_POINTER_UP, 0, 0, 0, win_prefs_now_ms());
            return 0;
        case WM_KILLFOCUS:
            snip_core_prefs_blur();
            win_apply_preferences();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        case WM_SYSKEYDOWN:
        case WM_KEYDOWN: {
            uint32_t mods = SNIP_MOD_NONE;
            if (GetKeyState(VK_SHIFT) & 0x8000) mods |= SNIP_MOD_SHIFT;
            if (GetKeyState(VK_CONTROL) & 0x8000) mods |= SNIP_MOD_CTRL;
            if (GetKeyState(VK_MENU) & 0x8000) mods |= SNIP_MOD_ALT;
            if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) mods |= SNIP_MOD_SUPER;
            if (snip_core_prefs_key((uint32_t)wparam, mods)) {
                if (snip_core_translate_config().preset != g_prefs.last_tr_preset) tr_reset();
                win_apply_preferences();
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            if (g_prefs.timer_running) {
                KillTimer(hwnd, PREFS_RIPPLE_TIMER_ID);
                g_prefs.timer_running = false;
            }
            snip_core_prefs_blur();
            win_apply_preferences();
            ShowWindow(hwnd, SW_HIDE);
            apps_reset();
            tr_reset();
            if (g_prefs.surface) DeleteDC(g_prefs.surface);
            g_prefs.surface = NULL;
            if (g_prefs.dib) DeleteObject(g_prefs.dib);
            g_prefs.dib = NULL;
            g_prefs.pixels = NULL;
            win_text_reset();
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

/* Open or focus the unified custom-drawn Win32 Preferences window. */
void win_settings_show(void *ctx, const snip_pref_schema_t *schema) {
    (void)schema;
    assert(ctx != NULL);
    win_context_t *win = (win_context_t *)ctx;
    g_prefs.win = win;
    win_ocr_refresh(win);
    win_refresh_appearance();

    if (win->prefs_hwnd != NULL) {
        ShowWindow(win->prefs_hwnd, IsIconic(win->prefs_hwnd) ? SW_RESTORE : SW_SHOW);
        InvalidateRect(win->prefs_hwnd, NULL, FALSE);
        SetForegroundWindow(win->prefs_hwnd);
        return;
    }

    static bool registered = false;
    const wchar_t *cls = L"zut.prefs";
    if (!registered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = prefs_wnd_proc;
        wc.hInstance = win->instance;
        wc.hIcon = LoadIconW(win->instance, MAKEINTRESOURCEW(1));
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.lpszClassName = cls;
        RegisterClassExW(&wc);
        registered = true;
    }

    HWND hwnd = CreateWindowExW(0, cls, prefs_title(), WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, NULL, NULL, win->instance, NULL);
    if (hwnd == NULL) return;

    win->prefs_hwnd = hwnd;
    fit_preferences(hwnd, NULL, GetDpiForWindow(hwnd));
    ShowWindow(hwnd, SW_SHOW);
    InvalidateRect(hwnd, NULL, FALSE);
}
