#pragma once

#include <stdbool.h>

/**
 * Single-button control is in effect only when it is switched on AND the
 * power button is the lamp's only button. With a next or prev button wired,
 * those do the stepping and the power button keeps its instant on/off.
 *
 * Header-only and free of ESP includes so the host tests can use it.
 */
static inline bool btn_single_active(bool enabled, int pwr_pin, int next_pin, int prev_pin)
{
    return enabled && pwr_pin >= 0 && next_pin < 0 && prev_pin < 0;
}

/**
 * Double-press recogniser for single-button control.
 *
 * The button driver keeps its short 50 ms click window, so every press is an
 * ordinary press to it and the 10 s / 15 s reset hold works from any press —
 * including one that follows a tap. This little machine sits on top:
 *
 *   click                 -> start the wait timer            (IDLE   -> WAIT)
 *   timer runs out        -> toggle power                    (WAIT   -> IDLE)
 *   button goes down      -> stop the timer                  (WAIT   -> SECOND)
 *   click of that press   -> next scene / effect             (SECOND -> IDLE)
 *   press becomes a hold  -> drop the sequence, reset owns it (any   -> IDLE)
 *   press sequence ends without a click (the driver swallowed
 *   the tap)              -> drop the sequence               (SECOND -> IDLE)
 *
 * The caller carries out the returned action (and stops the timer on NEXT, in
 * case that press-down was never reported); all events must arrive on one
 * task (they do: button callbacks and the timer share the esp_timer task).
 */
typedef enum { BTN_DBL_IDLE, BTN_DBL_WAIT, BTN_DBL_SECOND } btn_dbl_state_t;
typedef enum { BTN_EV_CLICK, BTN_EV_DOWN, BTN_EV_TIMEOUT, BTN_EV_HOLD, BTN_EV_END } btn_dbl_event_t;
typedef enum {
    BTN_ACT_NONE, BTN_ACT_START_TIMER, BTN_ACT_STOP_TIMER, BTN_ACT_TOGGLE, BTN_ACT_NEXT
} btn_dbl_action_t;

static inline btn_dbl_action_t btn_dbl_step(btn_dbl_state_t *s, btn_dbl_event_t ev)
{
    switch (*s) {
    case BTN_DBL_IDLE:
        if (ev == BTN_EV_CLICK) { *s = BTN_DBL_WAIT; return BTN_ACT_START_TIMER; }
        return BTN_ACT_NONE;
    case BTN_DBL_WAIT:
        if (ev == BTN_EV_TIMEOUT) { *s = BTN_DBL_IDLE;   return BTN_ACT_TOGGLE; }
        if (ev == BTN_EV_DOWN)    { *s = BTN_DBL_SECOND; return BTN_ACT_STOP_TIMER; }
        if (ev == BTN_EV_HOLD)    { *s = BTN_DBL_IDLE;   return BTN_ACT_STOP_TIMER; }
        if (ev == BTN_EV_END)     return BTN_ACT_NONE;   /* end of the first tap */
        *s = BTN_DBL_IDLE;        /* a click whose press-down we never saw */
        return BTN_ACT_NEXT;
    case BTN_DBL_SECOND:
        if (ev == BTN_EV_CLICK) { *s = BTN_DBL_IDLE; return BTN_ACT_NEXT; }
        if (ev == BTN_EV_HOLD || ev == BTN_EV_END) { *s = BTN_DBL_IDLE; return BTN_ACT_NONE; }
        return BTN_ACT_NONE;
    }
    return BTN_ACT_NONE;
}
