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
