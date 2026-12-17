#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

/**
 * Pure rule of a timed scene: given the document and a position in
 * milliseconds, what does the lamp show. The start look counts as a cue at
 * position 0; in a loop the timeline is a circle.
 *
 * Header-only and free of ESP includes so the host tests can use it.
 */

#define TL_MAX_CUES      16
#define TL_MAX_PARAMS    16
#define TL_NAME_CAP      49   /* script and image names: up to 48 characters */
#define TL_PARAM_NAME_CAP 33  /* tune names: up to 32 characters */
#define TL_MAX_AT_MS     86400000
#define TL_MAX_FADE_MS   3600000
#define TL_MIN_LOOP_MS   1000
#define TL_MAX_LOOP_MS   3600000
#define TL_GLIDE_STEP_MS 40
#define TL_CUE_BASE      (-2)   /* content_cue: the effect the lamp was already running */

typedef enum { TL_KEEP = 0, TL_SCRIPT, TL_IMAGE, TL_API } tl_content_t;
typedef struct { char name[TL_PARAM_NAME_CAP]; float value; } tl_param_t;

typedef struct {                 /* the start look or one cue; has_* false = keep */
    int32_t at_ms, fade_ms;      /* at_ms is 0 for the start look */
    bool has_on, on;
    bool has_color;      uint8_t color[3];
    bool has_brightness; uint8_t brightness;
    tl_content_t content;        /* TL_SCRIPT: script set; TL_IMAGE: image set; TL_API: mode "api" */
    char script[TL_NAME_CAP], image[TL_NAME_CAP];
    uint8_t n_params; tl_param_t params[TL_MAX_PARAMS];
} tl_look_t;

typedef struct {                 /* allocated with tl_doc_size(n_cues): room for its own cues only */
    tl_look_t start;
    int32_t loop_ms;             /* 0 = run once */
    uint8_t n_cues;
    tl_look_t cues[];
} tl_doc_t;

/* Bytes of a document with n_cues cues (a look is about 760 bytes). */
static inline size_t tl_doc_size(int n_cues)
{
    return sizeof(tl_doc_t) + (size_t)n_cues * sizeof(tl_look_t);
}

typedef struct { char name[TL_PARAM_NAME_CAP]; float value, target; } tl_param_out_t;
typedef struct {
    bool has_on, on;
    bool has_color;      uint8_t color[3];
    bool has_brightness; uint8_t brightness;
    tl_content_t content;        /* TL_KEEP = leave the lamp's content alone */
    char script[TL_NAME_CAP], image[TL_NAME_CAP];
    int16_t content_cue;         /* -1 = the start look, 0.. = cue index that put the content up */
    int32_t content_since_ms;    /* how long that content has been up, by the timeline */
    uint8_t n_params; tl_param_out_t params[TL_MAX_PARAMS];
    bool gliding;                /* some value is between two values at this position */
} tl_state_t;

typedef struct { int64_t pos_ms; bool waiting, ended; } tl_pos_t;

/* ---- internals ---------------------------------------------------------- */

enum { TL__ON, TL__COLOR, TL__BRIGHT, TL__CONTENT };

/* Look 0 is the start look, 1.. are the cues. */
static inline const tl_look_t *tl__look(const tl_doc_t *d, int i)
{
    return i == 0 ? &d->start : &d->cues[i - 1];
}

static inline bool tl__names(const tl_look_t *l, int field)
{
    switch (field) {
    case TL__ON:      return l->has_on;
    case TL__COLOR:   return l->has_color;
    case TL__BRIGHT:  return l->has_brightness;
    default:          return l->content != TL_KEEP;
    }
}

/* Latest look before index `before` that names the field, or -1. */
static inline int tl__prev_named(const tl_doc_t *d, int field, int before)
{
    for (int i = before - 1; i >= 0; i--)
        if (tl__names(tl__look(d, i), field)) return i;
    return -1;
}

/* The look that decides the field at pos; *t is the time in that look's frame
 * (pos, or pos + loop when the look is from the previous round). -1 = nobody. */
static inline int tl__source(const tl_doc_t *d, int field, int64_t pos, int64_t *t)
{
    int j = -1;
    for (int i = 0; i <= d->n_cues; i++) {
        const tl_look_t *l = tl__look(d, i);
        if (l->at_ms > pos) break;
        if (tl__names(l, field)) j = i;
    }
    *t = pos;
    if (j < 0 && d->loop_ms > 0) {
        j = tl__prev_named(d, field, d->n_cues + 1);
        *t = pos + d->loop_ms;
    }
    return j;
}

