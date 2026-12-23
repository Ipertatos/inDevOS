/*
 * proftrace.c - sampling capture, span timeline and boot phases.
 * See proftrace.h for the idea and tools/proftrace.py for the host side.
 */
#include "proftrace.h"
#include "atomic.h"
#include "mem.h"
#include "serial.h"
#include "smp.h"
#include "stdio.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"

#ifndef MAX_CPUS
#define MAX_CPUS 16
#endif

#define PT_DEPTH      14u
#define PT_SLOTS      8192u            /* per CPU, power of two */
#define PT_PROBE      32u
#define PT_SPANS      65536u
#define PT_BUCKET_MS  10u
#define PT_BUCKETS    12000u           /* 120 s of timeline */
#define PT_TIDS       256u
#define PT_KBASE      0xffffffff80000000ULL
#define PT_GAP_US     20000ULL
#define PT_IRQOFF_PC  1ULL             /* pseudo frame: interrupts were off */

extern uint64_t serial_tx_cycles;
extern uint64_t bootlog_flush_cycles;
extern uint32_t apic_timer_period_count(void);
extern void     apic_timer_rearm(uint32_t count);
extern thread_t *smp_get_bsp_boot_thread(void);

typedef struct {
    uint32_t count, tid, pid, hash;
    uint8_t  depth, idle;
    uint64_t pc[PT_DEPTH];             /* leaf first */
} pt_slot_t;

typedef struct { uint64_t t0; uint32_t cyc_hi, cyc_lo; uint32_t pid; uint8_t id, cpu; } pt_span_t;
typedef struct { uint16_t busy, total; } pt_bucket_t;

typedef struct {
    pt_slot_t   *slots;
    pt_bucket_t *buckets;
    uint64_t samples, idle, dropped, user;
    uint64_t irqoff;                   /* samples missed with interrupts off */
    uint64_t last;                     /* tsc of the last timer interrupt */
    uint32_t avg16;                    /* usual us between them, times 16 */
    uint32_t rng;
    uint8_t  sub_next;                 /* next timer interrupt is a sub-tick */
    uint8_t  armed;                    /* timer runs with our counts */
    uint32_t rest;
} pt_cpu_t;

volatile bool pt_running;
static pt_cpu_t pt_cpu[MAX_CPUS];
static pt_span_t *pt_spans;
static volatile uint64_t pt_span_n;
static uint64_t pt_t0, pt_t1;
static uint32_t pt_period;

static struct { uint32_t tid, pid; char name[24]; } pt_tids[PT_TIDS];
static volatile uint32_t pt_tid_n;
static volatile uint32_t pt_tid_lock;

static uint64_t pt_cap_begin, pt_cap_end;   /* tsc; 0 = none */
static uint32_t pt_cap_secs;

static const char *const pt_span_names[PT_SPAN_COUNT] = {
    "composite_frame", "render_scene", "backbuffer_copy", "gpu_present",
    "app_present", "app_blit", "frame_cap_wait", "sdl_present",
    "wm_present", "kmain_gap"
};

static uint64_t pt_per_us(void) { return serial_tsc_per_us(); }
static uint64_t pt_us(uint64_t cyc) { return cyc / pt_per_us(); }

static uint32_t pt_cpu_id(void) {
    per_cpu_t *me = smp_get_current_cpu();
    return (me && me->cpu_id < MAX_CPUS) ? (uint32_t)me->cpu_id : 0;
}

/* ---- stack walk ------------------------------------------------------- */

/* Read one u64 through the page tables, never through the mapping itself, so
 * a bad frame pointer cannot fault in the timer interrupt. */
static bool pt_translate(uint64_t cr3, uint64_t va, bool exec, uint64_t *pa) {
    if (va >= 0x0000800000000000ULL && va < 0xffff800000000000ULL) return false;
    uint64_t t = cr3 & 0x000ffffffffff000ULL;
    for (int lvl = 3; lvl >= 0; lvl--) {
        uint64_t e = ((uint64_t *)phys_to_virt(t))[(va >> (12 + 9 * lvl)) & 511];
        if (!(e & 1)) return false;
        if (exec && (e >> 63)) return false;
        if (lvl == 0 || (lvl < 3 && (e & 0x80))) {
            uint64_t mask = (1ULL << (12 + 9 * lvl)) - 1;
            if (e & 0x10) return false;                     /* uncached: MMIO */
            *pa = (e & 0x000ffffffffff000ULL & ~mask) | (va & mask);
            return true;
        }
        t = e & 0x000ffffffffff000ULL;
    }
    return false;
}

