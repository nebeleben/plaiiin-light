/* Phase 23 — PLBC-backed JS player. The previous JerryScript backend had
 * ~184 µs of overhead per Frame.setPixel call (~44k cycles to cross the
 * JS↔C boundary); on a 256-LED panel that capped fade at ~7 fps. The PLBC
 * VM dispatches one opcode in ~5–20 cycles. Per-pixel work for fade should
 * now run in <2 ms on this hardware.
 *
 * Lifecycle is simpler than before — there's no engine context with
 * heap-y init/cleanup. Each playback just loads the .bc file into a
 * stack-allocated plbc_program_t + an mallocs-once plbc_runtime_t, then
 * loops plbc_run_pixel.
 *
 * /api/js PUT (in js_api.c) calls plbc_compile and stores both <name>.js
 * and <name>.bc. /api/js/<name>/params PUT mutates the program's param
 * slots in-memory and re-serializes the .bc with the updated values.
 */

#include "js_player.h"
#include "js_api.h"
#include "led_control.h"
#include "js_storage.h"
#include "wormhole.h"
#include "plbc.h"
#include "config_store.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"

// Render task core affinity. Dual-core targets (ESP32 classic) pin rendering to
// core 1 (APP_CPU) to keep it off the WiFi/BT core. Single-core targets (C3)
// only have core 0, where core 1 would assert-fail — fall back to core 0.
#if CONFIG_FREERTOS_UNICORE
#define PLAIIIN_RENDER_CORE 0
#else
#define PLAIIIN_RENDER_CORE 1
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "js_player";

#define JS_TASK_STACK_SIZE  (8 * 1024)
#define JS_TASK_PRIORITY    5
#define RENDER_MAX_PIXELS   1024

static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t s_task = NULL;
static bool s_running = false;
static int s_fps = JS_DEFAULT_FPS;
static char s_current_name[64] = {0};
static char s_last_err[160] = {0};

/* Active program — loaded from .bc by player_task. Owned by the task.
 * s_active_name is the effect it was loaded from. That is not always
 * s_current_name: a start of another effect sets s_current_name first and
 * then waits for this program's task to end. Both guarded by s_lock. */
static plbc_program_t *s_active_prog = NULL;
static char s_active_name[64] = {0};

/* Timed scenes: a clocked start (effect time and seed given), a pending
 * re-base of the running effect's clock, and tunes to apply once the program
 * is loaded. Guarded by s_lock. */
static bool     s_start_clocked = false;
static uint32_t s_start_seed = 0;
static bool     s_clock_pending = false;
static uint32_t s_clock_seed = 0;
/* esp_log_timestamp() at which `time` is 0. A timed scene sets it when it
 * asks (start_task, js_player_set_clock), and the task takes it from here:
 * worked out when the program had loaded, or at the next frame, the effect
 * ran behind by that long, a different time on every lamp. */
static uint32_t s_clock_base = 0;
static char    *s_pending_params = NULL;

/* Latest base color, fed into per-pixel shader as base.r/g/b. */
static uint8_t s_base_r = 128, s_base_g = 128, s_base_b = 128;

/* Phase 22 — fps timestamp ring (unchanged from JerryScript port). */
#define FPS_WINDOW_MS 5000u
#define FPS_RING_SIZE 512
static uint32_t s_fps_ring[FPS_RING_SIZE];
static uint16_t s_fps_ring_idx = 0;
static bool     s_fps_ring_full = false;

static void fps_tick(uint32_t now_ms)
{
    s_fps_ring[s_fps_ring_idx] = now_ms;
    s_fps_ring_idx++;
    if (s_fps_ring_idx >= FPS_RING_SIZE) {
        s_fps_ring_idx = 0;
        s_fps_ring_full = true;
    }
}

static void fps_reset(void)
{
    memset(s_fps_ring, 0, sizeof(s_fps_ring));
    s_fps_ring_idx = 0;
    s_fps_ring_full = false;
}

