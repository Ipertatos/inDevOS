#ifndef WELCOME_H
#define WELCOME_H
/* First-boot welcome window (kernel app).  Shown once per installed system
 * (marker file), reopened from the Start menu. */
#include <stdbool.h>
#include <stdint.h>
#include "desktop.h"

void welcome_open(void);
void welcome_first_run(void);           /* desktop_start(): open when no marker */
bool welcome_is_window(const desktop_window_t *win);
void welcome_on_key(int32_t keycode, bool pressed);
void welcome_on_pointer(const desktop_ptr_event_t *ev);
void welcome_on_window_destroyed(desktop_window_t *win);
void welcome_request_redraw(const desktop_window_t *win);
bool welcome_tick(void);
#endif
