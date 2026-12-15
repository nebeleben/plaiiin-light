// The player of timed scenes (see scene_run.h and timeline.h for the rule).
//
// One task. It wakes after tl_next_wake_ms, works out the look for the
// present position (tl_eval) and puts up only what differs from what it put
// up last, through quiet paths: nothing is saved, nothing is announced to the
// swarm, and an effect it starts never switches an off lamp on. The look is
// saved as the lamp's lasting state only at the start (the start look) and
// when the run ends (the look the lamp shows then).
//
// Locking: s_lock guards the run and everything the player puts up. A step
// holds it from working out the look to the last LED write and releases it
// before MQTT is published (the MQTT task may itself be waiting in
// scene_run_user_change) or the task sleeps. scene_run_user_change takes the
// same lock and ends the run, so once it returns no later step applies
// anything. Nothing called under the lock goes through a manual entry point
// or waits for a task that could be waiting for the lock.
#include "scene_run.h"

#ifdef CONFIG_PLAIIIN_TIMED_SCENES

#include "scene_api.h"
#include "scene_store.h"
#include "light_api.h"
#include "js_api.h"
#include "js_player.h"
#include "js_storage.h"
#include "hardcoded_effects.h"
#include "image_store.h"
#include "frame_store.h"
#include "led_control.h"
#include "config_store.h"
#include "ws_server.h"
#include "plaiiin_mqtt.h"
#include "pairing.h"
#include "time_sync.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

static const char *TAG = "scene_run";

// Measured: at most 2228 bytes used (effect, tune, mode and power cues, saves
// at a run's end); the rest is margin.
#define TASK_STACK      3584
#define TASK_PRIORITY   4
#define CLOCK_SLACK_MS  50      // a running effect's clock this far off is set again
#define MAX_WAIT_MS     1000    // the longest the player sleeps while a run plays
#define TUNE_EPSILON    1e-4f

volatile uint32_t scene_run_nvs_writes, scene_run_file_writes;

typedef struct {               // what the player put up last
    tl_look_t look;            // content, colour, brightness, power, tunes (as applied)
    bool lit;                  // the lamp was on at the last step
    bool content_up;           // the content shows (not while the lamp is off)
    int16_t cue;               // content_cue of the effect's clock
    int64_t origin_ms;         // lamp timer at the effect's time 0
    bool gliding;
} applied_t;

static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_started;      // given by the player after a new run's first step
static bool s_first;                     // a new run's first step is due
static volatile bool s_active;
static char s_name[SCENE_MAX_NAME + 1];
static tl_doc_t *s_doc;                  // owned by the run
static bool s_clock;                     // positions from the wall clock (a loop, lamp has the time)
static int64_t s_start_ms;               // lamp timer at the start (without the clock)
// The run's working state: allocated with the run and freed when it ends, so
// the player holds this memory only while a run plays.
typedef struct {
    tl_state_t st;                       // the look at the present position
    applied_t ap;                        // what the player put up last
    tl_look_t base;                      // what the lamp showed when a run-once scene began
    tl_param_t vals[TL_MAX_PARAMS];      // tunes being applied
    char json[1024];                     // tunes as JSON
} run_state_t;
static run_state_t *s_run;
static tl_content_t s_missing_kind;      // content found missing, logged once
static char s_missing[TL_NAME_CAP];

static int64_t timer_ms(void) { return esp_timer_get_time() / 1000; }

static int64_t wall_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static tl_pos_t position(void)
{
    return s_clock ? tl_position(s_doc, true, wall_ms(), 0)
                   : tl_position(s_doc, false, timer_ms(), s_start_ms);
}

