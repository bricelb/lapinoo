// Audio for the avatar: ES8311 speaker + ES7210 4-slot TDM capture (MIC1, MIC2, MIC3 = speaker loopback, MIC4).
// Speaker: mono PCM16 16 kHz from a PSRAM ring buffer (fed by the relay), open/close cues.
// Mic: AEC-cleaned mono 16 kHz delivered in 20 ms frames to a callback.

#include <math.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "codec_board.h"
#include "board.h"
#include "codec_init.h"
#include "audio.h"
#include "esp_timer.h"
#include "esp_afe_aec.h"

static const char *TAG = "audio";

#define SR 16000
#define FRAME_MS 20
#define FRAME_SAMPLES (SR * FRAME_MS / 1000)   // 320
#define MIC_CH 4
#define SPK_CH 4   // TX and RX share BCLK/WS: keep the same 4-slot TDM frame on both

static esp_codec_dev_handle_t s_spk, s_mic;
#define RING_SAMPLES (SR * 90)   // 90 s (2.9 MB of PSRAM): a whole answer is received before it is played
static int16_t *s_ring;
static volatile uint32_t s_rd, s_wr;   // sample counters, free-running
static SemaphoreHandle_t s_ring_mx;

// Speech from the relay is held until the whole answer has arrived, then played in one go: on a choppy
// Wi-Fi link the answer comes later but plays smoothly. The hold starts when speech arrives on an empty
// buffer and ends on audio_speech_release() (the relay's "audio_end"), after HOLD_QUIET_US without new
// speech (a lost "audio_end"), or once HOLD_MAX_SAMPLES are queued: 10 s ahead covers the Wi-Fi stalls
// seen (2-8 s), and the rest of a long answer keeps coming while it plays (the relay paces it to the room
// left in the ring). A stall is not the end of an answer: the quiet fallback waits long enough for that.
#define HOLD_QUIET_US 15000000   // only if "audio_end" never comes: a Wi-Fi stall of several seconds is not the end
static volatile uint32_t s_hold_max = SR * 10;   // lead queued before a long answer starts (shorter in games)
void audio_set_hold_lead_s(int s) { s_hold_max = SR * s; }
#define HOLD_MAX_SAMPLES s_hold_max
static volatile bool s_hold;
static int64_t s_hold_t;   // when the hold started
static volatile int64_t s_speech_t;   // last speech write
static volatile uint32_t s_hold_from, s_speech_end;   // ring position where the held speech starts / ends

int audio_play_write(const void *pcm, int bytes)
{
    const int16_t *p = pcm;
    int n = bytes / 2, dropped = 0;
    xSemaphoreTake(s_ring_mx, portMAX_DELAY);
    uint32_t space = RING_SAMPLES - (s_wr - s_rd);
    if (n > (int)space) { dropped = n - space; n = space; }
    for (int i = 0; i < n; i++) s_ring[(s_wr + i) % RING_SAMPLES] = p[i];
    s_wr += n;
    xSemaphoreGive(s_ring_mx);
    if (dropped) ESP_LOGW(TAG, "playback buffer full, dropped %d samples", dropped);
    return n * 2;
}

// Card sounds, cues and the alarm tune have their own small ring, mixed over the speech: stopping a sound
// never touches the speech, and a held answer never holds a sound. A sound
// it plays over fades out in 240 ms once the voice starts, so the voice never waits for a sound.
#define FX_SAMPLES (SR * 2)
static int16_t *s_fx;
static volatile uint32_t s_fx_rd, s_fx_wr;

int audio_sfx_write(const void *pcm, int bytes)
{
    const int16_t *p = pcm;
    int n = bytes / 2;
    if (!s_fx) return 0;
    xSemaphoreTake(s_ring_mx, portMAX_DELAY);
    uint32_t space = FX_SAMPLES - (s_fx_wr - s_fx_rd);
    if (n > (int)space) n = space;
    for (int i = 0; i < n; i++) s_fx[(s_fx_wr + i) % FX_SAMPLES] = p[i];
    s_fx_wr += n;
    xSemaphoreGive(s_ring_mx);
    return n * 2;
}

