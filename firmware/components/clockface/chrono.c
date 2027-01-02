// The stopwatch and the shown timer (see clockface.h): a little state machine on esp_timer, no network.

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_timer.h"
#include "clockface.h"

volatile int g_tv_req = -1;
volatile bool g_tv_on;
volatile int g_tv_kind;

typedef struct {
    int state;
    int64_t base_ms;    // stopwatch: elapsed before the current run; timer: left before the current run
    int64_t t0_us;      // esp_timer time the current run started
    int64_t total_ms;   // timer: its duration
    bool due;
} cs_t;
static cs_t s_c[2];
static char s_label[40];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static int64_t now_us(void) { return esp_timer_get_time(); }

static int64_t ms_locked(int kind)
{
    cs_t *c = &s_c[kind];
    if (c->state != TV_RUN) return c->base_ms;
    int64_t run = (now_us() - c->t0_us) / 1000;
    if (kind == TV_CHRONO) return c->base_ms + run;
    int64_t left = c->base_ms - run;
    return left > 0 ? left : 0;
}

int chrono_state(int kind)
{
    if (kind != TV_TIMER) kind = TV_CHRONO;
    portENTER_CRITICAL(&s_mux);
    int st = s_c[kind].state;
    portEXIT_CRITICAL(&s_mux);
    return st;
}

int64_t chrono_ms(int kind)
{
    if (kind != TV_TIMER) kind = TV_CHRONO;
    portENTER_CRITICAL(&s_mux);
    int64_t v = ms_locked(kind);
    portEXIT_CRITICAL(&s_mux);
    return v;
}

int64_t chrono_timer_total_ms(void) { return s_c[TV_TIMER].total_ms; }
const char *chrono_timer_label(void) { return s_label; }

void chrono_press(int kind, int button)
{
    if (kind != TV_TIMER) kind = TV_CHRONO;
    portENTER_CRITICAL(&s_mux);
    cs_t *c = &s_c[kind];
    bool timer = kind == TV_TIMER;
    switch (button) {
    case TB_START:
        if (c->state == TV_RUN || (timer && c->total_ms <= 0)) break;
        if (c->state == TV_STOP || c->state == TV_DONE || c->state == TV_ZERO) c->base_ms = timer ? c->total_ms : 0;
        c->t0_us = now_us();
        c->state = TV_RUN;
        c->due = false;
        break;
    case TB_PAUSE:
        if (c->state != TV_RUN) break;
        c->base_ms = ms_locked(kind);
        c->state = TV_PAUSE;
        break;
    case TB_STOP:
        if (c->state != TV_RUN && c->state != TV_PAUSE) break;
        c->base_ms = ms_locked(kind);
        c->state = TV_STOP;
        break;
    case TB_RESET:
        c->base_ms = timer ? c->total_ms : 0;
        c->state = TV_ZERO;
        c->due = false;
        break;
    }
    portEXIT_CRITICAL(&s_mux);
}

void chrono_timer_set(int64_t ms, const char *label, bool start)
{
    portENTER_CRITICAL(&s_mux);
    cs_t *c = &s_c[TV_TIMER];
    c->total_ms = c->base_ms = ms;
    c->state = start ? TV_RUN : TV_ZERO;
    c->t0_us = now_us();
    c->due = false;
    strlcpy(s_label, label ? label : "", sizeof(s_label));
    portEXIT_CRITICAL(&s_mux);
}

void chrono_timer_left(int64_t ms)
{
    portENTER_CRITICAL(&s_mux);
    cs_t *c = &s_c[TV_TIMER];
    if (c->state == TV_RUN) { c->base_ms = ms; c->t0_us = now_us(); }
    portEXIT_CRITICAL(&s_mux);
}

void chrono_timer_clear(void)
{
    portENTER_CRITICAL(&s_mux);
    memset(&s_c[TV_TIMER], 0, sizeof(cs_t));
    s_label[0] = 0;
    portEXIT_CRITICAL(&s_mux);
}

bool chrono_timer_due(void)
{
    bool due = false;
    portENTER_CRITICAL(&s_mux);
    cs_t *c = &s_c[TV_TIMER];
    if (c->state == TV_RUN && ms_locked(TV_TIMER) <= 0) {
        c->base_ms = 0;
        c->state = TV_DONE;
        due = true;
    }
    portEXIT_CRITICAL(&s_mux);
    return due;
}
