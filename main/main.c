#include "config_store.h"
#include "wifi.h"
#include "http_server.h"
#include "led_control.h"
#include "error_light.h"
#include "plaiiin_mqtt.h"
#include "time_sync.h"
#include "js_player.h"
#include "js_storage.h"
#include "frame_store.h"
#include "plbc.h"
#include <stdlib.h>
#include "js_api.h"
#include "form_api.h"
#include "light_api.h"
#include "scene_api.h"
#include "scene_run.h"
#include "mdns_service.h"
#include "bt_service.h"
#include "buttons.h"
#include "ai_key_api.h"
#include "reset_key_api.h"
#include "pairing.h"
#include "plug_reset.h"
#include "boot_guard.h"
#include "keys.h"
#include "wormhole.h"
#include "lamp_form.h"
#include "swarm_radio.h"
#include "swarm.h"
#include "device_id.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "plaiiinlight_os";

// Boot panel soft-start / settle (see boot_restore_panel).
#define BOOT_SETTLE_MS        1000   // let the Wi-Fi bring-up surge pass first
#define BOOT_SOFTSTART_FLOOR  8      // panel comes up at ~3 % then ramps
#define BOOT_SOFTSTART_STEP   8
#define BOOT_SOFTSTART_TICK   25     // ms per step → ~(255-8)/8 * 25 ≈ 775 ms

/* Restore the lamp's persisted on/off + mode and light the panel — deferred
 * to the end of app_main (after the HTTP server and Wi-Fi are up) and
 * soft-started, so the panel's current surge never coincides with the Wi-Fi
 * bring-up and never hits all at once. On a safe boot (boot_guard tripped by a
 * brown-out/crash loop) the panel is held off: the lamp stays dark but
 * reachable until the user sends a power command. */
static void boot_restore_panel(void)
{
    if (boot_guard_is_safe()) {
        led_control_power_snap(false);
        ESP_LOGW(TAG, "Safe boot — panel held off; POST /api/power to resume");
        return;
    }

    // Only STA mode restores the user's panel. AP mode is onboarding on an
    // unconfigured lamp (a configured lamp retries STA forever and never falls
    // back to AP), where the AP-mode indicator already owns the panel at ~30 %.
    if (wifi_get_mode() != PLAIIIN_WIFI_STA) return;

    // Separate the LED load from the radio surge in time, then clamp the
    // brightness so the panel comes up dim and we can ramp it in.
    vTaskDelay(pdMS_TO_TICKS(BOOT_SETTLE_MS));
    led_control_set_brightness_override(BOOT_SOFTSTART_FLOOR);

    bool want_on = config_get_i32_or(CONFIG_KEY_POWER_ON, 1) != 0;

    // js mode: resume the player (which lights the panel) only when on; left
    // off, the script name stays and the next power-on resumes it.
    {
        char mode[16] = {0};
        config_get_str_or(CONFIG_KEY_LAMP_MODE, mode, sizeof(mode), "api");
        if (strcmp(mode, "js") == 0) {
            char name[64] = {0};
            config_get_str_or(CONFIG_KEY_CURRENT_JS, name, sizeof(name), "");
            if (!name[0]) {
                snprintf(name, sizeof(name), "noop");
                config_store_set_str(CONFIG_KEY_CURRENT_JS, name);
            }
            // Not js_player_start() here: the name was set only after it, and
            // the player task, faster on some lamps, found none and ended. Nor
            // did it know the hardcoded effects.
            if (want_on && js_api_resume_at_boot() == ESP_OK) {
                ESP_LOGI(TAG, "Resumed js mode with %s", name);
            }
        }
    }

    // Settle on/off: force off when left off, snap on for api mode (no player).
    if (!want_on) {
        led_control_power_snap(false);
    } else if (!led_control_is_on()) {
        led_control_power_snap(true);
    }

    // frame mode paints synchronously and needs power already on (so after the
    // snap above), unlike js mode's async player.
    {
        char mode[16] = {0};
        config_get_str_or(CONFIG_KEY_LAMP_MODE, mode, sizeof(mode), "api");
        if (strcmp(mode, "frame") == 0 && want_on) {
            if (frame_store_display() == ESP_OK) {
                ESP_LOGI(TAG, "Resumed frame mode");
            }
        }
    }

    // Soft-start: ramp the brightness ceiling up and re-emit each step so the
    // panel brightens over ~0.8 s rather than snapping to full. refresh()
    // re-sends the current frame, so this ramps solid, js and frame modes
    // alike (a running js player also just renders its next frame under the
    // rising cap). Then release the override.
    if (want_on) {
        for (int b = BOOT_SOFTSTART_FLOOR; b < 255; b += BOOT_SOFTSTART_STEP) {
            led_control_set_brightness_override((uint8_t)b);
            led_control_refresh();
            vTaskDelay(pdMS_TO_TICKS(BOOT_SOFTSTART_TICK));
        }
    }
    led_control_set_brightness_override(0);   // 0 = disabled
    led_control_refresh();
}

