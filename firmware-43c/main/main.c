// Video bench for the Waveshare ESP32-S3-Touch-AMOLED-1.43C (CO5300 QSPI AMOLED, 466x466).
// Plays the TDV1 tile-delta pack (asset/encode_td.py) from the "avatar" flash
// partition at 25 fps and logs timings. Each loop plays twice: first pass pushes
// the whole 466x466 frame, second pass pushes only the bounding rectangle of
// the changed tiles.

#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_sh8601.h"
#include "esp_jpeg_dec.h"
#include "audio.h"
#include "net.h"
#include "ui.h"
#include "tools.h"
#include "esp_task_wdt.h"
#include "nvs_flash.h"
#include "nvs.h"
#include <time.h>
#include "esp_random.h"
#include "clockface.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static void batt_init(void)
{
    adc_oneshot_unit_init_cfg_t u = {.unit_id = ADC_UNIT_1};
    adc_oneshot_new_unit(&u, &s_adc);
    adc_oneshot_chan_cfg_t c = {.bitwidth = ADC_BITWIDTH_12, .atten = ADC_ATTEN_DB_12};
    adc_oneshot_config_channel(s_adc, ADC_CHANNEL_3, &c);   // GPIO4, battery / 2
    adc_cali_curve_fitting_config_t cc = {.unit_id = ADC_UNIT_1, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
    adc_cali_create_scheme_curve_fitting(&cc, &s_cali);
}
static int batt_mv(void)
{
    int raw = 0, mv = 0;
    if (adc_oneshot_read(s_adc, ADC_CHANNEL_3, &raw) != ESP_OK) return -1;
    adc_cali_raw_to_voltage(s_cali, raw, &mv);
    return mv * 2;
}

static const char *TAG = "bench";

#define LCD_W 466
#define LCD_H 466
#define FB_W 480                 // framebuffer stride (30 tiles)
#define T 16
#define TX 30
#define LCD_HOST SPI2_HOST
#define LCD_PCLK_HZ (40 * 1000 * 1000)
#define BOUNCE_N 3
#define BOUNCE_BYTES (LCD_W * 8 * 2)    // 8 rows: frees ~22 KB internal RAM for the Wi-Fi IRAM optimisations
#define FRAME_US 40000

// ---------------------------------------------------------------- TDV1
typedef struct __attribute__((packed)) {
    char magic[4];
    uint16_t w, h, tile, tiles_x, nloops, reserved;
} tdv_hdr_t;
typedef struct __attribute__((packed)) {
    char name[16];
    uint16_t nframes, flags;
    uint32_t offset, size, reserved;
} tdv_loop_t;
typedef struct __attribute__((packed)) {
    uint16_t ntiles, reserved;
    uint32_t jpeg_len;
} tdv_frame_t;

static const uint8_t *s_pack;
static const tdv_hdr_t *s_hdr;
static const tdv_loop_t *s_loops;

// ---------------------------------------------------------------- panel
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static uint16_t *s_fb;                     // FB_W x FB_W RGB565 (big endian), PSRAM
static uint16_t *s_bounce[BOUNCE_N];
static int s_bounce_next;
static SemaphoreHandle_t s_bounce_free;

static const sh8601_lcd_init_cmd_t lcd_init_cmds[] = {
    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 0},
    {0x51, (uint8_t[]){0xFF}, 1, 0},   // 100% brightness
    {0x36, (uint8_t[]){0xC0}, 1, 0},
    {0x63, (uint8_t[]){0xFF}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x06, 0x01, 0xD7}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xD1}, 4, 0},
    {0x11, (uint8_t[]){0x00}, 0, 100},
    {0x29, (uint8_t[]){0x00}, 0, 0},
};

static bool IRAM_ATTR on_trans_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *e, void *ctx)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_bounce_free, &woken);
    return woken == pdTRUE;
}

static void lcd_init(void)
{
    // Pins and init sequence from waveshareteam/ESP32-S3-Touch-AMOLED-1.43C examples/esp-idf (port_bsp).
    spi_bus_config_t bus = {
        .sclk_io_num = 14, .data0_io_num = 9, .data1_io_num = 10,
        .data2_io_num = 11, .data3_io_num = 12,
        .max_transfer_sz = BOUNCE_BYTES + 64,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO));
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = 15, .dc_gpio_num = -1, .spi_mode = 0,
        .pclk_hz = LCD_PCLK_HZ, .trans_queue_depth = BOUNCE_N,
        .on_color_trans_done = on_trans_done,
        .lcd_cmd_bits = 32, .lcd_param_bits = 8,
        .flags.quad_mode = true,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(LCD_HOST, &io_cfg, &s_io));
    sh8601_vendor_config_t vendor = {
        .init_cmds = lcd_init_cmds,
        .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
        .flags.use_qspi_interface = 1,
    };
    esp_lcd_panel_dev_config_t pcfg = {
        .reset_gpio_num = 13, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16, .vendor_config = &vendor,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_sh8601(s_io, &pcfg, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(s_panel, 0x08, 0));   // same x offset as the example

    s_bounce_free = xSemaphoreCreateCounting(BOUNCE_N, BOUNCE_N);
    for (int i = 0; i < BOUNCE_N; i++) {
        s_bounce[i] = heap_caps_aligned_alloc(64, BOUNCE_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        assert(s_bounce[i]);
    }
}

static void lcd_wait_idle(void)
{
    for (int i = 0; i < BOUNCE_N; i++) xSemaphoreTake(s_bounce_free, portMAX_DELAY);
    for (int i = 0; i < BOUNCE_N; i++) xSemaphoreGive(s_bounce_free);
}

static void lcd_brightness(uint8_t v)
{
    lcd_wait_idle();
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x51 << 8), &v, 1);
}

