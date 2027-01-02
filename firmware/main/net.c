// Wi-Fi station + WebSocket link to the relay.
// Config lives in NVS namespace "cfg" (written from the Mac by tools/make_cfg.py, never in the source):
//   wifi_ssid, wifi_pass, relay_url, cf_id, cf_secret, dev_token
// Uplink: 20 ms AEC-cleaned PCM16 frames (640 B). Downlink: PCM16 frames -> speaker ring, JSON -> state.

#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/idf_additions.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "ui.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs.h"
#include "esp_heap_caps.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "motion.h"
#include "msg.h"
int batt_mv(void), batt_pct(void), batt_ma(void);   // main.c (BQ27220 gauge)
#include "lwip/sockets.h"
#include "esp_websocket_client.h"
#include "cJSON.h"
#include "audio.h"
#include "adpcm.h"
#include "net.h"
#include "clockface.h"
#include "board.h"
#if defined(BOARD_06)
#define FW_HELLO "4.2-06"
#else
#define FW_HELLO "4.2"
#endif
#include "tools.h"

static const char *TAG = "net";
// a number drawn at start-up: the relay resumes a conversation only for the same run of the watch
static uint32_t boot_id(void)
{
    static uint32_t id;
    if (!id) id = esp_random() | 1;
    return id;
}

#define FRAME_BYTES 640

volatile int g_link_state = LINK_OFFLINE;
static esp_websocket_client_handle_t s_ws;
static volatile bool s_ws_up;
static QueueHandle_t s_up;   // pieces of sentences waiting to be sent
static int64_t s_mic_t0;
static int s_st_gap_max, s_st_gaps, s_st_up_max;
static char *s_headers;
static volatile uint32_t s_rx_audio;
static volatile int64_t s_last_activity;   // last real speech (either side)
static volatile bool s_session;            // a conversation is open (button pressed)
static volatile bool s_end_req, s_open_req;
volatile bool g_sleep, g_wake_req, g_conte_req;
static volatile bool s_wifi_off;   // stopped on purpose while asleep

// Presence link (duo mode on the relay): while the watch is awake the link to the relay stays up between
// conversations, so the relay can have Lapinou say a line (the other character's message, a duo scene) or ask
// the microphone how loud the other watch sounds. A conversation is opened and closed over it with "open" /
// "close". Asleep, the watch keeps Wi-Fi WIFI_GRACE_S (a message can still wake it), then turns it off.
#define WIFI_GRACE_S 180
static volatile bool s_ws_started, s_asleep, s_open_pending;
static volatile int64_t s_asleep_at;

// Battery mode (06 on battery, see net_set_battery): Wi-Fi is off unless the user just did something (the top
// button, a tap, waking him up). It goes off again BATT_WIFI_S after the last use: the end of a conversation,
// the last tap, the last word from the relay. Nothing else turns it on: the relay cannot reach the watch then.
#define BATT_WIFI_S 60
#if defined(BOARD_06)
#define GRACE_OFF s_batt   // the 06 on USB keeps its Wi-Fi, asleep or on the watch face (Brice's rule)
#else
#define GRACE_OFF true
#endif
static volatile bool s_batt;           // on battery (the 06's power chip says no USB)
static volatile int64_t s_user_t;      // last user action that wants the network
static int64_t s_wifi_on_t;            // when Wi-Fi was last turned on (the reconnection delay in the logs)
volatile int g_power_force = -1;
volatile int g_flick_req = -1, g_glance_req = -1;   // USB console "reglage": applied by the display loop       // USB console "power": 1 battery, 0 USB, -1 as the power chip says
static void wifi_on(const char *why);
#define LISTEN_MAX 2000             // 40 s of loudness values, one per 20 ms
static uint16_t *s_listen;          // what the microphone heard, for the relay's proximity test
static volatile int s_listen_n, s_listen_max;
static volatile bool s_listen_on, s_listen_done;

