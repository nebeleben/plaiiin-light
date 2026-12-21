#include "swarm.h"
#include "swarm_order.h"
#include "swarm_ver.h"
#include "swarm_radio.h"
#include "light_api.h"
#include "js_api.h"
#include "js_player.h"
#include "led_control.h"
#include "config_store.h"
#include "scene_api.h"
#include "scene_run.h"
#include "wifi.h"
#include "cJSON.h"

#include "mbedtls/md.h"
#include "mbedtls/constant_time.h"

#include "esp_wifi.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include <string.h>
#include <stdlib.h>

static const char *TAG = "swarm";

// Defined in light_api.c (added alongside this task's notify hooks) but
// deliberately not added to light_api.h — light_api.h is outside this task's
// file scope. Returns the persisted lamp mode ("api"|"js"|"frame"), ignoring
// any live "stream" override, mirroring the same internal read GET
// /api/state and GET /api/mode use before folding the stream check in. A
// follow-up task can promote this to light_api.h if another caller needs it.
void light_api_get_persistent_mode(char *out, size_t out_len);

// =============================================================================
// Packet format — "PLSW" v1 (docs/superpowers/plans/2026-07-31-swarm-firmware.md
// Global Constraints table). Fixed-offset, little-endian seq, <=250 B total.
//
//   off | size | field
//   ----|------|------
//     0 |    4 | magic "PLSW"
//     4 |    1 | version = 1
//     5 |    8 | swarm id (raw bytes of the 16-hex id)
//    13 |    6 | origin STA MAC
//    19 |    4 | seq (u32 LE, per-origin monotonic)
//    23 |    1 | hop (0 = original, 1 = relayed)
//    24 |    1 | on/off (0|1)
//    25 |    3 | color r,g,b
//    28 |    1 | brightness
//    29 |    1 | mode (0 = api, 1 = js, 2 = no-change — origin is in
//               frame/stream/any other mode; receivers apply on/color/
//               brightness and skip mode+effect entirely)
//    30 |    1 | effect-name length L (0-32)
//    31 |    L | effect name (no NUL)
//  31+L |   16 | HMAC-SHA256 over bytes [0, 31+L), truncated to 16 bytes
//
// "PLSW" v2 — extension packets (2.7.0), sent NEXT TO the v1 snapshot, never
// instead of it. Same first 24 bytes and the same per-origin seq counter;
// a v1 lamp drops them at its version check (silently, before any crypto),
// so mixed-firmware swarms keep mirroring the v1 state as before.
//
//   off | size | field
//   ----|------|------
//     0 |   24 | magic, version = 2, swarm id, origin, seq, hop (as v1)
//    24 |    1 | kind: 1 = scene activated, 2 = tunes (params),
//               3 = timed scene started (lamps with the player),
//               4 = state
//    25 |    1 | name length L (1-32): the scene name (kinds 1 and 3) or the
//               effect name (kinds 2 and 4); L = 0 in kind 1 = "the scene
//               ended", in kind 4 = no effect
//    26 |    L | name
//   kind 2 only, after the name:
//       |    1 | count N
//       |  N x | [1 len K (1-32)] [K param name] [4 float32 LE value]
//       |    4 | after 2.9.0: how many tune changes its sender knows of, u32 LE
//       |    1 | flags: bit 0 = no change, sent again for a member that is
//               behind (lamps up to 2.9.0 stop reading after the N values)
//   kind 3 only (timed scene started; lamps with the player), after the name:
//       |    8 | start time, unix ms, LE (0 = none: start on arrival)
//       |    1 | flags: bit 0 = switch on
//   kind 4 only (state), after the name:
//       |    6 | on/off, colour r,g,b, brightness, mode: as bytes 24-29 of v1
//       |    1 | what its sender changed: bit 0 effect or mode, 1 colour,
//               2 brightness, 3 power, 4 the scene (this is a scene's look);
//               bit 7: nothing, it only tells what it knows
//       | 4x4 | how many changes of effect/mode, colour, brightness and
//               power its sender knows of, u32 LE each
//       |    4 | the scene start its sender's scene comes from: its count,
//       |    6 | u32 LE, and the MAC of the lamp that made it (swarm_ver.h)
//       |    1 | scene name length S (0-32; 0: no scene)
//       |    S | scene name
//       |    8 | the run that scene is, if it is a timed one: its start
//       |    1 | time and flags, as in kind 3; flags bit 1: a run (none:
//               all 9 bytes 0)
//       |    4 | how many tune changes its sender knows of, u32 LE (kind 2)
//   end |   16 | HMAC-SHA256 over everything before it, truncated
//
// A scene packet makes every peer that has a scene of that name activate its
// own copy; a params packet applies the values to the peer's copy of the
// effect (a long list is split over several packets — partial is fine).
// A timed scene is announced by kind 1 (for members on older firmware, which
// activate its start look) and then kind 3, never by a v1 snapshot: a member
// with the player ignores kind 1 for a timed scene of its own and starts it
// on kind 3, at the origin's start time. A snapshot or tunes still pending
// from a change made just before the start go out ahead of both.
//
// Two members changed at the same moment send snapshots that cross. Every
// member then settles on one of the two, part by part: see swarm_order.h. The
// same goes for two scenes started at the same moment (kinds 1 and 3), and
// for two tune changes of one effect (kind 2, see swarm_ver.h).
//
// Kind 4 is the v1 snapshot with what the snapshot cannot say: which parts
// its sender changed, and how much it knows about the others (swarm_ver.h).
// Every announcement of the state is both: kind 4 for members that know it,
// then the snapshot for those that don't. The snapshot has the lower seq of
// the two although it goes out second, so a member that took the kind 4 drops
// the snapshot as old, and one that gets the snapshot first still takes the
// kind 4. A member never applies a snapshot from one that sends kind 4.
//
// Which of two scene starts counts is settled by kind 4 too: it says which
// start its sender's scene comes from (swarm_ver.h), and the later start wins
// on every member, whenever and in whatever order the packets arrive. A plain
// start is a kind 1 with its kind 4 30 ms behind it; a member that knows the
// sender sends kind 4 holds the kind 1 for that (a lost kind 1 is no loss: the
// kind 4 names the scene). A timed start is a kind 1, its kind 3, and its
// kind 4 30 ms behind that, which names the run as well: a member holds the
// kind 1 and kind 3 for it in the same way. A start nothing comes behind for
// is not taken: the member tells what it knows, and one that knows a later
// start answers (with its run, if it is in one, which the member joins).
//
// NOTE the HMAC-covered region INCLUDES the hop byte (offset 23) — a
// relayer that flips hop 0->1 therefore MUST recompute the tag over the
// mutated bytes with the shared swarm key (it has the key, being a member);
// the original origin's tag no longer validates once hop changes. See
// swarm_handle_rx()'s relay step.
// =============================================================================

#define SW_MAGIC            "PLSW"
#define SW_MAGIC_LEN        4
#define SW_VERSION          1
#define SW_VERSION_EXT      2
#define SW_EXT_HDR_LEN      24   // bytes before the kind byte
#define SW_KIND_SCENE       1
#define SW_KIND_PARAMS      2
#define SW_KIND_TIMED       3
#define SW_KIND_STATE       4
#define SW_TIMED_BODY_LEN   9    // start time (8) + flags (1)
#define SW_STATE_BODY_LEN   34   // state (6) + changed (1) + counts (4 x 4) + scene start (10) + S (1)
#define SW_STATE_RUN_LEN    9    // after the scene name: start time (8) + flags (1), as kind 3
#define SW_STATE_TUNES_LEN  4    // then the tune count
#define SW_TUNES_AGAIN      0x01 // kind 2 flags: no change, sent again for a member that is behind
#define SW_RUN_ON           0x01 // kind 3 and kind 4 flags: switch on
#define SW_RUN_ACTIVE       0x02 // kind 4 flags: the scene is a run from that start
#define SW_STATE_TELLING    0x80 // in the changed byte: nothing was changed, the sender only tells
#define SW_BARE_SNAPSHOTS   3    // so many v1 snapshots in a row without a state packet: older firmware
#define SW_MAX_PARAM_NAME   32
#define SW_ID_LEN           8    // raw bytes (16 hex chars)
#define SW_MAC_LEN          6
#define SW_KEY_LEN          32   // raw bytes (64 hex chars)
#define SW_HMAC_LEN         16   // truncated tag
#define SW_MAX_NAME_LEN     32
#define SW_HEADER_LEN       31   // bytes [0, 31) — everything before the effect name
#define SW_MAX_PACKET_LEN   250

#define SW_OFF_HOP          23

// ESP-NOW broadcasts are neither acknowledged nor sent again, and a lamp
// misses some: 3 to 9 % of them between two lamps in one room, at times 20 %
// and several in a row. So every packet this lamp originates goes out more
// than once, as the same bytes with the same seq: a member that got one drops
// the others at de-dupe, so nothing is applied or relayed twice (lamps on
// older firmware do the same).
//  - At once and again SW_COPY_GAP_MS later, before anything newer goes out
//    (a copy arriving after a newer seq would be dropped too).
//  - The last packet sent (the two of a state announcement) three more times,
//    after SW_LATE_GAP_MS and then
//    twice and four times that (about 1.1 s in all), to get past a stretch
//    of loss: frames are lost together over a few hundred ms (four tries
//    within 0.33 s still all failed for 1 change in 400), not over seconds.
//    Not once this lamp has sent something newer (s_seq moved on) or has
//    taken a packet from a peer: then it is no longer the swarm's last word,
//    and a late copy would put an old state over a newer one on a member
//    that missed the first two.
// Worker task only.
#define SW_COPY_GAP_MS      30
#define SW_LATE_COPIES      3
#define SW_LATE_GAP_MS      150
static uint8_t  s_late_pkt[2][SW_MAX_PACKET_LEN];
static size_t   s_late_len[2];
static uint32_t s_late_next_seq;
static int      s_late_left;
static int64_t  s_late_at_ms;
static int32_t  s_late_gap_ms;

// RX queue slot — fixed size, no heap. Matches the plan's exact layout.
typedef struct {
    uint8_t data[SW_MAX_PACKET_LEN];
    uint8_t len;
    uint8_t mac[6];   // ESP-NOW sender (radio hop, not necessarily the packet's origin)
    int64_t at_ms;    // when it arrived: the worker may get to it later
} swarm_rx_item_t;

// Parsed+validated snapshot.
typedef struct {
    uint8_t  origin[6];
    uint32_t seq;
    uint8_t  hop;
    bool     on;
    uint8_t  r, g, b;
    uint8_t  brightness;
    uint8_t  mode;         // 0 = api, 1 = js, 2 = no-change (skip mode+effect on apply)
    char     name[SW_MAX_NAME_LEN + 1];
} swarm_snapshot_t;

// De-dupe LRU entry.
typedef struct {
    bool     valid;
    uint8_t  mac[6];
    uint32_t seq;
    uint32_t last_used;
    // This member sends state packets (kind 4): its snapshots are not applied.
    bool     states;
    uint32_t state_seq;      // of the last one taken
    bool     snap_relayed;   // the snapshot that goes with it was passed on
    uint8_t  bare;           // snapshots taken since, with no state packet
    // Its scene start (kind 1, and kind 3 if timed), held until its kind 4
    // says how it is taken: see swarm_handle_rx_ext().
    bool     k1_held;
    uint32_t k1_seq;
    int64_t  k1_due_ms;      // nothing came behind it by then
    // The tune count of its last kind 2: one change goes out as several
    // packets when the effect has many tunes, and counts once.
    bool     tunes_seen;
    uint32_t tunes_ver;
} swarm_dedupe_entry_t;

#define SW_DEDUPE_SIZE 16
#define SW_HELD_MS     300   // a member's scene start waits so long for its kind 4

// -----------------------------------------------------------------------------
// State — all of this (except the counters, which have documented multi-task
// writers) is touched only by: the public API functions (called from whatever
// task owns the HTTP/BLE handler that's provisioning) and the worker task
// (swarm_handle_rx / swarm_broadcast_snapshot). Membership changes (join/
// leave/enable) are rare, operator-driven calls — no locking is used, matching
// this file's other single-flag members (s_applying, s_tx_pending) and the
// existing codebase's "plain volatile / accepted benign race" pattern (see
// swarm_radio.c). See the Task 2 report's concurrency self-review for the
// exact task-touches-what breakdown.
// -----------------------------------------------------------------------------
static bool    s_member = false;
static bool    s_enabled = false;
static char    s_id_hex[17] = {0};
static uint8_t s_id_raw[SW_ID_LEN] = {0};
static uint8_t s_key_raw[SW_KEY_LEN] = {0};
static int     s_channel = 0;
static uint8_t s_own_mac[6] = {0};
static bool    s_own_mac_valid = false;

static uint32_t s_seq = 0;   // next sequence number to send

// Loop prevention: true while the worker applies a received packet. What the
// apply itself changes is not announced (see applying_here()).
static volatile bool s_applying = false;

// TX coalescing.
static volatile bool    s_tx_pending = false;
static volatile int64_t s_tx_pending_since_ms = 0;

// v2 extension TX — set from any task, consumed by the worker. The names are
// copied under a spinlock (the only state here wider than a flag).
static portMUX_TYPE     s_ext_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool    s_scene_pending = false;
static char             s_scene_name[SW_MAX_NAME_LEN + 1];
static volatile bool    s_params_pending = false;
static volatile int64_t s_params_pending_since_ms = 0;
static char             s_params_name[SW_MAX_NAME_LEN + 1];
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
static volatile bool    s_timed_pending = false;
static char             s_timed_name[SW_MAX_NAME_LEN + 1];
static int64_t          s_timed_start_ms;
static bool             s_timed_on;
// A run ended here by a change (not by itself, not by another timed start):
// a state snapshot goes out at once and twice more, ~200 ms apart, each a new
// packet. s_tx_run_end_only: the pending snapshot was asked for by that end
// alone (no change of state since), so a timed start right after cancels it.
#define SW_RUN_END_REPEATS     2
#define SW_RUN_END_GAP_MS      200
static volatile uint8_t s_snapshot_repeats = 0;
static volatile bool    s_tx_run_end_only = false;
// Queued to wake the worker at once; dropped by swarm_handle_rx (too short).
static const swarm_rx_item_t s_wake_item;
#endif

