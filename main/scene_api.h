#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_http_server.h"
// Scenes — named, saved snapshots of the lamp's user-facing state, recalled
// in one call (see scene_api.c for the document and the activation order).
esp_err_t scene_api_register(httpd_handle_t server);

/** Once at boot, before anything can start a scene. */
void scene_api_init(void);

/** Held while a scene is started, by the functions below themselves. The swarm
 *  holds it from the decision to follow a member's scene until that is
 *  started. The same task may take it again. */
void scene_api_lock(void);
void scene_api_unlock(void);

/** Activate the saved scene `name` — what POST /api/scenes/<name>/activate
 *  does. Returns 0, or an HTTP status (404 no such scene, ...) with *why set.
 *  On success the scene becomes the lamp's current scene and is announced to
 *  the swarm (a no-op while a swarm packet is being applied). */
int scene_api_activate(const char *name, const char **why);

/** Activate the scene after the current one — alphabetical, wrapping around;
 *  the first one when no scene is current. A scene that fails to activate
 *  (its script was deleted, say) is skipped, each tried at most once.
 *  Returns 0 and copies the activated name into `out`, or an HTTP status with
 *  *why set (404 when no scene is saved). Used by single-button control. */
int scene_api_activate_next(char *out, size_t cap, const char **why);

/** True if a scene named `name` is saved on this lamp. */
bool scene_api_exists(const char *name);

/** Copies the current scene's name into `out` and returns true while the
 *  lamp still shows what that scene put up (same mode and effect / image).
 *  Colour, brightness and tune changes don't end it — clients show those as
 *  drift; switching mode, effect or image does (it's cleared then). */
bool scene_api_current(char *out, size_t cap);

/** A user picked a mode explicitly (HTTP / BLE / MQTT): that ends the current
 *  scene even when the mode doesn't change (Scene -> JS on a lamp already in
 *  js). The end is announced to the swarm, whose peers end theirs. */
void scene_api_end(void);

/** Makes `name` the current scene with the look the lamp shows now (NULL: no
 *  current scene). Used by the timed-scene player when a run ends. */
void scene_api_set_current(const char *name);

/** A scene packet from the swarm (lamps with the timed-scene player only):
 *  timed false (kind 1, the name) activates a plain scene and leaves a timed
 *  one alone; timed true (kind 3) starts a timed scene at start_at_ms (unix
 *  ms; 0 or no clock here = at once), switched on when `on`, and leaves a
 *  plain one alone. No brightness cap. Returns 0 (also when nothing was to be
 *  done) or an HTTP status with *why set. */
int scene_api_activate_swarm(const char *name, bool timed, int64_t start_at_ms, bool on, const char **why);

/** A plain scene whose startAt has come (the timed-scene player, outside its
 *  lock): activated like scene_api_activate, its brightness at most `cap`,
 *  switched on when `on` (unless the scene sets power). */
void scene_api_activate_later(const char *name, uint8_t cap, bool on);
