/*
 * imgview - picture viewer for the inDevOS desktop (static musl, /dev/wm).
 *   imgview [picture]     without an argument: the first picture found in
 *                         /home/user/Pictures or /usr/share/pictures
 * PNG, JPEG, BMP and GIF (first frame), decoded by stb_image.
 * Keys: Left/Right previous/next, + - zoom, 0 fit, 1 actual size, Esc quit.
 * Mouse: wheel zooms at the pointer, drag moves, double-click fits.
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "wm.h"
#include "font8x16.h"           /* generated from src/utils.c */

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_ONLY_GIF
#define STBI_NO_LINEAR
#define STBI_NO_THREAD_LOCALS
#define STBI_MAX_DIMENSIONS 16384
#include "stb_image.h"

#define BAR 28
#define MAXPIX (40u * 1000u * 1000u)    /* 160 MB decoded: refuse beyond */
#define NFILES 512

static wm_conn_t conn;
static wm_window_t win;
static unsigned char *img;              /* RGBA */
static int iw, ih;
static double zoom = 1.0;               /* screen pixels per image pixel */
static double cx, cy;                   /* image point at the view centre */
static int fit = 1;
static char dir[512], *files[NFILES];
static int nfiles, cur = -1;
static char note[160];

static int is_pic(const char *n) {
    const char *e = strrchr(n, '.');
    return e && n[0] != '.' && (!strcasecmp(e, ".png") || !strcasecmp(e, ".jpg") || !strcasecmp(e, ".jpeg") ||
                 !strcasecmp(e, ".bmp") || !strcasecmp(e, ".gif"));
}
static int cmp(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }

static void scan(const char *d) {
    for (int i = 0; i < nfiles; i++) free(files[i]);
    nfiles = 0;
    snprintf(dir, sizeof dir, "%s", d);
    DIR *h = opendir(d);
    if (!h) return;
    for (struct dirent *e; (e = readdir(h)) && nfiles < NFILES; )
        if (is_pic(e->d_name)) files[nfiles++] = strdup(e->d_name);
    closedir(h);
    qsort(files, (size_t)nfiles, sizeof files[0], cmp);
}

static void text(int x, int y, const char *s, uint32_t c) {
    uint32_t *px = wm_window_pixels(&win);
    for (; *s; s++, x += 8) {
        unsigned ch = (unsigned char)*s;
        if (ch < 32 || ch > 126) ch = '?';
        for (int r = 0; r < 16; r++)
            for (int b = 0; b < 8; b++)
                if ((font_16x8[ch - 32][r] & FONT_BIT(b)) && x + b >= 0 && x + b < win.w && y + r >= 0 && y + r < win.h)
                    px[(size_t)(y + r) * (size_t)win.stride_px + (size_t)(x + b)] = c;
    }
}

static void clamp_view(void) {
    double vw = win.w / zoom, vh = (win.h - BAR) / zoom;
    if (vw >= iw) cx = iw / 2.0; else { if (cx < vw / 2) cx = vw / 2; if (cx > iw - vw / 2) cx = iw - vw / 2; }
    if (vh >= ih) cy = ih / 2.0; else { if (cy < vh / 2) cy = vh / 2; if (cy > ih - vh / 2) cy = ih - vh / 2; }
}

static void set_fit(void) {
    fit = 1;
    if (!img) return;
    double a = (double)win.w / iw, b = (double)(win.h - BAR) / ih;
    zoom = a < b ? a : b;
    if (zoom > 1.0) zoom = 1.0;         /* small pictures stay sharp */
    cx = iw / 2.0; cy = ih / 2.0;
}

