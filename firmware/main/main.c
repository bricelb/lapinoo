// Lapinoo on the Waveshare ESP32-S3-Touch-LCD-1.85B (ST77916 QSPI LCD, 360x360, LEDC backlight), or, built with
// -DLAPINOO_BOARD=06, on the ESP32-S3-Touch-AMOLED-2.06 (CO5300 QSPI AMOLED 410x502, AXP2101 power chip): see board.h.
// Plays the TDV1 tile-delta pack (asset/encode_td.py) from the "avatar" flash
// partition at 25 fps and logs timings. Each loop plays twice: first pass pushes
// the whole 466x466 frame, second pass pushes only the bounding rectangle of
// the changed tiles.

#include <string.h>
#include "esp_random.h"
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
#include "board.h"
#if defined(BOARD_06)
#include "esp_lcd_sh8601.h"
#else
#include "esp_lcd_st77916.h"
#include "st77916_init.h"
#endif
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "codec_init.h"
#include "sdcard.h"
#include "esp_jpeg_dec.h"
#include "audio.h"
#include "net.h"
#include "ui.h"
#include "tools.h"
#include <time.h>
#include <sys/time.h>
#include <sys/stat.h>
#include "esp_sleep.h"
#include "esp_task_wdt.h"
#include "freertos/idf_additions.h"
#include "nvs_flash.h"
#include "motion.h"
#include "story.h"
#include "msg.h"
#include "clockface.h"

#if defined(BOARD_06)
// Battery: AXP2101 power chip at 0x34 on the shared I2C bus (opened by the codec init). It gives the battery
// voltage (ADC), whether USB power is present and whether it charges; no current. The charge in % comes from
// the AXP2101's own fuel gauge (register 0xA4), which follows charging and discharging; the voltage curve below
// is only its fallback. (The voltage alone jumps by ~45 points when the charger is plugged in: 13 -> 59 %.)
static i2c_master_dev_handle_t s_pmu;
static int pmu_rd(uint8_t reg)
{
    uint8_t v;
    if (!s_pmu || i2c_master_transmit_receive(s_pmu, &reg, 1, &v, 1, 50) != ESP_OK) return -1;
    return v;
}
static void pmu_wr(uint8_t reg, uint8_t v)
{
    uint8_t b[2] = {reg, v};
    if (s_pmu) i2c_master_transmit(s_pmu, b, 2, 50);
}
static void batt_init(void)
{
    i2c_master_bus_handle_t bus = get_i2c_bus_handle(0);
    if (!bus) return;
    i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x34, .scl_speed_hz = 400000};
    if (i2c_master_bus_add_device(bus, &dc, &s_pmu) != ESP_OK) { s_pmu = NULL; return; }
    int id = pmu_rd(0x03);   // chip id: 0x4A for the AXP2101
    if (id < 0) { ESP_LOGE("batt", "AXP2101 not answering"); s_pmu = NULL; return; }
    int adc = pmu_rd(0x30);
    if (adc >= 0) pmu_wr(0x30, adc | 0x01);   // battery voltage measurement on
    int gc = pmu_rd(0x18);
    if (gc >= 0) pmu_wr(0x18, gc | 0x08);     // its fuel gauge on (the charge in % comes from it, see batt_pct)
    ESP_LOGI("batt", "AXP2101 id 0x%02x", id);
}
int batt_mv(void)
{
    int h = pmu_rd(0x34), l = pmu_rd(0x35);
    return h < 0 || l < 0 ? -1 : ((h & 0x1F) << 8) | l;
}
static bool pmu_vbus(void) { int v = pmu_rd(0x00); return v >= 0 && (v & 0x20); }
static int pmu_chg(void) { int v = pmu_rd(0x01); return v < 0 ? -1 : (v >> 5) & 3; }   // 1 charging, 2 discharging, 0 standby
// no current sensor: an estimate for the voltage correction and the "Charging" label
int batt_ma(void) { int c = pmu_chg(); return c == 1 ? 300 : pmu_vbus() ? 0 : -250; }
#else
// Battery: BQ27220 fuel gauge at 0x55 on the shared I2C bus (opened by the codec init).
static i2c_master_dev_handle_t s_gauge;
static void batt_init(void)
{
    i2c_master_bus_handle_t bus = get_i2c_bus_handle(0);
    if (!bus) return;
    i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x55, .scl_speed_hz = 400000};
    if (i2c_master_bus_add_device(bus, &dc, &s_gauge) != ESP_OK) s_gauge = NULL;
}
static int gauge_u16(uint8_t reg)
{
    uint8_t v[2];
    if (!s_gauge || i2c_master_transmit_receive(s_gauge, &reg, 1, v, 2, 50) != ESP_OK) return -1;
    return v[0] | v[1] << 8;
}
int batt_mv(void) { return gauge_u16(0x08); }        // Voltage()
int batt_ma(void);
#endif
// Charge in %, from the voltage. The gauge's own StateOfCharge() is not usable on this board: it read 30 %
// at 4.13-4.16 V after hours on USB (full), and 24 % at 3.92 V on battery; it was never set up for this
// cell. The open-circuit voltage is estimated by taking out the drop across the cell's resistance
// (current x ~0.2 ohm: the screen and Wi-Fi draw ~300 mA, charging pushes ~330 mA), then a Li-ion curve.
static const int16_t OCV_MV[] = {3300, 3400, 3500, 3600, 3650, 3700, 3750, 3800, 3900, 4000, 4100, 4180};
static const int8_t OCV_PCT[] = {0, 2, 6, 13, 22, 35, 45, 55, 68, 80, 91, 100};
#if defined(BOARD_06)
static int batt_pct_v(void);
int batt_pct(void)
{
    int g = pmu_rd(0xA4);
    return g >= 0 && g <= 100 ? g : batt_pct_v();
}
static int batt_pct_v(void)
#else
int batt_pct(void)
#endif
{
    static int64_t t;
    static int pct = -1;
    static float ocv_f;
    int64_t now = esp_timer_get_time();
    if (pct >= 0 && now - t < 2000000) return pct;
    int mv = batt_mv(), ma = batt_ma();
    if (mv <= 0) return pct;
    t = now;
    float ocv = mv - ma * 0.2f;                       // ma > 0 charging, < 0 discharging
    if (ma >= 0 && ma < 25 && mv >= 4120) ocv = 4180; // on USB, charge finished: full
    ocv_f = pct < 0 ? ocv : ocv_f + (ocv - ocv_f) * 0.25f;   // smooth the steps of the load
    int n = sizeof(OCV_MV) / sizeof(OCV_MV[0]), p = 100;
    if (ocv_f <= OCV_MV[0]) p = 0;
    else for (int i = 1; i < n; i++)
        if (ocv_f < OCV_MV[i]) { p = OCV_PCT[i - 1] + (int)((ocv_f - OCV_MV[i - 1]) * (OCV_PCT[i] - OCV_PCT[i - 1]) / (OCV_MV[i] - OCV_MV[i - 1])); break; }
    pct = p;
    return pct;
}
#if defined(BOARD_06)
void batt_dump(void)   // USB console "batt"
{
    ESP_LOGI("batt", "voltage %d mV, status1 0x%02x status2 0x%02x, AXP gauge %d %% (shown) | from the voltage %d %%",
             batt_mv(), pmu_rd(0x00), pmu_rd(0x01), pmu_rd(0xA4), batt_pct_v());
}
static bool on_usb(void)
{
    static int64_t t;
    static bool usb;
    int64_t now = esp_timer_get_time();
    if (t && now - t < 2000000) return usb;
    t = now;
    bool u = g_power_force >= 0 ? !g_power_force : pmu_vbus();   // (USB console "power": a battery test while plugged in)
    if (u != usb || now < 3000000) ESP_LOGI("bench", "power: %s", u ? "USB-C (no auto-sleep)" : "battery (sleep after 3 min)");
    usb = u;
    return usb;
}
#else
void batt_dump(void)   // USB console "batt": the gauge's raw registers next to our estimate
{
    ESP_LOGI("batt", "voltage %d mV, current %d mA, status 0x%04x, gauge SOC %d %%, remaining %d mAh, full %d mAh, "
             "design %d mAh, temp %.1f C, cycles %d | estimate %d %%",
             batt_mv(), batt_ma(), gauge_u16(0x0A), gauge_u16(0x2C), gauge_u16(0x10), gauge_u16(0x12),
             gauge_u16(0x3C), gauge_u16(0x06) / 10.0 - 273.15, gauge_u16(0x2A), batt_pct());
}
int batt_ma(void) { int v = gauge_u16(0x0C); return v < 0 ? 0 : (int16_t)v; }   // Current(), < 0 = discharging
// On USB-C power (charging, or full and drawing nothing from the battery): BatteryStatus() DSG bit clear.
// Checked every 2 s at most.
static bool on_usb(void)
{
    static int64_t t;
    static bool usb;
    int64_t now = esp_timer_get_time();
    if (t && now - t < 2000000) return usb;
    t = now;
    int st = gauge_u16(0x0A);
    bool u = st >= 0 ? !(st & 1) : batt_ma() >= 0;
    if (u != usb || now < 3000000) ESP_LOGI("bench", "power: %s", u ? "USB-C (no auto-sleep)" : "battery (sleep after 3 min)");
    usb = u;
    return usb;
}
#endif

static const char *TAG = "bench";

#define LCD_W ANIM_W             // the animation square
#define LCD_H ANIM_W
#define T 16
#define TX ((ANIM_W + T - 1) / T)   // tiles per row: 23 (85B), 26 (06)
#define FB_W (TX * T)            // framebuffer stride: 368 (85B), 416 (06)
#if defined(BOARD_06)
#define FB_H SCREEN_H            // the framebuffer holds the whole panel: animation, then the button bar
#else
#define FB_H FB_W
#endif
#define FB_ANIM (FB_W * FB_W)    // pixels of the animation part (cleared before a key frame)
#define LCD_HOST SPI2_HOST
#if defined(BOARD_06)
#define LCD_PCLK_HZ (40 * 1000 * 1000)   // CO5300: 40 MHz like the 1.43C and the Waveshare board pack
#else
#define LCD_PCLK_HZ (80 * 1000 * 1000)
#endif
#define BOUNCE_N 3
#define BOUNCE_BYTES (LCD_W * 8 * 2)    // 8 rows x 3 = 17 KB internal RAM: TLS to the relay fails below ~30 KB free
#define PIN_BL 5
#define FRAME_US 40000
#define AUTO_SLEEP_US (180 * 1000000LL)   // 3 min without a touch, a press, a movement or a conversation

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

// current pack: the flash one (memory-mapped), or the game scene read frame by frame from the SD card
static const uint8_t *s_pack;      // NULL when the current pack is a file
static const tdv_hdr_t *s_hdr;
static const tdv_loop_t *s_loops;
static FILE *s_pack_f;
#define IN_CAP (128 * 1024)        // largest frame read from the card
static uint8_t *s_in[2];           // per decode slot: the frame read from the card
typedef struct { const uint8_t *map; const tdv_hdr_t *hdr; const tdv_loop_t *loops; FILE *f; } pack_t;
static pack_t s_flash_pack, s_game_pack, s_set_pack, s_extra_pack, s_zoe_pack, s_story_pack;
static void use_pack(const pack_t *p) { s_pack = p->map; s_hdr = p->hdr; s_loops = p->loops; s_pack_f = p->f; }

// ---------------------------------------------------------------- panel
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static uint16_t *s_fb;                     // FB_W x FB_W RGB565 (big endian), PSRAM
static uint16_t *s_bounce[BOUNCE_N];
static int s_bounce_next;
static SemaphoreHandle_t s_bounce_free;
static SemaphoreHandle_t s_lcd_lock;       // one panel transfer at a time (see lcd_push)

static bool IRAM_ATTR on_trans_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *e, void *ctx)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_bounce_free, &woken);
    return woken == pdTRUE;
}

static uint8_t s_bright = 0xFF;   // user brightness (agent tool), kept in NVS
// battery mode (06 unplugged, see power_check): in use the screen has his brightness; at rest it is off, and a
// flick of the wrist shows the watch face at GLANCE_BRIGHT for a few seconds
#define GLANCE_BRIGHT (255 * 25 / 100)
#define GLANCE_S_DEFAULT 5          // how long a glance shows the time (USB console "reglage glance S")
#define USB_DIM_S 180
#define BATT_REST_S 60              // on battery: screen off a minute after the last use (like the Wi-Fi)               // on USB: half brightness after 3 min without use
static bool s_on_batt, s_usb_dim;
static int s_glance_s = GLANCE_S_DEFAULT;
static int64_t s_film_use_t;        // the last film (a message arriving counts as use: full brightness again)
static uint8_t bright_now(void) { return s_usb_dim ? s_bright / 2 : s_bright; }
static void lcd_wait_idle(void);
#if defined(BOARD_06)
// CO5300 AMOLED: no backlight, the panel's own brightness register (0x51)
static void backlight(uint8_t v)   // 0..255
{
    xSemaphoreTakeRecursive(s_lcd_lock, portMAX_DELAY);
    lcd_wait_idle();
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x51 << 8), &v, 1);
    xSemaphoreGiveRecursive(s_lcd_lock);
}
// the panel asleep (battery, at rest): display off then sleep in, its own power supply stops; back with
// sleep out (120 ms before it shows) then display on
static bool s_panel_off;
static void panel_power(bool on)
{
    if (on != s_panel_off) return;
    xSemaphoreTakeRecursive(s_lcd_lock, portMAX_DELAY);
    lcd_wait_idle();
    if (on) {
        esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x11 << 8), NULL, 0);
        vTaskDelay(pdMS_TO_TICKS(120));
        esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x29 << 8), NULL, 0);
    } else {
        uint8_t z = 0;
        esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x51 << 8), &z, 1);
        esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x28 << 8), NULL, 0);
        vTaskDelay(pdMS_TO_TICKS(20));
        esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x10 << 8), NULL, 0);
    }
    s_panel_off = !on;
    xSemaphoreGiveRecursive(s_lcd_lock);
}

// init sequence and 22-column offset from the Waveshare board pack (waveshare_boards 0.3.9,
// waveshare_amoled_2_06_display.h), without its last "brightness 100 %": the brightness is set once the first
// frame is on the panel
static const sh8601_lcd_init_cmd_t lcd_init_cmds[] = {
    {0x11, NULL, 0, 120},
    {0xC4, (const uint8_t[]){0x80}, 1, 0},
    {0x44, (const uint8_t[]){0x01, 0xD1}, 2, 0},
    {0x35, (const uint8_t[]){0x00}, 1, 0},
    {0x53, (const uint8_t[]){0x20}, 1, 10},
    {0x63, (const uint8_t[]){0xFF}, 1, 10},
    {0x51, (const uint8_t[]){0x00}, 1, 10},
    {0x2A, (const uint8_t[]){0x00, 0x16, 0x01, 0xAF}, 4, 0},
    {0x2B, (const uint8_t[]){0x00, 0x00, 0x01, 0xF5}, 4, 0},
    {0x29, NULL, 0, 10},
};