static uint32_t pt_walk(uint64_t cr3, uint64_t rbp, bool user, uint64_t *pc,
                        uint32_t n, uint32_t max) {
    while (n < max) {
        uint64_t pa, ret, next;
        if (!rbp || (rbp & 7) || (rbp & 0xfff) > 0xff0) break;
        if (user != (rbp < 0x0000800000000000ULL)) break;
        if (!pt_translate(cr3, rbp, false, &pa)) break;
        next = ((uint64_t *)phys_to_virt(pa))[0];
        ret  = ((uint64_t *)phys_to_virt(pa))[1];
        if (user ? (ret < 0x1000 || ret >= 0x0000800000000000ULL) : ret < PT_KBASE) break;
        if (user && !pt_translate(cr3, ret, true, &pa)) break;
        pc[n++] = ret;
        if (next <= rbp || next - rbp > 0x100000) break;
        rbp = next;
    }
    return n;
}

/* ---- sampling --------------------------------------------------------- */

static void pt_note_tid(thread_t *t, uint32_t pid) {
    uint32_t tid = (uint32_t)t->id, n = pt_tid_n;
    for (uint32_t i = 0; i < n; i++)
        if (pt_tids[i].tid == tid) return;
    if (__sync_lock_test_and_set(&pt_tid_lock, 1)) return;
    n = pt_tid_n;
    if (n < PT_TIDS) {
        pt_tids[n].tid = tid;
        pt_tids[n].pid = pid;
        for (int i = 0; i < 23; i++) {
            char c = t->name[i];
            pt_tids[n].name[i] = (c && (c < 32 || c == ',')) ? '_' : c;
            if (!c) break;
        }
        pt_tids[n].name[23] = 0;
        __sync_synchronize();
        pt_tid_n = n + 1;
    }
    __sync_lock_release(&pt_tid_lock);
}

static void pt_add(pt_cpu_t *c, thread_t *t, uint32_t pid, const uint64_t *pc,
                   uint32_t n, uint32_t weight) {
    uint32_t tid = t ? (uint32_t)t->id : 0;
    uint32_t h = 2166136261u ^ tid;
    for (uint32_t i = 0; i < n; i++) {
        h = (h ^ (uint32_t)pc[i]) * 16777619u;
        h = (h ^ (uint32_t)(pc[i] >> 32)) * 16777619u;
    }
    h ^= h >> 15;
    for (uint32_t k = 0; k < PT_PROBE; k++) {
        pt_slot_t *s = &c->slots[(h + k) & (PT_SLOTS - 1)];
        if (!s->count) {
            s->tid = tid; s->pid = pid; s->hash = h; s->depth = (uint8_t)n;
            for (uint32_t i = 0; i < n; i++) s->pc[i] = pc[i];
            s->count = weight;
            if (t) pt_note_tid(t, pid);
            return;
        }
        if (s->hash == h && s->tid == tid && s->depth == n && s->pc[0] == pc[0]) {
            s->count += weight;
            return;
        }
    }
    c->dropped += weight;
}

/* One look at what this CPU was doing. @sample: count a regular sample.
 * @lost: ticks that could not interrupt because interrupts were off; the
 * first interrupt afterwards lands right behind that code, so they are booked
 * on this stack under a pseudo frame. True = the CPU was halted. */
