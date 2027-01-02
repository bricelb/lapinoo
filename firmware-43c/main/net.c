// Wi-Fi station + WebSocket link to the NAS relay.
// Config lives in NVS namespace "cfg" (written from the Mac by tools/make_cfg.py, never in the source):
//   wifi_ssid, wifi_pass, relay_url, cf_id, cf_secret, dev_token
// Uplink: 20 ms AEC-cleaned PCM16 frames (640 B). Downlink: PCM16 frames -> speaker ring, JSON -> state.

#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/idf_additions.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs.h"
#include "esp_heap_caps.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "lwip/sockets.h"
#include "esp_websocket_client.h"
#include "cJSON.h"
#include "audio.h"
#include "net.h"
#include "clockface.h"
#include "ui.h"
#include "driver/usb_serial_jtag.h"
#include "tools.h"
#include "adpcm.h"

static const char *TAG = "net";

#define FRAME_BYTES 640

volatile int g_link_state = LINK_OFFLINE;
static esp_websocket_client_handle_t s_ws;
static volatile bool s_ws_up;
static QueueHandle_t s_up;   // pieces of sentences waiting to be sent
static char *s_headers;
static volatile uint32_t s_rx_audio;
static volatile int64_t s_last_activity;   // last real speech (either side)
static volatile bool s_session;            // a conversation is open (button pressed)
static volatile bool s_end_req, s_open_req;
volatile bool g_sleep, g_wake_req;

// Presence link (duo mode on the relay): while the watch is awake the link to the relay stays up between
// conversations, so the relay can have the character say a line (the other character's message, a duo scene)
// or ask the microphone how loud the other watch sounds. A conversation is opened and closed over it with
// "open" / "close". Asleep, the watch keeps Wi-Fi WIFI_GRACE_S (a message can still wake it), then turns it
// off to save the battery, until it is woken.
#define WIFI_GRACE_S 180
static volatile bool s_ws_started, s_open_pending, s_asleep, s_wifi_off;
static volatile int64_t s_asleep_at;
#define LISTEN_MAX 2000             // 40 s of loudness values, one per 20 ms
static uint16_t *s_listen;          // what the microphone heard, for the relay's proximity test
static volatile int s_listen_n, s_listen_max;
static volatile bool s_listen_on, s_listen_done;

// the household's language, from the relay ({"type":"lang","code":"en"|"fr"}), kept across restarts
static volatile int s_lang = -1;   // -1: not loaded yet
bool net_lang_en(void)
{
    if (s_lang < 0) {
        nvs_handle_t h;
        uint8_t v = 0;
        if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "lang_en", &v); nvs_close(h); }
        s_lang = v ? 1 : 0;
    }
    return s_lang == 1;
}
static void lang_set(bool en)
{
    if (net_lang_en() == en) return;
    s_lang = en;
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "lang_en", en); nvs_commit(h); nvs_close(h); }
}

static char *cfg_str(nvs_handle_t h, const char *key)
{
    size_t len = 0;
    if (nvs_get_str(h, key, NULL, &len) != ESP_OK || len == 0) return NULL;
    char *v = malloc(len);
    nvs_get_str(h, key, v, &len);
    return v;
}

// ---------------------------------------------------------------- uplink
// Compressed speech, as on Lapinoo 2.x: the watch cuts what it hears into sentences (a sentence starts when
// the voice is loud for 60 ms and ends after 600 ms of quiet), sends each one in IMA ADPCM pieces while it is
// said (4x smaller than PCM16), then a "sentence_end" message. The relay gives the agent the whole sentence
// at once, so a Wi-Fi stall only delays it, never cuts it. The microphone stays open while the agent speaks
// (the AEC removes its voice), with a higher threshold then, so the user can still interrupt it.
#define UTT_MAX (16000 * 15)        // 15 s per sentence
#define FRAME_SAMPLES_UP (FRAME_BYTES / 2)
#define PRE_FRAMES 15               // 300 ms kept before the start
#define START_RMS 250
#define START_RMS_PLAYING 1500      // while the agent speaks loud, what is left of its voice after the AEC reaches rms ~600
#define START_FRAMES_PLAYING 5      // and 100 ms of it, not 60
#define START_FRAMES 3
#define END_RMS 150
#define END_FRAMES 30               // 600 ms of quiet ends the sentence
#define PIECE_FRAMES 16             // 320 ms per piece sent while talking
#define MIN_VOICE_FRAMES 6          // shorter is a knock, not speech
enum { PIECE, PIECE_END, PIECE_CANCEL };
typedef struct { int16_t *pcm; int samples; int kind; } utt_t;
static int16_t *s_utt_buf[3];       // sentences rotate: a piece of the previous one may still be in the queue
static volatile int s_up_drops;
static int64_t s_mic_t0;