void audio_sfx_flush(void)
{
    xSemaphoreTake(s_ring_mx, portMAX_DELAY);
    s_fx_rd = s_fx_wr;
    xSemaphoreGive(s_ring_mx);
}

int audio_sfx_buffered_ms(void) { return (int)((s_fx_wr - s_fx_rd) * 1000 / SR); }

// an answer has started and its "audio_end" has not come yet: it is not over, even when the speaker has
// run dry for a moment (a Wi-Fi stall in the middle of a question): the mic stays closed meanwhile
static volatile bool s_answer_open;
static volatile bool s_answer_played;   // the current answer has started to play: no "wait" phrase inside it
bool audio_answer_open(void) { return s_answer_open && esp_timer_get_time() - s_speech_t < 20000000; }
bool audio_answer_played(void) { return s_answer_played && audio_answer_open(); }

int audio_speech_write(const void *pcm, int bytes)
{
    xSemaphoreTake(s_ring_mx, portMAX_DELAY);
    if (!s_hold && (int32_t)(s_speech_end - s_rd) <= 0) {   // no speech left to play: a new answer starts
        s_hold = true; s_hold_from = s_wr; s_hold_t = esp_timer_get_time();
        ESP_LOGI(TAG, "speech: holding until the answer is complete");
    }
    s_speech_t = esp_timer_get_time();
    s_answer_open = true;
    xSemaphoreGive(s_ring_mx);
    int r = audio_play_write(pcm, bytes);
    s_speech_end = s_wr;
    return r;
}

void audio_speech_release(void)
{
    if (s_hold) ESP_LOGI(TAG, "speech: answer complete, playing %d ms", audio_play_buffered_ms());
    s_hold = false;
    s_answer_open = false;
    s_answer_played = false;
}

bool audio_speech_held(void) { return s_hold; }
int audio_speech_held_ms(void) { return s_hold ? (int)((esp_timer_get_time() - s_hold_t) / 1000) : 0; }

// when the speaker last sent out voice that can be heard (not the silence between sentences): the mouth
// follows this, not the buffer, which fills seconds before the voice is heard
static volatile int64_t s_voice_out_t;
static volatile bool s_fx_voice;   // the sound ring holds one of his recorded phrases
void audio_sfx_set_voice(bool v) { s_fx_voice = v; }
int64_t audio_voice_out_us(void) { return s_voice_out_t; }

void audio_play_flush(void)
{
    xSemaphoreTake(s_ring_mx, portMAX_DELAY);
    s_rd = s_wr;
    s_speech_end = s_wr;
    s_hold = false;
    s_answer_open = false;
    xSemaphoreGive(s_ring_mx);
}

int audio_play_buffered_ms(void) { return (int)((s_wr - s_rd) * 1000 / SR); }

static void tone(const int *notes, int count, int ms, float amp)
{
    int n = SR * ms / 1000;
    int16_t *buf = malloc(n * 2);
    if (!buf) return;
    for (int k = 0; k < count; k++) {
        for (int i = 0; i < n; i++) {
            float env = i < 160 ? i / 160.0f : (n - i < 480 ? (n - i) / 480.0f : 1.0f);
            buf[i] = (int16_t)(amp * env * 32767.0f * sinf(2 * (float)M_PI * notes[k] * i / SR));
        }
        for (int done = 0; done < n;) {   // the sound ring holds 2 s: feed it as it plays
            int w = audio_sfx_write(buf + done, (n - done) * 2) / 2;
            done += w;
            if (done < n) vTaskDelay(pdMS_TO_TICKS(40));
        }
    }
    free(buf);
}

void audio_melody(void)
{
    static const int m[] = {784, 988, 1175, 988, 784, 988, 1175, 1568};
    for (int r = 0; r < 2; r++) tone(m, 8, 140, 0.3f);
}

