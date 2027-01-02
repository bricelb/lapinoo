#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"
extern volatile bool g_sleep_req;
#include <stdint.h>
enum { ACTIVITY_NONE, ACTIVITY_ACT, ACTIVITY_READ };
extern volatile int g_activity;          // what the agent is doing with a tool: shown as typing / pointing
extern volatile int64_t g_activity_t;    // esp_timer time it started
extern volatile bool g_game, g_bravo, g_story, g_rate, g_story_close;
extern volatile int64_t g_settings_t;
extern volatile int64_t g_zoe_t;
extern volatile bool g_show_early;     // that show may play while its answer comes in (the weather)
extern char g_show[12];               // agent's spectacle tool: a little show from the card, once the answer is spoken       // relay's zoetrope tool ran: the painter scene  // last watch setting / watch info tool: shows the levers-and-knobs scene    // game scene (rattle) / play the "bravo" loop once     // agent asked to sleep (go_to_sleep)
extern volatile bool g_phone;         // telephone tool: the smartphone film while he records his answer
extern char g_meteo_told[12];         // the weather of the last meteo tool call, and when (esp_timer us)
extern volatile int64_t g_meteo_told_t;
extern char g_ring_text[160];
extern volatile bool g_ring_pending;
void tools_init(void);
int tools_alarm_count(void);         // timers and alarms still to ring               // after the network stack is up
bool tools_run(const char *name, cJSON *params, char *result, size_t n);
extern volatile bool g_ringing, g_ring_ack;   // an alarm is ringing locally / the user stopped it (tap or button)

// watch mode: Lapinoo still with the time (main.c draws it); asked by the agent's mode_montre tool
extern volatile bool g_clock_net;      // the time came from the network (SNTP or the relay) since the start
extern volatile bool g_watch;          // the watch face is on screen
extern volatile bool g_watch_req;      // enter it once his sentence has been spoken
extern volatile int g_watch_style;     // -1 = keep, else CLOCK_DIGITS / CLOCK_HANDS
extern volatile int g_watch_home;      // -1 = keep, 0 = not any more: stay in the normal mode (mode_montre actif=false)
// the relay's clock message: the time, and the user's time zone as a POSIX rule (kept in NVS)
void tools_set_clock(int64_t epoch, const char *tz, const char *zone);