static inline int32_t tl__lerp_i(int32_t a, int32_t b, int64_t e, int64_t f)
{
    int64_t n = (int64_t)(b - a) * e;
    int64_t r = n >= 0 ? (n + f / 2) / f : -((-n + f / 2) / f);
    return (int32_t)(a + r);
}

static inline void tl__get(const tl_look_t *l, int field, int32_t v[3])
{
    if (field == TL__COLOR) { v[0] = l->color[0]; v[1] = l->color[1]; v[2] = l->color[2]; }
    else v[0] = l->brightness;
}

/* Value of a colour or brightness field after look j, at time t (j's frame).
 * *glide is set when the value is between two different values. */
static inline void tl__value(const tl_doc_t *d, const tl_look_t *base, int field,
                             int j, int64_t t, int32_t v[3], bool *glide)
{
    const tl_look_t *l = tl__look(d, j);
    int32_t to[3] = {0}, from[3] = {0};
    int n = field == TL__COLOR ? 3 : 1;
    tl__get(l, field, to);
    memcpy(v, to, sizeof to);
    *glide = false;
    if (l->fade_ms <= 0 || t >= (int64_t)l->at_ms + l->fade_ms) return;

    int k = tl__prev_named(d, field, j);
    if (k >= 0) {
        bool g;
        tl__value(d, base, field, k, l->at_ms, from, &g);
    } else if (d->loop_ms > 0) {
        /* the previous round: every glide in it has finished */
        tl__get(tl__look(d, tl__prev_named(d, field, d->n_cues + 1)), field, from);
    } else if (base && (field == TL__COLOR ? base->has_color : base->has_brightness)) {
        tl__get(base, field, from);
    } else {
        return;   /* nothing to glide from: cut */
    }
    int64_t e = t - l->at_ms;
    for (int i = 0; i < n; i++) {
        v[i] = tl__lerp_i(from[i], to[i], e, l->fade_ms);
        if (from[i] != to[i]) *glide = true;
    }
}

static inline bool tl__same_content(const tl_look_t *a, const tl_look_t *b)
{
    if (a->content != b->content) return false;
    if (a->content == TL_SCRIPT) return strcmp(a->script, b->script) == 0;
    if (a->content == TL_IMAGE)  return strcmp(a->image, b->image) == 0;
    return true;
}

static inline int tl__param_index(const tl_look_t *l, const char *name)
{
    for (int i = 0; i < l->n_params; i++)
        if (strcmp(l->params[i].name, name) == 0) return i;
    return -1;
}

/* Where a tune comes from when no earlier look of the effect's run names it. */
typedef struct {
    const tl_look_t *base;       /* the running effect's own values (run-once), or NULL */
    const int *wrap; int n_wrap; /* looks of the previous round (loop), in order */
} tl__prior_t;

/* Value of a tune after chain[c] (indices of looks of one uninterrupted effect). */
static inline float tl__param_value(const tl_doc_t *d, const int *chain, int c, const char *name,
                                    int64_t t, const tl__prior_t *pr, bool *glide)
{
    const tl_look_t *l = tl__look(d, chain[c]);
    float to = l->params[tl__param_index(l, name)].value, from = to;
    *glide = false;
    if (l->fade_ms <= 0 || t >= (int64_t)l->at_ms + l->fade_ms) return to;
    int k = c - 1;
    while (k >= 0 && tl__param_index(tl__look(d, chain[k]), name) < 0) k--;
    if (k >= 0) {
        bool g;
        from = tl__param_value(d, chain, k, name, l->at_ms, pr, &g);
    } else {
        bool found = false;
        for (int w = pr->n_wrap - 1; w >= 0 && !found; w--) {   /* the previous round has finished */
            const tl_look_t *wl = tl__look(d, pr->wrap[w]);
            int i = tl__param_index(wl, name);
            if (i >= 0) { from = wl->params[i].value; found = true; }
        }
        if (!found && pr->base) {
            int i = tl__param_index(pr->base, name);
            if (i >= 0) { from = pr->base->params[i].value; found = true; }
        }
        if (!found) return to;   /* nothing to glide from: cut */
    }
    if (from != to) *glide = true;
    return from + (to - from) * (float)(t - l->at_ms) / (float)l->fade_ms;
}

/* ---- public ------------------------------------------------------------- */

/* What the rules need to know of a cue. */
typedef struct { int32_t at_ms, fade_ms; bool tunes_alone; /* params without a script */ } tl_cue_rule_t;