static void lcd_init(void)
{
    // pins from the Waveshare 2.06 board pack: QSPI CLK 11, D0-D3 4/5/6/7, CS 12, RST 8
    spi_bus_config_t bus = {
        .sclk_io_num = 11, .data0_io_num = 4, .data1_io_num = 5,
        .data2_io_num = 6, .data3_io_num = 7,
        .data4_io_num = -1, .data5_io_num = -1, .data6_io_num = -1, .data7_io_num = -1,
        .max_transfer_sz = BOUNCE_BYTES + 64,
        .flags = SPICOMMON_BUSFLAG_QUAD,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO));
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = 12, .dc_gpio_num = -1, .spi_mode = 0,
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
        .reset_gpio_num = 8, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16, .vendor_config = &vendor,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_sh8601(s_io, &pcfg, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(s_panel, 22, 0));   // the visible columns start at column 22
    esp_lcd_panel_disp_on_off(s_panel, true);
    ESP_LOGI(TAG, "CO5300 AMOLED 410x502 ready");

    s_bounce_free = xSemaphoreCreateCounting(BOUNCE_N, BOUNCE_N);
    s_lcd_lock = xSemaphoreCreateRecursiveMutex();
    for (int i = 0; i < BOUNCE_N; i++) {
        s_bounce[i] = heap_caps_aligned_alloc(64, BOUNCE_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        assert(s_bounce[i]);
    }
}
#else
static void panel_power(bool on) { (void)on; }
static void backlight(uint8_t v)   // 0..255
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, v * 1023 / 255);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
}

static void lcd_init(void)
{
    // Pins, reset pulse, ID read and init tables from the Waveshare 1.85B BSP (examples/factory).
    gpio_set_level(PIN_BL, 0);
    gpio_set_direction(PIN_BL, GPIO_MODE_OUTPUT);
    ledc_timer_config_t tm = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                              .timer_num = LEDC_TIMER_1, .freq_hz = 20000, .clk_cfg = LEDC_AUTO_CLK};
    ESP_ERROR_CHECK(ledc_timer_config(&tm));
    ledc_channel_config_t ch = {.gpio_num = PIN_BL, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = LEDC_CHANNEL_1,
                                .timer_sel = LEDC_TIMER_1, .duty = 0};
    ESP_ERROR_CHECK(ledc_channel_config(&ch));
    gpio_config_t rst = {.pin_bit_mask = 1ULL << 3, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&rst);
    gpio_set_level(3, 0); vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(3, 1); vTaskDelay(pdMS_TO_TICKS(10));

    spi_bus_config_t bus = {
        .sclk_io_num = 40, .data0_io_num = 46, .data1_io_num = 45,
        .data2_io_num = 42, .data3_io_num = 41,
        .data4_io_num = -1, .data5_io_num = -1, .data6_io_num = -1, .data7_io_num = -1,
        .max_transfer_sz = BOUNCE_BYTES + 64,
        .flags = SPICOMMON_BUSFLAG_QUAD,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO));
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = 21, .dc_gpio_num = -1, .spi_mode = 0,
        .pclk_hz = 3 * 1000 * 1000, .trans_queue_depth = BOUNCE_N,
        .lcd_cmd_bits = 32, .lcd_param_bits = 8,
        .flags.quad_mode = true,
    };
    // panel revision: read the ID at a low clock, then reopen the IO at full speed
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(LCD_HOST, &io_cfg, &s_io));
    uint8_t id[4] = {0};
    esp_err_t idr = esp_lcd_panel_io_rx_param(s_io, (0x0B << 24) | (0x04 << 8), id, sizeof(id));
    esp_lcd_panel_io_del(s_io);
    io_cfg.pclk_hz = LCD_PCLK_HZ;
    io_cfg.on_color_trans_done = on_trans_done;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(LCD_HOST, &io_cfg, &s_io));
    st77916_vendor_config_t vendor = {.flags.use_qspi_interface = 1};
    if (idr == ESP_OK && id[0] == 0 && id[1] == 0x7f && id[2] == 0x7f && id[3] == 0x7f) {
        vendor.init_cmds = vendor_specific_init_version_1;
        vendor.init_cmds_size = sizeof(vendor_specific_init_version_1) / sizeof(vendor_specific_init_version_1[0]);
    } else if (idr == ESP_OK && id[0] == 0 && id[1] == 2 && id[2] == 0x7f && id[3] == 0x7f) {
        vendor.init_cmds = vendor_specific_init_version_2;
        vendor.init_cmds_size = sizeof(vendor_specific_init_version_2) / sizeof(vendor_specific_init_version_2[0]);
    }
    ESP_LOGI(TAG, "ST77916 id %02x %02x %02x %02x (%s) -> init table %s", id[0], id[1], id[2], id[3], esp_err_to_name(idr),
             vendor.init_cmds == vendor_specific_init_version_1 ? "v1" : vendor.init_cmds ? "v2" : "driver default");
    esp_lcd_panel_dev_config_t pcfg = {
        .reset_gpio_num = 3, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16, .vendor_config = &vendor,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st77916(s_io, &pcfg, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    esp_lcd_panel_disp_on_off(s_panel, true);

    s_bounce_free = xSemaphoreCreateCounting(BOUNCE_N, BOUNCE_N);
    s_lcd_lock = xSemaphoreCreateRecursiveMutex();
    for (int i = 0; i < BOUNCE_N; i++) {
        s_bounce[i] = heap_caps_aligned_alloc(64, BOUNCE_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        assert(s_bounce[i]);
    }
}
#endif

static void lcd_wait_idle(void)
{
    for (int i = 0; i < BOUNCE_N; i++) xSemaphoreTake(s_bounce_free, portMAX_DELAY);
    for (int i = 0; i < BOUNCE_N; i++) xSemaphoreGive(s_bounce_free);
}

static void lcd_brightness(uint8_t v) { backlight(v); }
// brightness tool: 10..100 %, applied now and kept across restarts
void screen_set_brightness(int pct)
{
    if (pct < 10) pct = 10;
    if (pct > 100) pct = 100;
    s_bright = pct * 255 / 100;
    backlight(s_bright);
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "bright", s_bright); nvs_commit(h); nvs_close(h); }
}
int screen_brightness(void) { return (s_bright * 100 + 127) / 255; }

// Push framebuffer rect [x0,x1) x [y0,y1) (even-aligned) through internal DMA bounce buffers, wait until sent.
// The window is widened to even edges here: both panels take columns and rows in pairs, and an odd edge (the
// Wi-Fi setup bubble has one) makes the panel wrap each row at the wrong width, so the picture shears in steps.
// One push at a time: the brightness tool sends its command from the network task.
static void lcd_push(int x0, int y0, int x1, int y1)
{
    x0 &= ~1; y0 &= ~1; x1 = (x1 + 1) & ~1; y1 = (y1 + 1) & ~1;
    if (x1 > LCD_W) x1 = LCD_W;
    if (y1 > SCREEN_H) y1 = SCREEN_H;
    if (x1 <= x0 || y1 <= y0) return;
    xSemaphoreTakeRecursive(s_lcd_lock, portMAX_DELAY);
    int w = x1 - x0;
    int rows_per = (BOUNCE_BYTES / (w * 2)) & ~1;      // even chunk height
    for (int y = y0; y < y1; y += rows_per) {
        int ye = y + rows_per < y1 ? y + rows_per : y1;
        xSemaphoreTake(s_bounce_free, portMAX_DELAY);
        uint16_t *b = s_bounce[s_bounce_next];
        s_bounce_next = (s_bounce_next + 1) % BOUNCE_N;
        for (int r = y; r < ye; r++) memcpy(b + (r - y) * w, s_fb + r * FB_W + x0, w * 2);
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(s_panel, x0, y, x1, ye, b));
    }
    lcd_wait_idle();
    xSemaphoreGiveRecursive(s_lcd_lock);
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

// frames from the card: read one into the decode slot's buffer (sequentially, or from a loop's start)
static const tdv_frame_t *read_frame(int slot, long seek_to)
{
    if (seek_to >= 0) fseek(s_pack_f, seek_to, SEEK_SET);
    tdv_frame_t h;
    if (fread(&h, sizeof(h), 1, s_pack_f) != 1) return NULL;
    size_t hdr = (sizeof(tdv_frame_t) + 2 * h.ntiles + 3) & ~3u, len = hdr + ((h.jpeg_len + 3) & ~3u);
    if (len > IN_CAP) { ESP_LOGE(TAG, "frame of %u bytes on the card: too big", (unsigned)len); return NULL; }
    memcpy(s_in[slot], &h, sizeof(h));
    if (fread(s_in[slot] + sizeof(h), 1, len - sizeof(h), s_pack_f) != len - sizeof(h)) return NULL;
    return (const tdv_frame_t *)s_in[slot];
}
static const tdv_frame_t *first_frame(const tdv_loop_t *L)
{
    return s_pack ? (const tdv_frame_t *)(s_pack + L->offset) : read_frame(0, L->offset);
}
static const tdv_frame_t *following_frame(const tdv_frame_t *fr, int slot)
{
    return s_pack ? next_frame(fr) : read_frame(slot, -1);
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
// Which loops play for each state. Flash pack (office): waiting = ears, typing = an action (watch setting,
// email being prepared, memory...), pointing at the screen = reading (emails, web, agenda). Game pack (rattle,
// on the SD card): the same states with fewer loops, plus "bravo" when the agent celebrates a right answer.
enum { CAT_IDLE, CAT_LISTEN, CAT_THINK, CAT_SPEAK, CAT_ACT, CAT_READ, NCAT };
typedef struct { int loop_of[NCAT][2], nloop_of[NCAT], key, bravo, bravo2, rate; } cats_t;
static cats_t s_flash_cats, s_game_cats, s_set_cats, s_extra_cats, s_zoe_cats, s_story_cats, *s_cats;
static int s_key = -1, s_endort = -1, s_dodo = -1, s_reveil = -1;   // flash pack

static int find_loop(const char *name)
{
    for (int i = 0; i < s_hdr->nloops; i++) if (!strncmp(s_loops[i].name, name, 16)) return i;
    return -1;
}

static void map_cats(cats_t *c, const char *const names[NCAT][2])
{
    memset(c, 0, sizeof(*c));
    c->key = find_loop("neutre");
    c->bravo = find_loop("bravo");
    c->bravo2 = find_loop("bravo2");
    c->rate = find_loop("rate");
    for (int k = 0; k < NCAT; k++)
        for (int i = 0; i < 2; i++)
            if (names[k][i] && (c->loop_of[k][c->nloop_of[k]] = find_loop(names[k][i])) >= 0) c->nloop_of[k]++;
    for (int k = 0; k < NCAT; k++)   // missing: think falls back on idle, act and read on think
        if (!c->nloop_of[k]) {
            int from = (k == CAT_ACT || k == CAT_READ) && c->nloop_of[CAT_THINK] ? CAT_THINK : CAT_IDLE;
            c->loop_of[k][0] = c->loop_of[from][0]; c->nloop_of[k] = 1;
        }
}

// ---- little sounds from the card: /sdcard/lapinoo/snd/<name>.pcm, mono PCM16 16 kHz
static bool s_reacted;            // a quiz reaction (bravo, pout) played this turn
static char s_react_phrase;       // its recorded phrase, still to say
static volatile bool s_sfx_on;     // a card sound is playing: the speaker buffer is not speech
static volatile bool s_sfx_stop;
static volatile bool s_sfx_force;  // asked by the agent: plays even during a conversation
static char s_sfx_name[16];
static volatile bool s_sfx_voice;  // the sound is one of his recorded phrases: the mouth moves with it
static bool s_next_voice;          // (for the next sfx_play_ex)
static TaskHandle_t s_sfx_task;

static void sfx_task(void *arg)
{
    int16_t *buf = heap_caps_malloc(1600 * 2, MALLOC_CAP_SPIRAM);   // 100 ms, kept out of internal RAM
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        char path[48];
        snprintf(path, sizeof(path), "/sdcard/lapinoo/snd/%.8s.pcm", s_sfx_name);
        FILE *f = sd_mounted() ? fopen(path, "rb") : NULL;
        if (!f) { s_sfx_on = false; s_sfx_force = false; continue; }
        ESP_LOGI(TAG, "sound: %s", s_sfx_name);
        audio_sfx_set_voice(s_sfx_voice);
        size_t n;
        // quiet in a conversation unless the agent asked for it; and always once the voice plays
        #define SFX_QUIET() ((!s_sfx_force && net_session_active()) || (audio_play_buffered_ms() > 0 && !audio_speech_held()))
        while (!s_sfx_stop && !SFX_QUIET() && !g_sleep && (n = fread(buf, 2, 1600, f)) > 0) {
            while (audio_sfx_buffered_ms() > 400 && !s_sfx_stop && !SFX_QUIET()) vTaskDelay(pdMS_TO_TICKS(20));
            audio_sfx_write(buf, n * 2);   // its own ring: the speech is never touched
        }
        fclose(f);
        if (s_sfx_stop || SFX_QUIET() || g_sleep) audio_sfx_flush();
        while (audio_sfx_buffered_ms() > 0 && !s_sfx_stop && !SFX_QUIET()) vTaskDelay(pdMS_TO_TICKS(20));
        if (s_sfx_stop) audio_sfx_flush();
        audio_sfx_set_voice(false);
        s_sfx_voice = false;
        s_sfx_on = false;
        s_sfx_force = false;
    }
}

static bool quiet_hours(void)   // 22:00 to 8:00, Brussels time: surprises stay silent
{
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    return lt.tm_year > 124 && (lt.tm_hour >= 22 || lt.tm_hour < 8);
}

// New Year party surprises (loops "nouvelan", "trinque"). They show "2027", so only around that New Year:
// often (one surprise in two) from Dec 31 2026 18:00 to Jan 1 2027 noon, then at most once a day until Jan 15,
// then never (nor when the time is unknown).
#define PARTY_YEAR 2027
static bool new_year(void)
{
    static int rare_day = -1;   // the day a rare party surprise was played
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    int y = lt.tm_year + 1900;
    bool eve = y == PARTY_YEAR - 1 && lt.tm_mon == 11 && lt.tm_mday == 31 && lt.tm_hour >= 18;
    bool day = y == PARTY_YEAR && lt.tm_mon == 0 && lt.tm_mday == 1 && lt.tm_hour < 12;
    if (eve || day) return esp_random() % 2;
    if (y == PARTY_YEAR && lt.tm_mon == 0 && lt.tm_mday <= 15 && rare_day != lt.tm_yday && esp_random() % 8 == 0) {
        rare_day = lt.tm_yday;
        return true;
    }
    return false;
}
static bool seasonal(const char *name) { return !strncmp(name, "nouvelan", 16) || !strncmp(name, "trinque", 16); }
// loops only played on request: the timer bell, the weather ones (agent's meteo tool) and the touch reactions
// ("rallume", the lamp coming back on, may also open the day as an entrance)
static bool on_request(const char *name)
{
    static const char *const names[] = {"alarme", "soleil", "nuages", "pluie", "bruine", "orage", "brume",
                                        "neige", "vent", "froid", "chaud", "giboulee",
                                        "chatouil", "gigote", "pouffe", "oreille", "bonnet", "livre", "eteint"};   // + touch reactions
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strncmp(name, names[i], 16)) return true;
    return false;
}

static void sfx_play_ex(const char *name, bool force)
{
    if (!s_sfx_task || s_sfx_on || (!force && (net_session_active() || quiet_hours()))) return;
    s_sfx_voice = s_next_voice;
    s_next_voice = false;
    s_sfx_force = force;
    snprintf(s_sfx_name, sizeof(s_sfx_name), "%.8s", name);
    s_sfx_stop = false;
    s_sfx_on = true;
    xTaskNotifyGive(s_sfx_task);
}
static void sfx_play(const char *name) { sfx_play_ex(name, false); }

