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

// --- scene starts ---------------------------------------------------------

static void test_a_start_that_knew_of_more_is_the_later(void)
{
    swarm_ver_start_t a = { 3, { 0x84 } }, b = { 2, { 0xd0 } };
    assert(swarm_ver_start_cmp(&a, &b) > 0);
    assert(swarm_ver_start_cmp(&b, &a) < 0);
    b.count = 3;   // made at the same moment: the higher MAC
    assert(swarm_ver_start_cmp(&a, &b) < 0);
    assert(swarm_ver_start_cmp(&b, &b) == 0);
    swarm_ver_start_own(&a, (const uint8_t[6]){ 0x88 });
    assert(a.count == 4 && a.by[0] == 0x88);
}

// Three lamps with scenes. A start goes out as a scene packet (lost on some
// links) and a state packet with the start it comes from.
#define LAMPS 3
static struct { swarm_ver_start_t start; int scene; bool told; } sl[LAMPS];
static const uint8_t SMAC[LAMPS][6] = { { 0x88 }, { 0x84 }, { 0xd0 } };   // like the two towers and the C5

static void scenes_reset(void)
{
    memset(sl, 0, sizeof(sl));
}

static void scene_start(int at, int scene)
{
    swarm_ver_start_own(&sl[at].start, SMAC[at]);
    sl[at].scene = scene;
}

// A state packet from `from` reaches `to`.
static void scene_state(int from, int to)
{
    int cmp = swarm_ver_start_cmp(&sl[from].start, &sl[to].start);
    if (cmp > 0) {
        sl[to].start = sl[from].start;
        sl[to].scene = sl[from].scene;
    } else if (cmp < 0) {
        sl[to].told = true;   // it tells the sender, with a state packet of its own
    }
}

static void scenes_settle(void)
{
    for (int round = 0; round < 3; round++)
        for (int from = 0; from < LAMPS; from++)
            if (sl[from].told || round == 0) {
                sl[from].told = false;
                for (int to = 0; to < LAMPS; to++) if (to != from) scene_state(from, to);
            }
}

static void test_a_start_made_after_following_another_wins_on_every_lamp(void)
{
    // Tower 0 starts 1; tower 1 follows it, then starts 2. The C5 started 3
    // at first but followed 1, and hears of 2 late (a relayed copy only):
    // by arrival time a crossing that tower 0 wins.
    scenes_reset();
    scene_start(2, 3);
    scene_start(0, 1);
    sl[2].start = (swarm_ver_start_t){ 0 };   // its own was never sent: it followed 1
    scene_state(0, 1);
    scene_state(0, 2);
    scene_start(1, 2);
    scene_state(1, 0);
    scene_state(1, 2);
    for (int i = 0; i < LAMPS; i++) assert(sl[i].scene == 2);
}

static void test_scenes_started_at_the_same_moment_end_as_one_in_any_order(void)
{
    // Every order in which the three state packets reach the others.
    int orders[6][3] = { { 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 } };
    for (int o = 0; o < 6; o++) {
        scenes_reset();
        for (int i = 0; i < LAMPS; i++) scene_start(i, i + 1);
        for (int k = 0; k < LAMPS; k++)
            for (int to = 0; to < LAMPS; to++) if (to != orders[o][k]) scene_state(orders[o][k], to);
        scenes_settle();
        for (int i = 0; i < LAMPS; i++) assert(sl[i].scene == 3);   // the C5's: the highest MAC
    }
}

static void test_a_lamp_that_missed_a_start_gets_it_with_any_later_packet(void)
{
    scenes_reset();
    scene_start(0, 1);
    scene_state(0, 1);            // the C5 hears nothing of it
    scene_state(1, 2);            // but tower 1 says what it knows
    assert(sl[2].scene == 1);
    scene_start(2, 2);            // and a start there now is the later one
    scenes_settle();
    for (int i = 0; i < LAMPS; i++) assert(sl[i].scene == 2);
}

