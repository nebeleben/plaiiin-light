#include "js_api.h"
#include "js_storage.h"
#include "js_player.h"
#include "led_control.h"
#include "hardcoded_effects.h"
#include "plbc.h"
#include "config_store.h"
#include "pairing.h"
#include "wormhole.h"
#include "swarm.h"          // PlanV3 V2.5 Task 2 — swarm_notify_state() on play success
#include "scene_run.h"      // a manual change ends a running timed scene
#include "cJSON.h"
#include <stdbool.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "js_api";

// One start or stop of playback at a time. They come from several tasks (a
// request, the swarm worker, the timed-scene player, Bluetooth, buttons), and
// each is several steps: end what plays, set the name, start the player, save
// the selection. Two at once both saw the old player gone, and the second then
// met the first one's player: its start failed ("play failed"), or the effect
// playing was not the one saved as selected. Now the later one waits and wins.
// Order: the scene player's lock and the LED power lock are taken before this
// one (both call js_api_halt / js_api_start_at), so nothing under it may call
// scene_run_user_change() or switch the LEDs' power.
static SemaphoreHandle_t s_stage;
static StaticSemaphore_t s_stage_mem;

static void stage_lock(void)   { if (s_stage) xSemaphoreTake(s_stage, portMAX_DELAY); }
static void stage_unlock(void) { if (s_stage) xSemaphoreGive(s_stage); }

void js_api_init(void)
{
    if (!s_stage) s_stage = xSemaphoreCreateMutexStatic(&s_stage_mem);
}

// The program as .bc bytes in a block of exactly its size (a few hundred
// bytes for a small effect, under 7 KB for the largest), or NULL when memory
// is short. Never a worst-case buffer: this runs while an effect is playing
// and the caller still holds the 7 KB program. The caller frees the block.
static uint8_t *serialize_program(const plbc_program_t *prog, int *n_bc)
{
    size_t need = plbc_serialized_size(prog);
    uint8_t *bc = (uint8_t *)malloc(need);
    if (!bc) return NULL;
    *n_bc = plbc_serialize(prog, bc, need);
    return bc;
}

#define MAX_UPLOAD_BYTES (48 * 1024)

/** Extract name from "/api/js/<name>" or "/api/js/<name>/params". Writes
 *  the name into `out` (NUL-terminated), and returns true if the URI ends
 *  with "/params" (so the caller dispatches to the params handler instead
 *  of the source handler). */
static bool split_uri(const char *uri, char *out, size_t out_cap, bool *is_params)
{
    *is_params = false;
    if (out_cap == 0) return false;
    out[0] = '\0';
    const char *prefix = "/api/js/";
    if (strncmp(uri, prefix, strlen(prefix)) != 0) return false;
    const char *name = uri + strlen(prefix);
    if (*name == 0) return false;
    // Strip trailing "/params" if present.
    size_t len = strlen(name);
    const char *suffix = "/params";
    size_t slen = strlen(suffix);
    if (len > slen && strcmp(name + len - slen, suffix) == 0) {
        *is_params = true;
        len -= slen;
    }
    if (len + 1 > out_cap) return false;
    memcpy(out, name, len);
    out[len] = '\0';
    return out[0] != '\0';
}

/** Back-compat wrapper for the existing source handlers. Returns NULL when
 *  the URI is the params sub-resource so callers naturally fall through to
 *  the dispatcher. */
static const char *name_from_uri(const char *uri)
{
    static char buf[64];
    bool is_params = false;
    if (!split_uri(uri, buf, sizeof(buf), &is_params)) return NULL;
    if (is_params) return NULL;
    return buf;
}

