#pragma once

#include <stddef.h>
#include <string.h>

#define NET_NAME_PREFIX "plaiiinlamp"
#define NET_NAME_SIZE   33   // 32 characters, the most esp_netif takes, + NUL

/**
 * The name a lamp gives the router when it asks for an address (DHCP):
 * "plaiiinlamp-<lamp name>". Without one, routers list every lamp under the
 * ESP-IDF default, "espressif".
 *
 * A hostname holds only [a-z0-9-]: capitals become lowercase, each run of
 * other characters becomes one dash, with none at the end. A lamp name with
 * nothing usable in it gives the prefix alone. Long names are cut.
 *
 * Not the mDNS name: that stays the bare lamp name (mdns_service.c).
 *
 * Header-only and free of ESP includes so the host tests can use it.
 */
static inline void net_name_from_lamp(const char *lamp, char out[NET_NAME_SIZE])
{
    size_t n = sizeof(NET_NAME_PREFIX) - 1;
    memcpy(out, NET_NAME_PREFIX, n);

    int dash = 1;   // a dash is due before the next character
    for (const char *p = lamp; *p; p++) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
            dash = 1;
            continue;
        }
        if (n + (size_t)dash + 1 > NET_NAME_SIZE - 1) break;
        if (dash) out[n++] = '-';
        dash = 0;
        out[n++] = c;
    }
    out[n] = '\0';
}