static void draw(void) {
    int W = win.w, H = win.h - BAR;
    uint32_t *px = wm_window_pixels(&win);
    wm_fill_rect(&win, 0, 0, W, H, wm_rgb(14, 17, 26));
    if (img) {
        if (fit) set_fit(); else clamp_view();
        double step = 1.0 / zoom, x0 = cx - W / 2.0 * step, y0 = cy - H / 2.0 * step;
        int box = zoom < 1.0 ? (int)(step + 0.999) : 1;     /* average when shrinking */
        if (box > 4) box = 4;
        for (int y = 0; y < H; y++) {
            double fy = y0 + (y + 0.5) * step;
            if (fy < 0 || fy >= ih) continue;
            uint32_t *row = px + (size_t)y * (size_t)win.stride_px;
            for (int x = 0; x < W; x++) {
                double fx = x0 + (x + 0.5) * step;
                if (fx < 0 || fx >= iw) continue;
                unsigned r = 0, g = 0, b = 0, a = 0, n = 0;
                for (int j = 0; j < box; j++) {
                    int sy = (int)(fy + (j - (box - 1) / 2.0) * step / box);
                    if (sy < 0 || sy >= ih) continue;
                    for (int i = 0; i < box; i++) {
                        int sx = (int)(fx + (i - (box - 1) / 2.0) * step / box);
                        if (sx < 0 || sx >= iw) continue;
                        const unsigned char *p = img + ((size_t)sy * (size_t)iw + (size_t)sx) * 4;
                        r += p[0]; g += p[1]; b += p[2]; a += p[3]; n++;
                    }
                }
                if (!n) continue;
                r /= n; g /= n; b /= n; a /= n;
                if (a < 255) {          /* checkerboard behind transparency */
                    unsigned bg = ((x >> 3) ^ (y >> 3)) & 1 ? 90 : 60;
                    r = (r * a + bg * (255 - a)) / 255;
                    g = (g * a + bg * (255 - a)) / 255;
                    b = (b * a + bg * (255 - a)) / 255;
                }
                row[x] = wm_rgb((uint8_t)r, (uint8_t)g, (uint8_t)b);
            }
        }
    } else {
        text((W - 8 * (int)strlen(note)) / 2, H / 2 - 8, note, wm_rgb(229, 233, 240));
    }
    wm_fill_rect(&win, 0, H, W, BAR, wm_rgb(26, 32, 53));
    char s[256];
    if (img) snprintf(s, sizeof s, "%s   %dx%d   %d%%   %d of %d", cur >= 0 ? files[cur] : "", iw, ih,
                      (int)(zoom * 100 + 0.5), cur + 1, nfiles);
    else snprintf(s, sizeof s, "No picture");
    text(12, H + 6, s, wm_rgb(244, 244, 245));
    const char *help = "< > next   wheel zoom   0 fit";
    int hx = W - 12 - 8 * (int)strlen(help);
    if (hx > 24 + 8 * (int)strlen(s)) text(hx, H + 6, help, wm_rgb(148, 163, 184));
    wm_window_present(&win, 0, 0, 0, 0, 0);
}

static void load(int i) {
    if (img) { stbi_image_free(img); img = NULL; }
    if (nfiles == 0) return;
    cur = ((i % nfiles) + nfiles) % nfiles;
    char p[1100];
    int w, h, n;
    snprintf(p, sizeof p, "%s/%s", strcmp(dir, "/") ? dir : "", files[cur]);
    if (!stbi_info(p, &w, &h, &n)) snprintf(note, sizeof note, "Cannot read %.80s", files[cur]);
    else if ((unsigned long long)w * (unsigned)h > MAXPIX) snprintf(note, sizeof note, "%.80s is too big", files[cur]);
    else if (!(img = stbi_load(p, &iw, &ih, &n, 4)))
        snprintf(note, sizeof note, "Cannot decode %.60s: %s", files[cur], stbi_failure_reason());
    printf("imgview: %s %s %dx%d\n", p, img ? "ok" : "failed", w, h);
    fflush(stdout);
    char t[WM_TITLE_MAX];
    snprintf(t, sizeof t, "%.40s - Image Viewer", files[cur]);
    wm_window_set_title(&win, t);
    fit = 1;
}

static void zoom_at(double f, int mx, int my) {
    if (!img) return;
    double ox = cx + (mx - win.w / 2.0) / zoom, oy = cy + (my - (win.h - BAR) / 2.0) / zoom;
    fit = 0;
    zoom *= f;
    if (zoom < 0.02) zoom = 0.02;
    if (zoom > 32) zoom = 32;
    cx = ox - (mx - win.w / 2.0) / zoom;
    cy = oy - (my - (win.h - BAR) / 2.0) / zoom;
}

