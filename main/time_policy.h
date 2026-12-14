#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

/**
 * Pure rules for the optional NTP time sync: what counts as a valid server,
 * when the client runs, and how a settings POST changes the stored values.
 *
 * Header-only and free of ESP includes so the host tests can use it.
 */

#define TIME_HOST_MAX         63
#define TIME_HOST_CAP         (TIME_HOST_MAX + 1)
#define TIME_SYNC_INTERVAL_MS 900000u

/* 1..63 chars of A-Z a-z 0-9 . -  (no port, no IPv6 literal). */
static inline bool time_host_valid(const char *host)
{
    if (!host) return false;
    size_t n = 0;
    for (; host[n]; n++) {
        char c = host[n];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok || n >= TIME_HOST_MAX) return false;
    }
    return n > 0;
}

/* NTP runs exactly when it is switched on, a server is set and Wi-Fi is up. */
static inline bool time_sync_should_run(bool on, const char *host, bool wifi_up)
{
    return on && host && host[0] != '\0' && wifi_up;
}

typedef enum {
    TIME_SET_OK,
    TIME_SET_BAD_HOST,   /* server is not a valid host name or IPv4 address */
    TIME_SET_NO_HOST,    /* switching on (or staying on) without a server */
} time_set_result_t;

/* Apply a POST to the current settings. `enabled` NULL = field not sent;
 * `new_host` NULL = not sent, "" = clear. On anything but TIME_SET_OK,
 * *on and host are left untouched. */
static inline time_set_result_t time_settings_apply(bool *on, char host[TIME_HOST_CAP],
                                                    const bool *enabled, const char *new_host)
{
    bool want_on = enabled ? *enabled : *on;
    const char *want_host = new_host ? new_host : host;

    if (new_host && new_host[0] != '\0' && !time_host_valid(new_host)) return TIME_SET_BAD_HOST;
    if (want_on && want_host[0] == '\0') return TIME_SET_NO_HOST;

    *on = want_on;
    if (new_host) {
        memcpy(host, new_host, strlen(new_host) + 1);
    }
    return TIME_SET_OK;
}

static inline const char *time_set_message(time_set_result_t r)
{
    switch (r) {
    case TIME_SET_BAD_HOST:
        return "server must be a host name or IPv4 address, at most 63 characters";
    case TIME_SET_NO_HOST:
        return "enter a server before switching time sync on";
    default:
        return NULL;
    }
}

/* ---- Several replies per sync -------------------------------------------
 * lwIP sets the clock from the server's transmit time without correcting for
 * the trip, so a reply can only make the clock late, never early. Per sync
 * the lamp takes a short burst of replies and keeps the one that gives the
 * latest clock, i.e. the one that was delayed least. */

#define TIME_BURST_SAMPLES    4          /* replies per sync */
#define TIME_BURST_GAP_MS     15000u     /* between replies in a burst (IDF minimum) */
#define TIME_BURST_MAX_AGE_US 120000000  /* a burst older than this is abandoned */

/* One sync = a burst of replies. Times in microseconds. */
typedef struct {
    bool    have_clock;     /* the clock was set at least once since the client started */
    bool    live;           /* this burst sets the clock as it goes (the first burst) */
    int     count;          /* replies taken in the current burst; 0 = between bursts */
    int64_t first_mono_us;  /* monotonic time of the burst's first reply */
    int64_t best_off_us;    /* largest (server time - monotonic time) seen in the burst */
} time_burst_t;

typedef struct {
    bool    set_clock;      /* set the clock to off_us + monotonic now */
    int64_t off_us;         /* valid when set_clock */
    bool    burst_done;     /* true: next request after TIME_SYNC_INTERVAL_MS,
                               false: after TIME_BURST_GAP_MS */
} time_burst_step_t;

/* Reset to "client just started". */
static inline void time_burst_reset(time_burst_t *b)
{
    memset(b, 0, sizeof(*b));
}

/* Feed one reply: the server's time and the monotonic clock at the moment it
 * was processed. */
static inline time_burst_step_t time_burst_sample(time_burst_t *b,
                                                  int64_t server_us, int64_t mono_us)
{
    int64_t off = server_us - mono_us;
    bool improved;

    if (b->count > 0 && mono_us - b->first_mono_us > TIME_BURST_MAX_AGE_US) {
        b->count = 0;   /* abandoned: nothing is applied from it */
    }
    if (b->count == 0) {
        b->first_mono_us = mono_us;
        b->best_off_us = off;
        b->count = 1;
        b->live = !b->have_clock;
        improved = true;
    } else {
        b->count++;
        improved = off > b->best_off_us;
        if (improved) b->best_off_us = off;
    }

    time_burst_step_t st;
    st.burst_done = b->count >= TIME_BURST_SAMPLES;
    st.set_clock = b->live ? improved : st.burst_done;
    st.off_us = b->best_off_us;

    if (st.set_clock) b->have_clock = true;
    if (st.burst_done) b->count = 0;
    return st;
}
