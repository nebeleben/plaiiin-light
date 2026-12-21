#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// Who is behind when two members of a swarm differ in a part of the state
// that neither has just changed.
//
// A member's announcement carries its whole state. A member that had missed a
// change (frames get lost, at times for seconds on one link) used to put the
// old value back on everyone with its next announcement, whatever it was
// about: a lamp that had not heard "on" switched the whole swarm off again
// when a scene was started on it.
//
// So an announcement says which parts its sender changed, and for every part
// how many changes of it the sender knows of: a count each member keeps, one
// per part (effect or mode, colour, brightness, power), from 0 when it joins
// the swarm or starts.
//  - A part the sender changed is a change, whatever the counts: the last
//    thing done to a lamp counts (two at the same moment: swarm_order.h).
//    Whoever follows it ends with a higher count than before.
//  - A part the sender did not change is only what it knows. With a higher
//    count it knows more than we do: we take its value. With a lower count it
//    is behind: we keep ours and tell it what we know (an announcement of our
//    own, marked as such, that changes nothing where members agree).
//  - Equal counts: 0 on both sides means neither has seen the part changed,
//    and the sender's state is taken as before this rule (the first change in
//    a new swarm makes all lamps alike). Otherwise the values are the same,
//    and if not, the member with the higher MAC address keeps its own.
//
// Plain logic, no ESP-IDF; tested in test/host/test_swarm_ver.c.

typedef enum {
    SWARM_VER_SAME,        // nothing to do
    SWARM_VER_ADOPT,       // the sender knows more: take its value
    SWARM_VER_KEEP_TELL,   // the sender is behind: keep ours and tell it
} swarm_ver_result_t;

// A part the sender did not change. *mine: our count, raised to the sender's
// if that is higher. differs: its value is not ours. telling: the packet only
// tells what its sender knows. rank: the sender's MAC compared with ours
// (above 0: the higher one).
swarm_ver_result_t swarm_ver_heard(uint32_t *mine, uint32_t theirs, bool differs, bool telling, int rank);

// A part the sender changed, and we follow: *mine becomes our count after
// it. True if the sender's count is not ahead of ours, so it was behind when
// it made the change: it is told the new count.
bool swarm_ver_followed(uint32_t *mine, uint32_t theirs);

// Tunes have a count of their own, like the parts above, but their values
// travel in kind 2 only: a state packet just says how many tune changes its
// sender knows of. A member with a lower count is sent the tunes of the effect
// both play; one with a higher count is asked for them.
//
// A kind 2 carries its sender's count. change: it is a tune change (not tunes
// sent again for a member that was behind, which only raise the count). True:
// the sender was behind when it made the change, and is told the new count.
bool swarm_ver_tunes_heard(uint32_t *mine, uint32_t theirs, bool change);

// Two tune changes of one effect made at the same moment on two lamps cross
// on the air, and each lamp used to take the other's: the two ended swapped.
// So, as for the other parts (swarm_order.h): a tune change that arrives
// within SWARM_TUNES_CROSS_MS (relayed: SWARM_TUNES_RELAY_MS) of another
// lamp's change of the same effect, made here or heard, was made at the same
// moment, and every member keeps the one of the lamp with the higher MAC.
#define SWARM_TUNES_CROSS_MS  100
#define SWARM_TUNES_RELAY_MS  350

typedef struct {
    char    effect[33];
    uint8_t mac[6];      // whose change it was
    int64_t at_ms;       // when it was sent or arrived
} swarm_tunes_change_t;

typedef enum {
    SWARM_TUNES_TAKE,        // apply it
    SWARM_TUNES_KEEP,        // it crossed one that counts: leave ours
    SWARM_TUNES_KEEP_OURS,   // ... which is our own: send ours once more
} swarm_tunes_result_t;

// This lamp (MAC own) sends a tune change of `effect`.
void swarm_ver_tunes_sent(swarm_tunes_change_t *last, const uint8_t own[6], const char *effect, int64_t now_ms);

// A tune change of `effect` from `origin` arrives at at_ms.
swarm_tunes_result_t swarm_ver_tunes_change(swarm_tunes_change_t *last, const uint8_t own[6],
                                            const uint8_t origin[6], const char *effect, bool relayed,
                                            int64_t at_ms);

// Which scene start is the later one. Arrival times can't tell: a start made
// after the lamp had followed another member's could arrive within the window
// of a crossing (only a relayed copy got through) and lose to it on one lamp,
// and a lamp that lost the scene packet took the look without the name.
//
// So every member knows the start its scene comes from: how many scene starts
// in the swarm the lamp that made it knew of, plus one, and that lamp's MAC
// address. A start made here counts one more than the one known here. Of two
// starts the one with the higher count is the later (it was made knowing of
// the other); with equal counts they were made at the same moment, and the
// one from the higher MAC address counts. A member that knows an older start
// takes the later one with its look; one that knows a later one keeps it and
// tells the sender.
typedef struct {
    uint32_t count;     // 0: none known since joining
    uint8_t  by[6];     // MAC address of the lamp that made it
} swarm_ver_start_t;

// Above 0: a is the later start; 0: the same one; below 0: b is.
int swarm_ver_start_cmp(const swarm_ver_start_t *a, const swarm_ver_start_t *b);

// A start made here (MAC own), after *known: *known becomes it.
void swarm_ver_start_own(swarm_ver_start_t *known, const uint8_t own[6]);
