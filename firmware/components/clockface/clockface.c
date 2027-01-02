// Watch mode faces (see clockface.h). Everything is drawn in software into the RGB565 big-endian framebuffer,
// once a minute: anti-aliased fonts from tools/make_font.py, hands as signed-distance shapes.

#include <string.h>
#include <stdio.h>
#include <math.h>
#include "clockface.h"

// fonts drawn for the board's animation size (tools/make_font.py, Fredoka SemiBold): 06 410 px, 43C 466 px, 85B 360 px
#if defined(BOARD_06)
#include "font_clock_06.h"
#include "font_date_06.h"
#include "font_num_06.h"
#elif defined(BOARD_43C)
#include "font_clock_43c.h"
#include "font_date_43c.h"
#include "font_num_43c.h"
#else
#include "font_clock_85b.h"
#include "font_date_85b.h"
#include "font_num_85b.h"
#endif

#define SW(v) ((uint16_t)(((v) >> 8) | ((v) << 8)))
static inline uint16_t rgb(int r, int g, int b) { return SW((uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3))); }
static inline void unrgb(uint16_t be, int *r, int *g, int *b)
{
    uint16_t c = SW(be);
    *r = (c >> 11) << 3; *g = ((c >> 5) & 63) << 2; *b = (c & 31) << 3;
}
// blend colour (r,g,b) over the pixel with coverage a (0..1)
static inline void blend(uint16_t *p, int r, int g, int b, float a)
{
    if (a <= 0) return;
    if (a >= 1) { *p = rgb(r, g, b); return; }
    int pr, pg, pb;
    unrgb(*p, &pr, &pg, &pb);
    *p = rgb(pr + (int)((r - pr) * a), pg + (int)((g - pg) * a), pb + (int)((b - pb) * a));
}

static int s_size, s_stride;   // the face being drawn
static int s_theme;
void clock_set_theme(int theme) { s_theme = theme; }
static uint16_t *s_fb;
static inline void put(int x, int y, int r, int g, int b, float a)
{
    if (x >= 0 && y >= 0 && x < s_size && y < s_size) blend(&s_fb[y * s_stride + x], r, g, b, a);
}

// ---------------------------------------------------------------- text
typedef struct { int h, n; const uint8_t *w; const uint16_t *off; const uint8_t *px; } font_t;
static const font_t F_CLOCK = {FC_H, sizeof(FC_W), FC_W, FC_OFF, FC_PX};
static const font_t F_DATE = {FD_H, sizeof(FD_W), FD_W, FD_OFF, FD_PX};
static const font_t F_NUM = {FN_H, sizeof(FN_W), FN_W, FN_OFF, FN_PX};

// next glyph of a UTF-8 string: ASCII, then the extras of the date font (é, û, É after the copyright sign)
static int next_glyph(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    if (p[0] < 0x80) { (*s)++; return p[0] >= 32 && p[0] < 127 ? p[0] - 32 : -1; }
    (*s) += 2;
    if (p[0] == 0xC3 && p[1] == 0xA9) return 96;   // é
    if (p[0] == 0xC3 && p[1] == 0xBB) return 97;   // û
    if (p[0] == 0xC3 && p[1] == 0x89) return 98;   // É
    return -1;
}

static int text_w(const font_t *f, const char *s)
{
    int w = 0;
    while (*s) { int g = next_glyph(&s); if (g >= 0 && g < f->n) w += f->w[g]; }
    return w;
}

// alpha (0..15) of the glyph pixel, 0 outside
static void text_at(const font_t *f, int x, int y0, const char *s, int r, int g, int b, float alpha)
{
    while (*s) {
        int c = next_glyph(&s);
        if (c < 0 || c >= f->n) continue;
        int gw = f->w[c], st = (gw + 1) / 2;
        const uint8_t *px = f->px + f->off[c];
        for (int yy = 0; yy < f->h; yy++)
            for (int k = 0; k < gw; k++) {
                int a = (px[yy * st + k / 2] >> (k & 1 ? 0 : 4)) & 15;
                if (a) put(x + k, y0 + yy, r, g, b, a * alpha / 15.0f);
            }
        x += gw;
    }
}