// Push framebuffer rect [x0,x1) x [y0,y1) (even-aligned) through internal DMA bounce buffers, wait until sent.
static void lcd_push(int x0, int y0, int x1, int y1)
{
    int w = x1 - x0;
    int rows_per = (BOUNCE_BYTES / (w * 2)) & ~1;      // even chunk height (CO5300 alignment)
    for (int y = y0; y < y1; y += rows_per) {
        int ye = y + rows_per < y1 ? y + rows_per : y1;
        xSemaphoreTake(s_bounce_free, portMAX_DELAY);
        uint16_t *b = s_bounce[s_bounce_next];
        s_bounce_next = (s_bounce_next + 1) % BOUNCE_N;
        for (int r = y; r < ye; r++) memcpy(b + (r - y) * w, s_fb + r * FB_W + x0, w * 2);
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(s_panel, x0, y, x1, ye, b));
    }
    lcd_wait_idle();
}

// ---------------------------------------------------------------- decoding
typedef struct {
    const tdv_frame_t *fr;
    const uint16_t *idx;
    uint16_t *strip;
    size_t cap;
    int64_t us;
    bool ok;
} slot_t;

static slot_t s_slot[2];
static jpeg_dec_handle_t s_jpeg;

static void decode(const tdv_frame_t *fr, slot_t *s)
{
    int64_t t0 = esp_timer_get_time();
    s->fr = fr;
    s->idx = (const uint16_t *)(fr + 1);
    s->ok = true;
    if (fr->ntiles) {
        size_t hdr = (sizeof(tdv_frame_t) + 2 * fr->ntiles + 3) & ~3u;
        jpeg_dec_io_t io = {.inbuf = (uint8_t *)fr + hdr, .inbuf_len = fr->jpeg_len};
        jpeg_dec_header_info_t info;
        if (jpeg_dec_parse_header(s_jpeg, &io, &info) != JPEG_ERR_OK ||
            (size_t)info.width * info.height * 2 > s->cap) {
            s->ok = false;
        } else {
            io.outbuf = (uint8_t *)s->strip;
            s->ok = jpeg_dec_process(s_jpeg, &io) == JPEG_ERR_OK;
        }
        if (!s->ok) ESP_LOGE(TAG, "decode failed (%d tiles)", fr->ntiles);
    }
    s->us = esp_timer_get_time() - t0;
}

static const tdv_frame_t *next_frame(const tdv_frame_t *fr)
{
    size_t hdr = (sizeof(tdv_frame_t) + 2 * fr->ntiles + 3) & ~3u;
    size_t len = hdr + ((fr->jpeg_len + 3) & ~3u);
    return (const tdv_frame_t *)((const uint8_t *)fr + len);
}

// copy tiles into the framebuffer, return bounding box in tiles
static void blit(const slot_t *s, int *bx0, int *by0, int *bx1, int *by1)
{
    int x0 = TX, y0 = TX, x1 = -1, y1 = -1;
    for (int k = 0; k < s->fr->ntiles; k++) {
        int id = s->idx[k], ty = id / TX, tx = id % TX;
        const uint16_t *src = s->strip + k * T * T;
        uint16_t *dst = s_fb + ty * T * FB_W + tx * T;
        for (int y = 0; y < T; y++) memcpy(dst + y * FB_W, src + y * T, T * 2);
        if (tx < x0) x0 = tx;
        if (tx > x1) x1 = tx;
        if (ty < y0) y0 = ty;
        if (ty > y1) y1 = ty;
    }
    *bx0 = x0; *by0 = y0; *bx1 = x1; *by1 = y1;
}

typedef struct { const tdv_frame_t *fr; int slot; } job_t;
static QueueHandle_t s_jobs, s_done;

static void decoder_task(void *arg)
{
    job_t j;
    for (;;) {
        xQueueReceive(s_jobs, &j, portMAX_DELAY);
        decode(j.fr, &s_slot[j.slot]);
        xQueueSend(s_done, &j.slot, portMAX_DELAY);
    }
}

