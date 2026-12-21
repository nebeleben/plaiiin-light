// Scenes: a named JSON document that captures what the lamp shows and can be
// recalled with one call. Every field is optional; an absent field means
// "leave as is", so partial scenes (just a mood colour, say) work too.
// Power is not part of a scene (capture leaves "on" out, and activating one
// keeps the lamp on or off); an explicit "on" from PUT is still honoured.
//
//   { "mode": "js", "script": "blaze", "params": {"speed": 2},
//     "image": "img-003", "color": [255,140,40], "brightness": 120 }
//
// Why on the lamp: a scene stored here works for every client, for an AI
// agent, for Home Assistant and for the swarm, and it follows the lamp.
//
// Activation order is the point — the caller shouldn't have to know it:
//   script (-> js mode) / image (-> frame mode) / explicit mode   content first
//   params                                                        onto the running script
//   brightness                                                    before power, so the fade-in lands right
//   power (only if the scene sets "on")                           content is ready; power-on's resume is idempotent
//   color                                                         last: a solid paint needs power on; in js/frame it just tints
// Each step goes through the same light_api/js_api helpers the HTTP handlers
// use, so persistence, MQTT and swarm mirroring all happen exactly as if the
// user had clicked through it.
//
// Routes (additive; see docs/protocol.md "Scenes"):
//   GET    /api/scenes                 user     {"scenes":[{"name","scene"}]}
//   GET    /api/scenes/<name>          user     the document
//   PUT    /api/scenes/<name>          creator  save an explicit document
//   DELETE /api/scenes/<name>          creator
//   POST   /api/scenes/<name>/capture  creator  snapshot the CURRENT state under <name>
//                                               (409 when <name> holds a timeline)
//   POST   /api/scenes/<name>/activate user     apply it; optional body {"startAt","on"}
#include "scene_api.h"
#include "scene_store.h"
#include "scene_order.h"
#include "light_api.h"
#include "js_api.h"
#include "js_player.h"
#include "led_control.h"
#include "image_store.h"
#include "frame_store.h"
#include "config_store.h"
#include "pairing.h"
#include "swarm.h"
#include "timeline_json.h"
#include "scene_run.h"
#include "time_sync.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "scene_api";

static esp_err_t send_err_json(httpd_req_t *req, int status, const char *msg)
{
    httpd_resp_set_status(req, status == 400 ? "400 Bad Request" :
                               status == 404 ? "404 Not Found" :
                               status == 409 ? "409 Conflict" :
                               status == 503 ? "503 Service Unavailable" :
                               status == 507 ? "507 Insufficient Storage" :
                               "500 Internal Server Error");
    httpd_resp_set_type(req, "application/json");
    char body[128];
    snprintf(body, sizeof(body), "{\"error\":\"%s\",\"code\":%d}", msg, status);
    httpd_resp_sendstr(req, body);
    return ESP_FAIL;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *obj)
{
    char *out = cJSON_PrintUnformatted(obj);
    if (!out) return send_err_json(req, 500, "OOM");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);
    free(out);
    return ESP_OK;
}

// "/api/scenes/<name>[/<action>]" -> name, action ("" when none). false if malformed.
static bool split_uri(const char *uri, char *name, size_t ncap, char *action, size_t acap)
{
    const char *base = "/api/scenes/";
    size_t bl = strlen(base);
    if (strncmp(uri, base, bl) != 0) return false;
    const char *p = uri + bl;
    size_t i = 0;
    while (p[i] && p[i] != '/' && p[i] != '?') i++;
    if (i == 0 || i >= ncap) return false;
    memcpy(name, p, i); name[i] = 0;
    action[0] = 0;
    if (p[i] == '/') {
        const char *a = p + i + 1;
        size_t j = 0;
        while (a[j] && a[j] != '/' && a[j] != '?' && j < acap - 1) { action[j] = a[j]; j++; }
        action[j] = 0;
    }
    return scene_store_name_valid(name);
}

static char *recv_body(httpd_req_t *req, size_t max)
{
    int len = req->content_len;
    if (len <= 0 || (size_t)len > max) return NULL;
    char *buf = malloc((size_t)len + 1);
    if (!buf) return NULL;
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) { free(buf); return NULL; }
        got += r;
    }
    buf[len] = 0;
    return buf;
}

// ---------- validation ------------------------------------------------------

// Accepts the document if every KNOWN field has the right shape; unknown
// fields are tolerated (forward compatibility). Returns NULL or an error text.
// This is the plain-scene check; a cue is checked with it too.
static const char *validate_fields(const cJSON *doc)
{
    if (!cJSON_IsObject(doc)) return "scene must be a JSON object";
    const cJSON *v;
    if ((v = cJSON_GetObjectItem(doc, "on")) && !cJSON_IsBool(v)) return "on must be a boolean";
    if ((v = cJSON_GetObjectItem(doc, "mode"))) {
        if (!cJSON_IsString(v)) return "mode must be a string";
        const char *m = v->valuestring;
        if (strcmp(m, "api") && strcmp(m, "js") && strcmp(m, "frame")) return "mode must be api, js or frame";
    }
    if ((v = cJSON_GetObjectItem(doc, "script")) && !cJSON_IsString(v)) return "script must be a string";
    if ((v = cJSON_GetObjectItem(doc, "image")) && !cJSON_IsString(v)) return "image must be a string";
    if ((v = cJSON_GetObjectItem(doc, "params")) && !cJSON_IsObject(v)) return "params must be an object";
    if ((v = cJSON_GetObjectItem(doc, "brightness"))) {
        if (!cJSON_IsNumber(v) || v->valuedouble < 0 || v->valuedouble > 255) return "brightness must be 0..255";
    }
    if ((v = cJSON_GetObjectItem(doc, "color"))) {
        if (!cJSON_IsArray(v) || cJSON_GetArraySize(v) != 3) return "color must be [r,g,b]";
        cJSON *c; cJSON_ArrayForEach(c, v) { if (!cJSON_IsNumber(c)) return "color must be [r,g,b]"; }
    }
    return NULL;
}

