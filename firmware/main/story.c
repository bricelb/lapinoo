// Lapinoo's little stories (see story.h). The sound gives the clock: the frame shown is the one the sound has
// reached, so a late frame is skipped instead of letting the picture drift. A task decodes the next frame while
// the current one is being sent to the screen.
#include "story.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_task_wdt.h"
#include "esp_jpeg_dec.h"
#include "audio.h"
#include "sdcard.h"

static const char *TAG = "story";
#define DIR "/sdcard/lapinoo/contes"
#define MAX_JPEG (160 * 1024)
#define DMA_CHUNK 4096

typedef struct {
    FILE *f;
    const uint32_t *off;
    int n, size;
    uint8_t *in[2];              // compressed frames: one being decoded, the next one being read meanwhile
    uint8_t *dma;                // small internal buffer: the card reads by DMA into it, not into PSRAM one sector at a time
    uint16_t *out[2];
    volatile int want, got[2];   // frame asked for, frame held by each output buffer (-1: none)
    volatile int slot;           // output buffer being written
    volatile bool quit;
    volatile int rwant, rslot, rgot[2];   // reader: frame to read, into which input buffer; frame each input buffer holds
    volatile bool rok;
    int64_t us_read, us_dec;     // time spent waiting for the card and decoding, for the log
    SemaphoreHandle_t go, done, rgo, rdone;
    jpeg_dec_handle_t jd;
} dec_t;

// reads frame rwant into in[rslot]: runs on the other core while dec_task decodes the previous frame
static bool read_frame_into(dec_t *d, int k, uint8_t *dst)
{
    uint32_t len = d->off[k + 1] - d->off[k];
    bool ok = len <= MAX_JPEG && !fseek(d->f, d->off[k], SEEK_SET);
    for (uint32_t got = 0; ok && got < len;) {
        uint32_t c = len - got;
        if (d->dma) {
            if (c > DMA_CHUNK) c = DMA_CHUNK;
            ok = fread(d->dma, 1, c, d->f) == c;
            if (ok) memcpy(dst + got, d->dma, c);
        } else ok = fread(dst + got, 1, c, d->f) == c;
        got += c;
    }
    return ok;
}

static void reader_task(void *arg)
{
    dec_t *d = arg;
    for (;;) {
        xSemaphoreTake(d->rgo, portMAX_DELAY);
        if (d->quit) break;
        int s = d->rslot;
        d->rok = read_frame_into(d, d->rwant, d->in[s]);
        d->rgot[s] = d->rok ? d->rwant : -1;
        xSemaphoreGive(d->rdone);
    }
    xSemaphoreGive(d->rdone);
    vTaskSuspend(NULL);   // its stack is in PSRAM: story_play deletes it with vTaskDeleteWithCaps
}

static void dec_task(void *arg)
{
    dec_t *d = arg;
    bool pending = false;   // a read is running in the reader task
    int ri = 0;             // input buffer the next read goes to
    for (;;) {
        xSemaphoreTake(d->go, portMAX_DELAY);
        if (d->quit) break;
        int k = d->want, s = d->slot;
        int64_t t0 = esp_timer_get_time();
        if (pending) { xSemaphoreTake(d->rdone, portMAX_DELAY); pending = false; }
        int bi = d->rgot[0] == k ? 0 : d->rgot[1] == k ? 1 : -1;   // read ahead already?
        bool ok = true;
        if (bi < 0) { bi = ri; ri ^= 1; ok = read_frame_into(d, k, d->in[bi]); d->rgot[bi] = ok ? k : -1; }
        uint32_t len = d->off[k + 1] - d->off[k];
        if (k + 1 < d->n) {   // read the next frame while this one decodes
            int nb = bi ^ 1;
            d->rwant = k + 1; d->rslot = nb; d->rgot[nb] = -1; ri = bi;
            pending = true;
            xSemaphoreGive(d->rgo);
        }
        int64_t t1 = esp_timer_get_time();
        d->us_read += t1 - t0;
        if (ok) {
            jpeg_dec_io_t io = {.inbuf = d->in[bi], .inbuf_len = len, .outbuf = (uint8_t *)d->out[s]};
            jpeg_dec_header_info_t info;
            ok = jpeg_dec_parse_header(d->jd, &io, &info) == JPEG_ERR_OK && info.width == d->size &&
                 info.height == d->size && jpeg_dec_process(d->jd, &io) == JPEG_ERR_OK;
        }
        d->us_dec += esp_timer_get_time() - t1;
        d->got[s] = ok ? k : -1;
        xSemaphoreGive(d->done);
    }
    if (pending) xSemaphoreTake(d->rdone, portMAX_DELAY);
    xSemaphoreGive(d->done);
    vTaskSuspend(NULL);   // its stack is in PSRAM: story_play deletes it with vTaskDeleteWithCaps
}