/* STA-mode connect watcher. wifi.c retries the association forever, so this
 * task waits forever too: the on-connect actions (mDNS, MQTT, BT handoff,
 * clearing the no-wifi indicator) must run whenever the network finally comes
 * up — not only when it comes up within the boot-time grace window. After
 * 30 s without a connection the no-wifi indicator turns on, but the wait
 * continues; a router that boots slower than the lamp no longer costs mDNS
 * and MQTT until the next reboot. */
static void wifi_connect_watch_task(void *arg)
{
    (void)arg;
    int waited_s = 0;
    while (!wifi_is_connected()) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (++waited_s == 30) {
            ESP_LOGW(TAG, "WiFi connection timeout — showing indicator, still retrying");
            error_light_set(ERROR_LIGHT_NO_WIFI);
        }
    }
    ESP_LOGI(TAG, "WiFi connected!");
    /* Only dismiss the pattern this task put up. A config-error pattern
     * (e.g. HTTP server failed to start) must survive the connect. */
    if (error_light_get() == ERROR_LIGHT_NO_WIFI) {
        error_light_clear();
    }
    // mDNS responder — needs a network interface, so it's started after WiFi.
    if (mdns_service_start() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS start failed — discovery from app will use fallback scan");
    }
    mqtt_client_start();
    time_sync_start();   // no-op unless NTP is switched on with a server
    // BT in "auto" mode hands off to WiFi once we're online.
    bt_service_notify_wifi_connected();
    vTaskDelete(NULL);
}

/* Install the embedded default scripts onto SPIFFS if missing, and compile
 * a .bc for each so the player can run them immediately. Idempotent — if a
 * script is already on disk the slot is skipped (the user is free to edit
 * built-ins in place, and a firmware upgrade respects those edits). Wipe
 * via /api/js DELETE to get the next reinstall on reboot.
 *
 * As of Phase 36 only `noop` is firmware-embedded — the rest of the former
 * built-ins (fade, plasma, breath, heartbeat, shootingstar, particles,
 * sinwave, blaze) live in effects/default/ and get SPIFFS-flashed by
 * `profile-burn.sh --full` alongside the form-specific effects. Devices
 * that have never been --full-burned will therefore only have `noop` on
 * SPIFFS, and AP-mode's ap_js="breath" will hit the 3-LED fallback. */
