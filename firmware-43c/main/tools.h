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
extern volatile bool g_ringing, g_ring_ack;   // an alarm is ringing locally / the user stopped it (tap or button)