// A cue's own scene fields get the same messages as the scene's.
static const char *validate_cue_fields(const cJSON *doc)
{
    const cJSON *cues = cJSON_GetObjectItem(doc, "cues");
    if (!cJSON_IsArray(cues)) return NULL;   // tl_doc_from_json names the shape error
    const cJSON *c;
    cJSON_ArrayForEach(c, cues) {
        if (!cJSON_IsObject(c)) continue;
        const char *bad = validate_fields(c);
        if (bad) return bad;
    }
    return NULL;
}

// The timeline rules (cues, loop, fade), only when the document has any of them.
// tl_no_memory when the lamp could not check it (not the document's fault).
static const char *validate_timeline(const cJSON *doc)
{
    if (!tl_json_has_timeline_keys(doc)) return NULL;
    const char *bad = validate_cue_fields(doc);
    return bad ? bad : tl_json_check(doc);
}

// ---------- capture ---------------------------------------------------------

// 1 when the scene stored under `name` has a timeline (cues or a loop; a
// stored document never keeps an empty "cues"), 0 when it has none or nothing
// is stored, -1 when it could not be read. Capture writes the live look as
// the whole document, so it must never land on a timeline.
static int stored_timeline(const char *name)
{
    char *json = NULL;
    esp_err_t e = scene_store_read(name, &json, NULL);
    if (e == ESP_ERR_NOT_FOUND) return 0;
    if (e != ESP_OK) return -1;
    if (!strstr(json, "\"cues\"") && !strstr(json, "\"loop\"")) { free(json); return 0; }
    cJSON *doc = cJSON_Parse(json);
    free(json);
    if (!doc) return -1;
    const cJSON *cues = cJSON_GetObjectItem(doc, "cues");
    int held = (cJSON_IsArray(cues) && cJSON_GetArraySize(cues) > 0) || cJSON_GetObjectItem(doc, "loop");
    cJSON_Delete(doc);
    return held;
}

static cJSON *capture_scene(void)
{
    // No "on": a scene describes what the lamp shows, and activating one
    // leaves power as it is (like changing the effect). An explicit "on"
    // written through PUT is still honoured, e.g. for a "good night" scene.
    cJSON *doc = cJSON_CreateObject();

    char mode[16] = {0};
    light_api_get_persistent_mode(mode, sizeof(mode));
    cJSON_AddStringToObject(doc, "mode", mode);

    if (strcmp(mode, "js") == 0) {
        // What's actually running covers both hardcoded effects and scripts;
        // fall back to the persisted selection when the player is idle (off).
        char script[64] = {0};
        const char *running = js_api_is_running() ? js_api_current_name() : NULL;
        if (running && *running) snprintf(script, sizeof(script), "%s", running);
        else config_get_str_or(CONFIG_KEY_CURRENT_JS, script, sizeof(script), "");
        if (script[0]) {
            cJSON_AddStringToObject(doc, "script", script);
            // Current param values -> {"name": value, ...}
            char *pj = malloc(2048);
            if (pj && js_api_params_json(script, pj, 2048) > 0) {
                cJSON *pr = cJSON_Parse(pj);
                cJSON *items = pr ? cJSON_GetObjectItem(pr, "items") : NULL;
                if (items && cJSON_GetArraySize(items) > 0) {
                    cJSON *params = cJSON_AddObjectToObject(doc, "params");
                    cJSON *it;
                    cJSON_ArrayForEach(it, items) {
                        cJSON *n = cJSON_GetObjectItem(it, "name");
                        cJSON *val = cJSON_GetObjectItem(it, "value");
                        if (cJSON_IsString(n) && cJSON_IsNumber(val))
                            cJSON_AddNumberToObject(params, n->valuestring, val->valuedouble);
                    }
                }
                cJSON_Delete(pr);
            }
            free(pj);
        }
    } else if (strcmp(mode, "frame") == 0) {
        char img[IMAGE_STORE_NAME_CAP + 4] = {0};
        config_get_str_or(CONFIG_KEY_CUR_IMAGE, img, sizeof(img), "");
        if (img[0]) cJSON_AddStringToObject(doc, "image", img);
    }

    uint8_t r, g, b;
    js_player_get_base_color(&r, &g, &b);
    cJSON *col = cJSON_AddArrayToObject(doc, "color");
    cJSON_AddItemToArray(col, cJSON_CreateNumber(r));
    cJSON_AddItemToArray(col, cJSON_CreateNumber(g));
    cJSON_AddItemToArray(col, cJSON_CreateNumber(b));
    cJSON_AddNumberToObject(doc, "brightness", led_control_get_brightness());
    return doc;
}

