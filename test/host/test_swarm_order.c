// The rule for changes made on two members at the same moment, alone and in a
// simulated swarm: workers that are busy while they apply a packet, frames
// that get lost, relays, copies, and members on older firmware (without the
// rule). Times as in swarm.c.
#include "swarm_order.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t LOW[6] = { 1 }, HIGH[6] = { 9 }, MID[6] = { 5 };

static swarm_order_t known(const char *value)
{
    swarm_order_t o = {0};
    snprintf(o.value, sizeof(o.value), "%s", value);
    return o;
}

static void test_a_crossing_goes_to_the_higher_mac(void)
{
    swarm_order_t l = known("s"), h = known("s"), m = known("s");
    swarm_order_sent(&l, LOW, true, "a", 1000);
    swarm_order_sent(&h, HIGH, true, "b", 1010);
    assert(swarm_order_heard(&l, LOW, HIGH, false, false, "b", 1012) == SWARM_ORDER_FOLLOW_CROSSED);
    assert(swarm_order_heard(&h, HIGH, LOW, false, false, "a", 1002) == SWARM_ORDER_KEEP_OURS);   // arrived before ours went out
    // a member that only listens, whichever it hears first
    assert(swarm_order_heard(&m, MID, HIGH, false, false, "b", 1012) == SWARM_ORDER_FOLLOW);
    assert(swarm_order_heard(&m, MID, LOW, false, false, "a", 1030) == SWARM_ORDER_KEEP);
    assert(strcmp(l.value, "b") == 0 && strcmp(h.value, "b") == 0 && strcmp(m.value, "b") == 0);
}

static void test_a_later_change_is_followed(void)
{
    swarm_order_t h = known("s");
    swarm_order_sent(&h, HIGH, true, "b", 1000);
    assert(swarm_order_heard(&h, HIGH, LOW, false, false, "a", 1100) == SWARM_ORDER_FOLLOW);
    assert(swarm_order_heard(&h, HIGH, LOW, false, false, "s", 1150) == SWARM_ORDER_FOLLOW);   // the same lamp's next one
}

static void test_an_unchanged_part_does_not_undo_a_change(void)
{
    swarm_order_t l = known("s");
    swarm_order_sent(&l, LOW, true, "a", 1000);
    // the higher one changed something else at that moment
    assert(swarm_order_heard(&l, LOW, HIGH, false, false, "s", 1020) == SWARM_ORDER_KEEP_OURS);
    assert(swarm_order_heard(&l, LOW, HIGH, false, false, "a", 1020) == SWARM_ORDER_FOLLOW);
    assert(swarm_order_heard(&l, LOW, HIGH, false, false, "s", 1120) == SWARM_ORDER_FOLLOW);   // later: meant
}

static void test_a_relayed_packet_gets_more_time(void)
{
    swarm_order_t h = known("s"), g = known("s");
    swarm_order_sent(&h, HIGH, true, "b", 1000);
    swarm_order_sent(&g, HIGH, true, "b", 1000);
    assert(swarm_order_heard(&h, HIGH, LOW, true, false, "a", 1250) == SWARM_ORDER_KEEP_OURS);
    assert(swarm_order_heard(&g, HIGH, LOW, true, false, "a", 1350) == SWARM_ORDER_FOLLOW);
}

static void test_a_change_still_to_be_sent_is_kept(void)
{
    swarm_order_t h = known("s"), l = known("s"), n = {0};
    assert(swarm_order_heard(&h, HIGH, LOW, false, true, "s", 1000) == SWARM_ORDER_KEEP);   // it changed something else
    assert(swarm_order_heard(&h, HIGH, LOW, false, false, "s", 1000) == SWARM_ORDER_FOLLOW);
    swarm_order_sent(&h, HIGH, true, "b", 1050);
    assert(swarm_order_heard(&l, LOW, HIGH, false, false, "b", 1052) == SWARM_ORDER_FOLLOW);
    // it changed the same: the first one counts
    assert(swarm_order_heard(&l, LOW, HIGH, false, true, "c", 1300) == SWARM_ORDER_FOLLOW);
    // nothing known of the swarm yet
    assert(swarm_order_heard(&n, LOW, HIGH, false, true, "s", 1000) == SWARM_ORDER_KEEP);
    swarm_order_sent(&n, LOW, true, "a", 1050);
    assert(n.changed && strcmp(n.before, "s") == 0);
}

