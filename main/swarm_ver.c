#include "swarm_ver.h"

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
