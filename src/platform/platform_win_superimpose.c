/* スーパーインポーズ背景の他ウィンドウ取り込み（Windows）。
 *
 * PrintWindow(PW_CLIENTONLY | PW_RENDERFULLCONTENT) で対象ウィンドウに
 * メモリ DC へ描かせ、その DIB を読む方式。窓に再描画を要求するため、
 * 対象アプリによっては点滅したり、描画経路次第で黒く取れたりする。
 * 本命は Windows Graphics Capture（合成済みサーフェスを直接読む）だが、
 * C++/WinRT が必要になるため、まず Win32 のみで書けるこの方式を置く。
 * 自プロセスのウィンドウは合成結果のフィードバックを避けるため対象外。 */
#include "platform/platform_superimpose.h"
#include "platform/platform.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

struct pal_si_capture {
    HWND hwnd;
    HDC mem_dc;
    HBITMAP bitmap;
    HGDIOBJ old_bitmap;
    uint8_t *pixels; /* DIB セクションの画素（BGRA、上から下） */
    int w, h;
};

static wchar_t *si_utf8_to_wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0)
        return NULL;
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (w)
        MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static char *si_wide_to_utf8(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0)
        return NULL;
    char *s = (char *)malloc((size_t)n);
    if (s)
        WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

typedef struct {
    const wchar_t *needle;
    HWND found;
    int shown; /* 候補ログ用 */
} si_search_t;

static BOOL CALLBACK si_enum_proc(HWND hwnd, LPARAM param) {
    si_search_t *search = (si_search_t *)param;
    if (!IsWindowVisible(hwnd))
        return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId())
        return TRUE; /* 自ウィンドウは対象外 */
    wchar_t title[512];
    int len = GetWindowTextW(hwnd, title, 512);
    if (len <= 0)
        return TRUE;
    if (search->needle) {
        if (wcsstr(title, search->needle) != NULL) {
            search->found = hwnd;
            return FALSE;
        }
    } else if (search->shown < 30) {
        char *utf8 = si_wide_to_utf8(title);
        if (utf8) {
            pal_log("superimpose:   候補: %s\n", utf8);
            free(utf8);
            search->shown++;
        }
    }
    return TRUE;
}

pal_si_capture_t *pal_si_capture_open(const char *title_substring, int log_candidates) {
    wchar_t *needle = si_utf8_to_wide(title_substring);
    if (!needle)
        return NULL;
    si_search_t search = {needle, NULL, 0};
    EnumWindows(si_enum_proc, (LPARAM)&search);
    free(needle);
    if (!search.found) {
        if (log_candidates) {
            pal_log("superimpose: タイトルに「%s」を含むウィンドウが見つかりません\n",
                    title_substring);
            si_search_t list = {NULL, NULL, 0};
            EnumWindows(si_enum_proc, (LPARAM)&list);
        }
        return NULL;
    }
    pal_si_capture_t *cap = (pal_si_capture_t *)calloc(1, sizeof(*cap));
    if (!cap)
        return NULL;
    cap->hwnd = search.found;
    wchar_t title[512];
    if (GetWindowTextW(cap->hwnd, title, 512) > 0) {
        char *utf8 = si_wide_to_utf8(title);
        if (utf8) {
            pal_log("superimpose: 背景ウィンドウを取り込みます: %s\n", utf8);
            free(utf8);
        }
    }
    return cap;
}

/* クライアント領域サイズに合わせて DIB セクションを作り直す。 */
static int si_ensure_bitmap(pal_si_capture_t *cap, int w, int h) {
    if (cap->bitmap && cap->w == w && cap->h == h)
        return 1;
    if (cap->mem_dc) {
        if (cap->old_bitmap)
            SelectObject(cap->mem_dc, cap->old_bitmap);
        if (cap->bitmap)
            DeleteObject(cap->bitmap);
        DeleteDC(cap->mem_dc);
        cap->mem_dc = NULL;
        cap->bitmap = NULL;
        cap->old_bitmap = NULL;
        cap->pixels = NULL;
    }
    HDC screen = GetDC(NULL);
    cap->mem_dc = CreateCompatibleDC(screen);
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; /* 上から下 */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    cap->bitmap = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, screen);
    if (!cap->mem_dc || !cap->bitmap || !bits)
        return 0;
    cap->old_bitmap = SelectObject(cap->mem_dc, cap->bitmap);
    cap->pixels = (uint8_t *)bits;
    cap->w = w;
    cap->h = h;
    return 1;
}

int pal_si_capture_frame(pal_si_capture_t *cap, const uint8_t **out_pixels, int *out_w,
                         int *out_h, int *out_pitch, pal_si_pixfmt_t *out_fmt) {
    if (!IsWindow(cap->hwnd))
        return 0; /* ウィンドウが消えた */
    RECT client;
    if (!GetClientRect(cap->hwnd, &client))
        return 0;
    int w = (int)(client.right - client.left);
    int h = (int)(client.bottom - client.top);
    if (w <= 0 || h <= 0)
        return 0;
    if (!si_ensure_bitmap(cap, w, h))
        return 0;
    /* PW_RENDERFULLCONTENT は DirectX / レイヤードウィンドウの内容も
     * 描かせるための指定（Windows 8.1 以降）。 */
    if (!PrintWindow(cap->hwnd, cap->mem_dc, PW_CLIENTONLY | PW_RENDERFULLCONTENT))
        return 0;
    *out_pixels = cap->pixels;
    *out_w = w;
    *out_h = h;
    *out_pitch = w * 4;
    *out_fmt = PAL_SI_PIXFMT_ARGB8888;
    return 1;
}

void pal_si_capture_close(pal_si_capture_t *cap) {
    if (!cap)
        return;
    if (cap->mem_dc) {
        if (cap->old_bitmap)
            SelectObject(cap->mem_dc, cap->old_bitmap);
        if (cap->bitmap)
            DeleteObject(cap->bitmap);
        DeleteDC(cap->mem_dc);
    }
    free(cap);
}