// Diagnostics — written only by the worker task; read from any task via
// swarm_debug_stats(), so kept volatile for cross-task visibility.
static volatile uint32_t s_drop_auth = 0;
static volatile uint32_t s_drop_replay = 0;
static volatile uint32_t s_relayed = 0;
static volatile uint32_t s_applied = 0;
static volatile uint32_t s_rx_queue_full = 0;   // internal-only; not part of the public 4-counter API

// Whose change counts when two members are changed at the same moment, for
// each part of the snapshot and for the scene (see swarm_order.h). Worker task
// only. Numbered like the bits SWARM_CONTENT ... SWARM_SCENE.
enum { PART_CONTENT, PART_COLOR, PART_BRIGHTNESS, PART_POWER, PARTS, PART_SCENE = PARTS, ORDERS };
static swarm_order_t s_order[ORDERS];

// What was changed here and not announced yet (bits SWARM_...), and how many
// changes of each part are being made right now. Under s_ext_lock.
static uint8_t s_mine;
static uint8_t s_changing[ORDERS];
// The parts changed here since the last scene start on this lamp. Later than
// that start, so later than one made at the same moment on another member
// too: they stay when that one counts (follow_start()). Under s_ext_lock.
static uint8_t s_since_scene;

// How many changes of each part this lamp knows of (swarm_ver.h), from 0 when
// it joins or starts. Under s_ext_lock.
static uint32_t s_ver[PARTS];
// The scene start this lamp's scene (or no scene) comes from (swarm_ver.h),
// as known here. Worker.
static swarm_ver_start_t s_scene_start;
static char s_scene_named[SW_MAX_NAME_LEN + 1];   // the scene it started ("": none)
static int64_t s_scene_own_at_ms;                  // when this lamp sent its last start
// Parts set here by a scene (started here or on a member) that another
// member's scene has replaced within SW_SCENE_TAIL_MS: what that member's
// next state packet says about them is taken, also where its scene did not
// set them. The parts under s_ext_lock.
static struct {
    uint8_t parts;
    uint8_t origin[6];
    int64_t until_ms;
} s_yield;
// The look of the scene started here last, as sent: its parts and when. Worker.
static uint8_t s_own_look_parts;
static int64_t s_own_look_at_ms;
// A member was behind: it is told what this lamp knows, a moment later (not
// every member that noticed at once) and not more than once a second. Worker.
#define SW_TELL_MIN_MS     150
#define SW_TELL_SPREAD_MS  300
#define SW_TELL_PAUSE_MS   1000
static int64_t s_tell_at_ms;    // 0: nothing to tell
// A member that missed every copy of a change would stay behind until the
// next one. So a swarm checks: each lamp tells what it knows when it has
// neither sent nor heard a state packet for 10-15 s. One tell is heard by all
// and puts off theirs; a member that knows less takes from it, one that knows
// more answers. Members that agree change nothing.
#define SW_CHECK_MS        10000
#define SW_CHECK_SPREAD_MS 5000
static int64_t s_check_at_ms;   // 0: not set yet (worker only)
// Tune changes this lamp knows of (swarm_ver.h); tunes due out again for a
// member that is behind, 0: none (worker only).
static uint32_t s_tunes_ver;
static int64_t  s_tunes_again_at_ms;
static swarm_tunes_change_t s_tunes_last;   // the last tune change, sent or taken

static void check_later(int64_t now)
{
    s_check_at_ms = now + SW_CHECK_MS + (int64_t)(esp_random() % SW_CHECK_SPREAD_MS);
}
static int64_t s_told_at_ms;
// For tests: nothing is heard until then (POST /api/swarm/deaf).
static volatile int64_t s_deaf_until_ms;

// Scene starts of members that do not count: refused, or followed and then
// replaced by another member's or our own. What such a start still has on the
// way is void: its kind 3, and the first snapshot behind its kind 1, which
// holds its look. With three lamps that snapshot used to put the look back on
// a lamp that had gone on to the scene that counts. Both come right behind the
// start: within a second and three sequence numbers, so that a new start of
// the same scene on that member, or a change made there, is not taken for
// them. Worker only.
#define SW_SCENE_TAIL_MS  1000
#define SW_SCENE_TAIL_SEQ 3
typedef struct {
    uint8_t origin[6];
    char name[SW_MAX_NAME_LEN + 1];
    uint32_t seq;      // of the packet that announced it
    int64_t at_ms;
    bool look_due;     // announced by a kind 1, and nothing of it has come since
    uint8_t parts;     // what its look changed here (SWARM_...)
} scene_start_t;
static scene_start_t s_void[4];
static scene_start_t s_followed;    // the member's scene followed last

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
static bool    s_scene_timed;      // the scene last announced is a timed one (s_timed_...)
static int64_t s_run_start_ms;     // start time of the last timed start sent or followed
static bool    s_run_on;           // and whether it switches on
#endif

static swarm_dedupe_entry_t s_dedupe[SW_DEDUPE_SIZE];
static uint32_t s_dedupe_clock = 0;   // logical LRU clock, worker-task-only

static QueueHandle_t s_rx_queue = NULL;
static bool s_rx_cb_installed = false;
static TaskHandle_t s_worker_task_handle = NULL;   // NULL: no worker

// The worker and its queue (~9 KB) exist only while this lamp is an enabled
// member: swarm_activate() starts them, the worker ends itself and removes
// both once it sees that the lamp no longer is. s_run_lock is held for either
// and by everyone who puts something in the queue, which may be gone.
static StaticSemaphore_t s_run_lock_mem;
static SemaphoreHandle_t s_run_lock;

// Never waits: also called from the radio's callback. Dropped if the queue is
// full or gone, or the worker is just starting or ending.
static bool queue_put(const swarm_rx_item_t *item)
{
    if (!s_run_lock || xSemaphoreTake(s_run_lock, 0) != pdTRUE) return false;
    bool put = s_rx_queue && xQueueSend(s_rx_queue, item, 0) == pdTRUE;
    xSemaphoreGive(s_run_lock);
    return put;
}

// =============================================================================
// Hex helpers
// =============================================================================

