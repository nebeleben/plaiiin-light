// Scene JSON -> tl_doc_t. See timeline.h for the rule, scene_api.c for the use.
#include "timeline_json.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define MSG_CUES  "cues must be an array of at most 16 objects"
#define MSG_AT    "cue.at must be a number above 0 and at most 86400"
#define MSG_FADE  "fade must be a number from 0 to 3600"
#define MSG_LOOP  "loop must be a number from 1 to 3600"
#define MSG_TUNES "at most 16 tunes per look"
#define MSG_NAME  "name too long"

// Seconds -> milliseconds, to 100 ms. Clamped so a silly value cannot overflow;
// tl_validate then rejects whatever is out of range.
static int32_t sec_to_ms(double s)
{
    if (!(s > -1e6)) s = -1e6;
    if (s > 1e6) s = 1e6;
    return (int32_t)lround(s * 10.0) * 100;
}

static bool str_set(const cJSON *v)
{
    return cJSON_IsString(v) && v->valuestring && v->valuestring[0];
}

// Colour, brightness, power, content and tunes of a look. The fields were
// already checked by the scene validator.
static const char *look_from_json(const cJSON *o, tl_look_t *l)
{
    const cJSON *v;
    if ((v = cJSON_GetObjectItem(o, "on")) && cJSON_IsBool(v)) {
        l->has_on = true; l->on = cJSON_IsTrue(v);
    }
    if ((v = cJSON_GetObjectItem(o, "color")) && cJSON_IsArray(v) && cJSON_GetArraySize(v) == 3) {
        l->has_color = true;
        for (int i = 0; i < 3; i++) {
            const cJSON *n = cJSON_GetArrayItem(v, i);
            double d = cJSON_IsNumber(n) ? n->valuedouble : 0;
            l->color[i] = d < 0 ? 0 : d > 255 ? 255 : (uint8_t)d;
        }
    }
    if ((v = cJSON_GetObjectItem(o, "brightness")) && cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        l->has_brightness = true;
        l->brightness = d < 0 ? 0 : d > 255 ? 255 : (uint8_t)d;
    }
    const cJSON *script = cJSON_GetObjectItem(o, "script");
    const cJSON *image  = cJSON_GetObjectItem(o, "image");
    const cJSON *mode   = cJSON_GetObjectItem(o, "mode");
    if (str_set(script) && strlen(script->valuestring) >= TL_NAME_CAP) return MSG_NAME;
    if (str_set(image) && strlen(image->valuestring) >= TL_NAME_CAP) return MSG_NAME;
    if (str_set(script)) {
        l->content = TL_SCRIPT;
        snprintf(l->script, sizeof l->script, "%s", script->valuestring);
    } else if (str_set(image)) {
        l->content = TL_IMAGE;
        snprintf(l->image, sizeof l->image, "%s", image->valuestring);
    } else if (cJSON_IsString(mode) && mode->valuestring && strcmp(mode->valuestring, "api") == 0) {
        l->content = TL_API;
    }   // a bare mode "js" / "frame" keeps what the lamp shows
    const cJSON *params = cJSON_GetObjectItem(o, "params");
    if (cJSON_IsObject(params)) {
        if (cJSON_GetArraySize(params) > TL_MAX_PARAMS) return MSG_TUNES;
        const cJSON *p;
        cJSON_ArrayForEach(p, params) {
            double d;
            if (cJSON_IsNumber(p)) d = p->valuedouble;
            else if (cJSON_IsBool(p)) d = cJSON_IsTrue(p) ? 1 : 0;
            else continue;
            if (!p->string) continue;
            if (strlen(p->string) >= TL_PARAM_NAME_CAP) return MSG_NAME;
            tl_param_t *t = &l->params[l->n_params++];
            snprintf(t->name, sizeof t->name, "%s", p->string);
            t->value = (float)d;
        }
    }
    return NULL;
}

bool tl_json_has_timeline_keys(const cJSON *doc)
{
    return cJSON_GetObjectItem(doc, "cues") || cJSON_GetObjectItem(doc, "loop")
        || cJSON_GetObjectItem(doc, "fade");
}

const char tl_no_memory[] = "out of memory";

// Fills `out`, which has room for `cap` cues. check_only: the document is
// checked just the same but not kept; `out` has room for one cue, used for
// each in turn.
static const char *from_json(const cJSON *doc, tl_doc_t *out, int cap, bool check_only)
{
    memset(out, 0, tl_doc_size(check_only ? 1 : cap));
    const cJSON *v;
    if ((v = cJSON_GetObjectItem(doc, "fade"))) {
        if (!cJSON_IsNumber(v)) return MSG_FADE;
        out->start.fade_ms = sec_to_ms(v->valuedouble);
    }
    if ((v = cJSON_GetObjectItem(doc, "loop"))) {
        if (!cJSON_IsNumber(v)) return MSG_LOOP;
        int32_t ms = sec_to_ms(v->valuedouble);
        out->loop_ms = ms != 0 ? ms : -1;   // 0 would read as "no loop"; tl_validate refuses -1
    }
    const char *err = look_from_json(doc, &out->start);
    if (err) return err;
    tl_cue_rule_t rules[TL_MAX_CUES];
    if ((v = cJSON_GetObjectItem(doc, "cues"))) {
        if (!cJSON_IsArray(v) || cJSON_GetArraySize(v) > TL_MAX_CUES) return MSG_CUES;
        const cJSON *c;
        cJSON_ArrayForEach(c, v) if (!cJSON_IsObject(c)) return MSG_CUES;
        cJSON_ArrayForEach(c, v) {
            if (out->n_cues >= cap) return MSG_CUES;   // never past the room
            tl_look_t *l = &out->cues[check_only ? 0 : out->n_cues];
            if (check_only) memset(l, 0, sizeof *l);
            const cJSON *at = cJSON_GetObjectItem(c, "at");
            if (!cJSON_IsNumber(at)) return MSG_AT;
            l->at_ms = sec_to_ms(at->valuedouble);
            const cJSON *f = cJSON_GetObjectItem(c, "fade");
            if (f) {
                if (!cJSON_IsNumber(f)) return MSG_FADE;
                l->fade_ms = sec_to_ms(f->valuedouble);
            }
            if ((err = look_from_json(c, l))) return err;
            rules[out->n_cues++] = tl_cue_rule(l);
        }
    }
    return tl_check(out->loop_ms, out->start.fade_ms, rules, out->n_cues);
}

// The cues a document has. A "cues" of the wrong shape counts as none:
// from_json refuses it in the order of its checks.
static int cue_count(const cJSON *doc)
{
    const cJSON *cues = cJSON_GetObjectItem(doc, "cues");
    int n = cJSON_IsArray(cues) ? cJSON_GetArraySize(cues) : 0;
    return n > TL_MAX_CUES ? 0 : n;
}

tl_doc_t *tl_doc_from_json(const cJSON *doc, const char **bad)
{
    int n = cue_count(doc);
    tl_doc_t *tl = malloc(tl_doc_size(n));
    if (!tl) { *bad = tl_no_memory; return NULL; }
    *bad = from_json(doc, tl, n, false);
    if (*bad) { free(tl); return NULL; }
    return tl;
}

const char *tl_json_check(const cJSON *doc)
{
    tl_doc_t *tl = malloc(tl_doc_size(1));
    if (!tl) return tl_no_memory;
    const char *bad = from_json(doc, tl, cue_count(doc), true);
    free(tl);
    return bad;
}
