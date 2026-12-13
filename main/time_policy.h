#pragma once

#include <stdbool.h>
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