// a glyph's alpha (0..15) at (k, yy), 0 outside
static int glyph_a(const font_t *f, int c, int k, int yy)
{
    int gw = f->w[c];
    if (k < 0 || k >= gw || yy < 0 || yy >= f->h) return 0;
    return (f->px[f->off[c] + yy * ((gw + 1) / 2) + k / 2] >> (k & 1 ? 0 : 4)) & 15;
}

// the same text scaled down (sc < 1), each pixel sampling the glyph bilinearly
static void text_at_s(const font_t *f, float sc, int x, int y0, const char *s, int r, int g, int b, float alpha)
{
    int h = (int)(f->h * sc + 0.5f);
    while (*s) {
        int c = next_glyph(&s);
        if (c < 0 || c >= f->n) continue;
        int w = (int)(f->w[c] * sc + 0.5f);
        for (int yy = 0; yy < h; yy++)
            for (int xx = 0; xx < w; xx++) {
                float u = (xx + 0.5f) / sc - 0.5f, v = (yy + 0.5f) / sc - 0.5f;
                int u0 = (int)floorf(u), v0 = (int)floorf(v);
                float fu = u - u0, fv = v - v0;
                float a = (glyph_a(f, c, u0, v0) * (1 - fu) + glyph_a(f, c, u0 + 1, v0) * fu) * (1 - fv) +
                          (glyph_a(f, c, u0, v0 + 1) * (1 - fu) + glyph_a(f, c, u0 + 1, v0 + 1) * fu) * fv;
                if (a > 0.05f) put(x + xx, y0 + yy, r, g, b, a * alpha / 15.0f);
            }
        x += w;
    }
}

// centred on (cx, cy), with a soft dark shadow around it so it reads over the picture
static void text_c(const font_t *f, int cx, int cy, const char *s, int r, int g, int b, int shadow)
{
    int x = cx - text_w(f, s) / 2, y = cy - f->h / 2;
    for (int dy = -shadow; dy <= shadow; dy++)
        for (int dx = -shadow; dx <= shadow; dx++)
            if (dx * dx + dy * dy <= shadow * shadow) text_at(f, x + dx + 1, y + dy + 2, s, 0, 0, 0, 0.16f);
    text_at(f, x, y, s, r, g, b, 1.0f);
}

// ---------------------------------------------------------------- date
static const char *const DAY_FR[7] = {"dimanche", "lundi", "mardi", "mercredi", "jeudi", "vendredi", "samedi"};
static const char *const MON_FR[12] = {"janvier", "février", "mars", "avril", "mai", "juin", "juillet", "août",
                                       "septembre", "octobre", "novembre", "décembre"};
static const char *const DAY_EN[7] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char *const MON_EN[12] = {"January", "February", "March", "April", "May", "June", "July", "August",
                                       "September", "October", "November", "December"};

static void date_long(char *o, size_t n, const struct tm *t, bool en)
{
    if (en) snprintf(o, n, "%s, %s %d", DAY_EN[t->tm_wday], MON_EN[t->tm_mon], t->tm_mday);
    else snprintf(o, n, "%s %d%s %s", DAY_FR[t->tm_wday], t->tm_mday, t->tm_mday == 1 ? "er" : "", MON_FR[t->tm_mon]);
}

static void date_short(char *o, size_t n, const struct tm *t, bool en)
{
    if (en) snprintf(o, n, "%.3s %d", DAY_EN[t->tm_wday], t->tm_mday);
    else snprintf(o, n, "%.3s. %d", DAY_FR[t->tm_wday], t->tm_mday);
}

