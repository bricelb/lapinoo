// Touch (CST816-class controller at 0x15 on the shared I2C bus) and the volume screen.
// Tap the rabbit -> five pills: Mute / 25% / 50% / 75% / Max. Tapping one sets the volume and goes back.

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_task_wdt.h"
#include "net.h"
#include "nvs.h"
#include "codec_init.h"
#include "audio.h"
#include "ui.h"
#include "board.h"

static const char *TAG = "ui";

#if defined(BOARD_06)
#define TP_RST 9      // 2.06: GPIO9 (INT on GPIO38, unused: polled); FT6146 at 0x38 or CST820B at 0x15
#else
#define TP_RST 1      // 1.85B: GPIO1 (INT on GPIO4, unused: polled); CST816 at 0x15
#endif
#define W 360         // the settings screens are laid out for 360 px (centred in the 410 px square on the 06)
#define AW ANIM_W     // the animation square
#define UO ((AW - W) / 2)   // offset of the settings screens in the animation square
#define TP_FLIP 0     // 1 if the touch panel turns out mounted rotated 180 deg
static int s_tp_addr = 0x15;

static i2c_master_dev_handle_t s_tp;
static QueueHandle_t s_taps;
static volatile int64_t s_last_touch;
int64_t ui_last_touch_us(void) { return s_last_touch; }

// ---------------------------------------------------------------- volume
static const char *LABELS[UI_NLEVELS] = {"Mute", "25%", "50%", "75%", "Max"};
static const int CODEC_VOL[UI_NLEVELS] = {0, 72, 80, 88, 96};   // esp_codec_dev scale (0..100 = -49.5..0 dB)
static int s_level = 3;

int ui_level(void) { return s_level; }

void ui_set_level(int lvl, bool save)
{
    if (lvl < 0 || lvl >= UI_NLEVELS) return;
    s_level = lvl;
    audio_set_volume(CODEC_VOL[lvl]);
    if (save) {
        nvs_handle_t h;
        if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "vol", lvl); nvs_commit(h); nvs_close(h); }
    }
    ESP_LOGI(TAG, "volume %s", LABELS[lvl]);
}

// ---------------------------------------------------------------- touch
static bool tp_read(int *x, int *y)
{
    uint8_t reg = 0x02, st[2] = {0}, pos[4] = {0};
    if (i2c_master_transmit_receive(s_tp, &reg, 1, st, 2, 50) != ESP_OK) return false;
    if (!st[0] || (st[1] >> 6) == 0x01) return false;   // no finger, or lift-up event
    reg = 0x03;
    if (i2c_master_transmit_receive(s_tp, &reg, 1, pos, 4, 50) != ESP_OK) return false;
    *x = ((pos[0] & 0x0f) << 8) | pos[1];
    *y = ((pos[2] & 0x0f) << 8) | pos[3];
    if (TP_FLIP) { *x = AW - *x; *y = AW - *y; }
    return true;
}