static void test_an_unchanged_first_value_is_no_change(void)
{
    swarm_order_t o = {0};
    swarm_order_sent(&o, HIGH, false, "s", 1000);
    assert(!o.changed && strcmp(o.value, "s") == 0);
    assert(swarm_order_heard(&o, HIGH, LOW, false, false, "a", 1010) == SWARM_ORDER_FOLLOW);
}

// ---- simulation -------------------------------------------------------------

#define LAMPS  4
#define PARTS  2     // 0: the effect, whose start takes a while; 1: the brightness
#define QUEUE  8
#define AIR    1024
#define EARLIER 100   // ms into the simulation

typedef struct { int origin; unsigned seq; int hop; int value[PARTS]; int at; } packet_t;

typedef struct {
    uint8_t mac[6];
    bool rule;
    int value[PARTS];
    swarm_order_t order[PARTS];
    bool mine[PARTS];                // changed here, still to be announced
    int starts, started_at;          // the effect being started, 0: none
    unsigned seq, seen[LAMPS];
    packet_t queue[QUEUE];
    int queued;
    int busy_until, turn_at;         // the worker's loop
    int pending_since;               // -1: nothing to announce
    packet_t again;                  // the second copy, or the relay
    int again_at;                    // -1: none
    packet_t late; int late_left, late_at, late_gap;
} lamp_t;

static lamp_t s_lamp[LAMPS];
static int s_n, s_loss;              // lamps; per cent of frames lost
static bool s_line;                  // only neighbours hear each other
static bool s_slow_starts;
static struct { packet_t p; int to; bool used; } s_air[AIR];

static int rnd(int lo, int hi) { return lo + rand() % (hi - lo + 1); }

static void transmit(int from, packet_t p, int now)
{
    for (int to = 0; to < s_n; to++) {
        if (to == from || rnd(1, 100) <= s_loss || (s_line && abs(to - from) > 1)) continue;
        int i = 0;
        while (s_air[i].used) { i++; assert(i < AIR); }
        p.at = now + rnd(1, 4);
        s_air[i].p = p; s_air[i].to = to; s_air[i].used = true;
    }
}

static const char *text(int value)
{
    static char buf[2][16];
    static int k;
    k ^= 1;
    snprintf(buf[k], sizeof(buf[k]), "%d", value);
    return buf[k];
}

static void announce(lamp_t *l, int now)
{
    if (l->pending_since < 0) l->pending_since = now;
}

static void user_change(int i, int part, int value, int now)
{
    lamp_t *l = &s_lamp[i];
    if (l->value[part] == value) return;
    l->value[part] = value;
    l->mine[part] = true;
    if (part == 0 && s_slow_starts) { l->starts = value; l->started_at = now + rnd(80, 300); }
    else announce(l, now);
}