static bool pt_look(pt_cpu_t *c, registers_t *r, uint64_t now, bool sample, uint32_t lost) {
    bool user = (r->cs & 3) != 0;
    /* Interrupted right after hlt: the CPU was asleep. */
    bool idle = !user && r->rip > PT_KBASE && *(const uint8_t *)(r->rip - 1) == 0xF4;

    if (idle) lost = 0;
    uint64_t b = pt_us(now - pt_t0) / (PT_BUCKET_MS * 1000u);
    if (sample) {
        c->samples++;
        if (idle) c->idle++;
        if (user) c->user++;
    }
    c->irqoff += lost;
    if (b < PT_BUCKETS) {
        c->buckets[b].total += (uint16_t)(sample + lost);
        if (!idle) c->buckets[b].busy += (uint16_t)(sample + lost);
    }
    if (idle || !(sample || lost)) return idle;

    per_cpu_t *me = smp_get_current_cpu();
    thread_t *t = me ? me->current_thread : NULL;
    process_t *p = t ? t->owner_process : NULL;
    uint32_t pid = p ? p->pid : 0;
    uint64_t cr3, buf[PT_DEPTH + 1], *pc = buf + 1;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    uint32_t n = 0;
    pc[n++] = r->rip & ~15ULL;          /* 16-byte leaf buckets keep slots few */
    n = pt_walk(cr3, r->rbp, user, pc, n, user ? PT_DEPTH - 1 : PT_DEPTH - 5);
    if (!user && p && t->sc_frame_valid) {   /* continue in the calling app */
        pc[n++] = t->sc_user_rip;
        n = pt_walk(cr3, t->sc_rbp, true, pc, n, PT_DEPTH - 1);
    }
    if (sample) pt_add(c, t, pid, pc, n, 1);
    if (lost) {
        buf[0] = PT_IRQOFF_PC;
        pt_add(c, t, pid, buf, n + 1, lost);
    }
    return false;
}

bool pt_timer_isr(registers_t *r) {
    if (!pt_running && !pt_period) return false;
    pt_cpu_t *c = &pt_cpu[pt_cpu_id()];
    if (!pt_running || !c->slots) {
        bool sub = c->sub_next != 0;
        if (c->armed) apic_timer_rearm(sub ? c->rest : pt_period);
        if (!sub) c->armed = 0;
        c->sub_next = 0;
        return sub;
    }
    uint64_t now = pt_rdtsc(), gap = c->last ? pt_us(now - c->last) : 0;
    /* Two timer interrupts per sample. Emulators deliver them late, so the
     * expected distance is measured, not taken from the timer setting. */
    uint32_t per = c->avg16 / 8, lost = 0;
    if (gap > 3ULL * per) lost = (uint32_t)(gap / per) - 1;
    else c->avg16 += (uint32_t)gap - c->avg16 / 16;
    c->last = now;
    if (c->sub_next) {
        c->sub_next = 0;
        apic_timer_rearm(c->rest);
        /* Go back to sleep, so the extra interrupt does not add loop passes. */
        if (pt_look(c, r, now, true, lost)) r->rip--;
        return true;
    }
    if (lost) pt_look(c, r, now, false, lost);
    uint32_t x = c->rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    c->rng = x;
    uint32_t lo = pt_period / 16, first = lo + x % (pt_period - 2 * lo);
    c->rest = pt_period - first;
    c->sub_next = 1;
    c->armed = 1;
    apic_timer_rearm(first);
    return false;
}

void pt_span(int id, uint64_t t0) {
    uint64_t now = pt_rdtsc();
    if (!pt_running || !pt_spans || t0 < pt_t0) return;
    uint64_t i = __sync_fetch_and_add(&pt_span_n, 1);
    if (i >= PT_SPANS) return;
    pt_span_t *s = &pt_spans[i];
    per_cpu_t *me = smp_get_current_cpu();
    process_t *p = me && me->current_thread ? me->current_thread->owner_process : NULL;
    uint64_t d = now - t0;
    s->t0 = t0; s->cyc_hi = (uint32_t)(d >> 32); s->cyc_lo = (uint32_t)d;
    s->pid = p ? p->pid : 0;
    s->cpu = (uint8_t)pt_cpu_id();
    s->id = (uint8_t)(id + 1);          /* last: 0 = slot not finished */
}

/* Time between two desktop passes of the main loop, by length. */
#define PT_LAT_N 8
static const uint32_t pt_lat_us[PT_LAT_N] = { 1000, 2000, 5000, 11000, 20000, 50000, 100000, ~0u };
static struct { uint32_t n; uint64_t us; } pt_lat[PT_LAT_N];
static uint64_t pt_lat_last, pt_lat_max;

/* ---- control ---------------------------------------------------------- */