static int s_count = -1, s_last = -1;

int story_count(void)
{
    if (s_count >= 0) return s_count;
    if (!sd_mounted()) return 0;
    s_count = 0;
    struct stat st;
    char p[48];
    while (s_count < 99) {
        snprintf(p, sizeof(p), DIR "/c%02d.mjp", s_count + 1);
        if (stat(p, &st)) break;
        s_count++;
    }
    ESP_LOGI(TAG, "%d stor%s on the card", s_count, s_count == 1 ? "y" : "ies");
    return s_count;
}

// keep ~400 ms of sound queued
static void refill(FILE *snd, int16_t *pcm, bool *end, int64_t *written_ms)
{
    while (!*end && audio_sfx_buffered_ms() < 400) {
        size_t r = fread(pcm, 2, 1600, snd);
        if (!r) { *end = true; break; }
        audio_sfx_write(pcm, r * 2);
        *written_ms += r / 16;
    }
}

bool story_play(const story_io_t *io, int k)
{
    int n_st = story_count();
    if (!n_st) return false;
    if (k < 0) {
        k = esp_random() % n_st;
        if (n_st > 1 && k == s_last) k = (k + 1) % n_st;
    }
    if (k >= n_st) return false;
    s_last = k;
    char p[48];
    snprintf(p, sizeof(p), DIR "/c%02d", k + 1);
    return film_play(io, p, 0);
}