static bool is_hex_char(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool is_hex_str(const char *s, size_t expect_len)
{
    if (!s || strlen(s) != expect_len) return false;
    for (size_t i = 0; i < expect_len; i++) {
        if (!is_hex_char(s[i])) return false;
    }
    return true;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

// Decodes exactly out_len*2 hex chars from `hex` into `out`. Caller must have
// already validated length via is_hex_str.
static void hex_decode(const char *hex, uint8_t *out, size_t out_len)
{
    for (size_t i = 0; i < out_len; i++) {
        out[i] = (uint8_t)((hex_val(hex[i * 2]) << 4) | hex_val(hex[i * 2 + 1]));
    }
}

// =============================================================================
// Crypto — HMAC-SHA256, truncated to 16 bytes, constant-time compare.
// =============================================================================

static void swarm_hmac(const uint8_t key[SW_KEY_LEN], const uint8_t *data, size_t len,
                        uint8_t out_tag[SW_HMAC_LEN])
{
    uint8_t full[32];
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, SW_KEY_LEN, data, len, full);
    memcpy(out_tag, full, SW_HMAC_LEN);
}

// mbedtls_ct_memcmp (mbedtls/constant_time.h) is present unconditionally in
// this IDF's mbedtls (v5.3.2) — verified against the checked-out component
// tree. Used here rather than plain memcmp specifically for the HMAC tag
// compare, per the plan's pin; id/origin/magic compares elsewhere in this
// file are NOT security-sensitive in the same way (a mismatch there just
// means "not our packet") and use plain memcmp.
static bool swarm_ct_eq(const uint8_t *a, const uint8_t *b, size_t len)
{
    return mbedtls_ct_memcmp(a, b, len) == 0;
}

// =============================================================================
// NVS / sequence persistence
// =============================================================================

static void swarm_load_seq(void)
{
    int32_t persisted = config_get_i32_or(CONFIG_KEY_SW_SEQ, 0);
    // Boot/activation restores persisted+64: every session persists sw_seq
    // every 64 increments, so at most 63 sends could have happened past the
    // last persisted value before a crash/power-loss — starting 64 above it
    // guarantees a *fresh boot* never reuses a sequence number a peer may
    // have already seen from us.
    //
    // swarm_activate() (and therefore this function) can also run more than
    // once per boot — e.g. enable-off -> enable-on, or a re-join — without
    // s_seq ever having reset to 0. Fix (review round 1, finding 3): never
    // let re-activation LOWER the live counter. persisted+64 is only a
    // lower bound recovered from NVS for the "just booted, s_seq still at
    // its 0 initializer" case; once this session has actually been sending,
    // s_seq is the source of truth and is already >= persisted+64 (NVS is
    // written FROM s_seq, never the other way after boot). Clobbering it
    // back down here would make every peer reject our next several dozen
    // broadcasts as replays until the counter climbed back past their
    // last-seen value.
    uint32_t candidate = (uint32_t)persisted + 64;
    if (candidate > s_seq) {
        s_seq = candidate;
        // Fix round 2, bug 2: persist the boosted floor immediately, not
        // just at swarm_next_seq()'s steady every-64-increments cadence.
        // Without this, two reboots that both land inside the same
        // un-persisted 64-window read the SAME stale `persisted` value from
        // NVS, compute the SAME candidate, and re-send sequence numbers a
        // peer already saw last boot — its de-dupe LRU correctly rejects
        // them as replays (reproduced live: 5 broadcasts dropped across a
        // double-reboot in Task 4's bench pass). Writing the new floor back
        // out here means every boot/(re-)activation strictly advances what
        // the NEXT boot will read, even if this session sends nothing at
        // all before crashing again. One extra NVS write per boot/
        // activation — negligible wear next to the steady-state cadence.
        config_store_set_i32(CONFIG_KEY_SW_SEQ, (int32_t)s_seq);
    }
}

static uint32_t swarm_next_seq(void)
{
    uint32_t seq = s_seq;
    s_seq++;
    if (s_seq % 64 == 0) {
        config_store_set_i32(CONFIG_KEY_SW_SEQ, (int32_t)s_seq);
    }
    return seq;
}

// =============================================================================
// Packet pack / parse
// =============================================================================

// Builds a full "PLSW" v1 packet (including HMAC) into `out` (must be able to
// hold SW_MAX_PACKET_LEN). Returns the total length.
static size_t swarm_pack(uint8_t *out, uint32_t seq, uint8_t hop,
                          bool on, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness,
                          uint8_t mode_bit, const char *name)
{
    size_t off = 0;
    memcpy(out + off, SW_MAGIC, SW_MAGIC_LEN); off += SW_MAGIC_LEN;
    out[off++] = SW_VERSION;
    memcpy(out + off, s_id_raw, SW_ID_LEN); off += SW_ID_LEN;
    memcpy(out + off, s_own_mac, SW_MAC_LEN); off += SW_MAC_LEN;
    out[off++] = (uint8_t)(seq & 0xFF);
    out[off++] = (uint8_t)((seq >> 8) & 0xFF);
    out[off++] = (uint8_t)((seq >> 16) & 0xFF);
    out[off++] = (uint8_t)((seq >> 24) & 0xFF);
    out[off++] = hop;
    out[off++] = on ? 1 : 0;
    out[off++] = r;
    out[off++] = g;
    out[off++] = b;
    out[off++] = brightness;
    out[off++] = mode_bit;

    uint8_t name_len = 0;
    if (name && name[0] && mode_bit == 1) {
        size_t n = strlen(name);
        if (n > SW_MAX_NAME_LEN) n = SW_MAX_NAME_LEN;
        name_len = (uint8_t)n;
    }
    out[off++] = name_len;
    if (name_len) {
        memcpy(out + off, name, name_len);
        off += name_len;
    }

    uint8_t tag[SW_HMAC_LEN];
    swarm_hmac(s_key_raw, out, off, tag);
    memcpy(out + off, tag, SW_HMAC_LEN);
    off += SW_HMAC_LEN;
    return off;
}

// Parses + range-checks (NOT authenticates) a received buffer. `hdr_len_out`
// receives the offset of the HMAC tag (31+L) so the caller can verify it.
static bool swarm_parse(const uint8_t *data, size_t len, swarm_snapshot_t *out, size_t *hdr_len_out)
{
    if (len < SW_HEADER_LEN + SW_HMAC_LEN || len > SW_MAX_PACKET_LEN) return false;
    if (memcmp(data, SW_MAGIC, SW_MAGIC_LEN) != 0) return false;
    if (data[4] != SW_VERSION) return false;

    // data[5..12] is the swarm id — checked by the caller (needs s_id_raw).
    memcpy(out->origin, data + 13, SW_MAC_LEN);
    out->seq = (uint32_t)data[19] | ((uint32_t)data[20] << 8) |
               ((uint32_t)data[21] << 16) | ((uint32_t)data[22] << 24);
    out->hop = data[23];
    if (out->hop > 1) return false;
    out->on = data[24] != 0;
    out->r = data[25];
    out->g = data[26];
    out->b = data[27];
    out->brightness = data[28];
    out->mode = data[29];
    if (out->mode > 2) return false;   // 0=api, 1=js, 2=no-change

    uint8_t name_len = data[30];
    if (name_len > SW_MAX_NAME_LEN) return false;
    size_t hdr_len = SW_HEADER_LEN + name_len;
    if (len != hdr_len + SW_HMAC_LEN) return false;   // exact length, no trailing garbage

    memcpy(out->name, data + SW_HEADER_LEN, name_len);
    out->name[name_len] = '\0';

    if (hdr_len_out) *hdr_len_out = hdr_len;
    return true;
}

// =============================================================================
// De-dupe / replay
// =============================================================================

// Returns true (accept) if `seq` is fresh for `mac`; false (drop, replay) if
// seq <= the last-seen value for a known origin. Unknown origins are always
// accepted and inserted (evicting the least-recently-used slot if full).
// Worker-task-only — no locking.
static bool swarm_dedupe_accept(const uint8_t mac[6], uint32_t seq)
{
    s_dedupe_clock++;
    int free_idx = -1;
    int lru_idx = 0;
    uint32_t lru_min = UINT32_MAX;

    for (int i = 0; i < SW_DEDUPE_SIZE; i++) {
        if (s_dedupe[i].valid && memcmp(s_dedupe[i].mac, mac, 6) == 0) {
            if (seq <= s_dedupe[i].seq) return false;
            s_dedupe[i].seq = seq;
            s_dedupe[i].last_used = s_dedupe_clock;
            return true;
        }
        if (!s_dedupe[i].valid && free_idx < 0) free_idx = i;
        if (s_dedupe[i].last_used < lru_min) { lru_min = s_dedupe[i].last_used; lru_idx = i; }
    }

    int idx = (free_idx >= 0) ? free_idx : lru_idx;
    memset(&s_dedupe[idx], 0, sizeof(s_dedupe[idx]));
    memcpy(s_dedupe[idx].mac, mac, 6);
    s_dedupe[idx].seq = seq;
    s_dedupe[idx].last_used = s_dedupe_clock;
    s_dedupe[idx].valid = true;
    return true;
}

// The entry of a member heard before, or NULL.
static swarm_dedupe_entry_t *swarm_dedupe_find(const uint8_t mac[6])
{
    for (int i = 0; i < SW_DEDUPE_SIZE; i++)
        if (s_dedupe[i].valid && memcmp(s_dedupe[i].mac, mac, 6) == 0) return &s_dedupe[i];
    return NULL;
}

// =============================================================================
// Apply — receives a validated snapshot, drives it through the same
// transport-agnostic helpers HTTP/BLE use. Apply order (pin): power ->
// brightness -> color -> mode/effect.
// =============================================================================

static unsigned parts_mine(void);

// Whether a part is left alone although the packet has a value for it: it is
// being changed here by now, and the packet says nothing new about it (`same`)
// or belongs to another scene than the one started here. order_heard() has
// looked already, but applying the parts before this one took a while.
static bool stays(unsigned same, unsigned part)
{
    unsigned mine = parts_mine();
    return (mine & part) && ((same & part) || (mine & SWARM_SCENE));
}

// The parts that stay if they are changed here while a member's packet is
// being applied, for swarm_keeps(). Worker only.
static unsigned s_giving_way;

// same: the parts (SWARM_...) that stay if they are changed here meanwhile, as
// order_heard() returned them.
static void swarm_apply_parts(const swarm_snapshot_t *pkt, unsigned same)
{
    s_applying = true;
    bool on = stays(same, SWARM_POWER) ? led_control_is_on() : pkt->on;

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    // A running timeline sends no snapshots, so one arriving now is a change
    // made by hand on a peer. Power differs: a power change, applied alone
    // through the path that keeps the run (and still ends a run whose scene
    // sets power). Otherwise a change of the look: applied as always below,
    // which ends the run.
    if (scene_run_active() && on != led_control_is_on()) {
        light_api_apply_power(on);
        s_applying = false;
        return;
    }
#endif

    if (!stays(same, SWARM_POWER)) light_api_apply_power(on);
    if (!stays(same, SWARM_BRIGHTNESS)) light_api_apply_brightness(pkt->brightness);
    // In js/frame mode this updates baseColor only (by design) — see
    // light_api_apply_color_solid's doc comment.
    if (!stays(same, SWARM_COLOR)) light_api_apply_color_solid(pkt->r, pkt->g, pkt->b);

    if (stays(same, SWARM_CONTENT)) {
        // an effect is being started here
    } else if (pkt->mode == 1) {
        // js — a lamp in frame mode receiving js DOES switch (swarm wins).
        //
        // Review round 1 fixes:
        //   finding 1 (critical) — only attempt to play when the packet
        //     says the lamp is ON. js_player_start() unconditionally
        //     re-enables the LEDs if they're off, so an unguarded play call
        //     here fought light_api_apply_power(false) above and left an
        //     "off" origin's peers stuck on. Mirrors light_api_apply_mode's
        //     own js branch, which only calls js_api_play_selected() when
        //     led_control_is_on().
        //   finding 2 (important) — skip the play call entirely when the
        //     receiver is already running this exact script, mirroring
        //     js_api_play_selected()'s js_api_is_running()+name-match fast path
        //     (js_api.c) — otherwise every accepted packet (e.g. a
        //     peer's brightness-only nudge) restarted the animation from
        //     frame 0 on every receiver.
        //   2.7.0 — the "only when ON" guard is gone: js_api_play() itself
        //     no longer starts anything on an off lamp (it just selects the
        //     effect, which power-on then starts), so an off peer now
        //     follows the selection too instead of keeping its old effect.
        bool ok_to_flip_mode = true;
        if (pkt->name[0]) {
            const char *cur = js_api_current_name();
            bool already_playing = js_api_is_running() && cur && strcmp(cur, pkt->name) == 0;
            if (!already_playing && !on) {
                char selected[64] = {0};
                config_get_str_or(CONFIG_KEY_CURRENT_JS, selected, sizeof(selected), "");
                already_playing = strcmp(selected, pkt->name) == 0;   // already selected
            }
            if (!already_playing) {
                esp_err_t rc = js_api_play(pkt->name, JS_DEFAULT_FPS);
                ok_to_flip_mode = (rc == ESP_OK);
            }
        }
        // else: off, or no effect name in the packet — nothing to play;
        // light_api_apply_mode("js") below still updates the persisted
        // mode string, and (being is_on-guarded itself) won't start
        // anything while off.
        if (ok_to_flip_mode) {
            // Idempotent: if we just played (or the fast path found it
            // already playing), js_api_play_selected()'s own fast path inside
            // this call just no-ops.
            light_api_apply_mode("js");
        }
        // else: script missing locally — "color fallback". Leave mode and
        // the currently-playing effect alone; on/color/brightness above
        // still applied.
    } else if (pkt->mode == 0) {
        light_api_apply_mode("api");
    }
    // else pkt->mode == 2 ("no-change" — origin's persisted mode is neither
    // api nor js, e.g. frame/stream): skip mode+effect entirely, per the
    // review-round-1 protocol pin (docs/superpowers/plans/
    // 2026-07-31-swarm-firmware.md, commit 4ba13de). on/brightness/color
    // above were already applied unconditionally.

    s_applying = false;
}

static void swarm_apply(const swarm_snapshot_t *pkt, unsigned same)
{
    s_giving_way = same;
    swarm_apply_parts(pkt, same);
    s_giving_way = 0;
}

// =============================================================================
// RX — minimal radio callback (queues only, runs in the ESP-NOW driver's
// callback context) + worker-task validation/apply/relay.
// =============================================================================

static void swarm_radio_recv_cb(const uint8_t *mac, const uint8_t *data, size_t len)
{
    if (!s_member || !s_enabled || len == 0 || len > SW_MAX_PACKET_LEN) return;
    swarm_rx_item_t item;
    item.at_ms = esp_timer_get_time() / 1000;
    if (item.at_ms < s_deaf_until_ms) return;
    memcpy(item.data, data, len);
    item.len = (uint8_t)len;
    if (mac) memcpy(item.mac, mac, 6);
    else memset(item.mac, 0, 6);
    // This runs in the esp_now driver's callback context, not an ISR, but it
    // must never block — drop-on-full per the plan's pin.
    if (!queue_put(&item)) s_rx_queue_full++;
}

// The value of one part of a snapshot, as text. False: it says nothing about
// that part (mode 2: no effect and no mode).
static bool order_value(const swarm_snapshot_t *pkt, int part, char out[SWARM_ORDER_CAP])
{
    switch (part) {
    case PART_CONTENT:
        snprintf(out, SWARM_ORDER_CAP, "%c%s", '0' + pkt->mode % 10, pkt->mode == 1 ? pkt->name : "");
        return pkt->mode != 2;
    case PART_COLOR:      snprintf(out, SWARM_ORDER_CAP, "%02x%02x%02x", pkt->r, pkt->g, pkt->b); return true;
    case PART_BRIGHTNESS: snprintf(out, SWARM_ORDER_CAP, "%u", (unsigned)pkt->brightness); return true;
    default:              snprintf(out, SWARM_ORDER_CAP, "%d", pkt->on); return true;
    }
}

static void announce_state(void);
static bool applying_here(void);

void swarm_change_begin(unsigned parts)
{
    if (applying_here()) return;
    taskENTER_CRITICAL(&s_ext_lock);
    for (int i = 0; i < ORDERS; i++) if (parts & (1u << i)) s_changing[i]++;
    taskEXIT_CRITICAL(&s_ext_lock);
}

void swarm_change_end(unsigned parts)
{
    if (applying_here()) return;
    taskENTER_CRITICAL(&s_ext_lock);
    for (int i = 0; i < ORDERS; i++) if ((parts & (1u << i)) && s_changing[i]) s_changing[i]--;
    taskEXIT_CRITICAL(&s_ext_lock);
}

// The parts a member's packet must not put back: changed here and not
// announced yet, or being changed right now.
static unsigned parts_mine(void)
{
    taskENTER_CRITICAL(&s_ext_lock);
    unsigned mine = s_mine;
    for (int i = 0; i < ORDERS; i++) if (s_changing[i]) mine |= 1u << i;
    taskEXIT_CRITICAL(&s_ext_lock);
    return mine;
}

// What a state packet (kind 4) says next to the state itself.
typedef struct {
    uint8_t  changed;      // the parts its sender changed (SWARM_...)
    bool     telling;      // none: it only tells what its sender knows
    uint32_t ver[PARTS];   // how many changes of each part the sender knows of
} swarm_known_t;

static void swarm_read_state(swarm_snapshot_t *out);

// A member is behind: it is told in a moment.
static void tell_soon(int64_t at_ms)
{
    if (!s_tell_at_ms) s_tell_at_ms = at_ms + SW_TELL_MIN_MS + (int64_t)(esp_random() % SW_TELL_SPREAD_MS);
}

// A member's state, part by part: which parts of the packet are taken. The
// others are set to what this lamp shows already, so that applying the packet
// leaves them alone.
//
// A part its sender changed (in a v1 snapshot, which doesn't say, every part):
// taken, unless it crossed a change of our own or another member's and that
// one counts (swarm_order.h). A change of ours that crossed is announced
// again, whichever counts: a member on older firmware took the one it heard
// last. What was changed here and is still to be announced stays too, if the
// sender didn't change it; with a scene just started here in any case: the
// scenes decide which look it is, not their parts (see scene_heard()).
//
// A part its sender did not change (known: from a state packet): taken only
// if the sender knows more about it than this lamp; if it knows less, it is
// told (swarm_ver.h).
//
// skip: parts left as they are here, whatever the packet says.
// look: the packet holds the look of a scene start just followed here. What
// was changed here and is still to be announced was changed after that start
// (follow_start() has dropped the rest), and stays.
// after: parts the sender changed after the scene start this lamp's value is
// from: taken, however soon after it they arrive.
//
// Returns the parts that stay if they are changed here from now on, for
// swarm_apply(): those that say nothing new, and those not being changed here
// yet (a change that comes now is later than the packet); *taken: the parts
// whose value the packet changes here.
static unsigned order_heard(swarm_snapshot_t *pkt, int64_t at_ms, const swarm_known_t *known, unsigned skip,
                            bool look, unsigned after, unsigned *taken)
{
    bool again = false, tell = false;
    unsigned same = 0;
    unsigned mine = parts_mine();
    swarm_snapshot_t own;
    swarm_read_state(&own);
    uint32_t ver[PARTS];
    unsigned yield = 0;
    taskENTER_CRITICAL(&s_ext_lock);
    memcpy(ver, s_ver, sizeof(ver));
    if (s_yield.parts && (at_ms >= s_yield.until_ms || memcmp(pkt->origin, s_yield.origin, SW_MAC_LEN) == 0)) {
        if (at_ms < s_yield.until_ms) yield = s_yield.parts;
        s_yield.parts = 0;
    }
    taskEXIT_CRITICAL(&s_ext_lock);
    int rank = memcmp(pkt->origin, s_own_mac, SW_MAC_LEN);

    char value[SWARM_ORDER_CAP], ours[SWARM_ORDER_CAP];
    *taken = 0;
    for (int part = 0; part < PARTS; part++) {
        if (!order_value(pkt, part, value)) continue;
        unsigned bit = 1u << part;
        bool is_mine = mine & bit;
        bool differs = !order_value(&own, part, ours) || strcmp(ours, value) != 0;
        bool keep;
        if (skip & bit) {
            keep = true;
            same |= bit;
        } else if (look && is_mine) {
            keep = true;       // our own announcement follows, as one change more
            same |= bit;
            if (known && known->ver[part] >= ver[part]) ver[part] = known->ver[part] + 1;
        } else if (((yield | after) & bit) && !is_mine) {
            keep = false;      // set here by a scene that the sender's has replaced, or before its change
            swarm_order_note(&s_order[part], value);
            if (known && known->ver[part] > ver[part]) ver[part] = known->ver[part];
        } else if (!known || (known->changed & bit)) {
            if (strcmp(s_order[part].value, value) == 0) same |= bit;
            swarm_order_result_t res = SWARM_ORDER_KEEP;
            if (!is_mine || !(mine & SWARM_SCENE))
                res = swarm_order_heard(&s_order[part], s_own_mac, pkt->origin, pkt->hop > 0, is_mine, value, at_ms);
            if (res == SWARM_ORDER_FOLLOW_CROSSED || res == SWARM_ORDER_KEEP_OURS) again = true;
            keep = res == SWARM_ORDER_KEEP || res == SWARM_ORDER_KEEP_OURS;
            if (!known) {
                if (!keep && differs) ver[part]++;   // a member that doesn't count: every change it brings is one
            } else if (keep || !differs) {
                if (known->ver[part] > ver[part]) ver[part] = known->ver[part];
            } else if (swarm_ver_followed(&ver[part], known->ver[part])) {
                tell = true;   // it was behind when it made the change: it learns the count
            }
        } else if (is_mine) {
            keep = true;       // changed here: our own announcement follows
            same |= bit;
        } else {
            swarm_ver_result_t res = swarm_ver_heard(&ver[part], known->ver[part], differs, known->telling, rank);
            keep = res != SWARM_VER_ADOPT;
            if (res == SWARM_VER_KEEP_TELL) tell = true;
            if (keep) same |= bit;
            else swarm_order_note(&s_order[part], value);
        }
        if (!keep) {
            if (differs) *taken |= bit;
            continue;
        }
        if (part == PART_CONTENT) pkt->mode = 2;
        else if (part == PART_COLOR) js_player_get_base_color(&pkt->r, &pkt->g, &pkt->b);
        else if (part == PART_BRIGHTNESS) pkt->brightness = led_control_get_brightness();
        else pkt->on = led_control_is_on();
    }

    // Counts only go up: one raised here meanwhile (a change made on another
    // task) stays.
    taskENTER_CRITICAL(&s_ext_lock);
    for (int part = 0; part < PARTS; part++)
        if (ver[part] > s_ver[part]) s_ver[part] = ver[part];
    s_since_scene &= (uint8_t)~*taken;
    taskEXIT_CRITICAL(&s_ext_lock);

    if (again) announce_state();
    if (tell) tell_soon(at_ms);
    else if (known && known->telling && !tell)
        s_tell_at_ms = 0;   // a member has told, and knows what this lamp does
    return same | (~mine & ((1u << PARTS) - 1));
}

static void swarm_relay(const swarm_rx_item_t *item, size_t hdr_len)
{
    // 10-49 ms jitter before rebroadcasting, to spread simultaneous
    // relays from multiple lamps that all heard the same origin packet.
    vTaskDelay(pdMS_TO_TICKS(10 + (esp_random() % 40)));

    uint8_t buf[SW_MAX_PACKET_LEN];
    size_t total_len = hdr_len + SW_HMAC_LEN;
    memcpy(buf, item->data, total_len);
    buf[SW_OFF_HOP] = 1;
    // The HMAC-covered region includes the hop byte — must recompute after
    // flipping it (see the packet-format comment at the top of this file).
    uint8_t tag[SW_HMAC_LEN];
    swarm_hmac(s_key_raw, buf, hdr_len, tag);
    memcpy(buf + hdr_len, tag, SW_HMAC_LEN);

    swarm_radio_send(buf, total_len);
    s_relayed++;
}

// A packet of this lamp's own, or the two of a state announcement (blen 0:
// one): twice now (blocks for the gaps), and noted for the late copies. See
// SW_COPY_GAP_MS.
static void swarm_send_own2(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen)
{
    for (int copy = 0; copy < 2; copy++) {
        if (copy) vTaskDelay(pdMS_TO_TICKS(SW_COPY_GAP_MS));
        swarm_radio_send(a, alen);
        if (blen) {
            vTaskDelay(pdMS_TO_TICKS(SW_COPY_GAP_MS));
            swarm_radio_send(b, blen);
        }
    }
    memcpy(s_late_pkt[0], a, alen);
    s_late_len[0] = alen;
    if (blen) memcpy(s_late_pkt[1], b, blen);
    s_late_len[1] = blen;
    s_late_next_seq = s_seq;
    s_late_left = SW_LATE_COPIES;
    s_late_gap_ms = SW_LATE_GAP_MS;
    s_late_at_ms = esp_timer_get_time() / 1000 + s_late_gap_ms;
}

static void swarm_send_own(const uint8_t *buf, size_t len)
{
    swarm_send_own2(buf, len, NULL, 0);
}

// Called by the worker between received packets: sends a late copy when one
// is due; returns ms until the next (-1: none).
static int32_t swarm_send_late_copy(void)
{
    if (s_late_left <= 0) return -1;
    if (s_seq != s_late_next_seq || !s_member || !s_enabled) {   // superseded
        s_late_left = 0;
        return -1;
    }
    int64_t now = esp_timer_get_time() / 1000;
    if (now < s_late_at_ms) return (int32_t)(s_late_at_ms - now);
    swarm_radio_send(s_late_pkt[0], s_late_len[0]);
    if (s_late_len[1]) {
        vTaskDelay(pdMS_TO_TICKS(SW_COPY_GAP_MS));
        swarm_radio_send(s_late_pkt[1], s_late_len[1]);
    }
    s_late_gap_ms *= 2;
    s_late_at_ms = now + s_late_gap_ms;
    return --s_late_left > 0 ? s_late_gap_ms : -1;
}

// ---- v2 extension packets --------------------------------------------------

// Writes the shared 24-byte header (magic .. hop) with version 2.
static size_t swarm_pack_ext_header(uint8_t *out, uint32_t seq)
{
    size_t off = 0;
    memcpy(out + off, SW_MAGIC, SW_MAGIC_LEN); off += SW_MAGIC_LEN;
    out[off++] = SW_VERSION_EXT;
    memcpy(out + off, s_id_raw, SW_ID_LEN); off += SW_ID_LEN;
    memcpy(out + off, s_own_mac, SW_MAC_LEN); off += SW_MAC_LEN;
    out[off++] = (uint8_t)(seq & 0xFF);
    out[off++] = (uint8_t)((seq >> 8) & 0xFF);
    out[off++] = (uint8_t)((seq >> 16) & 0xFF);
    out[off++] = (uint8_t)((seq >> 24) & 0xFF);
    out[off++] = 0;   // hop
    return off;
}

// Appends the HMAC; returns the packet's length.
static size_t swarm_seal_ext(uint8_t *buf, size_t off)
{
    uint8_t tag[SW_HMAC_LEN];
    swarm_hmac(s_key_raw, buf, off, tag);
    memcpy(buf + off, tag, SW_HMAC_LEN);
    return off + SW_HMAC_LEN;
}

static void swarm_send_ext(uint8_t *buf, size_t off)
{
    swarm_send_own(buf, swarm_seal_ext(buf, off));
}

// Whether a packet (its sequence number, its arrival) comes right behind `st`.
static bool start_is(const scene_start_t *st, const uint8_t origin[6], uint32_t seq, int64_t now)
{
    return st->name[0] && now - st->at_ms < SW_SCENE_TAIL_MS && seq - st->seq <= SW_SCENE_TAIL_SEQ
           && memcmp(st->origin, origin, SW_MAC_LEN) == 0;
}

static scene_start_t *void_start(const uint8_t origin[6], uint32_t seq, int64_t now)
{
    for (size_t i = 0; i < sizeof(s_void) / sizeof(s_void[0]); i++)
        if (start_is(&s_void[i], origin, seq, now)) return &s_void[i];
    return NULL;
}

// One entry for each member; the oldest makes way.
static void void_add(const scene_start_t *st)
{
    scene_start_t *to = NULL;
    for (size_t i = 0; i < sizeof(s_void) / sizeof(s_void[0]) && !to; i++)
        if (memcmp(s_void[i].origin, st->origin, SW_MAC_LEN) == 0) to = &s_void[i];
    if (!to) {
        to = &s_void[0];
        for (size_t i = 1; i < sizeof(s_void) / sizeof(s_void[0]); i++)
            if (s_void[i].at_ms < to->at_ms) to = &s_void[i];
    }
    *to = *st;
}

// Another scene takes over from the one followed last.
static void followed_is_void(int64_t now)
{
    if (s_followed.name[0] && now - s_followed.at_ms < SW_SCENE_TAIL_MS) void_add(&s_followed);
    s_followed.name[0] = 0;
}

// Whether a snapshot only holds the look of a scene start that does not count.
static bool void_look(const uint8_t origin[6], uint32_t seq, int64_t at_ms)
{
    if (start_is(&s_followed, origin, seq, at_ms)) s_followed.look_due = false;
    scene_start_t *st = void_start(origin, seq, at_ms);
    if (!st || !st->look_due) return false;
    st->look_due = false;   // the next one is a change made later
    return true;
}

// `name` "" announces "no scene" (the origin's scene ended).
static void swarm_broadcast_scene(const char *name)
{
    if (!s_member || !s_enabled) return;
    size_t n = strlen(name);
    if (n > SW_MAX_NAME_LEN) return;
    int64_t now = esp_timer_get_time() / 1000;
    if (name[0]) followed_is_void(now);
    swarm_order_sent(&s_order[PART_SCENE], s_own_mac, true, name, now);
    swarm_ver_start_own(&s_scene_start, s_own_mac);
    snprintf(s_scene_named, sizeof(s_scene_named), "%s", name);
    s_scene_own_at_ms = now;
    uint8_t buf[SW_MAX_PACKET_LEN];
    size_t off = swarm_pack_ext_header(buf, swarm_next_seq());
    buf[off++] = SW_KIND_SCENE;
    buf[off++] = (uint8_t)n;
    memcpy(buf + off, name, n); off += n;
    swarm_send_ext(buf, off);
}

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
static size_t swarm_pack_state(uint8_t *out, uint32_t seq, const swarm_snapshot_t *st, uint8_t changed,
                               const uint32_t ver[PARTS], const swarm_ver_start_t *start, const char *scene);

// Kind 3, and kind 4 30 ms behind it: the start this is and its run, which
// settles the start on members that send kind 4. Kind 4 alone, no snapshot:
// on a member on older firmware that would end the run. Sent as one pair, so
// that the late copies hold both: a lost kind 3 is not healed by any later
// packet on such a member, the copies are what gets it there.
static void swarm_broadcast_timed(const char *name, int64_t start_ms, bool on)
{
    if (!s_member || !s_enabled) return;
    size_t n = strlen(name);
    if (n == 0 || n > SW_MAX_NAME_LEN) return;
    uint8_t buf[SW_MAX_PACKET_LEN];
    size_t off = swarm_pack_ext_header(buf, swarm_next_seq());
    buf[off++] = SW_KIND_TIMED;
    buf[off++] = (uint8_t)n;
    memcpy(buf + off, name, n); off += n;
    s_run_start_ms = start_ms;
    s_run_on = on;
    uint64_t t = start_ms > 0 ? (uint64_t)start_ms : 0;
    for (int i = 0; i < 8; i++) buf[off++] = (uint8_t)(t >> (8 * i));
    buf[off++] = on ? SW_RUN_ON : 0;
    size_t len = swarm_seal_ext(buf, off);

    uint32_t ver[PARTS];
    taskENTER_CRITICAL(&s_ext_lock);
    memcpy(ver, s_ver, sizeof(ver));
    taskEXIT_CRITICAL(&s_ext_lock);
    swarm_snapshot_t sent;
    swarm_read_state(&sent);
    uint8_t state[SW_MAX_PACKET_LEN];
    size_t state_len = swarm_pack_state(state, swarm_next_seq(), &sent, SWARM_SCENE, ver, &s_scene_start,
                                        s_scene_named);
    swarm_send_own2(buf, len, state, state_len);
}
#endif

// Sends the effect's CURRENT tune values (not just what changed), split over
// as many packets as needed, each with the tune count. again: no change, they
// go to a member that is behind.
static void swarm_broadcast_params(const char *effect, bool again)
{
    if (!s_member || !s_enabled || !effect[0]) return;
    size_t en = strlen(effect);
    if (en > SW_MAX_NAME_LEN) return;
    char *pj = malloc(2048);
    if (!pj) return;
    int got = js_api_params_json(effect, pj, 2048);
    cJSON *root = got > 0 ? cJSON_Parse(pj) : NULL;
    free(pj);
    cJSON *items = root ? cJSON_GetObjectItem(root, "items") : NULL;
    if (!cJSON_IsArray(items) || cJSON_GetArraySize(items) == 0) { cJSON_Delete(root); return; }

    if (!again) {
        s_tunes_ver++;
        swarm_ver_tunes_sent(&s_tunes_last, s_own_mac, effect, esp_timer_get_time() / 1000);
    }
    uint8_t buf[SW_MAX_PACKET_LEN];
    const cJSON *it = items->child;
    while (it) {
        size_t off = swarm_pack_ext_header(buf, swarm_next_seq());
        buf[off++] = SW_KIND_PARAMS;
        buf[off++] = (uint8_t)en;
        memcpy(buf + off, effect, en); off += en;
        size_t count_at = off++;
        uint8_t count = 0;
        for (; it; it = it->next) {
            const cJSON *n = cJSON_GetObjectItem(it, "name");
            const cJSON *v = cJSON_GetObjectItem(it, "value");
            if (!cJSON_IsString(n) || !cJSON_IsNumber(v)) continue;
            size_t k = strlen(n->valuestring);
            if (k == 0 || k > SW_MAX_PARAM_NAME) continue;
            if (off + 1 + k + 4 + 5 + SW_HMAC_LEN > SW_MAX_PACKET_LEN) break;   // next packet
            buf[off++] = (uint8_t)k;
            memcpy(buf + off, n->valuestring, k); off += k;
            float f = (float)v->valuedouble;
            memcpy(buf + off, &f, 4); off += 4;   // ESP32 is little-endian
            count++;
        }
        if (count == 0) break;
        buf[count_at] = count;
        for (int i = 0; i < 4; i++) buf[off++] = (uint8_t)(s_tunes_ver >> (8 * i));
        buf[off++] = again ? SW_TUNES_AGAIN : 0;
        swarm_send_ext(buf, off);
    }
    cJSON_Delete(root);
}

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
// A scene was started in the swarm since a run ended here: the run-end
// snapshot and its repeats are obsolete. Sent now, they would reach members
// already waiting for the new start and end their wait.
static void swarm_drop_run_end(void)
{
    taskENTER_CRITICAL(&s_ext_lock);
    s_snapshot_repeats = 0;
    if (s_tx_run_end_only) { s_tx_pending = false; s_tx_run_end_only = false; }
    taskEXIT_CRITICAL(&s_ext_lock);
}
#endif

// A member's scene start (or end: name "") is followed here; `gone`: its
// entry among the void ones, if it has one. crossed: it was made at the same
// moment as one here, so what was changed here since ours is later than both:
// it stays, and is announced (again: a member that has taken it may have gone
// back to the look of the scene).
static void follow_start(const scene_start_t *start, scene_start_t *gone, int64_t at_ms, bool crossed)
{
    const uint8_t *origin = start->origin;
    if (memcmp(s_followed.origin, origin, SW_MAC_LEN) == 0) s_followed.name[0] = 0;
    if (gone) gone->name[0] = 0;
    // What a scene replaced by this one has just set here.
    unsigned replaced = 0;
    if (s_followed.name[0] && at_ms - s_followed.at_ms < SW_SCENE_TAIL_MS) replaced |= s_followed.parts;
    if (s_own_look_parts && at_ms - s_own_look_at_ms < SW_SCENE_TAIL_MS) replaced |= s_own_look_parts;
    s_own_look_parts = 0;
    followed_is_void(at_ms);
    s_followed = *start;
    // Ours, if it is still to be announced, is void, and so are its parts.
    // So is the snapshot that was to follow our own scene: sent now, it
    // would hold the look of the scene followed here, and put that back
    // on a member that has gone on to a newer one by then.
    unsigned stay = 0;
    taskENTER_CRITICAL(&s_ext_lock);
    s_scene_pending = false;
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    s_timed_pending = false;
#endif
    if (start->name[0]) {
        if (!crossed) s_since_scene = 0;
        stay = s_since_scene;
        if (s_mine & SWARM_SCENE) {
            // Not sent, so not a change the swarm knows of.
            s_tx_pending = false;
            for (int part = 0; part < PARTS; part++)
                if ((s_mine & ~stay & (1u << part)) && s_ver[part]) s_ver[part]--;
            replaced |= s_mine;
        }
        for (int part = 0; part < PARTS; part++)
            if (stay & ~s_mine & (1u << part)) s_ver[part]++;   // announced once more, as a change
        s_mine = (uint8_t)stay;
        s_yield.parts = replaced & ~stay & ((1u << PARTS) - 1);
        memcpy(s_yield.origin, origin, SW_MAC_LEN);
        s_yield.until_ms = at_ms + SW_SCENE_TAIL_MS;
    }
    taskEXIT_CRITICAL(&s_ext_lock);
    if (stay) announce_state();
}

// Whether a member's scene start (kind 1 or 3, at_ms: its arrival) is to be
// followed. Two scenes started at the same moment on two members used to end
// with the same look, but one lamp not knowing its scene, or with each lamp
// in the other's.
static bool scene_heard(const uint8_t origin[6], uint32_t seq, bool relayed, uint8_t kind, const char *name,
                        int64_t at_ms)
{
    swarm_order_t *o = &s_order[PART_SCENE];
    scene_start_t *gone = void_start(origin, seq, at_ms);
    // Its kind 3 is the packet right behind its kind 1.
    if (kind != SW_KIND_SCENE && gone && gone->look_due && seq == gone->seq + 1 && strcmp(gone->name, name) == 0) {
        gone->look_due = false;   // a timed one: no snapshot follows
        return false;
    }
    scene_start_t start = { .seq = seq, .at_ms = at_ms, .look_due = kind == SW_KIND_SCENE };
    memcpy(start.origin, origin, SW_MAC_LEN);
    snprintf(start.name, sizeof(start.name), "%s", name);

    // A scene is being started here right now: it is announced in a moment,
    // and the member then finds out which of the two counts.
    taskENTER_CRITICAL(&s_ext_lock);
    bool follow = s_changing[PART_SCENE] == 0 && (name[0] || !s_scene_pending);   // "" = its scene ended
    bool crossed = s_scene_pending;
    taskEXIT_CRITICAL(&s_ext_lock);
    if (follow) {
        // Announced again by a member whose start counted, and shown already.
        char current[SW_MAX_NAME_LEN + 1];
        if (kind == SW_KIND_SCENE && name[0] && o->changed && at_ms - o->at_ms < 1000 && strcmp(o->value, name) == 0
            && scene_api_current(current, sizeof(current)) && strcmp(current, name) == 0) return false;
        swarm_order_result_t res = swarm_order_heard(o, s_own_mac, origin, relayed, false, name, at_ms);
        follow = res == SWARM_ORDER_FOLLOW || res == SWARM_ORDER_FOLLOW_CROSSED;
        if (res == SWARM_ORDER_FOLLOW_CROSSED) crossed = true;
        if (res == SWARM_ORDER_KEEP_OURS) {   // a member that followed the other one comes back
            taskENTER_CRITICAL(&s_ext_lock);
            if (!s_scene_pending) {
                snprintf(s_scene_name, sizeof(s_scene_name), "%.*s", SW_MAX_NAME_LEN, o->value);
                s_scene_pending = true;
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
                if (s_scene_timed && strcmp(s_timed_name, o->value) == 0) s_timed_pending = true;
#endif
            }
            taskEXIT_CRITICAL(&s_ext_lock);
        }
    }
    if (follow) {
        // Not over a timed scene: a change would end its run on every member.
        follow_start(&start, gone, at_ms, crossed && kind == SW_KIND_SCENE);
        // Taken on arrival: a member on older firmware, or one not heard to
        // send kind 4 yet. Counted as the start after the one known here,
        // as on the members that are in step; but as one made at the same
        // moment if it replaces a start of ours just sent, which was counted
        // already. Its kind 3 behind its kind 1 is the same start.
        if (memcmp(s_scene_start.by, origin, SW_MAC_LEN) != 0 || strcmp(s_scene_named, name) != 0) {
            if (memcmp(s_scene_start.by, s_own_mac, SW_MAC_LEN) != 0 || at_ms - s_scene_own_at_ms >= SW_SCENE_TAIL_MS)
                s_scene_start.count++;
            memcpy(s_scene_start.by, origin, SW_MAC_LEN);
            snprintf(s_scene_named, sizeof(s_scene_named), "%s", name);
        }
    } else if (name[0]) {
        void_add(&start);
    }
    return follow;
}

static void swarm_apply_scene(const char *name)
{
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    swarm_drop_run_end();   // a peer's scene (or its end) follows any run end here
#endif
    if (!name[0]) {   // the origin's scene ended: end ours too
        s_applying = true;
        scene_api_end();
        s_applying = false;
        return;
    }
    if (!scene_api_exists(name)) return;   // the v1 snapshot still mirrors the state
    s_applying = true;
    const char *why = "";
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    // A timed scene of ours is left alone: kind 3 starts it.
    s_giving_way = (1u << PARTS) - 1;   // what is to be announced here was changed after that scene
    int st = scene_api_activate_swarm(name, false, 0, false, &why);
#else
    s_giving_way = (1u << PARTS) - 1;
    int st = scene_api_activate(name, &why);
#endif
    s_giving_way = 0;
    s_applying = false;
    if (st) ESP_LOGW(TAG, "swarm scene '%s' failed: %s", name, why);
}

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
// Kind 3: our own timed scene of that name, at the origin's start time (0, or
// no clock here: on arrival) and with its power request. A plain scene of
// that name was activated by the kind-1 packet already.
static void swarm_apply_timed(const char *name, const uint8_t *body)
{
    swarm_drop_run_end();   // also on a member without the scene
    uint64_t t = 0;
    for (int i = 7; i >= 0; i--) t = (t << 8) | body[i];
    int64_t start_ms = t <= (uint64_t)INT64_MAX ? (int64_t)t : 0;
    bool on = (body[8] & 1) != 0;
    if (!scene_api_exists(name)) return;   // no scene of that name: left as it is
    char running[SW_MAX_NAME_LEN + 1];
    if (start_ms && start_ms == s_run_start_ms && scene_run_name(running, sizeof(running))
        && strcmp(running, name) == 0) return;   // announced again: this very run
    s_run_start_ms = start_ms;
    s_run_on = on;
    s_applying = true;
    const char *why = "";
    int st = scene_api_activate_swarm(name, true, start_ms, on, &why);
    s_applying = false;
    if (st) ESP_LOGW(TAG, "swarm timed scene '%s' failed: %s", name, why);
}
#endif

// Where the entries of a kind 2 body end: the tune count follows.
static size_t params_end(const uint8_t *p, size_t len)
{
    if (len < 1) return len;
    size_t off = 1;
    for (uint8_t i = 0; i < p[0]; i++) {
        if (off >= len) return len;
        uint8_t k = p[off++];
        if (k == 0 || k > SW_MAX_PARAM_NAME || off + k + 4 > len) return len;
        off += k + 4;
    }
    return off;
}

// Body after the effect name: count, then [len][name][f32] entries.
static void swarm_apply_params(const char *effect, const uint8_t *p, size_t len)
{
    if (len < 1) return;
    uint8_t count = p[0];
    size_t off = 1;
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return;
    for (uint8_t i = 0; i < count; i++) {
        if (off >= len) break;
        uint8_t k = p[off++];
        if (k == 0 || k > SW_MAX_PARAM_NAME || off + k + 4 > len) break;
        char pname[SW_MAX_PARAM_NAME + 1];
        memcpy(pname, p + off, k); pname[k] = 0; off += k;
        float f;
        memcpy(&f, p + off, 4); off += 4;
        cJSON_AddNumberToObject(obj, pname, f);
    }
    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!json) return;
    s_applying = true;
    // Not found here: ignored. Not saved (storage full): followed all the same.
    if (js_api_not_saved(js_api_apply_params(effect, json, strlen(json)))) js_api_params_live(effect, json);
    s_applying = false;
    free(json);
}