float js_player_get_fps(void)
{
    uint32_t now = esp_log_timestamp();
    uint32_t cutoff = now - FPS_WINDOW_MS;
    int count = 0;
    uint32_t oldest = now;
    int limit = s_fps_ring_full ? FPS_RING_SIZE : s_fps_ring_idx;
    for (int i = 0; i < limit; i++) {
        uint32_t t = s_fps_ring[i];
        if (t == 0) continue;
        if (t > now) continue;
        if (t < cutoff) continue;
        count++;
        if (t < oldest) oldest = t;
    }
    if (count < 2) return 0.0f;
    uint32_t span = now - oldest;
    if (span == 0) return 0.0f;
    return (float)count * 1000.0f / (float)span;
}

static void get_grid(int *w, int *h)
{
    int lw = led_control_get_logical_w();
    int lh = led_control_get_logical_h();
    *w = lw > 0 ? lw : led_control_get_count();
    *h = lh > 0 ? lh : 1;
}

/* Phase 29/30/35 — render geometry. Three modes:
 *   wormhole — render buffer decoupled from physical strip; wormhole_expand
 *              tiles a (24*rings)x1 strip or a single 24x1 ring onto the wire.
 *   cube     — script renders the whole 320-LED chain as a flat strip
 *              (w=led_count, h=1). Faces are derived by idx convention from
 *              the form prompt (face=idx/64). led_control_set_all writes the
 *              buffer to the wire directly; no per-face tiling in firmware.
 *   default  — per-panel logical grid (the legacy tower / strip path).
 * For non-wormhole/non-cube forms the code path is byte-for-byte unchanged. */
static bool is_cube_form(void)
{
    char lamp_form[32];
    config_get_str_or(CONFIG_KEY_LAMP_FORM, lamp_form, sizeof(lamp_form),
                      CONFIG_PLAIIIN_FORM);
    return strcmp(lamp_form, "cube") == 0;
}

static void get_render_grid(int *w, int *h, bool *is_wormhole, bool *is_cube)
{
    bool wh = wormhole_is_wormhole();
    bool cu = !wh && is_cube_form();
    if (is_wormhole) *is_wormhole = wh;
    if (is_cube)     *is_cube = cu;
    if (wh) {
        *w = (wormhole_mode() == WORMHOLE_MODE_MIRROR) ? 24 : (24 * wormhole_rings());
        *h = 1;
    } else if (cu) {
        *w = led_control_get_count();
        *h = 1;
    } else {
        get_grid(w, h);
    }
}

/* ------------------------------------------------------------------------
 * Player task
 * ------------------------------------------------------------------------ */