// A Wi-Fi stall can block the uplink for seconds while the queue fills. The relay only closes a sentence on
// its "sentence_end" / "sentence_cancel", so a lost marker would glue the next sentence to this one: the last
// queue slot is kept for markers, a sentence that lost a piece ends with a cancel, and if even a marker cannot
// be queued, uplink_task sends a cancel once it has emptied the queue (nothing is queued until then).
static bool s_utt_broken;               // the current sentence lost a piece (mic task only)
static volatile bool s_cancel_pending;  // a marker was lost: uplink_task owes the relay a cancel

static void up_piece(int16_t *pcm, int samples, int kind)
{
    if (s_cancel_pending) { s_up_drops++; s_utt_broken = kind == PIECE; return; }
    if (kind == PIECE) {
        if (s_utt_broken || uxQueueSpacesAvailable(s_up) <= 1) { s_utt_broken = true; s_up_drops++; }
        else { utt_t u = {pcm, samples, PIECE}; xQueueSend(s_up, &u, 0); }
        return;
    }
    if (s_utt_broken) { kind = PIECE_CANCEL; pcm = NULL; samples = 0; }
    s_utt_broken = false;
    utt_t u = {pcm, samples, kind};
    if (xQueueSend(s_up, &u, 0) != pdTRUE) { s_up_drops++; s_cancel_pending = true; }
}

static uint16_t isqrt64(int64_t m)
{
    uint32_t lo = 0, hi = 65535;
    while (lo < hi) { uint32_t mid = (lo + hi + 1) / 2; if ((int64_t)mid * mid <= m) lo = mid; else hi = mid - 1; }
    return lo;
}

static void on_mic_frame(const int16_t *pcm, int samples)
{
    static int16_t *pre;            // last PRE_FRAMES frames
    static int pre_pos, loud, quiet, voice, cur, len, sent;
    static bool rec;
    if (!pre) pre = heap_caps_malloc(PRE_FRAMES * FRAME_BYTES, MALLOC_CAP_SPIRAM);
    if (s_listen_on && s_listen && !s_listen_done) {   // proximity test: loudness only, never the sound itself
        int64_t e2 = 0;
        for (int i = 0; i < samples; i++) e2 += (int32_t)pcm[i] * pcm[i];
        s_listen[s_listen_n++] = isqrt64(e2 / samples);
        if (s_listen_n >= s_listen_max) s_listen_done = true;
    }
    if (!s_ws_up || !s_session || !pre || !s_utt_buf[2]) {
        if (rec) { rec = false; up_piece(NULL, 0, PIECE_CANCEL); cur = (cur + 1) % 3; }
        loud = 0;
        return;
    }
    int64_t now = esp_timer_get_time();
    int64_t e = 0;
    for (int i = 0; i < samples; i++) e += (int32_t)pcm[i] * pcm[i];
    int rms2 = e / samples;
    if (!rec) {
        bool playing = audio_play_buffered_ms() > 0;
        int th = playing ? START_RMS_PLAYING : START_RMS;
        memcpy(pre + pre_pos * FRAME_SAMPLES_UP, pcm, FRAME_BYTES);
        pre_pos = (pre_pos + 1) % PRE_FRAMES;
        loud = rms2 > th * th ? loud + 1 : 0;
        if (loud < (playing ? START_FRAMES_PLAYING : START_FRAMES)) return;
        rec = true; quiet = 0; voice = loud; len = sent = 0; loud = 0;
        for (int k = 0; k < PRE_FRAMES; k++) {   // the start of the word is in the pre-roll
            memcpy(s_utt_buf[cur] + len, pre + ((pre_pos + k) % PRE_FRAMES) * FRAME_SAMPLES_UP, FRAME_BYTES);
            len += FRAME_SAMPLES_UP;
        }
        s_last_activity = now;
        ESP_LOGI(TAG, "mic: sentence starts");
        return;
    }
    memcpy(s_utt_buf[cur] + len, pcm, FRAME_BYTES);
    len += FRAME_SAMPLES_UP;
    if (rms2 > END_RMS * END_RMS) { quiet = 0; voice++; s_last_activity = now; } else quiet++;
    bool done = quiet >= END_FRAMES || len + FRAME_SAMPLES_UP > UTT_MAX;
    if (!done) {
        if (len - sent >= PIECE_FRAMES * FRAME_SAMPLES_UP) { up_piece(s_utt_buf[cur] + sent, len - sent, PIECE); sent = len; }
        return;
    }
    rec = false;
    s_mic_t0 = now;   // the sentence ended
    if (voice < MIN_VOICE_FRAMES) up_piece(NULL, 0, PIECE_CANCEL);
    else {
        up_piece(s_utt_buf[cur] + sent, len - sent, PIECE_END);
        ESP_LOGI(TAG, "mic: sentence of %d ms ends", len * 1000 / 16000);
    }
    cur = (cur + 1) % 3;
}

