#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"
extern volatile bool g_sleep_req;     // agent asked to sleep (go_to_sleep)
bool tools_sleep_ready(void);         // ... and its goodbye has played
extern char g_ring_text[160];
extern volatile bool g_ring_pending;
void tools_init(void);               // after the network stack is up
bool tools_run(const char *name, cJSON *params, char *result, size_t n);
extern volatile bool g_ringing, g_ring_ack;
#include <stdint.h>
// watch mode: Yeeti still with the time (main.c draws it); asked by the agent's mode_montre tool
extern volatile bool g_watch, g_watch_req;   // the watch face is on screen / enter it once her sentence has been spoken
extern volatile int g_watch_style;           // -1 = keep, else CLOCK_DIGITS / CLOCK_HANDS
extern volatile int g_watch_home;            // -1 = keep, 0 = stay in the normal mode (mode_montre actif=false)
extern volatile int64_t g_watch_req_t;       // when it was asked
void tools_set_clock(int64_t epoch, const char *tz, const char *zone);   // the relay's clock message   // an alarm is ringing locally / the user stopped it (tap or button)
