/* スーパーインポーズ背景の他ウィンドウ取り込み（Linux / X11）。
 *
 * XComposite で対象ウィンドウをリダイレクトし、その裏側ピックスマップを
 * XGetImage で読む。オーバーレイや他ウィンドウに覆われていても元の内容が
 * 取れる。XComposite が使えない環境ではウィンドウを直接読む（覆われた
 * 部分は取れない）。Wayland では X11 経由の取り込みはできない
 * （ScreenCast ポータル + PipeWire が別途必要）。
 *
 * libXcomposite へのリンク依存を持ち込まないため、実行時に dlopen する。
 * X11 本体（libX11）も、見つからない環境ではビルド自体は通るよう
 * CMake 側で任意扱いにし、その場合は未対応スタブになる。 */
#include "platform/platform_superimpose.h"
#include "platform/platform.h"

#ifdef PAL_SI_HAVE_X11

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* XComposite の最小宣言（ヘッダ依存を避けるため自前で持つ。
 * CompositeRedirectAutomatic = 0 は Xcomposite.h の定数）。 */
typedef Bool (*si_xcomposite_query_fn)(Display *, int *, int *);
typedef void (*si_xcomposite_redirect_fn)(Display *, Window, int);
typedef Pixmap (*si_xcomposite_name_fn)(Display *, Window);

struct pal_si_capture {
    Display *dpy;
    Window win;
    int redirected;
    si_xcomposite_name_fn name_pixmap;
    void *composite_lib;
    XImage *image;       /* 前フレームの XImage（次回取得まで保持） */
    uint32_t *converted; /* 変換経路用の所有バッファ */
    size_t converted_cap;
};

/* 対象ウィンドウが消えたときの BadWindow でプロセスを終わらせないための
 * エラートラップ。SDL 側の接続にも効くが、記録だけして握り潰す。 */
static int g_si_x_error = 0;
static int si_x_error_trap(Display *dpy, XErrorEvent *event) {
    (void)dpy;
    (void)event;
    g_si_x_error = 1;
    return 0;
}

/* ウィンドウのタイトル。_NET_WM_NAME（UTF-8）を優先し、無ければ WM_NAME。
 * 戻り値は malloc 済み文字列（呼び出し側で free）。無ければ NULL。 */
static char *si_window_title(Display *dpy, Window w) {
    Atom net_name = XInternAtom(dpy, "_NET_WM_NAME", True);
    if (net_name != None) {
        Atom utf8 = XInternAtom(dpy, "UTF8_STRING", True);
        Atom type = None;
        int format = 0;
        unsigned long n_items = 0, after = 0;
        unsigned char *data = NULL;
        if (XGetWindowProperty(dpy, w, net_name, 0, 1024, False, utf8, &type, &format, &n_items,
                               &after, &data) == Success &&
            data) {
            char *copy = strdup((const char *)data);
            XFree(data);
            if (copy && copy[0] != '\0')
                return copy;
            free(copy);
        } else if (data) {
            XFree(data);
        }
    }
    char *name = NULL;
    if (XFetchName(dpy, w, &name) && name) {
        char *copy = strdup(name);
        XFree(name);
        return copy;
    }
    return NULL;
}

static Window si_search_children(Display *dpy, Window parent, const char *needle) {
    Window root, parent_of, *children = NULL;
    unsigned int count = 0;
    if (!XQueryTree(dpy, parent, &root, &parent_of, &children, &count))
        return 0;
    Window found = 0;
    for (unsigned int i = 0; i < count && !found; i++) {
        char *title = si_window_title(dpy, children[i]);
        if (title) {
            if (strstr(title, needle) != NULL)
                found = children[i];
            free(title);
        }
        if (!found)
            found = si_search_children(dpy, children[i], needle);
    }
    if (children)
        XFree(children);
    return found;
}

static void si_log_candidates(Display *dpy, Window parent, int *shown) {
    Window root, parent_of, *children = NULL;
    unsigned int count = 0;
    if (*shown >= 30 || !XQueryTree(dpy, parent, &root, &parent_of, &children, &count))
        return;
    for (unsigned int i = 0; i < count && *shown < 30; i++) {
        char *title = si_window_title(dpy, children[i]);
        if (title && title[0] != '\0') {
            pal_log("superimpose:   候補: %s\n", title);
            (*shown)++;
        }
        free(title);
        si_log_candidates(dpy, children[i], shown);
    }
    if (children)
        XFree(children);
}

pal_si_capture_t *pal_si_capture_open(const char *title_substring, int log_candidates) {
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        pal_log("superimpose: X11 ディスプレイを開けません"
                "（Wayland では他ウィンドウ取り込みは未対応）\n");
        return NULL;
    }
    XSetErrorHandler(si_x_error_trap);
    Window win = si_search_children(dpy, DefaultRootWindow(dpy), title_substring);
    if (!win) {
        if (log_candidates) {
            pal_log("superimpose: タイトルに「%s」を含むウィンドウが見つかりません\n",
                    title_substring);
            int shown = 0;
            si_log_candidates(dpy, DefaultRootWindow(dpy), &shown);
        }
        XCloseDisplay(dpy);
        return NULL;
    }
    pal_si_capture_t *cap = (pal_si_capture_t *)calloc(1, sizeof(*cap));
    if (!cap) {
        XCloseDisplay(dpy);
        return NULL;
    }
    cap->dpy = dpy;
    cap->win = win;
    /* XComposite があればリダイレクトして裏側ピックスマップを読む。 */
    cap->composite_lib = dlopen("libXcomposite.so.1", RTLD_NOW);
    if (cap->composite_lib) {
        si_xcomposite_query_fn query =
            (si_xcomposite_query_fn)dlsym(cap->composite_lib, "XCompositeQueryExtension");
        si_xcomposite_redirect_fn redirect =
            (si_xcomposite_redirect_fn)dlsym(cap->composite_lib, "XCompositeRedirectWindow");
        cap->name_pixmap =
            (si_xcomposite_name_fn)dlsym(cap->composite_lib, "XCompositeNameWindowPixmap");
        int event_base = 0, error_base = 0;
        if (query && redirect && cap->name_pixmap && query(dpy, &event_base, &error_base)) {
            redirect(dpy, win, 0 /* CompositeRedirectAutomatic */);
            cap->redirected = 1;
        }
    }
    char *title = si_window_title(dpy, win);
    pal_log("superimpose: 背景ウィンドウを取り込みます: %s%s\n", title ? title : "(無題)",
            cap->redirected ? "" : "（XComposite 無効: 覆われた部分は取れません）");
    free(title);
    return cap;
}

