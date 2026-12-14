#include <assert.h>
#include <stdbool.h>
#include <string.h>
#include "time_policy.h"

static time_set_result_t apply(bool *on, char *host, int enabled, const char *new_host)
{
    bool e = enabled == 1;
    return time_settings_apply(on, host, enabled < 0 ? NULL : &e, new_host);
}

int main(void)
{
    assert(time_host_valid("192.168.1.1"));
    assert(time_host_valid("pool.ntp.org"));
    assert(time_host_valid("Fritz-Box"));
    char h63[64]; memset(h63, 'a', 63); h63[63] = 0;
    char h64[65]; memset(h64, 'a', 64); h64[64] = 0;
    assert(time_host_valid(h63));
    assert(!time_host_valid(h64));
    assert(!time_host_valid(""));
    assert(!time_host_valid(NULL));
    assert(!time_host_valid("time server"));
    assert(!time_host_valid("host:123"));
    assert(!time_host_valid("[::1]"));
    assert(!time_host_valid("time_server"));
    assert(!time_host_valid("a\"b"));

    assert(time_sync_should_run(true, "192.168.1.1", true));
    assert(!time_sync_should_run(false, "192.168.1.1", true));
    assert(!time_sync_should_run(true, "", true));
    assert(!time_sync_should_run(true, "192.168.1.1", false));   /* Wi-Fi down */

    bool on = false; char host[TIME_HOST_CAP] = "";
    assert(apply(&on, host, 1, NULL) == TIME_SET_NO_HOST);        /* on, no server */
    assert(!on && host[0] == 0);
    assert(apply(&on, host, 1, "192.168.1.1") == TIME_SET_OK);
    assert(on && strcmp(host, "192.168.1.1") == 0);
    assert(apply(&on, host, -1, "bad host") == TIME_SET_BAD_HOST);
    assert(on && strcmp(host, "192.168.1.1") == 0);              /* untouched */
    assert(apply(&on, host, -1, "") == TIME_SET_NO_HOST);         /* clearing while on */
    assert(on && strcmp(host, "192.168.1.1") == 0);
    assert(apply(&on, host, 0, "") == TIME_SET_OK);               /* off + clear */
    assert(!on && host[0] == 0);
    assert(apply(&on, host, -1, "pool.ntp.org") == TIME_SET_OK);  /* server only */
    assert(!on && strcmp(host, "pool.ntp.org") == 0);
    assert(apply(&on, host, -1, NULL) == TIME_SET_OK);            /* {} is a no-op */
    assert(!on && strcmp(host, "pool.ntp.org") == 0);

    /* a bad host with enabled=false changes neither the flag nor the host */
    on = true; strcpy(host, "192.168.1.1");
    assert(apply(&on, host, 0, "bad host") == TIME_SET_BAD_HOST);
    assert(on && strcmp(host, "192.168.1.1") == 0);

    assert(time_set_message(TIME_SET_OK) == NULL);
    assert(strcmp(time_set_message(TIME_SET_BAD_HOST),
        "server must be a host name or IPv4 address, at most 63 characters") == 0);
    assert(strcmp(time_set_message(TIME_SET_NO_HOST),
        "enter a server before switching time sync on") == 0);
    return 0;
}