static uint16_t isqrt64(int64_t m)
{
    uint32_t lo = 0, hi = 65535;
    while (lo < hi) { uint32_t mid = (lo + hi + 1) / 2; if ((int64_t)mid * mid <= m) lo = mid; else hi = mid - 1; }
    return lo;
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
// Sentences: the watch listens for a sentence (it starts when the voice is loud for 60 ms and ends after
// 600 ms of quiet) and sends it in pieces while it is being said, then a "sentence_end" message. The relay
// keeps the pieces and gives the agent the whole sentence at once, so a Wi-Fi stall only delays it, never
// cuts it in the middle, and most of it is already on the NAS when the user stops talking. Nothing is
// recorded while Lapinou speaks: he never hears himself (a short press on BOOT stops him, see session_task).
#define SR_UP 16000
#define FRAME_SAMPLES_UP (FRAME_BYTES / 2)
#define UTT_MAX (SR_UP * 15)        // 15 s per sentence
#define PRE_FRAMES 15               // 300 ms kept before the start
#define START_RMS 250
#define START_FRAMES 3
#define END_RMS 150
#define END_FRAMES 30               // 600 ms of quiet ends the sentence
#define PIECE_FRAMES 16             // 320 ms per piece sent while talking
#define MIN_VOICE_FRAMES 6          // shorter is a knock, not speech
#define ECHO_TAIL_US 500000         // after Lapinou has spoken, the room still rings a little
enum { PIECE, PIECE_END, PIECE_CANCEL };
typedef struct { int16_t *pcm; int samples; int kind; } utt_t;
static int16_t *s_utt_buf[3];       // sentences rotate: a piece of the previous one may still be in the queue
static volatile int s_up_drops;

// A Wi-Fi stall can block the uplink for seconds while the queue fills. The relay only closes a sentence on
// its "sentence_end" / "sentence_cancel", so a lost marker would glue the next sentence to this one: the last
// queue slot is kept for markers, a sentence that lost a piece ends with a cancel, and if even a marker cannot
// be queued (or a send failed), uplink_task sends a cancel once it has emptied the queue.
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

static volatile bool s_mic_rec;   // the user is speaking (a sentence is being recorded)
bool net_user_talking(void) { return s_mic_rec; }
int64_t net_sentence_end_us(void) { return s_mic_t0; }

static void on_mic_frame(const int16_t *pcm, int samples)
{
    static int16_t *pre;            // last PRE_FRAMES frames
    static int pre_pos, loud, quiet, voice, cur, len, sent;
    static bool rec;
    static int64_t spoke_t;
    if (!pre) pre = heap_caps_malloc(PRE_FRAMES * FRAME_BYTES, MALLOC_CAP_SPIRAM);
    s_mic_rec = rec;
    if (s_listen_on && s_listen && !s_listen_done) {   // proximity test: loudness only, never the sound itself
        int64_t e2 = 0;
        for (int i = 0; i < samples; i++) e2 += (int32_t)pcm[i] * pcm[i];
        s_listen[s_listen_n++] = isqrt64(e2 / samples);
        if (s_listen_n >= s_listen_max) s_listen_done = true;
    }
    if (!s_ws_up || !s_session || !pre || !s_utt_buf[2]) { rec = false; loud = 0; return; }
    int64_t now = esp_timer_get_time();
    if (audio_play_buffered_ms() > 0 || audio_sfx_buffered_ms() > 0 || audio_answer_open()) spoke_t = now;   // speech, a sound, or an answer not over
    if (now - spoke_t < ECHO_TAIL_US) {   // Lapinou is talking
        if (rec) { rec = false; up_piece(NULL, 0, PIECE_CANCEL); cur = (cur + 1) % 3; }
        loud = 0;
        return;
    }
    int64_t e = 0;
    for (int i = 0; i < samples; i++) e += (int32_t)pcm[i] * pcm[i];
    int rms2 = e / samples;
    if (!rec) {
        memcpy(pre + pre_pos * FRAME_SAMPLES_UP, pcm, FRAME_BYTES);
        pre_pos = (pre_pos + 1) % PRE_FRAMES;
        loud = rms2 > START_RMS * START_RMS ? loud + 1 : 0;
        if (loud < START_FRAMES) return;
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
        ESP_LOGI(TAG, "mic: sentence of %d ms ends", len * 1000 / SR_UP);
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
        if (!s_ws_up || !esp_websocket_client_is_connected(s_ws)) {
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
        if (r < 0) s_cancel_pending = true;   // a piece or a marker did not go out: close that sentence
        if (s_cancel_pending && uxQueueMessagesWaiting(s_up) == 0) {
            const char *js = "{\"type\":\"sentence_cancel\"}";
            esp_websocket_client_send_text(s_ws, js, strlen(js), pdMS_TO_TICKS(20000));
            s_cancel_pending = false;   // even if it failed: the link is broken then, and the relay starts afresh
        }
        int dt = (int)((esp_timer_get_time() - t0) / 1000);
        if (dt > s_st_up_max) s_st_up_max = dt;
        if (r < 0) ESP_LOGW(TAG, "uplink: send failed after %d ms", dt);
        else if (u.kind == PIECE_END)
            ESP_LOGI(TAG, "uplink: sentence on the relay %d ms after it ended", (int)((esp_timer_get_time() - s_mic_t0) / 1000));
    }
}

// link quality for the current conversation, sent to the relay every 10 s (bench without the USB cable)
static int s_moves, s_roams;   // since boot
static volatile int64_t s_rx_t;   // last message from the relay (a duo scene goes on between conversations)
static unsigned s_st_ur0;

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

// the language he speaks now: the household's, from the relay ({"type":"lang"}); an older relay sends none, then it is
// guessed from his last sentence. His recorded phrases and the screen texts follow it.
static volatile bool s_lang_en;
static bool s_lang_relay;   // the relay said which language: no more guessing
bool net_lang_en(void)
{
    static bool loaded;
    if (!loaded) {
        loaded = true;
        nvs_handle_t h;
        uint8_t v;
        if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) { if (nvs_get_u8(h, "lang_en", &v) == ESP_OK) s_lang_en = v; nvs_close(h); }
    }
    return s_lang_en;
}
static bool looks_english(const char *t)
{
    static const char *const fr[] = {" le ", " la ", " les ", " tu ", " je ", " est ", " pas ", "c'est", " un ", " une ", " et ", "é", "è", "à", "ç", "ê"};
    static const char *const en[] = {" the ", " you ", " is ", " it's", " and ", " a ", " to ", " of ", " that ", " what ", "I'm", " are "};
    int f = 0, e = 0;
    for (size_t i = 0; i < sizeof(fr) / sizeof(fr[0]); i++) if (strstr(t, fr[i])) f++;
    for (size_t i = 0; i < sizeof(en) / sizeof(en[0]); i++) if (strstr(t, en[i])) e++;
    return e > f;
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
    } else if (!strcmp(type, "activity")) {   // the relay runs a tool: reading (emails, web, agenda) or acting
        const char *v = cJSON_GetStringValue(cJSON_GetObjectItem(m, "value"));
        g_activity = v && !strcmp(v, "read") ? ACTIVITY_READ : v && (!strcmp(v, "act") || !strcmp(v, "zoe")) ? ACTIVITY_ACT : ACTIVITY_NONE;
        g_activity_t = esp_timer_get_time();
        if (v && !strcmp(v, "zoe")) g_zoe_t = g_activity_t;   // Zoetropes: painting at the easel
    } else if (!strcmp(type, "audio_end")) {   // the whole answer is here: play it
        audio_speech_release();
    } else if (!strcmp(type, "interrupt")) {
        audio_play_flush();
        ESP_LOGI(TAG, "interrupt: playback flushed");
    } else if (!strcmp(type, "user_text") || !strcmp(type, "agent_text")) {
        const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(m, "text"));
        ESP_LOGI(TAG, "%s: %s", type[0] == 'u' ? "you" : "agent", t ? t : "");
        if (t && type[0] == 'a' && strlen(t) > 12 && !s_lang_relay) {
            bool en = looks_english(t);
            if (en != s_lang_en) {   // kept: offline (no Wi-Fi yet), he speaks the language he last spoke
                s_lang_en = en;
                nvs_handle_t h;
                if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "lang_en", en); nvs_commit(h); nvs_close(h); }
            }
        }
        if (t && strcmp(t, "...")) s_last_activity = esp_timer_get_time();
    } else if (!strcmp(type, "lang")) {   // the household's language (sent with each hello and when it changes)
        const char *c = cJSON_GetStringValue(cJSON_GetObjectItem(m, "code"));
        bool en = c && !strncmp(c, "en", 2);
        s_lang_relay = true;
        net_lang_en();   // (loads the saved one first)
        if (en != s_lang_en) {
            s_lang_en = en;
            nvs_handle_t h;
            if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "lang_en", en); nvs_commit(h); nvs_close(h); }
        }
        ESP_LOGI(TAG, "language: %s", en ? "English" : "French");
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
    } else if (!strcmp(type, "clock")) {   // the time and the user's time zone (watch mode)
        cJSON *e = cJSON_GetObjectItem(m, "epoch");
        tools_set_clock(cJSON_IsNumber(e) ? (int64_t)e->valuedouble : 0, cJSON_GetStringValue(cJSON_GetObjectItem(m, "tz")),
                        cJSON_GetStringValue(cJSON_GetObjectItem(m, "zone")));
    } else if (!strcmp(type, "weather")) {   // the weather now where the user lives (the weather films)
        const char *sky = cJSON_GetStringValue(cJSON_GetObjectItem(m, "sky"));
        msg_set_weather(sky);
        ESP_LOGI(TAG, "weather now: %s", sky ? sky : "?");
    } else if (!strcmp(type, "days")) {   // the user's birthday, from the relay's memory ("MM-DD")
        const char *b = cJSON_GetStringValue(cJSON_GetObjectItem(m, "birthday"));
        int mo, d;
        if (b && sscanf(b, "%d-%d", &mo, &d) == 2 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31) msg_set_birthday(mo - 1, d);
        else msg_set_birthday(-1, -1);
    } else if (!strcmp(type, "hold")) {   // duo: a scene is being played with the other watch, do not doze off meanwhile
        s_last_activity = esp_timer_get_time();
    } else if (!strcmp(type, "converse")) {   // duo: a character asked the user something, his answer is awaited
        if (!g_sleep && !s_session) { ESP_LOGI(TAG, "conversation opened by the relay"); s_open_req = true; }
    } else if (!strcmp(type, "wake")) {   // the relay wakes Lapinou (a message from the other character)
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
        if (s_wifi_on_t) { ESP_LOGI(TAG, "relay reached %lld ms after Wi-Fi was turned on", (esp_timer_get_time() - s_wifi_on_t) / 1000); s_wifi_on_t = 0; }
        wifi_ap_record_t ap = {0};
        esp_wifi_sta_get_ap_info(&ap);
        char hello[220];
        int n = snprintf(hello, sizeof(hello), "{\"type\":\"hello\",\"fw\":\"lapinoo " FW_HELLO "\",\"codec\":\"adpcm\",\"sentence\":\"pieces\",\"resume\":1,\"boot\":%u,\"rssi\":%d,\"presence\":1,\"converse\":1,\"clock\":1,\"msg\":1,\"asleep\":%d,\"open\":%d}",
                         (unsigned)boot_id(), ap.rssi, s_asleep ? 1 : 0, s_session ? 1 : 0);
        esp_websocket_client_send_text(s_ws, hello, n, pdMS_TO_TICKS(1000));
        g_link_state = LINK_IDLE;
        s_ws_up = true;
        // "open":1: a conversation is open here (the button was pressed before the link was up, or the link
        // dropped): the relay resumes the one it kept, or opens one
        s_open_pending = false;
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
        if (d->op_code == 0x2) s_rx_t = esp_timer_get_time();   // speech from the relay (a duo line, a message, an answer)
        if (d->op_code == 0x2 || (d->op_code == 0x0 && !txt)) {          // binary (or its continuation)
            {   // ADPCM blocks: the header opens each message, continuations go on with the same state
                static adpcm_state_t dec;
                static int16_t *pcm;   // PSRAM: internal RAM is scarce
                if (!pcm) pcm = heap_caps_malloc(2 * 1024 * 2, MALLOC_CAP_SPIRAM);
                const uint8_t *p = (const uint8_t *)d->data_ptr;
                int len = d->data_len;
                if (d->payload_offset == 0 && len >= ADPCM_HDR) { adpcm_block_start(&dec, p); p += ADPCM_HDR; len -= ADPCM_HDR; }
                while (len > 0) {
                    int k = len > 1024 ? 1024 : len;
                    adpcm_decode(&dec, p, k, pcm);
                    audio_speech_write(pcm, k * 4);
                    s_rx_audio += k * 4;
                    p += k; len -= k;
                }
            }
            s_last_activity = esp_timer_get_time();
            {   // downlink jitter: gaps between speech packets while the agent is talking
                static int64_t last; int64_t now = esp_timer_get_time();
                if (last && now - last > 150000 && now - last < 2000000) {
                    int g = (int)((now - last) / 1000);
                    if (g > s_st_gap_max) s_st_gap_max = g;
                    if (g > 300) s_st_gaps++;
                }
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
// Known networks: the ones added from the setup page (NVS "wifi", newest first) and the one or two written
// by make_cfg.py ("cfg"). At start and on waking the watch scans and joins the strongest known network in
// range. When none is in range, or joining keeps failing, it opens its own network LAPINOO-XXXX with a setup
// page at http://192.168.4.1 (see "setup portal" below) and Lapinou shows how to join it in a bubble.
#define MAX_NETS 6
#define MAX_SAVED 4
static char *s_ssid[MAX_NETS], *s_pass[MAX_NETS];
static int s_nnets;
static int s_vis[MAX_NETS], s_nvis, s_vi;   // known networks in range (strongest first), the one in use
static int s_fail, s_fail_run;              // failures in a row: on this network, since this join began
static bool s_joined;                       // got an address since this join began
static volatile bool s_portal;
static wifi_ap_record_t *s_aps;             // last scan, strongest first, one entry per name
static uint16_t s_naps;
static void portal_start(void);

static void wifi_use(int i)
{
    wifi_config_t sta = {0};
    strlcpy((char *)sta.sta.ssid, s_ssid[i], sizeof(sta.sta.ssid));
    if (s_pass[i]) strlcpy((char *)sta.sta.password, s_pass[i], sizeof(sta.sta.password));
    sta.sta.threshold.authmode = s_pass[i] && *s_pass[i] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    // several access points share the SSID: scan every channel and join the strongest (the default joins the
    // first one found, which gave -77..-83 dBm). 802.11k/v stay off: they cost internal RAM that TLS needs
    sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_config(WIFI_IF_STA, &sta);
    ESP_LOGI(TAG, "wifi: trying %s", s_ssid[i]);
}

static void wifi_scan(void)
{
    wifi_scan_config_t sc = {.show_hidden = false};
    uint16_t n = 0;
    if (esp_wifi_scan_start(&sc, true) != ESP_OK || esp_wifi_scan_get_ap_num(&n) != ESP_OK) { s_naps = 0; return; }
    if (n > 30) n = 30;
    wifi_ap_record_t *ap = heap_caps_calloc(n ? n : 1, sizeof(*ap), MALLOC_CAP_SPIRAM);
    if (!ap) { esp_wifi_clear_ap_list(); s_naps = 0; return; }
    esp_wifi_scan_get_ap_records(&n, ap);
    for (int i = 1; i < n; i++)   // strongest first
        for (int j = i; j > 0 && ap[j].rssi > ap[j - 1].rssi; j--) { wifi_ap_record_t t = ap[j]; ap[j] = ap[j - 1]; ap[j - 1] = t; }
    int k = 0;   // one entry per name (mesh networks have several access points)
    for (int i = 0; i < n; i++) {
        if (!ap[i].ssid[0]) continue;
        bool dup = false;
        for (int j = 0; j < k && !dup; j++) dup = !strcmp((char *)ap[j].ssid, (char *)ap[i].ssid);
        if (!dup) ap[k++] = ap[i];
    }
    wifi_ap_record_t *old = s_aps;
    s_aps = ap; s_naps = k;
    free(old);
    ESP_LOGI(TAG, "wifi: %d networks in range", k);
}

static int known_in_range(void)
{
    s_nvis = 0;
    for (int a = 0; a < s_naps && s_nvis < MAX_NETS; a++)
        for (int i = 0; i < s_nnets; i++)
            if (!strcmp((char *)s_aps[a].ssid, s_ssid[i]) && s_nvis < MAX_NETS) s_vis[s_nvis++] = i;   // every entry of that name, newest first
    return s_nvis;
}

// battery: Wi-Fi comes back often for short uses. The access point of the last join is tried first, straight
// on its channel, without the 2.5 s scan (and the 2.5 s of the join's own scan of every channel); if that
// fails once, the usual scan and join follow.
static int s_last_net = -1;
static uint8_t s_last_bssid[6], s_last_ch;
static volatile bool s_fast;

// scan, then join the strongest known network in range, or open the setup network
static void wifi_begin_task(void *arg)
{
    if (arg && s_last_net >= 0 && !s_wifi_off && !s_portal) {
        wifi_config_t sta = {0};
        strlcpy((char *)sta.sta.ssid, s_ssid[s_last_net], sizeof(sta.sta.ssid));
        if (s_pass[s_last_net]) strlcpy((char *)sta.sta.password, s_pass[s_last_net], sizeof(sta.sta.password));
        sta.sta.threshold.authmode = s_pass[s_last_net] && *s_pass[s_last_net] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        memcpy(sta.sta.bssid, s_last_bssid, 6);
        sta.sta.bssid_set = 1;
        sta.sta.channel = s_last_ch;
        sta.sta.scan_method = WIFI_FAST_SCAN;
        esp_wifi_set_config(WIFI_IF_STA, &sta);
        s_fast = true;
        s_fail = s_fail_run = 0; s_joined = false;
        ESP_LOGI(TAG, "wifi: quick join of %s (channel %d, the last access point)", s_ssid[s_last_net], s_last_ch);
        esp_wifi_connect();
        vTaskDelete(NULL);
    }
    wifi_scan();
    if (!s_wifi_off && !s_portal) {
        if (!known_in_range()) {
            ESP_LOGW(TAG, "wifi: no known network in range");
            portal_start();
        } else {
            s_vi = 0; s_fail = s_fail_run = 0; s_joined = false;
            wifi_use(s_vis[0]);
            esp_wifi_connect();
        }
    }
    vTaskDelete(NULL);
}

static void wifi_begin(void) { xTaskCreatePinnedToCore(wifi_begin_task, "wifijoin", 4096, NULL, 4, NULL, 0); }
static void wifi_begin_quick(void) { xTaskCreatePinnedToCore(wifi_begin_task, "wifijoin", 4096, (void *)1, 4, NULL, 0); }

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_wifi_off || s_portal) return;   // stopped on purpose (asleep), or showing the setup network
        if (s_fast) { s_fast = false; s_last_net = -1; ESP_LOGW(TAG, "wifi: quick join failed, scanning"); wifi_begin(); return; }
        ESP_LOGW(TAG, "wifi disconnected, retrying");
        // never joined since this start: the password is probably wrong, or the network is gone
        if (!s_joined && ++s_fail_run >= 4 * s_nvis + 4) { ESP_LOGW(TAG, "wifi: cannot join"); portal_start(); return; }
        if (++s_fail >= 3 && s_nvis > 1) { s_fail = 0; s_vi = (s_vi + 1) % s_nvis; wifi_use(s_vis[s_vi]); }
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        s_fail = s_fail_run = 0; s_joined = true;
        s_fast = false;
        {   // remembered for the next quick join
            wifi_ap_record_t ap = {0};
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                for (int i = 0; i < s_nnets; i++) if (!strcmp((char *)ap.ssid, s_ssid[i])) { s_last_net = i; break; }
                memcpy(s_last_bssid, ap.bssid, 6); s_last_ch = ap.primary;
            }
        }
        ESP_LOGI(TAG, "wifi up, ip " IPSTR " | internal free %u KB, largest block %u KB", IP2STR(&e->ip_info.ip),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024), (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
        if (s_wifi_on_t) ESP_LOGI(TAG, "wifi joined %lld ms after it was turned on", (esp_timer_get_time() - s_wifi_on_t) / 1000);
        if (s_ws && !s_ws_started) { s_ws_started = true; esp_websocket_client_start(s_ws); }   // the presence link
    }
}

