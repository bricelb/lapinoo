#pragma once
#include <stdbool.h>
enum { LINK_OFFLINE = 0, LINK_IDLE, LINK_LISTENING, LINK_THINKING, LINK_SPEAKING };
extern volatile int g_link_state;
void net_start(void);
extern volatile bool g_sleep;        // asleep: no conversation until woken
extern volatile bool g_wake_req;     // top button pressed while asleep
void net_session_close(void);
void net_ring(void);   // alarm: wake and open a conversation
void net_asleep(void);   // the display went to sleep: tell the relay, Wi-Fi off after a grace period
void net_awake(void);    // woken: Wi-Fi back on if it was off
#include <stdint.h>
bool net_session_active(void);
bool net_lang_en(void);   // the household speaks English (the relay's "lang", kept in NVS)
int64_t net_last_activity(void);   // last real speech (either side)