static esp_err_t send_err_json(httpd_req_t *req, int status, const char *msg)
{
    httpd_resp_set_status(req, status == 404 ? "404 Not Found"
                              : status == 400 ? "400 Bad Request"
                              : status == 409 ? "409 Conflict"
                              : "500 Internal Server Error");
    httpd_resp_set_type(req, "application/json");
    char resp[192];
    snprintf(resp, sizeof(resp), "{\"status\":\"error\",\"message\":\"%s\"}", msg);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// GET /api/js -> {"scripts":[...],"playing":"name"|null}
//
// Phase 35: the array is the union of (a) user-uploaded PLBC scripts on
// SPIFFS and (b) hardcoded effects compiled into this firmware for the
// current LAMPOS_FORM. Clients see one flat list and can't tell which is
// which (intentional — keeps the script-picker UI uniform).
int js_api_list_json(char *out, size_t cap)
{
    char scripts[1024];
    esp_err_t err = js_storage_list(scripts, sizeof(scripts));
    if (err != ESP_OK) return -1;

    /* Merge hardcoded names into the array. js_storage_list returns "[…]" or
     * "[]"; we splice each hardcoded name in before the closing bracket, AND
     * we strip any SPIFFS entry whose name collides with a hardcoded one so
     * the client sees one entry, not two. Collisions can happen when a
     * byForm bundle (e.g. effects/tower/fire.js) was flashed alongside a
     * hardcoded effect of the same name (e.g. hardcoded/tower/fire.c). The
     * hardcoded version always wins for play/params; hiding the SPIFFS twin
     * keeps the UI clean. */
    for (size_t hi = 0; hi < hardcoded_effect_count(); hi++) {
        const hardcoded_effect_t *eff = hardcoded_effect_at(hi);
        if (!eff || !eff->name) continue;
        size_t nlen = strlen(eff->name);
        /* Look for "<name>" (quoted) and remove it along with one adjacent comma. */
        char needle[80];
        snprintf(needle, sizeof(needle), "\"%s\"", eff->name);
        char *hit = strstr(scripts, needle);
        if (!hit) continue;
        size_t hit_len = strlen(needle);
        char *after = hit + hit_len;
        /* Eat the trailing comma if present; otherwise the preceding comma. */
        if (*after == ',') {
            after++;
        } else if (hit > scripts && hit[-1] == ',') {
            hit--; hit_len++;
        }
        size_t tail = strlen(after) + 1;  /* include trailing NUL */
        memmove(hit, after, tail);
        (void)nlen;
    }

    size_t n = strlen(scripts);
    if (n >= 2 && scripts[n - 1] == ']') {
        size_t pos = n - 1;  /* index of ']' */
        bool empty = (n == 2);
        for (size_t i = 0; i < hardcoded_effect_count(); i++) {
            const hardcoded_effect_t *eff = hardcoded_effect_at(i);
            if (!eff) continue;
            int add = snprintf(scripts + pos, sizeof(scripts) - pos,
                               "%s\"%s\"", (empty && i == 0) ? "" : ",", eff->name);
            if (add < 0 || (size_t)(pos + add) >= sizeof(scripts) - 1) break;
            pos += add;
        }
        scripts[pos++] = ']';
        scripts[pos] = '\0';
    }

    const char *playing = js_api_current_name();
    int written;
    if (playing) {
        written = snprintf(out, cap, "{\"scripts\":%s,\"playing\":\"%s\"}", scripts, playing);
    } else {
        written = snprintf(out, cap, "{\"scripts\":%s,\"playing\":null}", scripts);
    }
    if (written < 0 || (size_t)written >= cap) return -1;
    return written;
}

// Agent-facing metadata for a stored script, read from its header comment.
// Explicit directives win:   // @description <sentence>   // @tags a,b,c
// Otherwise the leading `//` comment block (every effect we ship opens with
// one) becomes the description, cut at ~160 chars on a word boundary — so a
// user-uploaded script is self-describing with zero ceremony.
static void script_meta(const char *name, char *desc, size_t dcap,
                        char *tags, size_t tcap)
{
    desc[0] = 0; tags[0] = 0;
    char head[768];
    if (js_storage_read_head(name, head, sizeof(head)) != ESP_OK) return;

    bool explicit_desc = false, in_lead = true;
    size_t dl = 0;
    char *save;
    for (char *line = strtok_r(head, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        while (*line == ' ' || *line == '\t') line++;
        size_t L = strlen(line);
        while (L && (line[L - 1] == '\r' || line[L - 1] == ' ')) line[--L] = 0;
        if (strncmp(line, "//", 2) != 0) {
            if (L) in_lead = false;         // first code/blank-ish line ends the block
            else in_lead = false;           // a blank line ends it too
            continue;
        }
        const char *t = line + 2;
        while (*t == ' ' || *t == '\t') t++;
        if (strncmp(t, "@description", 12) == 0 && (t[12] == ' ' || t[12] == '\t')) {
            t += 12; while (*t == ' ' || *t == '\t') t++;
            snprintf(desc, dcap, "%s", t); explicit_desc = true; continue;
        }
        if (strncmp(t, "@tags", 5) == 0 && (t[5] == ' ' || t[5] == '\t')) {
            t += 5; while (*t == ' ' || *t == '\t') t++;
            snprintf(tags, tcap, "%s", t); continue;
        }
        if (*t == '@') continue;             // any other directive
        if (explicit_desc || !in_lead) continue;
        // Accumulate the leading comment block as the fallback description.
        size_t tl = strlen(t);
        if (!tl) continue;
        if (dl && dl < dcap - 1) desc[dl++] = ' ';
        size_t room = dcap - 1 - dl;
        if (tl > room) tl = room;
        memcpy(desc + dl, t, tl); dl += tl; desc[dl] = 0;
    }
    // Fallback hit the cap: back up to the last word boundary.
    if (!explicit_desc && dl >= dcap - 1) {
        char *sp = strrchr(desc, ' ');
        if (sp && sp > desc + 40) *sp = 0;
    }
}

// GET /api/js -> {"scripts":[...],"playing":...,"effects":[{...}]}
//
// `scripts` + `playing` are the legacy shape (shared with the BLE path via
// js_api_list_json and parsed as a plain name array by every shipped client),
// so they are untouched. `effects` is ADDITIVE: one object per `scripts`
// entry, same order, carrying what an agent needs to pick an effect by intent:
//   {name, description, tags:[...], source:"hardcoded"|"script"}
// Hardcoded effects take theirs from the generated registry (// @description
// / // @tags in the .c); stored scripts from their header comment.
static esp_err_t list_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    char legacy[1200];
    if (js_api_list_json(legacy, sizeof(legacy)) < 0)
        return send_err_json(req, 500, "list failed");
    cJSON *root = cJSON_Parse(legacy);
    if (!root) return send_err_json(req, 500, "list failed");

    cJSON *scripts = cJSON_GetObjectItem(root, "scripts");
    cJSON *effects = cJSON_AddArrayToObject(root, "effects");
    cJSON *it;
    cJSON_ArrayForEach(it, scripts) {
        if (!cJSON_IsString(it) || !it->valuestring) continue;
        const char *name = it->valuestring;
        const hardcoded_effect_t *hc = hardcoded_effect_find(name);
        char desc[161], tags[128];
        if (hc) {
            snprintf(desc, sizeof(desc), "%s", hc->description ? hc->description : "");
            snprintf(tags, sizeof(tags), "%s", hc->tags ? hc->tags : "");
        } else {
            script_meta(name, desc, sizeof(desc), tags, sizeof(tags));
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", name);
        cJSON_AddStringToObject(o, "description", desc);
        cJSON *ta = cJSON_AddArrayToObject(o, "tags");
        char *save;
        for (char *tk = strtok_r(tags, ",", &save); tk; tk = strtok_r(NULL, ",", &save)) {
            while (*tk == ' ') tk++;
            size_t L = strlen(tk);
            while (L && tk[L - 1] == ' ') tk[--L] = 0;
            if (L) cJSON_AddItemToArray(ta, cJSON_CreateString(tk));
        }
        cJSON_AddStringToObject(o, "source", hc ? "hardcoded" : "script");
        cJSON_AddItemToArray(effects, o);
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) return send_err_json(req, 500, "OOM");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);
    free(out);
    return ESP_OK;
}

// GET /api/js/<name>            -> script source as text/javascript
// Shared param schema + apply logic, used by both the HTTP handlers below and
// the BLE script-params characteristic. `name` is a hardcoded effect or a
// stored .bc script.
int js_api_params_json(const char *name, char *buf, size_t cap)
{
    if (!name || !name[0]) return -1;
    const hardcoded_effect_t *hc_eff = hardcoded_effect_find(name);
    if (hc_eff) {
        return hc_eff->get_params_json(buf, cap);
    }
    void *bc = NULL; size_t bc_len = 0;
    if (js_storage_read_bc(name, &bc, &bc_len) != ESP_OK) return -1;
    plbc_program_t *prog = (plbc_program_t *)calloc(1, sizeof(*prog));
    if (!prog) { free(bc); return -1; }
    char perr[64] = {0};
    if (plbc_load(bc, bc_len, prog, perr, sizeof(perr)) != ESP_OK) {
        free(bc); free(prog); return -1;
    }
    free(bc);
    /* Compact (no descriptions): this helper feeds the BLE script-params
     * characteristic, whose GATT long-read tops out near 1 KB. Descriptions are
     * the bulk of the payload and only drive hover tooltips, so the dashboard
     * Tune knobs work without them. HTTP /api/js/<name>/params keeps them. */
    int n = plbc_params_to_json_ex(prog, buf, cap, false);
    free(prog);
    return n;
}

// Saves a params patch to the effect (its .bc, or NVS for a hardcoded one);
// `live` also pushes it into the running effect and announces it to the swarm.
static esp_err_t apply_params(const char *name, const char *body, size_t len, bool live)
{
    if (!name || !name[0]) return ESP_ERR_NOT_FOUND;
    const hardcoded_effect_t *hc_eff = hardcoded_effect_find(name);
    if (hc_eff) {
        hc_eff->apply_params_json(body, len);
        if (live) swarm_notify_params(name);   // tunes follow in the swarm
        return ESP_OK;
    }
    void *bc = NULL; size_t bc_len = 0;
    esp_err_t rerr = js_storage_read_bc(name, &bc, &bc_len);
    if (rerr == ESP_ERR_NOT_FOUND) return ESP_ERR_NOT_FOUND;
    if (rerr != ESP_OK) return ESP_FAIL;
    plbc_program_t *prog = (plbc_program_t *)calloc(1, sizeof(*prog));
    if (!prog) { free(bc); return ESP_FAIL; }
    char perr[64] = {0};
    if (plbc_load(bc, bc_len, prog, perr, sizeof(perr)) != ESP_OK) {
        free(bc); free(prog); return ESP_FAIL;
    }
    free(bc);
    plbc_apply_params_json(prog, body, len);
    int n_bc = 0;
    uint8_t *out_bc = serialize_program(prog, &n_bc);
    if (!out_bc) { free(prog); return ESP_FAIL; }
    if (n_bc > 0) js_storage_write_bc(name, out_bc, (size_t)n_bc);
    free(out_bc);
    free(prog);
    if (!live) return ESP_OK;
    /* Push live values into the running player if it's playing this script. */
    js_player_apply_params_json(name, body, len);
    swarm_notify_params(name);   // tunes follow in the swarm
    return ESP_OK;
}

esp_err_t js_api_apply_params(const char *name, const char *body, size_t len)
{
    scene_run_user_change(SCENE_RUN_LOOK);
    return apply_params(name, body, len, true);
}

esp_err_t js_api_save_params(const char *name, const char *json)
{
    return apply_params(name, json, strlen(json), false);
}

// GET /api/js/<name>/params     -> {"items":[{"name":..,"min":..,...}]}
static esp_err_t read_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    char name[64];
    bool is_params = false;
    if (!split_uri(req->uri, name, sizeof(name), &is_params)) {
        return send_err_json(req, 400, "missing name");
    }
    /* Phase 35 — hardcoded effects: serve params from the descriptor;
     * source and .bc don't exist, return 404 with a clear message so the
     * client can tell "missing" from "is a builtin". */
    const hardcoded_effect_t *hc_eff = hardcoded_effect_find(name);
    if (hc_eff) {
        if (is_params) {
            char buf[2048];
            int n = hc_eff->get_params_json(buf, sizeof(buf));
            if (n <= 0) return send_err_json(req, 500, "params encode failed");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_send(req, buf, n);
            return ESP_OK;
        }
        return send_err_json(req, 404, "no source (hardcoded effect)");
    }
    if (is_params) {
        /* Phase 23 — schema lives in the compiled .bc. Load it, emit JSON
         * via PLBC. Works for any script in storage, not just the running
         * one (the player keeps its own copy in memory). */
        void *bc = NULL; size_t bc_len = 0;
        esp_err_t err = js_storage_read_bc(name, &bc, &bc_len);
        if (err == ESP_ERR_NOT_FOUND) return send_err_json(req, 404, "not found");
        if (err != ESP_OK) return send_err_json(req, 500, "read failed");
        plbc_program_t *prog = (plbc_program_t *)calloc(1, sizeof(*prog));
        if (!prog) { free(bc); return send_err_json(req, 500, "oom"); }
        char perr[64] = {0};
        if (plbc_load(bc, bc_len, prog, perr, sizeof(perr)) != ESP_OK) {
            free(bc); free(prog);
            return send_err_json(req, 500, perr[0] ? perr : "load failed");
        }
        free(bc);
        char buf[2048];
        int n = plbc_params_to_json(prog, buf, sizeof(buf));
        free(prog);
        if (n <= 0) return send_err_json(req, 500, "params encode failed");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, buf, n);
        return ESP_OK;
    }
    /* Phase 23 — GET /api/js/<name>.bc returns the raw bytecode. We strip
     * the `.bc` suffix in split_uri's output if present here, but for the
     * regular .js case the name has no extension and we serve the source. */
    size_t nlen = strlen(name);
    if (nlen > 3 && strcmp(name + nlen - 3, ".bc") == 0) {
        char base[64]; size_t bl = nlen - 3;
        if (bl >= sizeof(base)) return send_err_json(req, 400, "name too long");
        memcpy(base, name, bl); base[bl] = 0;
        void *bc = NULL; size_t bc_len = 0;
        esp_err_t err = js_storage_read_bc(base, &bc, &bc_len);
        if (err == ESP_ERR_NOT_FOUND) return send_err_json(req, 404, "not found");
        if (err != ESP_OK) return send_err_json(req, 500, "read failed");
        httpd_resp_set_type(req, "application/octet-stream");
        httpd_resp_send(req, bc, bc_len);
        free(bc);
        return ESP_OK;
    }
    char *source = NULL;
    size_t len = 0;
    esp_err_t err = js_storage_read(name, &source, &len);
    if (err == ESP_ERR_NOT_FOUND) return send_err_json(req, 404, "not found");
    if (err != ESP_OK) return send_err_json(req, 500, "read failed");
    httpd_resp_set_type(req, "text/javascript");
    httpd_resp_send(req, source, len);
    free(source);
    return ESP_OK;
}

