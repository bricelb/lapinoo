// Actions the agent can trigger by voice (ElevenLabs client tools, forwarded by the relay),
// plus the clock (SNTP, Brussels time) and timers / alarms that survive a restart.

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "cJSON.h"
#include "audio.h"
#include "ui.h"
#include "net.h"
#include "tools.h"

static const char *TAG = "tools";

#define MAX_ALARMS 8
typedef struct { int64_t when; uint8_t kind; char label[40]; } alarm_t;   // kind 0 = timer, 1 = alarm
static alarm_t s_al[MAX_ALARMS];
static int s_nal;
volatile bool g_sleep_req;
volatile int g_activity;
volatile int64_t g_activity_t;
volatile bool g_game, g_bravo, g_story, g_rate, g_story_close;
volatile int64_t g_settings_t;
volatile int64_t g_zoe_t;
char g_show[12];
volatile bool g_phone;        // agent's telephone tool: the smartphone film plays while he speaks to his friend
char g_meteo_told[12];        // the weather he just gave (meteo tool): its film may follow the conversation
volatile int64_t g_meteo_told_t;
volatile bool g_show_early;   // the show may play while its answer comes in (the weather)
char g_ring_text[160];        // what the agent should announce when an alarm rings
volatile bool g_ring_pending;
volatile bool g_ringing, g_ring_ack;
volatile bool g_watch, g_watch_req;
volatile int g_watch_style = -1, g_watch_home = -1;
static char s_zone[40] = "Europe/Brussels";   // the user's time zone (relay's clock message), for get_time

static bool clock_ok(void) { return time(NULL) > 1700000000; }

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "alarms", s_al, sizeof(alarm_t) * s_nal);
    nvs_commit(h);
    nvs_close(h);
}

static void fmt_when(int64_t when, char *out, size_t n)
{
    time_t t = (time_t)when, now = time(NULL);
    struct tm a, b;
    localtime_r(&t, &a);
    localtime_r(&now, &b);
    if (a.tm_yday == b.tm_yday && a.tm_year == b.tm_year) snprintf(out, n, "aujourd'hui à %02d:%02d", a.tm_hour, a.tm_min);
    else snprintf(out, n, "le %02d/%02d à %02d:%02d", a.tm_mday, a.tm_mon + 1, a.tm_hour, a.tm_min);
}

static int add(int64_t when, int kind, const char *label)
{
    if (s_nal >= MAX_ALARMS) return -1;
    alarm_t *a = &s_al[s_nal++];
    a->when = when;
    a->kind = kind;
    strlcpy(a->label, label ? label : "", sizeof(a->label));
    save();
    return 0;
}

// ---------------------------------------------------------------- tool calls
int batt_mv(void), batt_pct(void), batt_ma(void);   // main.c (BQ27220 gauge)
void screen_set_brightness(int pct);
int screen_brightness(void);

static const char *str_param(cJSON *p, const char *k) { return cJSON_GetStringValue(cJSON_GetObjectItem(p, k)); }

static int num_param(cJSON *p, const char *k, int def)
{
    cJSON *v = cJSON_GetObjectItem(p, k);
    if (cJSON_IsNumber(v)) return v->valueint;
    if (cJSON_IsString(v)) return atoi(v->valuestring);
    return def;
}