int pt_start(void) {
    if (pt_running) return 0;
    pt_period = apic_timer_period_count();
    if (pt_period < 64) { pt_period = 0; return -1; }
    if (!pt_spans) pt_spans = kalloc(PT_SPANS * sizeof(pt_span_t));
    if (!pt_spans) return -2;
    memset(pt_spans, 0, PT_SPANS * sizeof(pt_span_t));
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        pt_cpu_t *c = &pt_cpu[i];
        if (!cpu_data[i].online) continue;
        if (!c->buckets) c->buckets = kalloc(PT_BUCKETS * sizeof(pt_bucket_t));
        if (!c->buckets) return -2;
        if (!c->slots) c->slots = kalloc(PT_SLOTS * sizeof(pt_slot_t));
        if (!c->slots) return -2;
        memset(c->slots, 0, PT_SLOTS * sizeof(pt_slot_t));
        memset(c->buckets, 0, PT_BUCKETS * sizeof(pt_bucket_t));
        c->samples = c->idle = c->dropped = c->user = c->irqoff = c->last = 0;
        c->avg16 = 250 * 16;
        c->rng = (uint32_t)pt_rdtsc() * 2654435761u + i + 1;
        if (!c->rng) c->rng = 1;
    }
    pt_span_n = 0;
    pt_tid_n = 0;
    memset(pt_lat, 0, sizeof(pt_lat));
    pt_lat_last = pt_lat_max = 0;
    pt_t0 = pt_rdtsc();
    pt_t1 = 0;
    __sync_synchronize();
    pt_running = true;
    return 0;
}

void pt_stop(void) {
    if (!pt_running) return;
    pt_running = false;
    pt_t1 = pt_rdtsc();
}

bool pt_have_data(void) { return pt_t0 != 0; }

void pt_capture_for(uint32_t secs, uint32_t delay) {
    pt_cap_secs = secs;
    pt_cap_begin = pt_rdtsc() + (uint64_t)delay * 1000000ULL * pt_per_us();
    pt_cap_end = 0;
}

static void pt_boot_print(void);
static uint32_t pt_boot_n;
static bool pt_boot_printed;

void pt_ui_pass(void) {
    if (!pt_running || scheduler_get_current_thread() != smp_get_bsp_boot_thread()) return;
    uint64_t now = pt_rdtsc();
    if (pt_lat_last > pt_t0) {
        uint64_t us = pt_us(now - pt_lat_last);
        int i = 0;
        while (us >= pt_lat_us[i] && i < PT_LAT_N - 1) i++;
        pt_lat[i].n++;
        pt_lat[i].us += us;
        if (us > pt_lat_max) pt_lat_max = us;
    }
    pt_lat_last = now;
}

void pt_poll(void) {
    static uint64_t last;
    uint64_t now = pt_rdtsc();
    if (!pt_boot_printed && pt_boot_n) pt_boot_print();
    if (pt_running && last > pt_t0 && now - last > PT_GAP_US * pt_per_us())
        pt_span(PT_SPAN_KMAIN_GAP, last);
    if (pt_cap_begin && now >= pt_cap_begin) {
        int rc = pt_start();
        serial_printf("[prof] capture %s for %u s\n", rc ? "FAILED" : "started",
                      (unsigned)pt_cap_secs);
        pt_cap_begin = 0;
        if (!rc) pt_cap_end = pt_rdtsc() + (uint64_t)pt_cap_secs * 1000000ULL * pt_per_us();
    } else if (pt_cap_end && now >= pt_cap_end) {
        pt_cap_end = 0;
        pt_stop();
        pt_dump();
    }
    last = pt_rdtsc();
}

/* ---- output ----------------------------------------------------------- */

static uint64_t pt_span_cyc(const pt_span_t *s) {
    return ((uint64_t)s->cyc_hi << 32) | s->cyc_lo;
}

