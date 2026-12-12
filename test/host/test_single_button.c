#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "btn_policy.h"
#include "scene_order.h"

static void fill(char (*names)[SCENE_ORDER_NAME_CAP], const char *const *src, int n)
{
    for (int i = 0; i < n; i++) snprintf(names[i], SCENE_ORDER_NAME_CAP, "%s", src[i]);
}

/* Name of the scene a double press lands on, starting from `current`. */
static const char *next_from(const char *current)
{
    static char names[3][SCENE_ORDER_NAME_CAP];
    static const char *const src[] = {"night", "day", "movie"};
    fill(names, src, 3);
    int i = scene_order_next(names, 3, current);
    assert(i >= 0 && i < 3);
    return names[i];
}

int main(void)
{
    /* The gesture is on only with the flag set AND nothing but the power button wired. */
    assert(btn_single_active(true, 21, -1, -1));
    assert(!btn_single_active(false, 21, -1, -1));   /* flag off */
    assert(!btn_single_active(true, -1, -1, -1));    /* no power button */
    assert(!btn_single_active(true, 21, 5, -1));     /* a next button is wired */
    assert(!btn_single_active(true, 21, -1, 5));     /* a prev button is wired */
    assert(btn_single_active(true, 0, -1, -1));      /* GPIO 0 is a valid pin */

    /* Alphabetical stepping with wrap-around. */
    assert(strcmp(next_from("day"), "movie") == 0);
    assert(strcmp(next_from("movie"), "night") == 0);
    assert(strcmp(next_from("night"), "day") == 0);  /* wraps */

    /* No current scene, or one that was deleted meanwhile: start at the first. */
    assert(strcmp(next_from("gone"), "day") == 0);
    assert(strcmp(next_from(""), "day") == 0);
    assert(strcmp(next_from(NULL), "day") == 0);

    /* A single scene steps to itself; none at all reports -1. */
    char solo[1][SCENE_ORDER_NAME_CAP] = {"solo"};
    assert(scene_order_next(solo, 1, "solo") == 0);
    assert(scene_order_next(solo, 0, "solo") == -1);
    assert(scene_order_next(NULL, 0, NULL) == -1);

    /* --- double-press recogniser ---------------------------------------- */
    btn_dbl_state_t s = BTN_DBL_IDLE;

    /* One tap: wait for a possible second one, then toggle power. */
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_START_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_TIMEOUT) == BTN_ACT_TOGGLE);
    assert(s == BTN_DBL_IDLE);

    /* Two taps: the second press going down stops the clock, its click is "next". */
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_START_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_DOWN) == BTN_ACT_STOP_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_NEXT);
    assert(s == BTN_DBL_IDLE);

    /* Tap, then press again and HOLD into the reset: neither toggle nor next,
       and the recogniser is back at rest so the reset path owns the press. */
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_START_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_DOWN) == BTN_ACT_STOP_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_HOLD) == BTN_ACT_NONE);
    assert(s == BTN_DBL_IDLE);
    assert(btn_dbl_step(&s, BTN_EV_TIMEOUT) == BTN_ACT_NONE);   /* stale timer */

    /* A hold from rest, and the press-down of an ordinary first tap, do nothing. */
    assert(btn_dbl_step(&s, BTN_EV_DOWN) == BTN_ACT_NONE);
    assert(btn_dbl_step(&s, BTN_EV_HOLD) == BTN_ACT_NONE);
    assert(s == BTN_DBL_IDLE);

    /* A hold that starts while still waiting cancels the pending toggle. */
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_START_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_HOLD) == BTN_ACT_STOP_TIMER);
    assert(s == BTN_DBL_IDLE);

    /* Third tap after a double starts a fresh sequence. */
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_START_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_DOWN) == BTN_ACT_STOP_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_NEXT);
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_START_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_TIMEOUT) == BTN_ACT_TOGGLE);

    /* A second click whose press-down was never reported still counts as the
       double press (the caller stops the timer on "next"). */
    assert(s == BTN_DBL_IDLE);
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_START_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_NEXT);
    assert(s == BTN_DBL_IDLE);

    /* The driver can end a press sequence without reporting a click (a tap
       it swallowed). The half-finished double press must not linger and turn
       the NEXT single tap into "next". */
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_START_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_END) == BTN_ACT_NONE);       /* end of tap 1: keep waiting */
    assert(s == BTN_DBL_WAIT);
    assert(btn_dbl_step(&s, BTN_EV_DOWN) == BTN_ACT_STOP_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_END) == BTN_ACT_NONE);       /* swallowed: sequence over */
    assert(s == BTN_DBL_IDLE);
    assert(btn_dbl_step(&s, BTN_EV_CLICK) == BTN_ACT_START_TIMER);
    assert(btn_dbl_step(&s, BTN_EV_TIMEOUT) == BTN_ACT_TOGGLE);

    puts("test_single_button: ok");
    return 0;
}