// short cue when a conversation opens (rising) or closes (falling)
void audio_cue(bool open)
{
    static const int up[] = {659, 988}, down[] = {988, 659};
    tone(open ? up : down, 2, 90, 0.2f);
}

#define PREBUFFER_SAMPLES (SR * 600 / 1000)   // jitter buffer: start (and restart after a gap) with 600 ms queued (weak Wi-Fi: -75..-82 dBm stalls ~0.5-1.5 s)
#define FADE 80                               // 5 ms fades on start / stop to avoid clicks
static volatile uint32_t s_underruns, s_clip, s_late_writes, s_max_write_gap_us;

static void spk_task(void *arg)
{
    int16_t *buf = heap_caps_malloc(FRAME_SAMPLES * SPK_CH * 2, MALLOC_CAP_INTERNAL);
    bool playing = false;
    int64_t idle_since = 0, last_write = 0;
    int fade_in = 0;
    for (;;) {
        xSemaphoreTake(s_ring_mx, portMAX_DELAY);
        uint32_t avail = s_wr - s_rd;
        if (s_hold && (s_wr - s_hold_from >= HOLD_MAX_SAMPLES || esp_timer_get_time() - s_speech_t > HOLD_QUIET_US)) {
            if (s_answer_open) s_answer_played = true;
            ESP_LOGI(TAG, "speech: playing %d ms (%s)", (int)(avail * 1000 / SR), s_wr - s_hold_from >= HOLD_MAX_SAMPLES ? "long answer" : "no more speech");
            s_hold = false;
        }
        if (s_hold) avail = s_hold_from - s_rd;   // play what came before (the opening cue), keep the speech
        uint32_t fx_avail = s_fx_wr - s_fx_rd;
        if (!playing && (avail >= PREBUFFER_SAMPLES || (avail > 0 && esp_timer_get_time() - idle_since > 400000))) {
            playing = true; fade_in = FADE;
        }
        int n = 0;
        bool stop = false;
        if (playing) {
            n = avail < FRAME_SAMPLES ? avail : FRAME_SAMPLES;
            if (n < FRAME_SAMPLES) { if (n) s_underruns++; stop = true; }
        }
        int nf = fx_avail < FRAME_SAMPLES ? fx_avail : FRAME_SAMPLES;
        static int fx_g = 256;   // the sound's gain: fades out under the voice
        int g0 = fx_g;
        if (n > 0 && nf > 0) fx_g = fx_g > 21 ? fx_g - 21 : 0;
        else if (nf == 0) fx_g = 256;
        for (int i = 0; i < FRAME_SAMPLES; i++) {
            int32_t v = i < n ? s_ring[(s_rd + i) % RING_SAMPLES] : 0;
            if (fade_in > 0 && i < n) { v = v * (FADE - fade_in) / FADE; fade_in--; }
            if (stop && i >= n - FADE && i < n) v = v * (n - i) / FADE;
            if (i < nf) v += s_fx[(s_fx_rd + i) % FX_SAMPLES] * (g0 + (fx_g - g0) * i / FRAME_SAMPLES) / 256;
            if (v >= 32000 || v <= -32000) s_clip++;
            // -3 dB, then a soft knee above ~60% so peaks round off instead of clipping the small speaker
            v = v * 7 / 10;
            if (v > 14000) v = 14000 + (v - 14000) / 3; else if (v < -14000) v = -14000 + (v + 14000) / 3;
            if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
            buf[i * SPK_CH] = v;
            buf[i * SPK_CH + 1] = v;
            buf[i * SPK_CH + 2] = 0;
            buf[i * SPK_CH + 3] = 0;
        }
        if (n > 0) {   // voice actually going out: loud enough to be heard
            int64_t e = 0;
            for (int i = 0; i < n; i += 4) { int32_t v = s_ring[(s_rd + i) % RING_SAMPLES]; e += v < 0 ? -v : v; }
            if (e / (n / 4) > 300) {
                int64_t t = esp_timer_get_time();
                if (t - s_voice_out_t > 620000) ESP_LOGI(TAG, "sync: voice on at %lld ms", t / 1000);
                s_voice_out_t = t;
            }
        }
        if (nf > 0 && s_fx_voice) {   // a recorded phrase in his voice: the mouth follows it too
            int64_t e = 0;
            for (int i = 0; i < nf; i += 4) { int32_t v = s_fx[(s_fx_rd + i) % FX_SAMPLES]; e += v < 0 ? -v : v; }
            if (e / ((nf + 3) / 4) > 300) {
                int64_t t = esp_timer_get_time();
                if (t - s_voice_out_t > 620000) ESP_LOGI(TAG, "sync: phrase on at %lld ms", t / 1000);
                s_voice_out_t = t;
            }
        }
        s_rd += n;
        s_fx_rd += nf;
        if (fx_g == 0) s_fx_rd = s_fx_wr;   // faded out under the voice: drop the rest
        if (stop || !playing) { playing = false; if (avail == 0 || stop) idle_since = esp_timer_get_time(); }
        xSemaphoreGive(s_ring_mx);
        int64_t now = esp_timer_get_time();
        if (last_write && now - last_write > 30000) s_late_writes++;
        if (last_write && now - last_write > (int64_t)s_max_write_gap_us) s_max_write_gap_us = now - last_write;
        int r = esp_codec_dev_write(s_spk, buf, FRAME_SAMPLES * SPK_CH * 2);   // blocks ~20 ms
        last_write = esp_timer_get_time();
        if (r != ESP_CODEC_DEV_OK) { static int e; if (e++ < 5) ESP_LOGE(TAG, "speaker write failed %d", r); vTaskDelay(pdMS_TO_TICKS(20)); }
    }
}