// ---------------------------------------------------------------- background
void clock_make_bg(uint16_t *dst, const uint16_t *src, int stride, int size, int style, int dim_pct)
{
    int veil_h = style == CLOCK_DIGITS ? size * 150 / 410 : 0;
    for (int y = 0; y < size; y++) {
        // the veil: darker at the top, under the digits, fading out by 150 px (410 px scale)
        float v = 1.0f;
        if (y < veil_h) { float k = 1.0f - (float)y / veil_h; v = 1.0f - 0.6f * powf(k, 1.3f); }
        int m = (int)(dim_pct * v * 256 / 100);
        for (int x = 0; x < size; x++) {
            int r, g, b;
            unrgb(src[y * stride + x], &r, &g, &b);
            dst[y * stride + x] = rgb(r * m >> 8, g * m >> 8, b * m >> 8);
        }
    }
}

// ---------------------------------------------------------------- hands
// shapes in the hand's own frame: u along the hand (from the pivot), v across; signed distance in pixels
typedef float (*shape_fn)(float u, float v, float k);

static float sd_ellipse(float u, float v, float cu, float a, float b)
{
    float du = (u - cu) / a, dv = v / b;
    return (sqrtf(du * du + dv * dv) - 1.0f) * (a < b ? a : b);
}
static float sd_capsule(float u, float v, float u0, float v0, float u1, float v1, float rad)
{
    float pu = u - u0, pv = v - v0, du = u1 - u0, dv = v1 - v0;
    float h = (pu * du + pv * dv) / (du * du + dv * dv);
    h = h < 0 ? 0 : h > 1 ? 1 : h;
    pu -= du * h; pv -= dv * h;
    return sqrtf(pu * pu + pv * pv) - rad;
}

// the minute hand: one of his long ears (fur outside, cream inside)
static float ear_out(float u, float v, float k) { return sd_ellipse(u, v, 72 * k, 86 * k, 19 * k); }
static float ear_in(float u, float v, float k) { return sd_ellipse(u, v, 80 * k, 64 * k, 8.5f * k); }
// the hour hand: a carrot, tip at 112 px (410 px scale), round base at the pivot, leaves behind it
#define CARROT_L 112.0f
#define CARROT_W 14.0f
static float carrot(float u, float v, float k)
{
    float L = CARROT_L * k, W = CARROT_W * k;
    if (u < 0) return sqrtf(u * u + v * v) - W;
    float hw = W * (1.0f - u / L);
    float a = fabsf(v) - hw, b = u - L;
    return a > b ? a : b;
}
static float leaves(float u, float v, float k)
{
    float d = 1e9f;
    for (int i = -1; i <= 1; i++) {
        float ang = i * 0.49f, len = 22 * k;
        float e = sd_capsule(u, v, 0, 0, -len * cosf(ang), len * sinf(ang), 2.6f * k);
        if (e < d) d = e;
    }
    return d;
}
static float hand_union(float u, float v, float k, bool hour)
{
    if (!hour) return ear_out(u, v, k);
    float a = carrot(u, v, k), b = leaves(u, v, k);
    return a < b ? a : b;
}

static void disc(float cx, float cy, float rad, int r, int g, int b, float alpha)
{
    for (int y = (int)(cy - rad - 1); y <= (int)(cy + rad + 1); y++)
        for (int x = (int)(cx - rad - 1); x <= (int)(cx + rad + 1); x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d = sqrtf(dx * dx + dy * dy) - rad;
            if (d < 0.5f) put(x, y, r, g, b, (0.5f - d > 1 ? 1 : 0.5f - d) * alpha);
        }
}

// Yeeti: an antenna, a thin lilac stalk with a fluffy ball at its end
static void antenna(float cx, float cy, float ang, float k, bool hour)
{
    float L = (hour ? 100 : 150) * k, br = (hour ? 15 : 13) * k;
    float ex = cx + L * sinf(ang), ey = cy - L * cosf(ang);
    for (int pass = 0; pass < 2; pass++) {
        float o = pass == 0 ? 3 * k : 0;
        int x0 = (int)fminf(cx, ex) - br - 6, x1 = (int)fmaxf(cx, ex) + br + 6;
        int y0 = (int)fminf(cy, ey) - br - 6, y1 = (int)fmaxf(cy, ey) + br + 6;
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) {
                float u = x + 0.5f - o, v = y + 0.5f - o * 1.3f;
                float d1 = sd_capsule(u, v, cx, cy, ex, ey, 3.2f * k);
                float dx = u - ex, dy = v - ey, d2 = sqrtf(dx * dx + dy * dy) - br;
                if (pass == 0) { float d = fminf(d1, d2); if (d < 3 * k) put(x, y, 0, 0, 0, fminf(1, 0.5f - d / (3 * k)) * 0.4f); continue; }
                if (d1 < 0.5f) put(x, y, 160, 128, 196, fminf(1, 0.5f - d1));
                if (d2 < 0.5f) put(x, y, 186, 150, 222, fminf(1, 0.5f - d2));
            }
    }
    disc(ex - br * 0.35f, ey - br * 0.35f, br * 0.35f, 222, 200, 245, 0.8f);   // light on the ball
}