// ---------------------------------------------------------------- stats
typedef struct { int64_t sum, max; } acc_t;
static inline void acc(acc_t *a, int64_t v) { a->sum += v; if (v > a->max) a->max = v; }

// ---------------------------------------------------------------- what to show
enum { CAT_IDLE, CAT_LISTEN, CAT_THINK, CAT_SPEAK };
static int s_loop_of[4][2], s_nloop_of[4], s_key = -1, s_endort = -1, s_dodo = -1, s_reveil = -1;

static int find_loop(const char *name)
{
    for (int i = 0; i < s_hdr->nloops; i++) if (!strncmp(s_loops[i].name, name, 16)) return i;
    return -1;
}

static int wanted_cat(void)
{
    if (audio_play_buffered_ms() > 60) return CAT_SPEAK;   // speech is still playing
    switch (g_link_state) {
    case LINK_LISTENING: return CAT_LISTEN;
    case LINK_THINKING:  return CAT_THINK;
    case LINK_SPEAKING:  return CAT_SPEAK;
    default:             return CAT_IDLE;
    }
}

static int s_cur_cat = -1;

// returns false when the loop was cut short because the conversation moved on
static bool play(const tdv_loop_t *L, bool rect_mode)
{
    acc_t a_dec = {0}, a_copy = {0}, a_push = {0}, a_total = {0};
    int late = 0, nfr = L->nframes, n = 0;
    const bool key = L->flags & 1;   // key loop: clear + full redraw; otherwise pure deltas
    int64_t key_dec = 0, key_copy = 0, key_push = 0;
    long tiles = 0, push_px = 0;
    const tdv_frame_t *fr = (const tdv_frame_t *)(s_pack + L->offset);
    job_t j = {fr, 0};
    xQueueSend(s_jobs, &j, portMAX_DELAY);
    int64_t start = esp_timer_get_time(), next = start;
    for (int f = 0; f < nfr; f++) {
        int sl;
        xQueueReceive(s_done, &sl, portMAX_DELAY);
        esp_task_wdt_reset();
        slot_t *s = &s_slot[sl];
        // cut to the new state unless we are about to land on the neutral pose anyway
        if (s_cur_cat >= 0 && f > 0 && ((nfr - f > 10 && wanted_cat() != s_cur_cat) || ui_tap_pending() || tools_sleep_ready())) { nfr = f; break; }
        int64_t now = esp_timer_get_time();
        if (now < next) {
            int64_t wait_ms = (next - now + 999) / 1000;
            vTaskDelay(pdMS_TO_TICKS(wait_ms));
        } else if (f > 0 && now - next > 1000) {
            late++;
        }
        int64_t t0 = esp_timer_get_time();
        next = (t0 > next ? t0 : next) + FRAME_US;
        if (f == 0 && (L->flags & 1)) memset(s_fb, 0, FB_W * FB_W * 2);  // key frame: clear to black
        int bx0, by0, bx1, by1;
        if (s->ok) blit(s, &bx0, &by0, &bx1, &by1); else bx1 = -1;
        int64_t t1 = esp_timer_get_time();
        if (f + 1 < nfr) { job_t nj = {next_frame(s->fr), sl ^ 1}; xQueueSend(s_jobs, &nj, portMAX_DELAY); }
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        if (!rect_mode || (f == 0 && key)) {
            x0 = 0; y0 = 0; x1 = LCD_W; y1 = LCD_H;
        } else if (bx1 >= 0) {
            x0 = bx0 * T; y0 = by0 * T;
            x1 = (bx1 + 1) * T; y1 = (by1 + 1) * T;
            if (x1 > LCD_W) x1 = LCD_W;
            if (y1 > LCD_H) y1 = LCD_H;
        }
        if (x1 > x0) lcd_push(x0, y0, x1, y1);
        int64_t t2 = esp_timer_get_time();
        int64_t dec = s->us, copy = t1 - t0, push = t2 - t1;
        if (f == 0 && key) { key_dec = dec; key_copy = copy; key_push = push; }
        else {
            n++;
            acc(&a_dec, dec); acc(&a_copy, copy); acc(&a_push, push);
            // total = critical path of this frame: decode (other core, overlapped) is counted separately
            acc(&a_total, copy + push + (dec > push ? dec - push : 0));
            tiles += s->fr->ntiles; push_px += (long)(x1 - x0) * (y1 - y0);
        }
    }
    int64_t el = esp_timer_get_time() - start;
    if (n == 0) n = 1;
    if (s_cur_cat != -1) {   // conversational mode: short log only
        if (late) ESP_LOGW(TAG, "%.16s: %d/%d late frames", L->name, late, n);
        return nfr == L->nframes;
    }
    ESP_LOGI(TAG, "%-10.16s %-5s | %.2f fps | decode avg %.1f max %.1f | copy avg %.1f max %.1f | push avg %.1f max %.1f | total avg %.1f max %.1f ms | late %d/%d | %ld tiles/fr, %ld px pushed/fr",
             L->name, rect_mode ? "rect" : "full", nfr * 1e6 / el,
             a_dec.sum / 1000.0 / n, a_dec.max / 1000.0, a_copy.sum / 1000.0 / n, a_copy.max / 1000.0,
             a_push.sum / 1000.0 / n, a_push.max / 1000.0, a_total.sum / 1000.0 / n, a_total.max / 1000.0,
             late, n, tiles / n, push_px / n);
    if (key) ESP_LOGI(TAG, "%-10.16s key frame: %d tiles, decode %.1f ms, copy %.1f ms, push %.1f ms | heap internal %u KB, PSRAM %u KB | battery %d mV",
             L->name, ((const tdv_frame_t *)(s_pack + L->offset))->ntiles, key_dec / 1000.0, key_copy / 1000.0, key_push / 1000.0,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), batt_mv());
    return true;
}

