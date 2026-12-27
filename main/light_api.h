#pragma once

#include "esp_http_server.h"
#include <stdbool.h>
#include <stdint.h>

/**
 * Light API: HTTP endpoints for controlling LEDs.
 *   POST /api/power  {"on": true/false}
 *   POST /api/color  {"colors": [[r,g,b], ...]}
 *
 * The transport-agnostic helpers (light_api_apply_*) are also called from
 * the BLE GATT layer so HTTP and BLE writes share state machines.
 */

esp_err_t light_api_register(httpd_handle_t server);

// Transport-agnostic helpers — call these from any transport (HTTP, BLE).
// They take care of persistent-mode awareness (e.g. /api/color in js mode
// only updates baseColor, never the framebuffer) and NVS persistence.
void light_api_apply_power(bool on);
/// As apply_power, but not mirrored to the swarm: an activation's "on": true
/// (the scene itself is what the swarm hears about).
void light_api_apply_power_unmirrored(bool on);
void light_api_apply_color_solid(uint8_t r, uint8_t g, uint8_t b);
/// Set global LED brightness (0-255) and publish the new state to MQTT.
void light_api_apply_brightness(uint8_t value);

// Once at boot, before anything sets a colour or the brightness.
void light_api_init(void);
/// 0 = ok, -1 = unknown mode string. Accepts "api" / "js" / "frame" / "stream".
int  light_api_apply_mode(const char *mode);
/// An effect a user asks for by name, over any transport: it plays, or is
/// selected while the lamp is off, and the lamp is in js mode from then on, so
/// that it reports the effect, stops it when it goes off and starts it when it
/// comes on. An unknown name changes nothing (ESP_ERR_NOT_FOUND).
esp_err_t light_api_play(const char *name, int fps);
/// The same for the next (`direction` > 0) or previous effect in the list;
/// its name goes into `out_name`.
esp_err_t light_api_step_effect(int direction, char *out_name, size_t out_len);
/// Current effective mode string ("api" | "js" | "frame" | "stream") for
/// status reporting — "stream" while a WS session owns the lamp, else the
/// persisted mode. Always NUL-terminates `out`.
void light_api_get_mode(char *out, size_t out_len);
// The persisted (user-intended) mode: api | js | frame — unlike get_mode it
// never reports the transient "stream" takeover. Used by scene capture.
void light_api_get_persistent_mode(char *out, size_t out_len);

// Stream takeover/restore — called by the WS layer (ws_server.c) when pixel
// frames start/stop arriving, so streaming auto-suspends the JS effect and
// auto-resumes the persisted mode on disconnect, with no client cooperation.
void light_api_enter_stream(void);
void light_api_exit_stream(void);

// Timed scenes (scene_run.c): the mode a running timeline put up, kept in RAM
// and reported as the lamp's mode until the run ends (NULL hands it back to
// NVS); and the lasting colour and power, saved at once without announcing.
void light_api_set_live_mode(const char *mode);
void light_api_persist_color(uint8_t r, uint8_t g, uint8_t b);
void light_api_persist_power(bool on);