// The tune count after a member's kind 2 (none from lamps up to 2.9.0).
static void tunes_heard(const uint8_t origin[6], const uint8_t *p, size_t len, int64_t at_ms)
{
    if (len != 5) return;
    uint32_t theirs = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    swarm_dedupe_entry_t *e = swarm_dedupe_find(origin);
    if (e && e->tunes_seen && e->tunes_ver == theirs) return;   // the same change, its next packet
    if (e) { e->tunes_seen = true; e->tunes_ver = theirs; }
    if (swarm_ver_tunes_heard(&s_tunes_ver, theirs, !(p[4] & SW_TUNES_AGAIN))) tell_soon(at_ms);
    if (theirs >= s_tunes_ver) s_tunes_again_at_ms = 0;   // a member has sent them: no need here
}

// The scene start a member's kind 4 names, against the one known here (a
// scene being started here counts as one more). Above 0: the member's is the
// later one, and its scene is followed now (`run`: its run, the 9 bytes as in
// kind 3, or NULL); 0: the same; below 0: ours is the later one, and the
// member is to be told.
static int scene_start_heard(const uint8_t origin[6], uint32_t seq, const swarm_ver_start_t *start,
                             const char *scene, const uint8_t *run, int64_t at_ms)
{
    // Not while a start here is under way: it is decided on a known start.
    scene_api_lock();
    swarm_ver_start_t mine = s_scene_start;
    taskENTER_CRITICAL(&s_ext_lock);
    bool own_due = s_scene_pending || s_changing[PART_SCENE];
    taskEXIT_CRITICAL(&s_ext_lock);
    if (own_due) swarm_ver_start_own(&mine, s_own_mac);
    int cmp = swarm_ver_start_cmp(start, &mine);
    if (cmp > 0) {
        s_scene_start = *start;
        snprintf(s_scene_named, sizeof(s_scene_named), "%s", scene);
        char current[SW_MAX_NAME_LEN + 1];
        if (!scene_api_current(current, sizeof(current))) current[0] = 0;
        scene_start_t st = { .seq = seq, .at_ms = at_ms };
        memcpy(st.origin, origin, SW_MAC_LEN);
        snprintf(st.name, sizeof(st.name), "%s", scene);
        // With as many starts before it as ours, it was made without knowing
        // of ours: at the same moment. Not over a timed scene: a change would
        // end its run on every member.
        bool crossed = start->count == mine.count && !run
                    && (own_due || at_ms - s_scene_own_at_ms < SW_SCENE_TAIL_MS);
        follow_start(&st, void_start(origin, seq, at_ms), at_ms, crossed);
        swarm_order_take(&s_order[PART_SCENE], origin, scene, at_ms);
        // Its copy here sets the look; the packet's parts follow the usual
        // rules (a member that missed "on" must not switch this lamp off).
        // A timed copy here starts from the member's start time instead.
        if (strcmp(current, scene) != 0) swarm_apply_scene(scene);
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
        if (run) swarm_apply_timed(scene, run);
#else
        (void)run;
#endif
    }
    scene_api_unlock();
    return cmp;
}

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
// Held scene starts nothing has come behind for in SW_HELD_MS: their kind 4
// is lost (a member cancels its late copies as soon as it hears another).
// Taken as they arrived, such a start could undo one that counts, so this
// lamp tells what it knows instead: a member that knows a later start answers
// in the same way (scene_start_heard()), and the start is settled by that.
// Not while packets wait in the queue: what came behind may be there. Returns
// the ms until the next is due, or -1.
static int32_t take_held_scenes(void)
{
    if (uxQueueMessagesWaiting(s_rx_queue) > 0) return 1;
    int64_t now = esp_timer_get_time() / 1000;
    int32_t next = -1;
    for (int i = 0; i < SW_DEDUPE_SIZE; i++) {
        swarm_dedupe_entry_t *e = &s_dedupe[i];
        if (!e->valid || !e->k1_held) continue;
        int64_t due = e->k1_due_ms - now;
        if (due <= 0) {
            e->k1_held = false;
            tell_soon(now);
        } else if (next < 0 || due < next) {
            next = (int32_t)due;
        }
    }
    return next;
}
#endif