bool tools_run(const char *name, cJSON *p, char *res, size_t n)
{
    if (!strcmp(name, "mode_jeu")) {
        cJSON *a = cJSON_GetObjectItem(p, "actif");
        g_game = !a || cJSON_IsTrue(a) || (cJSON_IsString(a) && (!strcasecmp(a->valuestring, "true") || !strcasecmp(a->valuestring, "oui")));
        if (g_game) g_story = false;
        snprintf(res, n, g_game ? "décor de jeu affiché (hochet)" : "retour au bureau");
        return true;
    }
    if (!strcmp(name, "mode_histoire")) {
        cJSON *a = cJSON_GetObjectItem(p, "actif");
        bool on = !a || cJSON_IsTrue(a) || (cJSON_IsString(a) && (!strcasecmp(a->valuestring, "true") || !strcasecmp(a->valuestring, "oui")));
        // the agent often closes the book in the same turn, before the story is spoken: the display loop
        // closes it once Lapinou has been quiet for a moment
        if (on) { g_story = true; g_story_close = false; g_game = false; }
        else g_story_close = g_story;
        snprintf(res, n, on ? "Lapinou a ouvert son livre d'histoires" : "retour au bureau");
        return true;
    }
    if (!strcmp(name, "telephone")) {   // he answers a video message (or sends one) with his smartphone
        cJSON *a = cJSON_GetObjectItem(p, "actif");
        bool on = !a || cJSON_IsTrue(a) || (cJSON_IsString(a) && (!strcasecmp(a->valuestring, "true") || !strcasecmp(a->valuestring, "oui")));
        g_phone = on;
        if (on) { g_game = false; g_story = false; }
        snprintf(res, n, on ? "Lapinou filme sa réponse avec son smartphone : parle maintenant à ton ami, comme dans un message vidéo"
                            : "smartphone rangé");
        return true;
    }
    if (!strcmp(name, "rate")) {
        g_rate = true;
        snprintf(res, n, "Lapinou fait une petite moue compatissante");
        return true;
    }
    if (!strcmp(name, "meteo")) {   // the weather Lapinou acts out once the forecast has been said
        cJSON *q = cJSON_GetObjectItem(p, "temps");
        const char *v = cJSON_IsString(q) ? q->valuestring : "";
        size_t k = 0;
        for (; *v && k < sizeof(g_show) - 1; v++)
            if (*v >= 'a' && *v <= 'z') g_show[k++] = *v;
        g_show[k] = 0;
        g_show_early = true;
        snprintf(g_meteo_told, sizeof(g_meteo_told), "%s", g_show);
        g_meteo_told_t = esp_timer_get_time();
        snprintf(res, n, "Lapinou mime le temps (%s) pendant que tu donnes la météo : dis-la maintenant, en une ou deux phrases", g_show);
        return true;
    }
    if (!strcmp(name, "spectacle")) {
        char quoi[12] = "";
        const cJSON *q = cJSON_GetObjectItem(p, "quoi");
        if (cJSON_IsString(q)) snprintf(quoi, sizeof(quoi), "%s", q->valuestring);
        for (char *c = quoi; *c; c++) if (*c < 'a' || *c > 'z') { *c = 0; break; }
        if (!quoi[0]) { snprintf(res, n, "quoi manquant"); return true; }
        snprintf(g_show, sizeof(g_show), "%s", quoi);
        snprintf(res, n, "Lapinou fera son numéro (%s) juste après ta phrase : annonce-le en quelques mots", quoi);
        return true;
    }
    if (!strcmp(name, "mode_montre")) {
        cJSON *a = cJSON_GetObjectItem(p, "actif");
        bool on = !a || cJSON_IsTrue(a) || (cJSON_IsString(a) && (!strcasecmp(a->valuestring, "true") || !strcasecmp(a->valuestring, "oui")));
        const char *st = str_param(p, "style");
        if (st) g_watch_style = !strcasecmp(st, "aiguilles") || !strcasecmp(st, "hands") ? 1 : 0;
        if (!on) {
            g_watch_home = 0;
            snprintf(res, n, "la montre reste en mode normal (elle ne revient plus d'elle-même à l'heure)");
            return true;
        }
        g_watch_req = true;   // the display loop switches once this reply has been spoken
        snprintf(res, n, "la montre affiche l'heure dès que tu as fini de parler : dis une phrase très courte");
        return true;
    }
    if (!strcmp(name, "bravo")) {
        g_bravo = true;
        snprintf(res, n, "Lapinou secoue son hochet de joie");
        return true;
    }
    if (strcmp(name, "get_time")) {   // a watch setting: the rabbit works its levers and knobs
        g_activity = ACTIVITY_ACT;    // (not for the time: the agent often looks it up for a date, the weather...)
        g_activity_t = esp_timer_get_time();
        if (strcmp(name, "go_to_sleep")) g_settings_t = g_activity_t;
    }
    if (!strcmp(name, "set_volume")) {
        const char *lv = str_param(p, "level");
        int idx = -1;
        if (lv) {
            if (!strcasecmp(lv, "mute") || !strcasecmp(lv, "muet")) idx = 0;
            else if (strstr(lv, "25")) idx = 1;
            else if (strstr(lv, "50")) idx = 2;
            else if (strstr(lv, "75")) idx = 3;
            else if (!strcasecmp(lv, "max") || strstr(lv, "100")) idx = 4;
        }
        if (idx < 0) { snprintf(res, n, "niveau inconnu, valeurs possibles : mute, 25, 50, 75, max"); return false; }
        ui_set_level(idx, true);
        snprintf(res, n, "volume réglé sur %s", lv);
        return true;
    }
    if (!strcmp(name, "go_to_sleep")) {
        g_sleep_req = true;   // the main loop waits for the reply to finish playing, then sleeps
        snprintf(res, n, "la montre s'endort dès que tu as fini de parler ; dis au revoir en une phrase");
        return true;
    }
    if (!strcmp(name, "luminosite")) {
        int pct = num_param(p, "pourcent", -1);
        if (pct < 0) { snprintf(res, n, "luminosité actuelle : %d %%", screen_brightness()); return true; }
        screen_set_brightness(pct);
        snprintf(res, n, "luminosité réglée sur %d %%", screen_brightness());
        return true;
    }
    if (!strcmp(name, "signal_wifi")) {
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) { snprintf(res, n, "pas connectée au Wi-Fi"); return false; }
        const char *q = ap.rssi >= -55 ? "excellent" : ap.rssi >= -65 ? "bon" : ap.rssi >= -72 ? "moyen" : ap.rssi >= -80 ? "faible" : "très faible";
        snprintf(res, n, "signal Wi-Fi %d dBm (%s), canal %d, réseau %s, point d'accès …%02x:%02x", ap.rssi, q, ap.primary,
                 (const char *)ap.ssid, ap.bssid[4], ap.bssid[5]);
        return true;
    }
    if (!strcmp(name, "batterie")) {
        int pct = batt_pct(), mv = batt_mv(), ma = batt_ma();
        if (pct < 0) { snprintf(res, n, "jauge de batterie illisible"); return false; }
        snprintf(res, n, "batterie à %d %% (%d mV), %s", pct, mv,
                 ma > 20 ? "en charge" : ma < -5 ? "sur batterie" : "branchée, charge terminée");
        return true;
    }
    if (!strcmp(name, "get_time")) {
        if (!clock_ok()) { snprintf(res, n, "heure inconnue (pas encore synchronisée)"); return false; }
        time_t t = time(NULL);
        struct tm a;
        localtime_r(&t, &a);
        static const char *J[] = {"dimanche", "lundi", "mardi", "mercredi", "jeudi", "vendredi", "samedi"};
        snprintf(res, n, "%s %02d/%02d/%04d %02d:%02d (fuseau %s)", J[a.tm_wday], a.tm_mday, a.tm_mon + 1, a.tm_year + 1900, a.tm_hour, a.tm_min, s_zone);
        return true;
    }
    if (!strcmp(name, "set_timer")) {
        int s = num_param(p, "duration_seconds", 0);
        if (s <= 0 || s > 24 * 3600) { snprintf(res, n, "durée invalide"); return false; }
        if (!clock_ok()) { snprintf(res, n, "horloge pas encore synchronisée, réessaie dans une minute"); return false; }
        if (add((int64_t)time(NULL) + s, 0, str_param(p, "label")) < 0) { snprintf(res, n, "trop de minuteurs (8 max)"); return false; }
        snprintf(res, n, "minuteur de %d min %d s lancé", s / 60, s % 60);
        return true;
    }
    if (!strcmp(name, "set_alarm")) {
        const char *hm = str_param(p, "time");
        int hh, mm;
        if (!hm || sscanf(hm, "%d:%d", &hh, &mm) != 2 || hh < 0 || hh > 23 || mm < 0 || mm > 59) { snprintf(res, n, "heure invalide, format HH:MM"); return false; }
        if (!clock_ok()) { snprintf(res, n, "horloge pas encore synchronisée, réessaie dans une minute"); return false; }
        time_t now = time(NULL);
        struct tm a;
        localtime_r(&now, &a);
        a.tm_hour = hh; a.tm_min = mm; a.tm_sec = 0;
        time_t when = mktime(&a);
        if (when <= now) { a.tm_mday += 1; when = mktime(&a); }
        if (add(when, 1, str_param(p, "label")) < 0) { snprintf(res, n, "trop de réveils (8 max)"); return false; }
        char w[48];
        fmt_when(when, w, sizeof(w));
        snprintf(res, n, "réveil réglé %s", w);
        return true;
    }
    if (!strcmp(name, "list_timers")) {
        if (!s_nal) { snprintf(res, n, "aucun minuteur ni réveil"); return true; }
        size_t o = 0;
        for (int i = 0; i < s_nal && o < n; i++) {
            char w[48];
            fmt_when(s_al[i].when, w, sizeof(w));
            o += snprintf(res + o, n - o, "%s%s %s%s%s", i ? " ; " : "", s_al[i].kind ? "réveil" : "minuteur", w,
                          s_al[i].label[0] ? " : " : "", s_al[i].label);
        }
        return true;
    }
    if (!strcmp(name, "cancel_timers")) {
        int k = s_nal;
        s_nal = 0;
        save();
        snprintf(res, n, "%d minuteur(s) ou réveil(s) annulé(s)", k);
        return true;
    }
    snprintf(res, n, "outil inconnu : %s", name);
    return false;
}