// one of his recorded phrases from the card (snd/v<lang><kind><1-4>.pcm: "vfb2" = French bravo n. 2), in the
// language he speaks now; kind b = bravo, r = missed, w = a wait ("Hmm, voyons voir...")
static void phrase_play(char kind)
{
    static int last[3];
    int k = kind == 'b' ? 0 : kind == 'r' ? 1 : 2;
    int n = 1 + esp_random() % 4;
    if (n == last[k]) n = n % 4 + 1;
    last[k] = n;
    char nm[8];
    snprintf(nm, sizeof(nm), "v%c%c%d", net_lang_en() ? 'e' : 'f', kind, n);
    if (!s_sfx_task || s_sfx_on) return;
    s_next_voice = true;
    sfx_play_ex(nm, true);
}

static void sfx_stop(void)
{
    if (!s_sfx_on) return;
    s_sfx_stop = true;
    for (int i = 0; i < 50 && s_sfx_on; i++) vTaskDelay(pdMS_TO_TICKS(10));
}

static int wanted_cat(void)
{
    // a card sound is not speech (it has its own ring): it never changes the pose. It used to force the
    // waiting pose, which put the "attente" scene right after a quiz reaction.
    // the mouth follows the voice really coming out of the speaker (its level, frame by frame), with 120 ms
    // for the speaker's own buffer, and stays open over the short pauses between words (500 ms)
    int64_t now = esp_timer_get_time(), heard = audio_voice_out_us();
    if (heard && now - heard < 500000 + 120000 && now > 0) return CAT_SPEAK;
    // the answer is not over (its end has not come, the Wi-Fi stalled mid-question): he thinks, he does not
    // wait for the user nor listen
    if (audio_answer_open() && net_session_active()) return CAT_THINK;
    if (g_activity && esp_timer_get_time() - g_activity_t < 8000000 && g_link_state != LINK_LISTENING)
        return g_activity == ACTIVITY_READ ? CAT_READ : CAT_ACT;
    // in a game, the turns are shown one by one: waiting for the answer (attente, suspense), hearing it
    // (ecoute), working out the reaction (reflexion), then the reaction and the voice
    if (g_game && (g_link_state == LINK_LISTENING || (g_link_state == LINK_SPEAKING && !audio_speech_held()))) {
        if (net_user_talking()) return CAT_LISTEN;
        int64_t end = net_sentence_end_us();
        if (end && now - end < 6000000) return CAT_THINK;   // sent: the reaction is on its way
        return CAT_IDLE;
    }
    if (net_connecting()) return CAT_THINK;   // battery: the Wi-Fi is coming back for this conversation
    switch (g_link_state) {
    case LINK_LISTENING: return CAT_LISTEN;
    case LINK_THINKING:  return CAT_THINK;
    case LINK_SPEAKING:   // still receiving the answer
        // the voice itself is handled above: no voice out now (a pause, a Wi-Fi gap, the end) = mouth closed
        return audio_speech_held() ? CAT_THINK : CAT_LISTEN;
    default:             return CAT_IDLE;
    }
}

static int s_cur_cat = -1;

// returns false when the loop was cut short because the conversation moved on
static bool s_surprise;          // a surprise loop is playing
static bool s_cut_on_voice;      // the loop playing gives way as soon as the voice is heard
static int64_t s_cut_after;       // (voice heard after this time)
static bool play(const tdv_loop_t *L, bool rect_mode)
{
    acc_t a_dec = {0}, a_copy = {0}, a_push = {0}, a_total = {0};
    int late = 0, nfr = L->nframes, n = 0;
    const bool key = L->flags & 1;   // key loop: clear + full redraw; otherwise pure deltas
    int64_t key_dec = 0, key_copy = 0, key_push = 0;
    long tiles = 0, push_px = 0;
    const tdv_frame_t *fr = first_frame(L);
    if (!fr) return false;
    job_t j = {fr, 0};
    xQueueSend(s_jobs, &j, portMAX_DELAY);
    int64_t start = esp_timer_get_time(), next = start;
    for (int f = 0; f < nfr; f++) {
        int sl;
        xQueueReceive(s_done, &sl, portMAX_DELAY);
        esp_task_wdt_reset();
        slot_t *s = &s_slot[sl];
        // cut to the new state unless we are about to land on the neutral pose anyway
        // (a quiz reaction cuts too: it plays when the answer is heard, not at the end of the thinking loop)
        if (s_cut_on_voice && f > 0 && audio_voice_out_us() > s_cut_after) { nfr = f; break; }   // an early mime gives way to the voice
        if (s_surprise && f > 0 && (audio_play_buffered_ms() > 0 || audio_speech_held())) { nfr = f; break; }   // a surprise gives way to a line coming in
        if (s_cur_cat >= 0 && f > 0 && ((nfr - f > 10 && wanted_cat() != s_cur_cat) || ui_tap_pending() || g_bravo || g_rate || (g_show_early && g_show[0] && audio_speech_held_ms() > 400) || (g_sleep_req && audio_play_buffered_ms() == 0))) { nfr = f; break; }
        int64_t now = esp_timer_get_time();
        if (now < next) {
            int64_t wait_ms = (next - now + 999) / 1000;
            vTaskDelay(pdMS_TO_TICKS(wait_ms));
        } else if (f > 0 && now - next > 1000) {
            late++;
        }
        int64_t t0 = esp_timer_get_time();
        next = (t0 > next ? t0 : next) + FRAME_US;
        if (f == 0 && (L->flags & 1)) memset(s_fb, 0, FB_ANIM * 2);  // key frame: clear to black
        int bx0, by0, bx1, by1;
        if (s->ok) blit(s, &bx0, &by0, &bx1, &by1); else bx1 = -1;
        int64_t t1 = esp_timer_get_time();
        if (f + 1 < nfr) {
            job_t nj = {following_frame(s->fr, sl ^ 1), sl ^ 1};
            if (!nj.fr) nfr = f + 1;   // card read failed: end the loop here
            else xQueueSend(s_jobs, &nj, portMAX_DELAY);
        }
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        if (!rect_mode || (f == 0 && key)) {
            x0 = 0; y0 = 0; x1 = LCD_W; y1 = LCD_H;
        } else if (bx1 >= 0) {
            x0 = bx0 * T; y0 = by0 * T;
            x1 = (bx1 + 1) * T; y1 = (by1 + 1) * T;
            if (x1 > LCD_W) x1 = LCD_W;
            if (y1 > LCD_H) y1 = LCD_H;
        }
        ui_bubble_apply(s_fb, FB_W, &x0, &y0, &x1, &y1);   // Wi-Fi setup instructions, when shown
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
    if (s_cur_cat != -1) {   // conversational mode: one short line per loop
        ESP_LOGI(TAG, "%-10.16s %.1f fps | decode avg %.1f max %.1f | push avg %.1f max %.1f ms | late %d/%d | %ld tiles/fr",
                 L->name, nfr * 1e6 / el, a_dec.sum / 1000.0 / n, a_dec.max / 1000.0,
                 a_push.sum / 1000.0 / n, a_push.max / 1000.0, late, n, tiles / n);
        return nfr == L->nframes;
    }
    ESP_LOGI(TAG, "%-10.16s %-5s | %.2f fps | decode avg %.1f max %.1f | copy avg %.1f max %.1f | push avg %.1f max %.1f | total avg %.1f max %.1f ms | late %d/%d | %ld tiles/fr, %ld px pushed/fr",
             L->name, rect_mode ? "rect" : "full", nfr * 1e6 / el,
             a_dec.sum / 1000.0 / n, a_dec.max / 1000.0, a_copy.sum / 1000.0 / n, a_copy.max / 1000.0,
             a_push.sum / 1000.0 / n, a_push.max / 1000.0, a_total.sum / 1000.0 / n, a_total.max / 1000.0,
             late, n, tiles / n, push_px / n);
    if (key && s_pack) ESP_LOGI(TAG, "%-10.16s key frame: %d tiles, decode %.1f ms, copy %.1f ms, push %.1f ms | heap internal %u KB, PSRAM %u KB | battery %d mV",
             L->name, ((const tdv_frame_t *)(s_pack + L->offset))->ntiles, key_dec / 1000.0, key_copy / 1000.0, key_push / 1000.0,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), batt_mv());
    return true;
}

static const pack_t *scene_pack(const cats_t *c)
{
    return c == &s_game_cats ? &s_game_pack : c == &s_set_cats ? &s_set_pack : c == &s_zoe_cats ? &s_zoe_pack :
           c == &s_story_cats ? &s_story_pack : &s_flash_pack;
}

// a random loop of the extras pack: an entrance (flag 1) or a surprise (delta loop); false if there is none
static bool play_extra(bool entrance)
{
    if (!s_extra_pack.f) return false;
    const tdv_loop_t *pick[48];
    int n = 0;
    bool party = !entrance && new_year();   // around New Year, some surprises are party ones (see new_year)
    for (int i = 0; i < s_extra_pack.hdr->nloops && n < 48; i++) {
        const tdv_loop_t *L = &s_extra_pack.loops[i];
        if (strncmp(L->name, "neutre", 16) && ((L->flags & 1) != 0) == entrance && seasonal(L->name) == party &&
            !on_request(L->name)) pick[n++] = L;
    }
    if (!n) return false;
    static int last = -1;
    int k = esp_random() % n;
    if (n > 1 && k == last) k = (k + 1) % n;   // not the same one twice in a row
    last = k;
    const pack_t *was = scene_pack(s_cats);
    use_pack(&s_extra_pack);
    int keep = s_cur_cat;
    s_cur_cat = entrance ? -2 : CAT_IDLE;   // an entrance plays to the end; a surprise gives way to a conversation
    ESP_LOGI(TAG, "%s: %.16s", entrance ? "entrance" : "surprise", pick[k]->name);
    sfx_play(pick[k]->name);   // its sound, when the card has one
    s_surprise = !entrance;
    bool done = play(pick[k], true);
    s_surprise = false;
    if (!done) sfx_stop();
    s_cur_cat = keep;
    use_pack(was);
    if (!done) play(&s_loops[s_key], false);   // cut short: back to the neutral pose
    return true;
}

// the agent's spectacle tool: that loop of the extras pack, with its sound, played to the end
static bool play_show_ex(const char *name, bool sound)
{
    if (!s_extra_pack.f) return false;
    const tdv_loop_t *L = NULL;
    for (int i = 0; i < s_extra_pack.hdr->nloops; i++)
        if (!strncmp(s_extra_pack.loops[i].name, name, 16) && !(s_extra_pack.loops[i].flags & 1)) L = &s_extra_pack.loops[i];
    if (!L) { ESP_LOGW(TAG, "show: no loop '%s'", name); return false; }
    if (s_cats != &s_flash_cats) {   // shows happen at the office desk
        use_pack(&s_flash_pack); s_cats = &s_flash_cats; s_key = s_cats->key;
        s_cur_cat = -2; play(&s_loops[s_key], false);
    }
    use_pack(&s_extra_pack);
    int keep = s_cur_cat;
    s_cur_cat = -2;
    ESP_LOGI(TAG, "show: %s", name);
    if (sound) sfx_play_ex(name, true);
    play(L, true);
    s_cur_cat = keep;
    use_pack(&s_flash_pack);
    return true;
}

static bool play_show(const char *name) { return play_show_ex(name, true); }

// ---------------------------------------------------------------- touching the office picture
// Zones of the 360 px office picture (the pack's neutral frame), checked in this order.
enum { Z_NONE, Z_PAINTING, Z_LAMP, Z_LAPTOP, Z_BOOK, Z_HAT, Z_FACE, Z_EAR, Z_BELLY, Z_FEET, Z_BODY, Z_COUNT };
static const char *const ZONE_NAMES[Z_COUNT] = {"nothing", "painting", "lamp", "laptop", "book", "hat", "face",
                                                "left ear", "belly", "feet", "body"};
static const struct { int z, x0, y0, x1, y1; } ZONES[] = {
    {Z_PAINTING, 80, 30, 152, 118}, {Z_LAMP, 30, 75, 100, 148}, {Z_LAPTOP, 32, 180, 142, 272}, {Z_LAPTOP, 142, 246, 216, 272},
    {Z_BOOK, 218, 254, 320, 284}, {Z_HAT, 160, 38, 282, 124}, {Z_FACE, 145, 124, 232, 180}, {Z_EAR, 232, 112, 324, 262},   // his own left ear: the big one on the right
    {Z_BELLY, 148, 180, 228, 246}, {Z_FEET, 95, 292, 272, 350}, {Z_BODY, 104, 36, 330, 300},
};
static int zone_at(int x, int y)
{
    x = x * 360 / ANIM_W; y = y * 360 / ANIM_W;   // the zones are in 360 px picture coordinates
    for (size_t i = 0; i < sizeof(ZONES) / sizeof(ZONES[0]); i++)
        if (x >= ZONES[i].x0 && x < ZONES[i].x1 && y >= ZONES[i].y0 && y < ZONES[i].y1) return ZONES[i].z;
    return Z_NONE;
}

// any loop of the extras pack by name (also the lamp ones, which start or end on another picture), with its sound
static bool play_named(const char *name)
{
    if (!s_extra_pack.f) return false;
    const tdv_loop_t *L = NULL;
    for (int i = 0; i < s_extra_pack.hdr->nloops; i++)
        if (!strncmp(s_extra_pack.loops[i].name, name, 16)) L = &s_extra_pack.loops[i];
    if (!L) { ESP_LOGW(TAG, "no loop '%s'", name); return false; }
    use_pack(&s_extra_pack);
    int keep = s_cur_cat;
    s_cur_cat = -2;
    sfx_play_ex(name, true);
    play(L, true);
    s_cur_cat = keep;
    use_pack(&s_flash_pack);
    return true;
}

// a funny reaction to where Lapinou was touched (random among the zone's loops that are on the card)
static void touch_reaction(int z)
{
    static const char *const R[Z_COUNT][4] = {
        [Z_BOOK] = {"livre"}, [Z_HAT] = {"bonnet"}, [Z_FACE] = {"pouffe"}, [Z_EAR] = {"oreille"},
        [Z_BELLY] = {"chatouil", "gigote"}, [Z_FEET] = {"gigote", "chatouil"}, [Z_BODY] = {"chatouil", "gigote", "pouffe", "rire"},
    };
    int n = 0;
    while (n < 4 && R[z][n]) n++;
    if (!n) return;
    int k = esp_random() % n;
    for (int i = 0; i < n; i++) if (play_show(R[z][(k + i) % n])) return;   // the first one the card has
}