int main(int argc, char **argv) {
    int r = wm_connect(&conn);
    if (r < 0) { fprintf(stderr, "imgview: needs the desktop (%s)\n", strerror(-r)); return 1; }
    int w = 860, h = 600;
    if (w > (int)conn.info.screen_w - 40) w = (int)conn.info.screen_w - 40;
    if (h > (int)conn.info.screen_h - 160) h = (int)conn.info.screen_h - 160;
    if ((r = wm_window_create(&conn, &win, w, h, "Image Viewer", WM_TYPE_NORMAL, WM_FLAG_RESIZABLE)) < 0) {
        fprintf(stderr, "imgview: no window: %s\n", strerror(-r));
        return 1;
    }
    snprintf(note, sizeof note, "No pictures in /home/user/Pictures yet");
    if (argc > 1) {
        char p[512];
        snprintf(p, sizeof p, "%s", argv[1]);
        char *sl = strrchr(p, '/');
        const char *base = sl ? sl + 1 : p;
        if (sl) { *sl = 0; scan(sl == p ? "/" : p); } else scan(".");
        int at = -1;
        for (int i = 0; i < nfiles; i++) if (!strcasecmp(files[i], base)) at = i;
        if (at < 0 && nfiles < NFILES) { files[nfiles] = strdup(base); at = nfiles++; }
        load(at);
    } else {
        static const char *const d[] = { "/home/user/Pictures", "/usr/share/pictures",
                                         "/cdrom/usr/share/pictures", NULL };
        for (int i = 0; d[i] && !nfiles; i++) scan(d[i]);
        load(0);
    }
    draw();
    int drag = 0, lx = 0, ly = 0;
    for (;;) {
        struct wm_event ev;
        int n = wm_next_event(&conn, &ev, -1), dirty = 0;
        if (n < 0) break;
        if (n == 0) continue;
        do {                            /* drain the queue, then draw once */
            switch (ev.type) {
            case WM_EV_CLOSE_REQUEST: goto out;
            case WM_EV_RESIZE:
                if (wm_window_resize(&win, (int)ev.w, (int)ev.h) == 0) dirty = 1;
                break;
            case WM_EV_WHEEL: zoom_at(ev.wheel > 0 ? 1.25 : 0.8, ev.x, ev.y); dirty = 1; break;
            case WM_EV_BUTTON_DOWN:
                if (ev.button == 1 && ev.clicks == 2) { set_fit(); dirty = 1; }
                else if (ev.button == 1) { drag = 1; lx = ev.x; ly = ev.y; }
                break;
            case WM_EV_BUTTON_UP: drag = 0; break;
            case WM_EV_FOCUS_OUT: drag = 0; break;
            case WM_EV_MOTION:
                if (drag && img && (ev.x != lx || ev.y != ly)) {
                    fit = 0;
                    cx -= (ev.x - lx) / zoom; cy -= (ev.y - ly) / zoom;
                    lx = ev.x; ly = ev.y; dirty = 1;
                }
                break;
            case WM_EV_KEY_DOWN:
                dirty = 1;
                if (ev.key == 27 || ev.key == 'q') goto out;
                else if (ev.key == 0x103 || ev.key == ' ' || ev.key == 0x105) load(cur + 1);   /* right, PgDn */
                else if (ev.key == 0x102 || ev.key == 8 || ev.key == 0x104) load(cur - 1);     /* left, PgUp */
                else if (ev.key == '+' || ev.key == '=') zoom_at(1.25, win.w / 2, (win.h - BAR) / 2);
                else if (ev.key == '-') zoom_at(0.8, win.w / 2, (win.h - BAR) / 2);
                else if (ev.key == '0' || ev.key == 'f') set_fit();
                else if (ev.key == '1') { fit = 0; zoom = 1.0; }
                else dirty = 0;
                break;
            default: break;
            }
        } while (wm_next_event(&conn, &ev, 0) == 1);
        if (dirty) draw();
    }
out:
    wm_window_destroy(&win);
    wm_disconnect(&conn);
    return 0;
}