static inline tl_cue_rule_t tl_cue_rule(const tl_look_t *c)
{
    return (tl_cue_rule_t){ c->at_ms, c->fade_ms, c->n_params > 0 && c->content != TL_SCRIPT };
}

/* NULL, or one of the messages of the scene document table. */
static inline const char *tl_check(int32_t loop_ms, int32_t start_fade_ms, const tl_cue_rule_t *cues, int n_cues)
{
    if (loop_ms != 0 && (loop_ms < TL_MIN_LOOP_MS || loop_ms > TL_MAX_LOOP_MS))
        return "loop must be a number from 1 to 3600";
    if (start_fade_ms < 0 || start_fade_ms > TL_MAX_FADE_MS)
        return "fade must be a number from 0 to 3600";
    int32_t prev = 0;
    for (int i = 0; i < n_cues; i++) {
        const tl_cue_rule_t *c = &cues[i];
        if (c->at_ms <= 0 || c->at_ms > TL_MAX_AT_MS)
            return "cue.at must be a number above 0 and at most 86400";
        if (c->at_ms <= prev) return "cue times must rise";
        prev = c->at_ms;
        if (c->fade_ms < 0 || c->fade_ms > TL_MAX_FADE_MS)
            return "fade must be a number from 0 to 3600";
        if (c->tunes_alone)
            return "a cue with params needs its script";
    }
    if (loop_ms > 0)
        for (int i = 0; i < n_cues; i++) {
            const tl_cue_rule_t *c = &cues[i];
            if (c->at_ms >= loop_ms || (int64_t)c->at_ms + c->fade_ms > loop_ms)
                return "a cue must start before the loop ends and finish fading by then";
        }
    if (start_fade_ms > 0) {
        int32_t limit = n_cues > 0 ? cues[0].at_ms : loop_ms;
        if (loop_ms == 0 || start_fade_ms > limit)
            return "fade on the scene needs loop and must end before the first cue";
    }
    return NULL;
}

static inline const char *tl_validate(const tl_doc_t *d)
{
    tl_cue_rule_t cues[TL_MAX_CUES];
    for (int i = 0; i < d->n_cues && i < TL_MAX_CUES; i++) cues[i] = tl_cue_rule(&d->cues[i]);
    return tl_check(d->loop_ms, d->start.fade_ms, cues, d->n_cues);
}

static inline bool tl_is_timed(const tl_doc_t *d) { return d->n_cues > 0 || d->loop_ms > 0; }

static inline bool tl_sets_power(const tl_doc_t *d)
{
    for (int i = 0; i <= d->n_cues; i++)
        if (tl__look(d, i)->has_on) return true;
    return false;
}

/* loop_ms, or the end of the last fade of a run-once scene. */
static inline int32_t tl_length_ms(const tl_doc_t *d)
{
    if (d->loop_ms > 0) return d->loop_ms;
    int32_t end = 0;
    for (int i = 0; i < d->n_cues; i++) {
        int32_t e = d->cues[i].at_ms + d->cues[i].fade_ms;
        if (e > end) end = e;
    }
    return end;
}