static esp_err_t receive_body(httpd_req_t *req, char **out, size_t *len_out)
{
    int content_len = req->content_len;
    if (content_len <= 0 || content_len > MAX_UPLOAD_BYTES) return ESP_ERR_INVALID_SIZE;
    char *buf = (char *)malloc(content_len + 1);
    if (!buf) return ESP_ERR_NO_MEM;
    int received = 0;
    while (received < content_len) {
        int ret = httpd_req_recv(req, buf + received, content_len - received);
        if (ret <= 0) { free(buf); return ESP_FAIL; }
        received += ret;
    }
    buf[content_len] = 0;
    *out = buf;
    *len_out = content_len;
    return ESP_OK;
}

/* What a write answers for a name no effect can be stored under. */
static const char *BAD_NAME = "bad effect name (1-32 of A-Z a-z 0-9 _ - .)";

int js_api_write_script(const char *name, const char *body, size_t len,
                        char *err_buf, size_t err_len)
{
    if (!js_storage_name_ok(name)) {
        if (err_buf && err_len) snprintf(err_buf, err_len, "%s", BAD_NAME);
        return 0;
    }
    /* Phase 23 — compile to bytecode in place. Store both .js (source of
     * truth for editing) and .bc (what the runtime player loads). If the
     * compile fails we DON'T write the .js — keeping disk consistent. */
    plbc_program_t *prog = (plbc_program_t *)calloc(1, sizeof(*prog));
    if (!prog) {
        if (err_buf && err_len) snprintf(err_buf, err_len, "oom");
        return 0;
    }
    char cerr[128] = {0};
    esp_err_t err = plbc_compile(body, len, prog, cerr, sizeof(cerr));
    if (err != ESP_OK) {
        free(prog);
        if (err_buf && err_len) snprintf(err_buf, err_len, "compile: %s", cerr[0] ? cerr : "?");
        return 0;
    }
    int n_bc = 0;
    uint8_t *bc = serialize_program(prog, &n_bc);
    if (!bc) { free(prog); if (err_buf && err_len) snprintf(err_buf, err_len, "oom"); return 0; }
    free(prog);
    if (n_bc <= 0) {
        free(bc);
        if (err_buf && err_len) snprintf(err_buf, err_len, "bytecode too large");
        return 0;
    }
    /* Source and bytecode go in together: if either can't be stored, the
     * effect that was stored under this name stays as it was. */
    err = js_storage_write_effect(name, body, len, bc, (size_t)n_bc);
    free(bc);
    if (err != ESP_OK) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "%s",
                     err == ESP_ERR_NOT_FINISHED ? "write .bc failed" : "write .js failed");
        }
        return 0;
    }
    return 1;
}

