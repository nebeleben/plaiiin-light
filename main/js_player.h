#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/**
 * Runs user JS scripts on the device. Scripts define a `render(frame, w, h)`
 * function returning an array of [r,g,b] triples (one per logical pixel).
 * The player evaluates the script on a dedicated FreeRTOS task at the
 * configured FPS and pushes frames via led_control_set_all.
 */

esp_err_t js_player_init(void);

/** Validate + load a script from source. Returns an error message on failure
 *  (pointer valid until the next call). */
esp_err_t js_player_validate(const char *source, const char **err_out);

/* Starts and stops go through js_api.c, which lets one run at a time. None of
 * them switches the LEDs on. */

/** Start the effect whose name is set (js_player_set_current_name); `source`
 *  is ignored. */
esp_err_t js_player_start(const char *source, int fps);

/** Quiet start for a timed scene (the current name must be set): the effect's
 *  `time` starts at elapsed_ms and its seed is `seed`; params_json (may be
 *  NULL) is applied live once the program is loaded. */
esp_err_t js_player_start_at(int fps, uint32_t elapsed_ms, uint32_t seed, const char *params_json);

/** Sets the running effect's `time` and seed without restarting it. */
void js_player_set_clock(uint32_t elapsed_ms, uint32_t seed);

/** The running effect's `time` now, in ms; false when nothing plays. Built
 *  only with CONFIG_PLAIIIN_TIMED_SCENES. */
bool js_player_clock_ms(uint32_t *ms);

/** Applies {"name":value,...} to the running program only (no file write). */
void js_player_apply_params_live(const char *json);

/** True when the running program declares tune `name` as a switch. */
bool js_player_param_is_switch(const char *name);

/** Stop playback if running. */
void js_player_stop(void);

/** True if playback is active. */
bool js_player_is_running(void);

/** Name of the currently loaded script (NULL if none). */
const char *js_player_current_name(void);
void js_player_set_current_name(const char *name);

/** Base color passed as the 4th arg to render(). Updated by /api/color so
 *  scripts can tint themselves to whatever Home Assistant just set. */
void js_player_set_base_color(uint8_t r, uint8_t g, uint8_t b);
void js_player_get_base_color(uint8_t *r, uint8_t *g, uint8_t *b);

/** Apply a params JSON override for effect `name` to the running script, if
 *  the running script is that effect (0 otherwise, also while `name` is being
 *  started and the effect before it still runs), and store the result as the
 *  effect's compiled code. Returns the number of parameters updated.
 *  Safe to call from an HTTP handler — values are swapped under the player
 *  lock so the next frame picks them up atomically. */
int js_player_apply_params_json(const char *name, const char *json, size_t len);

/** Currently-running script's params as JSON. Returns bytes written, or 0
 *  if no script is loaded. */
int js_player_dump_params_json(char *out, size_t max_len);

/** Phase 22 — Rendered-frames-per-second over a rolling 5 s window. Returns
 *  0.0 when no script has produced a frame in the window (idle / stopped /
 *  just-started). Sampled and the timestamp ring is reset on every
 *  js_player_start so a previous run's tail doesn't leak in. */
float js_player_get_fps(void);

/** Phase 22 — Diagnostic: run a pure-C render loop (no JS engine involved).
 *  Used to measure the LED-driver / scheduler ceiling independent of JS.
 *  mode == 0: fillSolid with baseColor.
 *  mode == 1: stateless fade equivalent to fade.js.
 *  Stops any current player first. fps controls the requested rate. */
esp_err_t js_player_start_cbench(int mode, int fps);
