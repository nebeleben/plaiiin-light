// Two members changed at the same moment: see swarm_order.h.
#include "swarm_order.h"

#include <stdio.h>
#include <string.h>

static void change(swarm_order_t *o, const uint8_t mac[6], const char *value, int64_t at_ms, bool crossed)
{
    // Of several that cross, `before` stays what it was ahead of them all.
    if (!crossed) memcpy(o->before, o->value, sizeof(o->before));
    snprintf(o->value, sizeof(o->value), "%s", value);
    memcpy(o->mac, mac, sizeof(o->mac));
    o->at_ms = at_ms;
    o->changed = true;
}

void swarm_order_sent(swarm_order_t *o, const uint8_t own[6], bool mine, const char *value, int64_t now_ms)
{
    if (!o->value[0] && !mine) snprintf(o->value, sizeof(o->value), "%s", value);
    if (strcmp(o->value, value) != 0) change(o, own, value, now_ms, false);
}

swarm_order_result_t swarm_order_heard(swarm_order_t *o, const uint8_t own[6], const uint8_t origin[6],
                                       bool relayed, bool mine, const char *value, int64_t at_ms)
{
    if (mine && !o->value[0]) snprintf(o->value, sizeof(o->value), "%s", value);   // the first heard of it
    if (strcmp(o->value, value) == 0) return mine ? SWARM_ORDER_KEEP : SWARM_ORDER_FOLLOW;
    int64_t window = relayed ? SWARM_ORDER_RELAY_MS : SWARM_ORDER_MS;
    int rank = memcmp(origin, o->mac, sizeof(o->mac));   // 0: that lamp's next change
    bool crossed = o->changed && rank != 0 && at_ms - o->at_ms < window;
    bool ours = crossed && memcmp(o->mac, own, sizeof(o->mac)) == 0;
    if (crossed && (rank < 0 || strcmp(o->before, value) == 0))
        return ours ? SWARM_ORDER_KEEP_OURS : SWARM_ORDER_KEEP;
    change(o, origin, value, at_ms, crossed);
    return ours ? SWARM_ORDER_FOLLOW_CROSSED : SWARM_ORDER_FOLLOW;
}

void swarm_order_note(swarm_order_t *o, const char *value)
{
    snprintf(o->value, sizeof(o->value), "%s", value);
}

void swarm_order_take(swarm_order_t *o, const uint8_t origin[6], const char *value, int64_t at_ms)
{
    if (strcmp(o->value, value) != 0) change(o, origin, value, at_ms, false);
}