static void player_task(void *arg)
{
    (void) arg;
    char name[sizeof(s_current_name)];   /* the effect this task plays, whatever is started next */
    snprintf(name, sizeof(name), "%s", s_current_name);
    ESP_LOGI(TAG, "Player task started for '%s'", name);

    /* Load the compiled bytecode from storage. */
    void *bc_buf = NULL;
    size_t bc_len = 0;
    if (js_storage_read_bc(name, &bc_buf, &bc_len) != ESP_OK) {
        snprintf(s_last_err, sizeof(s_last_err),
                 "no .bc for '%s' — re-PUT to recompile", name);
        ESP_LOGE(TAG, "%s", s_last_err);
        s_running = false; s_task = NULL; vTaskDelete(NULL);
        return;
    }

    plbc_program_t *prog = (plbc_program_t *)calloc(1, sizeof(*prog));
    if (!prog) {
        free(bc_buf);
        s_running = false; s_task = NULL; vTaskDelete(NULL);
        return;
    }
    char err[128] = {0};
    if (plbc_load(bc_buf, bc_len, prog, err, sizeof(err)) != ESP_OK) {
        snprintf(s_last_err, sizeof(s_last_err), "bytecode load: %s", err);
        ESP_LOGE(TAG, "%s", s_last_err);
        free(bc_buf); free(prog);
        s_running = false; s_task = NULL; vTaskDelete(NULL);
        return;
    }
    free(bc_buf);

    /* Render geometry — decoupled from the physical strip for a wormhole
     * lamp (Phase 29). For every other form `is_wormhole` is false and the
     * code path below is identical to before. */
    bool is_wormhole = false, is_cube = false;
    int w, h;
    get_render_grid(&w, &h, &is_wormhole, &is_cube);
    int total = w * h;
    /* Cube uses chain-space (one LED per cell) so its buffer must scale with
     * led_count, not the legacy 1024-pixel matrix limit. */
    if (!is_cube && total > RENDER_MAX_PIXELS) total = RENDER_MAX_PIXELS;

    led_color_t *frame = (led_color_t *)calloc(total, sizeof(led_color_t));
    if (!frame) {
        free(prog);
        s_running = false; s_task = NULL; vTaskDelete(NULL);
        return;
    }

    /* For a wormhole lamp the rendered `frame` is a render buffer; it must be
     * tiled onto the physical strip via wormhole_expand() before going to
     * led_control. `phys` holds the led_count physical pixels. */
    int wh_rings = is_wormhole ? wormhole_rings() : 0;
    bool wh_mirror = is_wormhole && (wormhole_mode() == WORMHOLE_MODE_MIRROR);
    int phys_total = is_wormhole ? (wh_rings * 24) : 0;
    led_color_t *phys = NULL;
    if (is_wormhole) {
        phys = (led_color_t *)calloc(phys_total > 0 ? phys_total : 1,
                                     sizeof(led_color_t));
        if (!phys) {
            free(frame); free(prog);
            s_running = false; s_task = NULL; vTaskDelete(NULL);
            return;
        }
    }

    plbc_runtime_t rt;
    if (plbc_runtime_init(&rt, prog, w, h) != ESP_OK) {
        ESP_LOGE(TAG, "plbc_runtime_init failed");
        free(frame); free(prog);
        s_running = false; s_task = NULL; vTaskDelete(NULL);
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_active_prog = prog;
    snprintf(s_active_name, sizeof(s_active_name), "%s", name);
    rt.base_r = s_base_r;
    rt.base_g = s_base_g;
    rt.base_b = s_base_b;
    /* Per-playback seed for stateless scripts that want a fresh look every
     * run. Masked to 24 bits so it stays exact in float32 (the VM stack is
     * f32). Different every play because esp_log_timestamp is monotonic
     * and never resets without a reboot. */
    rt.play_start_ms = esp_log_timestamp() & 0xFFFFFFu;
    /* Full-precision start time for the `time` input — per-frame elapsed
     * ms is computed as `current - play_start_full_ms`. Keeping it
     * separate from the hash-seed `play_start_ms` lets the seed stay
     * 24-bit (exact in float32) while elapsed-time tracking uses the
     * full 32-bit range. */
    rt.play_start_full_ms = esp_log_timestamp();
    if (s_start_clocked) {   /* a timed scene gives the effect's clock and seed */
        rt.play_start_ms = s_start_seed & 0xFFFFFFu;
        rt.play_start_full_ms = s_clock_base;   /* as asked, not as loaded */
    } else if (!s_clock_pending) {
        s_clock_base = rt.play_start_full_ms;
    }
    rt.now_ms = 0;
    if (s_pending_params) {
        plbc_apply_params_json(prog, s_pending_params, strlen(s_pending_params));
        free(s_pending_params);
        s_pending_params = NULL;
    }
    xSemaphoreGive(s_lock);

    int fps = s_fps;
    TickType_t period = pdMS_TO_TICKS(1000 / (fps > 0 ? fps : 10));
    if (period == 0) period = 1;
    TickType_t last_wake = xTaskGetTickCount();
    uint32_t frame_idx = 0;
    int trap_count = 0;
    const int TRAP_LIMIT = 3;

    while (s_running) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_clock_pending) {
            s_clock_pending = false;
            rt.play_start_ms = s_clock_seed & 0xFFFFFFu;
            rt.play_start_full_ms = s_clock_base;   /* as asked, not as of this frame */
        }
        xSemaphoreGive(s_lock);
        rt.frame_idx = frame_idx;
        /* Snapshot wall-clock-elapsed-ms once per frame — all pixels see
         * the same `time` value, animations are smooth even if fps shifts. */
        rt.now_ms = esp_log_timestamp() - rt.play_start_full_ms;
        /* Refresh base color in case /api/color was called mid-playback. */
        rt.base_r = s_base_r;
        rt.base_g = s_base_g;
        rt.base_b = s_base_b;

        bool frame_ok = true;
        for (int i = 0; i < total; i++) {
            uint8_t r = 0, g = 0, b = 0;
            esp_err_t er = plbc_run_pixel(prog, &rt, i, &r, &g, &b);
            if (er != ESP_OK) {
                frame_ok = false;
                snprintf(s_last_err, sizeof(s_last_err),
                         "vm trap at pixel %d frame %u", i, (unsigned)frame_idx);
                ESP_LOGW(TAG, "%s", s_last_err);
                break;
            }
            frame[i].r = r; frame[i].g = g; frame[i].b = b;
        }

        if (frame_ok) {
            if (is_wormhole) {
                /* Tile the render buffer onto the physical strip — the SAME
                 * wormhole_expand() the WebSocket stream path uses. */
                wormhole_expand(frame, total, phys, wh_rings, wh_mirror);
                led_control_set_all_transient(phys, phys_total);
            } else if (is_cube) {
                /* Cube renders the full chain directly — script controls every
                 * face via idx (face = idx/64 per the form prompt). */
                led_control_set_all_transient(frame, total);
            } else {
                led_control_set_logical(frame, w, h);
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            fps_tick(esp_log_timestamp());
            xSemaphoreGive(s_lock);
        } else if (++trap_count >= TRAP_LIMIT) {
            ESP_LOGE(TAG, "Too many traps — stopping playback");
            break;
        }

        frame_idx++;
        vTaskDelayUntil(&last_wake, period);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_active_prog = NULL;
    s_active_name[0] = 0;
    xSemaphoreGive(s_lock);

    plbc_runtime_free(&rt);
    free(frame);
    free(phys);
    free(prog);
    ESP_LOGI(TAG, "Player task stopped");
    s_running = false;
    s_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t js_player_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    return s_lock ? ESP_OK : ESP_ERR_NO_MEM;
}

/* ------------------------------------------------------------------------
 * Validate — compiles to a throwaway program. Stateless; safe regardless
 * of whether a player is currently running (the VM has no shared state
 * between compile and run).
 * ------------------------------------------------------------------------ */

esp_err_t js_player_validate(const char *source, const char **err_out)
{
    if (!source) {
        if (err_out) *err_out = "empty source";
        return ESP_ERR_INVALID_ARG;
    }
    plbc_program_t *tmp = (plbc_program_t *)calloc(1, sizeof(*tmp));
    if (!tmp) {
        if (err_out) *err_out = "out of memory";
        return ESP_ERR_NO_MEM;
    }
    esp_err_t r = plbc_compile(source, strlen(source), tmp,
                               s_last_err, sizeof(s_last_err));
    free(tmp);
    if (r != ESP_OK) {
        if (err_out) *err_out = s_last_err;
        return ESP_FAIL;
    }
    if (err_out) *err_out = NULL;
    return ESP_OK;
}

static esp_err_t start_task(int fps, bool clocked, uint32_t elapsed_ms, uint32_t seed,
                            const char *params_json)
{
    uint32_t called = esp_log_timestamp();   /* elapsed_ms is the clock now, not once the old task has gone */
    js_player_stop();
    /* Never a second player task: the old one still reads s_current_name and
     * the shared state. It has been told to stop and goes on its own; until
     * then the start fails and the caller keeps what it had. */
    if (s_task != NULL) return ESP_ERR_TIMEOUT;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_fps = fps > 0 ? fps : JS_DEFAULT_FPS;
    fps_reset();
    s_start_clocked = clocked;
    s_start_seed = seed;
    s_clock_base = called - (clocked ? elapsed_ms : 0);   /* not clocked: until the task sets it */
    s_clock_pending = false;
    free(s_pending_params);
    s_pending_params = params_json ? strdup(params_json) : NULL;
    s_running = true;
    xSemaphoreGive(s_lock);

    if (xTaskCreatePinnedToCore(player_task, "js_player", JS_TASK_STACK_SIZE,
                                NULL, JS_TASK_PRIORITY, &s_task, PLAIIIN_RENDER_CORE) != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t js_player_start(const char *source, int fps)
{
    /* The `source` arg is the script *name* in the PLBC era — we already
     * have the bytecode in storage. Phase 22's start(source, fps) interface
     * stays so callers in js_api.c don't change shape, but we ignore the
     * raw source body and look up s_current_name's .bc instead. The caller
     * (js_api_play) is expected to set_current_name before invoking start. */
    (void) source;
    js_player_stop();
    if (s_task != NULL) return ESP_ERR_TIMEOUT;   /* see start_task */
    if (!led_control_is_on()) led_control_enable();
    return start_task(fps, false, 0, 0, NULL);
}

esp_err_t js_player_start_at(int fps, uint32_t elapsed_ms, uint32_t seed, const char *params_json)
{
    return start_task(fps, true, elapsed_ms, seed, params_json);
}

void js_player_set_clock(uint32_t elapsed_ms, uint32_t seed)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_clock_seed = seed;
    s_clock_pending = true;
    s_clock_base = esp_log_timestamp() - elapsed_ms;   /* the next frame takes it */
    xSemaphoreGive(s_lock);
}

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
bool js_player_clock_ms(uint32_t *ms)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool running = s_running;
    if (running) *ms = esp_log_timestamp() - s_clock_base;
    xSemaphoreGive(s_lock);
    return running;
}
#endif

void js_player_apply_params_live(const char *json)
{
    if (!json) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active_prog) {
        plbc_apply_params_json(s_active_prog, json, strlen(json));
    } else if (s_running) {   /* still loading: applied right after the load */
        free(s_pending_params);
        s_pending_params = strdup(json);
    }
    xSemaphoreGive(s_lock);
}