// PUT /api/js/<name>            body: raw JS source
// PUT /api/js/<name>/params     body: {"name":value,...} — partial OK
static esp_err_t write_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_CREATOR) != ESP_OK) return ESP_FAIL;
    char name[64];
    bool is_params = false;
    if (!split_uri(req->uri, name, sizeof(name), &is_params)) {
        // No name, or one too long even to look at. The body is read and
        // thrown away first, so the client gets the answer instead of a reset
        // connection.
        char sink[256];
        size_t left = req->content_len <= 64 * 1024 ? req->content_len : 0;
        while (left > 0) {
            int r = httpd_req_recv(req, sink, left < sizeof sink ? left : sizeof sink);
            if (r <= 0) break;
            left -= (size_t)r;
        }
        bool none = strcmp(req->uri, "/api/js/") == 0;
        return send_err_json(req, 400, none ? "missing name" : BAD_NAME);
    }
    char *body = NULL; size_t body_len = 0;
    esp_err_t err = receive_body(req, &body, &body_len);
    if (err != ESP_OK) return send_err_json(req, 400, "bad body");

    /* Phase 35 — hardcoded-effect collision: PUT /api/js/<hc_name> is
     * forbidden (409); PUT /api/js/<hc_name>/params is routed to the
     * descriptor (and persisted to NVS by its generated apply helper).
     * If the live runtime is playing this effect, it picks up the new
     * values on its next render_frame because they live in a writable
     * global the effect reads each frame. */
    if (is_params) scene_run_user_change(SCENE_RUN_LOOK);
    const hardcoded_effect_t *hc_eff = hardcoded_effect_find(name);
    if (hc_eff) {
        if (is_params) {
            int applied = hc_eff->apply_params_json(body, body_len);
            (void)applied;
            swarm_notify_params(name);   // tunes follow in the swarm
            char buf[2048];
            int n = hc_eff->get_params_json(buf, sizeof(buf));
            free(body);
            if (n <= 0) return send_err_json(req, 500, "params encode failed");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_send(req, buf, n);
            return ESP_OK;
        }
        free(body);
        return send_err_json(req, 409, "name reserved (hardcoded effect)");
    }

    if (is_params) {
        /* Phase 23 — load .bc, apply JSON patch, re-serialize. */
        void *bc = NULL; size_t bc_len = 0;
        esp_err_t rerr = js_storage_read_bc(name, &bc, &bc_len);
        if (rerr == ESP_ERR_NOT_FOUND) { free(body); return send_err_json(req, 404, "not found"); }
        if (rerr != ESP_OK)            { free(body); return send_err_json(req, 500, "read failed"); }
        plbc_program_t *prog = (plbc_program_t *)calloc(1, sizeof(*prog));
        if (!prog) { free(bc); free(body); return send_err_json(req, 500, "oom"); }
        char perr[64] = {0};
        if (plbc_load(bc, bc_len, prog, perr, sizeof(perr)) != ESP_OK) {
            free(bc); free(prog); free(body);
            return send_err_json(req, 500, perr[0] ? perr : "load failed");
        }
        free(bc);
        plbc_apply_params_json(prog, body, body_len);
        int n_bc = 0;
        uint8_t *out_bc = serialize_program(prog, &n_bc);
        if (!out_bc) { free(prog); free(body); return send_err_json(req, 500, "oom"); }
        if (n_bc > 0) js_storage_write_bc(name, out_bc, (size_t)n_bc);
        free(out_bc);
        /* Push live values into the running player if it's playing this script. */
        js_player_apply_params_json(name, body, body_len);
        free(body);
        swarm_notify_params(name);   // tunes follow in the swarm
        char buf[2048];
        int n = plbc_params_to_json(prog, buf, sizeof(buf));
        free(prog);
        if (n <= 0) return send_err_json(req, 500, "params encode failed");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, buf, n);
        return ESP_OK;
    }

    char errbuf[160] = {0};
    int ok = js_api_write_script(name, body, body_len, errbuf, sizeof(errbuf));
    free(body);
    if (!ok) {
        bool is_validation = strncmp(errbuf, "compile", 7) == 0 || strncmp(errbuf, "validation", 10) == 0
                          || strcmp(errbuf, BAD_NAME) == 0;
        return send_err_json(req, is_validation ? 400 : 500, errbuf);
    }
    httpd_resp_set_type(req, "application/json");
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"name\":\"%s\"}", name);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* Phase 23 — POST /api/js/compile  body: raw JS source
 *
 * Compiles without saving. Returns the bytecode as application/octet-stream
 * on success, or a JSON error body on failure. macOS preview uses this to
 * run new scripts in its Swift VM without round-tripping a save. */