static void uplink_task(void *arg)
{
    uint8_t *z = heap_caps_malloc(ADPCM_HDR + UTT_MAX / 2, MALLOC_CAP_SPIRAM);
    utt_t u;
    adpcm_state_t enc = {0};
    for (;;) {
        xQueueReceive(s_up, &u, portMAX_DELAY);
        if (s_up_drops) { ESP_LOGW(TAG, "uplink: %d piece(s) dropped (queue full)", s_up_drops); s_up_drops = 0; }
        if (!z || !s_ws_up || !esp_websocket_client_is_connected(s_ws)) {
            if (uxQueueMessagesWaiting(s_up) == 0) s_cancel_pending = false;   // no link: the relay starts afresh
            continue;
        }
        int64_t t0 = esp_timer_get_time();
        int r = 0;
        if (u.samples >= 2) {
            int len = adpcm_encode(&enc, u.pcm, u.samples & ~1, z);
            r = esp_websocket_client_send_bin(s_ws, (const char *)z, len, pdMS_TO_TICKS(20000));
        }
        if (r >= 0 && u.kind != PIECE) {
            const char *js = u.kind == PIECE_END ? "{\"type\":\"sentence_end\"}" : "{\"type\":\"sentence_cancel\"}";
            r = esp_websocket_client_send_text(s_ws, js, strlen(js), pdMS_TO_TICKS(20000));
        }
        if (s_cancel_pending && uxQueueMessagesWaiting(s_up) == 0) {   // a lost marker: close that sentence now
            const char *js = "{\"type\":\"sentence_cancel\"}";
            esp_websocket_client_send_text(s_ws, js, strlen(js), pdMS_TO_TICKS(20000));
            s_cancel_pending = false;
        }
        int dt = (int)((esp_timer_get_time() - t0) / 1000);
        if (r < 0) ESP_LOGW(TAG, "uplink: send failed after %d ms", dt);
        else if (u.kind == PIECE_END)
            ESP_LOGI(TAG, "uplink: sentence on the relay %d ms after it ended", (int)((esp_timer_get_time() - s_mic_t0) / 1000));
    }
}

// ---------------------------------------------------------------- downlink
static void send_ring_text(void)
{
    g_ring_pending = false;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "text");
    cJSON_AddStringToObject(o, "text", g_ring_text);
    char *js = cJSON_PrintUnformatted(o);
    esp_websocket_client_send_text(s_ws, js, strlen(js), pdMS_TO_TICKS(1000));
    free(js); cJSON_Delete(o);
}