// ---------- activate --------------------------------------------------------

// Shows a saved image exactly like POST /api/images/<name>/show.
static int show_image(const char *name, const char **why)
{
    int w = 0, h = 0; uint8_t *buf = NULL; size_t len = 0;
    if (image_store_load(name, &w, &h, &buf, &len) != ESP_OK) { *why = "no such image"; return 404; }
    if (w != led_control_get_logical_w() || h != led_control_get_logical_h()) {
        free(buf); *why = "image geometry mismatch"; return 400;
    }
    esp_err_t err = frame_store_save(w, h, buf, len);
    free(buf);
    if (err == JS_STORAGE_FULL) { *why = JS_STORAGE_FULL_MSG; return 507; }
    if (err != ESP_OK) { *why = "frame write failed"; return 500; }
    if (light_api_apply_mode("frame") != 0) { *why = "mode apply failed"; return 500; }
    config_store_set_str(CONFIG_KEY_CUR_IMAGE, name);
    return 0;
}

// Returns 0 on success, else an HTTP status with *why set. cap: the highest
// brightness it may set (an AI key's cap; on the httpd task light_api clamps
// as well). on: switch the lamp on with the scene unless it sets power itself.
static int apply_scene(const cJSON *doc, uint8_t cap, bool want_on, const char **why)
{
    const cJSON *script = cJSON_GetObjectItem(doc, "script");
    const cJSON *image  = cJSON_GetObjectItem(doc, "image");
    const cJSON *mode   = cJSON_GetObjectItem(doc, "mode");
    const cJSON *params = cJSON_GetObjectItem(doc, "params");
    const cJSON *bright = cJSON_GetObjectItem(doc, "brightness");
    const cJSON *on     = cJSON_GetObjectItem(doc, "on");
    const cJSON *color  = cJSON_GetObjectItem(doc, "color");
    // 1. Content. A script implies js mode and an image implies frame mode;
    //    an explicit mode only matters when neither is given (e.g. api + color).
    //    Each part is left alone if it was changed on this lamp after the
    //    member's scene that is being applied (swarm_keeps()).
    if (swarm_keeps(SWARM_CONTENT)) {
        // the effect chosen here since stays
    } else if (cJSON_IsString(script) && script->valuestring[0]) {
        esp_err_t err = js_api_play(script->valuestring, 0 /* default fps */);
        if (err == ESP_ERR_NOT_FOUND) { *why = "no such script"; return 404; }
        if (err != ESP_OK)            { *why = "play failed";    return 500; }
        if (light_api_apply_mode("js") != 0) { *why = "mode apply failed"; return 500; }
        // 2. Params onto the now-running script (partial object is fine).
        if (cJSON_IsObject(params) && cJSON_GetArraySize(params) > 0) {
            char *pj = cJSON_PrintUnformatted(params);
            // Storage full: the scene still shows as it should, its tunes just
            // don't last beyond it.
            if (pj && js_api_not_saved(js_api_apply_params(script->valuestring, pj, strlen(pj))))
                js_api_params_live(script->valuestring, pj);
            free(pj);
        }
    } else if (cJSON_IsString(image) && image->valuestring[0]) {
        int st = show_image(image->valuestring, why);
        if (st) return st;
    } else if (cJSON_IsString(mode)) {
        if (light_api_apply_mode(mode->valuestring) != 0) { *why = "bad mode"; return 400; }
    }

    // 3. Brightness before power so the fade-in lands at the target level.
    if (cJSON_IsNumber(bright) && !swarm_keeps(SWARM_BRIGHTNESS)) {
        double v = bright->valuedouble;
        if (v < 0) v = 0; else if (v > cap) v = cap;
        light_api_apply_brightness((uint8_t)v);
    }

    // 4. Power, only when the scene sets it explicitly (API-written scenes;
    //    the apps and capture leave it out). Content is ready; power-on's
    //    resume is idempotent.
    //    The activation's "on": true goes here too, not mirrored to the swarm.
    if (swarm_keeps(SWARM_POWER)) {
        // switched here since
    } else if (cJSON_IsBool(on)) light_api_apply_power(cJSON_IsTrue(on));
    else if (want_on) light_api_apply_power_unmirrored(true);

    // 5. Colour last: a solid paint needs power on; in js/frame it sets the
    //    base colour the content tints from.
    if (cJSON_IsArray(color) && cJSON_GetArraySize(color) == 3 && !swarm_keeps(SWARM_COLOR)) {
        int c[3] = {0, 0, 0};
        for (int i = 0; i < 3; i++) {
            cJSON *n = cJSON_GetArrayItem(color, i);
            double v = cJSON_IsNumber(n) ? n->valuedouble : 0;
            c[i] = v < 0 ? 0 : v > 255 ? 255 : (int)v;
        }
        light_api_apply_color_solid((uint8_t)c[0], (uint8_t)c[1], (uint8_t)c[2]);
    }
    return 0;
}

// ---------- current scene ---------------------------------------------------
//
// The last activated scene stays "current" while the lamp shows what it put
// up: the same mode and, in js / frame mode, the same effect / image. The
// signature is taken from the live state right after activation, so it holds
// whatever the scene left in place (a colour-only scene keeps the effect).

#define SIG_SEP '\x1f'

