#pragma once
#include <stdbool.h>
#include <stdint.h>
// QMI8658 accelerometer on the shared I2C bus: tells whether the watch was picked up and put down again.
void motion_start(void);
bool motion_moved_and_settled(void);   // true once, about 3 s after the watch stops moving
bool motion_shaken(void);              // true once after a shake (3 jolts within 1.5 s)
int64_t motion_last_move_us(void);    // esp_timer time of the last movement, 0 if none since boot