// draw one hand: shadow, then its shapes
static void hand(float cx, float cy, float ang, float k, bool hour)
{
    float dx_ = sinf(ang), dy_ = -cosf(ang);   // along the hand
    float nx = cosf(ang), ny = sinf(ang);      // across it
    int R = (int)((hour ? CARROT_L + 4 : 160) * k) + 8;
    int x0 = (int)cx - R, x1 = (int)cx + R, y0 = (int)cy - R, y1 = (int)cy + R;
    for (int pass = 0; pass < 2; pass++) {
        float ox = pass == 0 ? 3 * k : 0, oy = pass == 0 ? 4 * k : 0;   // the shadow falls down-right
        for (int y = y0; y <= y1 + 4; y++)
            for (int x = x0; x <= x1 + 4; x++) {
                float px = x + 0.5f - cx - ox, py = y + 0.5f - cy - oy;
                float u = px * dx_ + py * dy_, v = px * nx + py * ny;
                if (pass == 0) {
                    float d = hand_union(u, v, k, hour);
                    if (d < 3 * k) { float a = 0.5f - d / (3 * k); put(x, y, 0, 0, 0, (a > 1 ? 1 : a) * 0.45f); }
                    continue;
                }
                if (hour) {
                    float d = leaves(u, v, k);
                    if (d < 0.5f) put(x, y, 90, 160, 70, 0.5f - d);
                    d = carrot(u, v, k);
                    if (d < 0.5f) {
                        put(x, y, 226, 120, 60, 0.5f - d);
                        // a few dark rings across the carrot
                        float L = CARROT_L * k, hw = CARROT_W * k * (1.0f - u / L);
                        for (int r = 1; r <= 4; r++) {
                            float ur = r * L / 5.2f;
                            if (fabsf(u - ur) < 0.9f && v < 0 && -v < hw * 0.75f) put(x, y, 175, 82, 38, 0.8f);
                        }
                    }
                } else {
                    float d = ear_out(u, v, k);
                    if (d < 0.5f) put(x, y, 205, 120, 70, 0.5f - d);
                    d = ear_in(u, v, k);
                    if (d < 0.5f) put(x, y, 250, 225, 195, 0.5f - d);
                }
            }
    }
}