static void worker(int i, int now)
{
    lamp_t *l = &s_lamp[i];
    if (l->starts && now >= l->started_at) { l->starts = 0; l->mine[0] = true; announce(l, now); }
    if (now < l->busy_until) return;
    if (l->again_at >= 0) {          // blocks the worker until it is out
        if (now < l->again_at) return;
        transmit(i, l->again, now);
        l->again_at = -1;
    }
    if (l->queued) {
        packet_t p = l->queue[0];
        memmove(l->queue, l->queue + 1, sizeof(packet_t) * (size_t)--l->queued);
        l->turn_at = now;            // also after a copy of a known packet
        if (p.origin == i || p.seq <= l->seen[p.origin]) return;
        l->seen[p.origin] = p.seq;
        l->late_left = 0;
        l->busy_until = now + 2;
        for (int k = 0; k < PARTS; k++) {
            swarm_order_result_t r = SWARM_ORDER_FOLLOW;
            if (l->rule) r = swarm_order_heard(&l->order[k], l->mac, s_lamp[p.origin].mac, p.hop > 0,
                                               l->mine[k] || (k == 0 && l->starts), text(p.value[k]), p.at);
            if (r <= SWARM_ORDER_FOLLOW_CROSSED && l->value[k] != p.value[k]) {
                l->value[k] = p.value[k];
                if (k == 0) l->busy_until = now + rnd(20, 130);
            }
            if (r == SWARM_ORDER_FOLLOW_CROSSED || r == SWARM_ORDER_KEEP_OURS) announce(l, now);
        }
        if (p.hop == 0) {
            p.hop = 1;
            l->again = p;
            l->again_at = l->busy_until + rnd(10, 49);
        }
        return;
    }
    bool late = l->late_left > 0 && now >= l->late_at;
    if (now < l->turn_at && !late) return;
    l->turn_at = now + 100;
    if (l->pending_since >= 0 && now - l->pending_since >= 100) {
        l->pending_since = -1;
        packet_t p = { .origin = i, .seq = ++l->seq };
        for (int k = 0; k < PARTS; k++) {
            if (l->rule) swarm_order_sent(&l->order[k], l->mac, l->mine[k], text(l->value[k]), now);
            l->mine[k] = false;
            p.value[k] = l->value[k];
        }
        transmit(i, p, now);
        l->again = l->late = p;
        l->again_at = now + 30;
        l->late_left = 3; l->late_gap = 150; l->late_at = now + 30 + 150;
    } else if (late) {
        transmit(i, l->late, now);
        l->late_left--; l->late_gap *= 2; l->late_at = now + l->late_gap;
    }
}

// Every member is changed to a value of its own within spread ms. True when
// all show the same one 4 s later. One of them was changed a second before:
// a worker's 100 ms turns start anew with every packet, so that change leaves
// the lamps on the same beat, and the next two go out within a few ms of each
// other far more often than by chance.
// apart: the second one changes the other part; then both changes must be there.
static bool settles(unsigned seed, int lamps, int changed, int spread, int loss, int old_firmware, bool line, bool apart)
{
    srand(seed);
    memset(s_lamp, 0, sizeof(s_lamp));
    memset(s_air, 0, sizeof(s_air));
    s_n = lamps; s_loss = loss; s_line = line;
    int start[LAMPS], order[LAMPS] = { 0, 1, 2, 3 };
    for (int i = lamps - 1; i > 0; i--) { int j = rnd(0, i), t = order[i]; order[i] = order[j]; order[j] = t; }
    for (int i = 0; i < lamps; i++) {
        lamp_t *l = &s_lamp[i];
        l->mac[0] = (uint8_t)(10 + order[i]);
        l->rule = i >= old_firmware;
        for (int k = 0; k < PARTS; k++) { l->value[k] = 1; l->order[k] = known("1"); }
        l->pending_since = l->again_at = -1;
        l->turn_at = rnd(0, 99);
        start[i] = i < changed ? EARLIER + 900 + rnd(0, spread) : -1;
    }
    for (int now = 0; now < EARLIER + 900 + spread + 4000; now++) {
        if (now == EARLIER) user_change(0, 1, 2, now);
        for (int i = 0; i < AIR; i++) {
            if (!s_air[i].used || s_air[i].p.at > now) continue;
            lamp_t *l = &s_lamp[s_air[i].to];
            if (l->queued < QUEUE) l->queue[l->queued++] = s_air[i].p;
            s_air[i].used = false;
        }
        for (int i = 0; i < lamps; i++) {
            if (start[i] == now) user_change(i, apart && i == 1 ? 1 : 0, 100 + i, now);
            worker(i, now);
        }
    }
    for (int i = 0; i < lamps; i++) {
        if (memcmp(s_lamp[i].value, s_lamp[0].value, sizeof(s_lamp[0].value)) != 0) return false;
        if (apart && (s_lamp[i].value[0] != 100 || s_lamp[i].value[1] != 101)) return false;
    }
    return true;
}

