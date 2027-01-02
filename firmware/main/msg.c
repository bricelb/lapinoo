// Video messages and special films from the card (see msg.h): /sdcard/lapinoo/msg/
#include "msg.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"
#include "sdcard.h"

static const char *TAG = "msg";
#define DIR "/sdcard/lapinoo/msg"
#define MAX_FILMS 48

typedef struct { char code[8]; char name[28]; } film_t;
static film_t s_f[MAX_FILMS];
static int s_n = -1;
static bool s_phone;
static const char *const s_gest[] = {"telprend", "telpose", "sourire", "rire"};   // MSG_TAKE.. in msg.h
static bool s_has_gest[4];
char g_msg_req[32];

static void bday_load(void);
static void scan(void)
{
    if (s_n >= 0) return;
    s_n = 0;
    bday_load();
    if (!sd_mounted()) return;
    FILE *f = fopen(DIR "/messages.txt", "r");
    char line[96];
    struct stat st;
    while (f && s_n < MAX_FILMS && fgets(line, sizeof(line), f)) {
        film_t *e = &s_f[s_n];
        if (sscanf(line, "%7s %27s", e->code, e->name) != 2 || !strchr("ybfm", e->code[0])) continue;
        char p[48];
        snprintf(p, sizeof(p), DIR "/%s.mjp", e->code);
        if (!stat(p, &st)) s_n++;
    }
    if (f) fclose(f);
    s_phone = !stat(DIR "/tel.mjp", &st);
    for (int i = 0; i < 4; i++) {
        char p[48];
        snprintf(p, sizeof(p), DIR "/%s.mjp", s_gest[i]);
        s_has_gest[i] = !stat(p, &st);
    }
    int ny = 0, nb = 0, nf = 0, nm = 0;
    for (int i = 0; i < s_n; i++) switch (s_f[i].code[0]) { case 'y': ny++; break; case 'b': nb++; break; case 'f': nf++; break; default: nm++; }
    ESP_LOGI(TAG, "card: %d from Yeeti, %d from Bobaar, %d special days, %d weather films, smartphone %s, "
             "take/put down/smile/laugh %d%d%d%d", ny, nb, nf, nm, s_phone ? "yes" : "no",
             s_has_gest[0], s_has_gest[1], s_has_gest[2], s_has_gest[3]);
}

bool msg_has_phone(void) { scan(); return s_phone; }
const char *msg_gesture(int g) { scan(); return g >= 0 && g < 4 && s_has_gest[g] ? s_gest[g] : NULL; }
void msg_path(const char *code, char *out, size_t n) { snprintf(out, n, DIR "/%s", code); }

const char *msg_name(const char *code)
{
    scan();
    for (int i = 0; i < s_n; i++) if (!strcmp(s_f[i].code, code)) return s_f[i].name;
    return NULL;
}

// ---- seen messages: each one once before any comes again (a bit per message, kept in NVS)
static uint64_t seen_load(void)
{
    nvs_handle_t h; uint64_t v = 0;
    if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) { nvs_get_u64(h, "msg_seen", &v); nvs_close(h); }
    return v;
}
static void seen_save(uint64_t v)
{
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u64(h, "msg_seen", v); nvs_commit(h); nvs_close(h); }
}

bool msg_pick_from(char kind, char *code, size_t n)
{
    scan();
    uint64_t seen = seen_load();
    int cand[MAX_FILMS], k = 0;
    for (int pass = 0; pass < 2 && !k; pass++) {
        uint64_t mine = 0;
        for (int i = 0; i < s_n; i++) {
            char c = s_f[i].code[0];
            if ((c == 'y' || c == 'b') && (!kind || c == kind)) {
                mine |= 1ULL << i;
                if (!(seen >> i & 1)) cand[k++] = i;
            }
        }
        if (!k) { seen &= ~mine; seen_save(seen); }   // all of them seen: a new round
    }
    if (!k) return false;
    snprintf(code, n, "%s", s_f[cand[esp_random() % k]].code);
    return true;
}

bool msg_pick(char *code, size_t n) { return msg_pick_from(0, code, n); }

void msg_mark_seen(const char *code)
{
    scan();
    for (int i = 0; i < s_n; i++)
        if (!strcmp(s_f[i].code, code)) { seen_save(seen_load() | 1ULL << i); return; }
}