static esp_err_t compile_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_CREATOR) != ESP_OK) return ESP_FAIL;
    char *body = NULL; size_t body_len = 0;
    esp_err_t err = receive_body(req, &body, &body_len);
    if (err != ESP_OK) return send_err_json(req, 400, "bad body");
    plbc_program_t *prog = (plbc_program_t *)calloc(1, sizeof(*prog));
    if (!prog) { free(body); return send_err_json(req, 500, "oom"); }
    char cerr[128] = {0};
    err = plbc_compile(body, body_len, prog, cerr, sizeof(cerr));
    free(body);
    if (err != ESP_OK) {
        free(prog);
        return send_err_json(req, 400, cerr[0] ? cerr : "compile failed");
    }
    int n = 0;
    uint8_t *bc = serialize_program(prog, &n);
    if (!bc) { free(prog); return send_err_json(req, 500, "oom"); }
    free(prog);
    if (n <= 0) { free(bc); return send_err_json(req, 500, "bytecode too large"); }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_send(req, (const char *)bc, n);
    free(bc);
    return ESP_OK;
}

// POST /api/js/validate    body: raw JS source
//   200  {"status":"ok"}
//   400  {"status":"error","message":"<reason>"}
//
// Lets clients pre-flight a script through the same `js_player_validate`
// pass that gatekeeps PUT /api/js/<name>, without committing it to NVS.
// Phase 21 — the "device is master" handshake: if validate rejects it,
// no client should save it or run it locally.
static esp_err_t validate_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_CREATOR) != ESP_OK) return ESP_FAIL;
    char *body = NULL; size_t body_len = 0;
    esp_err_t err = receive_body(req, &body, &body_len);
    if (err != ESP_OK) return send_err_json(req, 400, "bad body");
    const char *verr = NULL;
    esp_err_t code = js_player_validate(body, &verr);
    free(body);
    if (code != ESP_OK) {
        // js_player_validate writes a short, ASCII-only reason; safe to embed
        // directly. Keep the buffer modest — we're only mirroring one phrase.
        char msg[160];
        snprintf(msg, sizeof(msg), "%s", verr ? verr : "validation failed");
        return send_err_json(req, 400, msg);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

// DELETE /api/js/<name>
static esp_err_t delete_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_CREATOR) != ESP_OK) return ESP_FAIL;
    const char *name = name_from_uri(req->uri);
    if (!name) return send_err_json(req, 400, "missing name");
    esp_err_t err = js_api_delete_script(name);
    if (err == ESP_ERR_INVALID_STATE) return send_err_json(req, 409, "name reserved (hardcoded effect)");
    if (err == ESP_ERR_NOT_FOUND) return send_err_json(req, 404, "not found");
    if (err != ESP_OK) return send_err_json(req, 500, "delete failed");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

esp_err_t js_api_delete_script(const char *name)
{
    if (!name || !name[0]) return ESP_ERR_INVALID_ARG;
    /* Hardcoded effects can't be deleted — they live in firmware. */
    if (hardcoded_effect_find(name)) return ESP_ERR_INVALID_STATE;
    esp_err_t err = js_storage_remove(name);
    if (err != ESP_OK) return err;  /* ESP_ERR_NOT_FOUND or a real failure */
    /* Drop the .bc alongside the .js. Best-effort — missing .bc is fine. */
    js_storage_remove_bc(name);
    return ESP_OK;
}

esp_err_t js_api_play(const char *name, int fps)
{
    return js_api_play_ex(name, fps, true);
}

// Ends whichever runtime is live. Caller holds the stage lock.
static void halt_locked(void)
{
    js_player_stop();
    js_player_set_current_name(NULL);
    hardcoded_runtime_stop();
}

