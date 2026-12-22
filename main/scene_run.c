// The player of timed scenes (see scene_run.h and timeline.h for the rule).
//
// One task. It wakes after tl_next_wake_ms, works out the look for the
// present position (tl_eval) and puts up only what differs from what it put
// up last, through quiet paths: nothing is saved, nothing is announced to the
// swarm, and an effect it starts never switches an off lamp on. The look is
// saved as the lamp's lasting state only at the start (the start look) and
// when the run ends (the look the lamp shows then).
//
// A start ahead (startAt) is waited for on the same task: the lamp keeps its
// look until then, and a plain scene's wait ends in a normal, loud activation
// (scene_api_activate_later), made outside the lock. The run record and the
// resume at boot are in scene_run_boot.c, the helpers that save and put up
// a look in scene_run_apply.c.
//
// Locking: s_lock guards the run and everything the player puts up. A step
// holds it from working out the look to the last LED write and releases it
// before MQTT is published (the MQTT task may itself be waiting in
// scene_run_user_change) or the task sleeps. scene_run_user_change takes the
// same lock and ends the run, so once it returns no later step applies
// anything. Nothing called under the lock goes through a manual entry point
// or waits for a task that could be waiting for the lock.
#include "scene_run_priv.h"
#include "http_timed.h"

#ifdef CONFIG_PLAIIIN_TIMED_SCENES

#include "scene_api.h"
#include "scene_store.h"
#include "swarm.h"
#include "light_api.h"
#include "js_api.h"
#include "js_player.h"
#include "led_control.h"
#include "config_store.h"
#include "ws_server.h"
#include "plaiiin_mqtt.h"
#include "pairing.h"
#include "time_sync.h"
#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

static const char *TAG = "scene_run";

// Measured: at most 2396 bytes used (effect, tune, mode and power cues, saves
// at a run's end, a waiting plain scene activated with an effect and "on",
// the resume at boot; image cues, a final look with an image saved, and a
// waiting plain scene with an image stayed under 2270); the rest is margin.
#define TASK_STACK      3584
#define TASK_PRIORITY   4
#define MAX_WAIT_MS     1000    // the longest the player sleeps while a run plays

volatile uint32_t scene_run_nvs_writes, scene_run_file_writes;

static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_started;      // given by the player after a new run's first step
static bool s_first;                     // a new run's first step is due
static volatile bool s_active;
static char s_name[SCENE_MAX_NAME + 1];
static tl_doc_t *s_doc;                  // owned by the run (NULL for a plain scene's wait)
static bool s_wall;                      // positions from the wall clock (the lamp has the time)
static int64_t s_start_ms;               // the start: unix ms (s_wall) or lamp timer
static bool s_begun;                     // the start is reached and the start look saved
static bool s_resume;                    // resumed at boot: the start look is not saved again
static bool s_recorded;                  // the run record is in NVS
static bool s_plain, s_plain_power;      // waiting for a plain scene's startAt; it sets power
static bool s_on;                        // switch the lamp on at the start ("on": true)
static bool s_wait_lit;                  // the lamp was on at the last step while waiting
static uint8_t s_cap = 255;              // brightness cap of the run (255 = none)
static int64_t s_clock_checked_ms;       // a loop without the clock last looked for it
static run_state_t *s_run;

static int64_t wall_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static bool has_clock(void)
{
    time_sync_status_t ts;
    time_sync_get_status(&ts);
    return ts.synced;
}

// ms until the start; > 0 while waiting for startAt.
static int64_t until_start(void)
{
    return s_begun ? 0 : s_start_ms - (s_wall ? wall_ms() : sr_timer_ms());
}

// Run-once: now - start. Loop: unix time mod loop with the clock, else now - start.
static tl_pos_t position(void)
{
    if (until_start() > 0) return (tl_pos_t){ 0, true, false };
    tl_pos_t p = s_wall ? tl_position(s_doc, true, wall_ms(), s_start_ms)
                        : tl_position(s_doc, false, sr_timer_ms(), s_start_ms);
    p.waiting = false;   // begun: a clock stepped back a little does not wait again
    return p;
}