static char s_cur_name[SCENE_MAX_NAME + 1];
static char s_cur_mode[8];
static char s_cur_content[72];
static bool s_cur_loaded = false;

static void live_signature(char *mode, size_t mode_cap, char *content, size_t content_cap)
{
    light_api_get_persistent_mode(mode, mode_cap);
    content[0] = 0;
    if (strcmp(mode, "js") == 0) {
        const char *running = js_api_is_running() ? js_api_current_name() : NULL;
        if (running && *running) snprintf(content, content_cap, "%s", running);
        else config_get_str_or(CONFIG_KEY_CURRENT_JS, content, content_cap, "");
    } else if (strcmp(mode, "frame") == 0) {
        config_get_str_or(CONFIG_KEY_CUR_IMAGE, content, content_cap, "");
    }
}

static void cur_save(void)
{
    char buf[SCENE_MAX_NAME + 1 + 8 + 72 + 4];
    if (!s_cur_name[0]) {
        const char *keys[] = { CONFIG_KEY_CUR_SCENE };
        config_store_erase_keys(keys, 1);
        return;
    }
    snprintf(buf, sizeof(buf), "%s%c%s%c%s", s_cur_name, SIG_SEP, s_cur_mode, SIG_SEP, s_cur_content);
    config_store_set_str(CONFIG_KEY_CUR_SCENE, buf);
}

static void cur_load(void)
{
    if (s_cur_loaded) return;
    s_cur_loaded = true;
    char buf[SCENE_MAX_NAME + 1 + 8 + 72 + 4];
    config_get_str_or(CONFIG_KEY_CUR_SCENE, buf, sizeof(buf), "");
    char *a = strchr(buf, SIG_SEP);
    char *b = a ? strchr(a + 1, SIG_SEP) : NULL;
    if (!a || !b) return;
    *a = 0; *b = 0;
    if (strlen(buf) > SCENE_MAX_NAME || strlen(a + 1) >= sizeof(s_cur_mode)
        || strlen(b + 1) >= sizeof(s_cur_content)) return;
    memcpy(s_cur_name, buf, strlen(buf) + 1);
    memcpy(s_cur_mode, a + 1, strlen(a + 1) + 1);
    memcpy(s_cur_content, b + 1, strlen(b + 1) + 1);
}

static void cur_set(const char *name)
{
    s_cur_loaded = true;
    snprintf(s_cur_name, sizeof(s_cur_name), "%s", name ? name : "");
    if (s_cur_name[0]) live_signature(s_cur_mode, sizeof(s_cur_mode), s_cur_content, sizeof(s_cur_content));
    cur_save();
}

bool scene_api_current(char *out, size_t cap)
{
    if (scene_run_name(out, cap)) return true;   // current for the whole run, whatever the cues show
    cur_load();
    if (!s_cur_name[0]) return false;
    char mode[8], content[72];
    live_signature(mode, sizeof(mode), content, sizeof(content));
    if (strcmp(mode, s_cur_mode) != 0 || strcmp(content, s_cur_content) != 0) {
        cur_set(NULL);   // something else took over the lamp
        return false;
    }
    snprintf(out, cap, "%s", s_cur_name);
    return true;
}

void scene_api_set_current(const char *name)
{
    cur_set(name);
}

void scene_api_end(void)
{
    cur_load();
    if (!s_cur_name[0]) return;
    cur_set(NULL);
    swarm_notify_scene("");   // "" = no scene
}

bool scene_api_exists(const char *name)
{
    char *json = NULL;
    if (!name || !name[0] || scene_store_read(name, &json, NULL) != ESP_OK) return false;
    free(json);
    return true;
}

// One scene start at a time: two at once (a request here, a member's packet on
// the swarm task) mixed their looks, and the lamp named one scene and showed
// the other. Taken before the player's lock and the stage lock. Not by the
// player's own delayed start: a start that holds this one may wait for the
// player.
static StaticSemaphore_t s_start_lock_mem;
static SemaphoreHandle_t s_start_lock;

void scene_api_init(void)   { s_start_lock = xSemaphoreCreateRecursiveMutexStatic(&s_start_lock_mem); }
void scene_api_lock(void)   { if (s_start_lock) xSemaphoreTakeRecursive(s_start_lock, portMAX_DELAY); }
void scene_api_unlock(void) { if (s_start_lock) xSemaphoreGiveRecursive(s_start_lock); }

static uint8_t cap_of(const scene_run_opts_t *opts)
{
    return opts->brightness_cap >= 0 && opts->brightness_cap < 255 ? (uint8_t)opts->brightness_cap : 255;
}

// The scene is the current one now, and the swarm hears of it.
static void announce(const char *name)
{
    cur_set(name);
    swarm_notify_scene(name);
    ESP_LOGI(TAG, "activated scene '%s'", name);
}

