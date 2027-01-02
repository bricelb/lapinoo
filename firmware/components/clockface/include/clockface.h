#pragma once
// Watch mode faces: Lapinoo still, with the time drawn over him, redrawn once a minute.
//   CLOCK_DIGITS: big digits and the date over a soft dark veil at the top
//   CLOCK_HANDS:  a dial with hands: a carrot for the hours, one of his ears for the minutes, his hat's pompom
//                 in the middle
#include <stdint.h>
#include <stdbool.h>
#include <time.h>

enum { CLOCK_DIGITS = 0, CLOCK_HANDS = 1, CLOCK_NSTYLES };
// whose hands: Lapinoo's (a carrot and an ear, his pompom) or Yeeti's (her two antennae, a pink cheek)
enum { CLOCK_LAPINOO = 0, CLOCK_YEETI = 1 };
void clock_set_theme(int theme);

// dst = src darkened to dim_pct %, plus the veil under the digits for CLOCK_DIGITS (size x size, same stride)
void clock_make_bg(uint16_t *dst, const uint16_t *src, int stride, int size, int style, int dim_pct);
// copies bg into fb and draws the face; (sx, sy): a few pixels of shift against screen burn-in
// with_date: the date over the picture (the 06 writes it in the strip under the picture instead, for the digits)
void clock_draw(uint16_t *fb, int stride, int size, const uint16_t *bg, const struct tm *t, int style,
                bool en, int sx, int sy, bool with_date);
// the 06: the strip under the picture (rows y0..y1) gets the date and the battery instead of the buttons
void clock_strip(uint16_t *fb, int stride, int width, int y0, int y1, const struct tm *t, bool en, int batt_pct, bool charging);

// ---------------------------------------------------------------- stopwatch and timer screen
// The character still (darker), the time big in the middle, four round buttons on the diagonals (inside the
// round picture): Start top left, Pause top right, Stop bottom left, Reset bottom right.
enum { TV_CHRONO = 0, TV_TIMER = 1 };
enum { TV_ZERO = 0, TV_RUN, TV_PAUSE, TV_STOP, TV_DONE };    // state of what is shown
enum { TB_START = 0, TB_PAUSE, TB_STOP, TB_RESET, TB_N, TB_MIDDLE = 10, TB_NONE = -1 };
typedef struct {
    int kind, state;
    int64_t ms;          // what the digits show: elapsed (stopwatch) or left (timer)
    bool en;
    int pressed;         // TB_* drawn lit (the finger just touched it), or TB_NONE
    bool blink;          // the timer's end: digits lit or dimmed, every half second
} timer_view_t;
void timer_make_bg(uint16_t *dst, const uint16_t *src, int stride, int size, int dim_pct);
void timer_draw(uint16_t *fb, int stride, int size, const uint16_t *bg, const timer_view_t *v);
// rows holding the digits and the line under them: what changes every second (even edges, for the AMOLEDs)
void timer_band(int size, int *y0, int *y1);
// what a tap at (x, y) (picture coordinates) touches: TB_START..TB_RESET, TB_MIDDLE, or TB_NONE
int timer_hit(int size, int x, int y);

// ---------------------------------------------------------------- the stopwatch and the shown timer (chrono.c)
// Kept on the watch only (esp_timer), so they run without Wi-Fi. Buttons and voice go through chrono_press().
// Start: starts, or resumes after a pause (after Stop or the end: starts again from zero / from the duration).
// Pause: freezes. Stop: stops, the time stays shown. Reset: back to zero / to the duration, stopped.
int chrono_state(int kind);               // TV_ZERO..TV_DONE
int64_t chrono_ms(int kind);              // elapsed (stopwatch) or left (timer), in ms
int64_t chrono_timer_total_ms(void);      // the timer's duration (0: no timer set)
const char *chrono_timer_label(void);
void chrono_press(int kind, int button);  // TB_START..TB_RESET
// a new timer (replaces the shown one), started at once when start
void chrono_timer_set(int64_t ms, const char *label, bool start);
void chrono_timer_clear(void);
void chrono_timer_left(int64_t ms);       // a running timer: this much left (restored after a restart)
// true once when the running timer reaches zero (it is then TV_DONE)
bool chrono_timer_due(void);
// the screen to show: TV_CHRONO / TV_TIMER asked by voice, a button, or the timer's end; -1 none
extern volatile int g_tv_req;
extern volatile bool g_tv_on;             // the stopwatch / timer screen is on
extern volatile int g_tv_kind;            // which one it shows