// The tune count in a member's kind 4, against ours: one that is behind is
// sent the tunes, one that knows more is asked for them. Only for the effect
// both play (the tunes of another are no use to it), and never in a run: a
// kind 2 ends a member's run.
static void tunes_compared(uint8_t mode, const char *effect, uint32_t theirs, int64_t at_ms)
{
    if (theirs == s_tunes_ver || mode != 1) return;
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    if (scene_run_active() || s_timed_pending) return;
#endif
    swarm_snapshot_t own;
    swarm_read_state(&own);
    if (own.mode != 1 || strcmp(own.name, effect) != 0) return;
    if (theirs > s_tunes_ver) tell_soon(at_ms);
    else if (!s_tunes_again_at_ms)
        s_tunes_again_at_ms = at_ms + SW_TELL_MIN_MS + (int64_t)(esp_random() % SW_TELL_SPREAD_MS);
}

// Kind 4: a member's state, with what it changed and what it knows. False:
// malformed or not for now, nothing done.
static bool swarm_handle_state(const uint8_t origin[6], uint32_t seq, uint8_t hop, const char *name,
                               const uint8_t *body, int64_t at_ms)
{
    swarm_snapshot_t pkt = { .seq = seq, .hop = hop, .on = body[0] != 0, .r = body[1], .g = body[2], .b = body[3],
                             .brightness = body[4], .mode = body[5] };
    if (pkt.mode > 2) return false;
    memcpy(pkt.origin, origin, SW_MAC_LEN);
    snprintf(pkt.name, sizeof(pkt.name), "%s", name);
    check_later(at_ms);   // a member's state packet: the swarm checks with it
    swarm_known_t known = { .telling = (body[6] & SW_STATE_TELLING) != 0 };
    if (!known.telling) known.changed = body[6] & ((1u << ORDERS) - 1);
    for (int part = 0; part < PARTS; part++) {
        const uint8_t *v = body + 7 + 4 * part;
        known.ver[part] = (uint32_t)v[0] | ((uint32_t)v[1] << 8) | ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
    }
    const uint8_t *sc = body + 7 + 4 * PARTS;
    swarm_ver_start_t start = { .count = (uint32_t)sc[0] | ((uint32_t)sc[1] << 8) | ((uint32_t)sc[2] << 16)
                                         | ((uint32_t)sc[3] << 24) };
    memcpy(start.by, sc + 4, SW_MAC_LEN);
    char scene[SW_MAX_NAME_LEN + 1];
    memcpy(scene, sc + 11, sc[10]);
    scene[sc[10]] = 0;
    const uint8_t *run = sc + 11 + sc[10];
    bool in_run = (run[8] & SW_RUN_ACTIVE) != 0;
    const uint8_t *tv = run + SW_STATE_RUN_LEN;
    uint32_t tunes = (uint32_t)tv[0] | ((uint32_t)tv[1] << 8) | ((uint32_t)tv[2] << 16) | ((uint32_t)tv[3] << 24);
    int later = scene_start_heard(origin, seq, &start, scene, in_run ? run : NULL, at_ms);
    // The kind 4 of a timed start: the run sets the look, and there is
    // nothing else in it to take.
    if (in_run && (known.changed & SWARM_SCENE)) {
        if (later < 0) tell_soon(at_ms);
        return true;
    }
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    // A run's look is its own, and a state that only tells is no change made
    // by hand: it must not end the run as a snapshot does.
    if (known.telling && scene_run_active()) return later > 0;
#endif
    unsigned skip = 0;
    if (later < 0 && strcmp(scene, s_scene_named) != 0) {
        // Its scene is from an older start than ours, and so is its look: what
        // it changed since is all that is taken.
        if (known.changed & SWARM_SCENE) { tell_soon(at_ms); return true; }
        skip = ~known.changed & ((1u << PARTS) - 1);
    }
    if ((known.changed & SWARM_SCENE) && start_is(&s_followed, origin, seq, at_ms)) s_followed.parts |= known.changed;
    // A change its sender made while in the scene this lamp is in too: later
    // than the look of that scene, although it may arrive within the time in
    // which it would count as crossing it. Not if there was a change since.
    unsigned after = 0;
    if (later == 0 && !(known.changed & SWARM_SCENE) && scene[0]) {
        taskENTER_CRITICAL(&s_ext_lock);
        for (int part = 0; part < PARTS; part++)
            if (known.ver[part] > s_ver[part] && memcmp(s_order[part].mac, start.by, SW_MAC_LEN) == 0) after |= 1u << part;
        after &= known.changed & ~s_since_scene;
        taskEXIT_CRITICAL(&s_ext_lock);
    }
    unsigned taken = 0;
    unsigned same = order_heard(&pkt, at_ms, &known, skip, later > 0 && (known.changed & SWARM_SCENE), after, &taken);
    if (later < 0) tell_soon(at_ms);   // after order_heard(): a member's telling cancels a tell there
    if (!known.telling || taken) swarm_apply(&pkt, same);
    tunes_compared(body[5], name, tunes, at_ms);   // as sent: order_heard() marks the parts kept here
    return true;
}

