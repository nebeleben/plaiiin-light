#include "buttons.h"
#include "http_timed.h"
#include "btn_policy.h"
#include "config_store.h"
#include "light_api.h"
#include "js_api.h"
#include "scene_api.h"
#include "led_control.h"
#include "factory_reset.h"
#include "pairing.h"

#include "iot_button.h"
#include "button_gpio.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "buttons";

// Two-stage long-press cascade on the power button (Phase 8 adjustments):
//   10 s — solid green LEDs, factory_reset_wifi() on release.
//   15 s — solid blue  LEDs, factory_reset_full() on release.
// Releasing before 10 s does nothing (single-tap path handles power toggle).
#define LONG_PRESS_WIFI_MS  10000
#define LONG_PRESS_FULL_MS  15000

// How long after a release the driver waits before it reports the click.
// Kept short for every button, so each press is an ordinary press to the
// driver and the reset hold works from any of them.
#define BTN_CLICK_WINDOW_MS   50
// Single-button control: a second press has to START within this long after
// the first one is released to count as a double press (see btn_policy.h).
// It is also how long on/off takes to react while the feature is active.
#define BTN_DOUBLE_WINDOW_MS  300

// The "next" step runs on its own short-lived task: button callbacks arrive
// on the esp_timer task (3.5 KB stack), too small for activating a scene.
#define BTN_NEXT_TASK_STACK   6144

typedef enum { BTN_PWR, BTN_NEXT, BTN_PREV } btn_kind_t;
typedef enum { RST_NONE, RST_WIFI, RST_FULL } reset_pending_t;

static button_handle_t s_handles[3] = {NULL, NULL, NULL};
static reset_pending_t s_reset_pending = RST_NONE;

static int32_t s_pins[3] = {-1, -1, -1};   // indexed by btn_kind_t
static atomic_bool s_single = false;       // the stored setting (btn_single)
static atomic_flag s_next_busy = ATOMIC_FLAG_INIT;
// Double-press recogniser. Touched only on the esp_timer task: the button
// callbacks and s_dbl_timer's callback all run there, one after the other.
static btn_dbl_state_t s_dbl = BTN_DBL_IDLE;
static esp_timer_handle_t s_dbl_timer = NULL;

// Paint every LED a solid color and force power on. Used as a "reset is
// armed at this level" indicator during the long-press hold — the user
// sees green at 10s, blue at 15s, and that color stays lit until release.
static void paint_solid(uint8_t r, uint8_t g, uint8_t b)
{
    int n = led_control_get_count();
    led_color_t *frame = calloc(n, sizeof(led_color_t));
    if (!frame) return;
    led_color_t c = {r, g, b};
    for (int i = 0; i < n; i++) frame[i] = c;
    // Snap power-on (bypass the on/off fade) — the warning indicator must
    // appear the instant the press registers, not fade in.
    led_control_power_snap(true);
    // Transient: this is a long-press warning indicator, not a user-set color,
    // so it must not stomp last_color in NVS — otherwise the next boot
    // restores green/blue across the whole strip.
    led_control_set_all_transient(frame, n);
    free(frame);
}

static void dbl_dispatch(btn_dbl_event_t ev);

static void on_short(void *arg, void *user_data)
{
    btn_kind_t kind = (btn_kind_t)(intptr_t)user_data;
    switch (kind) {
    case BTN_PWR:
        if (buttons_single_active() && s_dbl_timer) {
            // Might be the first half of a double press: the recogniser
            // decides between on/off and "next".
            dbl_dispatch(BTN_EV_CLICK);
            break;
        }
        // Setting switched off in the middle of a sequence: forget it.
        if (s_dbl != BTN_DBL_IDLE) {
            if (s_dbl_timer) esp_timer_stop(s_dbl_timer);
            s_dbl = BTN_DBL_IDLE;
        }
        light_api_apply_power(!led_control_is_on());
        break;
    case BTN_NEXT: {
        char chosen[64] = {0};
        esp_err_t err = js_api_play_next(chosen, sizeof(chosen));
        if (err != ESP_OK) ESP_LOGW(TAG, "next failed: %s", esp_err_to_name(err));
        break;
    }
    case BTN_PREV: {
        char chosen[64] = {0};
        esp_err_t err = js_api_play_prev(chosen, sizeof(chosen));
        if (err != ESP_OK) ESP_LOGW(TAG, "prev failed: %s", esp_err_to_name(err));
        break;
    }
    }
}