// js_api_play_ex without the end of a running timed scene. Caller holds the
// stage lock.
static esp_err_t play_locked(const char *name, int fps, bool autoswitch)
{
    if (fps <= 0) fps = JS_DEFAULT_FPS;

    /* Phase 35 — hardcoded effects take precedence by name. Stop whichever
     * runtime is live so the next start sees a clean stage. */
    const hardcoded_effect_t *hc = hardcoded_effect_find(name);

    /* Changing the effect never turns the lamp on; only the user does (power
     * on, or a scene that sets "on"). While off, playing just selects the
     * effect: it's persisted, and power-on starts it (light_api_apply_power
     * -> js_api_play_selected). Starting the player here used to set the LEDs'
     * power flag without a fade-in, so the lamp stayed dark while
     * /api/state reported it on. */
    if (!led_control_is_on()) {
        if (!hc && !js_storage_exists(name)) return ESP_ERR_NOT_FOUND;
        halt_locked();
        config_store_set_str(CONFIG_KEY_CURRENT_JS, name);
        swarm_notify_state();
        return ESP_OK;
    }

    if (hc) {
        js_player_stop();
        js_player_set_current_name(NULL);
        esp_err_t err = hardcoded_runtime_start(hc, fps);
        if (err != ESP_OK) return err;
        config_store_set_str(CONFIG_KEY_CURRENT_JS, name);
        // PlanV3 V2.5 — covers js_api_play/play_next/play_prev's success
        // path (all funnel through here); no-op if not an active swarm
        // member, or while applying a received swarm snapshot.
        swarm_notify_state();
        return ESP_OK;
    }

    /* Phase 23 — verify the .bc exists before starting. Player reads .bc
     * directly so the source body isn't needed here. */
    if (!js_storage_exists(name)) return ESP_ERR_NOT_FOUND;
    void *probe = NULL; size_t probe_len = 0;
    esp_err_t err = js_storage_read_bc(name, &probe, &probe_len);
    if (err == ESP_ERR_NOT_FOUND) return ESP_ERR_NOT_FOUND;
    if (err != ESP_OK) return err;

    /* Phase 41 — auto-switch the wormhole render mode to the effect's declared
     * @mode BEFORE the player inits its render grid. A cheap no-op on every
     * other form; effects with no @mode (mode < 0) leave wh_mode untouched, and
     * a mirror hint that fails the geometry gate falls back to strip inside
     * wormhole_apply_effect_mode(). The mode is read straight from the .bc we
     * just loaded as a play probe, so there's no extra disk read. */
    if (autoswitch && wormhole_is_wormhole()) {
        plbc_program_t *probe_prog = (plbc_program_t *)calloc(1, sizeof(*probe_prog));
        if (probe_prog) {
            if (plbc_load(probe, probe_len, probe_prog, NULL, 0) == ESP_OK
                && probe_prog->mode >= 0) {
                wormhole_apply_effect_mode((wormhole_mode_t)probe_prog->mode);
            }
            free(probe_prog);
        }
    }
    free(probe);

    /* Stop a hardcoded effect if one is running. */
    hardcoded_runtime_stop();
    /* Order matters — set_current_name must run before start so the player
     * task sees the right name when it loads the .bc. */
    js_player_set_current_name(name);
    err = js_player_start(NULL, fps);
    if (err != ESP_OK) return err;
    config_store_set_str(CONFIG_KEY_CURRENT_JS, name);
    swarm_notify_state();   // PlanV3 V2.5 — see the hardcoded-effect branch above
    return ESP_OK;
}

esp_err_t js_api_play_ex(const char *name, int fps, bool autoswitch)
{
    scene_run_user_change(SCENE_RUN_LOOK);
    if (!name || !name[0]) return ESP_ERR_INVALID_ARG;
    stage_lock();
    esp_err_t err = play_locked(name, fps, autoswitch);
    stage_unlock();
    return err;
}

// True when the effect saved as selected plays already; its name goes into
// `name` ("" when none is selected). Caller holds the stage lock.
static bool selected_plays(char *name, size_t cap)
{
    config_get_str_or(CONFIG_KEY_CURRENT_JS, name, cap, "");
    const char *cur = js_api_current_name();
    return name[0] && js_api_is_running() && cur && strcmp(cur, name) == 0;
}

esp_err_t js_api_play_selected(void)
{
    // Read and started in one go: an effect started on another task meanwhile
    // is the selected one, not to be replaced by the one before it.
    char name[64] = {0};
    stage_lock();
    bool plays = selected_plays(name, sizeof(name));
    stage_unlock();
    if (plays) return ESP_OK;
    if (!name[0]) return ESP_ERR_NOT_FOUND;
    scene_run_user_change(SCENE_RUN_LOOK);   // as any start does; never under the lock
    stage_lock();
    esp_err_t err = selected_plays(name, sizeof(name)) ? ESP_OK
                  : name[0] ? play_locked(name, JS_DEFAULT_FPS, true) : ESP_ERR_NOT_FOUND;
    stage_unlock();
    return err;
}

// POST /api/play  body: {"file":"sparkle","fps":10}
static esp_err_t play_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    char buf[192] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) return send_err_json(req, 400, "no body");

    // Parse "file":"name"
    const char *p = strstr(buf, "\"file\"");
    if (!p) return send_err_json(req, 400, "file missing");
    p = strchr(p, ':');
    if (!p) return send_err_json(req, 400, "file missing");
    p = strchr(p, '"');
    if (!p) return send_err_json(req, 400, "file missing");
    p++;
    const char *end = strchr(p, '"');
    if (!end) return send_err_json(req, 400, "file missing");
    char name[64] = {0};
    size_t n = end - p;
    if (n >= sizeof(name)) return send_err_json(req, 400, "name too long");
    memcpy(name, p, n);

    int fps = JS_DEFAULT_FPS;
    const char *fp = strstr(buf, "\"fps\"");
    if (fp) {
        fp = strchr(fp, ':');
        if (fp) fps = atoi(fp + 1);
    }

    esp_err_t err = js_api_play(name, fps);
    if (err == ESP_ERR_NOT_FOUND) return send_err_json(req, 404, "script not found");
    if (err != ESP_OK) return send_err_json(req, 500, "play failed");

    httpd_resp_set_type(req, "application/json");
    char resp[160];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"playing\":\"%s\",\"fps\":%d}", name, fps);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* Phase 35 — qsort callback for char[N] alphabetical order. */
