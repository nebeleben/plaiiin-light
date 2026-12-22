#pragma once

#include <stdint.h>

// The slowest request the lamp has served since boot, for GET /api/health.
//
// The web server runs every handler on one task: while one takes long, every
// other request waits, and a client that gives up sees a lamp that pings but
// does not answer. This tells afterwards which request it was. Plain logic, no
// ESP-IDF; tested in test/host/test_http_slowest.c.

#define HTTP_SLOWEST_CAP     56     // "PUT /api/js/<name>" and its 0, cut if longer
#define HTTP_SLOW_MS         5000   // a request this slow is counted as one more

typedef struct {
    uint32_t ms;                    // how long its handler took (0: none yet)
    int64_t  at_s;                  // seconds since boot when it ended
    char     request[HTTP_SLOWEST_CAP];   // method and path, no query (it may hold a token)
    uint32_t slow;                  // requests that took HTTP_SLOW_MS or more
} http_slowest_t;

// A request (method, uri as received) ended at at_s after `ms` in its handler.
void http_slowest_note(http_slowest_t *s, const char *method, const char *uri, uint32_t ms, int64_t at_s);
