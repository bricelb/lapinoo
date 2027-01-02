#pragma once
#include <stdint.h>
#include <stdbool.h>
#define UI_NLEVELS 5
#define UI_ACT_SLEEP UI_NLEVELS   // index returned by ui_hit_volume for the Dodo pill
typedef struct { int x, y, ms; } ui_tap_t;   // ms: how long the finger stayed
void ui_init(void);                 // after audio_start (shares its I2C bus)
bool ui_get_tap(ui_tap_t *t, int wait_ms);
void ui_fake_tap(int x, int y);   // USB test: a tap at (x, y)
bool ui_tap_pending(void);
int ui_level(void);
void ui_set_level(int lvl, bool save);
void ui_draw_volume(uint16_t *fb, int stride);
int ui_hit_volume(int x, int y);   // 0..4 volume, UI_ACT_SLEEP, or -1 outside the pills
