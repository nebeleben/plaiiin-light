// Host test for the name a lamp gives the router (main/net_name.h).
#include "net_name.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void check(const char *lamp, const char *want)
{
    char got[NET_NAME_SIZE];
    memset(got, 'x', sizeof(got));
    net_name_from_lamp(lamp, got);
    if (strcmp(got, want) != 0) {
        printf("'%s': got '%s', want '%s'\n", lamp, got, want);
        assert(0);
    }
    assert(strlen(got) <= 32);
}

int main(void)
{
    check("kitchen", "plaiiinlamp-kitchen");
    check("tower8v2-3FA8", "plaiiinlamp-tower8v2-3fa8");
    check("PlaiiinLight-01", "plaiiinlamp-plaiiinlight-01");

    // Anything a hostname can't hold becomes one dash, never at either end.
    check("Living Room", "plaiiinlamp-living-room");
    check("  Desk & Shelf!  ", "plaiiinlamp-desk-shelf");
    check("K\xc3\xbc" "che", "plaiiinlamp-k-che");

    // Nothing usable left: the prefix alone, without its dash.
    check("", "plaiiinlamp");
    check("---", "plaiiinlamp");
    check("\xe5\x8f\xb0\xe7\x81\xaf", "plaiiinlamp");

    // 32 characters is the most ESP-IDF takes; a cut never leaves a dash last.
    check("abcdefghijklmnopqrst", "plaiiinlamp-abcdefghijklmnopqrst");
    check("abcdefghijklmnopqrstuvwxyz012345", "plaiiinlamp-abcdefghijklmnopqrst");
    check("abcdefghijklmnopqrs tuv", "plaiiinlamp-abcdefghijklmnopqrs");

    puts("net_name: ok");
    return 0;
}