bool buttons_single_enabled(void)
{
    return atomic_load(&s_single);
}

bool buttons_single_active(void)
{
    return btn_single_active(atomic_load(&s_single),
                             (int)s_pins[BTN_PWR], (int)s_pins[BTN_NEXT], (int)s_pins[BTN_PREV]);
}

esp_err_t buttons_single_set(bool on)
{
    esp_err_t err = config_store_set_i32(CONFIG_KEY_BTN_SINGLE, on ? 1 : 0);
    if (err != ESP_OK) return err;
    atomic_store(&s_single, on);
    ESP_LOGI(TAG, "Single-button control %s (%s)", on ? "on" : "off",
             buttons_single_active() ? "active" : "not in effect");
    return ESP_OK;
}

// Double press, single-button control: next scene while a scene is showing,
// otherwise next effect.
static void next_task(void *arg)
{
    char name[64] = {0};
    if (scene_api_current(name, sizeof(name))) {
        const char *why = "";
        int st = scene_api_activate_next(name, sizeof(name), &why);
        if (st) ESP_LOGW(TAG, "next scene failed: %d %s", st, why);
    } else {
        // Stepping effects means js mode. From colour or image mode switch in
        // first (as the MQTT "next" does), so the choice is what the lamp
        // reports, what survives a power cycle and what a swarm follows.
        char mode[16] = {0};
        light_api_get_mode(mode, sizeof(mode));
        if (strcmp(mode, "js") != 0) light_api_apply_mode("js");
        esp_err_t err = js_api_play_next(name, sizeof(name));
        if (err != ESP_OK) ESP_LOGW(TAG, "next effect failed: %s", esp_err_to_name(err));
    }
    atomic_flag_clear(&s_next_busy);
    vTaskDelete(NULL);
}

static void do_next(void)
{
    // An off lamp just comes on showing what it showed before; stepping
    // something the user can't see would only be confusing.
    if (!led_control_is_on()) {
        light_api_apply_power(true);
        return;
    }
    // A step still in flight swallows further double presses instead of
    // queueing them up.
    if (atomic_flag_test_and_set(&s_next_busy)) return;
    if (xTaskCreate(next_task, "btn_next", BTN_NEXT_TASK_STACK, NULL, 5, NULL) != pdPASS) {
        atomic_flag_clear(&s_next_busy);
        ESP_LOGW(TAG, "could not start the next-step task");
    }
}

// Feed one event to the double-press recogniser and do what it says.
static void dbl_dispatch(btn_dbl_event_t ev)
{
    switch (btn_dbl_step(&s_dbl, ev)) {
    case BTN_ACT_START_TIMER:
        esp_timer_stop(s_dbl_timer);
        esp_timer_start_once(s_dbl_timer,
                             (uint64_t)(BTN_DOUBLE_WINDOW_MS - BTN_CLICK_WINDOW_MS) * 1000);
        break;
    case BTN_ACT_STOP_TIMER:
        esp_timer_stop(s_dbl_timer);
        break;
    case BTN_ACT_TOGGLE:
        light_api_apply_power(!led_control_is_on());
        break;
    case BTN_ACT_NEXT:
        esp_timer_stop(s_dbl_timer);
        do_next();
        break;
    case BTN_ACT_NONE:
        break;
    }
}

static void on_dbl_timeout(void *arg)
{
    dbl_dispatch(BTN_EV_TIMEOUT);
}

static void on_pwr_down(void *arg, void *user_data)
{
    if (s_dbl_timer) dbl_dispatch(BTN_EV_DOWN);
}

// The driver finished a press sequence. If it did so without reporting the
// click we were waiting for, the half-finished double press is void.
static void on_pwr_end(void *arg, void *user_data)
{
    if (s_dbl_timer) dbl_dispatch(BTN_EV_END);
}

// Taps less than 50 ms apart are merged by the driver into one multi-click and
// never reach on_short. Rare with a finger, but two or more of them are a
// double press all the same — and whatever sequence was in flight is over.
static void on_pwr_repeat_done(void *arg, void *user_data)
{
    if (iot_button_get_repeat((button_handle_t)arg) < 2) return;
    if (s_dbl_timer) esp_timer_stop(s_dbl_timer);
    s_dbl = BTN_DBL_IDLE;
    if (buttons_single_active()) do_next();
}

