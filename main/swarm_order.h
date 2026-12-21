#pragma once

#include <stdbool.h>
#include <stdint.h>

// Whose change counts when two members of a swarm are changed at the same
// moment.
//
// A member announces a change ~0.1 s after it is made and follows what the
// others announce. Two announcements that crossed on the air used to swap the
// two lamps: each had sent its own state and then took the other's, for good.
// Now a change that arrives within SWARM_ORDER_MS of another one (made here or
// heard) counts as made at the same moment, and every member settles on the
// same one: that of the lamp with the higher MAC address. A member that hears
// a change before it has sent its own never sends that one any more, and what
// is changed later goes out at least 0.1 s after the first was heard: so
// within that time it is a crossing, after it a new change that is followed.
//
// One swarm_order_t per part of the state (effect or mode, colour, brightness,
// power) and one for the scene, its value written as text. A packet always
// carries the whole state: a part its sender did not change still has the
// value from before. Two cases, in both of which it must not undo a change:
//  - The change has been sent: told by `before`.
//  - The change was made here and is still to be sent (`mine`): told by
//    `value`, the last one the swarm knew. Without this a change of the colour
//    here was lost whenever a member's change of the brightness arrived in the
//    0.1 to 0.4 s before it went out (27 of 48 rounds within 0.25 s).
// If the sender did change the same part, its change counts, being the first.
//
// No protocol change: members on older firmware take part as before. Plain
// logic, no ESP-IDF; tested in test/host/test_swarm_order.c.

#define SWARM_ORDER_MS        100
#define SWARM_ORDER_RELAY_MS  350   // a relayed packet took its time
#define SWARM_ORDER_CAP       34    // a 32-character effect name, its mode, 0

typedef struct {
    char    value[SWARM_ORDER_CAP];    // as last announced or followed
    char    before[SWARM_ORDER_CAP];   // the one before the last change
    uint8_t mac[6];                    // whose change that was
    int64_t at_ms;                     // when it was sent or arrived
    bool    changed;                   // there was one
} swarm_order_t;

typedef enum {
    SWARM_ORDER_FOLLOW,        // take the value
    SWARM_ORDER_FOLLOW_CROSSED,// take it; it crossed a change of our own, which is void
    SWARM_ORDER_KEEP,          // keep the value we have
    SWARM_ORDER_KEEP_OURS,     // keep it; it is our own change, announce it again
} swarm_order_result_t;

// This lamp (MAC `own`) announces `value` at now_ms. mine: it was changed here
// (otherwise the first value of all is only noted, not taken for a change).
void swarm_order_sent(swarm_order_t *o, const uint8_t own[6], bool mine, const char *value, int64_t now_ms);

// A packet from `origin` with `value` arrived at at_ms. mine: this part was
// changed here and has not been announced yet.
swarm_order_result_t swarm_order_heard(swarm_order_t *o, const uint8_t own[6], const uint8_t origin[6],
                                       bool relayed, bool mine, const char *value, int64_t at_ms);

// `value` was taken from a member that knew more (swarm_ver.h): noted, but no
// change that another one can cross.
void swarm_order_note(swarm_order_t *o, const char *value);

// `value` from `origin` is taken at at_ms, settled otherwise (a later scene
// start, swarm_ver.h): a change like a followed one.
void swarm_order_take(swarm_order_t *o, const uint8_t origin[6], const char *value, int64_t at_ms);
