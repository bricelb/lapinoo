#pragma once
// Lapinoo's little stories: short sound films read from the card, /sdcard/lapinoo/contes/cNN.mjp + cNN.pcm
// (tools/encode_story.py). The .mjp holds baseline JPEG frames at the size of the board's animation area.
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    uint16_t *fb;        // RGB565 big endian framebuffer
    int stride;          // framebuffer row length in pixels
    int size;            // animation area: size x size at (0,0); the film must have that size
    void (*push)(int x0, int y0, int x1, int y1);   // send fb rect [x0,x1) x [y0,y1) to the screen, wait until sent
    bool (*stop)(void);  // polled every frame: true ends the story early (a tap, a conversation...)
} story_io_t;

int story_count(void);                          // stories on the card (scanned once; 0 without a card)
bool story_play(const story_io_t *io, int k);   // k < 0: a random one (not the last played); false if none played
