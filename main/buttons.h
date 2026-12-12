#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#include <stdbool.h>

/**
 * Hardware button driver. Up to three independent buttons:
 *   power  — single tap toggles on/off; hold 10 s = WiFi reset, 15 s = full
 *            factory reset (LEDs turn green / blue while armed).
 *   next   — single tap plays the next js script.
 *   prev   — single tap plays the previous js script.
 *
 * Each pin is read from NVS at boot (CONFIG_KEY_BTN_*_PIN). A pin of -1
 * disables that button entirely — no GPIO is touched, no iot_button is
 * created. The driver is safe to call when *no* button is configured.
 *
 * Buttons are active-HIGH with an internal pull-down (TTP223 touch boards in
 * their default jumper config), so an unconnected pin reads "not pressed".
 *
 * Single-button control (CONFIG_KEY_BTN_SINGLE, off by default): on a lamp
 * whose ONLY button is the power button, a double press steps to the next
 * scene while a scene is showing, otherwise to the next effect; on a lamp
 * that is off it just switches it on. The price is that on/off then reacts
 * ~300 ms after release, because the lamp waits for a possible second tap.
 * With a next or prev button wired the setting has no effect.
 */
esp_err_t buttons_init(void);

/** The stored single-button setting. */
bool buttons_single_enabled(void);

/** True when the setting is on AND the power button is the only button —
 *  i.e. the double-press gesture really is in effect. */
bool buttons_single_active(void);

/** Store the setting and apply it immediately (no reboot). */
esp_err_t buttons_single_set(bool on);

/** Register GET/PUT /api/buttons. */
esp_err_t buttons_api_register(httpd_handle_t server);