// ---------------------------------------------------------------- watch mode
// Yeeti still, with the time over her (components/clockface), redrawn once a minute to spare the battery: no
// animation, Wi-Fi off after the grace, the screen dimmer. In the daytime (8:00-22:00) she moves a little on
// the quarter hours (no card on this watch: no long stories); at night she sleeps at her desk and nothing
// plays. Left with the top button (and she listens), a tap, an alarm or a message from the other character.
// Once asked for, it is her resting state: a minute after a conversation she goes back to it.
static int s_watch_style = CLOCK_HANDS;    // NVS ui/wstyle (hands unless the digits were chosen)
static bool s_watch_home;                  // NVS ui/watch
static uint16_t *s_clock_src, *s_clock_bg;
static int s_clock_src_kind = -1, s_clock_bg_kind = -1;

static void watch_save(void)
{
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "watch", s_watch_home); nvs_set_u8(h, "wstyle", s_watch_style); nvs_commit(h); nvs_close(h);
    }
}

static void watch_load(void)
{
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v;
    if (nvs_get_u8(h, "watch", &v) == ESP_OK) s_watch_home = v;
    if (nvs_get_u8(h, "wstyle", &v) == ESP_OK && v < CLOCK_NSTYLES) s_watch_style = v;
    nvs_close(h);
}

static bool night_time(const struct tm *lt) { return lt->tm_year > 124 && (lt->tm_hour >= 22 || lt->tm_hour < 8); }

static void watch_picture(bool night, bool have_sleep)
{
    int kind = night && have_sleep ? 1 : 0;
    if (kind != s_clock_src_kind) {
        s_cur_cat = -2;
        if (kind) { play(&s_loops[s_key], false); play(&s_loops[s_endort], true); }   // night falls: she falls asleep
        else if (s_clock_src_kind == 1 && have_sleep) play(&s_loops[s_reveil], true);  // morning: she wakes up
        else play(&s_loops[s_key], false);
        for (int y = 0; y < LCD_H; y++) memcpy(s_clock_src + y * FB_W, s_fb + y * FB_W, LCD_W * 2);
        s_clock_src_kind = kind;
        s_clock_bg_kind = -1;
    }
    int bk = kind * CLOCK_NSTYLES + s_watch_style;
    if (bk != s_clock_bg_kind) {   // AMOLED: a darker picture draws less
        int dim = s_watch_style == CLOCK_HANDS ? 55 : 75;
        clock_make_bg(s_clock_bg, s_clock_src, FB_W, LCD_W, s_watch_style, kind ? dim * 80 / 100 : dim);
        s_clock_bg_kind = bk;
    }
}

// the middle of the screen: a long press there opens the watch face, a tap there switches its two faces
static bool at_middle(int x, int y)
{
    x -= LCD_W / 2; y -= LCD_H / 2;
    return x * x + y * y < 100 * 100;
}
#define LONG_PRESS_MS 1000

enum { FACE_NONE = 0, FACE_WATCH, FACE_TIMER };