static void on_long_press_10s(void *arg, void *user_data)
{
    ESP_LOGW(TAG, "Power held >%dms — armed for factory_reset_wifi", LONG_PRESS_WIFI_MS);
    s_reset_pending = RST_WIFI;
    if (s_dbl_timer) dbl_dispatch(BTN_EV_HOLD);   // this press is a reset hold, not a tap
    paint_solid(0, 200, 0);
}

static void on_long_press_15s(void *arg, void *user_data)
{
    ESP_LOGW(TAG, "Power held >%dms — escalated to factory_reset_full", LONG_PRESS_FULL_MS);
    s_reset_pending = RST_FULL;
    paint_solid(0, 100, 255);
}

static void on_pwr_release(void *arg, void *user_data)
{
    // BUTTON_PRESS_UP fires on every release. We only commit a reset if the
    // 10s threshold actually armed one — short taps stay handled by on_short.
    switch (s_reset_pending) {
    case RST_FULL:
        s_reset_pending = RST_NONE;
        factory_reset_full(/*reboot=*/true);
        break;
    case RST_WIFI:
        s_reset_pending = RST_NONE;
        factory_reset_wifi(/*reboot=*/true);
        break;
    case RST_NONE:
        break;
    }
}

static esp_err_t make_button(int pin, btn_kind_t kind, button_handle_t *out)
{
    if (pin < 0) { *out = NULL; return ESP_OK; }
    // long_press_time == LONG_PRESS_WIFI_MS sets the *base* threshold the
    // event machine uses internally; per-callback custom times are passed
    // via button_event_args_t below.
    button_config_t cfg = {
        .long_press_time = LONG_PRESS_WIFI_MS,
        .short_press_time = BTN_CLICK_WINDOW_MS,
    };
    button_gpio_config_t gpio_cfg = {
        .gpio_num = pin,
        // Active-HIGH — TTP223 (default jumper config) idles LOW and drives
        // HIGH while touched. With disable_pull=false the iot_button driver
        // wires an internal pull-DOWN, so a disconnected/floating pin idles
        // LOW = inactive (otherwise the firmware would see "stuck pressed",
        // fire the 10/15 s long-press cascade on every boot, and corrupt
        // last_color). For momentary switches: wire to GND with an external
        // pull-up if you need the inverted polarity, or close jumper A on the
        // TTP223 board and flip back to active_level=0.
        .active_level = 1,
        .enable_power_save = false,
        .disable_pull = false,
    };
    button_handle_t h = NULL;
    esp_err_t err = iot_button_new_gpio_device(&cfg, &gpio_cfg, &h);
    if (err != ESP_OK || !h) {
        ESP_LOGE(TAG, "iot_button_new_gpio_device(pin=%d) err=%s", pin, esp_err_to_name(err));
        return ESP_FAIL;
    }
    iot_button_register_cb(h, BUTTON_SINGLE_CLICK, NULL, on_short,
                           (void *)(intptr_t)kind);
    if (kind == BTN_PWR) {
        // Two distinct long-press milestones. press_time on the args struct
        // selects when each callback fires; the indicator stays lit until
        // the user releases (handled by on_pwr_release).
        static button_event_args_t a10 = { .long_press = { .press_time = LONG_PRESS_WIFI_MS } };
        static button_event_args_t a15 = { .long_press = { .press_time = LONG_PRESS_FULL_MS } };
        iot_button_register_cb(h, BUTTON_LONG_PRESS_START, &a10, on_long_press_10s, NULL);
        iot_button_register_cb(h, BUTTON_LONG_PRESS_START, &a15, on_long_press_15s, NULL);
        iot_button_register_cb(h, BUTTON_PRESS_UP, NULL, on_pwr_release, NULL);
        // Single-button control. Always wired up; the callbacks do nothing
        // unless the setting is on and this is the lamp's only button.
        const esp_timer_create_args_t targs = { .callback = on_dbl_timeout, .name = "btn_dbl" };
        if (esp_timer_create(&targs, &s_dbl_timer) != ESP_OK) {
            s_dbl_timer = NULL;   // on_short falls back to the plain toggle
            ESP_LOGW(TAG, "no timer for double-press detection");
        }
        iot_button_register_cb(h, BUTTON_PRESS_DOWN, NULL, on_pwr_down, NULL);
        iot_button_register_cb(h, BUTTON_PRESS_REPEAT_DONE, NULL, on_pwr_repeat_done, NULL);
        iot_button_register_cb(h, BUTTON_PRESS_END, NULL, on_pwr_end, NULL);
    }
    *out = h;
    ESP_LOGI(TAG, "Button kind=%d on GPIO %d ready", (int)kind, pin);
    return ESP_OK;
}

