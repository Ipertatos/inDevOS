/* panic_screen.c - readable kernel panic screen (release item: easy problem
 * reports).  Called from exc_report() after the panic text is already in the
 * RAM log / COM1 and the boot log file flush was attempted.  Lock-free: draws
 * straight into the scanout surface, then asks the GPU to present once. */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "registers.h"
#include "gpu_hal.h"
#include "limine.h"
#include "smp.h"
#include "thread.h"
#include "kernel_symtab.h"
#include "bootlog.h"
#include "term.h"

extern int snprintf(char *buf, size_t n, const char *fmt, ...);
extern const uint8_t font_16x8[128][16];
extern struct limine_framebuffer *fb;
extern thread_t *scheduler_get_current_thread(void);

static uint32_t *ps_px; static uint32_t ps_w, ps_h, ps_ppl;
static volatile int ps_active;

static void ps_glyph(uint32_t x, uint32_t y, char c, uint32_t fg, uint32_t bg, int s) {
    if (c < 32 || c > 126) c = '?';
    const uint8_t *b = font_16x8[(unsigned char)c - 32];
    for (int r = 0; r < 16 * s; r++) {
        uint32_t yy = y + r; if (yy >= ps_h) return;
        uint8_t line = b[r / s];
        for (int col = 0; col < 8 * s; col++) {
            uint32_t xx = x + col; if (xx >= ps_w) break;
            ps_px[yy * ps_ppl + xx] = (line & (0x80 >> (col / s))) ? fg : bg;
        }
    }
}
static uint32_t ps_y;
static void ps_line(const char *t, uint32_t fg, int s) {
    uint32_t x = 32;
    for (; *t; t++) { if (x + 8 * s >= ps_w) break; ps_glyph(x, ps_y, *t, fg, 0x00102a4a, s); x += 8 * s; }
    ps_y += 18 * s;
}

static bool ps_kaddr(uint64_t a) { return a >= 0xffffffff80000000ull && a < 0xfffffffffffff000ull; }
/* frame pointers live on kernel stacks (HHDM / heap: anywhere in the high half) */
static bool ps_kstack(uint64_t a) { return a >= 0xffff800000000000ull && a < 0xfffffffffffff000ull; }

void panic_screen_show(registers_t *r, const char *what, uint64_t cr2) {
    if (__atomic_exchange_n(&ps_active, 1, __ATOMIC_ACQ_REL)) return;   /* first CPU only */
    static char b[160];
    static char bt[640];
    /* backtrace (frame pointers are kept: -fno-omit-frame-pointer) */
    uint64_t frames[8]; int nf = 0;
    uint64_t rbp = r->rbp;
    for (int i = 0; i < 8 && ps_kstack(rbp) && !(rbp & 7); i++) {
        uint64_t *f = (uint64_t *)rbp;
        uint64_t ret = f[1];
        if (!ps_kaddr(ret)) break;
        frames[nf++] = ret;
        if (f[0] <= rbp) break;
        rbp = f[0];
    }
    int o = snprintf(bt, sizeof(bt), "[PANIC] backtrace:");
    for (int i = 0; i < nf && o < (int)sizeof(bt) - 64; i++)
        o += snprintf(bt + o, sizeof(bt) - o, " %s(0x%llx)", lookup_symbol(frames[i]),
                      (unsigned long long)frames[i]);
    snprintf(bt + o, sizeof(bt) - o, "\n");
    bootlog_panic_puts(bt);

    gpu_surface_t *s = gpu_hal_get_primary_surface();
    if (s && s->pixels && s->bpp == 32) { ps_px = s->pixels; ps_w = s->width; ps_h = s->height; ps_ppl = s->pitch / 4; }
    else if (fb && fb->bpp == 32) { ps_px = (uint32_t *)fb->address; ps_w = fb->width; ps_h = fb->height; ps_ppl = fb->pitch / 4; }
    else return;
    for (uint32_t y = 0; y < ps_h; y++) for (uint32_t x = 0; x < ps_w; x++) ps_px[y * ps_ppl + x] = 0x00102a4a;
    int sc = ps_w >= 1600 ? 2 : 1;
    ps_y = 32;
    ps_line(":( inDevOS has stopped - kernel panic", 0x00ffffff, 2);
    ps_y += 8;
    snprintf(b, sizeof(b), "Reason: %s (exception %llu, error 0x%llx)", what ? what : "?",
             (unsigned long long)r->int_no, (unsigned long long)r->err_code);
    ps_line(b, 0x00ffd060, sc);
    per_cpu_t *cpu = smp_get_current_cpu();
    thread_t *t = scheduler_get_current_thread();
    snprintf(b, sizeof(b), "CPU %u, thread '%s'", cpu ? cpu->cpu_id : 0u, t ? t->name : "?");
    ps_line(b, 0x00e0e0e0, sc);
    snprintf(b, sizeof(b), "RIP 0x%016llx  %s", (unsigned long long)r->rip, lookup_symbol(r->rip));
    ps_line(b, 0x00e0e0e0, sc);
    snprintf(b, sizeof(b), "CR2 0x%016llx  RSP 0x%016llx", (unsigned long long)cr2, (unsigned long long)r->rsp);
    ps_line(b, 0x00e0e0e0, sc);
    ps_y += 8;
    ps_line("Backtrace:", 0x00ffffff, sc);
    if (!nf) ps_line("  (not available)", 0x00a0a0a0, sc);
    for (int i = 0; i < nf; i++) {
        snprintf(b, sizeof(b), "  #%d 0x%016llx  %s", i, (unsigned long long)frames[i], lookup_symbol(frames[i]));
        ps_line(b, 0x00c0c0c0, sc);
    }
    ps_y += 16;
    ps_line("The full log was written to BOOTLOG.TXT on the boot drive (previous boot: BOOTLOG.OLD)", 0x0090d0ff, sc);
    ps_line("and to the serial port. Please attach it to your problem report.", 0x0090d0ff, sc);
    ps_line("Restart the computer to continue.", 0x0090d0ff, sc);
    /* keep later diagnostic printf()s from scribbling over the screen */
    static char sink[2048];
    term_capture_start(sink, sizeof(sink), true);
    if (s && s->pixels) gpu_hal_present_all();
}