// ---------------------------------------------------------------- setup portal
// Open network LAPINOO-XXXX (last MAC bytes). Every name lookup answers 192.168.4.1, and every page but the
// setup one redirects there, so phones show the page by themselves when they join. Submitting saves the
// network (first in the list) and restarts the watch, which then joins it.
static httpd_handle_t s_httpd;
static char s_ap_name[20];
static bool s_portal_keep;   // opened from the settings (or USB) while online: closes itself when unused

static void nets_load(void)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) != ESP_OK) return;
    for (int i = 0; i < MAX_SAVED && s_nnets < MAX_NETS; i++) {
        char k[4] = {'s', '0' + i, 0}, kp[4] = {'p', '0' + i, 0};
        char *ss = cfg_str(h, k);
        if (!ss) break;
        s_ssid[s_nnets] = ss; s_pass[s_nnets] = cfg_str(h, kp); s_nnets++;
    }
    nvs_close(h);
}

static bool nets_save(const char *ssid, const char *pass)
{
    char *os[MAX_SAVED] = {0}, *op[MAX_SAVED] = {0};
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) return false;
    int n = 0;
    for (int i = 0; i < MAX_SAVED; i++) {
        char k[4] = {'s', '0' + i, 0}, kp[4] = {'p', '0' + i, 0};
        char *ss = cfg_str(h, k);
        if (!ss) break;
        if (!strcmp(ss, ssid)) { free(ss); continue; }   // same name: replaced by the new one
        os[n] = ss; op[n] = cfg_str(h, kp); n++;
    }
    nvs_erase_all(h);
    nvs_set_str(h, "s0", ssid); nvs_set_str(h, "p0", pass);
    for (int i = 0; i < n && i < MAX_SAVED - 1; i++) {
        char k[4] = {'s', '1' + i, 0}, kp[4] = {'p', '1' + i, 0};
        nvs_set_str(h, k, os[i]); nvs_set_str(h, kp, op[i] ? op[i] : "");
    }
    esp_err_t e = nvs_commit(h);
    nvs_close(h);
    for (int i = 0; i < n; i++) { free(os[i]); free(op[i]); }
    return e == ESP_OK;
}

