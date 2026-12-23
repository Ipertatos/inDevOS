#include "files.h"
#include "render.h"
#include "vfs.h"
#include "string.h"
#include "serial.h"
#include "utils.h"
extern int snprintf(char *str, size_t size, const char *fmt, ...);
#include "../include/SDL.h"
#include "launch.h"
#include "mem.h"
#include "ktime.h"
#include "notepad.h"
#include "kterm.h"

#define FILES_W 720
#define FILES_H 460
#define FB_SIDE 132             /* places column on the left */
#define FB_BTNS 174             /* "New folder" + "Paste" right of the path bar */
#define FB_BAR_W(w) ((w) - FB_BAR_X - 8 - FB_BTNS)
#define FILES_ROW 22
#define FILES_TOP 36
#define FILES_MAX 1024          /* raw entries per folder (incl. . and ..) */

static desktop_window_t *fb_win;
static char fb_path[512];
static vfs_dirent_t *fb_ents;     /* kalloc(FILES_MAX) on first use */
static uint32_t fb_sig;           /* listing signature for auto-refresh */
static uint64_t fb_last_check;
static int fb_count;
static int fb_sel;
static int fb_scroll;
static char fb_status[80];
static bool fb_need;

/* Editable path bar */
#define FB_BAR_X 68
#define FB_TXT_X 74
static bool fb_edit;
static char fb_ebuf[512];
static int  fb_ecur, fb_eoff;
static bool fb_shift;

/* Drag-and-drop move between rows */
static int  fb_press_idx = -1;      /* armed by a left press on a row       */
static int  fb_press_x, fb_press_y;
static bool fb_dragging;
static int  fb_drop_idx = -1;       /* folder row under the pointer (target) */
static int  fb_ptr_x, fb_ptr_y;

static void fb_set_status(const char *s) {
    int i = 0;
    if (!s) s = "";
    while (s[i] && i < (int)sizeof(fb_status) - 1) {
        fb_status[i] = s[i];
        i++;
    }
    fb_status[i] = '\0';
}

static void fb_parent(void) {
    int n = 0;
    while (fb_path[n]) n++;
    if (n <= 1) {
        fb_path[0] = '/';
        fb_path[1] = '\0';
        return;
    }
    if (fb_path[n - 1] == '/') n--;
    while (n > 1 && fb_path[n - 1] != '/') n--;
    if (n <= 1) {
        fb_path[0] = '/';
        fb_path[1] = '\0';
    } else {
        fb_path[n - 1] = '\0';
    }
}

static void fb_join(const char *name) {
    char tmp[512];
    int i = 0, j = 0;
    if (fb_path[0] == '/' && fb_path[1] == '\0') {
        tmp[i++] = '/';
    } else {
        while (fb_path[j] && i < 500) tmp[i++] = fb_path[j++];
        if (i > 0 && tmp[i - 1] != '/' && i < 500) tmp[i++] = '/';
    }
    j = 0;
    while (name[j] && i < 500) tmp[i++] = name[j++];
    tmp[i] = '\0';
    i = 0;
    while (tmp[i] && i < (int)sizeof(fb_path) - 1) {
        fb_path[i] = tmp[i];
        i++;
    }
    fb_path[i] = '\0';
}

/* Places column. */
typedef struct { const char *label, *path; } fb_place_t;
static const fb_place_t fb_places[] = {
    { "Home", "/home/user" }, { "Desktop", "/home/user/Desktop" },
    { "Documents", "/home/user/Documents" }, { "Pictures", "/home/user/Pictures" },
    { "Downloads", "/home/user/Downloads" }, { "Programs", "/bin" },
    { "Linux apps", "/usr/bin" }, { "Temporary", "/tmp" }, { "All files", "/" },
    { "Boot CD", "/cdrom" },
};
#define FB_NPLACES ((int)(sizeof(fb_places) / sizeof(fb_places[0])))
#define FB_NPLACES_FIXED (FB_NPLACES - 1)
static int fb_nplaces = FB_NPLACES_FIXED;

/* Copy / cut clipboard: one path. */
static char fb_clip[512];
static bool fb_clip_cut, fb_clip_dir;
static bool fb_ctrl;
static bool fb_hidden;              /* show dot files */
static int  fb_move_rc;             /* vfs_rename result of files_move_into */