// the painting: a funny holiday photo of Lapinou for a second (/sdcard/lapinoo/photos/pNN.jpg, JPEG of the
// animation's size: 360 px on the 85B, 410 px on the 06)
static void show_photo(void)
{
    static int count = -1, last = -1;
    char path[48];
    if (count < 0) {   // how many photos the card holds
        count = 0;
        struct stat st;
        while (count < 99) { snprintf(path, sizeof(path), "/sdcard/lapinoo/photos/p%02d.jpg", count + 1); if (stat(path, &st)) break; count++; }
        ESP_LOGI(TAG, "%d photo(s) on the card", count);
    }
    if (!count) return;
    int k = esp_random() % count;
    if (count > 1 && k == last) k = (k + 1) % count;
    last = k;
    snprintf(path, sizeof(path), "/sdcard/lapinoo/photos/p%02d.jpg", k + 1);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t *in = heap_caps_malloc(IN_CAP, MALLOC_CAP_SPIRAM);
    uint8_t *out = heap_caps_aligned_alloc(16, LCD_W * LCD_H * 2, MALLOC_CAP_SPIRAM);
    size_t len = in ? fread(in, 1, IN_CAP, f) : 0;
    fclose(f);
    jpeg_dec_handle_t jd = NULL;
    jpeg_dec_config_t jc = DEFAULT_JPEG_DEC_CONFIG();
    jc.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    bool ok = false;
    if (in && out && len && jpeg_dec_open(&jc, &jd) == JPEG_ERR_OK) {
        jpeg_dec_io_t io = {.inbuf = in, .inbuf_len = len, .outbuf = out};
        jpeg_dec_header_info_t info;
        ok = jpeg_dec_parse_header(jd, &io, &info) == JPEG_ERR_OK && info.width == LCD_W && info.height == LCD_H &&
             jpeg_dec_process(jd, &io) == JPEG_ERR_OK;
        jpeg_dec_close(jd);
    }
    if (ok) {
        for (int y = 0; y < LCD_H; y++) memcpy(s_fb + y * FB_W, out + y * LCD_W * 2, LCD_W * 2);
        ESP_LOGI(TAG, "photo %d", k + 1);
        sfx_play_ex("photo", true);
        lcd_push(0, 0, LCD_W, LCD_H);
        for (int i = 0; i < 12; i++) { esp_task_wdt_reset(); vTaskDelay(pdMS_TO_TICKS(100)); }
    } else ESP_LOGW(TAG, "photo %s could not be shown", path);
    free(in); free(out);
    s_cur_cat = -2;
    play(&s_loops[s_key], false);   // back to the rabbit
}

static void push_all(void) { lcd_push(0, 0, LCD_W, LCD_H); }

#if defined(BOARD_06)
// the button bar under the animation: redrawn when what it shows changes (or when asked)
static void bar_refresh(bool force)
{
    static ui_bar_t last;
    static int last_vol = -1;
    static bool drawn;
    char ssid[33] = "";
    int rssi = 0;
    if (!g_sleep) net_wifi_status(ssid, sizeof(ssid), &rssi);
    ui_bar_t b = {.asleep = g_sleep, .bright_max = s_bright >= 250, .wifi_ok = g_sleep ? last.wifi_ok : ssid[0] != 0};
    if (!force && drawn && !memcmp(&b, &last, sizeof(b)) && last_vol == ui_level()) return;
    last = b; last_vol = ui_level(); drawn = true;
    ui_bar_draw(s_fb, FB_W, &b);
    lcd_push(0, LCD_H, LCD_W, SCREEN_H);   // from the animation's last row (see ui_bar_draw)
}
#else
static void bar_refresh(bool force) { (void)force; }
#endif

// ---------------------------------------------------------------- little stories (story.c)
static bool s_story_tapped;    // the last story was ended by a tap (the watch face leaves on it too)
static bool story_stop(void)   // a tap, a conversation or sleep ends the story
{
    ui_tap_t t;
    if (ui_get_tap(&t, 0)) { s_story_tapped = true; return true; }
    return net_session_active() || g_sleep || g_ringing;
}

static bool play_story(void)
{
    if (s_sfx_on || !story_count()) return false;
    story_io_t io = {.fb = s_fb, .stride = FB_W, .size = LCD_W, .push = lcd_push, .stop = story_stop};
    s_story_tapped = false;
    bool ok = story_play(&io, -1);
    if (ok) {
        s_cur_cat = -2;
        play(&s_loops[s_key], false);   // back to the rabbit
    }
    return ok;
}

// how many stories were told today (kept across restarts, so a reboot does not tell two more)
static int story_day_load(int yday)
{
    nvs_handle_t h;
    uint16_t d = 0xffff; uint8_t n = 0;
    if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) { nvs_get_u16(h, "st_day", &d); nvs_get_u8(h, "st_n", &n); nvs_close(h); }
    return d == yday ? n : 0;
}

static void story_day_save(int yday, int n)
{
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u16(h, "st_day", yday); nvs_set_u8(h, "st_n", n); nvs_commit(h); nvs_close(h); }
}

static void stories_told_add(int yday) { story_day_save(yday, story_day_load(yday) + 1); }

// ---------------------------------------------------------------- films from msg/ on the card (msg.c)
static bool play_msg_file(const char *file)   // any film of msg/ by its file name (a tap ends it)
{
    char base[48];
    msg_path(file, base, sizeof(base));
    s_film_use_t = esp_timer_get_time();
    if (s_usb_dim) { s_usb_dim = false; backlight(bright_now()); }
    story_io_t io = {.fb = s_fb, .stride = FB_W, .size = LCD_W, .push = lcd_push, .stop = story_stop};
    s_story_tapped = false;
    bool ok = film_play(&io, base, 0);
    if (ok) s_cur_cat = -2;
    return ok;
}

static bool play_film(const char *code)   // a special day, the weather, a message: like a story (a tap ends it)
{
    if (s_sfx_on || !msg_name(code)) return false;
    bool ok = play_msg_file(code);
    if (ok) play(&s_loops[s_key], false);   // back to the rabbit
    return ok;
}

static bool s_answering, s_sending;   // the smartphone loop comes: he answers a message / he writes first
static int64_t s_send_t;

// a gesture film around a message (smartphone out, put down, smile, laugh): false if not on the card or tapped
static bool play_gesture(int g)
{
    const char *f = msg_gesture(g);
    if (!f || g_sleep || net_session_active()) return false;
    return play_msg_file(f) && !s_story_tapped;
}

// a video message from a friend: a little chime, he takes his smartphone out, the film, he puts it down (it
// vanishes), then maybe a reaction: he answers his friend aloud (a conversation the relay opens with what the
// message shows), or he smiles, or he bursts out laughing; then back to idle. A tap skips the rest.
static bool play_message(const char *code)
{
    const char *name = msg_name(code);
    if (!name || s_sfx_on) return false;
    ESP_LOGI(TAG, "video message %s (%s)", code, name);
    s_next_voice = false;
    sfx_play_ex("notif", true);   // (when the card has it)
    for (int i = 0; i < 150 && s_sfx_on; i++) vTaskDelay(pdMS_TO_TICKS(20));
    bool take = msg_gesture(MSG_TAKE) != NULL;
    if (take && !play_gesture(MSG_TAKE)) {   // tapped while he took it out: the message waits for another time
        if (s_story_tapped) { play(&s_loops[s_key], false); return true; }
    }
    if (!play_msg_file(code)) { play(&s_loops[s_key], false); return false; }
    msg_mark_seen(code);
    if (s_story_tapped || g_sleep) { play(&s_loops[s_key], false); return true; }
    // the reaction: Yeeti's messages make him smile more, Bobaar's boasting makes him laugh more
    bool yeeti = code[0] == 'y', online = !net_session_active() && net_online() && msg_has_phone();
    int r = esp_random() % 100;
    int answer = online ? 50 : 0, smile = yeeti ? 30 : 10, laugh = yeeti ? 10 : 30;
    if (!online) { smile += 25; laugh += 25; }
    if (r < answer && net_open_message(code, name)) {   // he answers aloud, smartphone in hand (tel loop, then put down)
        s_answering = g_phone = true;
        s_send_t = esp_timer_get_time();
        return true;
    }
    if (msg_gesture(MSG_PUT) && !play_gesture(MSG_PUT) && s_story_tapped) { play(&s_loops[s_key], false); return true; }
    r -= answer;
    int g = r < smile ? MSG_SMILE : r < smile + laugh ? MSG_LAUGH : -1;
    ESP_LOGI(TAG, "video message reaction: %s", g == MSG_SMILE ? "smile" : g == MSG_LAUGH ? "laugh" : "none");
    if (g >= 0) play_gesture(g);
    play(&s_loops[s_key], false);
    return true;
}

// the agent's telephone tool: he films his answer on his smartphone, the film loops under his voice and ends
// 2.5 s after he has stopped speaking (or a tap, or the end of the conversation)
static int64_t s_phone_t0, s_phone_quiet;
static bool s_phone_spoke;
static bool phone_stop(void)
{
    ui_tap_t t;
    if (ui_get_tap(&t, 0)) return true;
    if (!g_phone || !net_session_active() || g_sleep || g_ringing) return true;
    int64_t now = esp_timer_get_time();
    if (audio_play_buffered_ms() > 0 || audio_speech_held() || audio_answer_open()) { s_phone_spoke = true; s_phone_quiet = now; }
    if (s_phone_spoke && now - s_phone_quiet > 2500000) return true;
    return now - s_phone_t0 > (s_phone_spoke ? 120 : 25) * 1000000LL;
}

static bool gesture_stop(void)   // his smartphone coming out / going away under his voice: a tap ends it
{
    ui_tap_t t;
    return ui_get_tap(&t, 0) || g_sleep || g_ringing;
}

static void play_phone(void)
{
    char base[48];
    story_io_t io = {.fb = s_fb, .stride = FB_W, .size = LCD_W, .push = lcd_push, .stop = gesture_stop};
    const char *take = msg_gesture(MSG_TAKE), *put = msg_gesture(MSG_PUT);
    if (take && !s_answering) { msg_path(take, base, sizeof(base)); film_play(&io, base, FILM_KEEP_AUDIO); }   // he takes it out
    msg_path("tel", base, sizeof(base));
    io.stop = phone_stop;
    s_phone_t0 = s_phone_quiet = esp_timer_get_time();
    s_phone_spoke = false;
    ESP_LOGI(TAG, "smartphone: on");
    film_play(&io, base, FILM_LOOP | FILM_KEEP_AUDIO);
    ESP_LOGI(TAG, "smartphone: off");
    io.stop = gesture_stop;
    if (put && !g_sleep) { msg_path(put, base, sizeof(base)); film_play(&io, base, FILM_KEEP_AUDIO); }   // and puts it down
    g_phone = false;
    s_cur_cat = -2;
    play(&s_loops[s_key], false);
}

// Lapinou writes first: now and then (8:00 - 22:00) he records a video message to Yeeti or Bobaar on his
// smartphone (the tel loop under his voice); sometimes a reply comes a while later (play_message), sometimes none.
// Easy to change:
#define SEND_DAY_PCT   50    // days when he writes first (one slot a day, at random)
#define SEND_FROM_MIN  (8 * 60)
#define SEND_TO_MIN    (21 * 60 + 30)
#define REPLY_PCT      60    // he asks a question, so his friend answers (otherwise a remark: no reply)
#define REPLY_MIN_MIN  10    // ... after 10 to 40 min (kept waiting while he is busy or asleep, not after 22:00)
#define REPLY_MAX_MIN  40
static char s_reply_kind, s_reply_code[8];
static int64_t s_reply_at;

static bool send_message(char kind)
{
    if (!msg_has_phone() || net_session_active() || s_sfx_on) return false;
    // what he says decides the reply: a question his friend will answer (the reply film is chosen now, so the
    // relay has him ask a question that film answers), or a simple remark that gets none
    char code[4] = {'s', kind, 0}, reply[8] = "";
    bool ask = (int)(esp_random() % 100) < REPLY_PCT && msg_pick_from(kind, reply, sizeof(reply));
    if (!net_open_message(code, ask ? msg_name(reply) : "-")) return false;
    ESP_LOGI(TAG, "he writes first to %s: %s", kind == 'y' ? "Yeeti" : "Bobaar", ask ? "a question" : "a remark, no reply");
    s_sending = g_phone = true;
    s_send_t = esp_timer_get_time();
    s_reply_kind = 0;
    if (ask) {
        snprintf(s_reply_code, sizeof(s_reply_code), "%s", reply);
        s_reply_kind = kind;
        s_reply_at = s_send_t + (REPLY_MIN_MIN + esp_random() % (REPLY_MAX_MIN - REPLY_MIN_MIN + 1)) * 60000000LL;
        ESP_LOGI(TAG, "%s's reply (%s) in %lld min", kind == 'y' ? "Yeeti" : "Bobaar", reply, (s_reply_at - s_send_t) / 60000000LL);
    }
    return true;
}

// "Power Off": screen, sound and Wi-Fi off, deep sleep until the top button is pressed (then a fresh start)
static void power_off(void)
{
    ESP_LOGI(TAG, "power off (press the top button to start again)");
    net_power_off();
    audio_set_volume(0);
    memset(s_fb, 0, FB_W * FB_H * 2);
    lcd_push(0, 0, LCD_W, SCREEN_H);
    backlight(0);
    while (gpio_get_level(GPIO_NUM_0) == 0) vTaskDelay(pdMS_TO_TICKS(50));   // the finger may still be on it
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_sleep_enable_ext0_wakeup(GPIO_NUM_0, 0);
    esp_deep_sleep_start();
}

// ---------------------------------------------------------------- battery mode (06)
#if defined(BOARD_06)
// The clock chip (PCF85063A, 0x51 on the shared I2C bus) keeps the time while the watch restarts, so the watch
// face and the alarms need no Wi-Fi after a restart on battery. It holds UTC; written from the network's time.
static i2c_master_dev_handle_t s_rtc;
static int bcd(int v) { return (v >> 4) * 10 + (v & 15); }
static int tobcd(int v) { return (v / 10) << 4 | v % 10; }
static void rtc_init(void)
{
    i2c_master_bus_handle_t bus = get_i2c_bus_handle(0);
    i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x51, .scl_speed_hz = 400000};
    if (!bus || i2c_master_bus_add_device(bus, &dc, &s_rtc) != ESP_OK) { s_rtc = NULL; return; }
    uint8_t reg = 0x04, r[7];
    if (i2c_master_transmit_receive(s_rtc, &reg, 1, r, 7, 50) != ESP_OK) { ESP_LOGW(TAG, "clock chip not answering"); s_rtc = NULL; return; }
    if (r[0] & 0x80) { ESP_LOGI(TAG, "clock chip: time not kept (it lost power), waiting for the network"); return; }
    struct tm t = {.tm_sec = bcd(r[0] & 0x7F), .tm_min = bcd(r[1] & 0x7F), .tm_hour = bcd(r[2] & 0x3F), .tm_mday = bcd(r[3] & 0x3F),
                   .tm_mon = bcd(r[5] & 0x1F) - 1, .tm_year = bcd(r[6]) + 100};
    // UTC into epoch (the TZ is local: count the days ourselves)
    int y = t.tm_year + 1900, m = t.tm_mon + 1;
    int64_t days = 365LL * (y - 1970) + (y - 1969) / 4 - (y - 1901) / 100 + (y - 1601) / 400;
    static const int cum[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    days += cum[m - 1] + t.tm_mday - 1 + (m > 2 && y % 4 == 0 && (y % 100 || y % 400 == 0));
    int64_t ep = days * 86400 + t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
    if (ep > 1700000000 && time(NULL) < 1700000000) {
        struct timeval tv = {.tv_sec = (time_t)ep};
        settimeofday(&tv, NULL);
        ESP_LOGI(TAG, "clock set from the clock chip (%04d-%02d-%02d %02d:%02d UTC)", y, m, t.tm_mday, t.tm_hour, t.tm_min);
    }
}
static void rtc_write(void)
{
    if (!s_rtc) return;
    time_t now = time(NULL);
    struct tm t;
    gmtime_r(&now, &t);
    uint8_t b[8] = {0x04, tobcd(t.tm_sec), tobcd(t.tm_min), tobcd(t.tm_hour), tobcd(t.tm_mday), t.tm_wday, tobcd(t.tm_mon + 1), tobcd(t.tm_year % 100)};
    if (i2c_master_transmit(s_rtc, b, sizeof(b), 50) == ESP_OK) ESP_LOGI(TAG, "clock chip set from the network time");
}