static void touch_task(void *arg)
{
    bool down = false;
    int lx = 0, ly = 0;
    int64_t t0 = 0;
    for (;;) {
        int x, y;
        bool t = tp_read(&x, &y);
        if (t) { lx = x; ly = y; }
        if (t) s_last_touch = esp_timer_get_time();
        if (down && !t) {   // released: one tap at the last position
            ui_tap_t tap = {lx, ly, (int)((esp_timer_get_time() - t0) / 1000)};
            xQueueSend(s_taps, &tap, 0);
            ESP_LOGI(TAG, "tap at %d,%d (%d ms)", lx, ly, tap.ms);
        }
        if (t && !down) t0 = esp_timer_get_time();
        down = t;
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}

bool ui_get_tap(ui_tap_t *t, int wait_ms) { return xQueueReceive(s_taps, t, pdMS_TO_TICKS(wait_ms)) == pdTRUE; }
void ui_fake_tap(int x, int y) { ui_tap_t t = {x, y}; xQueueSend(s_taps, &t, 0); ESP_LOGI(TAG, "usb tap at %d,%d", x, y); }
bool ui_tap_pending(void) { return uxQueueMessagesWaiting(s_taps) > 0; }

void ui_init(void)
{
    s_taps = xQueueCreate(4, sizeof(ui_tap_t));
    nvs_handle_t h;
    uint8_t v;
    if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) { if (nvs_get_u8(h, "vol", &v) == ESP_OK) s_level = v < UI_NLEVELS ? v : 3; nvs_close(h); }
    ui_set_level(s_level, false);

    i2c_master_bus_handle_t bus = get_i2c_bus_handle(0);   // opened by the codec init
    if (!bus) { ESP_LOGE(TAG, "no I2C bus: touch disabled"); return; }
    gpio_config_t io = {.pin_bit_mask = 1ULL << TP_RST, .mode = GPIO_MODE_OUTPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&io);
    gpio_set_level(TP_RST, 0); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(TP_RST, 1); vTaskDelay(pdMS_TO_TICKS(120));
#if defined(BOARD_06)
    // two touch chips are fitted on this board: FT6146 (0x38) or CST820B (0x15); both report the first finger
    // at registers 0x02..0x06 the same way
    s_tp_addr = i2c_master_probe(bus, 0x38, 100) == ESP_OK ? 0x38 : 0x15;
#endif
    i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = s_tp_addr, .scl_speed_hz = 400000};
    if (i2c_master_bus_add_device(bus, &dc, &s_tp) != ESP_OK) { ESP_LOGE(TAG, "touch add failed"); return; }
    // the CST8xx dozes after a few seconds without a touch and then misses light taps: keep it awake
    uint8_t no_sleep[2] = {0xFE, 0x01};
    if (s_tp_addr == 0x15 && i2c_master_transmit(s_tp, no_sleep, 2, 50) != ESP_OK) ESP_LOGW(TAG, "could not disable touch auto-sleep");
    ESP_LOGI(TAG, "touch chip at 0x%02x", s_tp_addr);
    xTaskCreatePinnedToCoreWithCaps(touch_task, "touch", 3072, NULL, 4, NULL, 0, MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "touch ready, volume %s", LABELS[s_level]);
}

// ---------------------------------------------------------------- drawing (RGB565 big endian)
#define BE(c) ((uint16_t)(((c) >> 8) | ((c) << 8)))
#define RGB(r, g, b) BE((uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))

// 5x7 glyphs, only the characters the menu needs
static const struct { char c; uint8_t rows[7]; } FONT[] = {
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}}, {'u', {0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D}},
    {'t', {0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06}}, {'e', {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E}},
    {'a', {0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F}}, {'x', {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}}, {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}}, {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}},
    {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}}, {'o', {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E}},
    {'d', {0x01, 0x01, 0x0D, 0x13, 0x11, 0x11, 0x0F}},
};

static void text(uint16_t *fb, int stride, int cx, int cy, const char *s, int sc, uint16_t col)
{
    int n = strlen(s), w = n * 6 * sc - sc, x0 = cx - w / 2, y0 = cy - 7 * sc / 2;
    for (int k = 0; k < n; k++) {
        const uint8_t *g = NULL;
        for (size_t i = 0; i < sizeof(FONT) / sizeof(FONT[0]); i++) if (FONT[i].c == s[k]) g = FONT[i].rows;
        if (!g) continue;
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 5; c++)
                if (g[r] & (0x10 >> c))
                    for (int dy = 0; dy < sc; dy++)
                        for (int dx = 0; dx < sc; dx++)
                            fb[(y0 + r * sc + dy) * stride + x0 + k * 6 * sc + c * sc + dx] = col;
    }
}

static void pill(uint16_t *fb, int stride, int x0, int y0, int w, int h, uint16_t col)
{
    int r = h / 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int dx = x < r ? r - x : (x >= w - r ? x - (w - r - 1) : 0), dy = y - r;
            if (dx * dx + dy * dy <= r * r) fb[(y0 + y) * stride + x0 + x] = col;
        }
}

#define PILL_W 200
#define PILL_H 38
#define PILL_GAP 8
#define NPILLS (UI_NLEVELS + 1)   // volumes + Dodo
static int pill_y(int i) { return (W - (NPILLS * PILL_H + (NPILLS - 1) * PILL_GAP)) / 2 + i * (PILL_H + PILL_GAP); }