static void on_json(const char *txt, int len)
{
    cJSON *m = cJSON_ParseWithLength(txt, len);
    if (!m) return;
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(m, "type"));
    if (!type) { cJSON_Delete(m); return; }
    if (!strcmp(type, "state")) {
        const char *v = cJSON_GetStringValue(cJSON_GetObjectItem(m, "value"));
        if (v) {
            if (!strcmp(v, "listening")) g_link_state = LINK_LISTENING;
            else if (!strcmp(v, "thinking")) g_link_state = LINK_THINKING;
            else if (!strcmp(v, "speaking")) g_link_state = LINK_SPEAKING;
            else g_link_state = LINK_IDLE;
            ESP_LOGI(TAG, "state %s | speech received so far %.1f s, buffered %d ms", v, s_rx_audio / 32000.0, audio_play_buffered_ms());
        }
    } else if (!strcmp(type, "interrupt")) {
        audio_play_flush();
        ESP_LOGI(TAG, "interrupt: playback flushed");
    } else if (!strcmp(type, "user_text") || !strcmp(type, "agent_text")) {
        const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(m, "text"));
        ESP_LOGI(TAG, "%s: %s", type[0] == 'u' ? "you" : "agent", t ? t : "");
        if (t && strcmp(t, "...")) s_last_activity = esp_timer_get_time();
    } else if (!strcmp(type, "ready")) {
        ESP_LOGI(TAG, "conversation ready");
        g_link_state = LINK_LISTENING;
        if (g_ring_pending) send_ring_text();   // an alarm opened this conversation: have the agent announce it
    } else if (!strcmp(type, "tool")) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(m, "id"));
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(m, "name"));
        char res[400];
        bool ok = name && tools_run(name, cJSON_GetObjectItem(m, "params"), res, sizeof(res));
        if (!name) snprintf(res, sizeof(res), "nom d'outil manquant");
        ESP_LOGI(TAG, "tool %s -> %s%s", name ? name : "?", ok ? "" : "ERROR ", res);
        s_last_activity = esp_timer_get_time();
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "type", "tool_result");
        cJSON_AddStringToObject(o, "id", id ? id : "");
        cJSON_AddStringToObject(o, "result", res);
        cJSON_AddBoolToObject(o, "is_error", !ok);
        char *js = cJSON_PrintUnformatted(o);
        esp_websocket_client_send_text(s_ws, js, strlen(js), pdMS_TO_TICKS(1000));
        free(js); cJSON_Delete(o);
    } else if (!strcmp(type, "lang")) {   // the household's language: her alarm notes and the watch face follow it
        const char *c = cJSON_GetStringValue(cJSON_GetObjectItem(m, "code"));
        lang_set(c && !strncmp(c, "en", 2));
        ESP_LOGI(TAG, "language: %s", net_lang_en() ? "English" : "French");
    } else if (!strcmp(type, "clock")) {   // the time and the user's time zone (watch mode)
        cJSON *e = cJSON_GetObjectItem(m, "epoch");
        tools_set_clock(cJSON_IsNumber(e) ? (int64_t)e->valuedouble : 0, cJSON_GetStringValue(cJSON_GetObjectItem(m, "tz")),
                        cJSON_GetStringValue(cJSON_GetObjectItem(m, "zone")));
    } else if (!strcmp(type, "hold")) {   // duo: a scene is being played with the other watch, do not doze off meanwhile
        s_last_activity = esp_timer_get_time();
    } else if (!strcmp(type, "converse")) {   // duo: a character asked the user something, his answer is awaited
        if (!g_sleep && !s_session) { ESP_LOGI(TAG, "conversation opened by the relay"); s_open_req = true; }
    } else if (!strcmp(type, "wake")) {   // the relay wakes the character (a message from the other one)
        if (g_sleep || g_watch) { ESP_LOGI(TAG, "woken by the relay"); g_wake_req = true; }
        else if (s_ws_up) esp_websocket_client_send_text(s_ws, "{\"type\":\"awake\"}", 16, pdMS_TO_TICKS(500));
    } else if (!strcmp(type, "listen")) {   // proximity test: measure what the microphone hears until listen_stop
        int ms = cJSON_GetNumberValue(cJSON_GetObjectItem(m, "ms"));
        if (!s_listen) s_listen = heap_caps_malloc(LISTEN_MAX * 2, MALLOC_CAP_SPIRAM);
        s_listen_max = ms > 0 && ms / 20 < LISTEN_MAX ? ms / 20 : LISTEN_MAX;
        s_listen_n = 0; s_listen_done = false; s_listen_on = s_listen != NULL;
        ESP_LOGI(TAG, "listening for the other watch (max %d ms)", s_listen_max * 20);
    } else if (!strcmp(type, "listen_stop")) {
        if (s_listen_on) s_listen_done = true;
    } else if (!strcmp(type, "end")) {
        ESP_LOGI(TAG, "agent ended the conversation");
        s_end_req = true;   // closed by session_task (cannot stop the client from its own task)
    } else if (!strcmp(type, "error")) {
        const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(m, "message"));
        ESP_LOGE(TAG, "relay error: %s", t ? t : "?");
    }
    cJSON_Delete(m);
}

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_websocket_event_data_t *d = data;
    static char *txt; static int txt_len;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED: {
        // Disable Nagle: with the peer's delayed ACK, each 2-segment uplink write otherwise waits ~70 ms,
        // and the client lock held meanwhile starves the downlink. The relay socket is our only TCP socket.
        int nd = 0;
        for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; fd++) {
            int one = 1, type = 0; socklen_t tl = sizeof(type);
            if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) == 0 && type == SOCK_STREAM &&
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0) nd++;
        }
        ESP_LOGI(TAG, "relay connected (TCP_NODELAY on %d socket%s)", nd, nd == 1 ? "" : "s");
        wifi_ap_record_t ap = {0};
        esp_wifi_sta_get_ap_info(&ap);
        char hello[220];
        int n = snprintf(hello, sizeof(hello), "{\"type\":\"hello\",\"fw\":\"avatar-fw 1.4\",\"codec\":\"adpcm\",\"sentence\":\"pieces\",\"rssi\":%d,\"presence\":1,\"converse\":1,\"clock\":1,\"asleep\":%d,\"open\":%d}",
                         ap.rssi, s_asleep ? 1 : 0, s_session ? 1 : 0);
        esp_websocket_client_send_text(s_ws, hello, n, pdMS_TO_TICKS(1000));
        g_link_state = LINK_IDLE;
        s_ws_up = true;
        s_open_pending = false;   // "open":1 in the hello: a conversation is open here, the relay opens one if needed
        break;
    }
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        if (s_ws_up) ESP_LOGW(TAG, "relay disconnected");
        s_ws_up = false;
        g_link_state = LINK_OFFLINE;
        audio_play_flush();
        break;
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGW(TAG, "websocket error (handshake status %d)", d ? d->error_handle.esp_ws_handshake_status_code : 0);
        break;
    case WEBSOCKET_EVENT_DATA:
        if (d->op_code == 0x2 || (d->op_code == 0x0 && !txt)) {          // binary (or its continuation)
            {   // ADPCM blocks: the header opens each message, continuations go on with the same state
                static adpcm_state_t dec;
                static int16_t *pcm;   // PSRAM: internal RAM is scarce
                if (!pcm) pcm = heap_caps_malloc(2 * 1024 * 2, MALLOC_CAP_SPIRAM);
                const uint8_t *p = (const uint8_t *)d->data_ptr;
                int len = d->data_len;
                if (d->payload_offset == 0 && len >= ADPCM_HDR) { adpcm_block_start(&dec, p); p += ADPCM_HDR; len -= ADPCM_HDR; }
                while (pcm && len > 0) {
                    int k = len > 1024 ? 1024 : len;
                    adpcm_decode(&dec, p, k, pcm);
                    audio_play_write(pcm, k * 4);
                    s_rx_audio += k * 4;
                    p += k; len -= k;
                }
            }
            s_last_activity = esp_timer_get_time();
            {   // downlink jitter: gaps between speech packets while the agent is talking
                static int64_t last; int64_t now = esp_timer_get_time();
                if (last && now - last > 150000 && now - last < 2000000)
                    ESP_LOGW(TAG, "downlink gap %d ms (buffered %d ms)", (int)((now - last) / 1000), audio_play_buffered_ms());
                last = now;
            }
        } else if (d->op_code == 0x1 || (d->op_code == 0x0 && txt)) {   // text, possibly fragmented
            if (d->payload_offset == 0) { free(txt); txt = malloc(d->payload_len + 1); txt_len = 0; }
            if (txt && txt_len + d->data_len <= d->payload_len) { memcpy(txt + txt_len, d->data_ptr, d->data_len); txt_len += d->data_len; }
            if (txt && txt_len >= d->payload_len) { txt[txt_len] = 0; on_json(txt, txt_len); free(txt); txt = NULL; }
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------- wifi
// Up to two known networks: after 3 failed attempts on one, try the other.
static char *s_ssid[2], *s_pass[2];
static int s_net, s_fail;

static void wifi_use(int i)
{
    wifi_config_t sta = {0};
    strlcpy((char *)sta.sta.ssid, s_ssid[i], sizeof(sta.sta.ssid));
    if (s_pass[i]) strlcpy((char *)sta.sta.password, s_pass[i], sizeof(sta.sta.password));
    sta.sta.threshold.authmode = s_pass[i] && *s_pass[i] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    // with several access points for the network, join the strongest (a fast scan takes the first one heard,
    // sometimes one far away at -89 dBm, where the link to the relay keeps dropping)
    sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_config(WIFI_IF_STA, &sta);
    ESP_LOGI(TAG, "wifi: trying network %d (%s)", i + 1, s_ssid[i]);
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_wifi_off) return;   // turned off on purpose (asleep)
        ESP_LOGW(TAG, "wifi disconnected, retrying");
        if (++s_fail >= 3 && s_ssid[1]) { s_fail = 0; s_net ^= 1; wifi_use(s_net); }
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        s_fail = 0;
        ESP_LOGI(TAG, "wifi up, ip " IPSTR " | internal free %u KB, largest block %u KB", IP2STR(&e->ip_info.ip),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024), (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
        if (s_ws && !s_ws_started) { s_ws_started = true; esp_websocket_client_start(s_ws); }   // the presence link
    }
}