// Which scenes an activation is for: any (HTTP, buttons, MQTT), or one from
// the swarm, whose name packet starts plain scenes and whose timed packet
// timed ones, so a member never starts a scene twice.
typedef enum { SCENE_ANY, SCENE_PLAIN_ONLY, SCENE_TIMED_ONLY } scene_kind_t;

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
// A timed document goes to the player; -1 = not timed, apply it as a plain
// scene; 0 also when `only` excludes the document (nothing is done then).
// Started, it is announced: the name (for members on older firmware), then
// the start time and power request. In a swarm a start without startAt is
// set half a second ahead on the clock, so the members can meet it; a lamp
// without the clock starts at once and sends start time 0. (A start from the
// swarm takes the origin's time as it is: 0 = at once.)
// The JSON tree is freed (*doc = NULL) once the timeline is built, before the
// start effect loads: the two must not hold the heap together.
static int start_timed(const char *name, cJSON **doc, const scene_run_opts_t *opts,
                       scene_kind_t only, scene_run_info_t *info, const char **why)
{
    if (!tl_json_has_timeline_keys(*doc)) return only == SCENE_TIMED_ONLY ? 0 : -1;
    const char *bad;
    bool ended = false;   // the old run gave way: a failure now leaves no scene current
    tl_doc_t *tl = tl_doc_from_json(*doc, &bad);   // owned by the run from here
    if (!tl && bad == tl_no_memory && only != SCENE_PLAIN_ONLY && scene_run_active()) {
        scene_run_stop();   // short of memory: the running run gives way, not the new one
        ended = true;
        tl = tl_doc_from_json(*doc, &bad);
    }
    if (!tl && bad == tl_no_memory) {
        if (ended) cur_set(NULL);
        *why = "out of memory";
        return 500;
    }
    if (!tl || !tl_is_timed(tl)) { free(tl); return only == SCENE_TIMED_ONLY ? 0 : -1; }
    if (only == SCENE_PLAIN_ONLY) { free(tl); return 0; }
    cJSON_Delete(*doc);
    *doc = NULL;
    scene_run_opts_t o = *opts;
    time_sync_status_t ts;
    time_sync_get_status(&ts);
    if (only == SCENE_ANY && !o.has_start_at && ts.synced && swarm_is_enabled()) {
        o.start_at_ms = ts.now_ms + 500;
        o.has_start_at = true;
    }
    int st = scene_run_start(name, tl, &o, info, why);
    if (st == 0) {
        announce(name);
        swarm_notify_timed(name, info->clock && o.has_start_at ? o.start_at_ms : 0, o.on);
    } else if (ended) {
        cur_set(NULL);
    }
    return st;
}

static bool has_clock(void)
{
    time_sync_status_t ts;
    time_sync_get_status(&ts);
    return ts.synced;
}
#endif

// A plain scene now: applied, current, announced.
static int activate_plain(const char *name, const cJSON *doc, uint8_t cap, bool on, const char **why)
{
    bool ended = scene_run_active();
    swarm_change_begin(SWARM_SCENE);
    scene_run_stop();   // a plain scene takes over
    int st = apply_scene(doc, cap, on, why);
    if (st == 0 && swarm_keeps(SWARM_CONTENT)) cur_set(NULL);   // another effect was chosen here since
    else if (st == 0) announce(name);
    else if (ended) cur_set(NULL);   // the run is over: no scene is current
    swarm_change_end(SWARM_SCENE);
    return st;
}

// opts: the HTTP body's startAt and "on" and the request's brightness cap;
// info: the answer's timed, clock and power.
static int activate_one(const char *name, const scene_run_opts_t *opts, scene_kind_t only,
                        scene_run_info_t *info, const char **why);

static int activate(const char *name, const scene_run_opts_t *opts, scene_kind_t only,
                    scene_run_info_t *info, const char **why)
{
    swarm_change_begin(SWARM_SCENE);
    scene_api_lock();
    int st = activate_one(name, opts, only, info, why);
    scene_api_unlock();
    swarm_change_end(SWARM_SCENE);
    return st;
}

static int activate_one(const char *name, const scene_run_opts_t *opts, scene_kind_t only,
                        scene_run_info_t *info, const char **why)
{
    char *json = NULL;
    if (scene_store_read(name, &json, NULL) != ESP_OK) { *why = "no such scene"; return 404; }
    cJSON *doc = cJSON_Parse(json);
    free(json);
    if (!doc) { *why = "scene is corrupt"; return 500; }
    bool sets_power = cJSON_IsBool(cJSON_GetObjectItem(doc, "on"));
    *info = (scene_run_info_t){ false, false, sets_power ? "scene" : opts->on ? "on" : "kept" };
    int st = -1;
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
    st = start_timed(name, &doc, opts, only, info, why);   // ends a running one itself; refused: nothing changes
    if (st < 0) info->clock = has_clock();
    // A plain scene whose start is ahead: the player activates it then.
    if (st < 0 && info->clock && scene_run_wait_plain(name, opts, sets_power)) st = 0;
#else
    (void)only;   // without the player every scene is applied as a plain one
#endif
    if (st < 0) st = activate_plain(name, doc, cap_of(opts), opts->on, why);
    cJSON_Delete(doc);
    return st;
}

