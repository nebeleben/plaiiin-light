#pragma once

#include <stdbool.h>
#include <stdint.h>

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
