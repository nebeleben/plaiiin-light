#include <assert.h>
#include <stdbool.h>
#include <string.h>
#include "time_policy.h"

static time_set_result_t apply(bool *on, char *host, int enabled, const char *new_host)
{
    bool e = enabled == 1;
    return time_settings_apply(on, host, enabled < 0 ? NULL : &e, new_host);
}

#define BASE 1000000000LL
#define GAP  15000000LL   /* 15 s in us */

/* Reply n (0-based) of a burst starting at mono t0: server time = mono + BASE + d. */
static time_burst_step_t reply(time_burst_t *b, int64_t t0, int n, int64_t d)
{
    int64_t mono = t0 + n * GAP;
    return time_burst_sample(b, mono + BASE + d, mono);
}

static void test_burst(void)
{
    time_burst_t b;
    time_burst_step_t s;
    const int64_t d1[4] = { -90000, -8000, -30000, -5000 };

    /* 1. first burst is live: the clock moves forward with each better reply */
    time_burst_reset(&b);
    assert(!b.have_clock && b.count == 0);
    s = reply(&b, 1000000, 0, d1[0]);
    assert(s.set_clock && s.off_us == BASE - 90000 && !s.burst_done);
    s = reply(&b, 1000000, 1, d1[1]);
    assert(s.set_clock && s.off_us == BASE - 8000 && !s.burst_done);
    s = reply(&b, 1000000, 2, d1[2]);
    assert(!s.set_clock && !s.burst_done);
    s = reply(&b, 1000000, 3, d1[3]);
    assert(s.set_clock && s.off_us == BASE - 5000 && s.burst_done);
    assert(b.count == 0 && b.have_clock);

    /* 2. periodic burst: the clock is touched once, at the end, with the best */
    int64_t t0 = 1000000 + 900000000LL;
    const int64_t d2[4] = { -70000, -6000, -40000, -9000 };
    for (int i = 0; i < 3; i++) {
        s = reply(&b, t0, i, d2[i]);
        assert(!s.set_clock && !s.burst_done);
    }
    s = reply(&b, t0, 3, d2[3]);
    assert(s.set_clock && s.off_us == BASE - 6000 && s.burst_done);
    assert(b.count == 0);

    /* 3. best reply first */
    t0 += 900000000LL;
    const int64_t d3[4] = { -5000, -60000, -60000, -60000 };
    for (int i = 0; i < 3; i++) {
        s = reply(&b, t0, i, d3[i]);
        assert(!s.set_clock && !s.burst_done);
    }
    s = reply(&b, t0, 3, d3[3]);
    assert(s.set_clock && s.off_us == BASE - 5000 && s.burst_done);

    /* 4. a burst older than the limit is abandoned; its replies do not count */
    t0 += 900000000LL;
    s = reply(&b, t0, 0, -1000);
    assert(!s.set_clock && !s.burst_done);
    s = reply(&b, t0, 1, -1000);
    assert(!s.set_clock && !s.burst_done && b.count == 2);
    int64_t t3 = t0 + TIME_BURST_MAX_AGE_US + 1;
    s = time_burst_sample(&b, t3 + BASE - 50000, t3);
    assert(b.count == 1 && !s.set_clock && !s.burst_done);
    s = time_burst_sample(&b, t3 + GAP + BASE - 20000, t3 + GAP);
    assert(!s.set_clock && !s.burst_done);
    s = time_burst_sample(&b, t3 + 2 * GAP + BASE - 30000, t3 + 2 * GAP);
    assert(!s.set_clock && !s.burst_done);
    s = time_burst_sample(&b, t3 + 3 * GAP + BASE - 40000, t3 + 3 * GAP);
    assert(s.set_clock && s.burst_done && s.off_us == BASE - 20000);

    /* 5. exactly the limit is not abandoned */
    t0 = t3 + 900000000LL;
    s = reply(&b, t0, 0, -2000);
    assert(!s.set_clock);
    int64_t te = t0 + TIME_BURST_MAX_AGE_US;
    s = time_burst_sample(&b, te + BASE - 9000, te);
    assert(b.count == 2 && !s.set_clock && !s.burst_done);

    /* 6. reset: back to "client just started" */
    time_burst_reset(&b);
    assert(!b.have_clock && b.count == 0);
    s = reply(&b, 5000000, 0, -70000);
    assert(s.set_clock && s.off_us == BASE - 70000);

    /* 7. an equal offset is not an improvement */
    s = reply(&b, 5000000, 1, -70000);
    assert(!s.set_clock && !s.burst_done);
}

int main(void)
{
    test_burst();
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
