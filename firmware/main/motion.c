// QMI8658 IMU (0x6B, or 0x6A) on the shared I2C bus opened by the codec init. Only the accelerometer is used,
// at a low rate: a change of orientation or a shake marks "moved", and 3 s without change marks "settled".
#include <math.h>
#include "motion.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "codec_init.h"

static const char *TAG = "motion";
static i2c_master_dev_handle_t s_imu;
static volatile bool s_settled_evt, s_shake_evt;
static volatile int64_t s_last_move;
// a flick of the wrist (turning it to read the time): a change of at least s_flick in 200 ms (8192 per g, summed
// over the three axes; a slow turn changes ~2000-3000, a brisk one 5000 and more). USB console "reglage flick N".
#define FLICK_DEFAULT 4500
static volatile int s_flick = FLICK_DEFAULT;
static volatile bool s_flick_evt;
void motion_set_flick(int v) { if (v >= 500 && v <= 30000) s_flick = v; }
int motion_flick_threshold(void) { return s_flick; }
bool motion_flick(void) { if (!s_flick_evt) return false; s_flick_evt = false; return true; }

static esp_err_t wr(uint8_t reg, uint8_t v)
{
    uint8_t b[2] = {reg, v};
    return i2c_master_transmit(s_imu, b, 2, 50);
}

static void motion_task(void *arg)
{
    float px = 0, py = 0, pz = 0;
    bool moving = false, have = false;
    int64_t last_move = 0;
    int64_t hits[3] = {0};   // times of the last 3 strong jolts: 3 within 1.5 s = a shake
    int nh = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(200));
        uint8_t reg = 0x35, d[6];   // AX_L .. AZ_H
        if (i2c_master_transmit_receive(s_imu, &reg, 1, d, 6, 50) != ESP_OK) continue;
        float x = (int16_t)(d[0] | d[1] << 8), y = (int16_t)(d[2] | d[3] << 8), z = (int16_t)(d[4] | d[5] << 8);
        float dv = fabsf(x - px) + fabsf(y - py) + fabsf(z - pz);   // ±4 g: 8192 LSB per g
        px = x; py = y; pz = z;
        if (!have) { have = true; continue; }
        int64_t now = esp_timer_get_time();
        if (dv >= s_flick) s_flick_evt = true;
        if (dv > 2500) ESP_LOGD(TAG, "jolt %d (flick from %d)", (int)dv, s_flick);
        if (dv > 6000) {   // ~0.7 g jolt
            hits[nh++ % 3] = now;
            int64_t oldest = hits[nh % 3];
            if (nh >= 3 && now - oldest < 1500000) { s_shake_evt = true; nh = 0; ESP_LOGI(TAG, "shaken"); }
        }
        if (dv > 1500) {   // ~0.18 g change in 200 ms
            if (!moving) ESP_LOGI(TAG, "moving");
            moving = true;
            last_move = now;
            s_last_move = now;
        } else if (moving && now - last_move > 3000000) {
            moving = false;
            s_settled_evt = true;
            ESP_LOGI(TAG, "settled");
        }
    }
}

void motion_start(void)
{
    i2c_master_bus_handle_t bus = get_i2c_bus_handle(0);
    if (!bus) return;
    const uint8_t addrs[] = {0x6B, 0x6A};
    for (int i = 0; i < 2 && !s_imu; i++) {
        i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addrs[i], .scl_speed_hz = 400000};
        if (i2c_master_bus_add_device(bus, &dc, &s_imu) != ESP_OK) { s_imu = NULL; continue; }
        uint8_t reg = 0x00, id = 0;
        if (i2c_master_transmit_receive(s_imu, &reg, 1, &id, 1, 50) != ESP_OK || id != 0x05) {
            i2c_master_bus_rm_device(s_imu);
            s_imu = NULL;
        }
    }
    if (!s_imu) { ESP_LOGW(TAG, "QMI8658 not found"); return; }
    wr(0x02, 0x40);   // CTRL1: register address auto-increment
    wr(0x03, 0x18);   // CTRL2: accel ±4 g, 62.5 Hz
    wr(0x08, 0x01);   // CTRL7: accel on, gyro off
    ESP_LOGI(TAG, "QMI8658 ready");
    xTaskCreatePinnedToCoreWithCaps(motion_task, "motion", 3072, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM);
}

bool motion_moved_and_settled(void)
{
    if (!s_settled_evt) return false;
    s_settled_evt = false;
    return true;
}

bool motion_shaken(void)
{
    if (!s_shake_evt) return false;
    s_shake_evt = false;
    return true;
}

int64_t motion_last_move_us(void) { return s_last_move; }