void pt_report(void) {
    if (!pt_have_data()) { printf("prof: no capture yet (prof start)\n"); return; }
    uint64_t us = pt_us((pt_running ? pt_rdtsc() : pt_t1) - pt_t0);
    printf("capture: %llu.%llu s%s\n", (unsigned long long)(us / 1000000),
           (unsigned long long)(us / 100000 % 10), pt_running ? " (running)" : "");
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        pt_cpu_t *c = &pt_cpu[i];
        if (!c->samples) continue;
        uint64_t all = c->samples + c->irqoff;
        printf("  cpu%u: busy %llu%% (user %llu%%, interrupts off %llu%%), %llu samples\n", (unsigned)i,
               (unsigned long long)((all - c->idle) * 100 / all),
               (unsigned long long)(c->user * 100 / all),
               (unsigned long long)(c->irqoff * 100 / all), (unsigned long long)all);
    }
    uint64_t n = pt_span_n < PT_SPANS ? pt_span_n : PT_SPANS;
    for (int id = 0; id < PT_SPAN_COUNT; id++) {
        uint64_t cnt = 0, sum = 0, max = 0;
        for (uint64_t i = 0; i < n; i++) {
            if (pt_spans[i].id != id + 1) continue;
            uint64_t d = pt_span_cyc(&pt_spans[i]);
            cnt++; sum += d; if (d > max) max = d;
        }
        if (cnt)
            printf("  %-16s %6llu x, avg %llu us, max %llu us\n", pt_span_names[id],
                   (unsigned long long)cnt, (unsigned long long)pt_us(sum / cnt),
                   (unsigned long long)pt_us(max));
    }
}