// Seed of an effect started by the timeline: from the scene and the cue that
// started it, so lamps entering the same timeline show the same animation.
static uint32_t seed_for(int16_t cue)
{
    uint32_t h = 2166136261u;   // FNV-1a
    for (const char *p = s_name; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    h = (h ^ (uint8_t)(cue & 0xFF)) * 16777619u;
    h = (h ^ (uint8_t)((uint16_t)cue >> 8)) * 16777619u;
    return h & 0xFFFFFFu;
}

static bool effect_exists(const char *name)
{
    return hardcoded_effect_find(name) || js_storage_bc_exists(name);
}

// {"name":value,...} into s_run->json; false if it does not fit.
static bool params_json(const tl_param_t *p, int n)
{
    size_t off = (size_t)snprintf(s_run->json, sizeof(s_run->json), "{");
    for (int i = 0; i < n && off < sizeof(s_run->json); i++)
        off += (size_t)snprintf(s_run->json + off, sizeof(s_run->json) - off, "%s\"%s\":%g",
                                i ? "," : "", p[i].name, (double)p[i].value);
    if (off + 2 > sizeof(s_run->json)) return false;
    memcpy(s_run->json + off, "}", 2);
    return true;
}

static bool missing(tl_content_t kind, const char *name)
{
    return s_missing_kind == kind && strcmp(s_missing, name) == 0;
}

static void note_missing(tl_content_t kind, const char *name)
{
    s_missing_kind = kind;
    snprintf(s_missing, sizeof(s_missing), "%s", name);
    ESP_LOGW(TAG, "'%s': %s '%s' is not on the lamp, skipped", s_name,
             kind == TL_SCRIPT ? "effect" : "image", name);
}

// 0 when the look's effect or image is on the lamp (or it has none), else the
// HTTP status a plain scene answers with.
static int check_content(const tl_look_t *l, const char **why)
{
    if (l->content == TL_SCRIPT && !effect_exists(l->script)) { *why = "no such script"; return 404; }
    if (l->content != TL_IMAGE) return 0;
    int w = 0, h = 0; uint8_t *buf = NULL; size_t len = 0;
    if (image_store_load(l->image, &w, &h, &buf, &len) != ESP_OK) { *why = "no such image"; return 404; }
    free(buf);
    if (w != led_control_get_logical_w() || h != led_control_get_logical_h()) {
        *why = "image geometry mismatch";
        return 400;
    }
    return 0;
}

// ---------- lasting state ---------------------------------------------------

static bool save_image(const char *name)
{
    int w = 0, h = 0; uint8_t *buf = NULL; size_t len = 0;
    if (image_store_load(name, &w, &h, &buf, &len) != ESP_OK) return false;
    bool ok = w == led_control_get_logical_w() && h == led_control_get_logical_h()
              && frame_store_save(w, h, buf, len) == ESP_OK;
    free(buf);
    return ok;
}

// The look as the lamp's lasting state (what a reboot shows), announced nowhere.
static void save_look(const tl_look_t *l)
{
    if (l->content == TL_SCRIPT && effect_exists(l->script)) {
        config_store_set_str(CONFIG_KEY_LAMP_MODE, "js");
        config_store_set_str(CONFIG_KEY_CURRENT_JS, l->script);
        if (l->n_params > 0 && params_json(l->params, l->n_params)) js_api_save_params(l->script, s_run->json);
    } else if (l->content == TL_IMAGE && save_image(l->image)) {
        config_store_set_str(CONFIG_KEY_LAMP_MODE, "frame");
        config_store_set_str(CONFIG_KEY_CUR_IMAGE, l->image);
    } else if (l->content == TL_API) {
        config_store_set_str(CONFIG_KEY_LAMP_MODE, "api");
    }
    if (l->has_color) light_api_persist_color(l->color[0], l->color[1], l->color[2]);
    if (l->has_brightness) led_control_save_brightness(l->brightness);
    if (l->has_on) light_api_persist_power(l->on);
}

// Under s_lock: the run is over; the look the lamp shows stays and is saved.
static void end_run(void)
{
    save_look(&s_run->ap.look);
    light_api_set_live_mode(NULL);
    free(s_doc);
    s_doc = NULL;
    free(s_run);
    s_run = NULL;
    s_active = false;
}

// ---------- putting the look up ---------------------------------------------

static void paint_solid(void)
{
    int n = led_control_get_count();
    led_color_t *px = calloc(n > 0 ? n : 1, sizeof(*px));
    if (!px) return;
    uint8_t r, g, b;
    js_player_get_base_color(&r, &g, &b);
    for (int i = 0; i < n; i++) { px[i].r = r; px[i].g = g; px[i].b = b; }
    led_control_set_all_transient(px, n);   // not set_all: that saves the colour
    free(px);
}

// Shows a saved image without making it the lamp's frame. false: not on the lamp.
static bool show_image(const char *name, bool lit)
{
    int w = 0, h = 0; uint8_t *buf = NULL; size_t len = 0;
    if (image_store_load(name, &w, &h, &buf, &len) != ESP_OK) return false;
    bool fits = w == led_control_get_logical_w() && h == led_control_get_logical_h();
    if (fits) {
        js_api_halt();
        if (lit) led_control_set_logical((const led_color_t *)buf, w, h);
    }
    free(buf);
    return fits;
}

static bool effect_running(const char *name)
{
    const char *cur = js_api_current_name();
    return js_api_is_running() && cur && strcmp(cur, name) == 0;
}

// The lamp shows a solid colour: content the run put up in api mode, or, while
// the run has put no content up, the lamp's own mode is api.
static bool shows_colour(bool lit)
{
    if (!lit) return false;
    if (s_run->ap.look.content == TL_API) return s_run->ap.content_up;
    if (s_run->ap.look.content != TL_KEEP) return false;
    char mode[16];
    light_api_get_persistent_mode(mode, sizeof(mode));
    return strcmp(mode, "api") == 0 && ws_server_get_mode() != LAMP_MODE_STREAM;
}

// Switched on while the look keeps the content: what showed comes back, the
// way a plain power-on brings it back, without its writes and announcements.
static void resume_content(void)
{
    char mode[16];
    switch (s_run->ap.look.content) {
    case TL_SCRIPT:   // put up by an earlier cue: again on its clock, with its tunes
        if (!effect_running(s_run->ap.look.script)) {
            const char *pj = s_run->ap.look.n_params && params_json(s_run->ap.look.params, s_run->ap.look.n_params) ? s_run->json : NULL;
            js_api_start_at(s_run->ap.look.script, (uint32_t)(timer_ms() - s_run->ap.origin_ms), seed_for(s_run->ap.cue), pj);
        }
        break;
    case TL_IMAGE:
        show_image(s_run->ap.look.image, true);
        break;
    case TL_API:
        paint_solid();
        break;
    default:          // the lamp's own content
        light_api_get_persistent_mode(mode, sizeof(mode));
        if (ws_server_get_mode() == LAMP_MODE_STREAM) break;
        if (strcmp(mode, "js") == 0) {
            char name[TL_NAME_CAP] = {0};
            config_get_str_or(CONFIG_KEY_CURRENT_JS, name, sizeof(name), "");
            if (name[0] && !effect_running(name))
                js_api_start_at(name, 0, esp_log_timestamp() & 0xFFFFFFu, NULL);
        } else if (strcmp(mode, "frame") == 0) {
            frame_store_display();
        } else if (s_run->ap.look.has_color) {
            paint_solid();   // the run's colour (the lamp may have changed it while dark)
        }
        break;
    }
    s_run->ap.content_up = true;
}

// The tunes of the look into s_run->vals (a switch at its target, never in between).
// True when they differ from what was applied.
static bool tunes(const tl_state_t *st)
{
    bool changed = st->n_params != s_run->ap.look.n_params;
    for (int i = 0; i < st->n_params; i++) {
        const tl_param_out_t *p = &st->params[i];
        memcpy(s_run->vals[i].name, p->name, sizeof(s_run->vals[i].name));
        s_run->vals[i].value = js_api_param_is_switch(st->script, p->name) ? p->target : p->value;
        const tl_param_t *a = &s_run->ap.look.params[i];
        if (!changed && (strcmp(a->name, p->name) != 0 || fabsf(a->value - s_run->vals[i].value) > TUNE_EPSILON))
            changed = true;
    }
    return changed;
}

static void record_tunes(int n)
{
    memcpy(s_run->ap.look.params, s_run->vals, sizeof(s_run->vals[0]) * n);
    s_run->ap.look.n_params = (uint8_t)n;
}

// Puts the look's content up. True at a cut (the content changed).
static bool put_content(const tl_state_t *st, bool lit)
{
    const char *name = st->content == TL_IMAGE ? st->image : st->script;
    if (st->content != TL_API && missing(st->content, name)) return false;
    bool same = s_run->ap.look.content == st->content &&
                (st->content == TL_API || strcmp(st->content == TL_IMAGE ? s_run->ap.look.image : s_run->ap.look.script, name) == 0);
    int64_t origin = timer_ms() - st->content_since_ms;
    bool started = false;

    if (st->content == TL_SCRIPT) {
        if (effect_running(name)) {
            // A cue naming the running effect does not restart it; the
            // timeline still owns its clock (unless it is the lamp's own).
            if (st->content_cue != TL_CUE_BASE &&
                (!same || s_run->ap.cue != st->content_cue || llabs(origin - s_run->ap.origin_ms) > CLOCK_SLACK_MS)) {
                js_api_set_clock((uint32_t)st->content_since_ms, seed_for(st->content_cue));
                s_run->ap.origin_ms = origin;
            }
            s_run->ap.content_up = true;
        } else if (!lit) {
            if (!same && !effect_exists(name)) { note_missing(TL_SCRIPT, name); return false; }
            s_run->ap.content_up = false;   // starts when the lamp is switched on
        } else {
            int n = st->n_params;
            tunes(st);
            const char *pj = n > 0 && params_json(s_run->vals, n) ? s_run->json : NULL;
            if (js_api_start_at(name, (uint32_t)st->content_since_ms, seed_for(st->content_cue), pj) != ESP_OK) {
                note_missing(TL_SCRIPT, name);
                return false;
            }
            record_tunes(pj ? n : 0);
            started = true;
            s_run->ap.content_up = true;
            s_run->ap.origin_ms = origin;
        }
        light_api_set_live_mode("js");
    } else if (st->content == TL_IMAGE) {
        if (same && (s_run->ap.content_up || !lit)) return false;
        if (!show_image(name, lit)) { note_missing(TL_IMAGE, name); return false; }
        s_run->ap.content_up = lit;
        light_api_set_live_mode("frame");
    } else {   // TL_API
        if (same && (s_run->ap.content_up || !lit)) return false;
        js_api_halt();
        if (lit) paint_solid();
        s_run->ap.content_up = lit;
        light_api_set_live_mode("api");
    }
    if (!same) ws_server_set_mode(LAMP_MODE_API);

    s_run->ap.look.content = st->content;
    memcpy(s_run->ap.look.script, st->script, sizeof(st->script));
    memcpy(s_run->ap.look.image, st->image, sizeof(st->image));
    if (!same && !started) s_run->ap.look.n_params = 0;
    s_run->ap.cue = st->content_cue;
    return !same;
}

// One step at position pos_ms, under s_lock. True when MQTT state should be
// published: at a cut, and when a glide has ended.
static bool step(int64_t pos_ms)
{
    tl_state_t *st = &s_run->st;
    tl_eval(s_doc, s_doc->loop_ms ? NULL : &s_run->base, pos_ms, st);
    bool cut = false, changed = false;

    if (st->has_on && (!s_run->ap.look.has_on || s_run->ap.look.on != st->on)) {
        if (led_control_is_on() != st->on) led_control_power(st->on);
        s_run->ap.look.has_on = true;
        s_run->ap.look.on = st->on;
        cut = true;
    }
    bool lit = led_control_is_on();
    bool switched_on = lit && !s_run->ap.lit;
    if (switched_on) s_run->ap.content_up = false;   // put the content up again
    s_run->ap.lit = lit;

    if (st->has_brightness && (!s_run->ap.look.has_brightness || s_run->ap.look.brightness != st->brightness)) {
        led_control_set_brightness_live(st->brightness);
        s_run->ap.look.has_brightness = true;
        s_run->ap.look.brightness = st->brightness;
        changed = true;
    }
    if (st->has_color && (!s_run->ap.look.has_color || memcmp(s_run->ap.look.color, st->color, 3) != 0)) {
        js_player_set_base_color(st->color[0], st->color[1], st->color[2]);
        memcpy(s_run->ap.look.color, st->color, 3);
        s_run->ap.look.has_color = true;
        if (shows_colour(lit)) paint_solid();
        changed = true;
    }
    // Content after colour and brightness: what it puts up shows them at once.
    if (st->content != TL_KEEP) {
        if (put_content(st, lit)) cut = true;
    } else if (switched_on) {
        resume_content();
    }
    if (st->content == TL_SCRIPT && s_run->ap.look.content == TL_SCRIPT && s_run->ap.content_up &&
        strcmp(s_run->ap.look.script, st->script) == 0 && tunes(st) && params_json(s_run->vals, st->n_params)) {
        js_api_params_live(st->script, s_run->json);
        record_tunes(st->n_params);
        changed = true;
    }

    bool publish = cut || (!st->gliding && (changed || s_run->ap.gliding));
    s_run->ap.gliding = st->gliding;
    return publish;
}

// Under s_lock: a step at the present position; ends a run-once scene at its
// end. *next_ms: when to step again.
static bool run_step(int32_t *next_ms)
{
    tl_pos_t p = position();
    bool publish = step(p.pos_ms);
    if (p.ended) {
        end_run();
        scene_api_set_current(s_name);   // stays current under the signature rule
        ESP_LOGI(TAG, "'%s' reached its end", s_name);
        return true;
    }
    // The next event after the position just applied, timed from where the
    // timeline is now that the step is done: a slow cut does not push later
    // cues back, and a step that lands just before a cue does not skip it.
    // At least 1 ms (past a run-once end the next step ends the run at once);
    // at most a second, so a step is never far off.
    int32_t ahead = tl_next_wake_ms(s_doc, p.pos_ms);
    tl_pos_t now = position();
    int64_t spent = now.pos_ms - p.pos_ms;
    if (spent < 0 && s_doc->loop_ms > 0) spent += s_doc->loop_ms;   // the loop wrapped
    int64_t next = now.ended || ahead < 0 ? 1 : ahead - spent;
    *next_ms = (int32_t)(next < 1 ? 1 : next > MAX_WAIT_MS ? MAX_WAIT_MS : next);
    return publish;
}

static void player_task(void *arg)
{
    (void)arg;
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        bool publish = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_active) {
            int32_t next = 0;
            publish = run_step(&next);
            if (s_active) {
                wait = pdMS_TO_TICKS(next);
                if (wait == 0) wait = 1;
            }
        }
        if (s_first) {
            s_first = false;
            xSemaphoreGive(s_started);
        }
        xSemaphoreGive(s_lock);
        if (publish) mqtt_client_publish_state();
        ulTaskNotifyTake(pdTRUE, wait);
    }
}