int scene_api_activate(const char *name, const char **why)
{
    scene_run_opts_t opts = { .start_at_ms = 0, .has_start_at = false, .on = false, .brightness_cap = -1 };
    scene_run_info_t info;
    return activate(name, &opts, SCENE_ANY, &info, why);
}

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
int scene_api_activate_swarm(const char *name, bool timed, int64_t start_at_ms, bool on, const char **why)
{
    // No brightness cap: the swarm carries none.
    scene_run_opts_t opts = { .start_at_ms = start_at_ms, .has_start_at = start_at_ms > 0,
                              .on = on, .brightness_cap = -1 };
    scene_run_info_t info;
    return activate(name, &opts, timed ? SCENE_TIMED_ONLY : SCENE_PLAIN_ONLY, &info, why);
}
#endif

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
void scene_api_activate_later(const char *name, uint8_t cap, bool on)
{
    const char *why = "failed";
    char *json = NULL;
    cJSON *doc = NULL;
    if (scene_store_read(name, &json, NULL) == ESP_OK) {
        doc = cJSON_Parse(json);
        free(json);
    }
    int st = doc ? activate_plain(name, doc, cap, on, &why) : 404;
    cJSON_Delete(doc);
    if (st) ESP_LOGW(TAG, "scene '%s' not activated at its start: %s", name, doc ? why : "no such scene");
}
#endif

// ---------- next scene (single-button control) ------------------------------

_Static_assert(SCENE_ORDER_NAME_CAP == SCENE_MAX_NAME + 1, "scene_order name size out of step");

typedef struct {
    char (*names)[SCENE_ORDER_NAME_CAP];
    int n;
} name_list_t;

static void collect_cb(const char *name, void *arg)
{
    name_list_t *l = (name_list_t *)arg;
    if (l->n >= SCENE_MAX_COUNT) return;
    snprintf(l->names[l->n++], SCENE_ORDER_NAME_CAP, "%s", name);
}

int scene_api_activate_next(char *out, size_t cap, const char **why)
{
    // ~1 KB: on the heap, callers may run on small task stacks.
    name_list_t l = { .names = malloc(SCENE_MAX_COUNT * sizeof(*l.names)), .n = 0 };
    if (!l.names) { *why = "out of memory"; return 500; }
    if (scene_store_list(collect_cb, &l) < 0) { free(l.names); *why = "out of memory"; return 500; }

    char current[SCENE_MAX_NAME + 1] = {0};
    bool has_current = scene_api_current(current, sizeof(current));
    int next = scene_order_next(l.names, l.n, has_current ? current : NULL);
    if (next < 0) { free(l.names); *why = "no scenes"; return 404; }

    int st = 404;
    for (int tries = 0; tries < l.n; tries++) {
        st = scene_api_activate(l.names[next], why);
        if (st == 0) {
            if (out && cap) snprintf(out, cap, "%s", l.names[next]);
            break;
        }
        ESP_LOGW(TAG, "next: skipping scene '%s': %s", l.names[next], *why);
        next = (next + 1) % l.n;
    }
    free(l.names);
    return st;
}

// ---------- handlers --------------------------------------------------------

typedef struct {
    httpd_req_t *req;
    bool first;
    bool failed;
} list_ctx_t;

// One stored document at a time, so 32 documents of 4 KB never sit in memory
// together: the list is sent in chunks, same JSON as one tree would give.
static void list_cb(const char *name, void *arg)
{
    list_ctx_t *c = (list_ctx_t *)arg;
    if (c->failed) return;
    char *json = NULL;
    size_t len = 0;
    if (scene_store_read(name, &json, &len) != ESP_OK) return;
    cJSON *doc = cJSON_Parse(json);
    if (!doc) { free(json); return; }   // corrupt file: skip rather than fail the list
    cJSON_Delete(doc);
    size_t cap = len + SCENE_MAX_NAME + 32;
    char *out = malloc(cap);
    if (!out) { free(json); c->failed = true; return; }
    int n = snprintf(out, cap, "%s{\"name\":\"%s\",\"scene\":%s}", c->first ? "" : ",", name, json);
    free(json);
    c->first = false;
    if (n < 0 || (size_t)n >= cap || httpd_resp_send_chunk(c->req, out, n) != ESP_OK) c->failed = true;
    free(out);
}

// GET /api/scenes
static esp_err_t scenes_list_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    httpd_resp_set_type(req, "application/json");
    list_ctx_t ctx = { .req = req, .first = true, .failed = false };
    if (httpd_resp_send_chunk(req, "{\"scenes\":[", HTTPD_RESP_USE_STRLEN) != ESP_OK) return ESP_FAIL;
    if (scene_store_list(list_cb, &ctx) < 0) ctx.failed = true;
    if (ctx.failed) return ESP_FAIL;   // the connection is closed; a half list must not look complete
    if (httpd_resp_send_chunk(req, "]}", HTTPD_RESP_USE_STRLEN) != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);
}

// GET /api/scenes/<name>
static esp_err_t scene_get_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    char name[SCENE_MAX_NAME + 1], action[16];
    if (!split_uri(req->uri, name, sizeof(name), action, sizeof(action)) || action[0])
        return send_err_json(req, 404, "no such scene");
    char *json = NULL;
    if (scene_store_read(name, &json, NULL) != ESP_OK) return send_err_json(req, 404, "no such scene");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