// ---------------------------------------------------------------- scheduler
static void ring(const alarm_t *a)
{
    // ring locally first, whatever the state (asleep, no conversation, no network): melody repeated until
    // a tap or the top button, or 60 s; the rabbit wakes up meanwhile. Then the agent announces it by voice.
    ESP_LOGI(TAG, "%s rings: %s (asleep %d)", a->kind ? "alarm" : "timer", a->label, g_sleep);
    ui_set_level(ui_level() == 0 ? 2 : ui_level(), false);   // muted (or muted for the night): ring at 50% anyway (not saved)
    if (net_lang_en()) {
        snprintf(g_ring_text, sizeof(g_ring_text), "[System] %s%s%s%s just rang. Announce it in one English sentence.",
                 a->kind ? "The alarm" : "The timer", a->label[0] ? " \"" : "", a->label[0] ? a->label : "", a->label[0] ? "\"" : "");
    } else {
        snprintf(g_ring_text, sizeof(g_ring_text), "[Système] %s%s%s vient de sonner. Annonce-le en une phrase.",
                 a->kind ? "Le réveil" : "Le minuteur", a->label[0] ? " « " : "", a->label[0] ? a->label : "");
        if (a->label[0]) strlcat(g_ring_text, " »", sizeof(g_ring_text));
    }
    g_ring_ack = false;
    g_ringing = true;
    g_wake_req = g_sleep || g_watch;   // the display loop plays the wake-up animation (or leaves the watch face)
    int64_t t_end = esp_timer_get_time() + 60000000LL;
    while (!g_ring_ack && esp_timer_get_time() < t_end) {
        audio_melody();
        while (!g_ring_ack && audio_sfx_buffered_ms() > 0) vTaskDelay(pdMS_TO_TICKS(100));
        for (int i = 0; i < 8 && !g_ring_ack; i++) vTaskDelay(pdMS_TO_TICKS(100));   // short pause between rings
    }
    audio_sfx_flush();
    g_ringing = false;
    ESP_LOGI(TAG, "ring stopped (%s)", g_ring_ack ? "acknowledged" : "60 s");
    g_ring_pending = true;
    net_ring();
}

