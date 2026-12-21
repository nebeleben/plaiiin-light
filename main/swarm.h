#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/**
 * swarm — masterless lamp-to-lamp state propagation over ESP-NOW
 * (PlanV3 V2.5 "swarm-firmware", Task 2).
 *
 * Builds on swarm_radio (Task 1) to add the actual protocol: a "PLSW" v1
 * packet carrying an HMAC-SHA256-authenticated full state snapshot
 * (on/off, color, brightness, mode/effect) with a per-origin monotonic
 * sequence number for replay protection, a small LRU de-dupe table, and
 * relay-once flooding so a swarm propagates beyond direct radio range.
 *
 * One swarm per lamp, provisioned by a client with a shared 16-hex id and
 * 64-hex HMAC key (see swarm_join). A background worker task (there only
 * while the lamp is an active member) owns all of this: it is fed received
 * packets by a minimal ESP-NOW callback (copy+queue only, no crypto in
 * WiFi-task context) and coalesces local-change notifications
 * (swarm_notify_state) into a broadcast at most ~10x/second.
 *
 * Loop prevention: while the worker task applies a received packet, the
 * swarm_notify_*() calls that apply makes are no-ops, so re-applying a
 * peer's state never triggers a broadcast of our own. A change made on any
 * other task at that moment is sent as always.
 */

#ifdef __cplusplus
extern "C" {
#endif

/** Load the NVS swarm block and, if this lamp is an active member
 *  (sw_id/sw_key present and sw_on == 1), activate: cache the own STA MAC,
 *  restore the TX sequence counter (last-persisted + 64), pin the WiFi
 *  channel when not yet associated to an AP, install the radio RX callback,
 *  and start the worker task. Call once at boot, after swarm_radio_init(). */
void swarm_init(void);

/** Join a swarm: validate id (16 hex chars), key (64 hex chars) and channel
 *  (0 = unset/current, else 1..14), persist them + enable, and activate
 *  membership immediately (join implies enable). Returns
 *  ESP_ERR_INVALID_ARG on malformed input, ESP_OK otherwise. */
esp_err_t swarm_join(const char *id16hex, const char *key64hex, int channel);

/** Leave the current swarm: erases the identity + enabled keys (sw_id,
 *  sw_key, sw_on — NOT sw_chan/sw_seq, which are harmless to leave behind)
 *  and disables. Always returns ESP_OK. */
esp_err_t swarm_leave(void);

/** Enable/disable swarm participation without losing membership. Enabling
 *  on a non-member returns ESP_ERR_INVALID_STATE. */
esp_err_t swarm_set_enabled(bool on);

bool swarm_is_member(void);
bool swarm_is_enabled(void);

/** Copies the 16-hex swarm id into `out` (empty string if not a member).
 *  Always NUL-terminates. Never exposes the key. */
void swarm_get_id(char *out, size_t len);

int swarm_get_channel(void);

/** The parts of a lamp's state that change on their own. */
#define SWARM_CONTENT     (1u << 0)   // effect or mode
#define SWARM_COLOR       (1u << 1)
#define SWARM_BRIGHTNESS  (1u << 2)
#define SWARM_POWER       (1u << 3)
#define SWARM_SCENE       (1u << 4)   // which scene is current

/** Around every change made here, from before the first thing is set (an
 *  effect's start takes 0.1 to 0.3 s): a member's packet arriving in between
 *  must not put the old state of these parts back. Always in pairs, also when
 *  the change fails; they nest. swarm_notify_state() or _scene() comes before
 *  the end. */
void swarm_change_begin(unsigned parts);
void swarm_change_end(unsigned parts);

/** True on the worker task while it applies a member's scene or state, for a
 *  part (SWARM_...) that was changed here later than that, or is being changed
 *  right now: it is left alone. False on any other task. */
bool swarm_keeps(unsigned part);

/** Cheap, callable from any task (HTTP handler, BLE, MQTT, buttons): `parts`
 *  (SWARM_...) were changed here, the worker task broadcasts a fresh snapshot
 *  ~100 ms from now (coalescing rapid successive calls into one broadcast).
 *  No-op when not an active member, and on the worker task while it applies a
 *  received packet (a change made on any other task meanwhile is still sent). */
void swarm_notify_state(unsigned parts);

/** Announce that scene `name` was just activated here (2.7.0, "PLSW" v2
 *  scene packet): every peer that has a scene of that name activates its own
 *  copy, so its tunes and image come along. Peers without it keep the plain
 *  state mirroring. Same no-op rules as swarm_notify_state(). */
void swarm_notify_scene(const char *name);

/** Announce that timed scene `name` was just started here ("PLSW" v2 kind 3,
 *  sent after the kind-1 name packet; lamps with the timed-scene player
 *  only): every peer that has a timed scene of that name starts its own at
 *  `start_at_ms` (unix ms, 0 = on arrival), switched on when `on`. A no-op
 *  when not an active member, and on the worker task while it applies a
 *  received packet (a start made on any other task meanwhile is still sent).
 *  Built only with CONFIG_PLAIIIN_TIMED_SCENES. */
void swarm_notify_timed(const char *name, int64_t start_at_ms, bool on);

/** A timed run (playing or waiting) ended here by a change — a manual change,
 *  another plain scene, saving or deleting its scene — not by reaching its
 *  end and not by another timed start: a state snapshot goes out at once
 *  (joining one the change itself asks for) and twice more ~200 ms apart,
 *  each a new packet, so a member still in its run that takes one as a power
 *  change ends its run on a later one. A timed start right after cancels a
 *  snapshot that only the run's end asked for. A no-op when not an active
 *  member, and on the worker task while it applies a received packet. Built
 *  only with CONFIG_PLAIIIN_TIMED_SCENES. */
void swarm_notify_run_ended(void);

/** Mark the tunes of effect `name` changed (2.7.0, "PLSW" v2 params packet):
 *  the worker sends its current values ~150 ms later (coalescing a knob
 *  drag) and peers apply them to their copy of the effect. Same no-op rules
 *  as swarm_notify_state(). */
void swarm_notify_params(const char *name);

/** For tests of what a member does after it missed something: this lamp hears
 *  nothing from the swarm for `ms` (0: hears again at once). */
void swarm_debug_deaf(uint32_t ms);

/** Snapshot of the running diagnostic counters. Any pointer may be NULL to
 *  skip it. */
void swarm_debug_stats(uint32_t *drop_auth, uint32_t *drop_replay,
                        uint32_t *relayed, uint32_t *applied);

/** FreeRTOS stack high-water mark for the swarm worker task (js_api_play
 *  runs on this 4 KB task), in bytes: the smallest amount of headroom the
 *  task has ever had, since it started. Returns 0 if the worker task isn't
 *  running (not an active member). For
 *  /api/swarm/stats instrumentation only — not a control input. */
uint32_t swarm_worker_stack_free(void);

#ifdef __cplusplus
}
#endif