static uint32_t fb_signature(const vfs_dirent_t *e, int n) {
    uint32_t h = 2166136261u ^ (uint32_t)n;
    for (int i = 0; i < n; i++) {
        for (const char *c = e[i].name; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
        h = (h ^ (uint32_t)e[i].type) * 16777619u;
    }
    return h;
}

static void fb_status_idle(void) {
    char m[80];
    if (fb_count)
        snprintf(m, sizeof(m), "%d item%s.  Double-click opens, right-click for more", fb_count,
                 fb_count == 1 ? "" : "s");
    else
        kstrncpy(m, "Empty folder.  Right-click to create something", sizeof(m));
    fb_set_status(m);
}

static void fb_reload(void) {
    int n;
    fb_count = 0;
    fb_sel = 0;
    fb_scroll = 0;
    fb_press_idx = -1;
    fb_dragging = false;
    fb_drop_idx = -1;
    if (!fb_ents) fb_ents = (vfs_dirent_t *)kalloc(sizeof(vfs_dirent_t) * FILES_MAX);
    if (!fb_ents) { fb_set_status("Out of memory"); return; }
    fb_nplaces = vfs_exists("/cdrom/bin") ? FB_NPLACES : FB_NPLACES_FIXED;
    n = vfs_readdir(fb_path, fb_ents, FILES_MAX);
    if (n >= 0) fb_sig = fb_signature(fb_ents, n);
    if (n < 0) {
        fb_set_status("Cannot list this folder");
        return;
    }
    for (int i = 0; i < n; i++) {
        if (fb_ents[i].name[0] == '.' && fb_ents[i].name[1] == '\0') continue;
        if (fb_ents[i].name[0] == '.' && fb_ents[i].name[1] == '.' &&
            fb_ents[i].name[2] == '\0')
            continue;
        if (fb_ents[i].name[0] == '.' && !fb_hidden) continue;
        if (fb_count != i)
            fb_ents[fb_count] = fb_ents[i];
        fb_count++;
    }
    for (int i = 0; i < fb_count; i++) {
        for (int j = i + 1; j < fb_count; j++) {
            int id = (fb_ents[i].type == VFS_DIRECTORY);
            int jd = (fb_ents[j].type == VFS_DIRECTORY);
            int swap = 0;
            if (jd && !id) swap = 1;
            else if (id == jd && strcmp(fb_ents[j].name, fb_ents[i].name) < 0)
                swap = 1;
            if (swap) {
                vfs_dirent_t t = fb_ents[i];
                fb_ents[i] = fb_ents[j];
                fb_ents[j] = t;
            }
        }
    }
    if (n >= FILES_MAX) {
        char m[80];
        snprintf(m, sizeof(m), "Showing the first %d entries", fb_count);
        fb_set_status(m);
    } else {
        fb_status_idle();
    }
}

static int fb_rows_visible(void) {
    if (!fb_win) return 1;
    int h = fb_win->content_h - FILES_TOP - 28;
    if (h < FILES_ROW) return 1;
    return h / FILES_ROW;
}

static void fb_reveal_sel(void) {
    int vis = fb_rows_visible();
    if (fb_sel < fb_scroll) fb_scroll = fb_sel;
    if (fb_sel >= fb_scroll + vis) fb_scroll = fb_sel - vis + 1;
    if (fb_scroll < 0) fb_scroll = 0;
}

static void fb_enter_sel(void) {
    if (fb_sel < 0 || fb_sel >= fb_count) return;
    if (fb_ents[fb_sel].type != VFS_DIRECTORY) {
        char full[600];
        snprintf(full, sizeof(full), "%s%s%s", fb_path,
                 (fb_path[0] && fb_path[strlen(fb_path) - 1] == '/') ? "" : "/",
                 fb_ents[fb_sel].name);
        fb_set_status("Opening...");
        launch_open_path(full, false);
        return;
    }
    fb_join(fb_ents[fb_sel].name);
    fb_reload();
}

static void fb_redraw(void) {
    if (!fb_win || !fb_win->pixels) return;
    int w = fb_win->content_w;
    int h = fb_win->content_h;
    r_target_t t;
    r_target_init(&t, fb_win->pixels, w, h, w);
    r_fill(&t, 0, 0, w, h, 0xFF12161E);
    r_fill(&t, 0, 0, w, 32, 0xFF1A2035);
    r_rrect(&t, 8, 6, 52, 20, 4, 0xFF3DDC97);
    r_text(&t, 22, 8, "Up", 0xFF0B1020);
    {
        int bw = FB_BAR_W(w);
        int maxch = (bw - 12) / 8;
        if (maxch < 4) maxch = 4;
        r_rrect(&t, FB_BAR_X, 5, bw, 22, 4, fb_edit ? 0xFF0B1020 : 0xFF141A2C);
        if (fb_edit) {
            r_rrect_outline(&t, FB_BAR_X, 5, bw, 22, 4, 0xFF3DDC97);
            if (fb_ecur < fb_eoff) fb_eoff = fb_ecur;
            if (fb_ecur > fb_eoff + maxch - 1) fb_eoff = fb_ecur - maxch + 1;
            if (fb_eoff < 0) fb_eoff = 0;
            char vis[160];
            int n = 0;
            for (int i = fb_eoff; fb_ebuf[i] && n < maxch && n < (int)sizeof(vis) - 1; i++)
                vis[n++] = fb_ebuf[i];
            vis[n] = '\0';
            r_text(&t, FB_TXT_X, 8, vis, 0xFFF4F4F5);
            int cx = FB_TXT_X + (fb_ecur - fb_eoff) * 8;
            r_fill(&t, cx, 8, 2, 16, 0xFF3DDC97);
        } else {
            char vis[160];
            int l = (int)strlen(fb_path), st = 0, n = 0;
            if (l > maxch) st = l - maxch;
            for (int i = st; fb_path[i] && n < (int)sizeof(vis) - 1; i++) vis[n++] = fb_path[i];
            vis[n] = '\0';
            r_text(&t, FB_TXT_X, 8, vis, 0xFFF4F4F5);
        }
    }

    r_rrect(&t, w - FB_BTNS, 5, 96, 22, 4, 0xFF2A3148);
    r_text(&t, w - FB_BTNS + 8, 8, "New folder", 0xFFF4F4F5);
    r_rrect(&t, w - 70, 5, 62, 22, 4, fb_clip[0] ? 0xFF1F8A62 : 0xFF1C2436);
    r_text(&t, w - 59, 8, "Paste", fb_clip[0] ? 0xFFF4F4F5 : 0xFF5B677A);

    /* Places */
    r_fill(&t, 0, 32, FB_SIDE, h - 32 - 24, 0xFF161B28);
    for (int i = 0; i < fb_nplaces; i++) {
        int y = FILES_TOP + 4 + i * 26;
        if (y + 24 > h - 24) break;
        bool on = strcmp(fb_path, fb_places[i].path) == 0;
        if (on) {
            r_rrect(&t, 6, y, FB_SIDE - 12, 24, 5, 0xFF1E2740);
            r_fill(&t, 6, y + 4, 3, 16, 0xFF3DDC97);
        }
        r_text(&t, 18, y + 4, fb_places[i].label, on ? 0xFFFFFFFF : 0xFFB8C1CF);
    }

    int vis = fb_rows_visible();
    int rx0 = FB_SIDE + 8, rw = w - rx0 - 16;
    int namech = (rw - 32 - 88) / 8;
    if (namech > 78) namech = 78;
    if (namech < 8) namech = 8;
    for (int row = 0; row < vis; row++) {
        int idx = fb_scroll + row;
        int y = FILES_TOP + row * FILES_ROW;
        if (idx >= fb_count) break;
        bool isdir = fb_ents[idx].type == VFS_DIRECTORY;
        if (fb_dragging && idx == fb_drop_idx) {
            r_fill(&t, rx0, y, rw, FILES_ROW - 2, 0xFF1F4E5F);
            r_rrect_outline(&t, rx0, y, rw, FILES_ROW - 2, 3, 0xFF7DD3FC);
        } else if (idx == fb_sel)
            r_fill(&t, rx0, y, rw, FILES_ROW - 2, 0xFF26345A);
        /* small icon by kind */
        if (isdir) {
            r_fill(&t, rx0 + 6, y + 4, 7, 3, 0xFFFBBF24);
            r_rrect(&t, rx0 + 6, y + 6, 16, 11, 2, 0xFFFBBF24);
        } else {
            static const uint32_t kc[LAUNCH_ICON_COUNT] = {
                0xFF94A3B8, 0xFFFBBF24, 0xFF60A5FA, 0xFF3DDC97, 0xFFF472B6, 0xFFA78BFA, 0xFFF87171 };
            int k = launch_icon_for(fb_ents[idx].name, false);
            r_rrect(&t, rx0 + 8, y + 3, 12, 15, 2, 0xFFE5E9F0);
            r_fill(&t, rx0 + 10, y + 6, 8, 2, kc[k]);
            r_fill(&t, rx0 + 10, y + 9, 8, 2, kc[k]);
            r_fill(&t, rx0 + 10, y + 12, 5, 2, kc[k]);
        }
        char line[80];
        int n = 0;
        const char *s = fb_ents[idx].name;
        while (s[n] && n < namech) { line[n] = s[n]; n++; }
        if (s[n] && n > 3) line[n - 1] = line[n - 2] = '.';
        line[n] = '\0';
        r_text(&t, rx0 + 32, y + 3, line, isdir ? 0xFF7DD3FC : 0xFFE5E9F0);
        char sz[24];
        uint32_t b = fb_ents[idx].size;
        if (isdir) kstrncpy(sz, "folder", sizeof(sz));
        else if (b < 1024) snprintf(sz, sizeof(sz), "%u B", b);
        else if (b < 1024 * 1024) snprintf(sz, sizeof(sz), "%u KB", (b + 1023) / 1024);
        else snprintf(sz, sizeof(sz), "%u MB", (b + 1048575) / 1048576);
        r_text(&t, rx0 + rw - 8 - 8 * (int)strlen(sz), y + 3, sz, 0xFF94A3B8);
    }
    if (fb_count > vis) {               /* scroll position */
        int th = vis * FILES_ROW, bh = th * vis / fb_count;
        if (bh < 16) bh = 16;
        int by = FILES_TOP + (th - bh) * fb_scroll / (fb_count - vis);
        r_fill(&t, w - 9, FILES_TOP, 4, th, 0xFF1A2035);
        r_fill(&t, w - 9, by, 4, bh, 0xFF4A5678);
    }
    r_fill(&t, 0, h - 24, w, 24, 0xFF0E121A);
    r_text(&t, 12, h - 18, fb_status, 0xFF94A3B8);
    if (fb_dragging && fb_press_idx >= 0 && fb_press_idx < fb_count) {
        char g[80];
        snprintf(g, sizeof(g), "%s %s", fb_drop_idx >= 0 ? "Move" : "  ", fb_ents[fb_press_idx].name);
        int gw = (int)strlen(g) * 8 + 12;
        int gx = fb_ptr_x + 14, gy = fb_ptr_y + 6;
        if (gx + gw > w) gx = w - gw;
        if (gy + 20 > h) gy = h - 20;
        r_rrect(&t, gx, gy, gw, 20, 4, fb_drop_idx >= 0 ? 0xFF1F4E5F : 0xFF2A3045);
        r_text(&t, gx + 6, gy + 2, g, 0xFFF4F4F5);
    }
    fb_win->dirty = true;
    fb_need = false;
}

static void fb_request(void) { fb_need = true; }

void files_open(void) {
    if (fb_win && fb_win->id) {
        desktop_focus_window(fb_win);
        fb_request();
        return;
    }
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();
    int x = (sw - FILES_W) / 2;
    int y = (sh - FILES_H) / 3;
    if (x < 16) x = 16;
    if (y < 40) y = 40;
    if (fb_path[0] == '\0')
        kstrncpy(fb_path, vfs_exists("/home/user") ? "/home/user" : "/", sizeof(fb_path));
    fb_win = desktop_create_window(0, x, y, FILES_W, FILES_H, "Files");
    if (!fb_win) return;
    fb_reload();
    klock(&fb_win->content_lock);
    fb_redraw();
    kunlock(&fb_win->content_lock);
    serial_puts("[files] opened\n");
}

/* Open (or retarget) the Files window at folder @path. */
void files_open_path(const char *path) {
    if (path && path[0]) {
        kstrncpy(fb_path, path, sizeof(fb_path));
        int l = (int)strlen(fb_path);
        while (l > 1 && fb_path[l - 1] == '/') fb_path[--l] = '\0';
    }
    serial_printf("[files] open %s\n", fb_path);
    if (fb_win && fb_win->id) {
        fb_reload();
        fb_request();
        desktop_focus_window(fb_win);
        return;
    }
    files_open();
}

bool files_is_open(void) { return fb_win && fb_win->id != 0; }
bool files_is_window(const desktop_window_t *win) {
    return win && fb_win && win == fb_win && fb_win->id != 0;
}
void files_on_window_destroyed(desktop_window_t *win) {
    if (win == fb_win) fb_win = NULL;
}

static char fb_shifted(char c) {
    if (c >= 'a' && c <= 'z') return (char)(c - 32);
    switch (c) {
    case '1': return '!'; case '2': return '@'; case '3': return '#'; case '4': return '$';
    case '5': return '%'; case '6': return '^'; case '7': return '&'; case '8': return '*';
    case '9': return '('; case '0': return ')'; case '-': return '_'; case '=': return '+';
    case '[': return '{'; case ']': return '}'; case '\\': return '|'; case ';': return ':';
    case '\'': return '"'; case ',': return '<'; case '.': return '>'; case '/': return '?';
    case '`': return '~';
    default: return c;
    }
}

static void fb_edit_begin(int rx) {
    fb_edit = true;
    kstrncpy(fb_ebuf, fb_path, sizeof(fb_ebuf));
    int l = (int)strlen(fb_ebuf);
    int maxch = (FB_BAR_W(fb_win ? fb_win->content_w : FILES_W) - 12) / 8;
    fb_eoff = l > maxch - 1 ? l - maxch + 1 : 0;
    int c = fb_eoff + (rx - FB_TXT_X + 4) / 8;
    if (c < 0) c = 0;
    if (c > l) c = l;
    fb_ecur = c;
    fb_set_status("Edit the path: Enter opens, Esc cancels");
}

static void fb_edit_end(void) {
    fb_edit = false;
    fb_status_idle();
}

/* Normalize @in (absolute, or relative to the current folder) into @out:
 * collapses //, ., .. and strips the trailing slash. */
static void fb_normalize(const char *in, char *out, int cap) {
    char tmp[1024];
    int n = 0;
    if (in[0] != '/') {
        for (int i = 0; fb_path[i] && n < 1000; i++) tmp[n++] = fb_path[i];
        if (n < 1000) tmp[n++] = '/';
    }
    for (int i = 0; in[i] && n < 1020; i++) tmp[n++] = in[i];
    tmp[n] = '\0';
    int o = 0;
    out[o++] = '/';
    int i = 0;
    while (tmp[i]) {
        while (tmp[i] == '/') i++;
        if (!tmp[i]) break;
        int s = i;
        while (tmp[i] && tmp[i] != '/') i++;
        int len = i - s;
        if (len == 1 && tmp[s] == '.') continue;
        if (len == 2 && tmp[s] == '.' && tmp[s + 1] == '.') {
            if (o > 1) { o--; while (o > 1 && out[o - 1] != '/') o--; if (o > 1) o--; }
            if (o < 1) o = 1;
            continue;
        }
        if (o > 1 && o < cap - 1) out[o++] = '/';
        for (int k = 0; k < len && o < cap - 1; k++) out[o++] = tmp[s + k];
    }
    out[o] = '\0';
}

static void fb_edit_commit(void) {
    char p[512];
    char m[160];
    while (fb_ebuf[0] == ' ') memmove(fb_ebuf, fb_ebuf + 1, strlen(fb_ebuf));
    int l = (int)strlen(fb_ebuf);
    while (l > 0 && fb_ebuf[l - 1] == ' ') fb_ebuf[--l] = '\0';
    if (!fb_ebuf[0]) { fb_edit_end(); return; }
    fb_normalize(fb_ebuf, p, sizeof(p));
    static vfs_dirent_t probe[4];
    int n = vfs_readdir(p, probe, 4);
    if (n < 0) {
        snprintf(m, sizeof(m), vfs_exists(p) ? "Not a folder: %s" : "No such folder: %s", p);
        desktop_toast(m);
        serial_printf("[files] path bar: bad path '%s' (%s)\n", fb_ebuf, p);
        fb_set_status("Bad path - fix it or press Esc");
        return;                         /* stay in edit mode */
    }
    serial_printf("[files] path bar: go %s\n", p);
    kstrncpy(fb_path, p, sizeof(fb_path));
    fb_edit = false;
    fb_reload();
}

static void fb_edit_key(int32_t k) {
    int l = (int)strlen(fb_ebuf);
    if (k == SDLK_RETURN || k == '\n') { fb_edit_commit(); return; }
    if (k == SDLK_ESCAPE) { fb_edit_end(); return; }
    if (k == SDLK_LEFT)  { if (fb_ecur > 0) fb_ecur--; return; }
    if (k == SDLK_RIGHT) { if (fb_ecur < l) fb_ecur++; return; }
    if (k == SDLK_HOME)  { fb_ecur = 0; return; }
    if (k == SDLK_END)   { fb_ecur = l; return; }
    if (k == SDLK_BACKSPACE) {
        if (fb_ecur > 0) { memmove(fb_ebuf + fb_ecur - 1, fb_ebuf + fb_ecur, (size_t)(l - fb_ecur + 1)); fb_ecur--; }
        return;
    }
    if (k == 127) {                     /* Delete */
        if (fb_ecur < l) memmove(fb_ebuf + fb_ecur, fb_ebuf + fb_ecur + 1, (size_t)(l - fb_ecur));
        return;
    }
    if (k == '\t') return;
    if (k >= 32 && k < 127 && l < (int)sizeof(fb_ebuf) - 1) {
        char c = (char)k;
        if (fb_shift) c = fb_shifted(c);
        memmove(fb_ebuf + fb_ecur + 1, fb_ebuf + fb_ecur, (size_t)(l - fb_ecur + 1));
        fb_ebuf[fb_ecur++] = c;
    }
}

static void fb_path_join(char *out, int cap, const char *dir, const char *name);
static int  fb_ci_eq_n(const char *a, const char *b, int n);
extern int  fat32_sync(void);

/* ---- background copy / delete ---------------------------------------------
 * One job at a time, a slice of work per desktop frame (files_tick), so a big
 * folder never freezes the desktop. */
enum { FJ_NONE = 0, FJ_COPY, FJ_DELETE };
#define FJ_DEPTH  24
#define FJ_CHUNK  (64u * 1024u)
#define FJ_SLICE_MS 10
static int  fj_kind;
static bool fj_cancel;
static char fj_src[512], fj_dst[512];       /* current folder on each side */
static int  fj_pos[FJ_DEPTH], fj_level;
static vfs_dirent_t *fj_ents;               /* listing of fj_src */
static int  fj_nents;
static int  fj_in = -1, fj_out = -1;
static char fj_file[512];                   /* file being written */
static uint8_t *fj_buf;
static int  fj_items;
static uint64_t fj_bytes;
static char fj_name[VFS_MAX_NAME];

static bool fj_list(void) {
    if (fj_ents) { kfree(fj_ents); fj_ents = NULL; }
    fj_nents = vfs_readdir_alloc(fj_src, &fj_ents, 0);
    return fj_nents >= 0;
}

static void fj_up(char *p) {
    int l = (int)strlen(p);
    while (l > 1 && p[l - 1] != '/') l--;
    p[l > 1 ? l - 1 : 1] = '\0';
}

static bool fj_push(char *p, const char *name) {
    int l = (int)strlen(p), nl = (int)strlen(name);
    if (l + nl + 2 > 510) return false;
    if (!(l == 1 && p[0] == '/')) p[l++] = '/';
    memcpy(p + l, name, (size_t)nl + 1);
    return true;
}

static bool fb_move_dir;
static bool fj_move;                        /* copy half of a cross-disk move */
static char fj_move_src[512];
static void fj_end(const char *err) {
    char m[96], nm[40];
    bool move = fj_move && fj_kind == FJ_COPY && !err;
    fj_move = false;
    if (fj_in >= 0)  vfs_close(fj_in);
    if (fj_out >= 0) { vfs_close(fj_out); if (err) vfs_unlink(fj_file); }  /* no half files */
    fj_in = fj_out = -1;
    if (fj_ents) { kfree(fj_ents); fj_ents = NULL; }
    if (fj_buf)  { kfree(fj_buf); fj_buf = NULL; }
    kstrncpy(nm, fj_name, sizeof(nm));
    if (err)
        snprintf(m, sizeof(m), "%s %s: %s", fj_kind != FJ_COPY ? "Delete" : fj_move ? "Move" : "Copy", nm, err);
    else
        snprintf(m, sizeof(m), "%s %s", fj_kind != FJ_COPY ? "Deleted" : fj_move ? "Moved" : "Copied", nm);
    serial_printf("[files] job done: %s (%d items)\n", m, fj_items);
    fj_kind = FJ_NONE;
    fat32_sync();
    vfs_sync_all();
    desktop_toast(m);
    desktop_icons_changed();
    if (files_is_open()) { fb_last_check = 0; fb_set_status(m); fb_request(); }
    if (move) {                             /* copied: now remove the original */
        if (fb_move_dir) files_delete_tree(fj_move_src);
        else if (vfs_unlink(fj_move_src) != 0) desktop_toast("Copied, but the original could not be removed");
    }
}

static const char *fj_open_file(const char *src, const char *dst) {
    fj_in = vfs_open(src, VFS_O_READ);
    if (fj_in < 0) return "cannot read a file";
    fj_out = vfs_open(dst, VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    if (fj_out < 0) return "cannot create a file";
    kstrncpy(fj_file, dst, sizeof(fj_file));
    return NULL;
}

/* One step.  NULL = go on, "" = finished, else an error text. */
static const char *fj_step(void) {
    if (fj_in >= 0) {                           /* copying file data */
        int n = vfs_read(fj_in, fj_buf, FJ_CHUNK);
        if (n < 0) return "read error";
        for (int o = 0; o < n; ) {
            int k = vfs_write(fj_out, fj_buf + o, (uint32_t)(n - o));
            if (k <= 0) return "disk full or write error";
            o += k;
        }
        fj_bytes += (uint64_t)n;
        if (n > 0) return NULL;
        vfs_close(fj_in); fj_in = -1;
        int rc = vfs_close(fj_out); fj_out = -1;
        if (rc < 0) { vfs_unlink(fj_file); return "write error"; }
        fj_items++;
        return fj_level < 0 ? "" : NULL;
    }
    int i = fj_pos[fj_level];
    while (i < fj_nents && (strcmp(fj_ents[i].name, ".") == 0 || strcmp(fj_ents[i].name, "..") == 0)) i++;
    if (i >= fj_nents) {                        /* folder finished */
        if (fj_kind == FJ_DELETE && vfs_rmdir(fj_src) != 0) return "a folder could not be removed";
        fj_items++;
        if (fj_level == 0) return "";
        fj_level--;
        fj_up(fj_src);
        if (fj_kind == FJ_COPY) fj_up(fj_dst);
        if (!fj_list()) return "cannot list a folder";
        /* deleting shrinks the listing: always restart at the front */
        if (fj_kind == FJ_DELETE) fj_pos[fj_level] = 0;
        return NULL;
    }
    fj_pos[fj_level] = i + 1;
    const vfs_dirent_t *e = &fj_ents[i];
    if (e->type == VFS_DIRECTORY && !(fj_kind == FJ_DELETE && e->lnk)) {
        if (fj_level + 1 >= FJ_DEPTH) return "folders are nested too deep";
        char nm[VFS_MAX_NAME];
        kstrncpy(nm, e->name, sizeof(nm));
        if (!fj_push(fj_src, nm)) return "path too long";
        if (fj_kind == FJ_COPY) {
            if (!fj_push(fj_dst, nm)) return "path too long";
            if (vfs_mkdir(fj_dst) != 0) return "cannot create a folder";
        }
        fj_pos[++fj_level] = 0;
        return fj_list() ? NULL : "cannot list a folder";
    }
    static char a[768], b[768];
    fb_path_join(a, sizeof(a), fj_src, e->name);
    if (fj_kind == FJ_DELETE) {
        if (vfs_unlink(a) != 0) return "a file could not be removed";
        fj_items++;
        return NULL;
    }
    fb_path_join(b, sizeof(b), fj_dst, e->name);
    if (strlen(b) >= sizeof(fj_file)) return "path too long";
    return fj_open_file(a, b);
}

static bool fj_begin(int kind, const char *src) {
    if (fj_kind) { desktop_toast("Another copy or delete is still running"); return false; }
    fj_kind = kind;
    fj_cancel = false;
    fj_items = 0;
    fj_bytes = 0;
    fj_level = 0;
    fj_pos[0] = 0;
    kstrncpy(fj_src, src, sizeof(fj_src));
    const char *nm = src;
    for (const char *q = src; *q; q++) if (*q == '/' && q[1]) nm = q + 1;
    kstrncpy(fj_name, nm, sizeof(fj_name));
    serial_printf("[files] job %s %s\n", kind == FJ_COPY ? "copy" : "delete", src);
    return true;
}

bool files_delete_tree(const char *path) {
    if (!path || path[0] != '/' || !path[1]) return true;       /* never / itself */
    if (!fj_begin(FJ_DELETE, path)) return true;
    if (!fj_list()) fj_end("cannot list the folder");
    return true;
}

/* "name.ext" -> "name copy.ext", "name copy 2.ext", ... free in @dir. */
static bool fb_free_name(const char *dir, const char *name, char *out, int cap) {
    fb_path_join(out, cap, dir, name);
    if (!vfs_exists(out)) return true;
    char stem[VFS_MAX_NAME], nn[VFS_MAX_NAME + 24];
    kstrncpy(stem, name, sizeof(stem));
    int dot = -1;
    for (int i = 1; stem[i]; i++) if (stem[i] == '.') dot = i;
    const char *ext = "";
    if (dot > 0) { ext = name + dot; stem[dot] = '\0'; }
    for (int k = 1; k < 100; k++) {
        if (k == 1) snprintf(nn, sizeof(nn), "%s copy%s", stem, ext);
        else        snprintf(nn, sizeof(nn), "%s copy %d%s", stem, k, ext);
        fb_path_join(out, cap, dir, nn);
        if (!vfs_exists(out)) return true;
    }
    return false;
}

static bool fb_sel_path(char *out, int cap) {
    if (fb_sel < 0 || fb_sel >= fb_count) return false;
    fb_path_join(out, cap, fb_path, fb_ents[fb_sel].name);
    return true;
}

static void fb_clip_set(bool cut) {
    char p[600], m[80];
    if (!fb_sel_path(p, sizeof(p)) || strlen(p) >= sizeof(fb_clip)) return;
    kstrncpy(fb_clip, p, sizeof(fb_clip));
    fb_clip_cut = cut;
    fb_clip_dir = fb_ents[fb_sel].type == VFS_DIRECTORY;
    char nm[40];
    kstrncpy(nm, fb_ents[fb_sel].name, sizeof(nm));
    snprintf(m, sizeof(m), "%s: %s.  Paste it in any folder", cut ? "Cut" : "Copied", nm);
    fb_set_status(m);
}

static void fb_paste(void) {
    char m[200], dst[768];
    if (!fb_clip[0]) { fb_set_status("Nothing to paste: copy a file first"); return; }
    if (!vfs_exists(fb_clip)) {
        fb_clip[0] = '\0';
        fb_set_status("The copied item no longer exists");
        return;
    }
    bool xmove = false;                     /* other disk: copy, then delete */
    int mrc = 0;
    if (fb_clip_cut) {
        fb_move_rc = 0;
        mrc = files_move_into(fb_clip, fb_path, m, sizeof(m));
        xmove = mrc != 0 && fb_move_rc == -18;                  /* EXDEV */
    }
    if (fb_clip_cut && !xmove) {
        int rc = mrc;
        desktop_toast(m);
        if (rc == 0) { fb_clip[0] = '\0'; fb_reload(); desktop_icons_changed(); }
        fb_set_status(m);
        return;
    }
    int sl = (int)strlen(fb_clip);
    if (fb_clip_dir && fb_ci_eq_n(fb_path, fb_clip, sl) &&
        (fb_path[sl] == '\0' || fb_path[sl] == '/')) {
        fb_set_status("Can't copy a folder into itself");
        return;
    }
    const char *nm = fb_clip;
    for (const char *q = fb_clip; *q; q++) if (*q == '/' && q[1]) nm = q + 1;
    if (!fb_free_name(fb_path, nm, dst, sizeof(dst)) || strlen(dst) >= sizeof(fj_dst)) {
        fb_set_status("No free name for the copy");
        return;
    }
    if (!fj_begin(FJ_COPY, fb_clip)) return;
    kstrncpy(fj_dst, dst, sizeof(fj_dst));
    fj_buf = (uint8_t *)kalloc(FJ_CHUNK);
    const char *err = fj_buf ? NULL : "out of memory";
    if (!err && fb_clip_dir) {
        if (vfs_mkdir(fj_dst) != 0) err = "cannot create the folder here";
        else if (!fj_list()) err = "cannot list the folder";
    } else if (!err) {
        fj_level = -1;                  /* single file */
        err = fj_open_file(fb_clip, dst);
    }
    if (xmove && !err) {
        fj_move = true;
        fb_move_dir = fb_clip_dir;
        kstrncpy(fj_move_src, fb_clip, sizeof(fj_move_src));
        fb_clip[0] = '\0';
    }
    if (err) fj_end(err);
}

static bool fj_tick(void) {
    if (!fj_kind) return false;
    uint64_t t0 = ktime_now_ms();
    const char *r = NULL;
    do {
        r = fj_cancel ? "cancelled" : fj_step();
    } while (!r && ktime_now_ms() - t0 < FJ_SLICE_MS);
    if (r) { fj_end(r[0] ? r : NULL); return true; }
    static uint64_t shown;
    if (t0 - shown > 200 && files_is_open()) {
        char m[80], nm[28];
        shown = t0;
        kstrncpy(nm, fj_name, sizeof(nm));
        if (fj_kind == FJ_COPY)
            snprintf(m, sizeof(m), "Copying %s: %d items, %u KB (Esc stops)", nm, fj_items,
                     (unsigned)(fj_bytes / 1024));
        else
            snprintf(m, sizeof(m), "Deleting %s: %d items (Esc stops)", nm, fj_items);
        fb_set_status(m);
        fb_request();
    }
    return true;
}

static void fb_ask_delete(void) {
    char p[600];
    if (fb_sel_path(p, sizeof(p)) && strlen(p) < 320)
        desktop_ask_delete(p, fb_ents[fb_sel].type == VFS_DIRECTORY);
}

/* The desktop's rename dialog finished: keep that entry selected, so a
 * following Delete or Copy acts on the file the user just named. */
void files_note_renamed(const char *from, const char *to) {
    char a[768];
    if (!files_is_open() || fb_sel < 0 || fb_sel >= fb_count) return;
    fb_path_join(a, sizeof(a), fb_path, fb_ents[fb_sel].name);
    if (strcmp(a, from) != 0) return;
    const char *nm = to;
    for (const char *q = to; *q; q++) if (*q == '/') nm = q + 1;
    fb_reload();
    for (int i = 0; i < fb_count; i++)
        if (!strcmp(fb_ents[i].name, nm)) fb_sel = i;
    fb_reveal_sel();
    fb_request();
}

void files_rename_selected(void) {
    char p[600];
    if (files_is_open() && !fb_edit && fb_sel_path(p, sizeof(p)) && strlen(p) < 320)
        desktop_ask_rename(p, fb_ents[fb_sel].type == VFS_DIRECTORY);
}

static void fb_new(bool folder) {
    char p[768], m[96];
    if (!fb_free_name(fb_path, folder ? "New folder" : "new.txt", p, sizeof(p))) return;
    int rc = folder ? vfs_mkdir(p) : vfs_create(p);
    if (rc == 0) fat32_sync();
    serial_printf("[files] new %s %s rc=%d\n", folder ? "folder" : "file", p, rc);
    const char *nm = p;
    for (const char *q = p; *q; q++) if (*q == '/' && q[1]) nm = q + 1;
    fb_reload();
    for (int i = 0; i < fb_count; i++) if (strcmp(fb_ents[i].name, nm) == 0) fb_sel = i;
    fb_reveal_sel();
    snprintf(m, sizeof(m), rc == 0 ? "Created %s.  F2 renames it" : "Could not create %s here", nm);
    fb_set_status(m);
    desktop_icons_changed();
    fb_request();
}

static const char *const fb_menu_item[] = {
    "Open", "Open in text editor", "Copy", "Cut", "Rename", "Delete" };
static const char *const fb_menu_blank[] = {
    "New folder", "New text file", "Paste", "Open terminal here", "Show/hide dot files" };

static void fb_menu_item_cb(int i) {
    char p[600];
    if (!files_is_open() || !fb_sel_path(p, sizeof(p))) return;
    switch (i) {
    case 0: fb_enter_sel(); break;
    case 1:
        if (fb_ents[fb_sel].type == VFS_DIRECTORY) fb_set_status("That is a folder");
        else notepad_open_path(p);
        break;
    case 2: fb_clip_set(false); break;
    case 3: fb_clip_set(true); break;
    case 4: files_rename_selected(); break;
    case 5: fb_ask_delete(); break;
    }
    fb_request();
}

static void fb_menu_blank_cb(int i) {
    if (!files_is_open()) return;
    switch (i) {
    case 0: fb_new(true); break;
    case 1: fb_new(false); break;
    case 2: fb_paste(); break;
    case 3: kterm_open_in(fb_path); break;
    case 4: fb_hidden = !fb_hidden; fb_reload(); break;
    }
    fb_request();
}

void files_request_redraw(const desktop_window_t *win) {
    if (files_is_window(win)) { fb_reveal_sel(); fb_request(); }
}

void files_on_key(int32_t keycode, bool pressed) {
    if (keycode == SDLK_LSHIFT || keycode == SDLK_RSHIFT) { fb_shift = pressed; return; }
    if (keycode == SDLK_LCTRL || keycode == SDLK_RCTRL) { fb_ctrl = pressed; return; }
    if (!files_is_open() || !pressed) return;
    if (!fb_edit && fb_ctrl) {
        if (keycode == 'c') fb_clip_set(false);
        else if (keycode == 'x') fb_clip_set(true);
        else if (keycode == 'v') fb_paste();
        fb_request();
        return;
    }
    if (!fb_edit && keycode == 127) { fb_ask_delete(); return; }
    if (!fb_edit && keycode == SDLK_ESCAPE && fj_kind) { fj_cancel = true; return; }
    if (!fb_edit && keycode > ' ' && keycode <= 'z') {      /* type a name to jump to it */
        static char ty[24];
        static int tn;
        static uint64_t tt;
        uint64_t now = ktime_now_ms();
        if (now - tt > 1000 || tn >= (int)sizeof(ty) - 1) tn = 0;
        tt = now;
        ty[tn++] = (char)keycode;
        bool same = true;                       /* "aaa": step through the a's */
        for (int i = 1; i < tn; i++) if (ty[i] != ty[0]) same = false;
        int len = same ? 1 : tn;
        for (int k = same ? 1 : 0; k <= fb_count && fb_count; k++) {
            int i = ((fb_sel < 0 ? 0 : fb_sel) + k) % fb_count, j = 0;
            for (; j < len; j++) {
                char c = fb_ents[i].name[j];
                if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
                if (c != ty[j]) break;
            }
            if (j == len) { fb_sel = i; fb_reveal_sel(); fb_request(); break; }
        }
        return;
    }
    if (fb_edit) { fb_edit_key(keycode); fb_request(); return; }
    if (keycode == SDLK_UP) {
        if (fb_sel > 0) fb_sel--;
        fb_reveal_sel();
        fb_request();
        return;
    }
    if (keycode == SDLK_DOWN) {
        if (fb_sel + 1 < fb_count) fb_sel++;
        fb_reveal_sel();
        fb_request();
        return;
    }
    if (keycode == SDLK_RETURN || keycode == '\n') {
        fb_enter_sel();
        fb_request();
        return;
    }
    if (keycode == SDLK_BACKSPACE) {
        fb_parent();
        fb_reload();
        fb_request();
        return;
    }
}

/* ---- move (drag-and-drop) ------------------------------------------------ */

static void fb_path_join(char *out, int cap, const char *dir, const char *name) {
    int l = (int)strlen(dir);
    snprintf(out, (size_t)cap, "%s%s%s", dir, (l > 0 && dir[l - 1] == '/') ? "" : "/", name);
}

static int fb_ci_eq_n(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
        if (!x) return 1;
    }
    return 1;
}

/* Move @src (file or folder) into folder @dstdir.  Refuses moving a folder
 * into itself or its own subtree, and never overwrites an existing entry.
 * On return @msg holds a user-facing result.  0 on success. */
int files_move_into(const char *src, const char *dstdir, char *msg, int cap) {
    const char *base = src;
    for (const char *q = src; *q; q++) if (*q == '/' && q[1]) base = q + 1;
    char name[VFS_MAX_NAME];
    int bl = 0;
    while (base[bl] && base[bl] != '/' && bl < VFS_MAX_NAME - 1) { name[bl] = base[bl]; bl++; }
    name[bl] = '\0';
    int sl = (int)strlen(src);
    while (sl > 1 && src[sl - 1] == '/') sl--;
    int dl = (int)strlen(dstdir);
    if (dl >= sl && fb_ci_eq_n(dstdir, src, sl) && (dstdir[sl] == '\0' || dstdir[sl] == '/')) {
        snprintf(msg, (size_t)cap, "Can't move \"%s\" into itself", name);
        return -1;
    }
    /* already directly in dstdir? */
    int pl = (int)(base - src);
    while (pl > 1 && src[pl - 1] == '/') pl--;
    if (pl == dl && fb_ci_eq_n(src, dstdir, pl)) {
        snprintf(msg, (size_t)cap, "\"%s\" is already there", name);
        return -1;
    }
    char dst[600];
    fb_path_join(dst, sizeof(dst), dstdir, name);
    if (vfs_exists(dst)) {
        snprintf(msg, (size_t)cap, "Move failed: \"%s\" already exists there", name);
        return -1;
    }
    int rc = fb_move_rc = vfs_rename(src, dst);
    serial_printf("[files] move %s -> %s rc=%d\n", src, dst, rc);
    if (rc != 0) {
        snprintf(msg, (size_t)cap, "Move failed (%d): %s", rc, name);
        return -1;
    }
    fat32_sync();
    const char *dn = dstdir;
    for (const char *q = dstdir; *q; q++) if (*q == '/' && q[1]) dn = q + 1;
    snprintf(msg, (size_t)cap, "Moved \"%s\" to %s", name, dn);
    return 0;
}

static void fb_do_drop(int from, int to) {
    if (from < 0 || from >= fb_count || to < 0 || to >= fb_count || from == to) return;
    if (fb_ents[to].type != VFS_DIRECTORY) return;
    char src[600], dst[600], m[200];
    fb_path_join(src, sizeof(src), fb_path, fb_ents[from].name);
    fb_path_join(dst, sizeof(dst), fb_path, fb_ents[to].name);
    int rc = files_move_into(src, dst, m, sizeof(m));
    desktop_toast(m);
    fb_set_status(m);
    if (rc == 0) {
        char keep[VFS_MAX_NAME];
        kstrncpy(keep, fb_ents[to].name, sizeof(keep));
        int scroll = fb_scroll;
        char st[80];
        kstrncpy(st, fb_status, sizeof(st));
        fb_reload();
        for (int i = 0; i < fb_count; i++)
            if (strcmp(fb_ents[i].name, keep) == 0) { fb_sel = i; break; }
        fb_scroll = scroll;
        fb_reveal_sel();
        fb_set_status(st);
        desktop_icons_changed();
    }
}

static int fb_row_at(int ry) {
    if (!fb_win || ry < FILES_TOP || ry >= fb_win->content_h - 24) return -1;
    int row = (ry - FILES_TOP) / FILES_ROW;
    if (row >= fb_rows_visible()) return -1;
    int idx = fb_scroll + row;
    return (idx >= 0 && idx < fb_count) ? idx : -1;
}

void files_on_pointer(const desktop_ptr_event_t *ev) {
    if (!files_is_open() || !fb_win || !ev) return;
    int rx = ev->x, ry = ev->y;
    if (ev->type == DESKTOP_PTR_WHEEL) { files_on_wheel(ev->wheel); return; }
    if (ev->type == DESKTOP_PTR_MOVE) {
        fb_ptr_x = rx; fb_ptr_y = ry;
        if (fb_press_idx < 0) return;
        int dx = rx - fb_press_x, dy = ry - fb_press_y;
        if (!fb_dragging && (dx > 4 || dx < -4 || dy > 4 || dy < -4)) {
            fb_dragging = true;
            serial_printf("[files] drag start %s\n", fb_ents[fb_press_idx].name);
        }
        if (fb_dragging) {
            int t = fb_row_at(ry);
            if (t == fb_press_idx || (t >= 0 && fb_ents[t].type != VFS_DIRECTORY)) t = -1;
            fb_drop_idx = t;
            fb_request();
        }
        return;
    }
    if (ev->button == 2 && ev->type == DESKTOP_PTR_DOWN) {
        if (fb_edit) fb_edit_end();
        fb_press_idx = -1; fb_dragging = false;
        if (ry < 32 || rx < FB_SIDE) { fb_request(); return; }
        int ox, oy, idx = fb_row_at(ry);
        desktop_client_origin(fb_win, &ox, &oy);
        if (idx >= 0) {
            fb_sel = idx;
            desktop_context_menu(ox + rx, oy + ry, fb_menu_item,
                                 (int)(sizeof(fb_menu_item) / sizeof(fb_menu_item[0])), fb_menu_item_cb);
        } else {
            desktop_context_menu(ox + rx, oy + ry, fb_menu_blank,
                                 (int)(sizeof(fb_menu_blank) / sizeof(fb_menu_blank[0])), fb_menu_blank_cb);
        }
        fb_request();
        return;
    }
    if (ev->button != 1) return;
    if (ev->type == DESKTOP_PTR_DOWN) {
        fb_press_idx = -1; fb_dragging = false; fb_drop_idx = -1;
        fb_ptr_x = rx; fb_ptr_y = ry;
        if (ry >= 4 && ry < 30 && rx >= 8 && rx < 64) {
            if (fb_edit) fb_edit_end();
            fb_parent();
            fb_reload();
            fb_request();
            return;
        }
        if (ry >= 4 && ry < 30 && rx >= fb_win->content_w - FB_BTNS) {
            if (fb_edit) fb_edit_end();
            if (rx < fb_win->content_w - 76) fb_new(true);
            else fb_paste();
            fb_request();
            return;
        }
        if (rx < FB_SIDE && ry >= FILES_TOP) {
            int i = (ry - FILES_TOP - 4) / 26;
            if (fb_edit) fb_edit_end();
            if (ry >= FILES_TOP + 4 && i < fb_nplaces) {
                kstrncpy(fb_path, fb_places[i].path, sizeof(fb_path));
                if (i < 5) vfs_mkdir_p(fb_path);        /* standard home folders */
                serial_printf("[files] place %s\n", fb_path);
                fb_reload();
            }
            fb_request();
            return;
        }
        if (ry >= 4 && ry < 30 && rx >= FB_BAR_X) {
            if (!fb_edit) fb_edit_begin(rx);
            else {
                int l = (int)strlen(fb_ebuf);
                int c = fb_eoff + (rx - FB_TXT_X + 4) / 8;
                fb_ecur = c < 0 ? 0 : (c > l ? l : c);
            }
            fb_request();
            return;
        }
        if (fb_edit) { fb_edit_end(); fb_request(); }   /* click elsewhere = revert */
        int idx = fb_row_at(ry);
        if (idx < 0) return;
        fb_sel = idx;
        fb_press_idx = idx;
        fb_press_x = rx; fb_press_y = ry;
        fb_request();
        return;
    }
    if (ev->type == DESKTOP_PTR_UP) {
        int from = fb_press_idx;
        bool drag = fb_dragging;
        int to = fb_drop_idx;
        fb_press_idx = -1; fb_dragging = false; fb_drop_idx = -1;
        if (from < 0) return;
        if (drag) {
            if (to >= 0) fb_do_drop(from, to);
            else serial_printf("[files] drag cancelled\n");
        } else if (fb_row_at(ry) == from) {
            fb_sel = from;
            if (ev->clicks >= 2) fb_enter_sel();
        }
        fb_request();
    }
}

/* Legacy entry point: left press only. */
void files_on_mouse(int rx, int ry, bool down) {
    desktop_ptr_event_t ev = { down ? DESKTOP_PTR_DOWN : DESKTOP_PTR_UP, rx, ry, 1, 1, 0, 0 };
    files_on_pointer(&ev);
}

/* Wheel: positive = up; 3 rows per step. */
void files_on_wheel(int steps) {
    if (!files_is_open() || !steps) return;
    int vis = fb_rows_visible();
    int max = fb_count - vis;
    if (max < 0) max = 0;
    fb_scroll -= steps * 3;
    if (fb_scroll < 0) fb_scroll = 0;
    if (fb_scroll > max) fb_scroll = max;
    fb_request();
}

/* Re-read the folder once a second; reload (keeping the selected name) if
 * something created/renamed/deleted entries behind our back. */
static void fb_autorefresh(void) {
    uint64_t now = ktime_now_ms();
    if (now - fb_last_check < 1000 || fb_press_idx >= 0) return;
    fb_last_check = now;
    static vfs_dirent_t *tmp;
    if (!tmp) tmp = (vfs_dirent_t *)kalloc(sizeof(vfs_dirent_t) * FILES_MAX);
    if (!tmp || !fb_ents) return;
    int n = vfs_readdir(fb_path, tmp, FILES_MAX);
    if (n < 0 || fb_signature(tmp, n) == fb_sig) return;
    char keep[VFS_MAX_NAME] = "";
    if (fb_sel >= 0 && fb_sel < fb_count) kstrncpy(keep, fb_ents[fb_sel].name, sizeof(keep));
    int scroll = fb_scroll;
    fb_reload();
    for (int i = 0; i < fb_count && keep[0]; i++)
        if (strcmp(fb_ents[i].name, keep) == 0) { fb_sel = i; break; }
    fb_scroll = scroll;
    fb_reveal_sel();
    serial_printf("[files] %s changed, reloaded (%d entries)\n", fb_path, fb_count);
    fb_need = true;
}

bool files_tick(void) {
    fj_tick();
    if (files_is_open()) fb_autorefresh();
    if (!files_is_open() || !fb_need) return false;
    klock(&fb_win->content_lock);
    fb_redraw();
    kunlock(&fb_win->content_lock);
    return true;
}