static int playable_cmp(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

/* Phase 35 — assemble the next/prev playlist: SPIFFS PLBC scripts MINUS any
 * whose name collides with a hardcoded effect, plus all hardcoded effects.
 * Same merge js_api's list_handler does for /api/js, just in a sortable form
 * so next/prev iterates the same set the picker shows. */
static int collect_playable_sorted(char (*out)[64], int max_names)
{
    int n = js_storage_collect_sorted(out, max_names);
    /* Drop SPIFFS entries shadowed by a hardcoded effect. */
    int kept = 0;
    for (int i = 0; i < n; i++) {
        if (hardcoded_effect_find(out[i])) continue;
        if (kept != i) memcpy(out[kept], out[i], sizeof(out[0]));
        kept++;
    }
    n = kept;
    /* Append hardcoded effects (capacity permitting). */
    for (size_t hi = 0; hi < hardcoded_effect_count() && n < max_names; hi++) {
        const hardcoded_effect_t *eff = hardcoded_effect_at(hi);
        if (!eff || !eff->name) continue;
        snprintf(out[n], sizeof(out[0]), "%s", eff->name);
        n++;
    }
    qsort(out, n, sizeof(out[0]), playable_cmp);
    return n;
}

/// Move to the next or previous script in alphabetical order. Wraps around.
/// `direction` is +1 (next) or -1 (prev). Returns the chosen name (or empty
/// string + ESP_ERR_NOT_FOUND if the library is empty).
static esp_err_t advance_script(int direction, char *out_name, size_t out_len)
{
    // 48 × 64 = 3 KB. Heap-allocate rather than stacking it: BLE play-next/prev
    // runs this on the NimBLE host task, whose stack is only 4 KB (vs the HTTP
    // server task's 16 KB), so a 3 KB stack frame overflows and crashes the
    // radio. malloc keeps every caller — BLE and HTTP — safe.
    char (*names)[64] = malloc(48 * sizeof(*names));
    if (!names) return ESP_ERR_NO_MEM;
    int n = collect_playable_sorted(names, 48);
    if (n == 0) { free(names); return ESP_ERR_NOT_FOUND; }

    /* Phase 35 — current must come from the runtime-agnostic accessor so a
     * hardcoded effect (e.g. dynfire) actually appears as "current" and the
     * walker advances FROM it, not from whatever PLBC script was last live. */
    const char *current = js_api_current_name();
    // `persisted` lives at function scope: `current` may point into it and is
    // read below, past the if-block that fills it.
    char persisted[64] = {0};
    if (!current || !current[0]) {
        config_get_str_or(CONFIG_KEY_CURRENT_JS, persisted, sizeof(persisted), "");
        current = persisted[0] ? persisted : NULL;
    }

    int idx = -1;
    if (current) {
        for (int i = 0; i < n; i++) {
            if (strcmp(names[i], current) == 0) { idx = i; break; }
        }
    }
    int next;
    if (idx < 0) {
        // Nothing playing → start from the first / last entry depending on direction.
        next = (direction > 0) ? 0 : (n - 1);
    } else {
        next = (idx + direction + n) % n;
    }
    // Skip past any entry that fails to play (e.g. a .js whose .bc never
    // compiled) so one broken script can't wall off the carousel — the walker
    // steps in `direction` until a script actually starts. js_api_play()
    // rejects an unplayable name (missing .bc → ESP_ERR_NOT_FOUND) *before* it
    // stops the running effect, so these probes don't disturb playback. We try
    // at most n entries; the current script is itself playable, so the loop
    // always resolves (worst case, back to what was already playing).
    esp_err_t rc = ESP_ERR_NOT_FOUND;
    for (int tries = 0; tries < n; tries++) {
        rc = js_api_play(names[next], JS_DEFAULT_FPS);
        if (rc == ESP_OK) {
            snprintf(out_name, out_len, "%s", names[next]);
            break;
        }
        next = (next + direction + n) % n;
    }
    free(names);
    return rc;
}

esp_err_t js_api_play_next(char *out_name, size_t out_len)
{
    return advance_script(+1, out_name, out_len);
}

esp_err_t js_api_play_prev(char *out_name, size_t out_len)
{
    return advance_script(-1, out_name, out_len);
}

void js_api_stop(void)
{
    scene_run_user_change(SCENE_RUN_LOOK);
    js_api_halt();
}

void js_api_halt(void)
{
    stage_lock();
    halt_locked();
    stage_unlock();
}

// `called`: the esp_log_timestamp() elapsed_ms belongs to. Caller holds the
// stage lock.
static esp_err_t start_at_locked(const char *name, uint32_t called, uint32_t elapsed_ms, uint32_t seed,
                                 const char *params_json)
{
    const hardcoded_effect_t *hc = hardcoded_effect_find(name);
    if (hc) {
        js_player_stop();
        js_player_set_current_name(NULL);
        return hardcoded_runtime_start_at(hc, JS_DEFAULT_FPS, elapsed_ms + (esp_log_timestamp() - called), params_json);
    }
    if (!js_storage_bc_exists(name)) return ESP_ERR_NOT_FOUND;
    hardcoded_runtime_stop();
    js_player_set_current_name(name);
    return js_player_start_at(JS_DEFAULT_FPS, elapsed_ms + (esp_log_timestamp() - called), seed, params_json);
}

esp_err_t js_api_start_at(const char *name, uint32_t elapsed_ms, uint32_t seed, const char *params_json)
{
    // elapsed_ms is the effect's clock now: the time another start and the
    // other player take to end goes on top, or the effect would run behind.
    uint32_t called = esp_log_timestamp();
    stage_lock();
    esp_err_t err = start_at_locked(name, called, elapsed_ms, seed, params_json);
    stage_unlock();
    return err;
}

esp_err_t js_api_resume_at_boot(void)
{
    char name[64] = {0};
    stage_lock();
    esp_err_t err = ESP_OK;
    if (!js_api_is_running()) {   // else a request or the swarm was first
        config_get_str_or(CONFIG_KEY_CURRENT_JS, name, sizeof(name), "");
        uint32_t now = esp_log_timestamp();
        err = start_at_locked(name, now, 0, now & 0xFFFFFFu, NULL);
    }
    stage_unlock();
    return err;
}

void js_api_set_clock(uint32_t elapsed_ms, uint32_t seed)
{
    if (hardcoded_runtime_is_running()) hardcoded_runtime_set_clock(elapsed_ms);
    else js_player_set_clock(elapsed_ms, seed);
}

#ifdef CONFIG_PLAIIIN_TIMED_SCENES
bool js_api_clock_ms(uint32_t *ms)
{
    return hardcoded_runtime_is_running() ? hardcoded_runtime_clock_ms(ms) : js_player_clock_ms(ms);
}
#endif

void js_api_params_live(const char *name, const char *json)
{
    const hardcoded_effect_t *hc = hardcoded_effect_find(name);
    if (hc) {
        if (hc->apply_params_live) hc->apply_params_live(json, strlen(json));
        return;
    }
    const char *playing = js_player_current_name();
    if (playing && strcmp(playing, name) == 0) js_player_apply_params_live(json);
}

bool js_api_param_is_switch(const char *name, const char *param)
{
    if (hardcoded_effect_find(name)) return false;   // hardcoded tunes are all ranges
    const char *playing = js_player_current_name();
    return playing && strcmp(playing, name) == 0 && js_player_param_is_switch(param);
}

/* Phase 35 — unified playback accessors. Hardcoded runtime wins when live
 * because the JS player's current_name is cleared in js_api_play() when we
 * dispatch to a hardcoded effect, so there's never a state where both
 * report non-NULL. */
const char *js_api_current_name(void)
{
    const char *hc = hardcoded_runtime_current_name();
    if (hc) return hc;
    return js_player_current_name();
}

float js_api_get_fps(void)
{
    if (hardcoded_runtime_is_running()) return hardcoded_runtime_get_fps();
    return js_player_get_fps();
}

bool js_api_is_running(void)
{
    return hardcoded_runtime_is_running() || js_player_is_running();
}

// POST /api/play/next  → advance one script alphabetically and play it.
static esp_err_t play_next_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    char chosen[64] = {0};
    esp_err_t err = js_api_play_next(chosen, sizeof(chosen));
    if (err == ESP_ERR_NOT_FOUND) return send_err_json(req, 404, "no scripts on device");
    if (err != ESP_OK) return send_err_json(req, 500, "advance failed");
    httpd_resp_set_type(req, "application/json");
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"playing\":\"%s\"}", chosen);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// POST /api/play/prev  → step one script back alphabetically and play it.
static esp_err_t play_prev_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    char chosen[64] = {0};
    esp_err_t err = js_api_play_prev(chosen, sizeof(chosen));
    if (err == ESP_ERR_NOT_FOUND) return send_err_json(req, 404, "no scripts on device");
    if (err != ESP_OK) return send_err_json(req, 500, "advance failed");
    httpd_resp_set_type(req, "application/json");
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"playing\":\"%s\"}", chosen);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// GET /api/play/current  → {"current":"name"|null,"playing":"name"|null}
//   "current" is the persisted CONFIG_KEY_CURRENT_JS (survives reboot).
//   "playing" is what's actually running right now (may differ if mode=api).
static esp_err_t play_current_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    char persisted[64] = {0};
    config_get_str_or(CONFIG_KEY_CURRENT_JS, persisted, sizeof(persisted), "");
    const char *playing = js_api_current_name();
    char resp[160];
    if (persisted[0] && playing) {
        snprintf(resp, sizeof(resp),
                 "{\"current\":\"%s\",\"playing\":\"%s\"}", persisted, playing);
    } else if (persisted[0]) {
        snprintf(resp, sizeof(resp),
                 "{\"current\":\"%s\",\"playing\":null}", persisted);
    } else if (playing) {
        snprintf(resp, sizeof(resp),
                 "{\"current\":null,\"playing\":\"%s\"}", playing);
    } else {
        snprintf(resp, sizeof(resp), "{\"current\":null,\"playing\":null}");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// POST /api/stop
static esp_err_t stop_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    js_api_stop();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

// Phase 22 — POST /api/bench { "mode": "fill"|"fade", "fps": 120 }
// Pure-C render loop; reports its fps via /api/state.fps so we can compare
// directly to JS scripts.
static esp_err_t bench_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_CREATOR) != ESP_OK) return ESP_FAIL;
    char buf[128] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) return send_err_json(req, 400, "no body");
    int mode = 0;
    const char *m = strstr(buf, "\"mode\"");
    if (m) {
        m = strchr(m, '"');
        if (m) m = strchr(m + 1, '"');
        if (m) {
            if (strstr(m, "fade")) mode = 1;
        }
    }
    int fps = 120;
    const char *fp = strstr(buf, "\"fps\"");
    if (fp) { fp = strchr(fp, ':'); if (fp) fps = atoi(fp + 1); }
    if (!led_control_is_on()) led_control_enable();   // before the lock: it takes the LED power lock
    stage_lock();
    esp_err_t err = js_player_start_cbench(mode, fps);
    stage_unlock();
    if (err != ESP_OK) return send_err_json(req, 500, "bench start failed");
    httpd_resp_set_type(req, "application/json");
    char resp[80];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"mode\":%d,\"fps\":%d}", mode, fps);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/// Register a single URI and complain loudly on failure — silent failures