// What the lamp shows as a run-once scene begins: a glide with nothing before
// it in the document starts from here, and a cue naming the running effect
// continues it.
static void capture_base(void)
{
    memset(&s_run->base, 0, sizeof(s_run->base));
    s_run->base.has_color = true;
    js_player_get_base_color(&s_run->base.color[0], &s_run->base.color[1], &s_run->base.color[2]);
    s_run->base.has_brightness = true;
    s_run->base.brightness = led_control_get_brightness();
    const char *cur = js_api_is_running() ? js_api_current_name() : NULL;
    if (!cur || !cur[0] || strlen(cur) >= sizeof(s_run->base.script)) return;
    s_run->base.content = TL_SCRIPT;
    strcpy(s_run->base.script, cur);
    char *pj = malloc(2048);
    if (!pj) return;
    cJSON *root = js_api_params_json(cur, pj, 2048) > 0 ? cJSON_Parse(pj) : NULL;
    free(pj);
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(root, "items")) {
        const cJSON *n = cJSON_GetObjectItem(it, "name"), *v = cJSON_GetObjectItem(it, "value");
        if (!cJSON_IsString(n) || !cJSON_IsNumber(v) || strlen(n->valuestring) >= TL_PARAM_NAME_CAP) continue;
        if (s_run->base.n_params >= TL_MAX_PARAMS) break;
        tl_param_t *p = &s_run->base.params[s_run->base.n_params++];
        strcpy(p->name, n->valuestring);
        p->value = (float)v->valuedouble;
    }
    cJSON_Delete(root);
}