// Under s_lock: the run (or a plain scene's wait) is over; the look the lamp
// shows stays and is saved, the run record goes.
static void end_run(void)
{
    if (s_run) sr_save_look(s_run, &s_run->ap.look, s_cap);
    if (s_recorded) scene_run_record_clear();
    s_recorded = false;
    light_api_set_live_mode(NULL);
    free(s_doc);
    s_doc = NULL;
    free(s_run);
    s_run = NULL;
    s_plain = false;
    s_active = false;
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

// One step at position pos_ms, under s_lock; at_ms is the lamp timer when
// that position was taken (an effect put up gets its clock from there, not
// from when the step reaches it). True when MQTT state should be published:
// at a cut, and when a glide has ended.
static bool step(int64_t pos_ms, int64_t at_ms)
{
    tl_state_t *st = &s_run->st;
    tl_eval(s_doc, s_doc->loop_ms ? NULL : &s_run->base, pos_ms, st);
    if (st->brightness > s_cap) st->brightness = s_cap;   // the AI key's cap of the activation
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
        if (shows_colour(lit)) sr_paint_solid();
        changed = true;
    }
    // Content after colour and brightness: what it puts up shows them at once.
    if (st->content != TL_KEEP) {
        if (sr_put_content(s_run, st, lit, s_name, at_ms)) cut = true;
    } else if (switched_on) {
        sr_resume_content(s_run, s_name);
    }
    if (st->content == TL_SCRIPT && s_run->ap.look.content == TL_SCRIPT && s_run->ap.content_up &&
        strcmp(s_run->ap.look.script, st->script) == 0 && sr_tunes(s_run, st) && sr_params_json(s_run, s_run->vals, st->n_params)) {
        js_api_params_live(st->script, s_run->json);
        sr_record_tunes(s_run, st->n_params);
        changed = true;
    }

    bool publish = cut || (!st->gliding && (changed || s_run->ap.gliding));
    s_run->ap.gliding = st->gliding;
    return publish;
}

static void capture_base(void);

// Under s_lock: true while the start is ahead. The lamp keeps its own look
// and power works on it as without a run (quietly: power-on brings the
// lamp's own content back). *next_ms aims at the start, at most a second.
static bool waiting(int32_t *next_ms)
{
    int64_t left = until_start();
    if (left <= 0) return false;
    bool lit = led_control_is_on();
    if (lit && !s_wait_lit) sr_resume_own_content();
    s_wait_lit = lit;
    *next_ms = (int32_t)(left > MAX_WAIT_MS ? MAX_WAIT_MS : left);
    return true;
}

// Under s_lock: a loop started without the clock moves to the clock position
// once the clock is there (looked for once a second: run_step wakes for it).
static void follow_clock(void)
{
    if (s_wall || s_doc->loop_ms == 0 || sr_timer_ms() - s_clock_checked_ms < MAX_WAIT_MS) return;
    s_clock_checked_ms = sr_timer_ms();
    if (!has_clock()) return;
    s_wall = true;
    s_start_ms = wall_ms();
    ESP_LOGI(TAG, "'%s' follows the clock now", s_name);
}

// Under s_lock, at the start, before the first step: a run-once scene notes
// what the lamp shows (a glide with nothing before it starts from there).
static void begin(void)
{
    if (!s_resume && s_doc->loop_ms == 0) capture_base();
    s_run->ap.lit = led_control_is_on();
    s_begun = true;
}

// Under s_lock, right after the first step: the start look becomes the lamp's
// lasting state and the run record is written (not again on a resume; a run
// that only waited leaves no record). After the step, so what is seen at the
// start time does not wait for the writes, which take a different time on
// every lamp.
static void save_start(void)
{
    if (s_resume) return;
    sr_save_look(s_run, &s_doc->start, s_cap);
    scene_run_record_save(s_name, s_cap);   // one write; end_run erases it
    s_recorded = true;
    // Saving a built-in effect's tunes also sets them live: the tunes the
    // step put up (the look at the entry position) go back.
    applied_t *ap = &s_run->ap;
    if (ap->look.content == TL_SCRIPT && ap->content_up && ap->look.n_params > 0 &&
        sr_params_json(s_run, ap->look.params, ap->look.n_params))
        js_api_params_live(ap->look.script, s_run->json);
}