static void swarm_handle_rx_ext(const swarm_rx_item_t *item)
{
    const uint8_t *d = item->data;
    size_t len = item->len;
    // Shape: header, kind, name len, name, (body), HMAC.
    if (len < SW_EXT_HDR_LEN + 2 + SW_HMAC_LEN) return;   // L may be 0 ("no scene")
    size_t hdr_len = len - SW_HMAC_LEN;
    uint8_t origin[SW_MAC_LEN];
    memcpy(origin, d + 13, SW_MAC_LEN);
    uint32_t seq = (uint32_t)d[19] | ((uint32_t)d[20] << 8) |
                   ((uint32_t)d[21] << 16) | ((uint32_t)d[22] << 24);
    uint8_t hop = d[SW_OFF_HOP];
    if (hop > 1) return;
    uint8_t kind = d[SW_EXT_HDR_LEN];
    uint8_t nlen = d[SW_EXT_HDR_LEN + 1];
    size_t name_at = SW_EXT_HDR_LEN + 2;
    if (nlen > SW_MAX_NAME_LEN || name_at + nlen > hdr_len) return;
    if (nlen == 0 && kind != SW_KIND_SCENE && kind != SW_KIND_STATE) return;   // L = 0: "no scene", no effect
    if (kind == SW_KIND_SCENE && name_at + nlen != hdr_len) return;   // exact length
    if (kind == SW_KIND_STATE) {
        size_t at = name_at + nlen + SW_STATE_BODY_LEN;   // the scene name, then the run
        if (at > hdr_len || d[at - 1] > SW_MAX_NAME_LEN || at + d[at - 1] + SW_STATE_RUN_LEN + SW_STATE_TUNES_LEN != hdr_len) return;
    }
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    if (kind == SW_KIND_TIMED && name_at + nlen + SW_TIMED_BODY_LEN != hdr_len) return;   // exact length
    if (kind != SW_KIND_SCENE && kind != SW_KIND_PARAMS && kind != SW_KIND_TIMED && kind != SW_KIND_STATE) return;
#else
    if (kind != SW_KIND_SCENE && kind != SW_KIND_PARAMS && kind != SW_KIND_STATE) return;   // kind 3 too: no player here
#endif

    if (s_own_mac_valid && memcmp(origin, s_own_mac, SW_MAC_LEN) == 0) return;

    uint8_t tag[SW_HMAC_LEN];
    swarm_hmac(s_key_raw, d, hdr_len, tag);
    if (!swarm_ct_eq(tag, d + hdr_len, SW_HMAC_LEN)) { s_drop_auth++; return; }
    if (!swarm_dedupe_accept(origin, seq)) { s_drop_replay++; return; }
    s_late_left = 0;   // a peer has spoken since: no late copy of ours

    char name[SW_MAX_NAME_LEN + 1];
    memcpy(name, d + name_at, nlen);
    name[nlen] = 0;
    if (kind == SW_KIND_STATE) {
        swarm_dedupe_entry_t *e = swarm_dedupe_find(origin);
        if (e) {
            e->states = true;
            e->state_seq = seq;
            e->snap_relayed = false;
            e->bare = 0;
            if (e->k1_held && seq > e->k1_seq) e->k1_held = false;   // its scene start is settled by this one
        }
        if (swarm_handle_state(origin, seq, hop, name, d + name_at + nlen, item->at_ms)) s_applied++;
        if (hop == 0) swarm_relay(item, hdr_len);
        return;
    }
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    // A scene start (kind 1, and kind 3 if it is timed) from a member that
    // sends state packets waits for its kind 4, which settles which start
    // counts and names the scene and its run (see scene_start_heard());
    // nothing within SW_HELD_MS: see take_held_scenes().
    if (kind != SW_KIND_PARAMS) {
        swarm_dedupe_entry_t *e = swarm_dedupe_find(origin);
        if (e && e->states) {
            e->k1_held = true;
            e->k1_seq = seq;
            // From now, not from its arrival: the worker may have been busy,
            // and what comes behind it is still in the queue.
            e->k1_due_ms = esp_timer_get_time() / 1000 + SW_HELD_MS;
            if (hop == 0) swarm_relay(item, hdr_len);
            return;
        }
    }
#endif
    // A scene start here waits until this one is done, and the other way round.
    if (kind != SW_KIND_PARAMS) scene_api_lock();
    if (kind != SW_KIND_PARAMS && !scene_heard(origin, seq, hop > 0, kind, name, item->at_ms)) {
        // not followed, but passed on
    } else if (kind == SW_KIND_SCENE) {
        swarm_apply_scene(name);
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    } else if (kind == SW_KIND_TIMED) {
        swarm_apply_timed(name, d + name_at + nlen);
#endif
    } else {
        const uint8_t *p = d + name_at + nlen;
        size_t plen = hdr_len - (name_at + nlen);
        size_t end = params_end(p, plen);
        bool again = plen - end == 5 && (p[end + 4] & SW_TUNES_AGAIN);
        swarm_tunes_result_t r = again ? SWARM_TUNES_TAKE
            : swarm_ver_tunes_change(&s_tunes_last, s_own_mac, origin, name, hop > 0, item->at_ms);
        if (r == SWARM_TUNES_TAKE) swarm_apply_params(name, p, end);
        tunes_heard(origin, p + end, plen - end, item->at_ms);
        // Ours counts: a member that lost it gets it once more.
        if (r == SWARM_TUNES_KEEP_OURS && !s_tunes_again_at_ms)
            s_tunes_again_at_ms = item->at_ms + 30 + (int64_t)(esp_random() % 60);
    }
    if (kind != SW_KIND_PARAMS) scene_api_unlock();
    s_applied++;

    if (hop == 0) swarm_relay(item, hdr_len);
}

static void swarm_handle_rx(const swarm_rx_item_t *item)
{
    if (!s_member || !s_enabled) return;

    // Fast, non-cryptographic checks first (magic/version/length/swarm id) —
    // cheap enough to run before touching HMAC, and lets us silently ignore
    // stray "PLSW-SPIKE" ping traffic (Task 1) and other swarms' packets
    // without spending a counter or any crypto on them.
    if (item->len < SW_ID_LEN + 13) return;   // sanity floor before indexing the id field
    if (memcmp(item->data, SW_MAGIC, SW_MAGIC_LEN) != 0) return;
    if (memcmp(item->data + 5, s_id_raw, SW_ID_LEN) != 0) return;   // not our swarm

    if (item->data[4] == SW_VERSION_EXT) {
        swarm_handle_rx_ext(item);
        return;
    }

    swarm_snapshot_t pkt;
    size_t hdr_len = 0;
    if (!swarm_parse(item->data, item->len, &pkt, &hdr_len)) return;   // malformed

    // Own-MAC filter (loop prevention): ignore our own packet if a peer
    // relayed it back to us. Compares the packet's ORIGIN field, not the
    // ESP-NOW sender — a relayed hop=1 packet's sender is the relaying
    // peer, but its origin is still us.
    if (s_own_mac_valid && memcmp(pkt.origin, s_own_mac, SW_MAC_LEN) == 0) return;

    uint8_t tag[SW_HMAC_LEN];
    swarm_hmac(s_key_raw, item->data, hdr_len, tag);
    if (!swarm_ct_eq(tag, item->data + hdr_len, SW_HMAC_LEN)) {
        s_drop_auth++;
        return;
    }

    swarm_dedupe_entry_t *e = swarm_dedupe_find(pkt.origin);
    if (!swarm_dedupe_accept(pkt.origin, pkt.seq)) {
        s_drop_replay++;
        // The snapshot that goes with the state packet taken last: passed on
        // once, for members that take no state packets.
        if (e && e->states && pkt.seq + 1 == e->state_seq && !e->snap_relayed && pkt.hop == 0) {
            e->snap_relayed = true;
            swarm_relay(item, hdr_len);
        }
        return;
    }
    s_late_left = 0;   // a peer has spoken since: no late copy of ours

    // From a member that sends state packets: the one that goes with this
    // snapshot says the same and more, and is lost or still on its way. Not
    // applied (it cannot say what its sender changed), unless it is the third
    // in a row without one: that member is on older firmware now.
    if (e && e->states) {
        if (++e->bare < SW_BARE_SNAPSHOTS) {
            if (pkt.hop == 0) swarm_relay(item, hdr_len);
            return;
        }
        e->states = false;
    }

    bool look = s_followed.look_due && start_is(&s_followed, pkt.origin, pkt.seq, item->at_ms);
    if (!void_look(pkt.origin, pkt.seq, item->at_ms)) {
        if (start_is(&s_followed, pkt.origin, pkt.seq, item->at_ms)) s_followed.parts = (1u << PARTS) - 1;
        unsigned taken = 0;
        unsigned same = order_heard(&pkt, item->at_ms, NULL, 0, look, 0, &taken);
        swarm_apply(&pkt, same);
    }
    s_applied++;

    // Relay exactly once: hop==0 -> rebroadcast hop=1; never relay hop==1.
    if (pkt.hop == 0) {
        swarm_relay(item, hdr_len);
    }
}

// =============================================================================
// TX — snapshot build (mirrors GET /api/state's accessors exactly) +
// coalesced broadcast.
// =============================================================================