int pal_si_capture_frame(pal_si_capture_t *cap, const uint8_t **out_pixels, int *out_w,
                         int *out_h, int *out_pitch, pal_si_pixfmt_t *out_fmt) {
    g_si_x_error = 0;
    XWindowAttributes attr;
    if (!XGetWindowAttributes(cap->dpy, cap->win, &attr) || g_si_x_error)
        return 0; /* ウィンドウが消えた */
    if (attr.width <= 0 || attr.height <= 0)
        return 0;

    Drawable src = cap->win;
    Pixmap pixmap = 0;
    if (cap->redirected) {
        pixmap = cap->name_pixmap(cap->dpy, cap->win);
        if (pixmap)
            src = pixmap;
    }
    XImage *img = XGetImage(cap->dpy, src, 0, 0, (unsigned)attr.width, (unsigned)attr.height,
                            AllPlanes, ZPixmap);
    if (pixmap)
        XFreePixmap(cap->dpy, pixmap);
    if (!img || g_si_x_error) {
        if (img)
            XDestroyImage(img);
        return 0;
    }
    if (cap->image)
        XDestroyImage(cap->image);
    cap->image = img;

    /* 32bit・標準マスクならメモリ順 B,G,R,X をそのまま ARGB8888 として渡す。 */
    if (img->bits_per_pixel == 32 && attr.visual->red_mask == 0xFF0000ul &&
        attr.visual->green_mask == 0xFF00ul && attr.visual->blue_mask == 0xFFul) {
        *out_pixels = (const uint8_t *)img->data;
        *out_w = img->width;
        *out_h = img->height;
        *out_pitch = img->bytes_per_line;
        *out_fmt = PAL_SI_PIXFMT_ARGB8888;
        return 1;
    }
    /* それ以外はビジュアルのマスクで ARGB へ変換する。 */
    size_t n = (size_t)img->width * (size_t)img->height;
    if (n > cap->converted_cap) {
        uint32_t *buf = (uint32_t *)realloc(cap->converted, n * sizeof(uint32_t));
        if (!buf)
            return 0;
        cap->converted = buf;
        cap->converted_cap = n;
    }
    const unsigned long masks[3] = {attr.visual->red_mask, attr.visual->green_mask,
                                    attr.visual->blue_mask};
    int shifts[3], bits[3];
    for (int c = 0; c < 3; c++) {
        shifts[c] = 0;
        bits[c] = 0;
        if (masks[c]) {
            while (((masks[c] >> shifts[c]) & 1ul) == 0)
                shifts[c]++;
            while ((masks[c] >> (shifts[c] + bits[c])) & 1ul)
                bits[c]++;
        }
    }
    for (int y = 0; y < img->height; y++) {
        for (int x = 0; x < img->width; x++) {
            unsigned long px = XGetPixel(img, x, y);
            uint32_t rgb = 0;
            for (int c = 0; c < 3; c++) {
                unsigned long v = masks[c] ? ((px & masks[c]) >> shifts[c]) : 0;
                if (bits[c] > 0 && bits[c] < 8)
                    v = v * 255 / ((1ul << bits[c]) - 1);
                else if (bits[c] > 8)
                    v >>= (bits[c] - 8);
                rgb |= (uint32_t)v << (16 - 8 * c);
            }
            cap->converted[(size_t)y * (size_t)img->width + (size_t)x] = 0xFF000000u | rgb;
        }
    }
    *out_pixels = (const uint8_t *)cap->converted;
    *out_w = img->width;
    *out_h = img->height;
    *out_pitch = img->width * 4;
    *out_fmt = PAL_SI_PIXFMT_ARGB8888;
    return 1;
}

void pal_si_capture_close(pal_si_capture_t *cap) {
    if (!cap)
        return;
    if (cap->image)
        XDestroyImage(cap->image);
    free(cap->converted);
    if (cap->dpy)
        XCloseDisplay(cap->dpy);
    if (cap->composite_lib)
        dlclose(cap->composite_lib);
    free(cap);
}

#else /* !PAL_SI_HAVE_X11 */

pal_si_capture_t *pal_si_capture_open(const char *title_substring, int log_candidates) {
    (void)title_substring;
    pal_log("superimpose: このビルドでは他ウィンドウ取り込みは未対応です"
            "（libX11 が見つからなかったため）\n");
    return NULL;
}

int pal_si_capture_frame(pal_si_capture_t *cap, const uint8_t **out_pixels, int *out_w,
                         int *out_h, int *out_pitch, pal_si_pixfmt_t *out_fmt) {
    (void)cap;
    (void)out_pixels;
    (void)out_w;
    (void)out_h;
    (void)out_pitch;
    (void)out_fmt;
    return 0;
}

void pal_si_capture_close(pal_si_capture_t *cap) {
    (void)cap;
}

#endif /* PAL_SI_HAVE_X11 */