bool js_player_param_is_switch(const char *name)
{
    bool sw = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active_prog) {
        for (int i = 0; i < s_active_prog->n_params; i++)
            if (strcmp(s_active_prog->params[i].name, name) == 0)
                sw = s_active_prog->params[i].type == PLBC_PARAM_SWITCH;
    }
    xSemaphoreGive(s_lock);
    return sw;
}

void js_player_stop(void)
{
    /* Also waits for a task an earlier stop already gave up on (s_task is
     * cleared only by the task itself, as its last step). */
    s_running = false;
    for (int i = 0; i < 50 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

bool js_player_is_running(void)
{
    return s_running;
}

const char *js_player_current_name(void)
{
    return s_current_name[0] ? s_current_name : NULL;
}

void js_player_set_current_name(const char *name)
{
    if (!name) { s_current_name[0] = 0; return; }
    snprintf(s_current_name, sizeof(s_current_name), "%s", name);
}

int js_player_apply_params_json(const char *name, const char *json, size_t len)
{
    if (!name || !json) return 0;
    /* Only into the program loaded from that effect. While another effect is
     * being started, s_current_name is already the new one and the program
     * still the old one: tune values for the new effect, arriving then from
     * a swarm member, went into the old program wherever a tune name matched,
     * and the old program was written into the new effect's file. */
    uint8_t *buf = NULL;
    int n = 0, updated = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active_prog && strcmp(s_active_name, name) == 0) {
        updated = plbc_apply_params_json(s_active_prog, json, len);
        /* Copied out under the lock: the task frees the program when it ends. */
        if (updated > 0 && (buf = (uint8_t *)malloc(8192)) != NULL) {
            n = plbc_serialize(s_active_prog, buf, 8192);
        }
    }
    xSemaphoreGive(s_lock);
    /* Persisted outside the lock, so the render loop doesn't wait for the
     * flash write. */
    if (n > 0) js_storage_write_bc(name, buf, (size_t)n);
    free(buf);
    return updated;
}

int js_player_dump_params_json(char *out, size_t max_len)
{
    if (!out || max_len == 0) return 0;
    int n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active_prog) {
        n = plbc_params_to_json(s_active_prog, out, max_len);
    } else {
        /* Player idle — load the .bc from storage just for the schema. */
        void *buf = NULL; size_t buf_len = 0;
        if (s_current_name[0] && js_storage_read_bc(s_current_name, &buf, &buf_len) == ESP_OK) {
            plbc_program_t *p = (plbc_program_t *)calloc(1, sizeof(*p));
            if (p && plbc_load(buf, buf_len, p, NULL, 0) == ESP_OK) {
                n = plbc_params_to_json(p, out, max_len);
            }
            free(p);
            free(buf);
        }
    }
    xSemaphoreGive(s_lock);
    return n > 0 ? n : 0;
}

