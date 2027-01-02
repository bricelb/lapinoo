#pragma once
#include <stdint.h>
#include <stdbool.h>
typedef void (*audio_frame_cb_t)(const int16_t *pcm, int samples);   // 20 ms clean mono 16 kHz
void audio_start(void);
void audio_set_frame_cb(audio_frame_cb_t cb);
void audio_aec_idle(bool p);    // true: not processed either (battery, no conversation)
void audio_aec_pause(bool p);   // true: the microphone is not processed (a story plays)
int audio_play_write(const void *pcm, int bytes);   // mono PCM16 16 kHz
int audio_speech_write(const void *pcm, int bytes);   // relay speech: held until the answer is complete
void audio_speech_release(void);   // the relay says the answer is complete: play it
int64_t audio_voice_out_us(void);   // last time audible voice went to the speaker (esp_timer us)
bool audio_speech_held(void);
void audio_sfx_set_voice(bool v);   // the sound ring now plays one of his recorded phrases (the mouth follows)
int audio_speech_held_ms(void);      // how long the current answer has been held
bool audio_answer_open(void);
bool audio_answer_played(void);   // the current answer has started playing
void audio_set_hold_lead_s(int s);   // seconds queued before a long answer starts playing       // an answer is still coming (no "audio_end" yet)      // speech is queued but not playing yet
void audio_play_flush(void);
int audio_sfx_write(const void *pcm, int bytes);   // card sounds, cues: own ring, mixed over the speech
void audio_sfx_flush(void);
int audio_sfx_buffered_ms(void);
int audio_play_buffered_ms(void);
unsigned audio_underruns(void);   // playback underruns since boot
void audio_cue(bool open);
void audio_set_volume(int vol);   // 0 = mute
void audio_melody(void);   // alarm / timer ring
