#pragma once
#include <stddef.h>
#include <stdbool.h>
// microSD (4-bit SDMMC) on the 1.85B. FAT32 card, files under /sdcard/lapinoo/.
void sd_start(void);                          // mount; if /sdcard/lapinoo/avatar.tdv differs from the "avatar" partition, copy it in
bool sd_mounted(void);
void sd_bench(const void *flash_map, size_t flash_len);   // log SD and flash read speeds