// ---------- public ----------------------------------------------------------

void scene_run_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_started = xSemaphoreCreateBinary();
    if (!s_lock || !s_started ||
        xTaskCreate(player_task, "scene_run", TASK_STACK, NULL, TASK_PRIORITY, &s_task) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "player not started");
    }
}

int scene_run_start(const char *name, tl_doc_t *doc, const scene_run_opts_t *opts,
                    scene_run_info_t *info, const char **why)
{
    (void)opts;   // startAt, "on" and the brightness cap are not played yet
    if (!s_lock || !s_task) { free(doc); *why = "player not running"; return 500; }
    // The start look's content must be on the lamp, as for a plain scene (a
    // cue's missing content is skipped while playing). Refused: nothing starts.
    int st = check_content(&doc->start, why);
    if (st) { free(doc); return st; }
    time_sync_status_t ts;
    time_sync_get_status(&ts);
    info->clock = doc->loop_ms > 0 && ts.synced;
    info->power = tl_sets_power(doc) ? "scene" : "kept";
    bool loop = doc->loop_ms > 0;
    run_state_t *run = calloc(1, sizeof(*run));   // freed with the run
    if (!run) { free(doc); *why = "out of memory"; return 500; }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) end_run();
    snprintf(s_name, sizeof(s_name), "%s", name);
    s_doc = doc;
    s_run = run;
    s_clock = info->clock;
    s_start_ms = timer_ms();
    if (doc->loop_ms == 0) capture_base();
    s_run->ap.lit = led_control_is_on();
    s_missing[0] = 0;
    save_look(&doc->start);
    s_active = true;
    s_first = true;
    xSemaphoreTake(s_started, 0);   // nothing stale from an earlier start
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "playing '%s' (%s, %s)", name, info->clock ? "clock" : "own timer",
             loop ? "loop" : "once");

    // The player puts the look for the entry position up directly (entering
    // mid-timeline never shows the start look first), on its own stack; the
    // caller answers once it is up.
    xTaskNotifyGive(s_task);
    xSemaphoreTake(s_started, pdMS_TO_TICKS(2000));
    return 0;
}