/// (usually httpd_max_uri_handlers being too low) cost us hours of debugging
/// 404s on routes that "should" exist.
static void register_or_warn(httpd_handle_t server, const httpd_uri_t *u)
{
    esp_err_t err = httpd_register_uri_handler(server, u);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register %s %s failed: %s",
                 u->method == HTTP_GET ? "GET" :
                 u->method == HTTP_POST ? "POST" :
                 u->method == HTTP_PUT ? "PUT" :
                 u->method == HTTP_DELETE ? "DELETE" : "?",
                 u->uri, esp_err_to_name(err));
    }
}

esp_err_t js_api_register(httpd_handle_t server)
{
    httpd_uri_t list = {.uri="/api/js", .method=HTTP_GET, .handler=list_handler};
    register_or_warn(server, &list);

    // Phase 21 — validate is a sibling of read/write/delete; registered as
    // a specific POST so it doesn't collide with the wildcard GET/PUT/DELETE
    // handlers below (different HTTP methods, no ambiguity).
    httpd_uri_t validate = {.uri="/api/js/validate", .method=HTTP_POST, .handler=validate_handler};
    register_or_warn(server, &validate);

    httpd_uri_t read_one = {.uri="/api/js/*", .method=HTTP_GET, .handler=read_handler};
    register_or_warn(server, &read_one);

    httpd_uri_t write_one = {.uri="/api/js/*", .method=HTTP_PUT, .handler=write_handler};
    register_or_warn(server, &write_one);

    httpd_uri_t delete_one = {.uri="/api/js/*", .method=HTTP_DELETE, .handler=delete_handler};
    register_or_warn(server, &delete_one);

    httpd_uri_t play = {.uri="/api/play", .method=HTTP_POST, .handler=play_handler};
    register_or_warn(server, &play);

    httpd_uri_t play_next = {.uri="/api/play/next", .method=HTTP_POST, .handler=play_next_handler};
    register_or_warn(server, &play_next);

    httpd_uri_t play_prev = {.uri="/api/play/prev", .method=HTTP_POST, .handler=play_prev_handler};
    register_or_warn(server, &play_prev);

    httpd_uri_t play_current = {.uri="/api/play/current", .method=HTTP_GET, .handler=play_current_handler};
    register_or_warn(server, &play_current);

    httpd_uri_t stop = {.uri="/api/stop", .method=HTTP_POST, .handler=stop_handler};
    register_or_warn(server, &stop);

    httpd_uri_t bench = {.uri="/api/bench", .method=HTTP_POST, .handler=bench_handler};
    register_or_warn(server, &bench);

    httpd_uri_t compile = {.uri="/api/js/compile", .method=HTTP_POST, .handler=compile_handler};
    register_or_warn(server, &compile);

    ESP_LOGI(TAG, "JS API registered");
    return ESP_OK;
}