// Capture: slot0 = MIC1, slot1 = speaker loopback (AEC reference), slot2 = MIC2, slot3 unused.
// Checked on the 1.85B (2026-12-29): with a 440 Hz tone playing, slot1 rms 2682 vs ~290 on the mics, AEC out 56.
// AEC (esp-sr afe_aec) -> clean mono 16 kHz, re-chunked into 20 ms frames (320 samples, 640 B).
static audio_frame_cb_t s_frame_cb;
void audio_set_frame_cb(audio_frame_cb_t cb) { s_frame_cb = cb; }
static volatile bool s_aec_paused;
void audio_aec_pause(bool p) { s_aec_paused = p; }   // a story plays: nobody listens, give the core to its decoder
static volatile bool s_aec_idle;
void audio_aec_idle(bool p) { s_aec_idle = p; }       // battery, no conversation: nobody listens either

static void mic_task(void *arg)
{
    afe_aec_handle_t *aec = afe_aec_create("MRNN", 4, AFE_TYPE_VC, AFE_MODE_LOW_COST);
    if (!aec) { ESP_LOGE(TAG, "afe_aec_create failed"); vTaskDelete(NULL); }
    const int chunk = afe_aec_get_chunksize(aec);
    int16_t *in = heap_caps_aligned_calloc(16, chunk * MIC_CH, 2, MALLOC_CAP_INTERNAL);
    int16_t *out = heap_caps_aligned_calloc(16, chunk, 2, MALLOC_CAP_INTERNAL);
    int16_t frame[FRAME_SAMPLES];
    int fill = 0;
    ESP_LOGI(TAG, "AEC ready, chunk %d samples (%d ms)", chunk, chunk * 1000 / SR);
    double a_raw = 0, a_ref = 0, a_out = 0;
    int ref_peak = 0;
    int n = 0;
    int64_t us_aec = 0;
    for (;;) {
        if (esp_codec_dev_read(s_mic, in, chunk * MIC_CH * 2) != ESP_CODEC_DEV_OK) { vTaskDelay(1); continue; }
        if (s_aec_paused || s_aec_idle) { fill = 0; continue; }   // keep draining the capture, skip the AEC
        int64_t t0 = esp_timer_get_time();
        afe_aec_process(aec, in, out);
        us_aec += esp_timer_get_time() - t0;
        for (int i = 0; i < chunk; i++) {
            double r = in[i * MIC_CH], f = in[i * MIC_CH + 1], o = out[i];
            a_raw += r * r; a_ref += f * f; a_out += o * o;
            if (abs((int)f) > ref_peak) ref_peak = abs((int)f);
            frame[fill++] = out[i];
            if (fill == FRAME_SAMPLES) { if (s_frame_cb) s_frame_cb(frame, FRAME_SAMPLES); fill = 0; }
        }
        n += chunk;
        if (n >= SR * 5) {
            static uint32_t last_ur;
            if (ref_peak > 2000 || s_clip || s_late_writes)
                ESP_LOGI(TAG, "speaker: loopback peak %d, clipped samples %u, late writes %u (max gap %u ms), underruns %u",
                         ref_peak, (unsigned)s_clip, (unsigned)s_late_writes, (unsigned)(s_max_write_gap_us / 1000), (unsigned)s_underruns);
            ref_peak = 0; s_clip = 0; s_late_writes = 0; s_max_write_gap_us = 0;
            if (s_underruns != last_ur) { ESP_LOGW(TAG, "playback underruns: %u (+%u)", (unsigned)s_underruns, (unsigned)(s_underruns - last_ur)); last_ur = s_underruns; }
            ESP_LOGI(TAG, "rms mic %5.0f ref %5.0f aec-out %5.0f | aec %.1f ms per %d ms | play buf %d ms",
                     sqrt(a_raw / n), sqrt(a_ref / n), sqrt(a_out / n),
                     us_aec / 1000.0 / (n / chunk), chunk * 1000 / SR, audio_play_buffered_ms());
            a_raw = a_ref = a_out = 0; n = 0; us_aec = 0;
        }
    }
}

