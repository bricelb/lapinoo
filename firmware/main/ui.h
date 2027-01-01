#pragma once
#include <stdint.h>
#include <stdbool.h>
#define UI_NLEVELS 5
#define UI_ACT_SLEEP UI_NLEVELS   // index returned by ui_hit_volume for the Dodo pill
typedef struct { int x, y, ms; } ui_tap_t;   // ms: how long the finger stayed
void ui_init(void);                 // after audio_start (shares its I2C bus)
bool ui_get_tap(ui_tap_t *t, int wait_ms);
void ui_fake_tap(int x, int y);   // a tap from the USB console (tests)
bool ui_tap_pending(void);
int64_t ui_last_touch_us(void);   // esp_timer time of the last touch
int ui_level(void);
void ui_set_level(int lvl, bool save);
void ui_draw_volume(uint16_t *fb, int stride);
int ui_hit_volume(int x, int y);   // 0..4 volume, UI_ACT_SLEEP, or -1 outside the pills
// speech bubble over the rabbit (lines centred; '|' toggles the highlight colour); NULL removes it
void ui_bubble_set(const char *const *lines, int n);
// display loop, after a frame was drawn into fb: puts the bubble back on top and grows the rectangle to push
void ui_bubble_apply(uint16_t *fb, int stride, int *x0, int *y0, int *x1, int *y1);
// settings screens, opened by a tap on the laptop: runs until Back, a timeout or an action for the caller
typedef struct {
    int (*bright_get)(void);
    void (*bright_set)(int pct);
    int (*batt_pct)(void);
    int (*batt_ma)(void);
    void (*push)(void);   // send the whole framebuffer to the panel
} ui_hooks_t;
enum { UI_DONE = 0, UI_SLEEP, UI_POWEROFF, UI_WIFI_NEW };
int ui_settings(uint16_t *fb, int stride, const ui_hooks_t *h);
enum { UI_START_MAIN = 0, UI_START_WIFI };
int ui_settings_at(uint16_t *fb, int stride, const ui_hooks_t *h, int start);   // UI_START_WIFI: the Wi-Fi screen (list, new, delete)
// the 06's button bar under the animation: 0 mute/unmute, 1 sleep/wake, 2 brightness max/low, 3 Wi-Fi
typedef struct { bool asleep, bright_max, wifi_ok; } ui_bar_t;
void ui_bar_draw(uint16_t *fb, int stride, const ui_bar_t *b);
int ui_bar_hit(int x, int y);   // 0..3, or -1 outside the bar
void ui_toggle_mute(void);