void ui_draw_volume(uint16_t *fb, int stride)
{
    const uint16_t accent = RGB(200, 100, 70), grey = RGB(70, 70, 70), night = RGB(40, 50, 110), white = 0xFFFF;
    for (int y = 0; y < W; y++) memset(fb + y * stride, 0, stride * 2);
    for (int i = 0; i < NPILLS; i++) {
        int x0 = (W - PILL_W) / 2, y0 = pill_y(i);
        if (i == UI_ACT_SLEEP) {
            pill(fb, stride, x0, y0, PILL_W, PILL_H, night);
            text(fb, stride, W / 2, y0 + PILL_H / 2, net_lang_en() ? "Sleep" : "Dodo", 3, white);
            continue;
        }
        bool sel = i == s_level;
        pill(fb, stride, x0, y0, PILL_W, PILL_H, sel ? accent : grey);
        if (!sel) pill(fb, stride, x0 + 3, y0 + 3, PILL_W - 6, PILL_H - 6, 0);
        text(fb, stride, W / 2, y0 + PILL_H / 2, LABELS[i], 3, white);
    }
}

int ui_hit_volume(int x, int y)
{
    for (int i = 0; i < NPILLS; i++) {
        int y0 = pill_y(i) - PILL_GAP / 2;
        if (y >= y0 && y < y0 + PILL_H + PILL_GAP && x > (W - PILL_W) / 2 - 24 && x < (W + PILL_W) / 2 + 24) return i;
    }
    return -1;
}

// ---------------------------------------------------------------- speech bubble over the rabbit
// Drawn once into a PSRAM image (colour + mask), then copied over every frame the display loop draws.
#include "font_bubble.h"
#define BUB_PAD_X 14
#define BUB_PAD_Y 9
#define BUB_R 20
#define BUB_BORDER 3
#define BUB_TAIL 16
#define LINE_H (FONT_H + 2)
static uint16_t *s_bub;            // colour, w x h
static uint8_t *s_bub_m;           // 1 = bubble pixel
static int s_bx, s_by, s_bw, s_bh;
static volatile int s_bub_gen;     // changes with each new bubble (the first frame pushes it whole)
static int s_bub_drawn = -1;

static int text_w(const char *s)
{
    int w = 0;
    for (; *s; s++) if (*s >= 32 && *s < 127 && *s != '|') w += FONT_W[*s - 32];
    return w;
}

static uint16_t mix(uint16_t bg_be, int r, int g, int b, int a)   // a 0..15
{
    uint16_t c = BE(bg_be);
    int br = (c >> 11) << 3, bgc = ((c >> 5) & 63) << 2, bb = (c & 31) << 3;
    br += (r - br) * a / 15; bgc += (g - bgc) * a / 15; bb += (b - bb) * a / 15;
    return RGB(br, bgc, bb);
}

static bool in_round(int x, int y, int w, int h, int r)
{
    if (x < 0 || y < 0 || x >= w || y >= h) return false;
    int dx = x < r ? r - x : (x >= w - r ? x - (w - r - 1) : 0);
    int dy = y < r ? r - y : (y >= h - r ? y - (h - r - 1) : 0);
    return dx * dx + dy * dy <= r * r;
}

static bool in_tail(int x, int y, int tx, int by, int sz)   // triangle on the top edge (by), pointing up at the rabbit
{
    int d = by - y;   // height above the edge
    return d >= -4 && d < sz && x >= tx + d / 4 && x < tx + sz + 4 - d * (sz + 4) / sz;
}