// A save without cues, loop and fade replaces the plain fields and keeps the
// timeline stored under that name: the apps that do not know cues save this way.
// Returns 0, or an HTTP status when the stored timeline could not be read: the
// save must then fail rather than overwrite a timed scene with a plain one.
static int keep_stored_timeline(const char *name, cJSON *doc)
{
    char *json = NULL;
    esp_err_t e = scene_store_read(name, &json, NULL);
    if (e == ESP_ERR_NOT_FOUND) return 0;   // nothing stored, nothing to keep
    if (e != ESP_OK) return 500;
    if (!strstr(json, "\"cues\"") && !strstr(json, "\"loop\"") && !strstr(json, "\"fade\"")) {
        free(json);
        return 0;   // a plain scene is stored
    }
    cJSON *old = cJSON_Parse(json);
    free(json);
    if (!old) return 500;
    static const char *keys[] = { "cues", "loop", "fade" };
    int st = 0;
    for (int i = 0; i < 3 && !st; i++) {
        // Moved, not copied: a timeline is up to ~30 KB as a tree.
        cJSON *v = cJSON_DetachItemFromObject(old, keys[i]);
        if (v && !cJSON_AddItemToObject(doc, keys[i], v)) { cJSON_Delete(v); st = 500; }
    }
    cJSON_Delete(old);
    return st;
}

// Saving or deleting the scene that is playing ends its run.
static void end_run_of(const char *name)
{
    char running[SCENE_MAX_NAME + 1];
    if (scene_run_name(running, sizeof(running)) && strcmp(running, name) == 0)
        scene_run_user_change(SCENE_RUN_LOOK);
}

// "cues": [] without loop and fade is a plain document (the apps send it with
// every plain scene): the key goes, no timeline rule applies to it, and the
// timeline stored under that name is not kept.
static bool plain_with_empty_cues(cJSON *doc)
{
    const cJSON *cues = cJSON_GetObjectItem(doc, "cues");
    if (!cJSON_IsArray(cues) || cJSON_GetArraySize(cues) != 0) return false;
    if (cJSON_GetObjectItem(doc, "loop") || cJSON_GetObjectItem(doc, "fade")) return false;
    cJSON_DeleteItemFromObject(doc, "cues");
    return true;
}

// "cues": [] stores nothing; without a loop a fade means nothing either.
static void drop_empty_timeline(cJSON *doc)
{
    const cJSON *cues = cJSON_GetObjectItem(doc, "cues");
    if (cJSON_IsArray(cues) && cJSON_GetArraySize(cues) == 0) cJSON_DeleteItemFromObject(doc, "cues");
    if (!cJSON_GetObjectItem(doc, "loop")) cJSON_DeleteItemFromObject(doc, "fade");
}

// PUT /api/scenes/<name>  body: the scene document
static esp_err_t scene_put_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_CREATOR) != ESP_OK) return ESP_FAIL;
    char name[SCENE_MAX_NAME + 1], action[16];
    bool bad_name = !split_uri(req->uri, name, sizeof(name), action, sizeof(action)) || action[0];
    // A body that will not be used (bad name, or a little over the cap) is
    // read and thrown away first, so the client gets the answer instead of a
    // reset connection.
    if ((bad_name || req->content_len > SCENE_MAX_BYTES) && req->content_len <= 4 * SCENE_MAX_BYTES) {
        char sink[256];
        size_t left = req->content_len;
        while (left > 0) {
            int r = httpd_req_recv(req, sink, left < sizeof sink ? left : sizeof sink);
            if (r <= 0) break;
            left -= (size_t)r;
        }
    }
    if (bad_name) return send_err_json(req, 400, "bad scene name (1-32 of A-Z a-z 0-9 _ -)");
    char *body = recv_body(req, SCENE_MAX_BYTES);
    if (!body) return send_err_json(req, 400, "body missing or too large");
    cJSON *doc = cJSON_Parse(body);
    free(body);
    if (!doc) return send_err_json(req, 400, "invalid JSON");
    // The plain fields first (their own messages), then the merge, then the
    // timeline rules on what will really be stored.
    const char *bad = validate_fields(doc);
    bool plain = !bad && plain_with_empty_cues(doc);
    if (!bad && !plain && !tl_json_has_timeline_keys(doc) && keep_stored_timeline(name, doc))
        { cJSON_Delete(doc); return send_err_json(req, 500, "could not read the stored scene"); }
    if (!bad && !plain) bad = validate_timeline(doc);
    if (bad) { cJSON_Delete(doc); return send_err_json(req, bad == tl_no_memory ? 503 : 400, bad); }
    drop_empty_timeline(doc);
    char *norm = cJSON_PrintUnformatted(doc);   // store normalised
    cJSON_Delete(doc);
    if (!norm) return send_err_json(req, 500, "OOM");
    if (strlen(norm) > SCENE_MAX_BYTES) { free(norm); return send_err_json(req, 400, "scene too large"); }
    esp_err_t err = scene_store_write(name, norm, strlen(norm));
    free(norm);
    if (err == ESP_ERR_NO_MEM) return send_err_json(req, 507, "scene limit reached");
    if (err == JS_STORAGE_FULL) return send_err_json(req, 507, JS_STORAGE_FULL_MSG);
    if (err != ESP_OK)         return send_err_json(req, 500, "write failed");
    end_run_of(name);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

// DELETE /api/scenes/<name>
static esp_err_t scene_delete_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_CREATOR) != ESP_OK) return ESP_FAIL;
    char name[SCENE_MAX_NAME + 1], action[16];
    if (!split_uri(req->uri, name, sizeof(name), action, sizeof(action)) || action[0])
        return send_err_json(req, 404, "no such scene");
    if (scene_store_delete(name) != ESP_OK) return send_err_json(req, 404, "no such scene");
    end_run_of(name);
    cur_load();
    if (strcmp(s_cur_name, name) == 0) cur_set(NULL);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