// What this lamp shows, as a snapshot (origin, seq and hop not set).
static void swarm_read_state(swarm_snapshot_t *out)
{
    memset(out, 0, sizeof(*out));
    out->on = led_control_is_on();
    js_player_get_base_color(&out->r, &out->g, &out->b);
    out->brightness = led_control_get_brightness();

    char mode[16] = {0};
    light_api_get_persistent_mode(mode, sizeof(mode));
    // Review round 1, finding 4 (protocol decision, plan commit 4ba13de):
    // the wire format encodes api(0)/js(1)/no-change(2). A lamp whose
    // persisted mode is neither api nor js (frame, stream, or anything
    // future) broadcasts mode=2 — receivers apply on/color/brightness and
    // leave mode+effect alone, so "frame itself never propagates" actually
    // holds (previously this encoded as api(0), which yanked js-mode peers
    // into api on every frame-mode color/brightness tweak).
    if (strcmp(mode, "js") == 0) {
        out->mode = 1;
    } else if (strcmp(mode, "api") == 0) {
        out->mode = 0;
    } else {
        out->mode = 2;   // frame, stream (transient, never persisted here anyway), or future modes
    }
    if (out->mode != 1) return;
    const char *name = js_api_current_name();
    // 2.7.0 — an off lamp runs nothing, but it still has a selected effect
    // (what power-on starts). Send that, so off peers follow the selection.
    char selected[64] = {0};
    if (!name || !name[0]) {
        config_get_str_or(CONFIG_KEY_CURRENT_JS, selected, sizeof(selected), "");
        name = selected;
    }
    snprintf(out->name, sizeof(out->name), "%.*s", SW_MAX_NAME_LEN, name);
}

// A full state packet (kind 4, with HMAC) into `out`. Returns its length.
static size_t swarm_pack_state(uint8_t *out, uint32_t seq, const swarm_snapshot_t *st, uint8_t changed,
                               const uint32_t ver[PARTS], const swarm_ver_start_t *start, const char *scene)
{
    size_t off = swarm_pack_ext_header(out, seq);
    size_t n = st->mode == 1 ? strlen(st->name) : 0;
    out[off++] = SW_KIND_STATE;
    out[off++] = (uint8_t)n;
    memcpy(out + off, st->name, n); off += n;
    out[off++] = st->on ? 1 : 0;
    out[off++] = st->r;
    out[off++] = st->g;
    out[off++] = st->b;
    out[off++] = st->brightness;
    out[off++] = st->mode;
    out[off++] = changed;
    for (int part = 0; part < PARTS; part++)
        for (int i = 0; i < 4; i++) out[off++] = (uint8_t)(ver[part] >> (8 * i));
    for (int i = 0; i < 4; i++) out[off++] = (uint8_t)(start->count >> (8 * i));
    memcpy(out + off, start->by, SW_MAC_LEN); off += SW_MAC_LEN;
    size_t sn = strlen(scene);
    out[off++] = (uint8_t)sn;
    memcpy(out + off, scene, sn); off += sn;
    uint64_t t = 0;
    uint8_t flags = 0;
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    char running[SW_MAX_NAME_LEN + 1];
    if (sn && scene_run_name(running, sizeof(running)) && strcmp(running, scene) == 0) {
        t = s_run_start_ms > 0 ? (uint64_t)s_run_start_ms : 0;
        flags = SW_RUN_ACTIVE | (s_run_on ? SW_RUN_ON : 0);
    }
#endif
    for (int i = 0; i < 8; i++) out[off++] = (uint8_t)(t >> (8 * i));
    out[off++] = flags;
    for (int i = 0; i < 4; i++) out[off++] = (uint8_t)(s_tunes_ver >> (8 * i));
    return swarm_seal_ext(out, off);
}

// Announces this lamp's state: the state packet, and the v1 snapshot for
// members that don't take those. telling: nothing was changed here, a member
// is told what this lamp knows; that is a state packet alone, which changes
// nothing on a member that knows as much.
static void swarm_broadcast_state(bool telling)
{
    if (!s_member || !s_enabled) return;
    check_later(esp_timer_get_time() / 1000);

    // Before the state is read: a change made from here on is announced again.
    uint32_t ver[PARTS];
    taskENTER_CRITICAL(&s_ext_lock);
    unsigned mine = telling ? 0 : s_mine;
    if (!telling) s_mine = 0;
    memcpy(ver, s_ver, sizeof(ver));
    taskEXIT_CRITICAL(&s_ext_lock);

    swarm_snapshot_t sent;
    swarm_read_state(&sent);
    uint8_t state[SW_MAX_PACKET_LEN];
    if (telling) {
        s_told_at_ms = esp_timer_get_time() / 1000;
        swarm_send_own(state, swarm_pack_state(state, swarm_next_seq(), &sent, SW_STATE_TELLING, ver,
                                             &s_scene_start, s_scene_named));
        return;
    }
    s_tell_at_ms = 0;   // this says it all
    if (mine & SWARM_SCENE) {
        s_own_look_parts = mine & ((1u << PARTS) - 1);
        s_own_look_at_ms = esp_timer_get_time() / 1000;
    }

    char value[SWARM_ORDER_CAP];
    for (int part = 0; part < PARTS; part++)
        if (order_value(&sent, part, value))
            swarm_order_sent(&s_order[part], s_own_mac, mine & (1u << part), value, esp_timer_get_time() / 1000);

    // The snapshot has the lower seq and goes out second: see the top.
    uint32_t seq = swarm_next_seq();
    uint8_t snap[SW_MAX_PACKET_LEN];
    size_t snap_len = swarm_pack(snap, seq, 0, sent.on, sent.r, sent.g, sent.b, sent.brightness, sent.mode, sent.name);
    size_t state_len = swarm_pack_state(state, swarm_next_seq(), &sent, (uint8_t)mine, ver, &s_scene_start, s_scene_named);
    swarm_send_own2(state, state_len, snap, snap_len);
}

// =============================================================================
// Worker task
// =============================================================================

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

// PlanV3 V2.5 follow-up — while STA-associated, the swarm's effective radio
// channel IS the AP's channel. Capture it into s_channel (and persist) so a
// swarm joined with channel 0 (what the apps send) has a concrete channel to
// pin to if this lamp later runs AP-less. No-op / skipped when not associated
// (an AP-less lamp keeps the last-captured channel). Called both at
// swarm_activate() and periodically from the worker task (see below) — the
// worker call is required because swarm_init() runs at boot before the STA
// has an IP, so wifi_is_connected() is reliably false at activate-time on a
// fresh boot; the periodic recapture self-heals that boot-timing gap, picks
// up pre-fix channel:0 migrations, and tracks live AP channel drift.
static void swarm_capture_live_channel(void)
{
    if (!wifi_is_connected()) return;
    uint8_t primary = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    if (esp_wifi_get_channel(&primary, &second) != ESP_OK) return;
    if (primary < 1 || primary > 14) return;
    if ((int)primary != s_channel) {
        s_channel = primary;
        config_store_set_i32(CONFIG_KEY_SW_CHAN, s_channel);
        ESP_LOGI(TAG, "captured live channel %d for AP-less pinning", s_channel);
    }
}

// The lamp left the swarm (or it was switched off): the worker ends and gives
// its memory back. Returns only if the lamp is a member again meanwhile.
static void worker_end(void)
{
    xSemaphoreTake(s_run_lock, portMAX_DELAY);
    if (s_member && s_enabled) {
        xSemaphoreGive(s_run_lock);
        return;
    }
    // What was still to be sent was meant for the swarm this lamp has left.
    s_tx_pending = false;
    s_scene_pending = false;
    s_params_pending = false;
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    s_timed_pending = false;
    s_snapshot_repeats = 0;
    s_tx_run_end_only = false;
#endif
    s_late_left = 0;
    memset(s_order, 0, sizeof(s_order));
    memset(s_void, 0, sizeof(s_void));
    s_followed.name[0] = 0;
    s_mine = 0;
    memset(s_ver, 0, sizeof(s_ver));
    memset(&s_scene_start, 0, sizeof(s_scene_start));
    s_scene_named[0] = 0;
    s_yield.parts = 0;
    s_since_scene = 0;
    s_own_look_parts = 0;
    s_tell_at_ms = 0;
    s_check_at_ms = 0;
    s_tunes_ver = 0;
    s_tunes_again_at_ms = 0;
    memset(&s_tunes_last, 0, sizeof(s_tunes_last));
    vQueueDelete(s_rx_queue);
    s_rx_queue = NULL;
    s_worker_task_handle = NULL;
    xSemaphoreGive(s_run_lock);
    ESP_LOGI(TAG, "worker ended");
    vTaskDelete(NULL);
}

static void swarm_worker_task(void *arg)
{
    (void)arg;
    // Loop iterations are bounded above by the ~100ms xQueueReceive timeout
    // below, so ~300 iterations is roughly 30s. The exact period isn't
    // critical — this just needs to run occasionally, not every iteration
    // (see swarm_capture_live_channel()'s comment for why it's needed here
    // at all: boot runs before got-IP, so the activate()-time call alone
    // misses virtually every boot).
    int recapture_countdown = 0;
    int32_t wait_ms = 100;
    for (;;) {
        if (!s_member || !s_enabled) worker_end();
        swarm_rx_item_t item;
        TickType_t wait = pdMS_TO_TICKS(wait_ms);
        BaseType_t got = xQueueReceive(s_rx_queue, &item, wait > 0 ? wait : 1);
        if (got == pdTRUE) {
            swarm_handle_rx(&item);
        }
        wait_ms = 100;

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
        // A change made just before a timed start (brightness, then the scene
        // within 100 ms) goes out before kind 1 and kind 3: after them its
        // snapshot or tunes would end the members' new runs, and its new seq
        // would cancel the kind-3 copies. A snapshot asked for by a run's end
        // alone is dropped instead: this start replaces that end.
        if (s_timed_pending) {
            swarm_drop_run_end();
            bool flushed = false;
            if (s_tx_pending) {
                s_tx_pending = false;
                swarm_broadcast_state(false);
                flushed = true;
            }
            if (s_params_pending) {
                char name[SW_MAX_NAME_LEN + 1];
                taskENTER_CRITICAL(&s_ext_lock);
                memcpy(name, s_params_name, sizeof(name));
                s_params_pending = false;
                taskEXIT_CRITICAL(&s_ext_lock);
                if (flushed) vTaskDelay(pdMS_TO_TICKS(30));
                swarm_broadcast_params(name, false);
                flushed = true;
            }
            if (flushed) vTaskDelay(pdMS_TO_TICKS(30));   // one frame out before the next
        }
#endif

        // Scene first: peers then activate their own copy, and the v1
        // snapshot that follows finds them already showing it.
        bool scene_sent = false, timed_sent = false;
        if (s_scene_pending) {
            char name[SW_MAX_NAME_LEN + 1];
            taskENTER_CRITICAL(&s_ext_lock);
            memcpy(name, s_scene_name, sizeof(name));
            s_scene_pending = false;
            taskEXIT_CRITICAL(&s_ext_lock);
            swarm_broadcast_scene(name);
            scene_sent = true;
        }

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
        // After the name packet: a member on older firmware activates the
        // start look from that; one with the player starts the run from this
        // (and from the kind 4 sent with it, if it sends kind 4 itself).
        // Not right behind it: ESP-NOW frames should not be sent before the
        // previous one is out, and a lost kind 3 is not healed by any later
        // packet. The origin's start is 500 ms ahead.
        if (s_timed_pending) {
            timed_sent = true;
            if (scene_sent) vTaskDelay(pdMS_TO_TICKS(30));
            char name[SW_MAX_NAME_LEN + 1];
            taskENTER_CRITICAL(&s_ext_lock);
            memcpy(name, s_timed_name, sizeof(name));
            int64_t start_ms = s_timed_start_ms;
            bool on = s_timed_on;
            s_timed_pending = false;
            s_mine &= (uint8_t)~SWARM_SCENE;   // no snapshot follows that would clear it
            taskEXIT_CRITICAL(&s_ext_lock);
            swarm_broadcast_timed(name, start_ms, on);
        }
#endif

        // A plain scene's kind 4 right behind its kind 1, also when its look
        // changed nothing: members holding the kind 1 settle the start with it
        // (the look is applied by now).
        bool behind_scene = scene_sent && !timed_sent;
        if (s_tx_pending || behind_scene) {
            if (behind_scene) vTaskDelay(pdMS_TO_TICKS(30));
            if (behind_scene || now_ms() - s_tx_pending_since_ms >= 100) {
                s_tx_pending = false;
                swarm_broadcast_state(false);
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
                // After a run ended here: twice more, ~200 ms apart, each a new
                // packet. A member still in its run takes the first it gets as
                // a power change if power differed, and a later one (same
                // power now) as the look, which ends its run: any two of the
                // three do. For every other member a repeat changes nothing.
                taskENTER_CRITICAL(&s_ext_lock);
                s_tx_run_end_only = false;
                if (s_snapshot_repeats > 0) {
                    s_snapshot_repeats--;
                    s_tx_pending_since_ms = now_ms() + SW_RUN_END_GAP_MS - 100;
                    s_tx_pending = true;
                    s_tx_run_end_only = true;   // a start before it cancels it
                }
                taskEXIT_CRITICAL(&s_ext_lock);
#endif
            }
        }
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
        // A run-end snapshot or repeat goes out when due, not at the next
        // 100 ms turn: the three stay ~200 ms apart and are over in ~0.5 s,
        // the time in which a start elsewhere can cross one of them.
        if (s_tx_pending && (s_tx_run_end_only || s_snapshot_repeats > 0)) {
            int64_t due = s_tx_pending_since_ms + 100 - now_ms();
            if (due < wait_ms) wait_ms = due > 0 ? (int32_t)due : 1;
        }
#endif

        if (s_params_pending && now_ms() - s_params_pending_since_ms >= 150) {
            char name[SW_MAX_NAME_LEN + 1];
            taskENTER_CRITICAL(&s_ext_lock);
            memcpy(name, s_params_name, sizeof(name));
            s_params_pending = false;
            taskEXIT_CRITICAL(&s_ext_lock);
            swarm_broadcast_params(name, false);
        }

        // Tunes for a member that is behind, unless a change of them, or a
        // run, comes first.
        if (s_tunes_again_at_ms) {
            int64_t now = now_ms();
            bool quiet = !s_params_pending;
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
            if (s_timed_pending || scene_run_active()) quiet = false;
#endif
            if (!quiet) s_tunes_again_at_ms = 0;
            else if (now >= s_tunes_again_at_ms) {
                s_tunes_again_at_ms = 0;
                swarm_snapshot_t own;
                swarm_read_state(&own);
                if (own.mode == 1 && own.name[0]) swarm_broadcast_params(own.name, true);
            } else if (s_tunes_again_at_ms - now < wait_ms) {
                wait_ms = (int32_t)(s_tunes_again_at_ms - now);
            }
        }

        // The swarm's check (see SW_CHECK_MS); dropped below like any tell if
        // something is on its way.
        {
            int64_t now = now_ms();
            if (!s_check_at_ms) check_later(now);
            else if (now >= s_check_at_ms) {
                check_later(now);
                if (!s_tell_at_ms) s_tell_at_ms = now;
            }
        }

        // A member that was behind is told, unless an announcement is on its
        // way that says it all, or a scene is: its start must not be crossed.
        // Also during a run: the kind 4 names it, and a member that is in a
        // run takes nothing else from one that only tells.
        if (s_tell_at_ms) {
            int64_t now = now_ms();
            bool quiet = !s_tx_pending && !s_scene_pending;
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
            if (s_timed_pending) quiet = false;
#endif
            if (!quiet) s_tell_at_ms = 0;
            else if (now >= s_tell_at_ms && now - s_told_at_ms < SW_TELL_PAUSE_MS) s_tell_at_ms = s_told_at_ms + SW_TELL_PAUSE_MS;
            if (s_tell_at_ms && now >= s_tell_at_ms) {
                s_tell_at_ms = 0;
                swarm_broadcast_state(true);
            } else if (s_tell_at_ms && s_tell_at_ms - now < wait_ms) {
                wait_ms = (int32_t)(s_tell_at_ms - now);
            }
        }

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
        int32_t held_in = take_held_scenes();
        if (held_in >= 0 && held_in < wait_ms) wait_ms = held_in > 0 ? held_in : 1;
#endif

        // After everything new: a late copy goes out only if nothing newer did.
        int32_t copy_in = swarm_send_late_copy();
        if (copy_in >= 0 && copy_in < wait_ms) wait_ms = copy_in > 0 ? copy_in : 1;

        if (--recapture_countdown <= 0) {
            recapture_countdown = 300;
            swarm_capture_live_channel();
        }
    }
}