void js_player_set_base_color(uint8_t r, uint8_t g, uint8_t b)
{
    s_base_r = r;
    s_base_g = g;
    s_base_b = b;
}

void js_player_get_base_color(uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (r) *r = s_base_r;
    if (g) *g = s_base_g;
    if (b) *b = s_base_b;
}

/* ------------------------------------------------------------------------
 * Diagnostic C-bench mode (Phase 22 — unchanged). Runs a pure-C render
 * loop with no VM involvement.
 * ------------------------------------------------------------------------ */

static void c_bench_fill_solid(led_color_t *buf, int total, uint32_t frame_idx)
{
    (void) frame_idx;
    uint8_t r = s_base_r, g = s_base_g, b = s_base_b;
    for (int i = 0; i < total; i++) { buf[i].r = r; buf[i].g = g; buf[i].b = b; }
}

static void c_bench_fade(led_color_t *buf, int total, uint32_t frame_idx)
{
    double dt = 1000.0 / 10.0;
    double now = (double)frame_idx * dt;
    double fi = 400.0, hd = 200.0, fo = 800.0, density = 0.75;
    double active = fi + hd + fo;
    double cycle = active / density;
    double holdEnd = fi + hd;
    for (int i = 0; i < total; i++) {
        double prod = (double)i * 2654435761.0;
        double offset = fmod(prod, cycle);
        double t = fmod(now + offset, cycle);
        if (t < 0) t += cycle;
        double bright = 0;
        if (t < fi) bright = t / fi;
        else if (t < holdEnd) bright = 1.0;
        else if (t < active) bright = 1.0 - (t - holdEnd) / fo;
        if (bright < 0) bright = 0; else if (bright > 1) bright = 1;
        buf[i].r = (uint8_t)(s_base_r * bright);
        buf[i].g = (uint8_t)(s_base_g * bright);
        buf[i].b = (uint8_t)(s_base_b * bright);
    }
}

