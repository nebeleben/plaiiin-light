// The rule for a part of the state two swarm members differ in: alone, and in
// a simulated swarm of lamps that miss packets, start again or join later.
#include "swarm_ver.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_a_member_that_knows_more_is_followed(void)
{
    uint32_t mine = 3;
    assert(swarm_ver_heard(&mine, 5, true, false, -1) == SWARM_VER_ADOPT);
    assert(mine == 5);
    mine = 3;
    assert(swarm_ver_heard(&mine, 5, false, false, -1) == SWARM_VER_SAME);   // the value was right, the count is learned
    assert(mine == 5);
}

static void test_a_member_that_is_behind_is_told(void)
{
    uint32_t mine = 5;
    assert(swarm_ver_heard(&mine, 4, true, false, 1) == SWARM_VER_KEEP_TELL);
    assert(swarm_ver_heard(&mine, 0, true, false, 1) == SWARM_VER_KEEP_TELL);   // one that has just started
    assert(swarm_ver_heard(&mine, 4, false, false, 1) == SWARM_VER_SAME);       // behind in the count only
    assert(mine == 5);
}

static void test_a_part_nobody_has_seen_changed_is_taken_from_the_sender(void)
{
    uint32_t mine = 0;
    assert(swarm_ver_heard(&mine, 0, true, false, -1) == SWARM_VER_ADOPT);
    assert(swarm_ver_heard(&mine, 0, true, true, 1) == SWARM_VER_SAME);   // but not from one that only tells
    assert(mine == 0);
}

static void test_equal_counts_go_to_the_higher_mac(void)
{
    uint32_t mine = 2;
    assert(swarm_ver_heard(&mine, 2, true, false, 1) == SWARM_VER_ADOPT);
    assert(swarm_ver_heard(&mine, 2, true, false, -1) == SWARM_VER_KEEP_TELL);
    assert(swarm_ver_heard(&mine, 2, false, false, -1) == SWARM_VER_SAME);
    assert(mine == 2);
}

static void test_a_followed_change_counts_higher_than_before(void)
{
    uint32_t mine = 4;
    assert(!swarm_ver_followed(&mine, 5) && mine == 5);
    assert(swarm_ver_followed(&mine, 5) && mine == 6);    // made by a member that had missed one
    assert(swarm_ver_followed(&mine, 1) && mine == 7);    // or that has just started
}

// ---- a simulated swarm: one part (the value) and the rules as swarm.c uses them ----

#define N 4
typedef struct { int value; uint32_t ver; bool tell; } lamp_t;
typedef struct { int from; int value; uint32_t ver; bool changed; bool telling; } packet_t;

static lamp_t lamp[N];

static packet_t change(int i, int value)
{
    lamp[i].value = value;
    lamp[i].ver++;
    return (packet_t){ .from = i, .value = value, .ver = lamp[i].ver, .changed = true };
}

// What lamp i sends when something else was changed on it, or when it tells.
static packet_t state(int i, bool telling)
{
    lamp[i].tell = false;
    return (packet_t){ .from = i, .value = lamp[i].value, .ver = lamp[i].ver, .telling = telling };
}

static void hear(int i, packet_t p)
{
    if (i == p.from) return;
    lamp_t *l = &lamp[i];
    if (p.changed) {
        l->value = p.value;
        if (swarm_ver_followed(&l->ver, p.ver)) l->tell = true;
        return;
    }
    switch (swarm_ver_heard(&l->ver, p.ver, l->value != p.value, p.telling, p.from - i)) {
    case SWARM_VER_ADOPT:     l->value = p.value; break;
    case SWARM_VER_KEEP_TELL: l->tell = true; break;
    default: break;
    }
}

// Everyone but `deaf` hears it (-1: all do).
static void send(packet_t p, int deaf)
{
    for (int i = 0; i < N; i++) if (i != deaf) hear(i, p);
}

