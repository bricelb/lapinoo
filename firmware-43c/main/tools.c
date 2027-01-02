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
#include "nvs.h"
#include "cJSON.h"
#include "audio.h"
#include "ui.h"
#include "net.h"
#include "tools.h"
#include "clockface.h"

static const char *TAG = "tools";

#define MAX_ALARMS 8
typedef struct { int64_t when; uint8_t kind; char label[40]; } alarm_t;   // kind 0 = timer, 1 = alarm (2 = the shown timer, not kept)
static alarm_t s_al[MAX_ALARMS];
static int s_nal;
volatile bool g_sleep_req;
static int64_t s_sleep_req_t;

// asked by voice to sleep: wait for the goodbye (it comes after the tool result) to arrive and finish playing,
// or give up waiting for it after 8 s
bool tools_sleep_ready(void)
{
    if (!g_sleep_req || audio_play_buffered_ms() > 0) return false;
    int64_t now = esp_timer_get_time(), in = audio_last_in_us();
    if (in > s_sleep_req_t) return now - in > 1000000;
    return now - s_sleep_req_t > 8000000;
}
char g_ring_text[160];        // what the agent should announce when an alarm rings
volatile bool g_ring_pending;
volatile bool g_ringing, g_ring_ack;
volatile bool g_watch, g_watch_req;
volatile int g_watch_style = -1, g_watch_home = -1;
volatile int64_t g_watch_req_t;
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
    if (!strcmp(name, "mode_montre")) {
        cJSON *a = cJSON_GetObjectItem(p, "actif");
        bool on = !a || cJSON_IsTrue(a) || (cJSON_IsString(a) && (!strcasecmp(a->valuestring, "true") || !strcasecmp(a->valuestring, "oui")));
        const char *st = str_param(p, "style");
        if (st) g_watch_style = !strcasecmp(st, "aiguilles") || !strcasecmp(st, "hands") ? 1 : 0;
        if (!on) { g_watch_home = 0; snprintf(res, n, "la montre reste en mode normal (elle ne revient plus d'elle-même à l'heure)"); return true; }
        g_watch_req_t = esp_timer_get_time();
        g_watch_req = true;   // the display loop switches once this reply has been spoken
        snprintf(res, n, "la montre affiche l'heure dès que tu as fini de parler : dis une phrase très courte");
        return true;
    }
    if (!strcmp(name, "go_to_sleep")) {
        s_sleep_req_t = esp_timer_get_time();
        g_sleep_req = true;   // the main loop waits for the goodbye to finish playing, then sleeps (tools_sleep_ready)
        snprintf(res, n, "la montre s'endort dès que tu as fini de parler ; dis au revoir en une phrase");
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
        // the new timer is shown counting down (chrono.c, runs without the network or the clock); one already
        // running goes on in the background list and still rings
        int s = num_param(p, "duration_seconds", 0);
        if (s <= 0 || s > 24 * 3600) { snprintf(res, n, "durée invalide"); return false; }
        if (chrono_state(TV_TIMER) == TV_RUN || chrono_state(TV_TIMER) == TV_PAUSE) {
            if (!clock_ok() || add((int64_t)time(NULL) + (chrono_ms(TV_TIMER) + 999) / 1000, 0, chrono_timer_label()) < 0)
                ESP_LOGW(TAG, "the previous timer could not be kept");
        }
        chrono_timer_set((int64_t)s * 1000, str_param(p, "label"), true);
        g_tv_req = TV_TIMER;
        snprintf(res, n, "minuteur de %d h %d min %d s lancé, son décompte s'affiche sur la montre", s / 3600, s / 60 % 60, s % 60);
        return true;
    }
    if (!strcmp(name, "chrono")) {   // the stopwatch (or the shown timer): show it, or press one of its buttons
        const char *q = str_param(p, "quoi"), *a = str_param(p, "action");
        int kind = q && !strncmp(q, "minut", 5) ? TV_TIMER : TV_CHRONO;
        int b = !a ? -1 : !strcmp(a, "start") || !strcmp(a, "demarrer") ? TB_START : !strcmp(a, "pause") ? TB_PAUSE :
                !strcmp(a, "stop") ? TB_STOP : !strcmp(a, "reset") ? TB_RESET : -1;
        if (kind == TV_TIMER && chrono_timer_total_ms() <= 0) { snprintf(res, n, "aucun minuteur affiché : lance-le avec set_timer"); return false; }
        if (a && !strcmp(a, "lancer")) { chrono_press(kind, TB_RESET); b = TB_START; }   // a new run, from zero / the duration
        if (b >= 0) chrono_press(kind, b);
        if (b == TB_STOP || b == TB_RESET) if (kind == TV_TIMER && g_ringing) g_ring_ack = true;
        g_tv_req = kind;
        int64_t ms = chrono_ms(kind), sec = kind == TV_TIMER ? (ms + 999) / 1000 : ms / 1000;
        static const char *ST[] = {"à zéro", "en marche", "en pause", "arrêté", "terminé"};
        snprintf(res, n, "%s affiché, %s, %02d:%02d:%02d", kind == TV_TIMER ? "minuteur" : "chronomètre", ST[chrono_state(kind)],
                 (int)(sec / 3600), (int)(sec / 60 % 60), (int)(sec % 60));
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
        size_t o = 0;
        int ts = chrono_state(TV_TIMER);
        if (chrono_timer_total_ms() > 0 && ts != TV_ZERO) {
            int64_t sec = (chrono_ms(TV_TIMER) + 999) / 1000;
            o += snprintf(res, n, "minuteur affiché %s, reste %02d:%02d:%02d%s%s", ts == TV_RUN ? "en marche" : ts == TV_PAUSE ? "en pause" :
                          ts == TV_STOP ? "arrêté" : "terminé", (int)(sec / 3600), (int)(sec / 60 % 60), (int)(sec % 60),
                          chrono_timer_label()[0] ? " : " : "", chrono_timer_label());
        }
        if (chrono_state(TV_CHRONO) != TV_ZERO && o < n) {
            int64_t sec = chrono_ms(TV_CHRONO) / 1000;
            o += snprintf(res + o, n - o, "%schronomètre %s à %02d:%02d:%02d", o ? " ; " : "", chrono_state(TV_CHRONO) == TV_RUN ? "en marche" : "arrêté",
                          (int)(sec / 3600), (int)(sec / 60 % 60), (int)(sec % 60));
        }
        if (!s_nal && !o) { snprintf(res, n, "aucun minuteur ni réveil"); return true; }
        for (int i = 0; i < s_nal && o < n; i++) {
            char w[48];
            fmt_when(s_al[i].when, w, sizeof(w));
            o += snprintf(res + o, n - o, "%s%s %s%s%s", o ? " ; " : "", s_al[i].kind ? "réveil" : "minuteur", w,
                          s_al[i].label[0] ? " : " : "", s_al[i].label);
        }
        return true;
    }
    if (!strcmp(name, "cancel_timers")) {
        int k = s_nal + (chrono_timer_total_ms() > 0 && chrono_state(TV_TIMER) != TV_ZERO);
        s_nal = 0;
        save();
        chrono_timer_clear();
        if (g_ringing) g_ring_ack = true;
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
    ESP_LOGI(TAG, "%s rings: %s (asleep %d)", a->kind == 1 ? "alarm" : "timer", a->label, g_sleep);
    if (ui_level() == 0) ui_set_level(2, false);   // muted: ring at 50% anyway (not saved)
    if (net_lang_en())
        snprintf(g_ring_text, sizeof(g_ring_text), "[System] %s%s%s%s just rang. Announce it in one English sentence.",
                 a->kind == 1 ? "The alarm" : "The timer", a->label[0] ? " \"" : "", a->label[0] ? a->label : "", a->label[0] ? "\"" : "");
    else
        snprintf(g_ring_text, sizeof(g_ring_text), "[Système] %s%s%s vient de sonner. Annonce-le en une phrase.",
                 a->kind == 1 ? "Le réveil" : "Le minuteur", a->label[0] ? " « " : "", a->label[0] ? a->label : "");
    if (a->label[0] && !net_lang_en()) strlcat(g_ring_text, " »", sizeof(g_ring_text));
    g_ring_ack = false;
    g_ringing = true;
    g_wake_req = g_sleep || (g_watch && !g_tv_on);   // the display loop wakes up (or leaves the watch face)
    int64_t t_end = esp_timer_get_time() + 60000000LL;
    while (!g_ring_ack && esp_timer_get_time() < t_end) {
        audio_melody();
        while (!g_ring_ack && audio_play_buffered_ms() > 0) vTaskDelay(pdMS_TO_TICKS(100));
        for (int i = 0; i < 8 && !g_ring_ack; i++) vTaskDelay(pdMS_TO_TICKS(100));   // short pause between rings
    }
    audio_play_flush();
    g_ringing = false;
    ESP_LOGI(TAG, "ring stopped (%s)", g_ring_ack ? "acknowledged" : "60 s");
    if (a->kind == 2) return;   // the shown timer: its screen says it, no voice announcement (often no Wi-Fi either)
    g_ring_pending = true;
    net_ring();
}