// ---------------------------------------------------------------- tap to talk
// Nothing is connected at rest (ElevenLabs bills open conversations by the minute).
// Top button (BOOT, GPIO0): press to open a conversation, press again to close it.
// It also closes by itself after SESSION_IDLE_S without speech on either side.
#define BTN_GPIO 0
#define SESSION_IDLE_S 30

static void wifi_on(void);

static void session_open(void)
{
    if (s_session) return;
    s_session = true;
    s_last_activity = esp_timer_get_time();
    if (uxQueueMessagesWaiting(s_up) == 0) s_cancel_pending = false;   // nothing queued: no stale cancel may mute this one
    audio_cue(true);
    audio_play_flush();   // a duo line still playing gives way to the user
    ESP_LOGI(TAG, "session: open");
    if (s_ws_up && esp_websocket_client_is_connected(s_ws))
        esp_websocket_client_send_text(s_ws, "{\"type\":\"open\"}", 15, pdMS_TO_TICKS(1000));
    else { s_open_pending = true; wifi_on(); }   // sent on "relay connected"
}

static void session_close(const char *why)
{
    if (!s_session) return;
    s_session = false;
    s_open_pending = false;
    ESP_LOGI(TAG, "session: close (%s)", why);
    // the link stays up (presence): only the conversation closes
    if (s_ws_up && esp_websocket_client_is_connected(s_ws))
        esp_websocket_client_send_text(s_ws, "{\"type\":\"close\"}", 16, pdMS_TO_TICKS(500));
    audio_play_flush();
    g_link_state = s_ws_up ? LINK_IDLE : LINK_OFFLINE;
    audio_cue(false);
}