// Under s_lock: a step at the present position; ends a run-once scene at its
// end. *next_ms: when to step again.
static bool run_step(int32_t *next_ms)
{
    follow_clock();
    bool first = !s_begun;
    if (first) begin();
    tl_pos_t p = position();
    int64_t at = sr_timer_ms();
    bool publish = step(p.pos_ms, at);
    if (s_on) {   // "on": true, once the look is in place; announced to no one but MQTT
        s_on = false;
        if (!led_control_is_on()) led_control_power(true);
        light_api_persist_power(true);
        step(p.pos_ms, at);   // the content goes up now that the lamp is lit
        publish = true;
    }
    if (first) save_start();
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
    // A loop without the clock wakes when its next look for the clock is due:
    // a step that came early (a cue, the wrap) skips the look, and the step
    // after it could otherwise be a second later, ~2 s after the clock came.
    if (!s_wall && s_doc->loop_ms > 0) {
        int64_t look = s_clock_checked_ms + MAX_WAIT_MS - sr_timer_ms();
        if (look < next) next = look;
    }
    *next_ms = (int32_t)(next < 1 ? 1 : next > MAX_WAIT_MS ? MAX_WAIT_MS : next);
    return publish;
}

static void player_task(void *arg)
{
    (void)arg;
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        bool publish = false, plain = false, on = false;
        char name[SCENE_MAX_NAME + 1];
        uint8_t cap = 255;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_active) {
            int32_t next = 0;
            if (waiting(&next)) {
            } else if (s_plain) {   // its start: activated below, outside the lock
                memcpy(name, s_name, sizeof(name));
                cap = s_cap;
                on = s_on;
                end_run();
                plain = true;
            } else {
                publish = run_step(&next);
            }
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
        // A plain scene is applied the loud way (saved, announced) as when
        // activated at once; its setters end nothing, no run is active.
        if (plain) scene_api_activate_later(name, cap, on);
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

static uint8_t cap_of(const scene_run_opts_t *opts)
{
    return opts->brightness_cap >= 0 && opts->brightness_cap < 255 ? (uint8_t)opts->brightness_cap : 255;
}

// Takes doc. wall: positions from the clock; start: unix ms (wall) or lamp
// timer. resume: at boot, nothing is saved or recorded again.
static int begin_run(const char *name, tl_doc_t *doc, bool wall, int64_t start, uint8_t cap,
                     bool on, bool resume, const char **why)
{
    if (!s_lock || !s_task) { free(doc); *why = "player not running"; return 500; }
    // The start look's content must be on the lamp, as for a plain scene (a
    // cue's missing content is skipped while playing). Refused: nothing starts.
    int st = sr_check_content(&doc->start, why);
    if (st) { free(doc); return st; }
    run_state_t *run = calloc(1, sizeof(*run));   // freed with the run
    if (!run) { free(doc); *why = "out of memory"; return 500; }
    bool loop = doc->loop_ms > 0;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) end_run();
    snprintf(s_name, sizeof(s_name), "%s", name);
    s_doc = doc;
    s_run = run;
    s_wall = wall;
    s_start_ms = start;
    s_cap = cap;
    s_on = on;
    s_resume = resume;
    s_begun = false;
    s_wait_lit = led_control_is_on();
    s_clock_checked_ms = sr_timer_ms();
    sr_forget_missing();
    s_recorded = resume;   // a resumed run's record is there; a new run writes it at its start
    s_active = true;
    s_first = true;
    xSemaphoreTake(s_started, 0);   // nothing stale from an earlier start
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "playing '%s' (%s, %s)", name, wall ? "clock" : "own timer", loop ? "loop" : "once");

    // The player puts the look for the entry position up directly (entering
    // mid-timeline never shows the start look first), on its own stack; the
    // caller answers once it is up (or once the run waits for its start).
    xTaskNotifyGive(s_task);
    xSemaphoreTake(s_started, pdMS_TO_TICKS(2000));
    return 0;
}

int scene_run_start(const char *name, tl_doc_t *doc, const scene_run_opts_t *opts,
                    scene_run_info_t *info, const char **why)
{
    bool clock = has_clock();
    bool sets_power = tl_sets_power(doc);
    info->timed = true;
    info->clock = clock;
    info->power = sets_power ? "scene" : opts->on ? "on" : "kept";
    // With the clock the start is startAt (or now) on the clock; without it
    // startAt is ignored and the run counts from now on the lamp's timer.
    int64_t start = !clock ? sr_timer_ms() : opts->has_start_at ? opts->start_at_ms : wall_ms();
    return begin_run(name, doc, clock, start, cap_of(opts), opts->on && !sets_power, false, why);
}

