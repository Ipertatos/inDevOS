/*
 * proftrace.h - capture mode of the profiler ("prof start" / "prof cap").
 *
 * Every CPU samples once per scheduler tick at a random phase between two
 * ticks, so work that starts on the tick (kmain) is measured fairly. Stacks
 * are aggregated per CPU; spans and per-CPU busy time are kept as a timeline.
 * tools/proftrace.py turns the serial dump into speedscope / Perfetto files.
 */
#pragma once

#include "types.h"
#include "registers.h"

enum {
    PT_SPAN_COMPOSITE = 0,   /* one compositor frame that painted            */
    PT_SPAN_RENDER,          /* scene drawing into the back buffer           */
    PT_SPAN_BBCOPY,          /* back buffer -> framebuffer                   */
    PT_SPAN_GPU,             /* framebuffer / HAL surface -> GPU             */
    PT_SPAN_APP_PRESENT,     /* SYS_DESKTOP_COMPOSITE: one app frame         */
    PT_SPAN_APP_BLIT,        /* window buffer -> screen fast path            */
    PT_SPAN_PACE,            /* frame-rate cap wait                          */
    PT_SPAN_SDL_PRESENT,     /* in-kernel SDL_RenderPresent                  */
    PT_SPAN_WM_PRESENT,      /* /dev/wm client present                       */
    PT_SPAN_KMAIN_GAP,       /* main loop did not come round for > 20 ms     */
    PT_SPAN_COUNT
};

extern volatile bool pt_running;

static inline uint64_t pt_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* Span markers: pt_begin() is 0 when no capture runs, pt_end() ignores 0. */
static inline uint64_t pt_begin(void) { return pt_running ? pt_rdtsc() : 0; }
void pt_span(int id, uint64_t t0);
static inline void pt_end(int id, uint64_t t0) { if (t0) pt_span(id, t0); }

/* Timer vector, before anything else. True = extra sampling interrupt: the
 * caller only sends EOI and returns. */
bool pt_timer_isr(registers_t *r);

/* Desktop input/paint pass on the main loop: how long between two passes. */
void pt_ui_pass(void);

/* Main loop: timed captures ("prof cap") and the boot summary. */
void pt_poll(void);

int  pt_start(void);
void pt_stop(void);
bool pt_have_data(void);
void pt_capture_for(uint32_t secs, uint32_t delay);
void pt_report(void);      /* text summary on the console */
void pt_dump(void);        /* machine-readable dump on the serial port */

/* Boot phases (called by bootlog_stage). */
void pt_boot_stage(const char *name);
void pt_boot_first_frame(void);