// ---- special days
static int s_bday_mon = -1, s_bday_day = -1;   // the user's birthday, from the relay (memory)
// kept in NVS: on battery (no Wi-Fi at rest) the relay may not be reached again before the day comes
void msg_set_birthday(int mon, int day)
{
    if (mon == s_bday_mon && day == s_bday_day) return;
    s_bday_mon = mon; s_bday_day = day;
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) { nvs_set_i16(h, "bday", mon < 0 ? -1 : mon * 32 + day); nvs_commit(h); nvs_close(h); }
}
static void bday_load(void)
{
    nvs_handle_t h; int16_t v = -1;
    if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) { nvs_get_i16(h, "bday", &v); nvs_close(h); }
    if (v >= 0) { s_bday_mon = v / 32; s_bday_day = v % 32; }
}

static void easter(int y, int *mon, int *day)   // Gregorian Easter Sunday (anonymous algorithm)
{
    int a = y % 19, b = y / 100, c = y % 100, d = b / 4, e = b % 4, f = (b + 8) / 25, g = (b - f + 1) / 3;
    int h = (19 * a + b - d - g + 15) % 30, i = c / 4, k = c % 4, l = (32 + 2 * e + 2 * i - h - k) % 7;
    int m = (a + 11 * h + 22 * l) / 451;
    *mon = (h + l - 7 * m + 114) / 31 - 1;   // 0-based
    *day = (h + l - 7 * m + 114) % 31 + 1;
}

const char *msg_fete_today(const struct tm *lt)
{
    static const char *kw = NULL;
    int mo = lt->tm_mon, d = lt->tm_mday, em, ed;
    easter(lt->tm_year + 1900, &em, &ed);
    kw = mo == s_bday_mon && d == s_bday_day ? "anniv" :
         mo == 1 && d == 14 ? "valentin" :
         (mo == em && (d == ed || d == ed + 1)) || (em == 2 && ed == 31 && mo == 3 && d == 1) ? "paques" :   // Sunday and Monday
         mo == 9 && d == 31 ? "halloween" :
         mo == 11 && d == 6 ? "nicolas" :
         mo == 11 && (d == 25 || (d == 24 && lt->tm_hour >= 17)) ? "noel" : NULL;
    if (!kw) return NULL;
    scan();
    for (int i = 0; i < s_n; i++) if (s_f[i].code[0] == 'f' && strstr(s_f[i].name, kw)) return s_f[i].code;
    return NULL;
}

// ---- the weather now, from the relay
static char s_sky[12];
static int64_t s_sky_t;
void msg_set_weather(const char *sky) { snprintf(s_sky, sizeof(s_sky), "%s", sky ? sky : ""); s_sky_t = esp_timer_get_time(); }
const char *msg_weather_now(void) { return s_sky_t && esp_timer_get_time() - s_sky_t < 3 * 3600000000LL ? s_sky : ""; }

const char *msg_weather_film(const char *sky)
{
    if (!sky || !sky[0]) return NULL;
    // his mimes (meteo tool) cover more kinds of weather than the films
    const char *k = !strcmp(sky, "bruine") || !strcmp(sky, "giboulee") ? "pluie" : !strcmp(sky, "chaud") ? "soleil" : sky;
    scan();
    for (int i = 0; i < s_n; i++) if (s_f[i].code[0] == 'm' && strstr(s_f[i].name, k)) return s_f[i].code;
    return NULL;
}

// ---- what was played today, kept across restarts: key -> (day stamp << 8) | count
static uint32_t stamp(const struct tm *lt) { return (uint32_t)(lt->tm_year * 400 + lt->tm_yday); }
int msg_today(const char *key, const struct tm *lt)
{
    nvs_handle_t h; uint32_t v = 0;
    if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) { nvs_get_u32(h, key, &v); nvs_close(h); }
    return v >> 8 == stamp(lt) ? (int)(v & 0xff) : 0;
}
void msg_today_add(const char *key, const struct tm *lt)
{
    int n = msg_today(key, lt) + 1;
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u32(h, key, stamp(lt) << 8 | (n & 0xff)); nvs_commit(h); nvs_close(h); }
}