// =============================================================================
// Activation — idempotent. Called whenever this lamp transitions into an
// active (member && enabled) state: at boot (swarm_init), on swarm_join, and
// on swarm_set_enabled(true). The RX callback, once installed, stays for the
// process lifetime (avoids a second, unsynchronized swarm_radio_set_rx() call
// racing live RX traffic) and drops everything while the lamp is not an
// enabled member; the worker and its queue go then (worker_end()).
// =============================================================================

static void swarm_activate(void)
{
    swarm_capture_live_channel();

    if (!s_own_mac_valid) {
        if (esp_wifi_get_mac(WIFI_IF_STA, s_own_mac) == ESP_OK) {
            s_own_mac_valid = true;
        }
    }

    swarm_load_seq();

    // AP-less channel pin (honesty: unverified this plan — both bench lamps
    // are on the AP). Only act if a real channel was provisioned.
    if (!wifi_is_connected() && s_channel >= 1 && s_channel <= 14) {
        esp_err_t err = esp_wifi_set_channel((uint8_t)s_channel, WIFI_SECOND_CHAN_NONE);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_set_channel(%d) failed: %s", s_channel, esp_err_to_name(err));
        }
    }

    // The flags are set by now: a worker that is just about to end sees them
    // under the lock and goes on, or is gone when we get the lock.
    xSemaphoreTake(s_run_lock, portMAX_DELAY);
    if (!s_rx_queue) {
        s_rx_queue = xQueueCreate(8, sizeof(swarm_rx_item_t));
    }
    if (!s_rx_cb_installed && s_rx_queue) {
        swarm_radio_set_rx(swarm_radio_recv_cb);
        s_rx_cb_installed = true;
    }
    if (!s_worker_task_handle && s_rx_queue) {
        if (xTaskCreate(swarm_worker_task, "swarm_worker", 6144, NULL,
                         tskIDLE_PRIORITY + 2, &s_worker_task_handle) != pdPASS) {
            s_worker_task_handle = NULL;
            ESP_LOGE(TAG, "failed to start swarm worker task");
        }
    }
    xSemaphoreGive(s_run_lock);
}

// Worker-task stack high-water mark, in bytes — see swarm.h. Callable from
// any task: uxTaskGetStackHighWaterMark() is safe to call on a handle from
// outside the target task, and under the lock the worker can't end meanwhile.
// Returns 0 while there is no worker.
uint32_t swarm_worker_stack_free(void)
{
    if (!s_run_lock) return 0;
    // uxTaskGetStackHighWaterMark() returns the minimum-ever-remaining
    // headroom in stack *words* (StackType_t units), not bytes.
    xSemaphoreTake(s_run_lock, portMAX_DELAY);
    UBaseType_t words = s_worker_task_handle ? uxTaskGetStackHighWaterMark(s_worker_task_handle) : 0;
    xSemaphoreGive(s_run_lock);
    return (uint32_t)words * (uint32_t)sizeof(StackType_t);
}

// =============================================================================
// Public API
// =============================================================================

void swarm_init(void)
{
    s_run_lock = xSemaphoreCreateMutexStatic(&s_run_lock_mem);
    char id_hex[17] = {0};
    char key_hex[65] = {0};
    config_get_str_or(CONFIG_KEY_SW_ID, id_hex, sizeof(id_hex), "");
    config_get_str_or(CONFIG_KEY_SW_KEY, key_hex, sizeof(key_hex), "");
    s_channel = (int)config_get_i32_or(CONFIG_KEY_SW_CHAN, 0);
    bool on = config_get_i32_or(CONFIG_KEY_SW_ON, 0) != 0;

    if (is_hex_str(id_hex, 16) && is_hex_str(key_hex, 64)) {
        hex_decode(id_hex, s_id_raw, SW_ID_LEN);
        hex_decode(key_hex, s_key_raw, SW_KEY_LEN);
        strncpy(s_id_hex, id_hex, sizeof(s_id_hex) - 1);
        s_member = true;
    }
    s_enabled = s_member && on;

    if (s_member && s_enabled) {
        ESP_LOGI(TAG, "swarm member (id %s), enabled — activating", s_id_hex);
        swarm_activate();
    } else {
        ESP_LOGI(TAG, "swarm: %s", s_member ? "member, disabled" : "not a member");
    }
}

esp_err_t swarm_join(const char *id16hex, const char *key64hex, int channel)
{
    if (!is_hex_str(id16hex, 16)) return ESP_ERR_INVALID_ARG;
    if (!is_hex_str(key64hex, 64)) return ESP_ERR_INVALID_ARG;
    if (channel < 0 || channel > 14) return ESP_ERR_INVALID_ARG;

    uint8_t id_raw[SW_ID_LEN];
    uint8_t key_raw[SW_KEY_LEN];
    hex_decode(id16hex, id_raw, SW_ID_LEN);
    hex_decode(key64hex, key_raw, SW_KEY_LEN);

    // Persist first (source of truth), then flip RAM state.
    config_store_set_str(CONFIG_KEY_SW_ID, id16hex);
    config_store_set_str(CONFIG_KEY_SW_KEY, key64hex);
    config_store_set_i32(CONFIG_KEY_SW_CHAN, channel);
    config_store_set_i32(CONFIG_KEY_SW_ON, 1);

    memcpy(s_id_raw, id_raw, SW_ID_LEN);
    memcpy(s_key_raw, key_raw, SW_KEY_LEN);
    strncpy(s_id_hex, id16hex, sizeof(s_id_hex) - 1);
    s_id_hex[16] = '\0';
    s_channel = channel;
    s_member = true;
    s_enabled = true;   // join implies enable

    swarm_activate();
    ESP_LOGI(TAG, "joined swarm %s (channel %d)", s_id_hex, channel);
    return ESP_OK;
}

esp_err_t swarm_leave(void)
{
    static const char *const keys[] = {
        CONFIG_KEY_SW_ID,
        CONFIG_KEY_SW_KEY,
        CONFIG_KEY_SW_ON,
    };
    config_store_erase_keys(keys, sizeof(keys) / sizeof(keys[0]));

    s_member = false;
    s_enabled = false;
    memset(s_id_raw, 0, sizeof(s_id_raw));
    memset(s_key_raw, 0, sizeof(s_key_raw));   // wipe the secret from RAM
    s_id_hex[0] = '\0';

    ESP_LOGI(TAG, "left swarm");
    return ESP_OK;
}

esp_err_t swarm_set_enabled(bool on)
{
    if (on && !s_member) return ESP_ERR_INVALID_STATE;
    config_store_set_i32(CONFIG_KEY_SW_ON, on ? 1 : 0);
    s_enabled = on && s_member;
    if (s_enabled) swarm_activate();
    return ESP_OK;
}

bool swarm_is_member(void) { return s_member; }
bool swarm_is_enabled(void) { return s_enabled; }

void swarm_get_id(char *out, size_t len)
{
    snprintf(out, len, "%s", s_member ? s_id_hex : "");
}

int swarm_get_channel(void) { return s_channel; }

// True on the worker task while it applies a received packet: the changes
// that apply makes are a member's, not ours, and are not sent back. Only
// there. A change made on any other task at that moment (a request, a button)
// is the user's and goes out like any other: applying tune values rewrites
// the effect's file and takes 0.1 to 0.3 s, and an effect started on the lamp
// in that time used to play here and nowhere else in the swarm.
static bool applying_here(void)
{
    return s_applying && xTaskGetCurrentTaskHandle() == s_worker_task_handle;
}

bool swarm_keeps(unsigned part)
{
    return applying_here() && stays(s_giving_way, part);
}

void swarm_notify_state(unsigned parts)
{
    if (!s_member || !s_enabled) return;
    if (applying_here()) return;
    taskENTER_CRITICAL(&s_ext_lock);
    // One more change of each part, counted once for all that go out together.
    for (int part = 0; part < PARTS; part++)
        if ((parts & ~s_mine) & (1u << part)) s_ver[part]++;
    s_mine |= (uint8_t)parts;
    s_since_scene |= (uint8_t)parts;
    s_yield.parts &= (uint8_t)~parts;
    taskEXIT_CRITICAL(&s_ext_lock);
    announce_state();
}

// A snapshot goes out in 0.1 s or a little more.
static void announce_state(void)
{
    if (!s_tx_pending) {
        s_tx_pending_since_ms = now_ms();
    }
    s_tx_pending = true;
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    s_tx_run_end_only = false;   // a change of its own: a timed start keeps it
#endif
}

void swarm_notify_scene(const char *name)
{
    if (!s_member || !s_enabled || applying_here() || !name) return;
    taskENTER_CRITICAL(&s_ext_lock);
    snprintf(s_scene_name, sizeof(s_scene_name), "%s", name);
    s_scene_pending = true;
    s_mine |= SWARM_SCENE;
    s_since_scene = 0;   // what came before is the scene's look
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    s_scene_timed = false;   // swarm_notify_timed() follows if it is one
#endif
    taskEXIT_CRITICAL(&s_ext_lock);
}

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
void swarm_notify_run_ended(void)
{
    // A run ended while applying a peer's packet sends nothing (no loop).
    if (!s_member || !s_enabled) return;
    if (applying_here()) return;
    taskENTER_CRITICAL(&s_ext_lock);
    s_snapshot_repeats = SW_RUN_END_REPEATS;
    // At once, not with some later change: a save or delete of the running
    // scene ends the run with no snapshot of its own. A change that comes
    // with its own snapshot (colour, a plain scene) joins this one.
    if (!s_tx_pending) {
        s_tx_pending_since_ms = now_ms();
        s_tx_pending = true;
        s_tx_run_end_only = true;
    }
    taskEXIT_CRITICAL(&s_ext_lock);
}

void swarm_notify_timed(const char *name, int64_t start_at_ms, bool on)
{
    // Quiet only for the worker's own applies (a start received over the
    // swarm): a start made on another task while the worker applies some
    // packet is still sent — a lost kind 3 is not healed by a later packet.
    if (!s_member || !s_enabled || !name) return;
    if (applying_here()) return;
    taskENTER_CRITICAL(&s_ext_lock);
    snprintf(s_timed_name, sizeof(s_timed_name), "%s", name);
    s_timed_start_ms = start_at_ms;
    s_timed_on = on;
    s_timed_pending = true;
    s_scene_timed = true;
    taskEXIT_CRITICAL(&s_ext_lock);
    // The run that ended was replaced by this start: a snapshot asked for by
    // that end alone would reach members already waiting for this start and
    // end their wait (an app that saves the running scene, then starts it).
    swarm_drop_run_end();
    // Kind 1 and kind 3 out now, not at the worker's next 100 ms turn: a
    // member's own run-end repeats stop when it hears them.
    queue_put(&s_wake_item);
}
#endif

void swarm_notify_params(const char *name)
{
    if (!s_member || !s_enabled || applying_here() || !name) return;
    taskENTER_CRITICAL(&s_ext_lock);
    if (!s_params_pending || strcmp(s_params_name, name) != 0) {
        s_params_pending_since_ms = now_ms();
    }
    snprintf(s_params_name, sizeof(s_params_name), "%s", name);
    s_params_pending = true;
    taskEXIT_CRITICAL(&s_ext_lock);
}

void swarm_debug_deaf(uint32_t ms)
{
    s_deaf_until_ms = ms ? esp_timer_get_time() / 1000 + ms : 0;
}

void swarm_debug_stats(uint32_t *drop_auth, uint32_t *drop_replay,
                        uint32_t *relayed, uint32_t *applied)
{
    if (drop_auth) *drop_auth = s_drop_auth;
    if (drop_replay) *drop_replay = s_drop_replay;
    if (relayed) *relayed = s_relayed;
    if (applied) *applied = s_applied;
}