void audio_set_volume(int vol)
{
    if (!s_spk) return;
    esp_codec_dev_set_out_mute(s_spk, vol == 0);
    if (vol) esp_codec_dev_set_out_vol(s_spk, vol);
}

void audio_start(void)
{
    s_ring = heap_caps_malloc(RING_SAMPLES * 2, MALLOC_CAP_SPIRAM);
    s_fx = heap_caps_malloc(FX_SAMPLES * 2, MALLOC_CAP_SPIRAM);
    s_ring_mx = xSemaphoreCreateMutex();
#if defined(BOARD_06)
    set_codec_board_type("S3_AMOLED_2_06");
#else
    set_codec_board_type("S3_LCD_1_85B");
#endif
    codec_init_cfg_t cfg = {
        .in_mode = CODEC_I2S_MODE_TDM,
        .out_mode = CODEC_I2S_MODE_TDM,
        .in_use_tdm = true,
        .reuse_dev = false,
    };
    if (init_codec(&cfg) != 0) { ESP_LOGE(TAG, "init_codec failed"); return; }
    s_spk = get_playback_handle();
    s_mic = get_record_handle();
    esp_codec_dev_sample_info_t out = {.sample_rate = SR, .channel = SPK_CH, .bits_per_sample = 16};
    esp_codec_dev_sample_info_t in = {.sample_rate = SR, .channel = MIC_CH, .bits_per_sample = 16};
    if (esp_codec_dev_open(s_spk, &out) != ESP_CODEC_DEV_OK) ESP_LOGE(TAG, "speaker open failed");
    if (esp_codec_dev_open(s_mic, &in) != ESP_CODEC_DEV_OK) ESP_LOGE(TAG, "mic open failed");
    esp_codec_dev_set_in_gain(s_mic, 36);
    ESP_LOGI(TAG, "codec ready: speaker %d Hz x%d, mic %d Hz x%d", SR, SPK_CH, SR, MIC_CH);
    xTaskCreatePinnedToCore(spk_task, "spk", 4096, NULL, 9, NULL, 0);   // above the display loop (8)
    xTaskCreatePinnedToCore(mic_task, "mic", 8192, NULL, 6, NULL, 1);   // AEC ~30% of a core: keep core 0 for the display push
}

unsigned audio_underruns(void) { return s_underruns; }