static const char PAGE_HEAD[] =
    "<!DOCTYPE html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Lapinoo Wi-Fi</title><style>"
    "body{font-family:-apple-system,system-ui,sans-serif;background:#fbf6ee;color:#4b3228;margin:0 auto;padding:22px;max-width:440px}"
    "h1{font-size:24px;margin:4px 0 14px}h2{font-size:17px;margin:26px 0 6px}"
    "label{display:block;margin:14px 0 6px;font-weight:600}"
    "input{width:100%;box-sizing:border-box;font-size:17px;padding:12px;border:2px solid #dcc8b6;border-radius:12px;background:#fff;color:inherit}"
    "button{margin-top:20px;width:100%;font-size:18px;padding:14px;border:0;border-radius:12px;background:#c8643f;color:#fff;font-weight:700}"
    "ul{list-style:none;padding:0;margin:0}li{display:flex;justify-content:space-between;gap:10px;padding:13px 14px;margin:7px 0;"
    "background:#fff;border-radius:12px;border:1px solid #eadccc;cursor:pointer}li span{overflow-wrap:anywhere}"
    "small{color:#a08876;white-space:nowrap}.c{font-weight:400;display:flex;gap:8px;align-items:center}.c input{width:auto}"
    "a{color:#c8643f}p{line-height:1.45}</style></head><body>";

static void html_esc(char *d, size_t n, const char *s)
{
    size_t k = 0;
    for (; *s && k + 7 < n; s++) {
        const char *r = *s == '&' ? "&amp;" : *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '"' ? "&quot;" : *s == '\'' ? "&#39;" : NULL;
        if (r) { strcpy(d + k, r); k += strlen(r); } else d[k++] = *s;
    }
    d[k] = 0;
}

static esp_err_t page_root(httpd_req_t *req)
{
    char q[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && strstr(q, "scan")) wifi_scan();
    size_t cap = 6000 + s_naps * 400;
    char *b = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!b) return httpd_resp_send_500(req);
    int n = snprintf(b, cap, "%s<h1>Lapinoo Wi-Fi</h1><form method=post action=/save>"
                     "<label for=s>SSID</label><input id=s name=s maxlength=32 autocapitalize=none autocorrect=off spellcheck=false required>"
                     "<label for=p>Password</label><input id=p name=p type=password maxlength=63>"
                     "<label class=c><input type=checkbox onclick=\"p.type=this.checked?'text':'password'\">Show password</label>"
                     "<button type=submit>Submit</button></form><h2>Nearby networks</h2><ul>", PAGE_HEAD);
    for (int i = 0; i < s_naps && n < (int)cap - 400; i++) {
        char e[200];
        html_esc(e, sizeof(e), (char *)s_aps[i].ssid);
        int r = s_aps[i].rssi, bars = r > -55 ? 4 : r > -67 ? 3 : r > -78 ? 2 : 1;
        static const char *const sig[5] = {"", "\u25CF\u25CB\u25CB\u25CB", "\u25CF\u25CF\u25CB\u25CB", "\u25CF\u25CF\u25CF\u25CB", "\u25CF\u25CF\u25CF\u25CF"};
        n += snprintf(b + n, cap - n, "<li data-s=\"%s\"><span>%s</span><small>%s%s</small></li>", e, e,
                      s_aps[i].authmode == WIFI_AUTH_OPEN ? "" : "\U0001F512 ", sig[bars]);
    }
    n += snprintf(b + n, cap - n, "</ul><p><a href='/?scan=1'>Refresh the list</a></p>"
                  "<script>document.querySelectorAll('li').forEach(e=>e.onclick=()=>{s.value=e.dataset.s;p.focus()})</script></body></html>");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, b, n);
    free(b);
    return ESP_OK;
}

static void url_decode(char *s)
{
    char *d = s;
    for (; *s; s++) {
        if (*s == '+') *d++ = ' ';
        else if (*s == '%' && s[1] && s[2]) { char h[3] = {s[1], s[2], 0}; *d++ = (char)strtol(h, NULL, 16); s += 2; }
        else *d++ = *s;
    }
    *d = 0;
}

static bool form_field(const char *body, const char *key, char *out, size_t n)
{
    size_t kl = strlen(key);
    for (const char *p = body; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char *v = p + kl + 1, *e = strchr(v, '&');
            size_t l = e ? (size_t)(e - v) : strlen(v);
            if (l >= n) l = n - 1;
            memcpy(out, v, l); out[l] = 0;
            url_decode(out);
            return true;
        }
    }
    return false;
}

static void restart_cb(void *arg) { esp_restart(); }

static esp_err_t page_save(httpd_req_t *req)
{
    char body[400] = "", ssid[100] = "", pass[200] = "", msg[480];
    int got = 0, len = req->content_len < sizeof(body) - 1 ? req->content_len : sizeof(body) - 1;
    while (got < len) { int r = httpd_req_recv(req, body + got, len - got); if (r <= 0) break; got += r; }
    body[got] = 0;
    form_field(body, "s", ssid, sizeof(ssid));
    form_field(body, "p", pass, sizeof(pass));
    size_t sl = strlen(ssid), pl = strlen(pass);
    const char *err = !sl || sl > 32 ? "Please enter the network name (SSID)." :
                      pl && (pl < 8 || pl > 63) ? "A Wi-Fi password has 8 to 63 characters." : NULL;
    bool ok = !err && nets_save(ssid, pass);
    char e[200];
    html_esc(e, sizeof(e), ssid);
    if (ok) snprintf(msg, sizeof(msg), "<h1>Thank you!</h1><p>Lapinoo restarts and joins <b>%s</b>. "
                     "If it cannot, its own network LAPINOO comes back in about a minute.</p>", e);
    else snprintf(msg, sizeof(msg), "<h1>Oops</h1><p>%s</p><p><a href='/'>Back</a></p>", err ? err : "Could not save.");
    httpd_resp_sendstr_chunk(req, PAGE_HEAD);
    httpd_resp_sendstr_chunk(req, msg);
    httpd_resp_sendstr_chunk(req, "</body></html>");
    httpd_resp_sendstr_chunk(req, NULL);
    if (ok) {
        ESP_LOGI(TAG, "setup: network %s saved, restarting", ssid);
        static esp_timer_handle_t t;
        esp_timer_create_args_t ta = {.callback = restart_cb, .name = "restart"};
        if (!t) esp_timer_create(&ta, &t);
        esp_timer_start_once(t, 2000000);
    }
    return ESP_OK;
}

static esp_err_t page_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// every A query gets 192.168.4.1; while nobody uses the setup network, look for a known one every 2 min
static void dns_task(void *arg)
{
    int sk = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY)};
    bind(sk, (struct sockaddr *)&a, sizeof(a));
    struct timeval tv = {.tv_sec = 1};
    setsockopt(sk, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t b[512];
    int64_t next_look = esp_timer_get_time() + 120000000;
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(sk, b, sizeof(b) - 16, 0, (struct sockaddr *)&from, &fl);
        if (n > 12 && s_portal && !(b[2] & 0x80) && b[4] == 0 && b[5] == 1) {   // a query with one question
            int q = 12;
            while (q < n && b[q]) q += b[q] + 1;
            q += 5;                                                            // end byte, type, class
            if (q <= n) {
                bool is_a = b[q - 4] == 0 && b[q - 3] == 1;
                b[2] = 0x81; b[3] = 0x80;                                     // response, no error
                b[6] = 0; b[7] = is_a; b[8] = b[9] = b[10] = b[11] = 0;
                n = q;
                if (is_a) {
                    static const uint8_t ans[16] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, 192, 168, 4, 1};
                    memcpy(b + n, ans, 16); n += 16;
                }
                sendto(sk, b, n, 0, (struct sockaddr *)&from, fl);
            }
        }
        if (s_portal && esp_timer_get_time() > next_look) {
            next_look = esp_timer_get_time() + 120000000;
            wifi_sta_list_t l = {0};
            if (esp_wifi_ap_get_sta_list(&l) == ESP_OK && l.num == 0 && s_portal_keep) {
                ESP_LOGI(TAG, "setup: nobody joined, closing the setup network");
                s_portal = false; s_portal_keep = false;
                esp_wifi_set_mode(WIFI_MODE_STA);
                ui_bubble_set(NULL, 0);
            } else if (esp_wifi_ap_get_sta_list(&l) == ESP_OK && l.num == 0) {
                wifi_scan();
                if (known_in_range()) { ESP_LOGI(TAG, "setup: a known network is back, restarting"); esp_restart(); }
            }
        }
    }
}