// the watch face; returns what comes next: the stopwatch / timer screen, or Yeeti (FACE_NONE)
static int watch_face(bool have_sleep)
{
    if (g_watch_style >= 0) { s_watch_style = g_watch_style; g_watch_style = -1; }
    if (!s_clock_src) s_clock_src = heap_caps_aligned_alloc(64, FB_W * LCD_H * 2, MALLOC_CAP_SPIRAM);
    if (!s_clock_bg) s_clock_bg = heap_caps_aligned_alloc(64, FB_W * LCD_H * 2, MALLOC_CAP_SPIRAM);
    if (!s_clock_src || !s_clock_bg) { ESP_LOGE(TAG, "watch mode: no memory"); return FACE_NONE; }
    s_watch_home = true;
    watch_save();
    clock_set_theme(CLOCK_YEETI);
    ESP_LOGI(TAG, "watch mode (%s)", s_watch_style == CLOCK_HANDS ? "hands" : "digits");
    net_session_close();
    net_asleep();            // the relay knows; Wi-Fi off after the grace
    g_wake_req = false;
    g_watch = true;
    ui_tap_t tap;
    while (ui_get_tap(&tap, 0)) {}
    int last_min = -2;
    bool known_was = false;
    for (;;) {
        esp_task_wdt_reset();
        if (g_wake_req) break;                 // the top button, an alarm, the other character
        if (g_tv_req >= 0) break;              // the stopwatch / timer screen (asked by voice, or the timer's end)
        if (ui_get_tap(&tap, 250)) {
            if (!at_middle(tap.x, tap.y)) break;                  // a tap elsewhere: back to Yeeti
            s_watch_style = (s_watch_style + 1) % CLOCK_NSTYLES;  // in the middle: the other face
            ESP_LOGI(TAG, "watch face: %s", s_watch_style == CLOCK_HANDS ? "hands" : "digits");
            watch_save();
            last_min = -3;   // redraw now (not a first drawing)
        }
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        bool known = lt.tm_year > 124, night = night_time(&lt);
        if (g_watch_style >= 0) { s_watch_style = g_watch_style; g_watch_style = -1; watch_save(); last_min = -2; }
        int cur = known ? lt.tm_min : -1;
        if (cur == last_min && known == known_was) continue;
        bool first = last_min == -2, redraw = last_min == -3;
        last_min = cur; known_was = known;
        if (!first && !redraw && known && !night && lt.tm_min % 15 == 0) {   // the quarters: she moves a little
            lcd_brightness(0xFF);
            s_cur_cat = -2;
            play(&s_loops[s_key], false);
            s_cur_cat = CAT_IDLE;   // a tap cuts it
            int li = s_loop_of[CAT_IDLE][esp_random() % s_nloop_of[CAT_IDLE]];
            bool whole = play(&s_loops[li], true);
            if (!whole || ui_tap_pending() || g_wake_req) break;
        }
        if (s_clock_src_kind != (night && have_sleep ? 1 : 0)) lcd_brightness(0xFF);
        watch_picture(night, have_sleep);
        int m = known ? lt.tm_hour * 60 + lt.tm_min : 0;   // a few pixels of drift against burn-in
        struct tm t = lt;
        if (!known) { t.tm_hour = 0; t.tm_min = 0; }
        clock_draw(s_fb, FB_W, LCD_W, s_clock_bg, &t, s_watch_style, net_lang_en(), m % 5 - 2, (m / 5) % 5 - 2, known);
        lcd_push(0, 0, LCD_W, LCD_H);
        lcd_brightness(night ? 0x26 : 0x66);   // 15 % at night, 40 % by day
        if (first) ESP_LOGI(TAG, "watch face up (%s, %s)", known ? "clock set" : "clock not set yet", night ? "night" : "day");
    }
    g_watch = false;
    while (ui_get_tap(&tap, 0)) {}
    heap_caps_free(s_clock_src); heap_caps_free(s_clock_bg);   // the face's two pictures: memory back for the rest
    s_clock_src = s_clock_bg = NULL;
    s_clock_src_kind = s_clock_bg_kind = -1;
    if (g_tv_req >= 0 && !net_session_active()) { ESP_LOGI(TAG, "watch mode left for the stopwatch / timer"); return FACE_TIMER; }
    ESP_LOGI(TAG, "watch mode left");
    return FACE_NONE;
}

// ---------------------------------------------------------------- stopwatch and timer screen
// Yeeti still (darker), the time big in the middle, Start / Pause / Stop / Reset on the diagonals (clockface.c,
// the counting in chrono.c: it runs on without Wi-Fi). A tap in the middle goes to the watch face, the top button
// back to Yeeti (and she listens). Redrawn each second (the stopwatch: each tenth), the digits' band only; the timer's end brings it back.
static void tv_draw(int kind, int pressed, bool full)
{
    timer_view_t v = {.kind = kind, .state = chrono_state(kind), .ms = chrono_ms(kind), .en = net_lang_en(),
                      .pressed = pressed, .blink = (esp_timer_get_time() / 500000) & 1};
    timer_draw(s_fb, FB_W, LCD_W, s_clock_bg, &v);
    int y0 = 0, y1 = LCD_H;
    if (!full) timer_band(LCD_W, &y0, &y1);
    lcd_push(0, y0, LCD_W, y1);
}

