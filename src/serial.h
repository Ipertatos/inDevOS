#ifndef SERIAL_H
#define SERIAL_H

#include "types.h"
#include <stdbool.h>

// Global flag (defined in kernel.c) controlling whether serial output is enabled.
extern bool serial_enabled;

/* Output is queued and sent in the background (see serial.c). */
extern volatile bool serial_tx_early;   /* before the main loop: clock reads send too */
void serial_tx_tick(void);              /* send what fits now; any context, never waits */
void serial_panic_drain(void);          /* send everything queued, ignoring locks */
void serial_set_background(void);       /* boot: start queueing */
void serial_set_sync(void);             /* the same, and from now on print unqueued */

void serial_init(void);
void serial_putc(char c);
void serial_puts(const char *str);
void serial_printf(const char *format, ...);
void serial_raw_write(const char *buf, uint32_t len);
uint64_t serial_boot_tsc_get(void);
uint64_t serial_tsc_per_us(void);

/* Calibrate TSC rate for boot-relative serial timestamps; call from hpet_init()
 * after hpet_freq is known, with the HPET counter running. */
void serial_time_calibrate_via_hpet(void);
/* t0/t1 are rdtsc values spanning elapsed_us of a known-rate counter. */
void serial_time_note_tsc_span(uint64_t t0, uint64_t t1, uint64_t elapsed_us);

#ifdef DEBUG_PRINT
#define DEBUG_SERIAL(...) serial_printf(__VA_ARGS__)
#else
#define DEBUG_SERIAL(...) do {} while(0)
#endif

#endif 