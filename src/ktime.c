#include "ktime.h"
#include "hpet.h"
#include "thread.h"
#include "serial.h"
#include "proftrace.h"
#include "kpoll.h"

uint64_t ktime_now_ms(void) {
    /* hpet_get_ticks() already returns milliseconds (main counter divided by
     * hpet_freq/1000). The old code multiplied by the periodic interval too,
     * scaling every timeout/deadline by ~10x. */
    return hpet_get_ticks();
}

uint64_t ktime_now_us(void) {
    return hpet_get_time_us();
}

uint64_t ktime_deadline_ms(uint64_t ms_from_now) {
    return ktime_now_ms() + ms_from_now;
}

bool ktime_expired(uint64_t deadline_ms) {
    return ktime_now_ms() >= deadline_ms;
}

void ktime_busywait_ms(uint64_t ms) {
    uint64_t deadline = ktime_deadline_ms(ms);
    while (!ktime_expired(deadline))
        __asm__ volatile("pause");
}

void ktime_yield_until(uint64_t deadline_ms) {
    /* Wait out a syscall delay without thread_sleep().
     *
     * thread_sleep() from a syscall is still unsafe: a blocking exec_file()
     * kernel thread is never re-dispatched, and a spawned Ring-3 thread is
     * resumed from the scheduler's user iret frame, so a kernel-mode
     * continuation after SDL_Delay() corrupts the process.
     *
     * HLT pacing does not hold on the ACPI PM-timer fallback (Hyper-V wakes
     * the halt without the PM counter having moved the requested interval, so
     * Doom runs flat out). When the clock is not a real HPET, busy-wait on
     * that clock. STI so a timer IRQ can still sample it; the iret frame
     * restores user IF. */
    if (!hpet_is_hardware()) {
        while (!ktime_expired(deadline_ms))
            __asm__ volatile("sti; pause" ::: "memory");
        return;
    }
    while (!ktime_expired(deadline_ms)) {
        __asm__ volatile("sti; hlt" ::: "memory");
        sched_resched_point();      /* pause()/sigsuspend() must not keep the CPU */
    }
}

/* Sleep in a syscall until dl_us. A Ring-3 thread really sleeps: the CPU runs
 * other threads or halts, with interrupts on (kpoll_wait_us ends the last
 * 2.5 ms in place, so the wakeup is on time). Everyone else (kernel threads,
 * programs run in the foreground on the boot thread) halts in place. */
void ktime_sleep_until_us(uint64_t dl_us) {
    extern thread_t *smp_get_bsp_boot_thread(void);
    extern bool proc_kill_pending(struct process *p);
    thread_t *cur = scheduler_get_current_thread();
    if (!global_scheduler.scheduler_running || !cur || !cur->owner_process ||
        cur == smp_get_bsp_boot_thread()) {
        ktime_yield_until((dl_us + 999u) / 1000u);
        return;
    }
    while (ktime_now_us() < dl_us) {
        if (proc_kill_pending(cur->owner_process))
            return;                     /* the syscall exit path ends it */
        kpoll_wait_us(kpoll_snapshot(), dl_us, 0);
    }
}

/* Frame-rate cap on a fixed time grid, one per process: a frame that is late
 * by less than a period keeps the grid, so an app with its own, slower
 * clock never waits here. */
void ktime_pace_hz(uint32_t hz) {
    static struct { uint32_t key; uint64_t next_us; } slot[8];
    static uint32_t victim;
    static int logged;
    if (hz == 0)
        return;
    if (!logged) {
        logged = 1;
        serial_printf("[ktime] present cap %u Hz via %s\n",
                      hz, hpet_is_hardware() ? "HPET" : "PM/TSC clock");
    }
    thread_t *cur = scheduler_get_current_thread();
    uint32_t key = cur ? (uint32_t)cur->id + 1 : 1;
    int s = -1;
    for (int i = 0; i < 8; i++)
        if (slot[i].key == key) s = i;
    if (s < 0) {
        s = (int)(__atomic_fetch_add(&victim, 1, __ATOMIC_RELAXED) & 7);
        slot[s].key = key;
        slot[s].next_us = 0;
    }
    uint64_t period = 1000000ull / hz, now = ktime_now_us(), next = slot[s].next_us;
    if (!next || now >= next + period || next > now + period) {
        next = now;                     /* first frame, or far off: new grid */
    } else if (now < next) {
        uint64_t pt0 = pt_begin();
        ktime_sleep_until_us(next);
        pt_end(PT_SPAN_PACE, pt0);
    }
    slot[s].next_us = next + period;
}