static void dial(const struct tm *t, float k, bool en, int sx, int sy, bool with_date)
{
    float c = s_size / 2.0f, cx = c + sx, cy = c + sy;
    for (int i = 0; i < 60; i++) {   // minute dots, bigger every 5 minutes
        float a = i * 6 * (float)M_PI / 180, big = i % 5 == 0;
        float r1 = c - (big ? 8 : 9) * k;
        disc(cx + r1 * sinf(a), cy - r1 * cosf(a), (big ? 5 : 1.6f) * k, 255, 240, 222, big ? 1.0f : 0.6f);
    }
    static const char *const NUM[4] = {"12", "3", "6", "9"};
    for (int i = 0; i < 4; i++) {
        float a = i * 90 * (float)M_PI / 180, r1 = c - 38 * k;
        text_c(&F_NUM, (int)(cx + r1 * sinf(a)), (int)(cy - r1 * cosf(a) + 2 * k), NUM[i], 255, 240, 222, 3);
    }
    if (with_date) {
        char d[24];
        date_short(d, sizeof(d), t, en);
        text_c(&F_DATE, (int)cx, (int)(cy + 88 * k), d, 255, 225, 190, 3);
    }
    float m = t->tm_min, h = (t->tm_hour % 12) + m / 60.0f;
    if (s_theme == CLOCK_YEETI) {
        antenna(cx, cy, m * 6 * (float)M_PI / 180, k, false);
        antenna(cx, cy, h * 30 * (float)M_PI / 180, k, true);
        disc(cx, cy, 13 * k, 236, 150, 170, 1.0f);   // a pink cheek
        disc(cx - 4 * k, cy - 4 * k, 4 * k, 250, 200, 210, 0.9f);
        return;
    }
    hand(cx, cy, m * 6 * (float)M_PI / 180, k, false);
    hand(cx, cy, h * 30 * (float)M_PI / 180, k, true);
    disc(cx, cy, 14 * k, 38, 128, 128, 1.0f);   // the pompom
    for (int j = 0; j < 14; j++) {
        float a = j * 2 * (float)M_PI / 14;
        disc(cx + 9 * k * cosf(a), cy + 9 * k * sinf(a), 3 * k, 60, 160, 158, 1.0f);
    }
}

void clock_draw(uint16_t *fb, int stride, int size, const uint16_t *bg, const struct tm *t, int style,
                bool en, int sx, int sy, bool with_date)
{
    s_fb = fb; s_stride = stride; s_size = size;
    for (int y = 0; y < size; y++)
        if (bg) memcpy(fb + y * stride, bg + y * stride, size * 2);
        else memset(fb + y * stride, 0, size * 2);
    float k = size / 410.0f;
    if (style == CLOCK_HANDS) { dial(t, k, en, sx, sy, with_date); return; }
    char hm[16];
    snprintf(hm, sizeof(hm), "%02d:%02d", t->tm_hour, t->tm_min);
    text_c(&F_CLOCK, size / 2 + sx, (int)(66 * k) + sy, hm, 255, 240, 222, 4);
    if (with_date) {
        char d[40];
        date_long(d, sizeof(d), t, en);
        text_c(&F_DATE, size / 2 + sx, (int)(120 * k) + sy, d, 255, 225, 190, 3);
    }
}

void clock_strip(uint16_t *fb, int stride, int width, int y0, int y1, const struct tm *t, bool en, int batt_pct, bool charging)
{
    for (int y = y0; y < y1; y++) memset(fb + y * stride, 0, width * 2);   // black: the AMOLED stays off there
    // drawn as a face of width x y1 (put() clips to s_size): the strip lies inside the framebuffer's rows
    s_fb = fb; s_stride = stride; s_size = y1 > width ? y1 : width;
    char d[40];
    date_long(d, sizeof(d), t, en);
    int cy = y0 + (y1 - y0) * 38 / 100;
    text_at(&F_DATE, width / 2 - text_w(&F_DATE, d) / 2, cy - F_DATE.h / 2, d, 255, 240, 222, 1.0f);
    if (batt_pct < 0) return;
    char b[16];
    snprintf(b, sizeof(b), "%d %%", batt_pct);
    int bw = 26, bh = 13, tw = text_w(&F_DATE, b), gap = 8;
    int x = width / 2 - (bw + gap + tw) / 2, by = y0 + (y1 - y0) * 78 / 100;
    int fr = batt_pct < 20 ? 220 : 170, fg = batt_pct < 20 ? 80 : 150, fbl = batt_pct < 20 ? 60 : 130;
    for (int yy = 0; yy < bh; yy++)   // a little battery: outline, fill as charged, a nub on the right
        for (int xx = 0; xx < bw; xx++) {
            bool edge = yy < 2 || yy >= bh - 2 || xx < 2 || xx >= bw - 2;
            bool fill = xx >= 3 && xx < 3 + (bw - 6) * batt_pct / 100 && yy >= 3 && yy < bh - 3;
            if (edge || fill) put(x + xx, by - bh / 2 + yy, charging && fill ? 110 : fr, charging && fill ? 190 : fg, charging && fill ? 90 : fbl, 1.0f);
        }
    for (int yy = bh / 2 - 3; yy < bh / 2 + 3; yy++) for (int xx = 0; xx < 3; xx++) put(x + bw + xx, by - bh / 2 + yy, fr, fg, fbl, 1.0f);
    text_at(&F_DATE, x + bw + gap + 3, by - F_DATE.h / 2, b, 170, 150, 130, 1.0f);
}