// One line a minute in PSRAM (USB console "conso"), to measure what each state costs on battery: the gauge's
// %, the voltage, USB or battery, Wi-Fi on, and what the watch shows.
typedef struct { uint16_t min; int8_t pct; uint8_t st; uint16_t mv; } conso_t;   // st: 1 USB, 2 Wi-Fi, 4 watch face, 8 asleep, 16 talking
#define CONSO_N 2880   // 48 h
static conso_t *s_conso;
static int s_conso_n;
void conso_dump(void)
{
    static const char *const names[4] = {"animation", "watch face", "asleep", "talking"};
    int mins[4][2] = {{0}}, drop[4][2] = {{0}};   // [state][Wi-Fi], on battery
    for (int i = 0; i < s_conso_n; i++) {
        conso_t *c = &s_conso[i];
        ESP_LOGI("conso", "%5u min %3d %% %4u mV %s%s%s%s%s", c->min, c->pct, c->mv, c->st & 1 ? "USB" : "batt",
                 c->st & 2 ? " wifi" : "", c->st & 4 ? " face" : "", c->st & 8 ? " asleep" : "", c->st & 16 ? " talking" : "");
        if (i == 0 || (c->st & 1) || (s_conso[i - 1].st & 1)) continue;
        conso_t *p = &s_conso[i - 1];
        int k = p->st & 16 ? 3 : p->st & 8 ? 2 : p->st & 4 ? 1 : 0, w = (p->st & 2) != 0;
        mins[k][w] += c->min - p->min;
        drop[k][w] += p->pct - c->pct;
    }
    for (int k = 0; k < 4; k++) for (int w = 0; w < 2; w++) if (mins[k][w])
        ESP_LOGI("conso", "on battery, %s, Wi-Fi %s: %d min, %d %% used, %.1f %%/h", names[k], w ? "on" : "off", mins[k][w], drop[k][w],
                 drop[k][w] * 60.0 / mins[k][w]);
}

static uint8_t watch_brightness(bool night);
// every turn of the display loop and the watch face: USB plugged or not, the battery log, the clock chip
static void power_check(void)
{
    static int last = -1;
    static bool loaded;
    if (!loaded) {   // the wrist settings
        loaded = true;
        nvs_handle_t h;
        if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) {
            uint16_t f; uint8_t g;
            if (nvs_get_u16(h, "flick", &f) == ESP_OK && f > 0) motion_set_flick(f);
            if (nvs_get_u8(h, "glance", &g) == ESP_OK && g > 0 && g <= 60) s_glance_s = g;
            nvs_close(h);
        }
    }
    bool batt = !on_usb();
    if (batt != last) {
        last = batt;
        s_on_batt = batt;
        net_set_battery(batt);
        ESP_LOGI(TAG, "%s", batt ? "battery mode: at rest screen and Wi-Fi off, a flick of the wrist shows the time"
                                 : "USB power: Wi-Fi always on, screen at his brightness");
    }
    int64_t now = esp_timer_get_time();
    {   // USB: half brightness after 3 min without use; back to full on a touch, the button, speech, a film
        int64_t use = net_last_activity();
        if (ui_last_touch_us() > use) use = ui_last_touch_us();
        if (s_film_use_t > use) use = s_film_use_t;
        if (net_session_active()) use = now;
        bool dim = !batt && now - use > USB_DIM_S * 1000000LL;
        if (dim != s_usb_dim) {
            s_usb_dim = dim;
            if (!g_sleep) backlight(g_watch ? watch_brightness(false) : bright_now());
            ESP_LOGI(TAG, "USB: screen at %d %%", dim ? 50 : 100 * s_bright / 255);
        }
    }
    // USB console "reglage flick N" / "reglage glance S": applied and kept here (NVS from this task's stack)
    if (g_flick_req > 0 || g_glance_req > 0) {
        nvs_handle_t h;
        if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) {
            if (g_flick_req > 0) { motion_set_flick(g_flick_req); nvs_set_u16(h, "flick", g_flick_req); }
            if (g_glance_req > 0 && g_glance_req <= 60) { s_glance_s = g_glance_req; nvs_set_u8(h, "glance", s_glance_s); }
            nvs_commit(h); nvs_close(h);
        }
        ESP_LOGI(TAG, "settings: flick threshold %d, glance %d s", motion_flick_threshold(), s_glance_s);
        g_flick_req = g_glance_req = -1;
    }
    static int64_t next;
    if (now < next) return;
    next = now + 60000000;
    if (!s_conso) s_conso = heap_caps_calloc(CONSO_N, sizeof(conso_t), MALLOC_CAP_SPIRAM);
    if (s_conso) {
        if (s_conso_n == CONSO_N) { memmove(s_conso, s_conso + CONSO_N / 2, CONSO_N / 2 * sizeof(conso_t)); s_conso_n = CONSO_N / 2; }
        s_conso[s_conso_n++] = (conso_t){.min = now / 60000000, .pct = batt_pct(), .mv = batt_mv(),
            .st = (batt ? 0 : 1) | (net_wifi_on() ? 2 : 0) | (g_watch ? 4 : 0) | (g_sleep ? 8 : 0) | (net_session_active() ? 16 : 0)};
    }
    // the clock chip: set from the network time (SNTP or the relay), then every 6 hours
    static int64_t rtc_next;
    if (g_clock_net && now > rtc_next) { rtc_write(); rtc_next = now + 6 * 3600000000LL; }
}
#else
static void power_check(void) {}
void conso_dump(void) {}
#endif

// ---------------------------------------------------------------- watch mode
// Lapinoo still, with the time over him (clockface.c), redrawn once a minute to spare the battery: no
// animation, Wi-Fi off once the grace after the conversation is over, the microphone not processed, the
// screen dimmer. In the daytime (8:00-22:00) a little story on the hour and a little surprise at a quarter
// past, half past and a quarter to; at night he sleeps at his desk (a darker picture) and nothing plays.
// Left with the top button (and he listens), a tap, an alarm, or a message from the other character.
// Once asked for, it is his resting state: a minute after a conversation he goes back to it, until he is
// told otherwise (mode_montre actif=false) or put to sleep.
static int s_watch_style = CLOCK_HANDS;    // NVS ui/wstyle (hands unless the digits were chosen)
static bool s_watch_home;                  // NVS ui/watch
static uint16_t *s_clock_src, *s_clock_bg; // the picture behind the time (day or night) and its darkened copy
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

// on USB: his brightness (the picture drifts a few pixels every minute, against AMOLED wear); on battery the
// screen is off at rest and a glance shows it at 25 % (the 85B keeps its dimmer face: 40 %, 15 % at night)
static uint8_t watch_brightness(bool night)
{
#if defined(BOARD_06)
    return s_on_batt ? GLANCE_BRIGHT : bright_now();
#else
    int v = bright_now() * (night ? 15 : 40) / 100;
    return v < 14 ? 14 : v;
#endif
}

// the picture behind the time: his office pose by day, asleep at his desk at night (the end of "endort",
// which also plays once when night falls on the watch face)
static void watch_picture(bool night, bool have_sleep)
{
    int kind = night && have_sleep ? 1 : 0;
    if (kind != s_clock_src_kind) {
        s_cur_cat = -2;
        if (s_cats != &s_flash_cats) { use_pack(&s_flash_pack); s_cats = &s_flash_cats; s_key = s_cats->key; }
        if (kind) { play(&s_loops[s_key], false); play(&s_loops[s_endort], true); }   // night falls: he falls asleep
        else if (s_clock_src_kind == 1 && have_sleep) play(&s_loops[s_reveil], true);  // morning: he wakes up
        else play(&s_loops[s_key], false);
        for (int y = 0; y < LCD_H; y++) memcpy(s_clock_src + y * FB_W, s_fb + y * FB_W, LCD_W * 2);
        s_clock_src_kind = kind;
        s_clock_bg_kind = -1;
    }
    int bk = kind * CLOCK_NSTYLES + s_watch_style;
    if (bk != s_clock_bg_kind) {
        // AMOLED: a darker picture draws less; the LCD's backlight does the dimming
#if defined(BOARD_06)
        int dim = s_watch_style == CLOCK_HANDS ? 55 : 75;
#else
        int dim = s_watch_style == CLOCK_HANDS ? 65 : 90;
#endif
        clock_make_bg(s_clock_bg, s_clock_src, FB_W, LCD_W, s_watch_style, kind ? dim * 80 / 100 : dim);
        s_clock_bg_kind = bk;
    }
}

static void watch_draw(const struct tm *lt, bool known)
{
    // a few pixels of drift every minute, so no edge of the time stays lit on the same pixels for ever
    int m = known ? lt->tm_hour * 60 + lt->tm_min : 0;
    int sx = m % 5 - 2, sy = (m / 5) % 5 - 2;
    struct tm t = *lt;
    if (!known) { t.tm_hour = 0; t.tm_min = 0; }
#if defined(BOARD_06)
    clock_draw(s_fb, FB_W, LCD_W, s_clock_bg, &t, s_watch_style, net_lang_en(), sx, sy, s_watch_style == CLOCK_HANDS && known);
    if (known) clock_strip(s_fb, FB_W, LCD_W, BAR_Y, SCREEN_H, &t, net_lang_en(), batt_pct(), pmu_chg() == 1);
    else for (int y = BAR_Y; y < SCREEN_H; y++) memset(s_fb + y * FB_W, 0, LCD_W * 2);
    lcd_push(0, 0, LCD_W, SCREEN_H);
#else
    clock_draw(s_fb, FB_W, LCD_W, s_clock_bg, &t, s_watch_style, net_lang_en(), sx, sy, known);
    lcd_push(0, 0, LCD_W, LCD_H);
#endif
}

static void stories_told_add(int yday);

// the middle of the picture: a long press there opens the watch face, a tap there switches its two faces
static bool at_middle(int x, int y)
{
    x = x * 360 / ANIM_W - 180; y = y * 360 / ANIM_W - 180;   // in 360 px picture coordinates
    return x * x + y * y < 80 * 80;
}
#define LONG_PRESS_MS 1000

// returns when the watch face is left
// the films' day (see the films block in the main loop): the times drawn each morning, and what has played
static int fs_day = -1, fs_fete_min, fs_wx_min, fs_msg_min, fs_send_min;
static bool fs_msg_day, fs_send_day;
static char fs_wx_last[12];
static int64_t fs_wx_last_t, fs_film_t, s_watch_hold;

static void films_new_day(const struct tm *lt)
{
    if (lt->tm_year <= 124 || lt->tm_yday == fs_day) return;
    fs_day = lt->tm_yday;
    fs_fete_min = 9 * 60 + esp_random() % 150;       // 9:00 - 11:30
    fs_wx_min = 8 * 60 + 30 + esp_random() % 120;    // 8:30 - 10:30
    fs_msg_min = 10 * 60 + esp_random() % 570;       // 10:00 - 19:30 (missed while asleep: until 20:30)
    fs_msg_day = esp_random() % 3 != 0;
    fs_send_min = SEND_FROM_MIN + esp_random() % (SEND_TO_MIN - SEND_FROM_MIN);
    fs_send_day = (int)(esp_random() % 100) < SEND_DAY_PCT;
    s_reply_kind = 0;   // (a reply never waits for the next day)
}

// on the watch face (Wi-Fi off): is a film of the day due? Then he leaves the face for it, and comes back to
// it a minute later. Only the films that wait for a time of day: the special day, the morning weather (its
// sky comes with the Wi-Fi), a message, a reply, his own message. A weather change is not seen meanwhile.
static bool films_due(void)
{
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    if (lt.tm_year <= 124 || g_sleep) return false;
    films_new_day(&lt);
    int m = lt.tm_hour * 60 + lt.tm_min;
    int64_t now = esp_timer_get_time();
    bool gap = !fs_film_t || now - fs_film_t > 10 * 60000000LL;
    char pick[8];
    if (g_msg_req[0]) return true;   // USB test
    if (gap && m >= fs_fete_min && m < 21 * 60 + 30 && msg_fete_today(&lt) && !msg_today("fete", &lt)) return true;
    if (gap && m >= fs_wx_min && m < 21 * 60 && !msg_today("wx_n", &lt) && msg_weather_film("pluie")) return true;
    if (gap && fs_msg_day && m >= fs_msg_min && m < 20 * 60 + 30 && !msg_today("msg_n", &lt) && msg_pick(pick, sizeof(pick))) return true;
    if (s_reply_kind && now >= s_reply_at && m < 22 * 60) return true;
    if (gap && fs_send_day && m >= fs_send_min && m < 22 * 60 && msg_has_phone() && !msg_today("send_n", &lt) && !s_on_batt) return true;
    return false;
}

enum { FACE_NONE = 0, FACE_WATCH, FACE_TIMER };