// ---------------------------------------------------------------- asleep: Wi-Fi kept WIFI_GRACE_S, then off
static void wifi_on(void)
{
    if (!s_wifi_off) return;
    s_wifi_off = false;
    esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_connect();   // the presence link restarts once the address is back
    ESP_LOGI(TAG, "wifi on");
}

void net_asleep(void)
{
    s_asleep = true;
    s_asleep_at = esp_timer_get_time();
    if (s_ws_up && esp_websocket_client_is_connected(s_ws))
        esp_websocket_client_send_text(s_ws, "{\"type\":\"asleep\"}", 17, pdMS_TO_TICKS(500));
}

void net_awake(void)
{
    s_asleep = false;
    if (s_wifi_off) wifi_on();
    else if (s_ws_up && esp_websocket_client_is_connected(s_ws))
        esp_websocket_client_send_text(s_ws, "{\"type\":\"awake\"}", 16, pdMS_TO_TICKS(500));
}

static void wifi_off(void)
{
    ESP_LOGI(TAG, "asleep for %d s: wifi off", WIFI_GRACE_S);
    s_wifi_off = true;
    s_ws_up = false;
    if (s_ws_started) { s_ws_started = false; esp_websocket_client_stop(s_ws); }
    esp_wifi_disconnect();
    esp_wifi_stop();
    g_link_state = LINK_OFFLINE;
}

static void send_heard(void)
{
    // {"type":"heard","rms":[v,...]}: up to 2000 values of 5 digits
    int n = s_listen_n;
    char *js = heap_caps_malloc(40 + n * 7, MALLOC_CAP_SPIRAM);
    s_listen_on = false;
    if (!js) return;
    int k = sprintf(js, "{\"type\":\"heard\",\"rms\":[");
    for (int i = 0; i < n; i++) k += sprintf(js + k, i ? ",%u" : "%u", s_listen[i]);
    k += sprintf(js + k, "]}");
    if (s_ws_up) esp_websocket_client_send_text(s_ws, js, k, pdMS_TO_TICKS(3000));
    ESP_LOGI(TAG, "heard: %d values sent", n);
    free(js);
}

void net_session_close(void) { session_close("sleep"); }
bool net_session_active(void) { return s_session; }
int64_t net_last_activity(void) { return s_last_activity; }
void net_ring(void)
{
    // conversation already up: announce now; otherwise open one (the text goes out on "ready")
    if (s_session && s_ws_up && esp_websocket_client_is_connected(s_ws)) send_ring_text();
    else s_open_req = true;
}