// the shown timer, kept in NVS while it runs (ui/tv: end time, duration, label), so a restart does not lose it
typedef struct { int64_t end; int64_t total_ms; char label[40]; } tv_saved_t;

static void tv_keep(void)
{
    static int last_state = -1;
    static int64_t last_total = -1;
    int st = chrono_state(TV_TIMER);
    int64_t total = chrono_timer_total_ms();
    if (st == last_state && total == last_total) return;
    if (st == TV_RUN && !clock_ok()) return;   // (kept once the clock is known)
    last_state = st; last_total = total;
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) != ESP_OK) return;
    if (st == TV_RUN) {
        tv_saved_t t = {.end = (int64_t)time(NULL) + (chrono_ms(TV_TIMER) + 500) / 1000, .total_ms = total};
        strlcpy(t.label, chrono_timer_label(), sizeof(t.label));
        nvs_set_blob(h, "tv", &t, sizeof(t));
    } else nvs_erase_key(h, "tv");
    nvs_commit(h);
    nvs_close(h);
}

static void tv_restore(void)
{
    nvs_handle_t h;
    tv_saved_t t;
    size_t sz = sizeof(t);
    if (nvs_open("ui", NVS_READONLY, &h) != ESP_OK) return;
    esp_err_t e = nvs_get_blob(h, "tv", &t, &sz);
    nvs_close(h);
    if (e != ESP_OK || sz != sizeof(t) || !clock_ok()) return;
    int64_t left = t.end - (int64_t)time(NULL);
    if (left < -3600) return;   // missed by more than an hour (the watch was off)
    t.label[sizeof(t.label) - 1] = 0;
    chrono_timer_set(t.total_ms, t.label, true);
    if (left * 1000 < t.total_ms) chrono_timer_left(left > 0 ? left * 1000 : 0);
    ESP_LOGI(TAG, "shown timer restored, %lld s left", (long long)left);
}

static void sched_task(void *arg)
{
    bool restored = false;
    for (int tick = 0;; tick++) {
        vTaskDelay(pdMS_TO_TICKS(250));
        if (!restored && clock_ok()) { restored = true; tv_restore(); }
        if (restored && tick % 4 == 0) tv_keep();
        if (chrono_timer_due()) {   // the shown timer's end: its screen comes up (even from another page) and it rings
            alarm_t a = {.kind = 2};
            strlcpy(a.label, chrono_timer_label(), sizeof(a.label));
            g_tv_req = TV_TIMER;
            ring(&a);
            continue;
        }
        if (tick % 4 || !clock_ok() || !s_nal) continue;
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

// the relay's clock: its time (when ours is off by more than 2 s) and the user's time zone, kept for the next start
void tools_set_clock(int64_t epoch, const char *tz, const char *zone)
{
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
    esp_sntp_init();
    xTaskCreatePinnedToCore(sched_task, "sched", 4096, NULL, 3, NULL, 0);
    ESP_LOGI(TAG, "%d timer(s)/alarm(s) restored", s_nal);
}