// ---------------------------------------------------------------- stopwatch and timer screen
// the buttons sit on the diagonals, at this distance from the centre (410 px scale), this big
#define TB_DIST 141.0f
#define TB_RAD  33.0f

static void tb_pos(int size, int i, float *cx, float *cy)
{
    float k = size / 410.0f, c = size / 2.0f, o = TB_DIST * k * 0.70710678f;
    *cx = c + (i == TB_START || i == TB_STOP ? -o : o);
    *cy = c + (i == TB_START || i == TB_PAUSE ? -o : o);
}

void timer_make_bg(uint16_t *dst, const uint16_t *src, int stride, int size, int dim_pct)
{
    // the picture darker, and darker still in a soft band behind the digits
    float c = size / 2.0f, band = size * 62 / 410.0f;
    for (int y = 0; y < size; y++) {
        float d = fabsf(y + 0.5f - c) / band, v = d < 1 ? 0.45f : d < 1.8f ? 0.45f + 0.55f * (d - 1) / 0.8f : 1.0f;
        int m = (int)(dim_pct * v * 256 / 100);
        for (int x = 0; x < size; x++) {
            int r, g, b;
            unrgb(src[y * stride + x], &r, &g, &b);
            dst[y * stride + x] = rgb(r * m >> 8, g * m >> 8, b * m >> 8);
        }
    }
}

void timer_band(int size, int *y0, int *y1)
{
    float k = size / 410.0f;
    *y0 = ((int)(size / 2 - 60 * k)) & ~1;
    *y1 = ((int)(size / 2 + 100 * k) + 1) & ~1;
}

int timer_hit(int size, int x, int y)
{
    float k = size / 410.0f, c = size / 2.0f;
    for (int i = 0; i < TB_N; i++) {
        float bx, by;
        tb_pos(size, i, &bx, &by);
        float dx = x - bx, dy = y - by, r = TB_RAD * k * 1.6f;   // a generous target: a finger is not a stylus
        if (dx * dx + dy * dy < r * r) return i;
    }
    float dx = x - c, dy = y - c, r = 95 * k;
    return dx * dx + dy * dy < r * r ? TB_MIDDLE : TB_NONE;
}

// a filled triangle (anti-aliased by 4x4 supersampling)
static void tri(float ax, float ay, float bx, float by, float cx, float cy, int r, int g, int b, float alpha)
{
    int x0 = (int)fminf(ax, fminf(bx, cx)) - 1, x1 = (int)fmaxf(ax, fmaxf(bx, cx)) + 1;
    int y0 = (int)fminf(ay, fminf(by, cy)) - 1, y1 = (int)fmaxf(ay, fmaxf(by, cy)) + 1;
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            int in = 0;
            for (int s = 0; s < 16; s++) {
                float px = x + (s % 4 + 0.5f) / 4, py = y + (s / 4 + 0.5f) / 4;
                float e1 = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
                float e2 = (cx - bx) * (py - by) - (cy - by) * (px - bx);
                float e3 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
                if ((e1 >= 0 && e2 >= 0 && e3 >= 0) || (e1 <= 0 && e2 <= 0 && e3 <= 0)) in++;
            }
            if (in) put(x, y, r, g, b, in / 16.0f * alpha);
        }
}

static void rect_aa(float x0, float y0, float x1, float y1, float rad, int r, int g, int b, float alpha)
{
    for (int y = (int)y0 - 1; y <= (int)y1 + 1; y++)
        for (int x = (int)x0 - 1; x <= (int)x1 + 1; x++) {
            float cx = fminf(fmaxf(x + 0.5f, x0 + rad), x1 - rad), cy = fminf(fmaxf(y + 0.5f, y0 + rad), y1 - rad);
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d = sqrtf(dx * dx + dy * dy) - rad;
            if (d < 0.5f) put(x, y, r, g, b, fminf(1, 0.5f - d) * alpha);
        }
}