int scene_run_resume(const char *name, tl_doc_t *doc, uint8_t cap, const char **why)
{
    // A loop plays on from 0 and moves to the clock position once the clock
    // is there; a scene that runs once starts at its end (its final look).
    int64_t start = sr_timer_ms() - (doc->loop_ms ? 0 : tl_length_ms(doc));
    return begin_run(name, doc, false, start, cap, false, true, why);
}

bool scene_run_wait_plain(const char *name, const scene_run_opts_t *opts, bool sets_power)
{
    if (!s_lock || !s_task || !opts->has_start_at || opts->start_at_ms <= wall_ms()) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) {
        bool timed = !s_plain;
        end_run();
        if (timed) swarm_notify_run_ended();   // a plain scene took over
    }
    snprintf(s_name, sizeof(s_name), "%s", name);
    s_plain = true;
    s_plain_power = sets_power;
    s_wall = true;
    s_start_ms = opts->start_at_ms;
    s_cap = cap_of(opts);
    s_on = opts->on && !sets_power;
    s_begun = false;
    s_wait_lit = led_control_is_on();
    s_active = true;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "'%s' waits for its start", name);
    xTaskNotifyGive(s_task);
    return true;
}

void scene_run_stop(void)
{
    if (!s_active) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) {
        bool timed = !s_plain;
        end_run();
        if (timed) swarm_notify_run_ended();   // a plain scene took over
    }
    xSemaphoreGive(s_lock);
}

void scene_run_user_change(scene_run_change_t what)
{
    if (!s_active) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active && (what == SCENE_RUN_LOOK || (s_plain ? s_plain_power : tl_sets_power(s_doc)))) {
        ESP_LOGI(TAG, "'%s' ended by a manual change", s_name);
        bool plain = s_plain;
        end_run();
        if (!plain) {
            scene_api_set_current(NULL);   // a plain scene's wait was never current
            swarm_notify_run_ended();      // members still in theirs end them too
        }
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
    if (ok && s_plain) {   // a plain scene waiting for its start
        *out = (scene_run_status_t){ 0, 0, false, true };
    } else if (ok) {
        // Waiting until the player has put the start look up (the first step,
        // under this lock), not until the clock says the start has come: the
        // player wakes a few ms after it, and an answer that says "begun"
        // must not show the look from before.
        tl_pos_t p = s_begun ? position() : (tl_pos_t){ 0, true, false };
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
// A timed scene with an effect up: how far the effect's own clock is behind
// the one the timeline gave it, in ms. An effect once set its clock only when
// it had loaded and ran behind by its load time, a different one on every
// lamp. The effect's clock counts in ticks, so up to 10 ms is nothing.
static bool effect_lag_ms(int32_t *lag)
{
    if (!s_lock) return false;
    bool ok = false;
    uint32_t clock = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active && s_run && s_run->ap.content_up && s_run->ap.look.content == TL_SCRIPT && js_api_clock_ms(&clock)) {
        *lag = (int32_t)(sr_timer_ms() - s_run->ap.origin_ms) - (int32_t)clock;
        ok = true;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

static esp_err_t writes_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_ADMIN) != ESP_OK) return ESP_FAIL;
    char body[96], lag_json[16] = "null";
    int32_t lag;
    if (effect_lag_ms(&lag)) snprintf(lag_json, sizeof(lag_json), "%ld", (long)lag);
    snprintf(body, sizeof(body), "{\"nvs\":%lu,\"files\":%lu,\"effectLag\":%s}",
             (unsigned long)scene_run_nvs_writes, (unsigned long)scene_run_file_writes, lag_json);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, body);
    return ESP_OK;
}

esp_err_t scene_run_register(httpd_handle_t server)
{
    httpd_uri_t u = { .uri = "/api/debug/writes", .method = HTTP_GET, .handler = writes_handler };
    esp_err_t err = http_timed_register(server, &u);
    if (err != ESP_OK) ESP_LOGE(TAG, "register /api/debug/writes failed: %s", esp_err_to_name(err));
    return err;
}

#endif