static int apart(const char *what, int rounds, int lamps, int changed, int spread, int loss, int old_firmware, bool line)
{
    int bad = 0;
    for (int i = 0; i < rounds; i++) bad += !settles((unsigned)i + 1, lamps, changed, spread, loss, old_firmware, line, false);
    printf("  %-58s %5d of %d apart\n", what, bad, rounds);
    return bad;
}

static int one_lost(const char *what, int rounds, int lamps, int spread, int loss, int old_firmware)
{
    int bad = 0;
    for (int i = 0; i < rounds; i++) bad += !settles((unsigned)i + 1, lamps, 2, spread, loss, old_firmware, false, true);
    printf("  %-58s %5d of %d with a lost change\n", what, bad, rounds);
    return bad;
}

static void test_a_swarm_settles_on_one_value(void)
{
    const int N = 2000;
    // The lamps themselves: about 1 in 5 at up to 0.12 s (towers, 2.9.0).
    assert(apart("without the rule: 2 lamps, within 0.1 s", N, 2, 2, 100, 5, 2, false) > N / 10);
    assert(apart("2 lamps, within 0.1 s", N, 2, 2, 100, 0, 0, false) == 0);
    assert(apart("2 lamps, within 0.3 s", N, 2, 2, 300, 0, 0, false) == 0);
    assert(apart("2 lamps, 5 % of the frames lost", N, 2, 2, 100, 5, 0, false) < N / 100);
    assert(apart("2 lamps, 20 % lost", N, 2, 2, 100, 20, 0, false) < N / 50);
    assert(apart("2 lamps, one on older firmware", N, 2, 2, 100, 5, 1, false) < N / 50);
    assert(apart("4 lamps, 2 changed", N, 4, 2, 100, 5, 0, false) < N / 100);
    assert(apart("4 lamps, all changed", N, 4, 4, 100, 5, 0, false) < N / 50);
    assert(apart("3 lamps in a line, the ends changed", N, 3, 2, 100, 5, 0, true) < N / 20);
}

static void test_changes_of_different_parts_are_both_kept(void)
{
    const int N = 2000;
    s_slow_starts = true;
    assert(one_lost("without the rule: 2 lamps, within 0.25 s", N, 2, 250, 5, 2) > N / 4);
    assert(one_lost("2 lamps, within 0.25 s", N, 2, 250, 0, 0) == 0);
    assert(one_lost("2 lamps, 5 % of the frames lost", N, 2, 250, 5, 0) < N / 100);
    assert(one_lost("4 lamps, 5 % lost", N, 4, 250, 5, 0) < N / 50);
    assert(apart("2 lamps, effects that take a while to start", N, 2, 2, 250, 5, 0, false) < N / 100);
    assert(apart("4 lamps, the same", N, 4, 4, 250, 5, 0, false) < N / 50);
    s_slow_starts = false;
}

int main(void)
{
    test_a_crossing_goes_to_the_higher_mac();
    test_a_later_change_is_followed();
    test_an_unchanged_part_does_not_undo_a_change();
    test_a_relayed_packet_gets_more_time();
    test_a_change_still_to_be_sent_is_kept();
    test_an_unchanged_first_value_is_no_change();
    test_a_swarm_settles_on_one_value();
    test_changes_of_different_parts_are_both_kept();
    printf("test_swarm_order: 8 tests ok\n");
    return 0;
}