void ui_bubble_set(const char *const *lines, int n)
{
    if (!lines || n <= 0) { s_bw = 0; s_bub_gen++; return; }
    int tw = 0;
    for (int i = 0; i < n; i++) { int w = text_w(lines[i]); if (w > tw) tw = w; }
    int w = tw + 2 * BUB_PAD_X, h = n * LINE_H + 2 * BUB_PAD_Y, th = h + BUB_TAIL;
    uint16_t *img = heap_caps_malloc(w * th * 2, MALLOC_CAP_SPIRAM);
    uint8_t *m = heap_caps_calloc(w * th, 1, MALLOC_CAP_SPIRAM);
    if (!img || !m) { free(img); free(m); return; }
    const uint16_t border = RGB(150, 95, 70), fill = RGB(255, 252, 246);
    int tx = w / 2 - 40, T0 = BUB_TAIL;   // the rounded box starts T0 rows down, under the tail
    for (int y = 0; y < th; y++)
        for (int x = 0; x < w; x++) {
            int yb = y - T0;
            bool out = in_round(x, yb, w, h, BUB_R) || in_tail(x, y, tx, T0 + BUB_BORDER, BUB_TAIL + BUB_BORDER);
            bool in = in_round(x - BUB_BORDER, yb - BUB_BORDER, w - 2 * BUB_BORDER, h - 2 * BUB_BORDER, BUB_R - BUB_BORDER) ||
                      in_tail(x, y, tx + BUB_BORDER + 1, T0 + BUB_BORDER + 1, BUB_TAIL - BUB_BORDER - 2);
            m[y * w + x] = out;
            img[y * w + x] = in ? fill : border;
        }
    for (int i = 0; i < n; i++) {   // centred lines; '|' switches between brown and orange
        const char *s = lines[i];
        int x = (w - text_w(s)) / 2, y0 = BUB_TAIL + BUB_PAD_Y + i * LINE_H + 1;
        bool hi = false;
        for (; *s; s++) {
            if (*s == '|') { hi = !hi; continue; }
            if (*s < 32 || *s > 126) continue;
            int c = *s - 32, gw = FONT_W[c], stride = (gw + 1) / 2;
            const uint8_t *g = FONT_PX + FONT_OFF[c];
            for (int r = 0; r < FONT_H; r++)
                for (int k = 0; k < gw; k++) {
                    int a = (g[r * stride + k / 2] >> (k & 1 ? 0 : 4)) & 15;
                    if (!a || x + k >= w) continue;
                    uint16_t *p = &img[(y0 + r) * w + x + k];
                    *p = hi ? mix(*p, 205, 85, 40, a) : mix(*p, 75, 50, 40, a);
                }
            x += gw;
        }
    }
    // over the desk, under the rabbit's face, centred
    s_bw = 0;
    free(s_bub); free(s_bub_m);
    s_bub = img; s_bub_m = m;
    s_bx = (AW - w) / 2; s_by = 326 * AW / 360 - th; s_bh = th; s_bw = w;
    s_bub_gen++;
}

void ui_bubble_apply(uint16_t *fb, int stride, int *x0, int *y0, int *x1, int *y1)
{
    int w = s_bw;
    if (!w) { s_bub_drawn = -1; return; }   // removed: the next full redraw of the rabbit clears it
    bool fresh = s_bub_drawn != s_bub_gen;
    bool hit = *x1 > *x0 && *x0 < s_bx + w && *x1 > s_bx && *y0 < s_by + s_bh && *y1 > s_by;
    if (!fresh && !hit) return;
    for (int y = 0; y < s_bh; y++) {
        uint16_t *d = fb + (s_by + y) * stride + s_bx;
        const uint16_t *c = s_bub + y * w;
        const uint8_t *m = s_bub_m + y * w;
        for (int x = 0; x < w; x++) if (m[x]) d[x] = c[x];
    }
    s_bub_drawn = s_bub_gen;
    if (*x1 <= *x0) { *x0 = s_bx; *y0 = s_by; *x1 = s_bx + w; *y1 = s_by + s_bh; return; }
    if (s_bx < *x0) *x0 = s_bx;
    if (s_by < *y0) *y0 = s_by;
    if (s_bx + w > *x1) *x1 = s_bx + w;
    if (s_by + s_bh > *y1) *y1 = s_by + s_bh;
}

// ---------------------------------------------------------------- settings screens (the laptop)
#include "font_title.h"
#include "font_small.h"
#include "icons.h"
typedef struct { int h; const uint8_t *w; const uint16_t *off; const uint8_t *px; } font_t;
static const font_t F_TXT = {FONT_H, FONT_W, FONT_OFF, FONT_PX}, F_TTL = {FT_H, FT_W, FT_OFF, FT_PX}, F_SM = {FS_H, FS_W, FS_OFF, FS_PX};

static int glyph(char c) { return (unsigned char)c == 0x7f ? 95 : (c >= 32 && c < 127) ? c - 32 : -1; }

static int fw(const font_t *f, const char *s)
{
    int w = 0;
    for (; *s; s++) { int g = glyph(*s); if (g >= 0) w += f->w[g]; }
    return w;
}