bool film_play(const story_io_t *io, const char *base, int flags)
{
    char p[64];
    if (flags & FILM_KEEP_AUDIO) flags |= FILM_SILENT;
    snprintf(p, sizeof(p), "%s.mjp", base);
    dec_t d = {.size = io->size, .got = {-1, -1}, .rgot = {-1, -1}};
    FILE *snd = NULL;
    uint32_t *off = NULL;
    int16_t *pcm = NULL;
    bool played = false;
    d.f = fopen(p, "rb");
    uint8_t h[16];
    if (!d.f || fread(h, 1, 16, d.f) != 16 || memcmp(h, "MJP1", 4)) { ESP_LOGW(TAG, "%s: not a story", p); goto out; }
    int w = h[4] | h[5] << 8, fps = h[8] | h[9] << 8;
    d.n = h[12] | h[13] << 8 | h[14] << 16 | h[15] << 24;
    if (w != io->size || !fps || d.n < 1 || d.n > 30 * 120) { ESP_LOGW(TAG, "%s: %d px %d fps, the screen wants %d px", p, w, fps, io->size); goto out; }
    off = heap_caps_malloc((d.n + 1) * 4, MALLOC_CAP_SPIRAM);
    for (int i = 0; i < 2; i++) d.in[i] = heap_caps_malloc(MAX_JPEG, MALLOC_CAP_SPIRAM);
    d.dma = heap_caps_malloc(DMA_CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);   // optional: slower without it
    for (int i = 0; i < 2; i++) d.out[i] = heap_caps_aligned_alloc(16, io->size * io->size * 2, MALLOC_CAP_SPIRAM);
    pcm = heap_caps_malloc(1600 * 2, MALLOC_CAP_SPIRAM);
    if (!off || !d.in[0] || !d.in[1] || !d.out[0] || !d.out[1] || !pcm || fread(off, 4, d.n + 1, d.f) != (size_t)d.n + 1) goto out;
    d.off = off;
    jpeg_dec_config_t jc = DEFAULT_JPEG_DEC_CONFIG();
    jc.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    if (jpeg_dec_open(&jc, &d.jd) != JPEG_ERR_OK) goto out;
    snprintf(p, sizeof(p), "%s.pcm", base);
    snd = flags & FILM_SILENT ? NULL : fopen(p, "rb");   // no sound: the film plays on the clock alone
    d.go = xSemaphoreCreateBinary();
    d.done = xSemaphoreCreateBinary();
    d.rgo = xSemaphoreCreateBinary();
    d.rdone = xSemaphoreCreateBinary();
    TaskHandle_t th = NULL, rh = NULL;   // stacks in PSRAM: internal RAM is short, on the 06 above all
    if (!d.go || !d.done || !d.rgo || !d.rdone ||
        xTaskCreatePinnedToCoreWithCaps(reader_task, "storyrd", 4096, &d, 4, &rh, 0, MALLOC_CAP_SPIRAM) != pdPASS) goto out_dec;
    if (xTaskCreatePinnedToCoreWithCaps(dec_task, "story", 6144, &d, 4, &th, 1, MALLOC_CAP_SPIRAM) != pdPASS) {
        d.quit = true; xSemaphoreGive(d.rgo); xSemaphoreTake(d.rdone, pdMS_TO_TICKS(1000)); vTaskDeleteWithCaps(rh);
        goto out_dec;
    }

    ESP_LOGI(TAG, "%s: %d frames at %d fps%s | dma free %u largest %u, internal free %u", base, d.n, fps, snd ? "" : " (no sound)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    bool own_audio = !(flags & FILM_KEEP_AUDIO);   // a looping film under his voice leaves the sound alone
    if (own_audio) { audio_sfx_set_voice(false); audio_aec_pause(true); }
    int64_t t0 = esp_timer_get_time(), written_ms = 0;
    bool snd_end = !snd, stopped = false;
    int skipped = 0, pushed = 0;
    int64_t us_push = 0;
    d.want = 0; d.slot = 0;
    xSemaphoreGive(d.go);
    for (;;) {
        refill(snd, pcm, &snd_end, &written_ms);
        xSemaphoreTake(d.done, portMAX_DELAY);   // the frame asked for is decoded
        int s = d.slot, f = d.got[s];
        // where the sound is now (before it starts, the clock runs from t0)
        int64_t at = snd ? written_ms - audio_sfx_buffered_ms() : (esp_timer_get_time() - t0) / 1000;
        int target = at * fps / 1000;
        if (io->stop && io->stop()) { stopped = true; break; }
        if (f >= 0) {
            for (int y = 0; y < io->size; y++) memcpy(io->fb + y * io->stride, d.out[s] + y * io->size, io->size * 2);
        }
        int next = d.want + 1;   // after the frame just decoded (shown or not)
        // late: catch up with the sound (a silent loop has no clock to keep: every frame, as fast as it can)
        if (next < target && !(flags & (FILM_LOOP | FILM_KEEP_AUDIO))) { skipped += target - next; next = target; }
        if (next >= d.n && (flags & FILM_LOOP)) {   // a loop: again from the first frame, on a fresh clock
            next = 0; t0 = esp_timer_get_time();
        }
        bool last = next >= d.n;
        if (!last) { d.want = next; d.slot = s ^ 1; xSemaphoreGive(d.go); }   // decode the next one while this one is sent
        if (f >= 0) { int64_t tp = esp_timer_get_time(); io->push(0, 0, io->size, io->size); us_push += esp_timer_get_time() - tp; pushed++; }
        esp_task_wdt_reset();
        if (last) break;
        // early: wait until the sound reaches the next frame
        // (keep the sound fed and the tap heard: at a low frame rate this wait outlasts the queue)
        for (;;) {
            refill(snd, pcm, &snd_end, &written_ms);
            at = snd ? written_ms - audio_sfx_buffered_ms() : (esp_timer_get_time() - t0) / 1000;
            if (next == 0 || at * fps / 1000 >= next || (snd && audio_sfx_buffered_ms() == 0 && snd_end)) break;
            if (io->stop && io->stop()) { stopped = true; break; }
            esp_task_wdt_reset();
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        if (stopped) {   // the decode asked for above is still pending: wait for it
            xSemaphoreTake(d.done, portMAX_DELAY);
            break;
        }
    }
    // (no decode is pending here: each turn starts by taking the one it asked for)
    if (!stopped && own_audio) while (audio_sfx_buffered_ms() > 0 && !(io->stop && io->stop())) vTaskDelay(pdMS_TO_TICKS(20));
    if (own_audio) { audio_sfx_flush(); audio_aec_pause(false); }
    int dn = pushed + skipped > 0 ? pushed + skipped : 1, pn = pushed ? pushed : 1;
    ESP_LOGI(TAG, "%s %s after %lld ms, %d shown, %d skipped | card wait %.1f decode %.1f push %.1f ms per frame", base,
             stopped ? "stopped" : "over", (long long)((esp_timer_get_time() - t0) / 1000), pushed, skipped,
             d.us_read / 1000.0 / dn, d.us_dec / 1000.0 / dn, us_push / 1000.0 / pn);
    played = true;
    d.quit = true;
    xSemaphoreGive(d.go);
    xSemaphoreTake(d.done, pdMS_TO_TICKS(1000));   // the decoder has ended (after its pending read)
    vTaskDeleteWithCaps(th);
    xSemaphoreGive(d.rgo);
    xSemaphoreTake(d.rdone, pdMS_TO_TICKS(1000));   // the reader has ended
    vTaskDeleteWithCaps(rh);
out_dec:
    if (d.go) vSemaphoreDelete(d.go);
    if (d.done) vSemaphoreDelete(d.done);
    if (d.rgo) vSemaphoreDelete(d.rgo);
    if (d.rdone) vSemaphoreDelete(d.rdone);
    jpeg_dec_close(d.jd);
out:
    if (d.f) fclose(d.f);
    if (snd) fclose(snd);
    free(off); free(d.in[0]); free(d.in[1]); free(d.dma); free(d.out[0]); free(d.out[1]); free(pcm);
    return played;
}
