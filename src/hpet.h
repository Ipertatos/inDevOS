#pragma once

#include "types.h"

extern volatile uint64_t *hpet_main_cnt;
extern uint64_t hpet_freq;

// _ticks is now internal and atomic - use hpet_get_ticks() to access

void hpet_init();
/* 1 when the free-running clock is a real HPET, else ACPI PM timer or TSC. */
int hpet_is_hardware(void);
/* Called from the LAPIC timer ISR. Samples the fallback clock so a 24-bit
 * ACPI PM timer cannot wrap unnoticed. No-op when HPET is in use. */
void hpet_keepalive(void);
void hpet_enable();
void hpet_disable();
void hpet_reset();
void hpet_ack();
void hpet_isr();
void hpet_sleep(uint64_t ms);
void hpet_sleep_counter(uint64_t ms);
void hpet_one_shot(uint64_t ms);
void hpet_set_periodic(uint64_t ms);
/* Milliseconds from the TSC, corrected by the HPET every 2 ms. For the main
 * loop, which reads the time several times per pass; thread context only. It
 * can differ from hpet_get_ticks() by a fraction of a ms, so do not subtract
 * one from the other without checking the sign. */
uint64_t hpet_get_ticks_fast(void);
uint64_t hpet_get_ticks();
/* Microseconds since boot from the raw HPET main counter (finest resolution). */
uint64_t hpet_get_time_us(void);
/* Same clock, TSC-interpolated between HPET anchors (Linux time syscalls). */
uint64_t hpet_get_time_us_fast(void);
uint64_t hpet_get_current_interval(void);
uint64_t hpet_get_frequency(void);
void hpet_print_status(void);