static volatile bool s_portal_say;
static bool s_test_say;   // USB "portalsay": the setup network as with no Wi-Fi (phrase, then bubble), staying online   // the setup network is open: his "can't connect" phrase comes first

static void portal_open(bool keep_sta)
{
    if (s_portal) return;
    s_portal = true;
    s_portal_keep = keep_sta;
    if (!keep_sta) esp_wifi_disconnect();   // keep_sta: from the settings or USB, the watch stays online
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_ap_name, sizeof(s_ap_name), "LAPINOO-%02X%02X", mac[4], mac[5]);
    wifi_config_t ap = {0};
    strlcpy((char *)ap.ap.ssid, s_ap_name, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(s_ap_name);
    ap.ap.channel = 6;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ap.ap.max_connection = 4;
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (!s_httpd) {
        httpd_config_t c = HTTPD_DEFAULT_CONFIG();
        c.uri_match_fn = httpd_uri_match_wildcard;
        c.stack_size = 6144;
        c.lru_purge_enable = true;
        if (httpd_start(&s_httpd, &c) == ESP_OK) {
            httpd_uri_t u1 = {.uri = "/", .method = HTTP_GET, .handler = page_root};
            httpd_uri_t u2 = {.uri = "/save", .method = HTTP_POST, .handler = page_save};
            httpd_uri_t u3 = {.uri = "/*", .method = HTTP_GET, .handler = page_redirect};
            httpd_register_uri_handler(s_httpd, &u1);
            httpd_register_uri_handler(s_httpd, &u2);
            httpd_register_uri_handler(s_httpd, &u3);
        }
        xTaskCreatePinnedToCore(dns_task, "dns", 3072, NULL, 3, NULL, 0);
    }
    // no Wi-Fi it can join: he says so first ("I can't connect to the Internet..."), then the bubble shows
    // how to reach his setup network; opened from the settings, the bubble shows at once
    if (keep_sta && !s_test_say) net_portal_bubble(); else s_portal_say = true;
    s_test_say = false;
    ESP_LOGI(TAG, "setup: network %s open, page at http://192.168.4.1", s_ap_name);
}

void net_portal_bubble(void)
{
    static char l2[48];
    snprintf(l2, sizeof(l2), "Join Wifi |%s", s_ap_name);
    static const char *lines[3];
    lines[0] = "To connect to your Wifi :"; lines[1] = l2; lines[2] = "Open |http://192.168.4.1";
    s_portal_say = false;
    if (s_portal) ui_bubble_set(lines, 3);
}
bool net_portal_wants_phrase(void) { return s_portal_say; }

static void portal_start(void) { portal_open(false); }
bool net_portal_active(void) { return s_portal; }

// ---------------------------------------------------------------- for the settings screens
bool net_wifi_status(char *ssid, size_t n, int *rssi)
{
    wifi_ap_record_t ap = {0};
    if (s_wifi_off || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) { ssid[0] = 0; *rssi = 0; return false; }
    strlcpy(ssid, (char *)ap.ssid, n);
    *rssi = ap.rssi;
    return true;
}

void net_scan_now(void) { if (!s_wifi_off) wifi_scan(); }

int net_known_list(char names[][33], int *rssi, int max)
{
    int k = 0;
    for (int i = 0; i < s_nnets && k < max; i++) {
        bool dup = false;
        for (int j = 0; j < k && !dup; j++) dup = !strcmp(names[j], s_ssid[i]);
        if (dup) continue;
        strlcpy(names[k], s_ssid[i], 33);
        rssi[k] = 0;
        for (int a = 0; a < s_naps; a++) if (!strcmp((char *)s_aps[a].ssid, s_ssid[i])) { rssi[k] = s_aps[a].rssi; break; }
        k++;
    }
    return k;
}

void net_portal_new(void) { portal_open(!s_wifi_off && s_joined); }

// forget a network: the setup page ones and, if it is one of make_cfg.py's, those too; then join another
void net_forget(const char *ssid)
{
    char name[33];
    strlcpy(name, ssid, sizeof(name));
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) == ESP_OK) {
        char *ks[MAX_SAVED] = {0}, *kp[MAX_SAVED] = {0};
        int n = 0;
        for (int i = 0; i < MAX_SAVED; i++) {
            char k[4] = {'s', '0' + i, 0}, p[4] = {'p', '0' + i, 0};
            char *v = cfg_str(h, k);
            if (!v) break;
            if (!strcmp(v, name)) { free(v); continue; }
            ks[n] = v; kp[n] = cfg_str(h, p); n++;
        }
        nvs_erase_all(h);
        for (int i = 0; i < n; i++) {
            char k[4] = {'s', '0' + i, 0}, p[4] = {'p', '0' + i, 0};
            nvs_set_str(h, k, ks[i]); nvs_set_str(h, p, kp[i] ? kp[i] : "");
            free(ks[i]); free(kp[i]);
        }
        nvs_commit(h); nvs_close(h);
    }
    if (nvs_open("cfg", NVS_READWRITE, &h) == ESP_OK) {
        static const char *const keys[2][2] = {{"wifi_ssid", "wifi_pass"}, {"wifi_ssid2", "wifi_pass2"}};
        for (int i = 0; i < 2; i++) {
            char *v = cfg_str(h, keys[i][0]);
            if (v && !strcmp(v, name)) { nvs_erase_key(h, keys[i][0]); nvs_erase_key(h, keys[i][1]); }
            free(v);
        }
        nvs_commit(h); nvs_close(h);
    }
    int k = 0;
    for (int i = 0; i < s_nnets; i++) if (strcmp(s_ssid[i], name)) { s_ssid[k] = s_ssid[i]; s_pass[k] = s_pass[i]; k++; }
    s_nnets = k;
    ESP_LOGI(TAG, "wifi: %s forgotten, %d known network(s) left", name, s_nnets);
    s_wifi_off = true;   // the disconnect below is on purpose
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
    s_wifi_off = false;
    wifi_begin();
}

// ---------------------------------------------------------------- tap to talk
// Nothing is connected at rest (ElevenLabs bills open conversations by the minute).
// Top button (BOOT, GPIO0): press to open a conversation, press again to close it.
// It also closes by itself SESSION_IDLE_S after the last speech on either side: counted from the end of
// the agent's playback (its audio arrives faster than real time) and from the user's last words.
#define BTN_GPIO 0
#define SESSION_IDLE_S 30

static char s_open_msg[40];   // the video message that opens this conversation (he comments on it, then answers)

static void session_open(void)
{
    if (s_session) return;
    s_session = true;
    s_last_activity = esp_timer_get_time();
    s_st_gap_max = s_st_gaps = s_st_up_max = 0;
    s_st_ur0 = audio_underruns();
    audio_cue(true);
    audio_play_flush();   // a duo line still playing gives way to the user
    ESP_LOGI(TAG, "session: open");
    if (s_open_msg[0] && s_ws_up && esp_websocket_client_is_connected(s_ws)) {
        char js[96];
        int k = snprintf(js, sizeof(js), "{\"type\":\"open\",\"msg\":\"%s\"}", s_open_msg);
        esp_websocket_client_send_text(s_ws, js, k, pdMS_TO_TICKS(1000));
    } else if (s_ws_up && esp_websocket_client_is_connected(s_ws))
        esp_websocket_client_send_text(s_ws, "{\"type\":\"open\"}", 15, pdMS_TO_TICKS(1000));
    else s_open_pending = true;   // sent on "relay connected"
    s_open_msg[0] = 0;
    s_user_t = esp_timer_get_time();
    if (s_wifi_off) wifi_on("conversation");   // battery: the network comes with the button
    else if (s_batt) esp_wifi_set_ps(WIFI_PS_NONE);   // (the minute after a conversation saves power: see session_task)
}

static void session_close(const char *why)
{
    if (!s_session) return;
    s_session = false;
    s_open_pending = false;
    ESP_LOGI(TAG, "session: close (%s)", why);
    // only the conversation closes, the link stays up (presence); the relay closes it now instead of keeping
    // it for a Wi-Fi drop
    if (s_ws_up && esp_websocket_client_is_connected(s_ws)) esp_websocket_client_send_text(s_ws, "{\"type\":\"close\"}", 16, pdMS_TO_TICKS(500));
    audio_play_flush();
    xQueueReset(s_up);   // voice not sent yet belongs to this conversation
    s_cancel_pending = false;   // nothing queued any more: a pending cancel would mute the next conversation
    g_link_state = s_ws_up ? LINK_IDLE : LINK_OFFLINE;
    audio_cue(false);
    s_last_activity = esp_timer_get_time();   // the 3 min before sleeping start now
    g_game = false;                           // back to the office scene
    g_story = false;
    g_story_close = false;
    g_activity = ACTIVITY_NONE;
}