/* One line, straight to the UART (not into BOOTLOG.TXT). */
static char pt_line[512];
static uint32_t pt_len;
static void pt_ch(char c) { if (pt_len < sizeof(pt_line) - 1) pt_line[pt_len++] = c; }
static void pt_str(const char *s) { while (*s) pt_ch(*s++); }
static void pt_dec(uint64_t v) {
    char b[20]; int n = 0;
    do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) pt_ch(b[--n]);
}
static void pt_hex(uint64_t v) {
    char b[16]; int n = 0;
    do { b[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    while (n) pt_ch(b[--n]);
}
static void pt_num(uint64_t v) { pt_ch(','); pt_dec(v); }
static void pt_eol(void) { pt_ch('\n'); serial_raw_write(pt_line, pt_len); pt_len = 0; }

/*
 * P2,H,<us>,<bucket ms>,<span overflow>       header
 * P2,C,cpu,samples,idle,user,dropped,irqoff   per CPU
 * P2,T,tid,pid,name                           thread
 * P2,S,cpu,pid,tid,count,pc;pc;...            stack, leaf first; k = kernel base +;
 *                                             1 = interrupts were off
 * P2,F,name,cpu,pid,start us,length us        span
 * P2,B,cpu,first bucket,<hex pairs>           busy % per bucket, ff = no sample
 * P2,L,below us,count,sum us,max us           gaps between desktop passes
 * P2,E                                        end
 */
void pt_dump(void) {
    if (!pt_have_data()) { printf("prof: no capture yet (prof start)\n"); return; }
    pt_stop();
    pt_len = 0;
    uint64_t us = pt_us(pt_t1 - pt_t0);
    pt_str("P2,H"); pt_num(us); pt_num(PT_BUCKET_MS);
    pt_num(pt_span_n > PT_SPANS ? pt_span_n - PT_SPANS : 0); pt_eol();
    for (uint32_t i = 0; i < pt_tid_n; i++) {
        pt_str("P2,T"); pt_num(pt_tids[i].tid); pt_num(pt_tids[i].pid);
        pt_ch(','); pt_str(pt_tids[i].name); pt_eol();
    }
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        pt_cpu_t *c = &pt_cpu[i];
        if (!c->samples) continue;
        pt_str("P2,C"); pt_num(i); pt_num(c->samples); pt_num(c->idle);
        pt_num(c->user); pt_num(c->dropped); pt_num(c->irqoff); pt_eol();
        for (uint32_t k = 0; k < PT_SLOTS; k++) {
            pt_slot_t *s = &c->slots[k];
            if (!s->count) continue;
            pt_str("P2,S"); pt_num(i); pt_num(s->pid); pt_num(s->tid); pt_num(s->count);
            for (uint32_t d = 0; d < s->depth; d++) {
                pt_ch(d ? ';' : ',');
                if (s->pc[d] >= PT_KBASE) { pt_ch('k'); pt_hex(s->pc[d] - PT_KBASE); }
                else pt_hex(s->pc[d]);
            }
            pt_eol();
        }
        uint64_t nb = us / (PT_BUCKET_MS * 1000u) + 1;
        if (nb > PT_BUCKETS) nb = PT_BUCKETS;
        for (uint64_t b = 0; b < nb; b += 100) {
            pt_str("P2,B"); pt_num(i); pt_num(b); pt_ch(',');
            for (uint64_t k = b; k < b + 100 && k < nb; k++) {
                pt_bucket_t *u = &c->buckets[k];
                uint32_t v = u->total ? u->busy * 100u / u->total : 255u;
                pt_ch("0123456789abcdef"[v >> 4]); pt_ch("0123456789abcdef"[v & 15]);
            }
            pt_eol();
        }
    }
    uint64_t n = pt_span_n < PT_SPANS ? pt_span_n : PT_SPANS;
    for (uint64_t i = 0; i < n; i++) {
        pt_span_t *s = &pt_spans[i];
        if (!s->id) continue;
        pt_str("P2,F,"); pt_str(pt_span_names[s->id - 1]); pt_num(s->cpu); pt_num(s->pid);
        pt_num(pt_us(s->t0 - pt_t0)); pt_num(pt_us(pt_span_cyc(s))); pt_eol();
    }
    for (int i = 0; i < PT_LAT_N; i++) {
        pt_str("P2,L"); pt_num(pt_lat_us[i]); pt_num(pt_lat[i].n); pt_num(pt_lat[i].us);
        pt_num(pt_lat_max); pt_eol();
    }
    pt_str("P2,E"); pt_eol();
}

/* ---- boot phases ------------------------------------------------------ */

#define PT_BOOT_MAX 64u
static struct { const char *name; uint64_t tsc, uart, flush; } pt_boot[PT_BOOT_MAX];

void pt_boot_stage(const char *name) {
    if (pt_boot_printed || pt_boot_n >= PT_BOOT_MAX) return;
    pt_boot[pt_boot_n].name = name;
    pt_boot[pt_boot_n].uart = serial_tx_cycles;
    pt_boot[pt_boot_n].flush = bootlog_flush_cycles;
    pt_boot[pt_boot_n].tsc = pt_rdtsc();
    pt_boot_n++;
}

/* Phase i lasts from its own stage mark to the next one. */
static void pt_boot_print(void) {
    pt_boot_printed = true;
    uint64_t end = pt_rdtsc(), uart = serial_tx_cycles, fl = bootlog_flush_cycles;
    uint64_t base = serial_boot_tsc_get();
    serial_printf("[boot] phases: start ms, length ms, of which serial output / boot log writes\n");
    if (pt_boot_n)
        serial_printf("[boot]   %6llu %6llu  before the first stage\n", 0ULL,
                      (unsigned long long)(pt_us(pt_boot[0].tsc - base) / 1000));
    for (uint32_t i = 0; i < pt_boot_n; i++) {
        bool l = i + 1 == pt_boot_n;
        uint64_t t = l ? end : pt_boot[i + 1].tsc;
        serial_printf("[boot]   %6llu %6llu  %4llu / %4llu  %s\n",
            (unsigned long long)(pt_us(pt_boot[i].tsc - base) / 1000),
            (unsigned long long)(pt_us(t - pt_boot[i].tsc) / 1000),
            (unsigned long long)(pt_us((l ? uart : pt_boot[i + 1].uart) - pt_boot[i].uart) / 1000),
            (unsigned long long)(pt_us((l ? fl : pt_boot[i + 1].flush) - pt_boot[i].flush) / 1000),
            pt_boot[i].name);
    }
    serial_printf("[boot] kernel start to main loop: %llu ms (serial output %llu ms, boot log writes %llu ms)\n",
        (unsigned long long)(pt_us(end - base) / 1000), (unsigned long long)(pt_us(uart) / 1000),
        (unsigned long long)(pt_us(fl) / 1000));
}

void pt_boot_first_frame(void) {
    static bool done;
    if (done) return;
    done = true;
    serial_printf("[boot] first desktop frame at %llu ms after kernel start\n",
        (unsigned long long)(pt_us(pt_rdtsc() - serial_boot_tsc_get()) / 1000));
}