void scene_run_stop(void)
{
    if (!s_active) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) end_run();
    xSemaphoreGive(s_lock);
}

void scene_run_user_change(scene_run_change_t what)
{
    if (!s_active) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active && (what == SCENE_RUN_LOOK || tl_sets_power(s_doc))) {
        ESP_LOGI(TAG, "'%s' ended by a manual change", s_name);
        end_run();
        scene_api_set_current(NULL);
    }
    xSemaphoreGive(s_lock);
}

bool scene_run_active(void)
{
    return s_active;
}

bool scene_run_name(char *out, size_t cap)
{
    if (!s_active) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_active;
    if (ok) snprintf(out, cap, "%s", s_name);
    xSemaphoreGive(s_lock);
    return ok;
}

bool scene_run_status(scene_run_status_t *out)
{
    if (!s_active) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_active;
    if (ok) {
        tl_pos_t p = position();
        out->pos_ms = (int32_t)p.pos_ms;
        out->len_ms = tl_length_ms(s_doc);
        out->loop = s_doc->loop_ms > 0;
        out->waiting = p.waiting;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

void scene_run_wake(void)
{
    if (s_task) xTaskNotifyGive(s_task);
}

// GET /api/debug/writes (admin) -> {"nvs":n,"files":n} since boot.
static esp_err_t writes_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_ADMIN) != ESP_OK) return ESP_FAIL;
    char body[64];
    snprintf(body, sizeof(body), "{\"nvs\":%lu,\"files\":%lu}",
             (unsigned long)scene_run_nvs_writes, (unsigned long)scene_run_file_writes);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, body);
    return ESP_OK;
}

esp_err_t scene_run_register(httpd_handle_t server)
{
    httpd_uri_t u = { .uri = "/api/debug/writes", .method = HTTP_GET, .handler = writes_handler };
    esp_err_t err = httpd_register_uri_handler(server, &u);
    if (err != ESP_OK) ESP_LOGE(TAG, "register /api/debug/writes failed: %s", esp_err_to_name(err));
    return err;
}

#endif