// text centred on (cx, cy), anti-aliased over what is already in fb
static void ftext(uint16_t *fb, int stride, const font_t *f, int cx, int cy, const char *s, int r, int g, int b)
{
    int x = cx - fw(f, s) / 2, y0 = cy - f->h / 2;
    for (; *s; s++) {
        int c = glyph(*s);
        if (c < 0) continue;
        int gw = f->w[c], st = (gw + 1) / 2;
        const uint8_t *px = f->px + f->off[c];
        for (int yy = 0; yy < f->h; yy++) {
            int y = y0 + yy;
            if (y < 0 || y >= W) continue;
            for (int k = 0; k < gw; k++) {
                int a = (px[yy * st + k / 2] >> (k & 1 ? 0 : 4)) & 15, xx = x + k;
                if (a && xx >= 0 && xx < W) { uint16_t *p = &fb[y * stride + xx]; *p = mix(*p, r, g, b, a); }
            }
        }
        x += gw;
    }
}

static void disc(uint16_t *fb, int stride, int cx, int cy, int rad, uint16_t col)
{
    for (int y = -rad; y <= rad; y++)
        for (int x = -rad; x <= rad; x++)
            if (x * x + y * y <= rad * rad && cy + y >= 0 && cy + y < W && cx + x >= 0 && cx + x < W) fb[(cy + y) * stride + cx + x] = col;
}

#if defined(BOARD_06)
static void disc_any(uint16_t *fb, int stride, int cx, int cy, int rad, uint16_t col)   // anywhere on the panel
{
    for (int y = -rad; y <= rad; y++)
        for (int x = -rad; x <= rad; x++)
            if (x * x + y * y <= rad * rad && cy + y >= 0 && cy + y < SCREEN_H && cx + x >= 0 && cx + x < AW) fb[(cy + y) * stride + cx + x] = col;
}
#endif

static void icon(uint16_t *fb, int stride, int id, int cx, int cy)
{
    const uint8_t *m = ICON_PX[id];
    for (int y = 0; y < ICON_S; y++)
        for (int x = 0; x < ICON_S; x++) {
            int a = (m[(y * ICON_S + x) / 2] >> ((x & 1) ? 0 : 4)) & 15;
            if (a) { uint16_t *p = &fb[(cy - ICON_S / 2 + y) * stride + cx - ICON_S / 2 + x]; *p = mix(*p, 255, 255, 255, a); }
        }
}

#define FW_VERSION "4.2 beta"
#define BTN_R 34
typedef struct { int cx, cy, r, id; } btn_t;
static btn_t s_btn[6];
static int s_nbtn;
static const int GX[2] = {125, 235}, GY[2] = {128, 220};

static void screen_begin(uint16_t *fb, int stride)
{
    const uint16_t bg = RGB(34, 27, 24);
    for (int y = 0; y < W; y++) for (int x = 0; x < W; x++) fb[y * stride + x] = bg;
    ftext(fb, stride, &F_SM, W / 2, 297, "Lapinoo " FW_VERSION, 190, 170, 155);
    ftext(fb, stride, &F_SM, W / 2, 315, "More infos on www.lapinoo.app", 190, 170, 155);
    s_nbtn = 0;
}

static void title(uint16_t *fb, int stride, const char *t)
{
    const font_t *f = fw(&F_TTL, t) <= 270 ? &F_TTL : &F_TXT;
    ftext(fb, stride, f, W / 2, 66, t, 255, 236, 220);
}

// a round button: an icon or a short text inside, a caption under it
static void button(uint16_t *fb, int stride, int slot, int id, int ic, const char *inside, const char *caption, uint16_t col)
{
    int cx = GX[slot & 1], cy = GY[slot >> 1];
    disc(fb, stride, cx, cy, BTN_R, col);
    if (ic >= 0) icon(fb, stride, ic, cx, cy);
    if (inside) ftext(fb, stride, &F_TXT, cx, cy + 1, inside, 255, 255, 255);
    if (caption) ftext(fb, stride, &F_SM, cx, cy + BTN_R + 11, caption, 235, 220, 205);
    s_btn[s_nbtn++] = (btn_t){cx, cy, BTN_R + 10, id};
}

static int hit(int x, int y)
{
    for (int i = 0; i < s_nbtn; i++) {
        int dx = x - s_btn[i].cx, dy = y - s_btn[i].cy;
        if (dx * dx + dy * dy <= s_btn[i].r * s_btn[i].r) return s_btn[i].id;
    }
    return -1;
}