static void sched_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (!clock_ok() || !s_nal) continue;
        int64_t now = time(NULL);
        for (int i = 0; i < s_nal; i++) {
            if (s_al[i].when > now) continue;
            alarm_t a = s_al[i];
            memmove(&s_al[i], &s_al[i + 1], sizeof(alarm_t) * (s_nal - i - 1));
            s_nal--;
            save();
            if (now - a.when < 3600) ring(&a);   // skip alarms missed by more than an hour (watch was off)
            break;
        }
    }
}

int tools_alarm_count(void) { return s_nal; }

// the relay's clock: its time (when ours is off by more than 2 s) and the user's time zone, kept for the next start
volatile bool g_clock_net;   // the time came from the network since the start (the 06 copies it to its clock chip)
static void sntp_done(struct timeval *tv) { g_clock_net = true; }

void tools_set_clock(int64_t epoch, const char *tz, const char *zone)
{
    if (epoch > 1700000000) g_clock_net = true;
    if (epoch > 1700000000 && llabs(epoch - (int64_t)time(NULL)) > 2) {
        struct timeval tv = {.tv_sec = (time_t)epoch};
        settimeofday(&tv, NULL);
        ESP_LOGI(TAG, "clock set by the relay");
    }
    if (!tz || !tz[0] || strlen(tz) > 60) return;
    const char *cur = getenv("TZ");
    if (cur && !strcmp(cur, tz)) return;
    setenv("TZ", tz, 1);
    tzset();
    if (zone && zone[0]) strlcpy(s_zone, zone, sizeof(s_zone));
    ESP_LOGI(TAG, "time zone %s (%s)", s_zone, tz);
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) { nvs_set_str(h, "tz", tz); nvs_set_str(h, "zone", s_zone); nvs_commit(h); nvs_close(h); }
}

void tools_init(void)
{
    char tz[64] = "CET-1CEST,M3.5.0,M10.5.0/3";   // Brussels until the relay says otherwise
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) {
        size_t l = sizeof(tz);
        if (nvs_get_str(h, "tz", tz, &l) != ESP_OK) strcpy(tz, "CET-1CEST,M3.5.0,M10.5.0/3");
        l = sizeof(s_zone);
        if (nvs_get_str(h, "zone", s_zone, &l) != ESP_OK) strcpy(s_zone, "Europe/Brussels");
        nvs_close(h);
    }
    setenv("TZ", tz, 1);
    tzset();
    if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(s_al);
        if (nvs_get_blob(h, "alarms", s_al, &sz) == ESP_OK) s_nal = sz / sizeof(alarm_t);
        nvs_close(h);
    }
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(sntp_done);
    esp_sntp_init();
    xTaskCreatePinnedToCore(sched_task, "sched", 4096, NULL, 3, NULL, 0);
    ESP_LOGI(TAG, "%d timer(s)/alarm(s) restored", s_nal);
}
