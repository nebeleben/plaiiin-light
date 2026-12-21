#include "swarm_ver.h"

#include <stdio.h>

swarm_ver_result_t swarm_ver_heard(uint32_t *mine, uint32_t theirs, bool differs, bool telling, int rank)
{
    if (theirs > *mine) {
        *mine = theirs;
        return differs ? SWARM_VER_ADOPT : SWARM_VER_SAME;
    }
    if (!differs) return SWARM_VER_SAME;
    if (theirs < *mine) return SWARM_VER_KEEP_TELL;
    if (theirs == 0) return telling ? SWARM_VER_SAME : SWARM_VER_ADOPT;   // neither knows of a change
    return rank > 0 ? SWARM_VER_ADOPT : SWARM_VER_KEEP_TELL;
}

bool swarm_ver_followed(uint32_t *mine, uint32_t theirs)
{
    if (theirs > *mine) {
        *mine = theirs;
        return false;
    }
    *mine += 1;
    return true;
}

bool swarm_ver_tunes_heard(uint32_t *mine, uint32_t theirs, bool change)
{
    if (!change) {
        if (theirs > *mine) *mine = theirs;
        return false;
    }
    return swarm_ver_followed(mine, theirs);
}

static void tunes_note(swarm_tunes_change_t *last, const uint8_t mac[6], const char *effect, int64_t at_ms)
{
    snprintf(last->effect, sizeof(last->effect), "%s", effect);
    memcpy(last->mac, mac, sizeof(last->mac));
    last->at_ms = at_ms;
}

void swarm_ver_tunes_sent(swarm_tunes_change_t *last, const uint8_t own[6], const char *effect, int64_t now_ms)
{
    tunes_note(last, own, effect, now_ms);
}

swarm_tunes_result_t swarm_ver_tunes_change(swarm_tunes_change_t *last, const uint8_t own[6],
                                            const uint8_t origin[6], const char *effect, bool relayed,
                                            int64_t at_ms)
{
    bool crossed = last->effect[0] && strcmp(last->effect, effect) == 0
                && memcmp(last->mac, origin, sizeof(last->mac)) != 0
                && at_ms - last->at_ms <= (relayed ? SWARM_TUNES_RELAY_MS : SWARM_TUNES_CROSS_MS);
    if (crossed && memcmp(origin, last->mac, sizeof(last->mac)) < 0)
        return memcmp(last->mac, own, sizeof(last->mac)) == 0 ? SWARM_TUNES_KEEP_OURS : SWARM_TUNES_KEEP;
    tunes_note(last, origin, effect, at_ms);
    return SWARM_TUNES_TAKE;
}

int swarm_ver_start_cmp(const swarm_ver_start_t *a, const swarm_ver_start_t *b)
{
    if (a->count != b->count) return a->count > b->count ? 1 : -1;
    return memcmp(a->by, b->by, sizeof(a->by));
}

void swarm_ver_start_own(swarm_ver_start_t *known, const uint8_t own[6])
{
    known->count += 1;
    memcpy(known->by, own, sizeof(known->by));
}