static void c_bench_task(void *arg)
{
    int mode = (int)(intptr_t)arg;
    int w, h;
    get_grid(&w, &h);
    int total = w * h;
    if (total > RENDER_MAX_PIXELS) total = RENDER_MAX_PIXELS;
    led_color_t *frame = (led_color_t *)calloc(total, sizeof(led_color_t));
    if (!frame) { s_running = false; s_task = NULL; vTaskDelete(NULL); return; }
    int fps = s_fps;
    TickType_t period = pdMS_TO_TICKS(1000 / (fps > 0 ? fps : 10));
    if (period == 0) period = 1;
    TickType_t last_wake = xTaskGetTickCount();
    uint32_t frame_idx = 0;
    while (s_running) {
        if (mode == 0) c_bench_fill_solid(frame, total, frame_idx);
        else           c_bench_fade(frame, total, frame_idx);
        led_control_set_logical(frame, w, h);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        fps_tick(esp_log_timestamp());
        xSemaphoreGive(s_lock);
        frame_idx++;
        vTaskDelayUntil(&last_wake, period);
    }
    free(frame);
    s_running = false; s_task = NULL; vTaskDelete(NULL);
}

esp_err_t js_player_start_cbench(int mode, int fps)
{
    js_player_stop();
    if (s_task != NULL) return ESP_ERR_TIMEOUT;   /* see start_task */
    if (!led_control_is_on()) led_control_enable();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_fps = fps > 0 ? fps : JS_DEFAULT_FPS;
    fps_reset();
    s_running = true;
    xSemaphoreGive(s_lock);
    snprintf(s_current_name, sizeof(s_current_name), "__cbench_%d", mode);
    if (xTaskCreatePinnedToCore(c_bench_task, "c_bench", 8192,
                                (void *)(intptr_t)mode,
                                JS_TASK_PRIORITY, &s_task, PLAIIIN_RENDER_CORE) != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