static int timer_screen(int kind, bool have_sleep)
{
    (void)have_sleep;
    if (!s_clock_src) s_clock_src = heap_caps_aligned_alloc(64, FB_W * LCD_H * 2, MALLOC_CAP_SPIRAM);
    if (!s_clock_bg) s_clock_bg = heap_caps_aligned_alloc(64, FB_W * LCD_H * 2, MALLOC_CAP_SPIRAM);
    if (!s_clock_src || !s_clock_bg) { ESP_LOGE(TAG, "stopwatch: no memory"); return FACE_NONE; }
    ESP_LOGI(TAG, "%s screen", kind == TV_TIMER ? "timer" : "stopwatch");
    net_session_close();
    net_asleep();
    g_wake_req = false;
    g_tv_kind = kind;
    g_tv_on = true;
    g_watch = true;          // for the top button, the relay and the Wi-Fi, it is a watch face
    s_cur_cat = -2;
    play(&s_loops[s_key], false);   // her desk pose, still
    for (int y = 0; y < LCD_H; y++) memcpy(s_clock_src + y * FB_W, s_fb + y * FB_W, LCD_W * 2);
    timer_make_bg(s_clock_bg, s_clock_src, FB_W, LCD_W, 55);
    s_clock_src_kind = s_clock_bg_kind = -1;
    ui_tap_t tap;
    while (ui_get_tap(&tap, 0)) {}
    int next = FACE_NONE, last_state = -1, pressed = TB_NONE, last_pressed = TB_NONE;
    int64_t last_sec = -1, pressed_until = 0, idle_since = esp_timer_get_time();
    bool last_blink = false, lit = false;
    for (;;) {
        esp_task_wdt_reset();
        if (g_wake_req) break;   // the top button: back to Yeeti, and she listens
        if (g_tv_req >= 0) {
            int k = g_tv_req;
            g_tv_req = -1;
            if (k != kind) { kind = k; g_tv_kind = k; ESP_LOGI(TAG, "%s screen", kind == TV_TIMER ? "timer" : "stopwatch"); }
            last_state = -1;
        }
        int64_t now = esp_timer_get_time();
        if (ui_get_tap(&tap, 20)) {
            now = esp_timer_get_time();
            idle_since = now;
            if (g_ringing) g_ring_ack = true;   // any touch stops the bell
            int b = timer_hit(LCD_W, tap.x, tap.y);
            if (b == TB_MIDDLE) { next = FACE_WATCH; break; }
            if (b >= 0 && b < TB_N) {
                chrono_press(kind, b);
                ESP_LOGI(TAG, "%s: button %d", kind == TV_TIMER ? "timer" : "stopwatch", b);
                pressed = b;
                pressed_until = now + 180000;
            }
        }
        if (pressed != TB_NONE && now > pressed_until) pressed = TB_NONE;
        int st = chrono_state(kind);
        int64_t ms = chrono_ms(kind), sec = kind == TV_TIMER ? (ms + 999) / 1000 : ms / 100;   // the stopwatch shows tenths
        bool blink = st == TV_DONE && g_ringing && ((now / 500000) & 1);
        if (st == TV_RUN || g_ringing) idle_since = now;
        bool full = st != last_state || pressed != last_pressed;
        if (full || sec != last_sec || blink != last_blink) {
            tv_draw(kind, pressed, full);
            last_state = st; last_pressed = pressed; last_sec = sec; last_blink = blink;
            if (!lit) { lcd_brightness(0x99); lit = true; }   // 60 %: a bit brighter than the watch face, it is read
        }
        if (now - idle_since > 180000000LL) { ESP_LOGI(TAG, "stopwatch / timer idle: watch face"); next = FACE_WATCH; break; }
    }
    g_tv_on = false;
    g_watch = false;
    heap_caps_free(s_clock_src); heap_caps_free(s_clock_bg);
    s_clock_src = s_clock_bg = NULL;
    s_clock_src_kind = s_clock_bg_kind = -1;
    while (ui_get_tap(&tap, 0)) {}
    if (next == FACE_NONE) ESP_LOGI(TAG, "stopwatch / timer left (%s)", net_session_active() ? "button: talking" : "tap");
    return next;
}

// back to Yeeti from the watch face or the stopwatch / timer screen
static void faces_leave(void)
{
    lcd_brightness(0xFF);
    s_cur_cat = -2;
    play(&s_loops[s_key], false);   // back to Yeeti
    g_wake_req = false;
    net_awake();                    // Wi-Fi back (a conversation opens with it when the button was pressed)
}

// the watch face and the stopwatch / timer screen, one after the other (no recursion), then back to Yeeti
static void faces(int face, int kind, bool have_sleep)
{
    while (face != FACE_NONE) {
        if (face == FACE_WATCH) face = watch_face(have_sleep);
        else {
            if (g_tv_req >= 0) { kind = g_tv_req; g_tv_req = -1; }
            face = timer_screen(kind, have_sleep);
        }
    }
    faces_leave();
}

static void watch_mode(bool have_sleep) { faces(FACE_WATCH, 0, have_sleep); }

