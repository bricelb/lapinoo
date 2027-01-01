// Which Waveshare board this build is for. Default: ESP32-S3-Touch-LCD-1.85B ("85B", round 360 x 360 LCD).
// Build with -DLAPINOO_BOARD=06 for the ESP32-S3-Touch-AMOLED-2.06 ("06", 410 x 502 AMOLED): the top 410 x 410
// square shows the animation (the same round picture as on the 85B, at 410 px, on black), the bottom of the
// screen holds a bar of four buttons (mute, sleep, brightness, Wi-Fi).
#pragma once

#if defined(BOARD_06)
#define BOARD_NAME   "06"
#define ANIM_W       410          // animation square (TDV1 packs are 410 px)
#define SCREEN_H     502          // panel height
#define BAR_Y        416          // the button bar is drawn from here (the last tile row of the animation ends at 416)
#define TOUCH_BAR_Y  410          // taps below this line are for the bar
#else
#define BOARD_NAME   "85B"
#define ANIM_W       360
#define SCREEN_H     360
#endif
