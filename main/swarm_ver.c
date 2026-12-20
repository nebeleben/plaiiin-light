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