static void session_task(void *arg)
{
    gpio_config_t io = {.pin_bit_mask = 1ULL << BTN_GPIO, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&io);
    int prev = 1;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(30));
        int lvl = gpio_get_level(BTN_GPIO);
        if (prev == 1 && lvl == 0 && g_ringing) {   // pressed while an alarm rings: stop it
            g_ring_ack = true;
            vTaskDelay(pdMS_TO_TICKS(300));
        } else if (prev == 1 && lvl == 0) {   // pressed
            if (g_sleep || g_watch) { g_wake_req = true; session_open(); }   // asleep or watch face: wake, and talk
            else if (s_session) session_close("button"); else session_open();
            vTaskDelay(pdMS_TO_TICKS(300));   // debounce
        }
        prev = lvl;
        {   // while speech is queued, tell the relay how much: it paces long answers to what the ring holds
            static int64_t last_buf;
            int64_t now = esp_timer_get_time();
            int ms = audio_play_buffered_ms();
            if (s_ws_up && ms > 0 && now - last_buf > 1000000) {
                last_buf = now;
                char js[48];
                int n = snprintf(js, sizeof(js), "{\"type\":\"buf\",\"ms\":%d}", ms);
                esp_websocket_client_send_text(s_ws, js, n, pdMS_TO_TICKS(100));
            }
        }
        if (s_listen_on && s_listen_done) send_heard();
        {   // watchdog: the link to the relay has been down a minute while awake: restart its client
            static int64_t down_since;
            int64_t now = esp_timer_get_time();
            if (s_ws_up || !s_ws_started || g_sleep) down_since = 0;
            else if (!down_since) down_since = now;
            else if (now - down_since > 60000000) {
                ESP_LOGW(TAG, "relay link down for a minute: restarting its client");
                esp_websocket_client_stop(s_ws);
                esp_websocket_client_start(s_ws);
                down_since = 0;
            }
        }
        {   // the speaker has emptied (after a line or an answer): the relay waits for this before the next line
            static int64_t empty_since, played_due; static bool had;
            int64_t now = esp_timer_get_time();
            if (audio_play_buffered_ms() > 0) { had = true; empty_since = 0; }
            else if (had) {
                if (!empty_since) empty_since = now;
                else if (now - empty_since > 400000) {
                    had = false;
                    played_due = now;
                }
            }
            // the relay holds the next line until this arrives: a send that times out (the link busy
            // receiving) is tried again, for up to 10 s
            if (played_due && s_ws_up) {
                if (esp_websocket_client_send_text(s_ws, "{\"type\":\"played\"}", 17, pdMS_TO_TICKS(300)) >= 0
                    || now - played_due > 10000000) played_due = 0;
            }
        }
        if (s_asleep && !s_wifi_off && !s_session && esp_timer_get_time() - s_asleep_at > WIFI_GRACE_S * 1000000LL) wifi_off();
        if (s_open_req) { s_open_req = false; if (!s_session) session_open(); }
        if (s_end_req) {   // let the goodbye finish playing first
            if (audio_play_buffered_ms() == 0) { s_end_req = false; session_close("agent hung up"); }
            continue;
        }
        if (s_session && tools_sleep_ready()) {
            session_close("sleep requested");
            continue;
        }
        if (audio_play_buffered_ms() > 0) s_last_activity = esp_timer_get_time();   // silence counts from the end of playback
        if (s_session && audio_play_buffered_ms() == 0 && g_link_state != LINK_THINKING &&
            esp_timer_get_time() - s_last_activity > SESSION_IDLE_S * 1000000LL)
            session_close("silence");
    }
}

// ---------------------------------------------------------------- USB test lines
// logs go straight to the USB serial with a 2 ms timeout: they never wait for the Mac (a blocked log froze the
// 85B's speaker once). Lines: "chrono" (stopwatch screen), "minuteur N" (a timer of N s, shown), "tap x y".
static int log_usb(const char *fmt, va_list ap)
{
    char buf[320];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n <= 0) return n;
    if (n >= (int)sizeof buf) n = sizeof buf - 1;
    usb_serial_jtag_write_bytes(buf, n, pdMS_TO_TICKS(2));
    return n;
}

