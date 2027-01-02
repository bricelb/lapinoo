#pragma once
// Films from the card that are not stories, /sdcard/lapinoo/msg/ (same format as the stories, see story.h):
//   messages.txt   one line per film: "<code> <name> <seconds>"
//   yNN / bNN      video messages from Yeeti / from Bobaar, the green bear: now and then, at random
//   fNN            special days: the name says which (anniv, valentin, paques, halloween, nicolas, noel)
//   mNN            the weather now: the name says which (pluie, neige, soleil, orage)
//   tel            Lapinou records an answer on his smartphone: loops while he speaks (telephone tool)
#include <stdbool.h>
#include <stddef.h>
#include <time.h>

extern char g_msg_req[32];   // USB console test: "msg [code]", "film <code>", "ciel <sky>"

void msg_path(const char *code, char *out, size_t n);   // film path without extension
const char *msg_name(const char *code);                 // its name in messages.txt, NULL if not on the card
bool msg_has_phone(void);

bool msg_pick(char *code, size_t n);    // a message not seen yet (all seen: a new round); false if none
void msg_mark_seen(const char *code);

void msg_set_birthday(int mon, int day);       // 0-based month, from the relay
const char *msg_fete_today(const struct tm *lt);   // the film of today's special day, NULL if none

void msg_set_weather(const char *sky);         // from the relay: pluie, neige, soleil, orage or another word
const char *msg_weather_now(void);             // "" when unknown or older than 3 h
const char *msg_weather_film(const char *sky); // the film for that weather (meteo tool words too), NULL if none

int msg_today(const char *key, const struct tm *lt);      // how many times key was counted today (NVS)
void msg_today_add(const char *key, const struct tm *lt);
