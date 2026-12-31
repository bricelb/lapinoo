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
#define RING_SAMPLES (SR * 64)   // 64 s (2 MB of PSRAM): the relay sends up to 60 s ahead of what is still to play
static int16_t *s_ring;
static volatile uint32_t s_rd, s_wr;   // sample counters, free-running
static SemaphoreHandle_t s_ring_mx;
static volatile int64_t s_last_in;   // last speech written to the ring

int audio_play_write(const void *pcm, int bytes)
{
    const int16_t *p = pcm;
    int n = bytes / 2, dropped = 0;
    xSemaphoreTake(s_ring_mx, portMAX_DELAY);
    uint32_t space = RING_SAMPLES - (s_wr - s_rd);
    if (n > (int)space) { dropped = n - space; n = space; }
    for (int i = 0; i < n; i++) s_ring[(s_wr + i) % RING_SAMPLES] = p[i];
    s_wr += n;
    s_last_in = esp_timer_get_time();
    xSemaphoreGive(s_ring_mx);
    if (dropped) ESP_LOGW(TAG, "playback buffer full, dropped %d samples", dropped);
    return n * 2;
}

void audio_play_flush(void)
{
    xSemaphoreTake(s_ring_mx, portMAX_DELAY);
    s_rd = s_wr;
    xSemaphoreGive(s_ring_mx);
}

int64_t audio_last_in_us(void) { return s_last_in; }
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
        audio_play_write(buf, n * 2);
    }
    s_last_in = 0;   // a local sound is complete: play it now, no reserve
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

// Reserve: an answer starts as soon as START_MS is queued, so he answers fast. If the Wi-Fi then runs dry
// in the middle of it, playback waits for a bigger reserve before going on (RESERVE_STEP_MS more each time,
// up to RESERVE_MAX_MS): one longer pause instead of a string of small cuts. A new answer starts small again.
#define START_MS 300
#define RESERVE_STEP_MS 1200
#define RESERVE_MAX_MS 4000
#define NEW_ANSWER_US 1500000   // nothing played nor received for this long: the next speech is a new answer
#define END_QUIET_US 400000     // nothing more received for this long: play what is there (end of the answer)
#define FADE 80                               // 5 ms fades on start / stop to avoid clicks
static volatile uint32_t s_underruns, s_clip, s_late_writes, s_max_write_gap_us;

static void spk_task(void *arg)
{
    int16_t *buf = heap_caps_malloc(FRAME_SAMPLES * SPK_CH * 2, MALLOC_CAP_INTERNAL);
    bool playing = false;
    int64_t idle_since = 0, last_write = 0;
    int fade_in = 0;
    int target_ms = START_MS;
    for (;;) {
        xSemaphoreTake(s_ring_mx, portMAX_DELAY);
        uint32_t avail = s_wr - s_rd;
        int64_t now = esp_timer_get_time();
        if (!playing && avail == 0 && now - idle_since > NEW_ANSWER_US && now - s_last_in > NEW_ANSWER_US) target_ms = START_MS;
        if (!playing && avail > 0 && (avail >= (uint32_t)(SR / 1000 * target_ms) || now - s_last_in > END_QUIET_US)) {
            if (target_ms > START_MS) ESP_LOGI(TAG, "playback resumes with %d ms queued", (int)(avail * 1000 / SR));
            playing = true; fade_in = FADE;
        }
        int n = 0;
        bool stop = false;
        if (playing) {
            n = avail < FRAME_SAMPLES ? avail : FRAME_SAMPLES;
            if (n < FRAME_SAMPLES) {
                stop = true;
                if (now - s_last_in < END_QUIET_US) {   // ran dry mid-answer: wait for a bigger reserve
                    s_underruns++;
                    target_ms = target_ms == START_MS ? RESERVE_STEP_MS : target_ms + RESERVE_STEP_MS;
                    if (target_ms > RESERVE_MAX_MS) target_ms = RESERVE_MAX_MS;
                }
            }
        }
        for (int i = 0; i < FRAME_SAMPLES; i++) {
            int32_t v = i < n ? s_ring[(s_rd + i) % RING_SAMPLES] : 0;
            if (v >= 32000 || v <= -32000) s_clip++;
            // -4.4 dB, then a soft knee above ~37% so peaks round off: at -3 dB / 14000 the codec's loopback
            // still reached full scale on loud words (a short crackle on the small speaker)
            v = v * 6 / 10;
            if (v > 12000) v = 12000 + (v - 12000) / 4; else if (v < -12000) v = -12000 + (v + 12000) / 4;
            if (fade_in > 0 && i < n) { v = v * (FADE - fade_in) / FADE; fade_in--; }
            if (stop && i >= n - FADE && i < n) v = v * (n - i) / FADE;
            buf[i * SPK_CH] = v;
            buf[i * SPK_CH + 1] = v;
            buf[i * SPK_CH + 2] = 0;
            buf[i * SPK_CH + 3] = 0;
        }
        s_rd += n;
        if (stop || !playing) { playing = false; if (avail == 0 || stop) idle_since = esp_timer_get_time(); }
        xSemaphoreGive(s_ring_mx);
        now = esp_timer_get_time();
        if (last_write && now - last_write > 30000) s_late_writes++;
        if (last_write && now - last_write > (int64_t)s_max_write_gap_us) s_max_write_gap_us = now - last_write;
        int r = esp_codec_dev_write(s_spk, buf, FRAME_SAMPLES * SPK_CH * 2);   // blocks ~20 ms
        last_write = esp_timer_get_time();
        if (r != ESP_CODEC_DEV_OK) { static int e; if (e++ < 5) ESP_LOGE(TAG, "speaker write failed %d", r); vTaskDelay(pdMS_TO_TICKS(20)); }
    }
}

// Capture: slot0 = MIC1, slot1 = speaker loopback (AEC reference), slot2 = MIC2, slot3 unused.
// AEC (esp-sr afe_aec) -> clean mono 16 kHz, re-chunked into 20 ms frames (320 samples, 640 B).
static audio_frame_cb_t s_frame_cb;
void audio_set_frame_cb(audio_frame_cb_t cb) { s_frame_cb = cb; }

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
    s_ring_mx = xSemaphoreCreateMutex();
    set_codec_board_type("S3_AMOLED_1_43C");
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