// the watch face; returns what comes next: the stopwatch / timer screen, or Lapinou (FACE_NONE)
// rest: battery, screen off after a minute (not his home)
static int watch_face(bool have_sleep, bool rest)
{
    if (g_watch_style >= 0) { s_watch_style = g_watch_style; g_watch_style = -1; }
    if (!s_clock_src) s_clock_src = heap_caps_aligned_alloc(64, FB_W * LCD_H * 2, MALLOC_CAP_SPIRAM);
    if (!s_clock_bg) s_clock_bg = heap_caps_aligned_alloc(64, FB_W * LCD_H * 2, MALLOC_CAP_SPIRAM);
    if (!s_clock_src || !s_clock_bg) { ESP_LOGE(TAG, "watch mode: no memory"); return FACE_NONE; }
    if (!rest) { s_watch_home = true; watch_save(); }
    ESP_LOGI(TAG, "watch mode (%s)", s_watch_style == CLOCK_HANDS ? "hands" : "digits");
    net_sleep();             // conversation closed; the Wi-Fi goes off after its grace (a message can still come)
    g_wake_req = false;
    g_watch = true;
    audio_aec_pause(true);   // nobody to listen to: the core rests
    ui_tap_t tap;
    while (ui_get_tap(&tap, 0)) {}
    int last_min = -2;
    bool known_was = false;
    // battery: the screen is off at rest; a flick of the wrist shows the time at 25 % for s_glance_s seconds
    // (no Wi-Fi, no story, no film: they wait for a touch or the button, which bring Lapinou back)
    bool lit = true;
    int64_t glance_until = 0;
    motion_flick();   // (an old flick does not count)
    for (;;) {
        esp_task_wdt_reset();
        power_check();
        if (g_wake_req) break;                 // the top button, an alarm, the other character
        {
            int64_t tn = esp_timer_get_time();
            if (s_on_batt && motion_flick()) { if (tn >= glance_until) ESP_LOGI(TAG, "glance: the time for %d s", s_glance_s); glance_until = tn + s_glance_s * 1000000LL; }
            bool want = !s_on_batt || tn < glance_until;
            if (want != lit) {
                lit = want;
                if (lit) { panel_power(true); last_min = -3; }   // drawn below, then lit
                else { backlight(0); panel_power(false); ESP_LOGI(TAG, "battery: screen off"); }
            }
        }
        if (g_tv_req >= 0) break;              // the stopwatch / timer screen (asked by voice, or the timer's end)
        if (ui_get_tap(&tap, 250)) {
            if (!lit) break;                                         // battery, screen off: a touch brings Lapinou
            if (s_on_batt) glance_until = esp_timer_get_time() + s_glance_s * 1000000LL;
            if (!at_middle(tap.x, tap.y) || tap.y >= LCD_H) break;   // a tap elsewhere: back to Lapinou
            s_watch_style = (s_watch_style + 1) % CLOCK_NSTYLES;      // in the middle: the other face
            ESP_LOGI(TAG, "watch face: %s", s_watch_style == CLOCK_HANDS ? "hands" : "digits");
            watch_save();
            last_min = -3;   // redraw now (not a first drawing: the hour's story still plays)
        }
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        bool known = lt.tm_year > 124, night = night_time(&lt);
        if (g_watch_style >= 0) { s_watch_style = g_watch_style; g_watch_style = -1; watch_save(); last_min = -2; }
        if (!lit) continue;
        int cur = known ? lt.tm_min : -1;
        if (cur == last_min && known == known_was) continue;
        bool first = last_min == -2, redraw = last_min == -3;
        static int64_t due_left;   // (a film that could not play: the face waits 15 min before trying again)
        if (!first && !redraw && !s_on_batt && (!due_left || esp_timer_get_time() - due_left > 900000000LL) && films_due()) {
            due_left = esp_timer_get_time();   // a film of the day: he leaves the face for it
            ESP_LOGI(TAG, "watch face: a film is due");
            s_watch_hold = esp_timer_get_time() + 150000000LL;   // 2.5 min for the Wi-Fi, the relay and the film
            net_wake();
            break;
        }
        last_min = cur; known_was = known;
        // daytime, once the face is up: a story on the hour, a surprise on the quarters (not on a low battery)
        if (!first && !redraw && known && !night && !s_on_batt && (batt_pct() < 0 || batt_pct() >= 15 || on_usb())) {
            bool played = false;
            s_story_tapped = false;
            if (lt.tm_min == 0 && story_count() && !s_sfx_on) {
                backlight(bright_now());
                stories_told_add(lt.tm_yday);   // counts in the day's stories: the two a day outside watch mode stay two
                played = play_story();
                audio_aec_pause(true);
            } else if (lt.tm_min % 15 == 0 && s_extra_pack.f) {
                backlight(bright_now());
                s_cur_cat = -2;
                play(&s_loops[s_key], false);
                played = play_extra(false);
            }
            if (s_story_tapped || (played && (g_wake_req || ui_tap_pending()))) break;   // touched: back to Lapinou
            if (played) {   // a story takes minutes: the face shows the time it is now
                now = time(NULL);
                localtime_r(&now, &lt);
                last_min = lt.tm_min;
                night = night_time(&lt);
            }
        }
        if (s_clock_src_kind != (night && have_sleep ? 1 : 0)) backlight(bright_now());   // he falls asleep, or wakes up
        watch_picture(night, have_sleep);
        watch_draw(&lt, known);
        backlight(watch_brightness(night));
        if (first) ESP_LOGI(TAG, "watch face up (%s, %s)", known ? "clock set" : "clock not set yet", night ? "night" : "day");
    }
    g_watch = false;
    panel_power(true);
    audio_aec_pause(false);
    heap_caps_free(s_clock_src); heap_caps_free(s_clock_bg);   // the face's two pictures: memory back for the rest
    s_clock_src = s_clock_bg = NULL;
    s_clock_src_kind = s_clock_bg_kind = -1;
    while (ui_get_tap(&tap, 0)) {}
    if (g_tv_req >= 0 && !net_session_active()) { ESP_LOGI(TAG, "watch mode left for the stopwatch / timer"); return FACE_TIMER; }
    ESP_LOGI(TAG, "watch mode left (%s)", net_session_active() ? "button: talking" : g_ringing ? "alarm" :
             s_watch_hold > esp_timer_get_time() ? "a film" : "tap");
    return FACE_NONE;
}

// ---------------------------------------------------------------- stopwatch and timer screen
// Lapinoo still (darker), the time big in the middle, Start / Pause / Stop / Reset on the diagonals (clockface.c,
// the counting in chrono.c: it runs on without Wi-Fi). A tap in the middle goes to the watch face, the top button
// back to Lapinou (and he listens). Redrawn each second (the stopwatch: each tenth), the digits' band only. Like the watch face, the Wi-Fi
// goes off after its grace; the timer's end brings this screen back from anywhere, ringing.
static void tv_draw(int kind, int pressed, bool full)
{
    int64_t now = esp_timer_get_time();
    timer_view_t v = {.kind = kind, .state = chrono_state(kind), .ms = chrono_ms(kind), .en = net_lang_en(),
                      .pressed = pressed, .blink = (now / 500000) & 1};
    timer_draw(s_fb, FB_W, LCD_W, s_clock_bg, &v);
    if (!full) {
        int y0, y1;
        timer_band(LCD_W, &y0, &y1);
        lcd_push(0, y0, LCD_W, y1);
        return;
    }
#if defined(BOARD_06)
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    if (lt.tm_year > 124) clock_strip(s_fb, FB_W, LCD_W, BAR_Y, SCREEN_H, &lt, net_lang_en(), batt_pct(), pmu_chg() == 1);
    else for (int y = BAR_Y; y < SCREEN_H; y++) memset(s_fb + y * FB_W, 0, LCD_W * 2);
    lcd_push(0, 0, LCD_W, SCREEN_H);
#else
    lcd_push(0, 0, LCD_W, LCD_H);
#endif
}

static int timer_screen(int kind, bool have_sleep)
{
    if (!s_clock_src) s_clock_src = heap_caps_aligned_alloc(64, FB_W * LCD_H * 2, MALLOC_CAP_SPIRAM);
    if (!s_clock_bg) s_clock_bg = heap_caps_aligned_alloc(64, FB_W * LCD_H * 2, MALLOC_CAP_SPIRAM);
    if (!s_clock_src || !s_clock_bg) { ESP_LOGE(TAG, "stopwatch: no memory"); return FACE_NONE; }
    ESP_LOGI(TAG, "%s screen", kind == TV_TIMER ? "timer" : "stopwatch");
    net_sleep();
    g_wake_req = false;
    g_tv_kind = kind;
    g_tv_on = true;
    g_watch = true;          // for the top button, the relay and the Wi-Fi, it is a watch face
    audio_aec_pause(true);
    s_cur_cat = -2;
    if (s_cats != &s_flash_cats) { use_pack(&s_flash_pack); s_cats = &s_flash_cats; s_key = s_cats->key; }
    play(&s_loops[s_key], false);   // his office pose, still
    for (int y = 0; y < LCD_H; y++) memcpy(s_clock_src + y * FB_W, s_fb + y * FB_W, LCD_W * 2);
#if defined(BOARD_06)
    timer_make_bg(s_clock_bg, s_clock_src, FB_W, LCD_W, 50);
#else
    timer_make_bg(s_clock_bg, s_clock_src, FB_W, LCD_W, 60);
#endif
    s_clock_src_kind = s_clock_bg_kind = -1;   // (the watch face makes its own pictures again)
    ui_tap_t tap;
    while (ui_get_tap(&tap, 0)) {}
    int next = FACE_NONE, last_state = -1, pressed = TB_NONE, last_pressed = TB_NONE;
    int64_t last_sec = -1, pressed_until = 0, idle_since = esp_timer_get_time();
    bool last_blink = false, lit = false;
    for (;;) {
        esp_task_wdt_reset();
        power_check();
        if (g_wake_req) break;   // the top button: back to Lapinou, and he listens
        if (g_tv_req >= 0) {     // asked again (by voice, or the timer's end): maybe the other one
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
            int b = tap.y < LCD_H ? timer_hit(LCD_W, tap.x, tap.y) : TB_NONE;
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
            if (!lit) {   // backlight only once the screen is drawn: a bit brighter than the watch face, it is read
                int v = bright_now() * 60 / 100;
                backlight(v < 20 ? 20 : v);
                lit = true;
            }
        }
        // left alone, stopped or paused, for 3 minutes: the watch face (the battery)
        if (now - idle_since > 180000000LL) { ESP_LOGI(TAG, "stopwatch / timer idle: watch face"); next = FACE_WATCH; break; }
    }
    g_tv_on = false;
    g_watch = false;
    audio_aec_pause(false);
    heap_caps_free(s_clock_src); heap_caps_free(s_clock_bg);
    s_clock_src = s_clock_bg = NULL;
    s_clock_src_kind = s_clock_bg_kind = -1;
    while (ui_get_tap(&tap, 0)) {}
    if (next == FACE_NONE) ESP_LOGI(TAG, "stopwatch / timer left (%s)", net_session_active() ? "button: talking" : "tap");
    return next;
}

// back to Lapinou from the watch face or the stopwatch / timer screen
static void faces_leave(void)
{
    backlight(bright_now());
    s_cur_cat = -2;
    if (s_cats != &s_flash_cats) { use_pack(&s_flash_pack); s_cats = &s_flash_cats; s_key = s_cats->key; }
    play(&s_loops[s_key], false);   // back to the rabbit
    bar_refresh(true);
    g_wake_req = false;
    net_wake();                     // Wi-Fi back (a conversation opens with it when the button was pressed)
}

// the watch face and the stopwatch / timer screen, one after the other (no recursion), then back to Lapinou
static void faces(int face, int kind, bool have_sleep, bool rest)
{
    while (face != FACE_NONE) {
        if (face == FACE_WATCH) face = watch_face(have_sleep, rest);
        else {
            if (g_tv_req >= 0) { kind = g_tv_req; g_tv_req = -1; }
            face = timer_screen(kind, have_sleep);
        }
    }
    faces_leave();
}

static void watch_mode(bool have_sleep, bool rest) { faces(FACE_WATCH, 0, have_sleep, rest); }

static void open_sd_pack(const char *path, const char *what, pack_t *pk, cats_t *c, const char *const names[NCAT][2])
{
    FILE *f = sd_mounted() ? fopen(path, "rb") : NULL;
    tdv_hdr_t *h = heap_caps_malloc(sizeof(tdv_hdr_t), MALLOC_CAP_SPIRAM);
    if (f && h && fread(h, sizeof(*h), 1, f) == 1 && !memcmp(h->magic, "TDV1", 4) && h->w == LCD_W && h->tiles_x == TX) {
        tdv_loop_t *gl = heap_caps_malloc(sizeof(tdv_loop_t) * h->nloops, MALLOC_CAP_SPIRAM);
        if (gl && fread(gl, sizeof(tdv_loop_t), h->nloops, f) == h->nloops) {
            *pk = (pack_t){.map = NULL, .hdr = h, .loops = gl, .f = f};
            use_pack(pk);
            map_cats(c, names);
            ESP_LOGI(TAG, "%s scene on the card: %d loops (bravo %s)", what, h->nloops, c->bravo >= 0 ? "yes" : "no");
            if (c->key < 0) pk->f = NULL;
            return;
        }
    }
    ESP_LOGI(TAG, "no %s scene on the card (%s)", what, path);
    if (f) fclose(f);
}