// The activation body {"startAt": <unix ms>, "on": true}, both optional; no
// body = neither. NULL, or the 400 text. startAt is checked against the clock
// only when the lamp has it (without it startAt is ignored).
static const char *activate_body(httpd_req_t *req, scene_run_opts_t *o)
{
    *o = (scene_run_opts_t){ .start_at_ms = 0, .has_start_at = false, .on = false, .brightness_cap = -1 };
    if (req->content_len == 0) return NULL;
    char *body = recv_body(req, 256);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    const char *bad = cJSON_IsObject(j) ? NULL : "body must be a JSON object";
    const cJSON *at = bad ? NULL : cJSON_GetObjectItem(j, "startAt");
    const cJSON *on = bad ? NULL : cJSON_GetObjectItem(j, "on");
    if (at && (!cJSON_IsNumber(at) || at->valuedouble < 0 || at->valuedouble > 1e15)) {
        bad = "startAt must be a time in milliseconds";
    } else if (at) {
        o->start_at_ms = (int64_t)at->valuedouble;
        o->has_start_at = true;
        time_sync_status_t ts;
        time_sync_get_status(&ts);
        if (ts.synced && o->start_at_ms > ts.now_ms + 60000) bad = "startAt is more than a minute ahead";
    }
    if (!bad && on && !cJSON_IsBool(on)) bad = "on must be true or false";
    if (!bad && on) o->on = cJSON_IsTrue(on);
    cJSON_Delete(j);
    return bad;
}

// POST /api/scenes/<name>/capture | /activate
static esp_err_t scene_post_handler(httpd_req_t *req)
{
    char name[SCENE_MAX_NAME + 1], action[16];
    if (!split_uri(req->uri, name, sizeof(name), action, sizeof(action)))
        return send_err_json(req, 404, "no such scene");

    if (strcmp(action, "capture") == 0) {
        if (pairing_http_check(req, PL_ROLE_CREATOR) != ESP_OK) return ESP_FAIL;
        int held = stored_timeline(name);
        if (held < 0) return send_err_json(req, 500, "could not read the stored scene");
        if (held) return send_err_json(req, 409, "scene has a timeline: capture to a new name");
        cJSON *doc = capture_scene();
        char *json = cJSON_PrintUnformatted(doc);
        if (!json) { cJSON_Delete(doc); return send_err_json(req, 500, "OOM"); }
        esp_err_t err = scene_store_write(name, json, strlen(json));
        free(json);
        if (err == ESP_ERR_NO_MEM) { cJSON_Delete(doc); return send_err_json(req, 507, "scene limit reached"); }
        if (err == JS_STORAGE_FULL) { cJSON_Delete(doc); return send_err_json(req, 507, JS_STORAGE_FULL_MSG); }
        if (err != ESP_OK)         { cJSON_Delete(doc); return send_err_json(req, 500, "write failed"); }
        end_run_of(name);
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "status", "ok");
        cJSON_AddStringToObject(root, "name", name);
        cJSON_AddItemToObject(root, "scene", doc);
        esp_err_t r = send_json(req, root);
        cJSON_Delete(root);
        ESP_LOGI(TAG, "captured scene '%s'", name);
        return r;
    }

    if (strcmp(action, "activate") == 0) {
        if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
        scene_run_opts_t opts;
        const char *why = activate_body(req, &opts);
        if (why) return send_err_json(req, 400, why);
        // An AI key's brightness cap in force for this request (httpd task only).
        uint8_t cap = pairing_clamp_brightness(255);
        opts.brightness_cap = cap < 255 ? cap : -1;
        scene_run_info_t info;
        why = "failed";
        int st = activate(name, &opts, SCENE_ANY, &info, &why);
        if (st) return send_err_json(req, st, why);
        char body[128];
        snprintf(body, sizeof(body),
                 "{\"status\":\"ok\",\"scene\":\"%s\",\"timed\":%s,\"clock\":%s,\"power\":\"%s\"}",
                 name, info.timed ? "true" : "false", info.clock ? "true" : "false", info.power);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, body);
        return ESP_OK;
    }
    return send_err_json(req, 404, "unknown action (capture|activate)");
}

esp_err_t scene_api_register(httpd_handle_t server)
{
    scene_run_register(server);   // GET /api/debug/writes, with the player only
    httpd_uri_t list = { .uri = "/api/scenes",   .method = HTTP_GET,    .handler = scenes_list_handler };
    httpd_uri_t get  = { .uri = "/api/scenes/*", .method = HTTP_GET,    .handler = scene_get_handler };
    httpd_uri_t put  = { .uri = "/api/scenes/*", .method = HTTP_PUT,    .handler = scene_put_handler };
    httpd_uri_t del  = { .uri = "/api/scenes/*", .method = HTTP_DELETE, .handler = scene_delete_handler };
    httpd_uri_t post = { .uri = "/api/scenes/*", .method = HTTP_POST,   .handler = scene_post_handler };
    httpd_register_uri_handler(server, &list);
    httpd_register_uri_handler(server, &get);
    httpd_register_uri_handler(server, &put);
    httpd_register_uri_handler(server, &del);
    httpd_register_uri_handler(server, &post);
    return ESP_OK;
}
