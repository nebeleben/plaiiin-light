// The timed-scene player's look-applying helpers: the look as the lamp's
// lasting state, and putting a look's content up. Called by the player
// (scene_run.c) under its lock, with the run's state passed in.
#include "scene_run_priv.h"

#ifdef CONFIG_PLAIIIN_TIMED_SCENES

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
#include "esp_log.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "scene_run";

#define CLOCK_SLACK_MS  50      // a running effect's clock this far off is set again
#define CLOCK_BACK_MS   1000    // a script's clock set back further than this: it begins again
#define TUNE_EPSILON    1e-4f

static tl_content_t s_missing_kind;      // content found missing, logged once
static char s_missing[TL_NAME_CAP];

// Seed of an effect started by the timeline: from the scene and the cue that
// started it, so lamps entering the same timeline show the same animation.
static uint32_t seed_for(const char *scene, int16_t cue)
{
    uint32_t h = 2166136261u;   // FNV-1a
    for (const char *p = scene; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    h = (h ^ (uint8_t)(cue & 0xFF)) * 16777619u;
    h = (h ^ (uint8_t)((uint16_t)cue >> 8)) * 16777619u;
    return h & 0xFFFFFFu;
}

static bool effect_exists(const char *name)
{
    return hardcoded_effect_find(name) || js_storage_bc_exists(name);
}

// True when the running script effect's own clock is more than CLOCK_BACK_MS
// past `since_ms`. Its state may hold time stamps, so it begins again rather
// than stand still until the clock catches up. Hardcoded effects cope with a
// clock moved back and are always re-based.
static bool script_set_back(const char *name, int64_t since_ms)
{
    uint32_t now_ms;
    return !hardcoded_effect_find(name) && js_player_clock_ms(&now_ms) &&
           (int64_t)now_ms - since_ms > CLOCK_BACK_MS;
}

// {"name":value,...} into r->json; false if it does not fit.
bool sr_params_json(run_state_t *r, const tl_param_t *p, int n)
{
    size_t off = (size_t)snprintf(r->json, sizeof(r->json), "{");
    for (int i = 0; i < n && off < sizeof(r->json); i++)
        off += (size_t)snprintf(r->json + off, sizeof(r->json) - off, "%s\"%s\":%g",
                                i ? "," : "", p[i].name, (double)p[i].value);
    if (off + 2 > sizeof(r->json)) return false;
    memcpy(r->json + off, "}", 2);
    return true;
}

void sr_forget_missing(void)
{
    s_missing[0] = 0;
}

static bool missing(tl_content_t kind, const char *name)
{
    return s_missing_kind == kind && strcmp(s_missing, name) == 0;
}

static void note_missing(const char *scene, tl_content_t kind, const char *name)
{
    s_missing_kind = kind;
    snprintf(s_missing, sizeof(s_missing), "%s", name);
    ESP_LOGW(TAG, "'%s': %s '%s' is not on the lamp, skipped", scene,
             kind == TL_SCRIPT ? "effect" : "image", name);
}

// 0 when the look's effect or image is on the lamp (or it has none), else the
// HTTP status a plain scene answers with.
int sr_check_content(const tl_look_t *l, const char **why)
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
void sr_save_look(run_state_t *r, const tl_look_t *l, uint8_t cap)
{
    if (l->content == TL_SCRIPT && effect_exists(l->script)) {
        config_store_set_str(CONFIG_KEY_LAMP_MODE, "js");
        config_store_set_str(CONFIG_KEY_CURRENT_JS, l->script);
        if (l->n_params > 0 && sr_params_json(r, l->params, l->n_params)) js_api_save_params(l->script, r->json);
    } else if (l->content == TL_IMAGE && save_image(l->image)) {
        config_store_set_str(CONFIG_KEY_LAMP_MODE, "frame");
        config_store_set_str(CONFIG_KEY_CUR_IMAGE, l->image);
    } else if (l->content == TL_API) {
        config_store_set_str(CONFIG_KEY_LAMP_MODE, "api");
    }
    if (l->has_color) light_api_persist_color(l->color[0], l->color[1], l->color[2]);
    if (l->has_brightness) led_control_save_brightness(l->brightness < cap ? l->brightness : cap);
    if (l->has_on) light_api_persist_power(l->on);
}

// ---------- putting the look up ---------------------------------------------

void sr_paint_solid(void)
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

// The lamp's own effect or frame back after a power-on, the way a plain
// power-on brings it back, without its writes and announcements. False in
// api mode, which has only a colour to show.
bool sr_resume_own_content(void)
{
    char mode[16];
    light_api_get_persistent_mode(mode, sizeof(mode));
    if (ws_server_get_mode() == LAMP_MODE_STREAM) return true;
    if (strcmp(mode, "js") == 0) {
        char name[TL_NAME_CAP] = {0};
        config_get_str_or(CONFIG_KEY_CURRENT_JS, name, sizeof(name), "");
        if (name[0] && !effect_running(name))
            js_api_start_at(name, 0, esp_log_timestamp() & 0xFFFFFFu, NULL);
        return true;
    }
    if (strcmp(mode, "frame") == 0) {
        frame_store_display();
        return true;
    }
    return false;
}

// Switched on while the look keeps the content: what showed comes back.
void sr_resume_content(run_state_t *r, const char *scene)
{
    switch (r->ap.look.content) {
    case TL_SCRIPT:   // put up by an earlier cue: again on its clock, with its tunes
        if (!effect_running(r->ap.look.script)) {
            const char *pj = r->ap.look.n_params && sr_params_json(r, r->ap.look.params, r->ap.look.n_params) ? r->json : NULL;
            js_api_start_at(r->ap.look.script, (uint32_t)(sr_timer_ms() - r->ap.origin_ms), seed_for(scene, r->ap.cue), pj);
        }
        break;
    case TL_IMAGE:
        show_image(r->ap.look.image, true);
        break;
    case TL_API:
        sr_paint_solid();
        break;
    default:          // the lamp's own content
        if (!sr_resume_own_content() && r->ap.look.has_color)
            sr_paint_solid();   // the run's colour (the lamp may have changed it while dark)
        break;
    }
    r->ap.content_up = true;
}

// The tunes of the look into r->vals (a switch at its target, never in between).
// True when they differ from what was applied.
bool sr_tunes(run_state_t *r, const tl_state_t *st)
{
    bool changed = st->n_params != r->ap.look.n_params;
    for (int i = 0; i < st->n_params; i++) {
        const tl_param_out_t *p = &st->params[i];
        memcpy(r->vals[i].name, p->name, sizeof(r->vals[i].name));
        r->vals[i].value = js_api_param_is_switch(st->script, p->name) ? p->target : p->value;
        const tl_param_t *a = &r->ap.look.params[i];
        if (!changed && (strcmp(a->name, p->name) != 0 || fabsf(a->value - r->vals[i].value) > TUNE_EPSILON))
            changed = true;
    }
    return changed;
}

void sr_record_tunes(run_state_t *r, int n)
{
    memcpy(r->ap.look.params, r->vals, sizeof(r->vals[0]) * n);
    r->ap.look.n_params = (uint8_t)n;
}

// Puts the look's content up; `st` is the look at lamp timer at_ms. True at a
// cut (the content changed).
bool sr_put_content(run_state_t *r, const tl_state_t *st, bool lit, const char *scene, int64_t at_ms)
{
    const char *name = st->content == TL_IMAGE ? st->image : st->script;
    if (st->content != TL_API && missing(st->content, name)) return false;
    bool same = r->ap.look.content == st->content &&
                (st->content == TL_API || strcmp(st->content == TL_IMAGE ? r->ap.look.image : r->ap.look.script, name) == 0);
    int64_t origin = at_ms - st->content_since_ms;   // lamp timer at the effect's time 0
    bool started = false;

    if (st->content == TL_SCRIPT) {
        bool running = effect_running(name);
        // A cue naming the running effect does not restart it; the timeline
        // still owns its clock (unless it is the lamp's own). A script whose
        // clock would go back over CLOCK_BACK_MS begins again (lit lamp only).
        bool reclock = running && st->content_cue != TL_CUE_BASE &&
                       (!same || r->ap.cue != st->content_cue || llabs(origin - r->ap.origin_ms) > CLOCK_SLACK_MS);
        if (reclock && lit && script_set_back(name, st->content_since_ms)) running = false;
        if (running) {
            if (reclock) {
                js_api_set_clock((uint32_t)(sr_timer_ms() - origin), seed_for(scene, st->content_cue));
                r->ap.origin_ms = origin;
            }
            r->ap.content_up = true;
        } else if (!lit) {
            if (!same && !effect_exists(name)) { note_missing(scene, TL_SCRIPT, name); return false; }
            r->ap.content_up = false;   // starts when the lamp is switched on
        } else {
            int n = st->n_params;
            sr_tunes(r, st);
            const char *pj = n > 0 && sr_params_json(r, r->vals, n) ? r->json : NULL;
            if (js_api_start_at(name, (uint32_t)(sr_timer_ms() - origin), seed_for(scene, st->content_cue), pj) != ESP_OK) {
                note_missing(scene, TL_SCRIPT, name);
                return false;
            }
            sr_record_tunes(r, pj ? n : 0);
            started = true;
            r->ap.content_up = true;
            r->ap.origin_ms = origin;
        }
        light_api_set_live_mode("js");
    } else if (st->content == TL_IMAGE) {
        if (same && (r->ap.content_up || !lit)) return false;
        if (!show_image(name, lit)) { note_missing(scene, TL_IMAGE, name); return false; }
        r->ap.content_up = lit;
        light_api_set_live_mode("frame");
    } else {   // TL_API
        if (same && (r->ap.content_up || !lit)) return false;
        js_api_halt();
        if (lit) sr_paint_solid();
        r->ap.content_up = lit;
        light_api_set_live_mode("api");
    }
    if (!same) ws_server_set_mode(LAMP_MODE_API);

    r->ap.look.content = st->content;
    memcpy(r->ap.look.script, st->script, sizeof(st->script));
    memcpy(r->ap.look.image, st->image, sizeof(st->image));
    if (!same && !started) r->ap.look.n_params = 0;
    r->ap.cue = st->content_cue;
    return !same;
}

#endif // CONFIG_PLAIIIN_TIMED_SCENES
