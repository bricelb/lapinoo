#pragma once
#include <stdbool.h>
#include <stdint.h>
enum { LINK_OFFLINE = 0, LINK_IDLE, LINK_LISTENING, LINK_THINKING, LINK_SPEAKING };
extern volatile int g_link_state;
void net_start(void);
extern volatile bool g_sleep;        // asleep: no conversation until woken
extern volatile bool g_conte_req;    // test: a story asked over the USB console
extern volatile bool g_wake_req;     // top button pressed while asleep
void net_sleep(void);           // close the conversation and turn Wi-Fi off
void net_power_off(void);      // close everything now (deep sleep follows)
void net_wake(void);            // Wi-Fi back on (strongest access point), open a conversation (the relay greets)
bool net_session_active(void);
void net_set_battery(bool on);  // 06 on battery: Wi-Fi only when used, off a minute after (see net.c)
bool net_battery(void);
bool net_wifi_on(void);
void net_user(void);            // a tap: on battery, Wi-Fi on now (a conversation may follow)
bool net_connecting(void);      // a conversation waits for Wi-Fi, just turned on
extern volatile int g_power_force;
extern volatile int g_flick_req, g_glance_req;   // USB console "reglage flick N" / "reglage glance S"   // USB console "power": 1 battery, 0 USB, -1 the power chip
bool net_online(void);          // linked to the relay now
void net_end_session(const char *why);   // end the conversation now (his message is sent)
bool net_open_message(const char *code, const char *name);   // a conversation about a video message just seen (false: offline)
bool net_duo_busy(void);
bool net_user_talking(void);
bool net_lang_en(void);
bool net_portal_wants_phrase(void);  // the setup network just opened: say the "can't connect" phrase
void net_portal_bubble(void);        // then show how to join it             // he speaks English now (from his last sentence)        // a sentence of the user is being recorded
int64_t net_sentence_end_us(void);  // when the user's last sentence ended (esp_timer us)
#include <stdint.h>
int64_t net_last_activity(void); // esp_timer time of the last speech, button press or conversation end
void net_ring(void);   // alarm: wake and open a conversation
bool net_portal_active(void);   // showing the setup network LAPINOO-XXXX (no known Wi-Fi in range)
#include <stddef.h>
bool net_wifi_status(char *ssid, size_t n, int *rssi);   // the network in use and its signal; false when offline
void net_scan_now(void);                                  // fresh scan (2 s), for net_known_list's signals
int net_known_list(char names[][33], int *rssi, int max); // known networks, rssi 0 when not in range
void net_portal_new(void);                                // open the setup network (stays online if it is)
void net_forget(const char *ssid);                        // forget it everywhere, then join another known network
