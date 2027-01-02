// Touch (CST816-class controller at 0x15 on the shared I2C bus) and the volume screen.
// Tap the rabbit -> five pills: Mute / 25% / 50% / 75% / Max. Tapping one sets the volume and goes back.

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "net.h"
#include "codec_init.h"
#include "audio.h"
#include "ui.h"

static const char *TAG = "ui";

#define TP_ADDR 0x15
#define TP_RST 16
#define W 466

static i2c_master_dev_handle_t s_tp;
static QueueHandle_t s_taps;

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
    *x = W - (((pos[0] & 0x0f) << 8) | pos[1]);   // panel is mounted rotated 180 deg
    *y = W - (((pos[2] & 0x0f) << 8) | pos[3]);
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
bool ui_tap_pending(void) { return uxQueueMessagesWaiting(s_taps) > 0; }
void ui_fake_tap(int x, int y) { ui_tap_t t = {.x = x, .y = y}; xQueueSend(s_taps, &t, 0); }   // USB test

void ui_init(void)
{
    s_taps = xQueueCreate(4, sizeof(ui_tap_t));
    nvs_handle_t h;
    uint8_t v;
    if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) { if (nvs_get_u8(h, "vol", &v) == ESP_OK) s_level = v < UI_NLEVELS ? v : 3; nvs_close(h); }
    ui_set_level(s_level, false);

    i2c_master_bus_handle_t bus = get_i2c_bus_handle(0);   // opened by the codec init
    if (!bus) { ESP_LOGE(TAG, "no I2C bus: touch disabled"); return; }
    i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = TP_ADDR, .scl_speed_hz = 400000};
    if (i2c_master_bus_add_device(bus, &dc, &s_tp) != ESP_OK) { ESP_LOGE(TAG, "touch add failed"); return; }
    gpio_config_t io = {.pin_bit_mask = 1ULL << TP_RST, .mode = GPIO_MODE_OUTPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&io);
    gpio_set_level(TP_RST, 0); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(TP_RST, 1); vTaskDelay(pdMS_TO_TICKS(100));
    // the controller dozes after a few seconds without a touch and then misses light taps: keep it awake
    uint8_t no_sleep[2] = {0xFE, 0x01};
    if (i2c_master_transmit(s_tp, no_sleep, 2, 50) != ESP_OK) ESP_LOGW(TAG, "could not disable touch auto-sleep");
    xTaskCreatePinnedToCore(touch_task, "touch", 3072, NULL, 4, NULL, 0);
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

#define PILL_W 280
#define PILL_H 52
#define PILL_GAP 10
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
            text(fb, stride, W / 2, y0 + PILL_H / 2, net_lang_en() ? "Sleep" : "Dodo", 4, white);
            continue;
        }
        bool sel = i == s_level;
        pill(fb, stride, x0, y0, PILL_W, PILL_H, sel ? accent : grey);
        if (!sel) pill(fb, stride, x0 + 3, y0 + 3, PILL_W - 6, PILL_H - 6, 0);
        text(fb, stride, W / 2, y0 + PILL_H / 2, LABELS[i], 4, white);
    }
}

int ui_hit_volume(int x, int y)
{
    for (int i = 0; i < NPILLS; i++) {
        int y0 = pill_y(i) - PILL_GAP / 2;
        if (y >= y0 && y < y0 + PILL_H + PILL_GAP && x > (W - PILL_W) / 2 - 30 && x < (W + PILL_W) / 2 + 30) return i;
    }
    return -1;
}
