#include "welcome.h"
#include "render.h"
#include "vfs.h"
#include "string.h"
#include "serial.h"
#include "utils.h"
#include "kterm.h"
#include "files.h"
#include "tmpfs.h"
#include "../include/SDL.h"

#define WC_W 760
#define WC_H 556
#define WC_MARK_DIR "/home/user/.config"
#define WC_MARK     "/home/user/.config/welcome-shown"

static desktop_window_t *wc_win;
static bool wc_need;
static int  wc_hover = -1;

typedef struct { const char *head; const char *lines[7]; } wc_sec_t;
static const wc_sec_t wc_secs[] = {
    { "What it can do", {
        "Browse the web, manage files, edit text, view pictures, play Doom",
        "Run ordinary Linux command-line programs, unmodified",
        "Compile C programs, and fetch source code with git", NULL } },
    { "Try this first (in a terminal)", {
        "git clone --depth 1 https://github.com/octocat/Hello-World",
        "tcc -o hello hello.c && ./hello        compile and run C",
        "git --version ; curl --version         Linux programs, by name",
        "ls /usr/bin                            see what is installed", NULL } },
    { "Good to know", {
        "Super opens the Start menu; type there to search. Alt-Tab switches windows",
        "In Files: double-click opens, right-click copies, renames and deletes",
        "Started from the CD: your files live in memory and are gone after a restart", NULL } },
    { "What does not work yet", {
        "Linux programs with their own windows, ssh, gcc/g++ and python",
        "Big git repositories (slow, untested) and symbolic links",
        "Wi-Fi; some laptop touchpads; many real PCs are untested", NULL } },
};
#define WC_NSEC ((int)(sizeof(wc_secs) / sizeof(wc_secs[0])))

static const char *const wc_btn[] = { "Open browser", "Open terminal", "Open Files", "Close" };
#define WC_NBTN 4
#define WC_BTN_W 150
#define WC_BTN_H 32

static void wc_btn_rect(int i, int *x, int *y) {
    int h = wc_win ? wc_win->content_h : WC_H;
    *x = 28 + i * (WC_BTN_W + 16);
    *y = h - WC_BTN_H - 18;
}

static void wc_redraw(void) {
    if (!wc_win || !wc_win->pixels) return;
    int w = wc_win->content_w, h = wc_win->content_h;
    r_target_t t;
    r_target_init(&t, wc_win->pixels, w, h, w);
    r_fill(&t, 0, 0, w, h, 0xFF12161E);
    r_fill(&t, 0, 0, w, 60, 0xFF1A2035);
    r_fill(&t, 0, 58, w, 2, 0xFF3DDC97);
    r_text(&t, 28, 12, "Welcome to inDevOS", 0xFFFFFFFF);
    r_text(&t, 28, 32, "A small operating system written from scratch. It is young: expect rough edges.", 0xFF94A3B8);
    int y = 74;
    for (int s = 0; s < WC_NSEC; s++) {
        r_text(&t, 28, y, wc_secs[s].head, 0xFF3DDC97);
        y += 21;
        for (int i = 0; wc_secs[s].lines[i]; i++) {
            bool cmd = s == 1;
            if (cmd) r_text(&t, 36, y, "$", 0xFFFBBF24);
            else     r_fill(&t, 38, y + 7, 4, 4, 0xFF60A5FA);
            r_text(&t, 54, y, wc_secs[s].lines[i], cmd ? 0xFFF4F4F5 : 0xFFE5E9F0);
            y += 19;
        }
        y += 10;
    }
    for (int i = 0; i < WC_NBTN; i++) {
        int bx, by;
        wc_btn_rect(i, &bx, &by);
        uint32_t bg = i == WC_NBTN - 1 ? 0xFF2A3148 : 0xFF1F8A62;
        if (i == wc_hover) bg = i == WC_NBTN - 1 ? 0xFF3A4566 : 0xFF27A877;
        r_rrect(&t, bx, by, WC_BTN_W, WC_BTN_H, 6, bg);
        r_text(&t, bx + (WC_BTN_W - 8 * (int)strlen(wc_btn[i])) / 2, by + 8, wc_btn[i], 0xFFFFFFFF);
    }
    wc_win->dirty = true;
    wc_need = false;
}

bool welcome_is_window(const desktop_window_t *win) {
    return win && wc_win && win == wc_win && wc_win->id != 0;
}

void welcome_open(void) {
    if (wc_win && wc_win->id) { desktop_focus_window(wc_win); return; }
    int sw = (int)fb_get_width(), sh = (int)fb_get_height();
    int x = (sw - WC_W) / 2, y = (sh - WC_H) / 2 - 20;
    if (x < 0) x = 0;
    if (y < 40) y = 40;
    wc_win = desktop_create_window(0, x, y, WC_W, WC_H, "Welcome");
    if (!wc_win) return;
    wc_win->resizable = false;
    wc_hover = -1;
    klock(&wc_win->content_lock);
    wc_redraw();
    kunlock(&wc_win->content_lock);
    serial_puts("[welcome] opened\n");
}

void welcome_first_run(void) {
    static bool shown;                  /* once per boot on the live CD */
    if (shown || vfs_exists(WC_MARK)) return;
    shown = true;
    welcome_open();
    /* The live CD's home is copied by the installer: no marker there, so the
     * installed system greets its user once too. */
    if (!wc_win || tmpfs_home_active()) return;
    vfs_mkdir_p(WC_MARK_DIR);
    static const char m[] = "The welcome window was shown. Delete this file to see it at the next start.\n";
    int rc = vfs_write_file(WC_MARK, m, (uint32_t)(sizeof(m) - 1));
    serial_printf("[welcome] first run, marker rc=%d\n", rc);
}

void welcome_on_window_destroyed(desktop_window_t *win) {
    if (win == wc_win) wc_win = NULL;
}

void welcome_request_redraw(const desktop_window_t *win) {
    if (welcome_is_window(win)) wc_need = true;
}

static void wc_choose(int i) {
    serial_printf("[welcome] button %d\n", i);
    if (i == WC_NBTN - 1) { if (wc_win) desktop_destroy_window(wc_win); return; }
    if (i == 0) desktop_launch_browser();
    else if (i == 1) kterm_open_in("/home/user");
    else if (i == 2) files_open_path("/home/user");
}

void welcome_on_key(int32_t k, bool pressed) {
    if (!pressed || !wc_win) return;
    if (k == SDLK_ESCAPE || k == SDLK_RETURN) wc_choose(WC_NBTN - 1);
}

void welcome_on_pointer(const desktop_ptr_event_t *ev) {
    if (!wc_win || !ev) return;
    int hit = -1;
    for (int i = 0; i < WC_NBTN; i++) {
        int bx, by;
        wc_btn_rect(i, &bx, &by);
        if (ev->x >= bx && ev->x < bx + WC_BTN_W && ev->y >= by && ev->y < by + WC_BTN_H) hit = i;
    }
    if (hit != wc_hover) { wc_hover = hit; wc_need = true; }
    if (ev->type == DESKTOP_PTR_DOWN && ev->button == 1 && hit >= 0) wc_choose(hit);
}

bool welcome_tick(void) {
    if (!wc_win || !wc_win->id || !wc_need) return false;
    klock(&wc_win->content_lock);
    wc_redraw();
    kunlock(&wc_win->content_lock);
    return true;
}