static void install_default_scripts(void)
{
    extern const uint8_t noop_js_start[]         asm("_binary_noop_js_start");
    extern const uint8_t noop_js_end[]           asm("_binary_noop_js_end");
    struct { const char *name; const uint8_t *start; const uint8_t *end; } defaults[] = {
        { "noop",         noop_js_start,         noop_js_end },
    };
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
        if (js_storage_exists(defaults[i].name)) continue;
        size_t src_len = defaults[i].end - defaults[i].start;
        /* EMBED_TXTFILES appends a NUL terminator — drop it so the stored
         * .js is clean source and the compiler doesn't see a stray '\0'. */
        while (src_len > 0 && defaults[i].start[src_len - 1] == 0) src_len--;
        esp_err_t werr = js_storage_write(defaults[i].name,
                                          (const char *)defaults[i].start,
                                          src_len);
        if (werr != ESP_OK) {
            ESP_LOGW(TAG, "Could not install %s.js: %s", defaults[i].name,
                     esp_err_to_name(werr));
            continue;
        }
        plbc_program_t *prog = (plbc_program_t *)calloc(1, sizeof(*prog));
        if (!prog) {
            ESP_LOGW(TAG, "OOM seeding %s.bc", defaults[i].name);
            continue;
        }
        char cerr[128] = {0};
        if (plbc_compile((const char *)defaults[i].start, src_len, prog,
                         cerr, sizeof(cerr)) != ESP_OK) {
            ESP_LOGW(TAG, "compile %s.js: %s", defaults[i].name, cerr);
            free(prog);
            continue;
        }
        /* Heap allocation — main_task stack is 3.5 KB, this buffer is up to
         * 8 KB. Stack-allocating it would crash on first boot. */
        uint8_t *bc = (uint8_t *)malloc(8192);
        if (!bc) { free(prog); ESP_LOGW(TAG, "OOM bc buf"); continue; }
        int n = plbc_serialize(prog, bc, 8192);
        free(prog);
        if (n <= 0) {
            free(bc);
            ESP_LOGW(TAG, "serialize %s.bc failed", defaults[i].name);
            continue;
        }
        if (js_storage_write_bc(defaults[i].name, bc, (size_t)n) == ESP_OK) {
            ESP_LOGI(TAG, "Installed default %s.js + .bc (%d B)", defaults[i].name, n);
        }
        free(bc);
    }
}