// an open ring (the reset arrow): from angle a0 to a1 (radians, clockwise from the top)
static void arc(float cx, float cy, float rad, float w, float a0, float a1, int r, int g, int b, float alpha)
{
    for (int y = (int)(cy - rad - w); y <= (int)(cy + rad + w); y++)
        for (int x = (int)(cx - rad - w); x <= (int)(cx + rad + w); x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy, a = atan2f(dx, -dy);
            if (a < 0) a += 2 * (float)M_PI;
            if (a < a0 || a > a1) continue;
            float d = fabsf(sqrtf(dx * dx + dy * dy) - rad) - w / 2;
            if (d < 0.5f) put(x, y, r, g, b, fminf(1, 0.5f - d) * alpha);
        }
}

static void button(int size, int i, bool enabled, bool pressed)
{
    float k = size / 410.0f, cx, cy, R = TB_RAD * k;
    tb_pos(size, i, &cx, &cy);
    static const uint8_t COL[TB_N][3] = {{92, 178, 104}, {232, 170, 70}, {218, 88, 78}, {96, 150, 196}};
    int r = COL[i][0], g = COL[i][1], b = COL[i][2];
    if (!enabled) { int l = (r + g + b) / 3; r = g = b = l * 55 / 100; }
    if (pressed) { r = r + (255 - r) / 2; g = g + (255 - g) / 2; b = b + (255 - b) / 2; }
    disc(cx + 2 * k, cy + 3 * k, R + 1, 0, 0, 0, 0.45f);        // shadow
    disc(cx, cy, R, r, g, b, 1.0f);
    disc(cx, cy, R - 3 * k, r * 85 / 100, g * 85 / 100, b * 85 / 100, 1.0f);   // a rim
    int ir = 255, ig = 248, ib = 236;
    float a = enabled ? 1.0f : 0.55f, s = R * 0.42f;
    if (i == TB_START) tri(cx - s * 0.7f, cy - s, cx - s * 0.7f, cy + s, cx + s * 1.05f, cy, ir, ig, ib, a);
    else if (i == TB_PAUSE) {
        rect_aa(cx - s * 0.85f, cy - s, cx - s * 0.25f, cy + s, 2.5f * k, ir, ig, ib, a);
        rect_aa(cx + s * 0.25f, cy - s, cx + s * 0.85f, cy + s, 2.5f * k, ir, ig, ib, a);
    } else if (i == TB_STOP) rect_aa(cx - s * 0.8f, cy - s * 0.8f, cx + s * 0.8f, cy + s * 0.8f, 3 * k, ir, ig, ib, a);
    else {   // reset: an arrow going round clockwise, the gap and its head at the top left
        float rr = s * 0.92f, w = 5.5f * k, a1 = 2 * (float)M_PI - 1.0f;
        arc(cx, cy, rr, w, 0.0f, a1, ir, ig, ib, a);
        float px = cx + rr * sinf(a1), py = cy - rr * cosf(a1);   // the end of the ring
        float tx = cosf(a1), ty = sinf(a1), nx = sinf(a1), ny = -cosf(a1);   // along it, and outwards
        float L = 9 * k, W = 8 * k;
        tri(px + tx * L, py + ty * L, px + nx * W - tx * 2 * k, py + ny * W - ty * 2 * k,
            px - nx * W - tx * 2 * k, py - ny * W - ty * 2 * k, ir, ig, ib, a);
    }
}

static const char *timer_title(const timer_view_t *v)
{
    if (v->kind == TV_CHRONO) return v->en ? "Stopwatch" : "Chrono";
    return v->en ? "Timer" : "Minuteur";
}

static const char *timer_state(const timer_view_t *v)
{
    switch (v->state) {
    case TV_PAUSE: return v->en ? "Paused" : "En pause";
    case TV_STOP: return v->en ? "Stopped" : "Stoppé";
    case TV_DONE: return v->en ? "Time's up!" : "Terminé !";
    default: return "";
    }
}

