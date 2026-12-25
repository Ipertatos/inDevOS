/*
 * i2c_hid.h - AMD DesignWare I2C master + HID-over-I2C touchpad (mouse mode).
 */
#pragma once
#include <stdbool.h>

void i2c_hid_init(void);              /* boot: inert unless ACPI lists AMDI0010 */
void i2c_hid_poll(void);              /* main loop: read pending input reports */
void i2c_hid_command(int argc, char **argv);   /* Zeus `touchpad` */
bool i2c_hid_active(void);
