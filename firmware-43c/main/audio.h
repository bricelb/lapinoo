#pragma once
#include <stdint.h>
#include <stdbool.h>
typedef void (*audio_frame_cb_t)(const int16_t *pcm, int samples);   // 20 ms clean mono 16 kHz
void audio_start(void);
void audio_set_frame_cb(audio_frame_cb_t cb);
int audio_play_write(const void *pcm, int bytes);   // mono PCM16 16 kHz
void audio_play_flush(void);
int audio_play_buffered_ms(void);
int64_t audio_last_in_us(void);   // when speech last reached the ring (0 after a local sound)
void audio_cue(bool open);
void audio_set_volume(int vol);   // 0 = mute
void audio_melody(void);   // alarm / timer ring