esp_err_t buttons_init(void)
{
    int32_t pwr  = config_get_i32_or(CONFIG_KEY_BTN_PWR_PIN,  CONFIG_PLAIIIN_BTN_PWR_PIN);
    int32_t nxt  = config_get_i32_or(CONFIG_KEY_BTN_NEXT_PIN, CONFIG_PLAIIIN_BTN_NEXT_PIN);
    int32_t prv  = config_get_i32_or(CONFIG_KEY_BTN_PREV_PIN, CONFIG_PLAIIIN_BTN_PREV_PIN);
    s_pins[BTN_PWR] = pwr; s_pins[BTN_NEXT] = nxt; s_pins[BTN_PREV] = prv;
    atomic_store(&s_single, config_get_i32_or(CONFIG_KEY_BTN_SINGLE, 0) != 0);

    if (pwr < 0 && nxt < 0 && prv < 0) {
        ESP_LOGI(TAG, "No buttons configured — button driver idle");
        return ESP_OK;
    }
    make_button((int)pwr, BTN_PWR,  &s_handles[BTN_PWR]);
    make_button((int)nxt, BTN_NEXT, &s_handles[BTN_NEXT]);
    make_button((int)prv, BTN_PREV, &s_handles[BTN_PREV]);
    if (buttons_single_active())
        ESP_LOGI(TAG, "Single-button control active: double press = next scene/effect");
    return ESP_OK;
}

// ---------- GET/PUT /api/buttons ---------------------------------------------

static esp_err_t buttons_get_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    char resp[128];
    snprintf(resp, sizeof(resp),
             "{\"single\":%s,\"active\":%s,\"pwrPin\":%ld,\"nextPin\":%ld,\"prevPin\":%ld}",
             buttons_single_enabled() ? "true" : "false",
             buttons_single_active() ? "true" : "false",
             (long)s_pins[BTN_PWR], (long)s_pins[BTN_NEXT], (long)s_pins[BTN_PREV]);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

static esp_err_t buttons_bad_request(httpd_req_t *req, const char *msg)
{
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"status\":\"error\",\"message\":\"%s\"}", msg);
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    return ESP_FAIL;
}

// PUT /api/buttons {"single":true|false} — admin: it changes how the lamp's
// hardware behaves, like /api/bt.
static esp_err_t buttons_put_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_ADMIN) != ESP_OK) return ESP_FAIL;
    char buf[96] = {0};
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(buf)) return buttons_bad_request(req, "body missing or too large");
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) return buttons_bad_request(req, "body missing or too large");
        got += r;
    }
    cJSON *doc = cJSON_Parse(buf);
    const cJSON *single = doc ? cJSON_GetObjectItemCaseSensitive(doc, "single") : NULL;
    if (!cJSON_IsBool(single)) {
        cJSON_Delete(doc);
        return buttons_bad_request(req, "single must be true or false");
    }
    bool on = cJSON_IsTrue(single);
    cJSON_Delete(doc);
    if (buttons_single_set(on) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not store setting");
        return ESP_FAIL;
    }
    return buttons_get_handler(req);
}

esp_err_t buttons_api_register(httpd_handle_t server)
{
    const httpd_uri_t routes[] = {
        { .uri = "/api/buttons", .method = HTTP_GET, .handler = buttons_get_handler },
        { .uri = "/api/buttons", .method = HTTP_PUT, .handler = buttons_put_handler },
    };
    esp_err_t first_err = ESP_OK;
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        esp_err_t err = http_timed_register(server, &routes[i]);
        if (err != ESP_OK) {
            // Almost always max_uri_handlers in http_server.c being too low.
            ESP_LOGE(TAG, "register %s failed: %s", routes[i].uri, esp_err_to_name(err));
            if (first_err == ESP_OK) first_err = err;
        }
    }
    return first_err;
}
