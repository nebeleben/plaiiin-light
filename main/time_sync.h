#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_server.h"
#include "time_policy.h"

/**
 * Optional NTP time sync. Off unless switched on: the client runs exactly
 * when NVS `ntp_on` is 1, `ntp_host` is non-empty and Wi-Fi is connected
 * (time_sync_should_run). No built-in server, no Kconfig fallback. Re-syncs
 * every TIME_SYNC_INTERVAL_MS. An unreachable server only means "not synced";
 * it never touches the error light or slows anything down.
 */

typedef struct {
    bool    enabled;
    char    server[TIME_HOST_CAP];
    bool    synced;
    int64_t last_sync_age_s;   /* -1 = never since the last start */
    int64_t now_ms;            /* -1 = not synced */
} time_sync_status_t;

/** Start the client from the stored settings. No-op unless
 *  time_sync_should_run(), or when it is already running. */
esp_err_t time_sync_start(void);

/** Stop the client, re-read NVS, start again. Used by POST /api/ntp so a
 *  change applies without a reboot. Safe when the client isn't running. */
esp_err_t time_sync_restart(void);

void time_sync_get_status(time_sync_status_t *out);

/** GET /api/ntp (role user) + POST /api/ntp (role admin). */
esp_err_t time_sync_api_register(httpd_handle_t server);