void timer_draw(uint16_t *fb, int stride, int size, const uint16_t *bg, const timer_view_t *v)
{
    s_fb = fb; s_stride = stride; s_size = size;
    for (int y = 0; y < size; y++)
        if (bg) memcpy(fb + y * stride, bg + y * stride, size * 2);
        else memset(fb + y * stride, 0, size * 2);
    float k = size / 410.0f;
    int c = size / 2;
    text_c(&F_DATE, c, (int)(c - 78 * k), timer_title(v), 255, 225, 190, 3);
    int64_t ms = v->ms < 0 ? 0 : v->ms;
    // the timer counts whole seconds up (5:00 shows until a full second has gone), the stopwatch down
    int64_t s = v->kind == TV_TIMER ? (ms + 999) / 1000 : ms / 1000;
    char t[16], d[2] = {(char)('0' + ms / 100 % 10), 0};
    snprintf(t, sizeof(t), "%02d:%02d:%02d", (int)(s / 3600 % 100), (int)(s / 60 % 60), (int)(s % 60));
    int r = 255, g = 240, b = 222;
    if (v->state == TV_PAUSE) { r = 250; g = 205; b = 120; }
    else if (v->state == TV_STOP) { r = 200; g = 190; b = 180; }
    else if (v->state == TV_DONE) { r = 255; g = 120; b = 100; if (v->blink) { r /= 2; g /= 2; b /= 2; } }
    if (v->kind == TV_CHRONO) {
        // the stopwatch's tenths: a smaller digit after a dot, on the big digits' baseline, the whole centred
        const float sc = 0.6f;
        int wt = text_w(&F_CLOCK, t), gap = (int)(4 * k), dot = (int)(9 * k) | 1;
        int wd = (int)(text_w(&F_CLOCK, d) * sc + 0.5f);
        int x = c - (wt + gap + dot + gap + wd) / 2, y0 = c - F_CLOCK.h / 2, base = y0 + (int)(F_CLOCK.h * 0.812f);
        text_c(&F_CLOCK, x + wt / 2, c, t, r, g, b, 4);
        int dx = x + wt + gap + dot / 2, dy = base - dot / 2;
        for (int yy = -dot; yy <= dot; yy++)   // the dot, with the same soft shadow
            for (int xx = -dot; xx <= dot; xx++) {
                float q = sqrtf((float)(xx * xx + yy * yy)), rr = dot / 2.0f;
                if (q <= rr + 3) put(dx + xx + 1, dy + yy + 2, 0, 0, 0, 0.35f);
                if (q <= rr + 0.5f) put(dx + xx, dy + yy, r, g, b, q > rr - 0.5f ? rr + 0.5f - q : 1.0f);
            }
        // the tenth: the big digits' font at 60 %, on the same baseline
        int tx = x + wt + gap + dot + gap, ty = base - (int)(F_CLOCK.h * 0.812f * sc + 0.5f);
        for (int sy = -3; sy <= 3; sy++)
            for (int sx = -3; sx <= 3; sx++)
                if (sx * sx + sy * sy <= 9) text_at_s(&F_CLOCK, sc, tx + sx + 1, ty + sy + 2, d, 0, 0, 0, 0.16f);
        text_at_s(&F_CLOCK, sc, tx, ty, d, r, g, b, 1.0f);
    } else text_c(&F_CLOCK, c, c, t, r, g, b, 4);
    const char *st = timer_state(v);
    if (st[0]) text_c(&F_DATE, c, (int)(c + 66 * k), st, r, g, b, 3);
    bool run = v->state == TV_RUN;
    bool en[TB_N] = {
        !run,                                                                  // start / resume
        run,                                                                   // pause
        run || v->state == TV_PAUSE || v->state == TV_DONE,                    // stop (the bell too)
        v->state != TV_ZERO || run,                                            // reset
    };
    for (int i = 0; i < TB_N; i++) button(size, i, en[i], v->pressed == i);
}