enum { SC_MAIN, SC_VOL, SC_BRI, SC_WIFI, SC_WLIST, SC_WDEL, SC_POWER, SC_BATT };
enum { B_VOL = 1, B_BRI, B_WIFI, B_POWER, B_BACK, B_MUTE, B_V50, B_V100, B_B25, B_B50, B_B100,
       B_NEW, B_LIST, B_DEL, B_OK, B_CANCEL, B_SLEEP, B_OFF, B_BATT, B_ANY };

static const uint16_t *cols(void)
{
    static uint16_t c[4];
    c[0] = RGB(200, 100, 64); c[1] = RGB(84, 72, 66); c[2] = RGB(70, 120, 170); c[3] = RGB(190, 60, 55);
    return c;
}

static void draw(uint16_t *fb, int stride, int sc, const ui_hooks_t *h, const char *ssid, int rssi, bool blink_on)
{
    const uint16_t *c = cols();
    const uint16_t accent = c[0], grey = c[1], blue = c[2], red = c[3];
    char t[64];
    screen_begin(fb, stride);
    switch (sc) {
    case SC_MAIN:
        title(fb, stride, "Settings");
        button(fb, stride, 0, B_VOL, IC_VOLUME, NULL, "Volume", accent);
        button(fb, stride, 1, B_BRI, IC_SUN, NULL, "Screen", accent);
        button(fb, stride, 2, B_WIFI, IC_WIFI, NULL, "Wifi", accent);
        button(fb, stride, 3, B_POWER, IC_POWER, NULL, "Power", accent);
        break;
    case SC_VOL: {
        int lv = ui_level();
        snprintf(t, sizeof(t), "Volume : %d%%", lv * 25);
        title(fb, stride, t);
        button(fb, stride, 0, B_MUTE, IC_MUTE, NULL, "Mute", lv == 0 ? accent : grey);
        button(fb, stride, 1, B_V50, -1, "50%", NULL, lv == 2 ? accent : grey);
        button(fb, stride, 2, B_V100, -1, "100%", NULL, lv == 4 ? accent : grey);
        button(fb, stride, 3, B_BACK, IC_BACK, NULL, "Back", blue);
        break;
    }
    case SC_BRI: {
        int b = h->bright_get();
        snprintf(t, sizeof(t), "Brightness : %d%%", b);
        title(fb, stride, t);
        button(fb, stride, 0, B_B25, -1, "25%", NULL, b == 25 ? accent : grey);
        button(fb, stride, 1, B_B50, -1, "50%", NULL, b == 50 ? accent : grey);
        button(fb, stride, 2, B_B100, -1, "100%", NULL, b == 100 ? accent : grey);
        button(fb, stride, 3, B_BACK, IC_BACK, NULL, "Back", blue);
        break;
    }
    case SC_WIFI:
        if (ssid[0]) {
            snprintf(t, sizeof(t), "Wifi : %s, %d dB", ssid, rssi);
            if (fw(&F_TXT, t) > 300) snprintf(t, sizeof(t), "%.20s..., %d dB", ssid, rssi);
        } else snprintf(t, sizeof(t), "Wifi : not connected");
        title(fb, stride, t);
        button(fb, stride, 0, B_NEW, IC_PLUS, NULL, "New", accent);
        button(fb, stride, 1, B_LIST, IC_LIST, NULL, "List", accent);
        button(fb, stride, 2, B_DEL, IC_TRASH, NULL, "Delete", ssid[0] ? red : grey);
        button(fb, stride, 3, B_BACK, IC_BACK, NULL, "Back", blue);
        break;
    case SC_WLIST: {
        title(fb, stride, "Known Wifi");
        char names[6][33];
        int sig[6];
        int n = net_known_list(names, sig, 6);
        if (!n) ftext(fb, stride, &F_TXT, W / 2, 150, "none yet", 200, 185, 170);
        for (int i = 0; i < n; i++) {
            int y = 108 + i * 27;
            char nm[40];
            snprintf(nm, sizeof(nm), "%.22s", names[i]);
            if (sig[i]) snprintf(t, sizeof(t), "%s   %d dB", nm, sig[i]); else snprintf(t, sizeof(t), "%s   (away)", nm);
            ftext(fb, stride, &F_TXT, W / 2, y, t, sig[i] ? 255 : 170, sig[i] ? 236 : 160, sig[i] ? 220 : 150);
        }
        disc(fb, stride, W / 2, 258, 22, blue);
        icon(fb, stride, IC_BACK, W / 2, 258);
        s_btn[s_nbtn++] = (btn_t){W / 2, 180, 200, B_ANY};   // a tap anywhere goes back
        break;
    }
    case SC_WDEL:
        title(fb, stride, "Delete");
        snprintf(t, sizeof(t), "%.24s ?", ssid);
        ftext(fb, stride, &F_TXT, W / 2, 100, t, 255, 236, 220);
        button(fb, stride, 2, B_OK, IC_CHECK, NULL, "OK", red);
        button(fb, stride, 3, B_CANCEL, IC_CROSS, NULL, "Cancel", grey);
        break;
    case SC_POWER:
        title(fb, stride, "Power");
        button(fb, stride, 0, B_SLEEP, IC_MOON, NULL, "Sleep", RGB(60, 70, 140));
        button(fb, stride, 1, B_OFF, IC_POWER, NULL, "Power Off", red);
        button(fb, stride, 2, B_BATT, IC_BATTERY, NULL, "Battery", RGB(70, 150, 80));
        button(fb, stride, 3, B_BACK, IC_BACK, NULL, "Back", blue);
        break;
    case SC_BATT: {
        int pct = h->batt_pct();
        snprintf(t, sizeof(t), "Battery : %d%%", pct);
        title(fb, stride, t);
        // green 100-50, orange 50-20, red 20-5, blinking red under 5
        int r = pct >= 50 ? 70 : pct >= 20 ? 235 : 215, g = pct >= 50 ? 185 : pct >= 20 ? 150 : 50, b = pct >= 50 ? 85 : pct >= 20 ? 40 : 45;
        const uint16_t frame = RGB(235, 225, 215), fill = RGB(r, g, b);
        int x0 = 85, y0 = 130, bw = 175, bh = 90, th = 6;
        for (int y = y0; y < y0 + bh; y++)
            for (int x = x0; x < x0 + bw; x++)
                if (in_round(x - x0, y - y0, bw, bh, 14) && !in_round(x - x0 - th, y - y0 - th, bw - 2 * th, bh - 2 * th, 9)) fb[y * stride + x] = frame;
        for (int y = y0 + 28; y < y0 + bh - 28; y++) for (int x = x0 + bw + 2; x < x0 + bw + 14; x++) fb[y * stride + x] = frame;
        int fwid = (bw - 2 * th - 8) * (pct < 3 ? 3 : pct) / 100;
        if (pct >= 5 || blink_on)
            for (int y = y0 + th + 4; y < y0 + bh - th - 4; y++) for (int x = x0 + th + 4; x < x0 + th + 4 + fwid; x++) fb[y * stride + x] = fill;
        if (h->batt_ma() > 20) ftext(fb, stride, &F_TXT, W / 2, 248, "Charging", 120, 210, 130);
        s_btn[s_nbtn++] = (btn_t){W / 2, 180, 200, B_ANY};
        break;
    }
    }
}