// ---------------------------------------------------------------- sleep: Wi-Fi off, back on when woken
static void wifi_off(const char *why)
{
    if (s_wifi_off) return;
    s_wifi_off = true;
    s_ws_up = false;
    if (s_ws_started) { s_ws_started = false; esp_websocket_client_stop(s_ws); }
    if (s_portal) { s_portal = false; ui_bubble_set(NULL, 0); esp_wifi_set_mode(WIFI_MODE_STA); }
    esp_wifi_disconnect();
    esp_wifi_stop();
    g_link_state = LINK_OFFLINE;
    ESP_LOGI(TAG, "wifi off (%s)", why);
}

void net_sleep(void)
{
    session_close("sleep");
    s_asleep = true;
    s_asleep_at = esp_timer_get_time();
    // Wi-Fi stays on WIFI_GRACE_S (a message from the other character can still wake Lapinou), then goes off
    if (s_ws_up && esp_websocket_client_is_connected(s_ws) && !s_portal)
        esp_websocket_client_send_text(s_ws, "{\"type\":\"asleep\"}", 17, pdMS_TO_TICKS(500));
    else if (GRACE_OFF) wifi_off("asleep");
}

void net_power_off(void) { session_close("power off"); wifi_off("power off"); }

void net_wake(void)
{
    s_last_activity = esp_timer_get_time();
    s_asleep = false;
    if (!s_wifi_off && s_ws_up && esp_websocket_client_is_connected(s_ws))
        esp_websocket_client_send_text(s_ws, "{\"type\":\"awake\"}", 16, pdMS_TO_TICKS(500));
    s_user_t = esp_timer_get_time();
    if (s_wifi_off) wifi_on("awake");
    // back to idle: no greeting, a conversation starts with the top button as usual
}

static void wifi_on(const char *why)
{
    if (!s_wifi_off) return;
    s_wifi_off = false;
    s_wifi_on_t = esp_timer_get_time();
    esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    if (s_batt) wifi_begin_quick();   // battery: the last access point first
    else wifi_begin();   // fresh join: the strongest known network in range, or the setup network
    ESP_LOGI(TAG, "wifi on (%s)", why);
}


void net_set_battery(bool on)
{
    if (on == s_batt) return;
    s_batt = on;
    s_user_t = esp_timer_get_time();   // the minute starts now
    ESP_LOGI(TAG, "power: %s", on ? "battery: Wi-Fi only when used, off after a minute" : "USB: Wi-Fi always on while awake");
    if (!on && s_wifi_off) wifi_on("USB power");
}
bool net_battery(void) { return s_batt; }
bool net_wifi_on(void) { return !s_wifi_off; }

// the user did something (a tap): on battery, Wi-Fi comes on now, so a conversation can start without waiting
void net_user(void)
{
    s_user_t = esp_timer_get_time();
    if (s_batt && s_wifi_off && !g_sleep && !s_asleep) wifi_on("touched");
}

// a conversation opened while Wi-Fi was off, still joining (he shows he is getting ready)
bool net_connecting(void) { return s_session && !net_online() && s_wifi_on_t && esp_timer_get_time() - s_wifi_on_t < 20000000LL; }

bool net_session_active(void) { return s_session; }
bool net_online(void) { return s_ws_up && !s_wifi_off; }
void net_end_session(const char *why) { if (s_session) session_close(why); }
bool net_open_message(const char *code, const char *name)
{
    if (s_session || !net_online()) return false;
    snprintf(s_open_msg, sizeof(s_open_msg), "%s %s", code, name);
    session_open();
    return true;
}
// the relay has used the link in the last 2 min (a duo scene, a message): no surprises meanwhile
bool net_duo_busy(void) { return s_rx_t && esp_timer_get_time() - s_rx_t < 120000000LL; }
int64_t net_last_activity(void) { return s_last_activity; }
void net_ring(void)
{
    if (s_batt && !g_ring_ack) {   // battery: nobody stopped it, no network just to announce it
        g_ring_pending = false;
        ESP_LOGI(TAG, "battery: the alarm was not stopped by hand, no spoken announcement");
        return;
    }
    // conversation already up: announce now; otherwise open one (the text goes out on "ready")
    if (s_session && s_ws_up && esp_websocket_client_is_connected(s_ws)) send_ring_text();
    else s_open_req = true;
}

// ---------------------------------------------------------------- roaming between conversations
// The join picks the strongest access point, but the watch stays on it afterwards. Between conversations,
// when it was moved and put down again, or every 5 min when the signal is weak, scan for its network and
// switch if another access point is at least 6 dB stronger.
static void roam_check(const char *why)
{
    if (s_portal) return;
    wifi_ap_record_t cur = {0};
    if (esp_wifi_sta_get_ap_info(&cur) != ESP_OK) return;
    wifi_scan_config_t sc = {.ssid = cur.ssid, .show_hidden = false};
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) return;
    uint16_t n = 8;
    wifi_ap_record_t ap[8];
    if (esp_wifi_scan_get_ap_records(&n, ap) != ESP_OK) return;
    int best = -1;
    for (int i = 0; i < n; i++)
        if (memcmp(ap[i].bssid, cur.bssid, 6) && (best < 0 || ap[i].rssi > ap[best].rssi)) best = i;
    ESP_LOGI(TAG, "roam check (%s): current %d dBm ch %d, best other %d dBm ch %d", why, cur.rssi, cur.primary,
             best < 0 ? 0 : ap[best].rssi, best < 0 ? 0 : ap[best].primary);
    // below -70 dBm the audio stutters: 5 dB is then worth the switch; above, only 8 dB (no ping-pong)
    // (with the link to the relay kept open while awake, each switch costs it ~12 s: 8 dB unless really weak)
    if (best < 0 || ap[best].rssi < cur.rssi + (cur.rssi < -78 ? 5 : 8)) return;
    wifi_config_t cfg;
    esp_wifi_get_config(WIFI_IF_STA, &cfg);
    memcpy(cfg.sta.bssid, ap[best].bssid, 6);
    cfg.sta.bssid_set = 1;
    cfg.sta.channel = ap[best].primary;
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    ESP_LOGI(TAG, "roaming to the stronger access point");
    s_roams++;
    esp_wifi_disconnect();   // the disconnect handler reconnects with this config
    vTaskDelay(pdMS_TO_TICKS(8000));
    cfg.sta.bssid_set = 0;   // later joins pick by signal again
    cfg.sta.channel = 0;
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