void app_main(void)
{
    // 1. Init NVS config store (must be first)
    ESP_ERROR_CHECK(config_store_init());
    pairing_init();   // reads pair_mode + caches; safe before WiFi/HTTP.
    keys_init();      // logs the stored share-key count.

    // 1b. Seed NVS from Kconfig for keys that are still unset. This freezes
    // the values reported by /api into NVS, so subsequent OTAs (which only
    // touch the app partition, not NVS) can no longer "move" them if a later
    // firmware changes its Kconfig fallbacks. Only seeds missing keys — never
    // overwrites user-set values.
    {
        char existing[64];
        // strings
        if (config_store_get_str(CONFIG_KEY_NODE_NAME, existing, sizeof(existing)) != ESP_OK)
            config_store_set_str(CONFIG_KEY_NODE_NAME, CONFIG_PLAIIIN_NODE_NAME);
        if (config_store_get_str(CONFIG_KEY_VENDOR_NAME, existing, sizeof(existing)) != ESP_OK)
            config_store_set_str(CONFIG_KEY_VENDOR_NAME, CONFIG_PLAIIIN_VENDOR_NAME);
        if (config_store_get_str(CONFIG_KEY_LED_TYPE, existing, sizeof(existing)) != ESP_OK)
            config_store_set_str(CONFIG_KEY_LED_TYPE, CONFIG_PLAIIIN_LED_TYPE);
        if (config_store_get_str(CONFIG_KEY_LAMP_TYPE, existing, sizeof(existing)) != ESP_OK)
            config_store_set_str(CONFIG_KEY_LAMP_TYPE, CONFIG_PLAIIIN_LAMP_TYPE);
        if (config_store_get_str(CONFIG_KEY_LAMP_FORM, existing, sizeof(existing)) != ESP_OK)
            config_store_set_str(CONFIG_KEY_LAMP_FORM, CONFIG_PLAIIIN_FORM);
        // model_name / model_version: profile-burned lamps carry both in
        // NVS. A lamp that only OTA'd onto this firmware seeds model_name
        // from its current node name (the factory name, e.g. "tower8v2")
        // and model_version as "" — clients then show "tower8v2" as the
        // model. Seed-once: a later rename never touches the model.
        if (config_store_get_str(CONFIG_KEY_MODEL_NAME, existing, sizeof(existing)) != ESP_OK) {
            char model_name[64] = CONFIG_PLAIIIN_MODEL_NAME;
            if (model_name[0] == '\0')
                config_get_str_or(CONFIG_KEY_NODE_NAME, model_name, sizeof(model_name), CONFIG_PLAIIIN_NODE_NAME);
            config_store_set_str(CONFIG_KEY_MODEL_NAME, model_name);
            ESP_LOGI(TAG, "Seeded model_name='%s'", model_name);
        }
        if (config_store_get_str(CONFIG_KEY_MODEL_VERSION, existing, sizeof(existing)) != ESP_OK)
            config_store_set_str(CONFIG_KEY_MODEL_VERSION, CONFIG_PLAIIIN_MODEL_VERSION);
        // One-shot rename after a fresh profile burn: "tower8v2" →
        // "tower8v2-3FA8" (same suffix as the provisioning AP). Only
        // profile-burn sets name_pending, so OTA'd lamps keep their names.
        int32_t pending = 0;
        if (config_store_get_i32(CONFIG_KEY_NAME_PENDING, &pending) == ESP_OK) {
            if (pending) {
                char node[64], suffix[DEVICE_SUFFIX_LEN + 1], renamed[80];
                config_get_str_or(CONFIG_KEY_NODE_NAME, node, sizeof(node), CONFIG_PLAIIIN_NODE_NAME);
                device_id_suffix(suffix, sizeof(suffix));
                snprintf(renamed, sizeof(renamed), "%s-%s", node, suffix);
                config_store_set_str(CONFIG_KEY_NODE_NAME, renamed);
                ESP_LOGI(TAG, "Applied one-shot name suffix: '%s' -> '%s'", node, renamed);
            }
            const char *const keys[] = { CONFIG_KEY_NAME_PENDING };
            config_store_erase_keys(keys, 1);
        }
        // ints
        int32_t tmp;
        if (config_store_get_i32(CONFIG_KEY_LED_PIN, &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_LED_PIN, CONFIG_PLAIIIN_LED_PIN);
        if (config_store_get_i32(CONFIG_KEY_LED_CLK_PIN, &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_LED_CLK_PIN, CONFIG_PLAIIIN_LED_CLK_PIN);
        if (config_store_get_i32(CONFIG_KEY_LED_COUNT, &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_LED_COUNT, CONFIG_PLAIIIN_LED_COUNT);
        // Phase 8 — buttons (each pin -1 means "not wired")
        if (config_store_get_i32(CONFIG_KEY_BTN_PWR_PIN,  &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_BTN_PWR_PIN,  CONFIG_PLAIIIN_BTN_PWR_PIN);
        if (config_store_get_i32(CONFIG_KEY_BTN_NEXT_PIN, &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_BTN_NEXT_PIN, CONFIG_PLAIIIN_BTN_NEXT_PIN);
        if (config_store_get_i32(CONFIG_KEY_BTN_PREV_PIN, &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_BTN_PREV_PIN, CONFIG_PLAIIIN_BTN_PREV_PIN);
        // Single-button control. A Kconfig bool that is off leaves its macro
        // undefined, hence the #ifdef rather than using the value directly.
        if (config_store_get_i32(CONFIG_KEY_BTN_SINGLE, &tmp) != ESP_OK) {
#ifdef CONFIG_PLAIIIN_BTN_SINGLE
            config_store_set_i32(CONFIG_KEY_BTN_SINGLE, 1);
#else
            config_store_set_i32(CONFIG_KEY_BTN_SINGLE, 0);
#endif
        }
        // Pixel grouping + orientation. Seed-only (Kconfig defaults never
        // stomp values the user may have tweaked at runtime via /api).
        if (config_store_get_i32(CONFIG_KEY_PX_GROUP_W, &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_PX_GROUP_W, CONFIG_PLAIIIN_PX_GROUP_W);
        if (config_store_get_i32(CONFIG_KEY_PX_GROUP_H, &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_PX_GROUP_H, CONFIG_PLAIIIN_PX_GROUP_H);
        if (config_store_get_i32(CONFIG_KEY_ROTATION,   &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_ROTATION,   CONFIG_PLAIIIN_ROTATION);
        if (config_store_get_i32(CONFIG_KEY_ORIGIN,     &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_ORIGIN,     CONFIG_PLAIIIN_ORIGIN);
        if (config_store_get_i32(CONFIG_KEY_SERPENTINE, &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_SERPENTINE, CONFIG_PLAIIIN_SERPENTINE);
        if (config_store_get_i32(CONFIG_KEY_SERP_AXIS,  &tmp) != ESP_OK)
            config_store_set_i32(CONFIG_KEY_SERP_AXIS,  CONFIG_PLAIIIN_SERP_AXIS);
    }

    // 1c. Same for factory WiFi creds (only if the build carries them and NVS
    // is empty). Runtime changes via /network still win afterwards.
    if (!config_store_has_wifi()) {
        const char *ssid = CONFIG_PLAIIIN_NETWORK_SSID;
        const char *pw   = CONFIG_PLAIIIN_NETWORK_PW;
        if (ssid && ssid[0]) {
            config_store_set_str(CONFIG_KEY_WIFI_SSID, ssid);
            config_store_set_str(CONFIG_KEY_WIFI_PASS, pw ? pw : "");
            ESP_LOGI(TAG, "Seeded factory WiFi creds (ssid=%s)", ssid);
        }
    }

    // 2. Read runtime config (NVS overrides Kconfig defaults)
    char node_name[64], vendor[64], api_ver[32];
    config_get_str_or(CONFIG_KEY_NODE_NAME, node_name, sizeof(node_name), CONFIG_PLAIIIN_NODE_NAME);
    config_get_str_or(CONFIG_KEY_VENDOR_NAME, vendor, sizeof(vendor), CONFIG_PLAIIIN_VENDOR_NAME);
    config_get_str_or(CONFIG_KEY_API_VERSION, api_ver, sizeof(api_ver), CONFIG_PLAIIIN_API_VERSION);
    int32_t led_pin = config_get_i32_or(CONFIG_KEY_LED_PIN, CONFIG_PLAIIIN_LED_PIN);
    int32_t led_clk_pin = config_get_i32_or(CONFIG_KEY_LED_CLK_PIN, CONFIG_PLAIIIN_LED_CLK_PIN);
    int32_t led_count = config_get_i32_or(CONFIG_KEY_LED_COUNT, CONFIG_PLAIIIN_LED_COUNT);
    char led_type[16] = {0};
    config_get_str_or(CONFIG_KEY_LED_TYPE, led_type, sizeof(led_type), CONFIG_PLAIIIN_LED_TYPE);

    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, " PlaiiinLightOS starting...");
    ESP_LOGI(TAG, " Node: %s", node_name);
    ESP_LOGI(TAG, " Vendor: %s  API: %s", vendor, api_ver);
    ESP_LOGI(TAG, " LEDs: %ld %s on data GPIO %ld (clk %ld)",
             (long)led_count, led_type, (long)led_pin, (long)led_clk_pin);
    ESP_LOGI(TAG, "========================================");

    // 3. Init LED strip with runtime config
    ESP_ERROR_CHECK(led_control_init((int)led_pin, (int)led_clk_pin, (int)led_count, led_type));

    // 3b. Derive physical grid from lamp_type ("matrixWxH" → WxH, else Nx1 strip).
    char lamp_type_str[32] = {0};
    config_get_str_or(CONFIG_KEY_LAMP_TYPE, lamp_type_str, sizeof(lamp_type_str), CONFIG_PLAIIIN_LAMP_TYPE);
    int phys_w = (int)led_count, phys_h = 1;
    if (strncmp(lamp_type_str, "matrix", 6) == 0) {
        sscanf(lamp_type_str + 6, "%dx%d", &phys_w, &phys_h);
    }
    led_control_set_physical_grid(phys_w, phys_h);
    ESP_LOGI(TAG, " Grid: %dx%d, logical %dx%d (group %dx%d)",
             phys_w, phys_h,
             led_control_get_logical_w(), led_control_get_logical_h(),
             led_control_get_pixel_group_w(), led_control_get_pixel_group_h());

    // 4. Init error light system
    error_light_init();

    // 4b. Factory-reset-over-plug (PlanV3 V2.1). Needs LEDs up for the blue
    //     confirm blink; must run before WiFi/BLE so a wiped lamp reboots
    //     into fresh onboarding without ever having advertised old state.
    //     May not return on the triggering boot.
    plug_reset_check();

    // 4c. Brown-out / crash boot-loop breaker. Counts this boot (unless it is
    //     a clean power-on) before the risky Wi-Fi + panel bring-up, so a lamp
    //     that browns out every boot latches a dark "safe boot" after a few
    //     tries instead of looping. Gates the panel restore + AP autoplay below.
    boot_guard_begin();

    // Before anything that can set a colour: MQTT comes with Wi-Fi, then BLE.
    light_api_init();

    // 5. Init WiFi (STA or AP based on saved config). AP-mode LED setup is
    //    deferred to step 6a — it needs js_player_init to have run so we can
    //    try to play the configured onboarding script.
    ESP_ERROR_CHECK(wifi_init());

    // 5b. Bring up BLE. Lifecycle policy is read from NVS:
    //     "auto"   → starts now, gets torn down once WiFi associates;
    //     "always" → stays up;
    //     "never"  → no-op.
    // Defaults to "auto", which is what onboarding expects (lamp is reachable
    // over BLE during the WiFi-creds handoff).
    if (bt_service_start() != ESP_OK) {
        ESP_LOGW(TAG, "BT init failed — onboarding falls back to AP captive portal");
    }

    // 6. Init JS storage + player
    if (js_storage_init() != ESP_OK) {
        ESP_LOGW(TAG, "JS storage init failed — /api/js endpoints disabled");
    }
    js_player_init();
    js_api_init();
    scene_api_init();
    scene_run_init();   // the timed-scene player: idle until a timed scene is activated

    // Phase 29 — load the wormhole render mode + per-ring config. Applies the
    // boot fallback (mirror -> strip when the geometry gate fails). A cheap
    // no-op for every non-wormhole lamp. Must run after led_control_init so
    // it sees the real led_count.
    wormhole_reload();

    // The strip's custom form (lamp_form.h): the remap and the segment table
    // are in place before any player starts. Needs led_control_init (the LED
    // count) and the mounted storage. Nothing happens without a stored form.
    lamp_form_boot();

    // Phase 33 — AP-mode onboarding indicator. If we're in AP mode try to
    // play the configured ap_js script; on success we also cap brightness
    // to ~30 % so the lamp doesn't run at full blast for hours during
    // onboarding. If no script is configured, the script is missing, or it
    // won't compile, fall back to the built-in blue pulse on LEDs 0..2.
    //
    // Phase 36 — the default-scripts installer (former step 6a) runs here, so
    // on a fresh boot the embedded built-ins (breath, fade, ...) are on SPIFFS
    // before the compile pass below turns them into bytecode, and the AP
    // onboarding indicator (6a-ter, below that) can then actually play.
    install_default_scripts();
    // (Phase 33 AP-mode onboarding indicator moved below the compile pass —
    // see "6a-ter" — the player needs the script's .bc to exist first.)

    /* Default scripts are installed in install_default_scripts() above, just
     * before the AP-mode play attempt, so ap_js can find its script on a
     * fresh boot. Nothing to do here anymore. */

    // 6a-bis. Phase 25 — compile any stored .js that has no .bc yet. byForm
    // effects are flashed into the storage partition as raw .js by
    // scripts/profile-burn.sh (--full) and arrive without bytecode; the
    // player only runs .bc. This pass also self-heals any script left
    // .js-only by an older firmware. The general built-ins seeded above
    // already have their .bc, so they're skipped here.
    //
    // Phase 41 — the check is bc_current(), not bc_exists(): a firmware
    // upgrade that bumps the PLBC .bc format leaves stale-version bytecode the
    // player can't load, so we recompile any .bc whose magic/version no longer
    // match. Same-version .bc are skipped (no rebuild churn on normal boots).
    {
        char (*names)[64] = (char (*)[64])malloc(32 * 64);
        if (!names) {
            ESP_LOGW(TAG, "OOM — skipping uncompiled-effect pass");
        } else {
            int n = js_storage_collect_sorted(names, 32);
            for (int i = 0; i < n; i++) {
                if (js_storage_bc_current(names[i])) continue;
                char *src = NULL;
                size_t src_len = 0;
                if (js_storage_read(names[i], &src, &src_len) != ESP_OK || !src) {
                    ESP_LOGW(TAG, "compile pass: cannot read %s.js", names[i]);
                    continue;
                }
                plbc_program_t *prog = (plbc_program_t *)calloc(1, sizeof(*prog));
                if (!prog) { free(src); ESP_LOGW(TAG, "OOM compiling %s", names[i]); continue; }
                char cerr[128] = {0};
                if (plbc_compile(src, src_len, prog, cerr, sizeof(cerr)) != ESP_OK) {
                    ESP_LOGW(TAG, "compile pass: %s.js rejected: %s", names[i], cerr);
                    free(prog); free(src);
                    continue;
                }
                free(src);
                uint8_t *bc = (uint8_t *)malloc(8192);
                if (!bc) { free(prog); ESP_LOGW(TAG, "OOM bc buf"); continue; }
                int bn = plbc_serialize(prog, bc, 8192);
                free(prog);
                if (bn <= 0) {
                    free(bc);
                    ESP_LOGW(TAG, "serialize %s.bc failed", names[i]);
                    continue;
                }
                if (js_storage_write_bc(names[i], bc, (size_t)bn) == ESP_OK) {
                    ESP_LOGI(TAG, "Compiled %s.js -> .bc (%d B)", names[i], bn);
                }
                free(bc);
            }
            free(names);
        }
    }

    // 6a-ter. Phase 33 — AP-mode onboarding indicator. In AP mode play the
    // configured ap_js script, capped to ~30 % brightness so the lamp doesn't
    // run at full blast for hours during onboarding; otherwise fall back to
    // the built-in blue pulse on LEDs 0..2.
    //
    // This runs AFTER the compile pass on purpose, and sets the current name
    // BEFORE starting: in the PLBC era js_player_start() ignores its source
    // argument and the player task loads s_current_name's .bc from storage.
    // The old order (start, then set the name; before the compile pass) left
    // the task looking for ''.bc — it died instantly and every freshly
    // burned lamp sat dark in onboarding mode while logging success.
    if (wifi_get_mode() == PLAIIIN_WIFI_AP) {
        char ap_js_name[64] = {0};
        config_get_str_or(CONFIG_KEY_AP_JS, ap_js_name, sizeof(ap_js_name), "");
        bool played = false;
        // Safe boot keeps the panel dark — fall through to the tiny 3-LED
        // fallback blink instead of running the onboarding effect.
        if (ap_js_name[0] && !boot_guard_is_safe()) {
            if (js_storage_bc_current(ap_js_name)) {
                js_player_set_current_name(ap_js_name);
                if (js_player_start(NULL, JS_DEFAULT_FPS) == ESP_OK) {
                    led_control_set_brightness_override(75); // ~30 % of 255
                    played = true;
                    ESP_LOGI(TAG, "AP mode: playing '%s' as onboarding indicator", ap_js_name);
                } else {
                    js_player_set_current_name(NULL);
                    ESP_LOGW(TAG, "AP mode: ap_js '%s' won't start — using fallback", ap_js_name);
                }
            } else {
                ESP_LOGW(TAG, "AP mode: ap_js '%s' has no bytecode — using fallback", ap_js_name);
            }
        }
        if (!played) {
            error_light_set(ERROR_LIGHT_AP_MODE);
        }
    }

    // 6b. Restore base color from NVS (packed 0x00RRGGBB) so JS scripts see
    // whatever color HA last set, even after a reboot — and reconcile it with
    // led_control's last_color so the api-mode paint matches what /api/state
    // reports. Before this, a freshly-onboarded lamp painted last_color
    // (unset → black) while /api/state reported the player's default base
    // color — the app showed a color the panel never had.
    {
        int32_t packed = config_get_i32_or(CONFIG_KEY_BASE_COLOR, -1);
        if (packed < 0) {
            // No user-set color yet. Adopt led_control's persisted paint
            // color (lamps upgraded from pre-base_color firmware), else the
            // player's built-in default — one value for both sides.
            led_color_t last = led_control_get_last_color();
            if (last.r || last.g || last.b) {
                packed = ((int32_t)last.r << 16) | ((int32_t)last.g << 8)
                       |  (int32_t)last.b;
            } else {
                uint8_t br, bg, bb;
                js_player_get_base_color(&br, &bg, &bb);
                packed = ((int32_t)br << 16) | ((int32_t)bg << 8)
                       |  (int32_t)bb;
            }
        }
        uint8_t r = (uint8_t)((packed >> 16) & 0xFF);
        uint8_t g = (uint8_t)((packed >> 8)  & 0xFF);
        uint8_t b = (uint8_t)( packed        & 0xFF);
        js_player_set_base_color(r, g, b);
        led_control_set_last_color(r, g, b);
    }

    // 6c. Restore the persisted on/off state. DEFERRED: lighting the panel is
    // the boot's biggest current surge, so it no longer happens here — it runs
    // in boot_restore_panel() at the very end of app_main, after the HTTP
    // server and Wi-Fi are up. The lamp thus comes up dark but reachable first,
    // then soft-starts the panel; an under-powered lamp (e.g. a large panel on
    // USB) stays reachable instead of browning out before it ever serves a
    // request. boot_guard may skip the restore entirely (safe boot).

    // 7. Start HTTP server (registers JS API inside)
    httpd_handle_t server = http_server_start();
    if (!server) {
        ESP_LOGE(TAG, "Failed to start HTTP server!");
        error_light_set(ERROR_LIGHT_CONFIG_ERROR);
    } else {
        js_api_register(server);
        form_api_register(server);
        ai_key_api_register(server);
        reset_key_api_register(server);
        keys_api_register(server);
    }

    // 7a. PlanV3 V2.5 Task 1 — ESP-NOW swarm radio spike. Must run after the
    //     WiFi driver is started (wifi_init(), step 5) AND after the HTTP
    //     server is up, so init can never race association. Non-fatal on
    //     failure — the lamp keeps working normally without swarm features.
    if (swarm_radio_init() != ESP_OK) {
        ESP_LOGW(TAG, "swarm_radio_init failed — swarm features disabled");
    }

    // 7a2. PlanV3 V2.5 Task 2 — swarm core: loads the NVS swarm block and,
    //      if this lamp is an active member, activates (RX callback + worker
    //      task). Must run after swarm_radio_init() just above regardless of
    //      whether that call succeeded — swarm_init() only uses the radio if
    //      it later needs to send/receive, and swarm_radio_send() itself
    //      already no-ops (ESP_ERR_INVALID_STATE) if init never completed.
    swarm_init();

    // 7b. Hardware buttons (no-op when no pins configured).
    buttons_init();

    // 7c. Watch for the WiFi connection (STA mode). The watcher runs the
    // on-connect actions (mDNS, MQTT, BT handoff) no matter how long the
    // association takes — see wifi_connect_watch_task above.
    if (wifi_get_mode() == PLAIIIN_WIFI_STA) {
        ESP_LOGI(TAG, "Waiting for WiFi connection...");
        if (xTaskCreate(wifi_connect_watch_task, "wifi_watch", 4096, NULL, 2, NULL) != pdPASS) {
            ESP_LOGE(TAG, "Failed to start WiFi watcher task");
        }
    }

    // 8. Now that the lamp is up and reachable, restore and soft-start the
    //    panel (deferred from step 6c). On a safe boot this holds it dark.
    boot_restore_panel();

    // 8b. A timed scene that was playing goes on: a loop plays on, a scene
    //     that runs once shows its final look. Skipped in safe boot.
    scene_run_boot();

    // 8a. Arm the stable-uptime timer that clears the boot-fail streak. On a
    //     safe boot it leaves the streak latched (stays dark until a power
    //     command), so the next boot does not relapse into a brown-out loop.
    boot_guard_arm_clear();

    ESP_LOGI(TAG, "PlaiiinLightOS ready.");
}