int ui_settings_at(uint16_t *fb, int stride, const ui_hooks_t *h, int start)
{
    int sc = start == UI_START_WIFI ? SC_WIFI : SC_MAIN;
    bool wifi_only = start == UI_START_WIFI;   // opened from the bar's Wi-Fi button: Back closes
    if (UO) {   // the 06: the 360 px screens in the middle of the 410 px square, on the same background
        const uint16_t bg = RGB(34, 27, 24);
        for (int y = 0; y < AW; y++) for (int x = 0; x < AW; x++) fb[y * stride + x] = bg;
        fb += UO * stride + UO;
    }
    char ssid[33] = "";
    int rssi = 0;
    bool blink = true;
    for (;;) {
        if (sc == SC_WIFI) net_wifi_status(ssid, sizeof(ssid), &rssi);
        if (sc == SC_WLIST) {   // the scan takes 2 s: say so first
            screen_begin(fb, stride); title(fb, stride, "Known Wifi");
            ftext(fb, stride, &F_TXT, W / 2, 150, "Scanning...", 200, 185, 170);
            h->push();
            esp_task_wdt_reset();
            net_scan_now();
        }
        draw(fb, stride, sc, h, ssid, rssi, blink);
        h->push();
        int64_t until = esp_timer_get_time() + (sc == SC_MAIN ? 5000000 : 15000000);
        int id = -1;
        ui_tap_t tp;
        while (id < 0) {
            esp_task_wdt_reset();
            if (ui_get_tap(&tp, 100)) { id = hit(tp.x - UO, tp.y - UO); if (id < 0 && sc != SC_MAIN) until = esp_timer_get_time() + 15000000; continue; }
            if (esp_timer_get_time() > until) return UI_DONE;
            if (sc == SC_BATT && h->batt_pct() < 5) {   // blink
                static int64_t t;
                if (esp_timer_get_time() - t > 500000) { t = esp_timer_get_time(); blink = !blink; draw(fb, stride, sc, h, ssid, rssi, blink); h->push(); }
            }
        }
        switch (id) {
        case B_VOL: sc = SC_VOL; break;
        case B_BRI: sc = SC_BRI; break;
        case B_WIFI: sc = SC_WIFI; break;
        case B_POWER: sc = SC_POWER; break;
        case B_BACK: return UI_DONE;
        case B_MUTE: ui_set_level(0, true); break;
        case B_V50: ui_set_level(2, true); break;
        case B_V100: ui_set_level(4, true); break;
        case B_B25: h->bright_set(25); break;
        case B_B50: h->bright_set(50); break;
        case B_B100: h->bright_set(100); break;
        case B_NEW: return UI_WIFI_NEW;
        case B_LIST: sc = SC_WLIST; break;
        case B_DEL: if (ssid[0]) sc = SC_WDEL; break;
        case B_OK: net_forget(ssid); return UI_DONE;
        case B_CANCEL: sc = SC_WIFI; break;
        case B_SLEEP: return UI_SLEEP;
        case B_OFF: return UI_POWEROFF;
        case B_BATT: sc = SC_BATT; break;
        case B_ANY: sc = sc == SC_BATT ? SC_POWER : SC_WIFI; break;
        }
        (void)wifi_only;
    }
}