static void send_heard(void)
{
    // {"type":"heard","rms":[v,...]}: up to 2000 values of 5 digits, built in PSRAM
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
            if (g_sleep) g_wake_req = true;
            else if (g_watch) { g_wake_req = true; session_open(); }   // watch face: back to Lapinou, and talk to him
            else if (s_session && (audio_play_buffered_ms() > 0 || audio_speech_held())) {   // Lapinou talks: stop him
                audio_play_flush();
                const char *js = "{\"type\":\"stop_speaking\"}";
                esp_websocket_client_send_text(s_ws, js, strlen(js), pdMS_TO_TICKS(500));
                ESP_LOGI(TAG, "button: speech stopped, listening");
            }
            else if (s_session) session_close("button"); else session_open();
            vTaskDelay(pdMS_TO_TICKS(300));   // debounce
        }
        prev = lvl;
        if (motion_shaken() && g_sleep) g_wake_req = true;   // shake to wake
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
            if (audio_play_buffered_ms() > 0 || audio_speech_held()) { had = true; empty_since = 0; }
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
                if (esp_websocket_client_send_text(s_ws, "{\"type\":\"played\"}", 17, pdMS_TO_TICKS(5000)) >= 0
                    || now - played_due > 10000000) played_due = 0;
            }
        }
        // asleep or on the watch face (net_sleep): Wi-Fi off once the grace is over
        if ((g_sleep || g_watch) && s_asleep && !s_wifi_off && esp_timer_get_time() - s_asleep_at > (s_batt ? BATT_WIFI_S : WIFI_GRACE_S) * 1000000LL && GRACE_OFF) wifi_off("asleep");
        if (s_batt && !s_wifi_off && !s_session && !g_ringing && !s_listen_on && audio_play_buffered_ms() == 0 && !audio_speech_held()) {
            // battery: a minute after the last use, Wi-Fi off (the setup network too, unless a phone is on it)
            int64_t now = esp_timer_get_time(), last = s_user_t;
            if (s_last_activity > last) last = s_last_activity;
            if (s_rx_t > last) last = s_rx_t;
            wifi_sta_list_t l = {0};
            bool phone_on_setup = s_portal && esp_wifi_ap_get_sta_list(&l) == ESP_OK && l.num > 0;
            static bool dozing;   // modem sleep meanwhile: an answer in the next conversation switches it off
            if (!dozing && s_ws_up && now - last > 5000000) { dozing = true; esp_wifi_set_ps(WIFI_PS_MIN_MODEM); }
            if (now - last < 5000000) dozing = false;
            if (!phone_on_setup && now - last > BATT_WIFI_S * 1000000LL) { dozing = false; wifi_off("battery, a minute without use"); }
        }
        // a conversation on battery: audio at full speed (modem sleep is for the minute after)
        if (s_batt && s_session && !s_wifi_off) { static int64_t t; if (esp_timer_get_time() - t > 2000000) { t = esp_timer_get_time(); esp_wifi_set_ps(WIFI_PS_NONE); } }
        // battery, nobody talking: the microphone is not processed (the AEC is the heaviest task at rest)
        audio_aec_idle(s_batt && !s_session && !s_listen_on);
        if (g_sleep || (g_watch && s_asleep)) continue;   // Wi-Fi is off (or about to be): no roaming, no stats, no conversation
        if (audio_play_buffered_ms() > 0) s_last_activity = esp_timer_get_time();   // silence counts from the end of playback
        {   // roaming, only between conversations
            static int64_t last_roam;
            int64_t now = esp_timer_get_time();
            bool moved = motion_moved_and_settled();
            if (moved) s_moves++;
            // a weak access point (a far one picked at start-up, -80 dBm and below) is checked every
            // minute, the first time 20 s after start-up; a good one every 5 min
            static bool first = true;
            wifi_ap_record_t ap;
            bool weak = esp_wifi_sta_get_ap_info(&ap) == ESP_OK && ap.rssi < -78;
            bool busy = now - s_rx_t < 120000000LL;   // a duo scene: its next line may come any moment
            if (!s_session && !g_ringing && !busy && audio_play_buffered_ms() == 0 && (moved || (first && now > 20000000) || now - last_roam > (weak ? 60000000 : 300000000))) {
                if ((moved || weak || first) && !s_wifi_off) roam_check(moved ? "moved" : weak ? "weak signal" : "after boot");   // after boot: one scan may have picked a passing peak
                last_roam = now;
                first = false;
            }
        }
        {   // while an answer is held or playing, tell the relay how much is queued: it paces long answers
            static int64_t last_buf;
            int64_t now = esp_timer_get_time();
            int ms = audio_play_buffered_ms();
            if (s_ws_up && (ms > 0 || audio_speech_held()) && now - last_buf > 1000000) {
                last_buf = now;
                char js[48];
                int n = snprintf(js, sizeof(js), "{\"type\":\"buf\",\"ms\":%d}", ms);
                // (a short timeout here aborts the whole link when Wi-Fi is slow, cutting the answer: 5 s, like the others)
                esp_websocket_client_send_text(s_ws, js, n, pdMS_TO_TICKS(5000));
            }
        }
        {
            static int64_t last_st;
            int64_t now = esp_timer_get_time();
            if (s_session && s_ws_up && esp_websocket_client_is_connected(s_ws) && now - last_st > 10000000) {
                last_st = now;
                wifi_ap_record_t ap = {0};
                esp_wifi_sta_get_ap_info(&ap);
                char js[220];
                int n = snprintf(js, sizeof(js), "{\"type\":\"stats\",\"rssi\":%d,\"ch\":%d,\"underruns\":%u,\"gaps300\":%d,"
                                 "\"gap_max\":%d,\"up_max\":%d,\"batt_mv\":%d,\"batt_pct\":%d,\"batt_ma\":%d,\"moves\":%d,\"roams\":%d}", ap.rssi, ap.primary,
                                 audio_underruns() - s_st_ur0, s_st_gaps, s_st_gap_max, s_st_up_max, batt_mv(), batt_pct(), batt_ma(), s_moves, s_roams);
                esp_websocket_client_send_text(s_ws, js, n, pdMS_TO_TICKS(5000));
            }
        }
        if (s_open_req) { s_open_req = false; if (!s_session) session_open(); }
        if (s_end_req) {   // let the goodbye finish playing first
            if (audio_play_buffered_ms() == 0) { s_end_req = false; session_close("agent hung up"); }
            continue;
        }
        if (g_sleep_req && s_session && audio_play_buffered_ms() == 0 && g_link_state != LINK_THINKING &&
            esp_timer_get_time() - s_last_activity > 1500000) {
            session_close("sleep requested");
            continue;
        }
        // the relay is out of reach (Wi-Fi drop): it keeps the conversation 60 s, so do not close it meanwhile
        if (s_session && audio_play_buffered_ms() == 0 && g_link_state != LINK_THINKING &&
            esp_timer_get_time() - s_last_activity > (SESSION_IDLE_S + (s_ws_up ? 0 : 60)) * 1000000LL)
            session_close(s_ws_up ? "silence" : "relay out of reach");
    }
}