/* base: what the lamp showed when the run began (run-once only; may be NULL for a loop). */
static inline void tl_eval(const tl_doc_t *d, const tl_look_t *base, int64_t pos_ms, tl_state_t *out)
{
    memset(out, 0, sizeof *out);
    out->content_cue = -1;
    int64_t t;
    int j;
    bool g;

    if ((j = tl__source(d, TL__ON, pos_ms, &t)) >= 0) {
        out->has_on = true;
        out->on = tl__look(d, j)->on;
    }
    int32_t v[3];
    if ((j = tl__source(d, TL__COLOR, pos_ms, &t)) >= 0) {
        tl__value(d, base, TL__COLOR, j, t, v, &g);
        out->has_color = true;
        for (int i = 0; i < 3; i++) out->color[i] = (uint8_t)v[i];
        out->gliding |= g;
    }
    if ((j = tl__source(d, TL__BRIGHT, pos_ms, &t)) >= 0) {
        tl__value(d, base, TL__BRIGHT, j, t, v, &g);
        out->has_brightness = true;
        out->brightness = (uint8_t)v[0];
        out->gliding |= g;
    }

    if ((j = tl__source(d, TL__CONTENT, pos_ms, &t)) < 0) return;
    const tl_look_t *cl = tl__look(d, j);
    out->content = cl->content;
    strcpy(out->script, cl->script);
    strcpy(out->image, cl->image);

    /* walk back to the look that started this uninterrupted effect */
    int chain[TL_MAX_CUES + 1], n = 0;
    for (int k = j;; ) {
        chain[n++] = k;
        int p = tl__prev_named(d, TL__CONTENT, k);
        if (p < 0 || !tl__same_content(tl__look(d, p), cl)) break;
        k = p;
    }
    for (int a = 0, b = n - 1; a < b; a++, b--) { int x = chain[a]; chain[a] = chain[b]; chain[b] = x; }
    out->content_cue = (int16_t)(chain[0] - 1);
    out->content_since_ms = (int32_t)(t - tl__look(d, chain[0])->at_ms);

    tl__prior_t pr = { NULL, NULL, 0 };
    int wrap[TL_MAX_CUES + 1];
    if (d->loop_ms > 0) {
        /* the same effect running at the end of the circle carries its tunes over the wrap */
        int last = tl__prev_named(d, TL__CONTENT, d->n_cues + 1);
        if (tl__prev_named(d, TL__CONTENT, chain[0]) < 0 && last > j &&
            tl__same_content(tl__look(d, last), cl)) {
            int m = 0;
            for (int k = last;; ) {
                wrap[m++] = k;
                int p = tl__prev_named(d, TL__CONTENT, k);
                if (p <= j || !tl__same_content(tl__look(d, p), cl)) break;
                k = p;
            }
            for (int a = 0, b = m - 1; a < b; a++, b--) { int x = wrap[a]; wrap[a] = wrap[b]; wrap[b] = x; }
            pr.wrap = wrap; pr.n_wrap = m;
        }
    } else if (chain[0] > 0 && tl__prev_named(d, TL__CONTENT, chain[0]) < 0 && cl->content == TL_SCRIPT && base && base->content == TL_SCRIPT &&
               strcmp(base->script, cl->script) == 0) {
        /* a cue naming the effect the lamp already runs continues it */
        pr.base = base;
        out->content_cue = TL_CUE_BASE;
        out->content_since_ms = (int32_t)t;
    }

    if (cl->content != TL_SCRIPT) return;
    for (int c = 0; c < n; c++) {
        const tl_look_t *l = tl__look(d, chain[c]);
        for (int p = 0; p < l->n_params; p++) {
            const char *name = l->params[p].name;
            bool seen = false;
            for (int o = 0; o < out->n_params; o++)
                if (strcmp(out->params[o].name, name) == 0) seen = true;
            if (seen || out->n_params >= TL_MAX_PARAMS) continue;
            int last = c;
            for (int k = c + 1; k < n; k++)
                if (tl__param_index(tl__look(d, chain[k]), name) >= 0) last = k;
            const tl_look_t *ll = tl__look(d, chain[last]);
            tl_param_out_t *o = &out->params[out->n_params++];
            strcpy(o->name, name);
            o->target = ll->params[tl__param_index(ll, name)].value;
            o->value = tl__param_value(d, chain, last, name, t, &pr, &g);
            out->gliding |= g;
        }
    }
}

/* Where in the timeline the lamp is at now_ms (unix ms with a clock, else the lamp's own timer). */
static inline tl_pos_t tl_position(const tl_doc_t *d, bool has_clock, int64_t now_ms, int64_t start_ms)
{
    tl_pos_t p = { 0, false, false };
    if (d->loop_ms > 0 && has_clock) {
        p.pos_ms = now_ms % d->loop_ms;
        return p;
    }
    int64_t el = now_ms - start_ms;
    if (el < 0) { p.waiting = true; return p; }
    if (d->loop_ms > 0) { p.pos_ms = el % d->loop_ms; return p; }
    int32_t len = tl_length_ms(d);
    if (el >= len) { p.pos_ms = len; p.ended = true; return p; }
    p.pos_ms = el;
    return p;
}

/* TL_GLIDE_STEP_MS inside a glide, else ms to the next cue, the wrap or the end
 * of a run-once scene; -1 once a run-once scene is at its end. */
static inline int32_t tl_next_wake_ms(const tl_doc_t *d, int64_t pos_ms)
{
    for (int i = 0; i <= d->n_cues; i++) {
        const tl_look_t *l = tl__look(d, i);
        if (l->fade_ms > 0 && (l->has_color || l->has_brightness || l->n_params > 0) &&
            pos_ms >= l->at_ms && pos_ms < (int64_t)l->at_ms + l->fade_ms)
            return TL_GLIDE_STEP_MS;
    }
    for (int i = 1; i <= d->n_cues; i++)
        if (d->cues[i - 1].at_ms > pos_ms) return (int32_t)(d->cues[i - 1].at_ms - pos_ms);
    int32_t len = tl_length_ms(d);
    return pos_ms < len ? (int32_t)(len - pos_ms) : -1;
}
