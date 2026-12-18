#pragma once

#include "esp_err.h"
#include "esp_http_server.h"
#include "js_storage.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** Default render fps when a caller doesn't specify one — used by the
 *  chevron next/prev path, BLE play characteristic, on-boot resume, and
 *  /api/power-driven auto-start. The previous default (10) felt smooth
 *  on the old mJS engine because nothing rendered faster than that
 *  anyway; with the PLBC VM the engine ceiling is ~50 fps on a 256-LED
 *  panel, so a default of 30 just lets animations look as fluid as the
 *  hardware allows. Callers that have a UX-level fps knob (Scripts pane)
 *  override this. */
#define JS_DEFAULT_FPS 30

/** Before anything plays (main.c): the lock that lets one start or stop of
 *  playback run at a time. */
void js_api_init(void);

/** Register JS CRUD and playback HTTP endpoints. */
esp_err_t js_api_register(httpd_handle_t server);

/** Build the script-list JSON ({"scripts":[...],"playing":...}) that GET
 *  /api/js returns — SPIFFS scripts merged with hardcoded effects plus the
 *  currently-playing name. Shared with the BLE script-list fetch. Returns the
 *  byte length written (>0) or <0 if the listing didn't fit in `cap`. */
int js_api_list_json(char *out, size_t cap);

/** Delete a stored script (.js + .bc). Returns ESP_OK, ESP_ERR_NOT_FOUND if no
 *  such script, ESP_ERR_INVALID_STATE if the name is a reserved hardcoded
 *  effect, or ESP_ERR_INVALID_ARG. Shared by HTTP DELETE and BLE. */
esp_err_t js_api_delete_script(const char *name);

// Transport-agnostic helpers — also called from bt_service.c so HTTP and BLE
// share the same playback / upload state machines.

/** Validate + write a script + return ok flag (1 ok, 0 fail). When 0, err_buf
 *  is filled with a short message (validation or storage error). */
int js_api_write_script(const char *name, const char *body, size_t len,
                        char *err_buf, size_t err_len);

/** Load + start playback of script `name`. fps>0 (default 10). */
esp_err_t js_api_play(const char *name, int fps);

/** Phase 41 — like js_api_play but with explicit control over the wormhole
 *  render-mode auto-switch. `autoswitch` true (the js_api_play default) applies
 *  the effect's declared @mode on a wormhole lamp; pass false from the
 *  POST /api/wormhole reinit path so re-launching the current effect doesn't
 *  clobber a mode the user just set by hand. */
esp_err_t js_api_play_ex(const char *name, int fps, bool autoswitch);

/** Play the effect saved as selected, unless it plays already.
 *  ESP_ERR_NOT_FOUND when none is selected or it is gone. */
esp_err_t js_api_play_selected(void);

/** Step to the next/previous script alphabetically and play it.
 *  Returns ESP_OK + writes chosen name into out_name on success. */
esp_err_t js_api_play_next(char *out_name, size_t out_len);
esp_err_t js_api_play_prev(char *out_name, size_t out_len);

/** Stop playback (a manual change: it ends a running timed scene). */
void js_api_stop(void);

/* Quiet paths for the timed-scene player: no NVS, no swarm, no MQTT, and an
 * effect started here never switches an off lamp on. */

/** Stop whichever runtime is live. */
void js_api_halt(void);
/** Start effect `name` with its clock at elapsed_ms and seed `seed`;
 *  params_json (may be NULL) is applied once it is loaded.
 *  ESP_ERR_NOT_FOUND when the lamp has no such effect. */
esp_err_t js_api_start_at(const char *name, uint32_t elapsed_ms, uint32_t seed, const char *params_json);
/** The selected effect back after a restart, unless something plays by then. */
esp_err_t js_api_resume_at_boot(void);
/** Set the running effect's clock (and seed) without restarting it. */
void js_api_set_clock(uint32_t elapsed_ms, uint32_t seed);
/** The running effect's clock now, in ms; false when nothing plays. Built
 *  only with CONFIG_PLAIIIN_TIMED_SCENES. */
bool js_api_clock_ms(uint32_t *ms);
/** Apply {"name":value,...} to effect `name` while it runs, without saving. */
void js_api_params_live(const char *name, const char *json);
/** True when the running effect `name` declares tune `param` as a switch. */
bool js_api_param_is_switch(const char *name, const char *param);
/** Save a params patch to effect `name` (its .bc, or NVS) without pushing it
 *  live or announcing it. */
esp_err_t js_api_save_params(const char *name, const char *json);

/* Phase 35 — runtime-agnostic playback accessors. Callers that just want
 * "what's playing right now and how fast" should use these instead of the
 * PLBC-specific js_player_* getters: they automatically report whichever
 * runtime (PLBC or hardcoded) currently has the stage. */
const char *js_api_current_name(void);
float       js_api_get_fps(void);
bool        js_api_is_running(void);

/** Tunable-parameter schema for a named effect (hardcoded effect or stored
 *  .bc) as JSON: {"items":[{"name":..,"min":..,"max":..,"value":..},...]}.
 *  Returns bytes written (>0), 0 for no params, or <0 on error. Shared by the
 *  HTTP `/api/js/<name>/params` GET and the BLE script-params characteristic. */
int js_api_params_json(const char *name, char *buf, size_t cap);

/** Apply a partial params patch ({"name":value,...}) to a named effect:
 *  persists to storage (for .bc scripts) and pushes the values live if it's
 *  the running effect. ESP_ERR_NOT_FOUND: no such effect;
 *  js_api_not_saved(): it could not be saved and nothing changed; any other
 *  error: the effect could not be read. */
esp_err_t js_api_apply_params(const char *name, const char *body, size_t len);

/** True for JS_STORAGE_FULL and for a write that failed. */
static inline bool js_api_not_saved(esp_err_t err)
{
    return err == ESP_ERR_NOT_FINISHED || err == JS_STORAGE_FULL;
}