static void test_a_tune_change_raises_the_count_past_both(void)
{
    uint32_t mine = 3;
    assert(!swarm_ver_tunes_heard(&mine, 7, true));    // the sender knew more
    assert(mine == 7);
    assert(swarm_ver_tunes_heard(&mine, 2, true));     // it was behind: told
    assert(mine == 8);
}

static void test_tunes_sent_again_only_raise_the_count(void)
{
    uint32_t mine = 3;
    assert(!swarm_ver_tunes_heard(&mine, 5, false));
    assert(mine == 5);
    assert(!swarm_ver_tunes_heard(&mine, 5, false));   // a lamp that knew as much: no change, nobody told
    assert(!swarm_ver_tunes_heard(&mine, 1, false));
    assert(mine == 5);
}

static const uint8_t LOW[6] = {1, 0, 0, 0, 0, 1}, HIGH[6] = {1, 0, 0, 0, 0, 9}, THIRD[6] = {1, 0, 0, 0, 0, 5};

static void test_tunes_changed_at_the_same_moment_end_as_the_higher_macs(void)
{
    // On the higher lamp: its own change, then the other's crossing it.
    swarm_tunes_change_t hi = {0};
    swarm_ver_tunes_sent(&hi, HIGH, "fx", 1000);
    assert(swarm_ver_tunes_change(&hi, HIGH, LOW, "fx", false, 1020) == SWARM_TUNES_KEEP_OURS);
    // On the lower lamp: the higher one's counts.
    swarm_tunes_change_t lo = {0};
    swarm_ver_tunes_sent(&lo, LOW, "fx", 1000);
    assert(swarm_ver_tunes_change(&lo, LOW, HIGH, "fx", false, 1020) == SWARM_TUNES_TAKE);
    // On a third lamp, in either order.
    swarm_tunes_change_t a = {0}, b = {0};
    assert(swarm_ver_tunes_change(&a, THIRD, HIGH, "fx", false, 1010) == SWARM_TUNES_TAKE);
    assert(swarm_ver_tunes_change(&a, THIRD, LOW, "fx", false, 1015) == SWARM_TUNES_KEEP);
    assert(swarm_ver_tunes_change(&b, THIRD, LOW, "fx", false, 1010) == SWARM_TUNES_TAKE);
    assert(swarm_ver_tunes_change(&b, THIRD, HIGH, "fx", true, 1300) == SWARM_TUNES_TAKE);   // relayed, late
}

static void test_a_later_tune_change_is_followed_whoever_made_it(void)
{
    swarm_tunes_change_t hi = {0};
    swarm_ver_tunes_sent(&hi, HIGH, "fx", 1000);
    assert(swarm_ver_tunes_change(&hi, HIGH, LOW, "fx", false, 1200) == SWARM_TUNES_TAKE);
    assert(swarm_ver_tunes_change(&hi, HIGH, LOW, "fx", false, 1210) == SWARM_TUNES_TAKE);   // its next one
    swarm_ver_tunes_sent(&hi, HIGH, "fx", 2000);
    assert(swarm_ver_tunes_change(&hi, HIGH, LOW, "other", false, 2010) == SWARM_TUNES_TAKE);   // another effect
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
    test_a_start_that_knew_of_more_is_the_later();
    test_a_start_made_after_following_another_wins_on_every_lamp();
    test_scenes_started_at_the_same_moment_end_as_one_in_any_order();
    test_a_lamp_that_missed_a_start_gets_it_with_any_later_packet();
    test_a_tune_change_raises_the_count_past_both();
    test_tunes_sent_again_only_raise_the_count();
    test_tunes_changed_at_the_same_moment_end_as_the_higher_macs();
    test_a_later_tune_change_is_followed_whoever_made_it();
    printf("test_swarm_ver: 19 tests ok\n");
    return 0;
}