// Members that have something to tell do so, until nobody has.
static void settle(void)
{
    for (int round = 0; round < 20; round++) {
        int who = -1;
        for (int i = 0; i < N && who < 0; i++) if (lamp[i].tell) who = i;
        if (who < 0) return;
        send(state(who, true), -1);
    }
    assert(!"the swarm keeps telling");
}

static void all_show(int value)
{
    for (int i = 0; i < N; i++) assert(lamp[i].value == value);
}

static void start(int value)
{
    memset(lamp, 0, sizeof(lamp));
    for (int i = 0; i < N; i++) lamp[i].value = value;
}

static void test_a_lamp_that_missed_a_change_does_not_put_the_old_value_back(void)
{
    for (int deaf = 0; deaf < N; deaf++) {
        start(1);
        send(change((deaf + 1) % N, 2), deaf);   // missed by one lamp
        assert(lamp[deaf].value == 1);
        send(state(deaf, false), -1);             // something else is changed on it
        settle();
        all_show(2);
    }
}

static void test_a_lamp_that_missed_a_change_gets_it_with_the_next_packet(void)
{
    start(1);
    send(change(0, 2), 3);
    send(state(1, false), -1);   // another member announces something else
    settle();
    all_show(2);
}

static void test_a_change_made_on_a_lamp_that_was_behind_counts(void)
{
    for (int deaf = 0; deaf < N; deaf++) {
        start(1);
        send(change((deaf + 1) % N, 2), deaf);
        send(change((deaf + 2) % N, 3), deaf);   // two missed
        send(change(deaf, 4), -1);               // the last thing done counts
        settle();
        all_show(4);
        for (int i = 0; i < N; i++) assert(lamp[i].ver == lamp[0].ver);
        // and a member that missed that one hears of it from any other
        send(change(deaf, 5), (deaf + 1) % N);
        send(state((deaf + 2) % N, false), -1);
        settle();
        all_show(5);
    }
}

static void test_a_lamp_that_started_again_takes_the_swarms_state(void)
{
    start(1);
    send(change(0, 2), -1);
    lamp[2] = (lamp_t){ .value = 7 };   // back from a restart, with what it had stored
    send(state(2, false), -1);          // something else is changed on it
    settle();
    all_show(2);
    lamp[3] = (lamp_t){ .value = 7 };
    send(state(0, false), -1);          // or it hears a member first
    settle();
    all_show(2);
}

static void test_a_new_swarm_takes_the_state_of_the_lamp_changed_first(void)
{
    memset(lamp, 0, sizeof(lamp));
    for (int i = 0; i < N; i++) lamp[i].value = 10 + i;   // all different, none ever changed
    send(state(1, false), -1);
    settle();
    all_show(11);
}

static void test_lamps_that_differ_with_equal_counts_end_alike(void)
{
    start(1);
    send(change(0, 2), -1);
    lamp[1].value = 8;   // should not happen; whatever any of them sends next settles it
    lamp[3].value = 9;
    send(state(2, false), -1);
    settle();
    for (int i = 1; i < N; i++) assert(lamp[i].value == lamp[0].value);
    for (int first = 0; first < N; first++) {
        start(1);
        send(change(0, 2), -1);
        lamp[1].value = 8;
        send(state(first, true), -1);
        settle();
        for (int i = 1; i < N; i++) assert(lamp[i].value == lamp[0].value);
    }
}

int main(void)
{
    test_a_member_that_knows_more_is_followed();
    test_a_member_that_is_behind_is_told();
    test_a_part_nobody_has_seen_changed_is_taken_from_the_sender();
    test_equal_counts_go_to_the_higher_mac();
    test_a_followed_change_counts_higher_than_before();
    test_a_lamp_that_missed_a_change_does_not_put_the_old_value_back();
    test_a_lamp_that_missed_a_change_gets_it_with_the_next_packet();
    test_a_change_made_on_a_lamp_that_was_behind_counts();
    test_a_lamp_that_started_again_takes_the_swarms_state();
    test_a_new_swarm_takes_the_state_of_the_lamp_changed_first();
    test_lamps_that_differ_with_equal_counts_end_alike();
    printf("test_swarm_ver: 11 tests ok\n");
    return 0;
}
