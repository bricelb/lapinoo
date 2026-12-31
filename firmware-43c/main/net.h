#pragma once
#include <stdbool.h>
enum { LINK_OFFLINE = 0, LINK_IDLE, LINK_LISTENING, LINK_THINKING, LINK_SPEAKING };
extern volatile int g_link_state;
void net_start(void);
extern volatile bool g_sleep;        // asleep: no conversation until woken
extern volatile bool g_wake_req;     // top button pressed while asleep
void net_session_close(void);
void net_ring(void);   // alarm: wake and open a conversation