static void console_task(void *arg)
{
    char line[96];
    int n = 0;
    for (;;) {
        uint8_t c;
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) != 1) continue;
        if (c != '\n' && c != '\r') { if (n < (int)sizeof(line) - 1) line[n++] = c; continue; }
        line[n] = 0;
        int x, y;
        if (!strcmp(line, "chrono")) { g_tv_req = TV_CHRONO; ESP_LOGI(TAG, "usb: stopwatch"); }
        else if (!strncmp(line, "minuteur ", 9) && atoi(line + 9) > 0) {
            chrono_timer_set(atoi(line + 9) * 1000LL, "", true);
            g_tv_req = TV_TIMER;
            ESP_LOGI(TAG, "usb: timer %d s", atoi(line + 9));
        } else if (sscanf(line, "tap %d %d", &x, &y) == 2) { ui_fake_tap(x, y); ESP_LOGI(TAG, "usb: tap %d,%d", x, y); }
        n = 0;
    }
}

void net_start(void)
{
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READONLY, &h) != ESP_OK) { ESP_LOGE(TAG, "no 'cfg' in NVS: run tools/make_cfg.py and flash it"); return; }
    char *ssid = cfg_str(h, "wifi_ssid"), *pass = cfg_str(h, "wifi_pass"), *url = cfg_str(h, "relay_url");
    char *ssid2 = cfg_str(h, "wifi_ssid2"), *pass2 = cfg_str(h, "wifi_pass2");
    char *cf_id = cfg_str(h, "cf_id"), *cf_secret = cfg_str(h, "cf_secret"), *token = cfg_str(h, "dev_token");
    nvs_close(h);
    if (!ssid || !url || !token) { ESP_LOGE(TAG, "cfg incomplete (wifi_ssid, relay_url, dev_token required)"); return; }
    ESP_LOGI(TAG, "relay %s, CF Access %s", url, (cf_id && cf_secret) ? "on" : "off");

    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL);
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_ssid[0] = ssid; s_pass[0] = pass; s_ssid[1] = ssid2; s_pass[1] = pass2;
    wifi_use(0);
    esp_wifi_set_ps(WIFI_PS_NONE);   // low latency audio
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_connect();

    size_t hl = 64 + strlen(token) + (cf_id ? strlen(cf_id) : 0) + (cf_secret ? strlen(cf_secret) : 0);
    s_headers = malloc(hl + 64);
    int n = snprintf(s_headers, hl + 64, "X-Device-Token: %s\r\n", token);
    if (cf_id && cf_secret) snprintf(s_headers + n, hl + 64 - n, "CF-Access-Client-Id: %s\r\nCF-Access-Client-Secret: %s\r\n", cf_id, cf_secret);

    esp_websocket_client_config_t wcfg = {
        .uri = url,
        .headers = s_headers,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .reconnect_timeout_ms = 3000,
        .network_timeout_ms = 20000,
        .ping_interval_sec = 15,
        .pingpong_timeout_sec = 45,   // the link stays up: a dead one is seen within 45 s
        .enable_close_reconnect = true,   // without it, a close seen while waiting ends the client task for good (no reconnect)
        .task_stack = 6144,
        .task_prio = 10,
    };
    s_ws = esp_websocket_client_init(&wcfg);
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);

    for (int i = 0; i < 3; i++) s_utt_buf[i] = heap_caps_malloc(UTT_MAX * 2, MALLOC_CAP_SPIRAM);
    s_up = xQueueCreateWithCaps(16, sizeof(utt_t), MALLOC_CAP_SPIRAM);   // internal RAM is scarce
    xTaskCreatePinnedToCore(uplink_task, "uplink", 4096, NULL, 6, NULL, 0);
    xTaskCreatePinnedToCore(session_task, "session", 4096, NULL, 5, NULL, 0);
    tools_init();
    usb_serial_jtag_driver_config_t uj = {.rx_buffer_size = 256, .tx_buffer_size = 2048};
    if (usb_serial_jtag_driver_install(&uj) == ESP_OK) {
        esp_log_set_vprintf(log_usb);
        xTaskCreatePinnedToCoreWithCaps(console_task, "usbcmd", 3072, NULL, 3, NULL, 0, MALLOC_CAP_SPIRAM);
    }
    s_ws_started = true;
    esp_websocket_client_start(s_ws);   // presence link: it connects as soon as Wi-Fi is up, and stays up while awake
    ESP_LOGI(TAG, "ready: press the top button to talk");
    audio_set_frame_cb(on_mic_frame);
}