int ui_settings(uint16_t *fb, int stride, const ui_hooks_t *h) { return ui_settings_at(fb, stride, h, UI_START_MAIN); }

#if defined(BOARD_06)
// ---------------------------------------------------------------- the 06's button bar (under the animation)
// pulled in and up: the screen's corners are rounded and cut the outer discs
static const int BAR_X[4] = {88, 166, 244, 322};
#define BAR_R 28
#define BAR_CY 452
static int s_vol_before_mute = 3;

void ui_toggle_mute(void)
{
    if (s_level > 0) { s_vol_before_mute = s_level; ui_set_level(0, true); }
    else ui_set_level(s_vol_before_mute > 0 ? s_vol_before_mute : 3, true);
}

void ui_bar_draw(uint16_t *fb, int stride, const ui_bar_t *b)
{
    const uint16_t *c = cols();
    const uint16_t accent = c[0], grey = c[1], blue = c[2], red = c[3], night = RGB(60, 70, 140);
    // black from the animation's last row: rows 410-415 are never sent by the animation, left alone they show noise
    for (int y = AW; y < SCREEN_H; y++) for (int x = 0; x < AW; x++) fb[y * stride + x] = 0;   // black: AMOLED off
    int cy = BAR_CY;
    struct { uint16_t col; int ic; } k[4] = {
        {s_level == 0 ? red : grey, s_level == 0 ? IC_MUTE : IC_VOLUME},
        {b->asleep ? night : grey, IC_MOON},
        {b->bright_max ? accent : grey, IC_SUN},
        {b->wifi_ok ? blue : red, IC_WIFI},
    };
    for (int i = 0; i < 4; i++) {
        disc_any(fb, stride, BAR_X[i], cy, BAR_R, k[i].col);
        icon(fb, stride, k[i].ic, BAR_X[i], cy);
    }
}

int ui_bar_hit(int x, int y)
{
    if (y < TOUCH_BAR_Y) return -1;
    int best = -1, bd = 1 << 30;   // the nearest disc: the outer ones also take the screen's edges
    for (int i = 0; i < 4; i++) { int d = abs(x - BAR_X[i]); if (d < bd) { bd = d; best = i; } }
    return best;
}
#endif