void app_main(void)
{
    // window to reflash over USB if anything below wedges the chip
    for (int i = 3; i > 0; i--) { ESP_LOGI(TAG, "start in %d s", i); vTaskDelay(pdMS_TO_TICKS(1000)); }
    sd_start();   // mount the microSD, and copy /sdcard/lapinoo/avatar.tdv into flash if it differs
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "avatar");
    if (!part) { ESP_LOGE(TAG, "no 'avatar' partition"); return; }
    esp_partition_mmap_handle_t mh;
    const void *map;
    // map only the pack, not the whole partition: the 06's 28 MB partition is bigger than the free MMU window
    uint32_t map_len = part->size;
    {
        tdv_hdr_t h;
        if (esp_partition_read(part, 0, &h, sizeof h) == ESP_OK && !memcmp(h.magic, "TDV1", 4) && h.nloops && h.nloops < 256) {
            uint32_t end = 0;
            for (int i = 0; i < h.nloops; i++) {
                tdv_loop_t L;
                if (esp_partition_read(part, sizeof h + i * sizeof L, &L, sizeof L) != ESP_OK) break;
                if (L.offset + L.size > end) end = L.offset + L.size;
            }
            end = (end + 0xFFFF) & ~0xFFFFu;
            if (end && end < map_len) map_len = end;
        }
    }
    esp_err_t err = esp_partition_mmap(part, 0, map_len, ESP_PARTITION_MMAP_DATA, &map, &mh);
    if (err != ESP_OK) { ESP_LOGE(TAG, "mmap of %" PRIu32 " KB failed: %s", map_len / 1024, esp_err_to_name(err)); return; }
    s_flash_pack = (pack_t){.map = map, .hdr = map, .loops = (const tdv_loop_t *)((const tdv_hdr_t *)map + 1)};
    use_pack(&s_flash_pack);
    if (memcmp(s_hdr->magic, "TDV1", 4) || s_hdr->w != LCD_W || s_hdr->tile != T || s_hdr->tiles_x != TX) {
        ESP_LOGE(TAG, "bad TDV1 header (w %d tile %d tiles_x %d) - flash the .tdv at the avatar partition, or put it on the SD as /lapinoo/avatar.tdv", s_hdr->w, s_hdr->tile, s_hdr->tiles_x);
        return;
    }
    s_loops = (const tdv_loop_t *)(s_hdr + 1);
    ESP_LOGI(TAG, "TDV1: %d loops, partition mapped (%" PRIu32 " KB)", s_hdr->nloops, map_len / 1024);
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
    s_fb = heap_caps_aligned_alloc(64, FB_W * FB_H * 2, MALLOC_CAP_SPIRAM);
    assert(s_fb);
    memset(s_fb, 0, FB_W * FB_H * 2);
    max_tiles = TX * TX;   // room for any frame, including the game pack's key frame
    for (int i = 0; i < 2; i++) {
        s_in[i] = heap_caps_malloc(IN_CAP, MALLOC_CAP_SPIRAM);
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
    batt_init();
#if defined(BOARD_06)
    rtc_init();
#endif
    motion_start();
    ESP_LOGI(TAG, "battery %d mV, %d%%, %d mA", batt_mv(), batt_pct(), batt_ma());
    ui_init();
    vTaskPrioritySet(NULL, 8);   // display loop above audio housekeeping on core 0
    s_jobs = xQueueCreate(2, sizeof(job_t));
    s_done = xQueueCreate(2, sizeof(int));
    xTaskCreatePinnedToCoreWithCaps(decoder_task, "dec", 8192, NULL, 5, NULL, 1, MALLOC_CAP_SPIRAM);   // stack in PSRAM: internal RAM is short (the 06 above all)

    s_key = find_loop("neutre");
    s_endort = find_loop("endort"); s_dodo = find_loop("dodo"); s_reveil = find_loop("reveil");
    bool have_sleep = s_endort >= 0 && s_dodo >= 0 && s_reveil >= 0;
    ESP_LOGI(TAG, "sleep loops %s", have_sleep ? "present" : "missing (dimmed neutral pose instead)");
    // ears while waiting for the answer; idle stays on the light "attente" loop (the heavy ear loop at idle
    // seemed to slow the Wi-Fi link: measured ping 1.7 s with it, 0.1 s without)
    static const char *const flash_names[NCAT][2] = {{"attente", NULL}, {"ecoute", NULL}, {"oreilles", "reflexion"},
                                                     {"parole1", "parole2"}, {"tape", NULL}, {"pointe", NULL}};
    map_cats(&s_flash_cats, flash_names);
    s_cats = &s_flash_cats;
    if (s_key < 0 || find_loop("attente") < 0) { ESP_LOGE(TAG, "pack lacks neutre/attente loops"); return; }
    watch_load();
    // scenes on the card, played from there without copying them into flash
    static const char *const game_names[NCAT][2] = {{"attente", "suspense"}, {"ecoute", NULL}, {"reflexion", NULL},
                                                    {"parole1", "parole2"}, {"reflexion", NULL}, {"reflexion", NULL}};
    // "suspense" (big eyebrows, rattle knocked three times) is a waiting-for-the-answer scene: never while
    // Lapinou works out or says his own answer
    open_sd_pack("/sdcard/lapinoo/jeu.tdv", "game (rattle)", &s_game_pack, &s_game_cats, game_names);
    // story time with a big book (agent's mode_histoire tool)
    static const char *const story_names[NCAT][2] = {{"attente", NULL}, {"ecoute", NULL}, {"tourne", NULL},
                                                     {"parole1", "parole2"}, {"tourne", NULL}, {"tourne", NULL}};
    open_sd_pack("/sdcard/lapinoo/histoire.tdv", "story (book)", &s_story_pack, &s_story_cats, story_names);
    static const char *const set_names[NCAT][2] = {{"attente", NULL}, {"ecoute", NULL}, {"examine", "examine2"},
                                                   {"parole1", "parole2"}, {"triture", "triture2"}, {"examine", "examine2"}};
    open_sd_pack("/sdcard/lapinoo/reglages.tdv", "watch settings (levers and knobs)", &s_set_pack, &s_set_cats, set_names);
    // painter at the easel while Lapinou sends instructions to the picture frames (relay activity "zoe")
    static const char *const zoe_names[NCAT][2] = {{"attente", NULL}, {"ecoute", NULL}, {"peint", "peint2"},
                                                   {"parole1", "parole2"}, {"peint", "peint3"}, {"peint2", "peint3"}};
    open_sd_pack("/sdcard/lapinoo/peintre.tdv", "painter (Zoetropes)", &s_zoe_pack, &s_zoe_cats, zoe_names);
    // extras: entrances at power-on (loops with flag 1: they start on their own picture and end on the
    // neutral pose) and little surprises now and then at rest (sneeze, yawn, butterfly...: plain deltas)
    open_sd_pack("/sdcard/lapinoo/extras.tdv", "extras (entrances, surprises)", &s_extra_pack, &s_extra_cats, game_names);
    use_pack(&s_flash_pack);

    bool entrance = s_extra_pack.f != NULL;
    if (entrance) {   // the entrance starts from black: show it, so the backlight goes on before it plays
        memset(s_fb, 0, FB_ANIM * 2);
        lcd_push(0, 0, LCD_W, LCD_H);
    } else {
        play(&s_loops[s_key], false);   // neutral pose, full screen
    }
    {
        nvs_handle_t h;
        if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) { uint8_t b; if (nvs_get_u8(h, "bright", &b) == ESP_OK && b >= 25) s_bright = b; nvs_close(h); }
    }
    bar_refresh(true);
    backlight(bright_now());        // backlight only once the first frame is on the panel
    sd_bench(s_pack, map_len);   // log SD vs flash read speed (only when a card is mounted)
    net_start();
    xTaskCreatePinnedToCoreWithCaps(sfx_task, "sfx", 4096, NULL, 4, &s_sfx_task, 0, MALLOC_CAP_SPIRAM);
    esp_task_wdt_add(NULL);   // display loop must never block > 5 s: panic with a backtrace instead of freezing
    if (entrance && !play_extra(true)) play(&s_loops[s_key], false);   // an entrance from the card
    int64_t last_log = 0;
    for (unsigned turn = 0;; turn++) {
        ui_tap_t tap;
        power_check();
        int64_t now = esp_timer_get_time(), act = net_last_activity();
        if (ui_last_touch_us() > act) act = ui_last_touch_us();
        if (motion_last_move_us() > act) act = motion_last_move_us();
        {   // watch mode: asked by voice (once his sentence has been spoken), or his resting state again a minute
            // after a conversation or a touch (not after a movement: on the wrist he would never go back)
            static int64_t asked, quiet;
            if (g_watch_home >= 0) { s_watch_home = g_watch_home; g_watch_home = -1; watch_save(); }
            int64_t talk = net_last_activity() > ui_last_touch_us() ? net_last_activity() : ui_last_touch_us();
            if (audio_play_buffered_ms() > 0 || audio_speech_held() || audio_answer_open() || s_sfx_on) quiet = now;
            if (!g_watch_req) asked = 0;
            else if (!asked) asked = now;
            bool go = g_watch_req && !g_ringing && (audio_answer_played() || now - asked > 6000000) && now - quiet > 1200000;
            if (!go && s_watch_home && !g_watch_req && !g_sleep && !g_sleep_req && !g_ringing && !net_session_active() &&
                !net_duo_busy() && !net_portal_active() && !g_game && !g_story && s_cats == &s_flash_cats &&
                now - talk > 60000000 && now - quiet > 60000000 && now > s_watch_hold && now - fs_film_t > 60000000)
                go = true;
            if (go) {
                g_watch_req = false;
                watch_mode(have_sleep, false);
                continue;
            }
            // the stopwatch / timer screen: asked by voice (once his sentence has been spoken), or at once when
            // the timer ends (it rings)
            static int64_t tv_asked;
            if (g_tv_req < 0) tv_asked = 0;
            else if (!tv_asked) tv_asked = now;
            if (g_tv_req >= 0 && !g_sleep && !g_sleep_req &&
                (g_ringing || ((audio_answer_played() || now - tv_asked > 6000000) && now - quiet > 1200000))) {
                int k = g_tv_req;
                g_tv_req = -1;
                tv_asked = 0;
                g_game = g_story = false;
                faces(FACE_TIMER, k, have_sleep, false);
                continue;
            }
        }
        if (g_sleep_req && audio_play_buffered_ms() == 0) {   // asked by voice: sleep once the goodbye has played
            vTaskDelay(pdMS_TO_TICKS(1500));
            g_sleep_req = false;
            g_sleep = true;
            tap.x = tap.y = -1;
        } else if (s_on_batt && !net_session_active() && !g_ringing && !net_portal_active() && !s_sfx_on && audio_play_buffered_ms() == 0 &&
                   now - (ui_last_touch_us() > net_last_activity() ? ui_last_touch_us() : net_last_activity()) > BATT_REST_S * 1000000LL &&
                   now - s_film_use_t > BATT_REST_S * 1000000LL) {
            // battery: a minute without a touch, the button or speech (the wrist moving does not count): screen off,
            // the time on a flick of the wrist
            ESP_LOGI(TAG, "battery: %d s without use, screen off", BATT_REST_S);
            watch_mode(have_sleep, true);
            continue;
        } else if (!net_session_active() && !g_ringing && !net_portal_active() && now - act > AUTO_SLEEP_US && !on_usb()) {
            ESP_LOGI(TAG, "3 min without activity: sleep");
            g_sleep = true;
            tap.x = tap.y = -1;
        } else if (!ui_get_tap(&tap, 0)) tap.x = -2;
        else if (g_ringing) { g_ring_ack = true; continue; }   // a tap stops a ringing alarm, no menu
        if (tap.x >= 0 && !g_sleep) net_user();   // battery: a tap brings the Wi-Fi back for a minute
        bool lamp = false;   // put to sleep by switching the lamp off: the dark room stays on screen
#if defined(BOARD_06)
        if (tap.x != -2 && !g_sleep && tap.y >= TOUCH_BAR_Y) {   // the button bar
            int b = ui_bar_hit(tap.x, tap.y);
            ESP_LOGI(TAG, "bar button %d", b);
            if (b == 1) g_sleep = true;   // Dodo: the sleep below
            else {
                if (b == 0) ui_toggle_mute();
                else if (b == 2) screen_set_brightness(screen_brightness() >= 100 ? 25 : 100);
                else if (b == 3) {   // Wi-Fi: list, add, delete networks
                    ui_hooks_t hk = {.bright_get = screen_brightness, .bright_set = screen_set_brightness,
                                     .batt_pct = batt_pct, .batt_ma = batt_ma, .push = push_all};
                    int r = ui_settings_at(s_fb, FB_W, &hk, UI_START_WIFI);
                    while (ui_get_tap(&tap, 0)) {}
                    if (r == UI_WIFI_NEW) net_portal_new();
                    s_cur_cat = -2;
                    play(&s_loops[s_key], false);   // back to the rabbit
                }
                bar_refresh(true);
                continue;
            }
        }
#endif
        if (tap.x >= 0 && !g_sleep && tap.ms >= LONG_PRESS_MS && tap.y < LCD_H && s_cats == &s_flash_cats &&
            at_middle(tap.x, tap.y)) {   // a long press in the middle: the watch face (a tap there still touches him)
            ESP_LOGI(TAG, "long press: watch mode");
            watch_mode(have_sleep, false);
            continue;
        }
        if (tap.x != -2 && !g_sleep) {
            // a tap on the office picture: what was touched decides (the settings from the laptop, and from
            // anywhere in the other scenes)
            int z = s_cats == &s_flash_cats ? zone_at(tap.x, tap.y) : Z_LAPTOP;
            ESP_LOGI(TAG, "touch (%d,%d): %s", tap.x, tap.y, ZONE_NAMES[z]);
            if (z == Z_NONE) continue;
            if (z == Z_PAINTING) {   // one time in ten, a little story instead of a photo
                if (esp_random() % 10 == 0 && play_story()) continue;
                show_photo();
                continue;
            }
            if (z == Z_LAMP) {
                if (play_named("eteint")) { lamp = true; g_sleep = true; }
                else continue;
            } else if (z != Z_LAPTOP) {
                touch_reaction(z);
                continue;
            } else {
                ui_hooks_t hk = {.bright_get = screen_brightness, .bright_set = screen_set_brightness,
                                 .batt_pct = batt_pct, .batt_ma = batt_ma, .push = push_all};
                int r = ui_settings(s_fb, FB_W, &hk);
                while (ui_get_tap(&tap, 0)) {}
                if (r == UI_SLEEP) g_sleep = true;
                else if (r == UI_POWEROFF) power_off();
                else if (r == UI_WIFI_NEW) net_portal_new();
            }
        }
        if (tap.x != -2) {
            s_cur_cat = -2;
            if (!lamp) play(&s_loops[s_key], false);   // redraw the rabbit
            if (g_sleep) {
                // asleep: no conversation, Wi-Fi off, screen at 10 %, speaker muted unless an alarm is set;
                // falls asleep, breathes a few seconds, then holds the sleeping pose (no redraw) until woken
                // by a shake, the top button, a tap or an alarm
                net_sleep();
                if (s_watch_home) { s_watch_home = false; watch_save(); }   // put to sleep: the watch face is no longer home
                if (s_cats != &s_flash_cats) {   // the sleep loops are in the office scene
                    use_pack(&s_flash_pack); s_cats = &s_flash_cats; s_key = s_cats->key;
                    s_cur_cat = -2; play(&s_loops[s_key], false);
                }
                ESP_LOGI(TAG, "sleep (alarms set: %d)", tools_alarm_count());
                bar_refresh(false);
                while (ui_get_tap(&tap, 200)) {}   // drop the tap that chose Dodo
                g_wake_req = false;
                lcd_brightness(255 * 10 / 100);
                if (!tools_alarm_count()) audio_set_volume(0);
                s_cur_cat = -2;   // no cutting: the sleep poses must match
                bool woken = false;
                if (have_sleep && !lamp) {
                    play(&s_loops[s_endort], true);
                    for (int i = 0; i < 2 && !g_wake_req && !ui_tap_pending(); i++) play(&s_loops[s_dodo], true);
                }
                while (!woken) {   // still image: nothing to draw, the display loop just waits
                    esp_task_wdt_reset();
                    power_check();
                    if (g_wake_req) woken = true;
                    else if (ui_get_tap(&tap, 100)) woken = true;
                }
                while (ui_get_tap(&tap, 0)) { if (g_ringing) g_ring_ack = true; }
                g_sleep = false; g_wake_req = false;
                ESP_LOGI(TAG, "wake");
                bar_refresh(false);
                net_wake();   // Wi-Fi joins the strongest access point while the rabbit wakes up
                lcd_brightness(bright_now());
                ui_set_level(ui_level(), false);
                if (!lamp) sfx_play("reveil");   // birdsong, when the card has it
                if (lamp) { if (!play_named("rallume")) play(&s_loops[s_key], false); }   // lamp back on
                else if (have_sleep) play(&s_loops[s_reveil], true);
            }
            continue;
        }
        {   // scenes: game (agent's mode_jeu tool) or watch settings (a watch tool ran, kept while the answer is spoken);
            // switching is a full redraw of the other pack's key frame
            int64_t now = esp_timer_get_time();
            static int64_t set_until;
            if (g_settings_t && now - g_settings_t < 6000000) set_until = now + 3000000;
            if (s_cats == &s_set_cats && (g_link_state == LINK_SPEAKING || g_link_state == LINK_THINKING)) set_until = now + 3000000;
            if (!net_session_active()) set_until = 0;
            static int64_t zoe_until;
            if (g_zoe_t && now - g_zoe_t < 6000000) zoe_until = now + 3000000;
            if (s_cats == &s_zoe_cats && (g_link_state == LINK_SPEAKING || g_link_state == LINK_THINKING)) zoe_until = now + 3000000;
            if (!net_session_active()) zoe_until = 0;
            cats_t *want = g_story && s_story_pack.f ? &s_story_cats : g_game && s_game_pack.f ? &s_game_cats : now < zoe_until && s_zoe_pack.f ? &s_zoe_cats :
                           now < set_until && s_set_pack.f ? &s_set_cats : &s_flash_cats;
            if (want != s_cats) {
                ESP_LOGI(TAG, "scene: %s", want == &s_game_cats ? "game (rattle, from the card)" :
                                           want == &s_set_cats ? "watch settings (from the card)" :
                                           want == &s_zoe_cats ? "painter (from the card)" :
                                           want == &s_story_cats ? "story (from the card)" : "office");
                s_cur_cat = -2;
                // leaving a card scene for the office: its "sortie" transition ends on the office pose
                const pack_t *old = scene_pack(s_cats);
                int out = want == &s_flash_cats && old != &s_flash_pack ? find_loop("sortie") : -1;
                s_cut_on_voice = true; s_cut_after = esp_timer_get_time();   // a transition gives way to his voice
                bool landed = out >= 0 && play(&s_loops[out], true);
                use_pack(scene_pack(want));
                s_cats = want;
                s_key = s_cats->key;
                // entering a card scene from the office: its "entree" transition ends on its own pose
                int in = old == &s_flash_pack ? find_loop("entree") : -1;
                int in2 = in >= 0 ? find_loop("entree2") : -1;   // a gag variant now and then (book upside down...)
                if (in2 >= 0 && esp_random() % 3 == 0) in = in2;
                if (in >= 0) landed = play(&s_loops[in], true);
                else if (want != &s_flash_cats) landed = false;
                s_cut_on_voice = false;
                if (!landed) play(&s_loops[s_key], false);
            }
        }
        {   // a show the agent asked for, once its sentence has been spoken
            static int64_t quiet_since, asked, spoke;
            int64_t now = esp_timer_get_time();
            // the weather: he mimes it while its answer comes in, and gives way to his voice; a mime cut
            // short (a quick answer) plays again once he has spoken
            if (g_show[0] && g_show_early && audio_speech_held() && audio_speech_held_ms() > 400) {
                char nm[12];
                snprintf(nm, sizeof(nm), "%s", g_show);
                g_show_early = false;
                s_cut_on_voice = true; s_cut_after = now;
                int64_t t0 = now;
                bool shown = play_show(nm);
                s_cut_on_voice = false;
                if (shown && esp_timer_get_time() - t0 > 1500000) { g_show[0] = 0; continue; }
                if (shown) play(&s_loops[s_key], false);
            }
            if (!g_show[0]) asked = spoke = 0;
            else if (!asked || audio_speech_held()) asked = now;   // the answer is still coming: its show waits for it
            bool talking = audio_play_buffered_ms() > 0 && !audio_speech_held() && !s_sfx_on;   // the link state may lag on weak Wi-Fi: trust the speaker
            if (asked && talking) spoke = now;
            if (!g_show[0] || talking) quiet_since = now;
            // after the announcement has been spoken (or 5 s without one)
            if (g_show[0] && now - quiet_since > 800000 && (spoke || now - asked > 6000000)) {
                char nm[12];
                snprintf(nm, sizeof(nm), "%s", g_show);
                g_show[0] = 0;
                if (play_show(nm)) continue;
            }
        }
        if (g_phone) {   // he answers a message on his smartphone
            // (he writes first; or the old answer to a message, without the put-down film)
            if (net_session_active() && !g_sleep && msg_has_phone() && (s_sending || s_answering)) {
                bool sent = s_sending;
                play_phone();
                s_sending = s_answering = false;
                if (sent) net_end_session("message sent");   // he has said "Sent!": no conversation after it
                continue;
            }
            if (!((s_sending || s_answering) && !g_sleep && esp_timer_get_time() - s_send_t < 15000000LL))
                g_phone = s_sending = s_answering = false;   // (the conversation opening)
        }
        {   // close the story book once the story has been told (quiet for 2.5 s)
            static int64_t quiet, asked;
            static bool spoke;
            int64_t now = esp_timer_get_time();
            if (!g_story_close) { asked = 0; spoke = false; }
            else if (!asked) asked = now;
            if (g_story_close && audio_play_buffered_ms() > 0) spoke = true;
            if (!g_story_close || audio_play_buffered_ms() > 0) quiet = now;
            else if ((spoke && now - quiet > 2500000) || now - asked > 20000000) { g_story = false; g_story_close = false; }
        }
        if (g_ringing && !g_sleep && audio_play_buffered_ms() == 0 && !audio_answer_open() && play_show_ex("alarme", false)) continue;   // (after his sentence)   // a timer or alarm rings: the bell
        {   // midnight on New Year's Eve: confetti, whatever the hour
            static bool done;
            time_t t = time(NULL);
            struct tm lt;
            localtime_r(&t, &lt);
            if (lt.tm_year + 1900 == PARTY_YEAR && lt.tm_mon == 0 && lt.tm_mday == 1 && lt.tm_hour == 0 && lt.tm_min == 0 && !done && !g_sleep &&
                !net_session_active()) {
                done = true;
                if (play_show("nouvelan")) continue;
            }
        }
        audio_set_hold_lead_s(g_game ? 4 : 6);   // in a game the turns are short: a shorter wait before he speaks
        int c = wanted_cat();
        {   // a game turn being worked out: a soft thinking tune once, instead of silence (the mic is off
            // while an answer is held; it plays under the voice and fades as soon as the voice starts)
            static int64_t since;
            static bool played;
            if (s_reacted) { played = true; s_reacted = false; }   // after a bravo or a pout: their sound is enough
            int64_t now = esp_timer_get_time();
            if (c != CAT_THINK || !g_game) { since = 0; played = false; }
            else if (!since) since = now;
            else if (!played && now - since > 1200000 && !s_sfx_on && !g_bravo && !g_rate) { played = true; sfx_play_ex("reflech", true); }
        }
        {   // no Wi-Fi: "Je ne peux pas me connecter à Internet. Tu dois configurer mon Wi-Fi.", then the bubble
            static int64_t asked;
            int64_t now = esp_timer_get_time();
            if (!net_portal_wants_phrase()) asked = 0;
            else if (!asked) {
                asked = now;
                s_next_voice = true;
                sfx_play_ex(net_lang_en() ? "venet" : "vfnet", true);
            } else if ((!s_sfx_on && now - asked > 500000) || now - asked > 8000000) net_portal_bubble();
        }
        {   // his recorded phrases fill the waits: after a quiz reaction, and when an answer is slow to come
            // (the agent searching the web, a slow Wi-Fi): once per wait, and never over his voice
            static int64_t wait_since, said_t;
            static bool filled;
            int64_t now = esp_timer_get_time();
            int64_t heard = audio_voice_out_us();
            bool voice_now = heard && now - heard < 700000;
            bool waiting = net_session_active() && !voice_now && !g_ringing && !audio_answer_played() &&
                           (audio_speech_held() || g_link_state == LINK_THINKING ||
                            (g_link_state == LINK_SPEAKING && audio_play_buffered_ms() == 0 && audio_answer_open()));
            if (!waiting) { wait_since = 0; filled = false; if (voice_now && !s_sfx_voice) s_react_phrase = 0; }
            else if (!wait_since) wait_since = now;
            if (waiting && !s_sfx_on && s_react_phrase) {
                phrase_play(s_react_phrase);
                s_react_phrase = 0; filled = true; said_t = now;
            } else if (waiting && !filled && !s_sfx_on && !g_show[0] && now - wait_since > 3000000 && now - said_t > 4000000) {   // (a mime fills it already)
                phrase_play('w');
                filled = true; said_t = now;
            }
        }
        if (g_conte_req) { g_conte_req = false; if (!g_sleep && play_story()) continue; }
        {   // two little stories a day, at random times (one between 9:00 and 15:00, one between 15:00 and 21:00);
            // missed while he sleeps, a story is told the next time he is awake and idle, until 21:30
            static int day = -1, told, slot_min[2];
            time_t t = time(NULL);
            struct tm lt;
            localtime_r(&t, &lt);
            if (lt.tm_year > 124 && story_count()) {
                if (lt.tm_yday != day) {
                    day = lt.tm_yday;
                    told = story_day_load(day);
                    slot_min[0] = 9 * 60 + esp_random() % 360;
                    slot_min[1] = 15 * 60 + esp_random() % 360;
                }
                int m = lt.tm_hour * 60 + lt.tm_min;
                told = story_day_load(day);   // (the watch face's stories count too)
                if (told < 2 && m >= slot_min[told] && m < 21 * 60 + 30 && c == CAT_IDLE && s_cats == &s_flash_cats &&
                    !net_session_active() && !net_duo_busy() && !g_sleep && !g_game && !g_story && !g_ringing && !s_sfx_on &&
                    audio_play_buffered_ms() == 0) {
                    told++;
                    story_day_save(day, told);
                    if (play_story()) continue;
                }
            }
        }
        {   // films from msg/: the special day's film, the weather now (in the morning, when it changes, and after
            // he has given the weather), and on two days in three a video message from Yeeti or Bobaar
            time_t t = time(NULL);
            struct tm lt;
            localtime_r(&t, &lt);
            int64_t now = esp_timer_get_time();
            bool known = lt.tm_year > 124;
            films_new_day(&lt);
            int m = lt.tm_hour * 60 + lt.tm_min;
            bool idle = known && c == CAT_IDLE && s_cats == &s_flash_cats && !net_session_active() && !net_duo_busy() && !g_sleep &&
                        !g_game && !g_story && !g_ringing && !s_sfx_on && audio_play_buffered_ms() == 0;
            bool gap = !fs_film_t || now - fs_film_t > 10 * 60000000LL;   // never two films in a row
            const char *code;
            char pick[8];
            if (g_msg_req[0] && !g_sleep && !net_session_active()) {   // USB tests
                char req[32];
                snprintf(req, sizeof(req), "%s", g_msg_req);
                g_msg_req[0] = 0;
                if (!strncmp(req, "ciel ", 5)) msg_set_weather(req + 5);
                else if (!strncmp(req, "envoi ", 6)) { if (send_message(req[6])) { fs_film_t = now; continue; } }
                else if (!strcmp(req, "reponse")) { if (s_reply_kind) s_reply_at = now; }
                else if (!strncmp(req, "film ", 5)) { if (play_film(req + 5)) continue; }
                else if (req[3] == ' ' ? play_message(req + 4) : (msg_pick(pick, sizeof(pick)) && play_message(pick))) { fs_film_t = now; continue; }
            } else if (idle && known) {
                const char *sky = msg_weather_now(), *wx = msg_weather_film(sky);
                int wx_n = msg_today("wx_n", &lt);
                if (gap && m >= fs_fete_min && m < 21 * 60 + 30 && (code = msg_fete_today(&lt)) && !msg_today("fete", &lt)) {
                    msg_today_add("fete", &lt);
                    fs_film_t = now;
                    if (play_film(code)) continue;
                } else if (g_meteo_told[0] && now - g_meteo_told_t < 180000000LL && m >= 8 * 60 && m < 21 * 60 + 30 &&
                           net_last_activity() > g_meteo_told_t) {   // he has just given the weather: its film, once
                    code = msg_weather_film(g_meteo_told);
                    snprintf(fs_wx_last, sizeof(fs_wx_last), "%s", g_meteo_told);
                    g_meteo_told[0] = 0;
                    if (code) {
                        fs_wx_last_t = fs_film_t = now;
                        msg_today_add("wx_n", &lt);
                        if (play_film(code)) continue;
                    }
                } else if (gap && wx && m >= fs_wx_min && m < 21 * 60 && wx_n < 3 &&
                           (!wx_n || (strcmp(sky, fs_wx_last) && now - fs_wx_last_t > 3 * 3600000000LL))) {
                    snprintf(fs_wx_last, sizeof(fs_wx_last), "%s", sky);
                    fs_wx_last_t = fs_film_t = now;
                    msg_today_add("wx_n", &lt);
                    if (play_film(wx)) continue;
                } else if (gap && fs_msg_day && m >= fs_msg_min && m < 20 * 60 + 30 && (net_online() || s_on_batt) && !msg_today("msg_n", &lt) &&
                           msg_pick(pick, sizeof(pick))) {
                    msg_today_add("msg_n", &lt);
                    fs_film_t = now;
                    if (play_message(pick)) continue;
                } else if (s_reply_kind && now >= s_reply_at && m < 22 * 60 && (net_online() || s_on_batt)) {   // his friend answers
                    s_reply_kind = 0;
                    fs_film_t = now;
                    if (play_message(s_reply_code)) continue;
                } else if (gap && fs_send_day && m >= fs_send_min && m < 22 * 60 && net_online() && !s_on_batt && msg_has_phone() &&
                           !msg_today("send_n", &lt)) {   // he writes first
                    msg_today_add("send_n", &lt);
                    if (send_message(esp_random() % 2 ? 'y' : 'b')) { fs_film_t = now; continue; }
                }
            }
        }
        {   // now and then at rest, a little surprise from the card
            // on USB-C: every 1 to 3 min, for ever; on battery: one or two in the 3 min before sleeping
            static int64_t next_surprise, seen_act;
            static int since_act;
            int64_t now = esp_timer_get_time(), act = net_last_activity();
            if (ui_last_touch_us() > act) act = ui_last_touch_us();
            if (motion_last_move_us() > act) act = motion_last_move_us();
            bool usb = on_usb();
            if (act != seen_act) {   // someone was there: start again
                seen_act = act; since_act = 0;
                int64_t first = act + (usb ? 60 : 40 + esp_random() % 20) * 1000000LL;
                if (!next_surprise || next_surprise > first || !usb) next_surprise = first;
            }
            if (c == CAT_IDLE && s_cats == &s_flash_cats && !net_session_active() && !net_duo_busy() && !g_sleep && !g_game && !g_story &&
                !g_ringing && !s_sfx_on && audio_play_buffered_ms() == 0 && now > next_surprise &&
                (usb || since_act < 2)) {
                since_act++;
                next_surprise = now + (usb ? 60 + esp_random() % 120 : 55 + esp_random() % 25) * 1000000LL;
                if (esp_random() % 4 == 0) {   // sometimes a little tune instead (mus1..mus6)
                    char m[8];
                    // mus6 is his carrot song, sung in French: not when the household speaks English
                    snprintf(m, sizeof(m), "mus%u", (unsigned)(1 + esp_random() % (net_lang_en() ? 5 : 6)));
                    sfx_play(m);
                } else if (play_extra(false)) continue;
            }
        }
        {   // how far the mouth is from the voice (USB log "sync:")
            static int last_c = -1;
            if ((c == CAT_SPEAK) != (last_c == CAT_SPEAK))
                ESP_LOGI(TAG, "sync: mouth %s at %lld ms (voice last out %lld ms before)", c == CAT_SPEAK ? "on" : "off",
                         esp_timer_get_time() / 1000, (esp_timer_get_time() - audio_voice_out_us()) / 1000);
            last_c = c;
        }
        bar_refresh(false);   // (the volume or the brightness may have been changed by voice, the Wi-Fi may have dropped)
        s_cur_cat = c;
        int li = s_cats->loop_of[c][turn % s_cats->nloop_of[c]];
        if (g_bravo || g_rate) {   // a quiz answer: its little sound starts with the animation
            sfx_stop();
            sfx_play_ex(g_bravo ? "bravo" : "rate", true);
            s_reacted = true;
            s_react_phrase = g_bravo ? 'b' : 'r';   // "Bravo !" / "Raté !" once the animation is over
        }
        if (g_bravo) {
            g_bravo = false;
            int b = s_cats->bravo2 >= 0 && esp_random() % 2 ? s_cats->bravo2 : s_cats->bravo;
            if (b >= 0) { li = b; s_cur_cat = -2; }
        }
        if (g_rate) { g_rate = false; if (s_cats->rate >= 0) { li = s_cats->rate; s_cur_cat = -2; } }
        bool react = s_cur_cat == -2;   // a bravo or a pout: gives way to his voice if it comes during it
        if (react) { s_cut_on_voice = true; s_cut_after = esp_timer_get_time(); }
        bool whole = play(&s_loops[li], true);
        s_cut_on_voice = false;
        if (!whole) {
            // cut mid-loop: the screen is not on the neutral pose, redraw it before the next delta loop
            s_cur_cat = -2;   // keep the short log, no cutting during the key frame
            play(&s_loops[s_key], false);
        }
        if (esp_timer_get_time() - last_log > 30000000) {
            last_log = esp_timer_get_time();
            ESP_LOGI(TAG, "link %d | heap internal %u KB (min %u KB), PSRAM %u KB | battery %d mV %d%% %d mA", g_link_state,
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), batt_mv(), batt_pct(), batt_ma());
        }
    }
}