static void wifireset_task(void *arg)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) == ESP_OK) { nvs_erase_all(h); nvs_commit(h); nvs_close(h); }
    ESP_LOGI(TAG, "usb: saved networks forgotten (restart to apply)");
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------- test commands over the USB cable
// For bench tests from the Mac (no effect without a host sending them), one per line:
//   b          same as a press on the top button (open / close a conversation)
//   t <text>   send <text> to the agent as if the user had said it (opens a conversation if needed)
//   portal     open the setup network LAPINOO-XXXX now, staying on the home network (its page then also
//              answers on the watch's home address)
//   wifireset  forget the networks added from the setup page
//   conte      tell a little story now (contes/ on the card)
//   msg [code] a video message now (from msg/ on the card), then the conversation about it
//   film <code>  play a film of msg/ (no conversation); ciel <sky>  the weather as if the relay had sent it
//   montre [aiguilles|chiffres]   watch face on (or off when it is on)
//   u <size> <name>   receive <size> raw bytes and write them to the card as /sdcard/lapinoo/<name>
//                     (tools/sd_upload.py: new animation packs without taking the card out)
// Logs go out through the USB driver without waiting: when the Mac opened the port once and then closed
// it, nothing reads any more and the default console blocked the task that logs (the speaker task:
// the voice froze mid-sentence until the port was opened again). A line that does not fit is dropped.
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
    char line[400];
    int n = 0;
    for (;;) {
        uint8_t c;
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) != 1) continue;
        if (c != '\n' && c != '\r') { if (n < (int)sizeof(line) - 1) line[n++] = c; continue; }
        line[n] = 0;
        long usz; char uname[32];
        if (n > 4 && line[0] == 'u' && sscanf(line + 2, "%ld %31s", &usz, uname) == 2 && usz > 0 &&
            !strchr(!strncmp(uname, "snd/", 4) ? uname + 4 : !strncmp(uname, "photos/", 7) ? uname + 7 :
                    !strncmp(uname, "contes/", 7) ? uname + 7 : !strncmp(uname, "msg/", 4) ? uname + 4 : uname, '/') &&
            !strstr(uname, "..")) {   // sounds go in snd/, the painting's photos in photos/, the stories in contes/
            char path[64];
            snprintf(path, sizeof(path), "/sdcard/lapinoo/upload.tmp");   // 8.3 name: long names may be off
            mkdir("/sdcard/lapinoo", 0777);
            mkdir("/sdcard/lapinoo/snd", 0777);
            mkdir("/sdcard/lapinoo/photos", 0777);
            mkdir("/sdcard/lapinoo/contes", 0777);
            mkdir("/sdcard/lapinoo/msg", 0777);
            FILE *f = fopen(path, "wb");
            uint8_t *buf = heap_caps_malloc(32768, MALLOC_CAP_SPIRAM);
            long got = 0; int fill = 0;
            // the host waits for these two lines: written straight to the port, a busy log may drop them
            char msg[96];
            int ml = snprintf(msg, sizeof(msg), "usb: upload %s, %ld bytes %s\n", uname, usz, f && buf ? "ready" : "FAILED (no card?)");
            usb_serial_jtag_write_bytes(msg, ml, pdMS_TO_TICKS(200));
            int64_t t0 = esp_timer_get_time();
            // 1 KB blocks, each acknowledged with 0x06 once read: the driver has no flow control
            while (f && buf && got < usz) {
                int blk = usz - got < 1024 ? usz - got : 1024, have = 0;
                while (have < blk) {
                    int r = usb_serial_jtag_read_bytes(buf + fill + have, blk - have, pdMS_TO_TICKS(5000));
                    if (r <= 0) break;
                    have += r;
                }
                if (have < blk) break;
                got += blk; fill += blk;
                if (fill > 32768 - 1024 || got == usz) { fwrite(buf, 1, fill, f); fill = 0; }
                usb_serial_jtag_write_bytes("\x06", 1, pdMS_TO_TICKS(100));
            }
            if (f) fclose(f);
            free(buf);
            char final[64];
            snprintf(final, sizeof(final), "/sdcard/lapinoo/%s", uname);
            if (got == usz && f) { remove(final); rename(path, final); }
            ml = snprintf(msg, sizeof(msg), "usb: upload %s: %ld bytes in %lld ms -> %s\n", uname, got, (esp_timer_get_time() - t0) / 1000,
                          got == usz && f ? "done (restart to use it)" : "INCOMPLETE");
            usb_serial_jtag_write_bytes(msg, ml, pdMS_TO_TICKS(200));
            n = 0;
            continue;
        }
        if (n == 6 && !strncmp(line, "portal", 6)) {   // test: open the setup network, staying on the home one
            portal_open(true);
        } else if (n == 9 && !strncmp(line, "portalsay", 9)) {
            s_test_say = true;
            portal_open(true);
        } else if (n > 4 && !strncmp(line, "tap ", 4)) {   // test: a tap at x y
            line[n] = 0;
            int x, y;
            if (sscanf(line + 4, "%d %d", &x, &y) == 2) ui_fake_tap(x, y);
        } else if (n >= 5 && !strncmp(line, "power", 5)) {   // test: "power batt", "power usb", "power auto"
            g_power_force = strstr(line, "bat") ? 1 : strstr(line, "usb") ? 0 : -1;
            ESP_LOGI(TAG, "usb: power %s", g_power_force == 1 ? "forced to battery" : g_power_force == 0 ? "forced to USB" : "from the power chip");
        } else if (n > 8 && !strncmp(line, "reglage ", 8)) {   // "reglage flick 4500", "reglage glance 5"
            int v = atoi(strchr(line + 8, ' ') ? strchr(line + 8, ' ') + 1 : "0");
            if (!strncmp(line + 8, "flick", 5)) g_flick_req = v;
            else if (!strncmp(line + 8, "glance", 6)) g_glance_req = v;
        } else if (n == 5 && !strncmp(line, "conso", 5)) {   // the battery log (one line a minute)
            extern void conso_dump(void);
            conso_dump();
        } else if (n == 4 && !strncmp(line, "batt", 4)) {   // the battery gauge's raw registers
            extern void batt_dump(void);
            batt_dump();
        } else if (n == 6 && !strncmp(line, "chrono", 6)) {   // test: the stopwatch screen
            g_tv_req = TV_CHRONO;
            ESP_LOGI(TAG, "usb: stopwatch");
        } else if (n > 9 && !strncmp(line, "minuteur ", 9)) {   // test: "minuteur 10" = a 10 s timer, shown
            line[n] = 0;
            int sec = atoi(line + 9);
            if (sec > 0) { chrono_timer_set(sec * 1000LL, "", true); g_tv_req = TV_TIMER; }
            ESP_LOGI(TAG, "usb: timer %d s", sec);
        } else if (n >= 6 && !strncmp(line, "montre", 6)) {   // test: the watch face ("montre aiguilles", "montre chiffres")
            if (strstr(line, "aig")) g_watch_style = 1;
            else if (strstr(line, "chif")) g_watch_style = 0;
            if (g_watch) g_wake_req = true; else g_watch_req = true;
            ESP_LOGI(TAG, "usb: watch mode %s", g_watch ? "off" : "on");
        } else if ((n >= 3 && !strncmp(line, "msg", 3)) || (n > 5 && !strncmp(line, "film ", 5)) || (n > 5 && !strncmp(line, "ciel ", 5)) ||
                   (n > 6 && !strncmp(line, "envoi ", 6)) || (n == 7 && !strncmp(line, "reponse", 7))) {
            snprintf(g_msg_req, sizeof(g_msg_req), "%.31s", line);   // test: a video message now, a film, the weather
            ESP_LOGI(TAG, "usb: %s", line);
        } else if (n == 5 && !strncmp(line, "conte", 5)) {
            ESP_LOGI(TAG, "usb: story");
            g_conte_req = true;
        } else if (n == 9 && !strncmp(line, "wifireset", 9)) {   // forget the networks added from the setup page
            xTaskCreatePinnedToCore(wifireset_task, "wifireset", 3072, NULL, 3, NULL, 0);   // flash write: not from a PSRAM stack
        } else if (n == 1 && line[0] == 'b') {
            ESP_LOGI(TAG, "usb: button");
            if (g_sleep) g_wake_req = true;
            else if (g_watch) { g_wake_req = true; session_open(); }
            else if (s_session) session_close("usb"); else session_open();
        } else if (n > 2 && line[0] == 't' && line[1] == ' ') {
            ESP_LOGI(TAG, "usb: text \"%s\"", line + 2);
            if (!s_session) session_open();
            for (int i = 0; i < 100 && !(s_ws_up && esp_websocket_client_is_connected(s_ws)); i++) vTaskDelay(pdMS_TO_TICKS(100));
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "type", "text");
            cJSON_AddStringToObject(o, "text", line + 2);
            char *js = cJSON_PrintUnformatted(o);
            int r = -1;
            for (int k = 0; k < 5 && r < 0; k++) r = esp_websocket_client_send_text(s_ws, js, strlen(js), pdMS_TO_TICKS(3000));
            ESP_LOGI(TAG, "usb: text %s", r < 0 ? "NOT sent" : "sent");
            s_last_activity = esp_timer_get_time();
            free(js); cJSON_Delete(o);
        }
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
    if (!url || !token) { ESP_LOGE(TAG, "cfg incomplete (relay_url and dev_token required)"); return; }
    ESP_LOGI(TAG, "relay %s, CF Access %s", url, (cf_id && cf_secret) ? "on" : "off");

    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();   // setup network, only started when no known network is in range
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL);
    esp_wifi_set_mode(WIFI_MODE_STA);
    nets_load();   // added from the setup page, newest first
    if (ssid && s_nnets < MAX_NETS) { s_ssid[s_nnets] = ssid; s_pass[s_nnets++] = pass; }
    if (ssid2 && s_nnets < MAX_NETS) { s_ssid[s_nnets] = ssid2; s_pass[s_nnets++] = pass2; }
    ESP_LOGI(TAG, "wifi: %d known network(s)", s_nnets);
    esp_wifi_set_ps(WIFI_PS_NONE);   // low latency audio
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);   // 20 MHz: sturdier than 40 MHz on a crowded 2.4 GHz band
    s_user_t = s_wifi_on_t = esp_timer_get_time();   // (switching on counts as a use: a minute on battery)
    wifi_begin();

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
        .pingpong_timeout_sec = 45,   // a dead link is seen within 45 s; the 15-38 s stalls the watch gets over are not cut
        .enable_close_reconnect = true,   // without it, a close seen while waiting ends the client task for good (no reconnect)
        .task_stack = 6144,
        .task_prio = 10,
    };
    s_ws = esp_websocket_client_init(&wcfg);
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    s_ws_started = true;
    esp_websocket_client_start(s_ws);   // presence link (after the events are registered: the hello goes on CONNECTED)

    s_up = xQueueCreateWithCaps(64, sizeof(utt_t), MALLOC_CAP_SPIRAM);   // internal RAM is scarce
    for (int i = 0; i < 3; i++) s_utt_buf[i] = heap_caps_malloc(UTT_MAX * 2, MALLOC_CAP_SPIRAM);
    xTaskCreatePinnedToCore(uplink_task, "uplink", 4096, NULL, 6, NULL, 0);
    xTaskCreatePinnedToCoreWithCaps(session_task, "session", 6144, NULL, 5, NULL, 0, MALLOC_CAP_SPIRAM);   // stacks in PSRAM: internal RAM is for Wi-Fi and TLS
    tools_init();
    usb_serial_jtag_driver_config_t uj = {.rx_buffer_size = 1024, .tx_buffer_size = 2048};
    if (usb_serial_jtag_driver_install(&uj) == ESP_OK) {
        esp_log_set_vprintf(log_usb);   // logs never wait for the Mac
        xTaskCreatePinnedToCoreWithCaps(console_task, "usbcmd", 4096, NULL, 3, NULL, 0, MALLOC_CAP_SPIRAM);
    }
    ESP_LOGI(TAG, "ready: press the top button to talk");
    audio_set_frame_cb(on_mic_frame);
}
