// microSD on the Waveshare ESP32-S3-Touch-LCD-1.85B: SDMMC 4-bit, CLK 15, CMD 14, D0 16, D1 17, D2 12, D3 13.
// At boot: if /sdcard/lapinoo/avatar.tdv exists and is not what the "avatar" flash partition holds, copy it in.
// So a new animation pack only needs a file copy onto the card, no USB flashing.

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "driver/gpio.h"
#include "board.h"
#include "sdcard.h"

static const char *TAG = "sd";
#define MOUNT "/sdcard"
#define PACK MOUNT "/lapinoo/avatar.tdv"
#define CHUNK (64 * 1024)

static sdmmc_card_t *s_card;
bool sd_mounted(void) { return s_card != NULL; }

static void sync_pack(void)
{
    struct stat st;
    if (stat(PACK, &st) != 0) { ESP_LOGI(TAG, "no %s on the card", PACK); return; }
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "avatar");
    if (!part) return;
    if ((size_t)st.st_size > part->size || st.st_size < 16) { ESP_LOGE(TAG, "%s: %ld bytes, partition holds %lu", PACK, (long)st.st_size, (unsigned long)part->size); return; }
    FILE *f = fopen(PACK, "rb");
    if (!f) return;
    uint8_t *a = heap_caps_malloc(CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA), *b = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    if (!a || !b) { fclose(f); free(a); free(b); return; }
    // compare, chunk by chunk
    int64_t t0 = esp_timer_get_time();
    size_t off = 0;
    bool same = true;
    while (off < (size_t)st.st_size) {
        size_t n = fread(a, 1, CHUNK, f);
        if (!n) break;
        if (esp_partition_read(part, off, b, n) != ESP_OK || memcmp(a, b, n)) { same = false; break; }
        off += n;
    }
    if (same) {
        ESP_LOGI(TAG, "flash already holds %s (%ld KB, checked in %lld ms)", PACK, (long)st.st_size / 1024, (esp_timer_get_time() - t0) / 1000);
        goto done;
    }
    ESP_LOGW(TAG, "%s differs from flash at %u KB: copying %ld KB into the avatar partition", PACK, (unsigned)(off / 1024), (long)st.st_size / 1024);
    t0 = esp_timer_get_time();
    size_t er = ((size_t)st.st_size + 4095) & ~4095u;
    if (esp_partition_erase_range(part, 0, er) != ESP_OK) { ESP_LOGE(TAG, "erase failed"); goto done; }
    int64_t t1 = esp_timer_get_time();
    fseek(f, 0, SEEK_SET);
    off = 0;
    while (off < (size_t)st.st_size) {
        size_t n = fread(a, 1, CHUNK, f);
        if (!n) break;
        if (esp_partition_write(part, off, a, n) != ESP_OK) { ESP_LOGE(TAG, "write failed at %u", (unsigned)off); goto done; }
        off += n;
        vTaskDelay(1);
    }
    int64_t t2 = esp_timer_get_time();
    ESP_LOGI(TAG, "copied %u KB: erase %lld ms, read SD + write flash %lld ms (%.0f KB/s)", (unsigned)(off / 1024),
             (t1 - t0) / 1000, (t2 - t1) / 1000, off / 1024.0 / ((t2 - t1) / 1e6));
done:
    fclose(f); free(a); free(b);
}

void sd_start(void)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;   // 40 MHz
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
#if defined(BOARD_06)
    slot.width = 1;   // the 2.06 wires the card for 1 bit: CLK 2, CMD 1, D0 3 (D3/CS on 17, held high)
    slot.clk = 2; slot.cmd = 1; slot.d0 = 3;
    gpio_set_direction(17, GPIO_MODE_OUTPUT); gpio_set_level(17, 1);
#else
    slot.width = 4;
    slot.clk = 15; slot.cmd = 14; slot.d0 = 16; slot.d1 = 17; slot.d2 = 12; slot.d3 = 13;
#endif
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    esp_vfs_fat_sdmmc_mount_config_t mc = {.format_if_mount_failed = false, .max_files = 8, .allocation_unit_size = 16 * 1024};
    esp_err_t err = esp_vfs_fat_sdmmc_mount(MOUNT, &host, &slot, &mc, &s_card);
    if (err != ESP_OK) {
        s_card = NULL;
        ESP_LOGI(TAG, "no microSD (%s)", esp_err_to_name(err));
        sdmmc_host_deinit();
        return;
    }
    ESP_LOGI(TAG, "microSD %s, %llu MB, %d-bit %d kHz", s_card->cid.name,
             (unsigned long long)s_card->csd.capacity * s_card->csd.sector_size / (1024 * 1024),
             slot.width, s_card->real_freq_khz);
    sync_pack();
}

#define BENCH_CHUNK (16 * 1024)   // internal DMA RAM: 64 KB is more than the 06 has in one block
void sd_bench(const void *flash_map, size_t flash_len)
{
    if (!s_card) return;
    struct stat st;
    const char *path = PACK;   // the pack copy, else a scene pack: whichever the card holds
    if (stat(path, &st) != 0) { path = MOUNT "/lapinoo/jeu.tdv"; if (stat(path, &st) != 0) return; }
    uint8_t *buf = heap_caps_malloc(BENCH_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    uint8_t *pb = heap_caps_malloc(BENCH_CHUNK, MALLOC_CAP_SPIRAM);
    FILE *f = fopen(path, "rb");
    if (!buf || !pb || !f) { ESP_LOGW(TAG, "bench: no memory"); if (f) fclose(f); free(buf); free(pb); return; }
    // 1) sequential read, 64 KB chunks
    int64_t t0 = esp_timer_get_time();
    size_t tot = 0, n;
    while ((n = fread(buf, 1, BENCH_CHUNK, f)) > 0) tot += n;
    int64_t seq = esp_timer_get_time() - t0;
    // 2) frame-sized random reads (8 KB at scattered offsets), the access pattern of playing loops straight from the card
    int64_t mx = 0, sum = 0;
    const int R = 200;
    for (int i = 0; i < R; i++) {
        long o = (long)((uint64_t)i * 7919 * 4096 % (uint64_t)(st.st_size > 8192 ? st.st_size - 8192 : 1));
        int64_t a = esp_timer_get_time();
        fseek(f, o, SEEK_SET);
        fread(buf, 1, 8192, f);
        int64_t d = esp_timer_get_time() - a;
        sum += d; if (d > mx) mx = d;
    }
    fclose(f);
    // 3) same volume from the memory-mapped flash partition (what the player does today)
    size_t fl = tot < flash_len ? tot : flash_len;
    t0 = esp_timer_get_time();
    for (size_t o = 0; o < fl; o += BENCH_CHUNK) memcpy(pb, (const uint8_t *)flash_map + o, fl - o < BENCH_CHUNK ? fl - o : BENCH_CHUNK);
    int64_t fla = esp_timer_get_time() - t0;
    ESP_LOGI(TAG, "bench: SD sequential %.2f MB/s (%u KB in %lld ms) | SD 8 KB random read avg %.2f ms max %.2f ms | flash mmap %.2f MB/s",
             tot / 1048576.0 / (seq / 1e6), (unsigned)(tot / 1024), seq / 1000, sum / 1000.0 / R, mx / 1000.0,
             fl / 1048576.0 / (fla / 1e6));
    free(buf); free(pb);
}