void app_main(void)
{
    // window to reflash over USB if anything below wedges the chip
    batt_init();
    for (int i = 3; i > 0; i--) { ESP_LOGI(TAG, "start in %d s, battery %d mV", i, batt_mv()); vTaskDelay(pdMS_TO_TICKS(1000)); }
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "avatar");
    if (!part) { ESP_LOGE(TAG, "no 'avatar' partition"); return; }
    esp_partition_mmap_handle_t mh;
    const void *map;
    esp_err_t err = esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &map, &mh);
    if (err != ESP_OK) { ESP_LOGE(TAG, "mmap of %" PRIu32 " KB failed: %s", part->size / 1024, esp_err_to_name(err)); return; }
    s_pack = map;
    s_hdr = map;
    if (memcmp(s_hdr->magic, "TDV1", 4) || s_hdr->w != LCD_W || s_hdr->tile != T || s_hdr->tiles_x != TX) {
        ESP_LOGE(TAG, "bad TDV1 header - flash the .tdv at 0x2D0000");
        return;
    }
    s_loops = (const tdv_loop_t *)(s_hdr + 1);
    ESP_LOGI(TAG, "TDV1: %d loops, partition mapped (%" PRIu32 " KB)", s_hdr->nloops, part->size / 1024);
    int max_tiles = 0;
    for (int i = 0; i < s_hdr->nloops; i++) {
        const tdv_loop_t *L = &s_loops[i];
        ESP_LOGI(TAG, "  %-10.16s %d frames, %" PRIu32 " KB", L->name, L->nframes, L->size / 1024);
        const tdv_frame_t *fr = (const tdv_frame_t *)(s_pack + L->offset);
        for (int f = 0; f < L->nframes; f++) { if (fr->ntiles > max_tiles) max_tiles = fr->ntiles; fr = next_frame(fr); }
    }
    ESP_LOGI(TAG, "largest frame: %d tiles", max_tiles);

    ESP_LOGI(TAG, "lcd init");
    lcd_init();
    ESP_LOGI(TAG, "lcd ok");
    s_fb = heap_caps_aligned_alloc(64, FB_W * FB_W * 2, MALLOC_CAP_SPIRAM);
    assert(s_fb);
    memset(s_fb, 0, FB_W * FB_W * 2);
    for (int i = 0; i < 2; i++) {
        s_slot[i].cap = (size_t)max_tiles * T * T * 2;
        s_slot[i].strip = heap_caps_aligned_alloc(16, s_slot[i].cap, MALLOC_CAP_SPIRAM);
        assert(s_slot[i].strip);
    }
    jpeg_dec_config_t jc = DEFAULT_JPEG_DEC_CONFIG();
    jc.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;   // panel wants big-endian RGB565 (example uses swap_bytes)
    if (jpeg_dec_open(&jc, &s_jpeg) != JPEG_ERR_OK) { ESP_LOGE(TAG, "jpeg_dec_open failed"); return; }

    esp_err_t nv = nvs_flash_init();
    if (nv == ESP_ERR_NVS_NO_FREE_PAGES || nv == ESP_ERR_NVS_NEW_VERSION_FOUND) { nvs_flash_erase(); nvs_flash_init(); }
    audio_start();
    ui_init();
    vTaskPrioritySet(NULL, 8);   // display loop above audio housekeeping on core 0
    s_jobs = xQueueCreate(2, sizeof(job_t));
    s_done = xQueueCreate(2, sizeof(int));
    xTaskCreatePinnedToCore(decoder_task, "dec", 8192, NULL, 5, NULL, 1);

    s_key = find_loop("neutre");
    s_endort = find_loop("endort"); s_dodo = find_loop("dodo"); s_reveil = find_loop("reveil");
    bool have_sleep = s_endort >= 0 && s_dodo >= 0 && s_reveil >= 0;
    ESP_LOGI(TAG, "sleep loops %s", have_sleep ? "present" : "missing (dimmed neutral pose instead)");
    const char *names[4][2] = {{"attente", NULL}, {"ecoute", NULL}, {"reflexion", NULL}, {"parole1", "parole2"}};
    for (int c = 0; c < 4; c++)
        for (int k = 0; k < 2; k++)
            if (names[c][k] && (s_loop_of[c][s_nloop_of[c]] = find_loop(names[c][k])) >= 0) s_nloop_of[c]++;
    if (s_key < 0 || !s_nloop_of[CAT_IDLE]) { ESP_LOGE(TAG, "pack lacks neutre/attente loops"); return; }
    for (int c = 0; c < 4; c++) if (!s_nloop_of[c]) { s_loop_of[c][0] = s_loop_of[CAT_IDLE][0]; s_nloop_of[c] = 1; }

    play(&s_loops[s_key], false);   // neutral pose, full screen
    watch_load();
    net_start();
    esp_task_wdt_add(NULL);   // display loop must never block > 5 s: panic with a backtrace instead of freezing
    int64_t last_log = 0;
    for (unsigned turn = 0;; turn++) {
        ui_tap_t tap;
        {   // watch mode: asked by voice (once her sentence has been spoken), or her resting state again a minute
            // after a conversation or a touch
            static int64_t quiet, touched;
            int64_t now = esp_timer_get_time();
            if (g_watch_home >= 0) { s_watch_home = g_watch_home; g_watch_home = -1; watch_save(); }
            if (audio_play_buffered_ms() > 0 || g_ringing || net_session_active()) quiet = now;
            if (ui_tap_pending()) touched = now;
            int64_t in = audio_last_in_us();
            bool go = g_watch_req && audio_play_buffered_ms() == 0 &&
                      (in > g_watch_req_t ? now - in > 1200000 : now - g_watch_req_t > 8000000);
            if (!go && s_watch_home && !g_watch_req && !g_sleep && !g_sleep_req && !g_ringing && !net_session_active() &&
                now - net_last_activity() > 60000000 && now - quiet > 60000000 && now - touched > 60000000)
                go = true;
            if (go) {
                g_watch_req = false;
                watch_mode(have_sleep);
                continue;
            }
            // the stopwatch / timer screen: asked by voice (once her sentence has been spoken), or at once when the
            // timer ends (it rings)
            static int64_t tv_asked;
            if (g_tv_req < 0) tv_asked = 0;
            else if (!tv_asked) tv_asked = now;
            if (g_tv_req >= 0 && !g_sleep && !g_sleep_req &&
                (g_ringing || (audio_play_buffered_ms() == 0 && (in > tv_asked ? now - in > 1200000 : now - tv_asked > 6000000)))) {
                int k = g_tv_req;
                g_tv_req = -1;
                tv_asked = 0;
                faces(FACE_TIMER, k, have_sleep);
                continue;
            }
        }
        if (tools_sleep_ready()) {   // asked by voice: sleep once the goodbye has played
            g_sleep_req = false;
            g_sleep = true;
            tap.x = tap.y = -1;
        } else if (!ui_get_tap(&tap, 0)) tap.x = -2;
        else if (g_ringing) { g_ring_ack = true; continue; }   // a tap stops a ringing alarm, no menu
        else if (!g_sleep && tap.ms >= LONG_PRESS_MS && at_middle(tap.x, tap.y)) {   // a long press in the middle: the watch face
            ESP_LOGI(TAG, "long press: watch mode");
            watch_mode(have_sleep);
            continue;
        }
        if (tap.x != -2) {
            // volume screen: tap a level (or wait 6 s) to go back to the rabbit
            if (!g_sleep) {
            ui_draw_volume(s_fb, FB_W);
            lcd_push(0, 0, LCD_W, LCD_H);
            }
            int64_t t_end = g_sleep ? 0 : esp_timer_get_time() + 6000000;
            while (esp_timer_get_time() < t_end) {
                esp_task_wdt_reset();
                if (!ui_get_tap(&tap, 100)) continue;
                int lvl = ui_hit_volume(tap.x, tap.y);
                if (lvl == UI_ACT_SLEEP) { g_sleep = true; break; }
                if (lvl >= 0) { ui_set_level(lvl, true); vTaskDelay(pdMS_TO_TICKS(150)); break; }
            }
            s_cur_cat = -2;
            play(&s_loops[s_key], false);   // redraw the rabbit
            if (g_sleep) {
                // asleep: close any conversation, dim the neutral pose, wait for a tap or the top button
                net_session_close();
                net_asleep();
                if (s_watch_home) { s_watch_home = false; watch_save(); }   // put to sleep: the watch face is no longer home
                ESP_LOGI(TAG, "sleep");
                while (ui_get_tap(&tap, 200)) {}   // drop the tap that chose Dodo
                if (have_sleep) {
                    // neutral -> asleep, breathe until woken (whole loops only: the poses must match), asleep -> neutral
                    s_cur_cat = -2;   // no cutting
                    play(&s_loops[s_endort], true);
                    while (!g_wake_req && !ui_tap_pending()) play(&s_loops[s_dodo], true);
                    while (ui_get_tap(&tap, 0)) { if (g_ringing) g_ring_ack = true; }
                    play(&s_loops[s_reveil], true);
                } else {
                    lcd_brightness(0x18);
                    for (;;) {
                        esp_task_wdt_reset();
                        if (g_wake_req) break;
                        if (ui_get_tap(&tap, 200)) { if (g_ringing) g_ring_ack = true; break; }
                    }
                    lcd_brightness(0xFF);
                }
                g_sleep = false; g_wake_req = false;
                net_awake();
                ESP_LOGI(TAG, "wake");
            }
            continue;
        }
        int c = wanted_cat();
        s_cur_cat = c;
        int li = s_loop_of[c][turn % s_nloop_of[c]];
        if (!play(&s_loops[li], true)) {
            // cut mid-loop: the screen is not on the neutral pose, redraw it before the next delta loop
            s_cur_cat = -2;   // keep the short log, no cutting during the key frame
            play(&s_loops[s_key], false);
        }
        if (esp_timer_get_time() - last_log > 30000000) {
            last_log = esp_timer_get_time();
            ESP_LOGI(TAG, "link %d | heap internal %u KB (min %u KB), PSRAM %u KB | battery %d mV", g_link_state,
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), batt_mv());
        }
    }
}
