#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "timeline.h"

/* timeline_json.c with its allocations counted: the sizes it asks for, and 64
 * guard bytes after the block that must still be intact once it returns.
 * (The host build has no address sanitizer.) */
#define GUARD 64
static struct { int n; size_t last, max; unsigned char *block; bool fail; } A;
static void *counted_malloc(size_t size)
{
    A.n++;
    A.last = size;
    if (size > A.max) A.max = size;
    if (A.fail) return NULL;
    A.block = malloc(size + GUARD);
    if (A.block) memset(A.block + size, 0xA5, GUARD);
    return A.block;
}
static bool guard_intact(void)
{
    for (int i = 0; i < GUARD; i++)
        if (A.block[A.last + i] != 0xA5) return false;
    return true;
}
#define malloc counted_malloc
#include "timeline_json.c"
#undef malloc

/* A document with room for every cue. */
static union { tl_doc_t doc; unsigned char room[sizeof(tl_doc_t) + TL_MAX_CUES * sizeof(tl_look_t)]; } U;
#define D U.doc
static void reset(void) { memset(&U, 0, sizeof U); }

/* Append a cue (a pointer to it) with the given time and fade. */
static tl_look_t *cue(int32_t at_ms, int32_t fade_ms)
{
    tl_look_t *c = &D.cues[D.n_cues++];
    memset(c, 0, sizeof *c);
    c->at_ms = at_ms;
    c->fade_ms = fade_ms;
    return c;
}

static void set_color(tl_look_t *l, int r, int g, int b)
{
    l->has_color = true;
    l->color[0] = (uint8_t)r; l->color[1] = (uint8_t)g; l->color[2] = (uint8_t)b;
}
static void set_bright(tl_look_t *l, int v) { l->has_brightness = true; l->brightness = (uint8_t)v; }
static void set_script(tl_look_t *l, const char *s) { l->content = TL_SCRIPT; strcpy(l->script, s); }
static void set_param(tl_look_t *l, const char *n, float v)
{
    strcpy(l->params[l->n_params].name, n);
    l->params[l->n_params].value = v;
    l->n_params++;
}

static tl_state_t E_(const tl_look_t *base, int64_t pos)
{
    tl_state_t s;
    tl_eval(&D, base, pos, &s);
    return s;
}
#define E(pos) E_(NULL, (pos))

static bool col(const tl_state_t *s, int r, int g, int b)
{
    return s->has_color && s->color[0] == r && s->color[1] == g && s->color[2] == b;
}

static void test_cut_at_cue_time(void)
{
    reset();
    set_color(&D.start, 255, 0, 0);
    set_color(cue(10000, 0), 0, 0, 255);
    tl_state_t a = E(9999), b = E(10000);
    assert(col(&a, 255, 0, 0));
    assert(col(&b, 0, 0, 255) && !b.gliding);
}

static void test_glide_is_linear(void)
{
    reset();
    set_bright(&D.start, 100);
    set_bright(cue(10000, 10000), 200);
    tl_state_t a = E(15000), b = E(20000);
    assert(a.has_brightness && a.brightness == 150 && a.gliding);
    assert(b.brightness == 200 && !b.gliding);
}

static void test_later_cue_cuts_a_glide_short(void)
{
    reset();
    set_bright(&D.start, 0);
    set_bright(cue(10000, 10000), 200);
    set_bright(cue(15000, 10000), 0);
    assert(E(14000).brightness == 80);
    assert(E(15000).brightness == 100);
    assert(E(20000).brightness == 50);
}

static void test_glide_rounds_to_nearest(void)
{
    reset();
    set_color(&D.start, 0, 10, 255);
    set_color(cue(1000, 3), 1, 0, 0);
    tl_state_t s = E(1001);   /* a third of the way */
    assert(col(&s, 0, 7, 170));
    s = E(1002);              /* two thirds */
    assert(col(&s, 1, 3, 85));
}

static void test_run_once_field_not_named_yet_is_left_alone(void)
{
    reset();
    tl_look_t base = {0};
    set_color(&base, 10, 20, 30);
    set_bright(&D.start, 50);
    set_color(cue(10000, 10000), 110, 120, 130);
    tl_state_t a = E_(&base, 5000), b = E_(&base, 15000);
    assert(!a.has_color);
    assert(a.has_brightness && a.brightness == 50);
    assert(col(&b, 60, 70, 80));
}

static void test_run_once_glide_without_base_cuts(void)
{
    reset();
    set_color(cue(10000, 10000), 110, 120, 130);
    tl_state_t s = E(12000);
    assert(col(&s, 110, 120, 130) && !s.gliding);
}

static void test_loop_is_a_circle(void)
{
    reset();
    D.loop_ms = 60000;
    set_color(cue(30000, 0), 0, 255, 0);
    tl_state_t s = E(10000);
    assert(col(&s, 0, 255, 0));
}

static void test_loop_field_nobody_names_is_left_alone(void)
{
    reset();
    D.loop_ms = 60000;
    set_color(cue(30000, 0), 0, 255, 0);
    assert(!E(10000).has_brightness);
}

static void test_scene_fade_glides_the_wrap(void)
{
    reset();
    D.loop_ms = 60000;
    set_color(&D.start, 255, 0, 0);
    D.start.fade_ms = 10000;
    set_color(cue(30000, 0), 0, 0, 255);
    tl_state_t a = E(5000), b = E(10000);
    assert(a.color[0] >= 127 && a.color[0] <= 128);
    assert(a.color[2] >= 127 && a.color[2] <= 128 && a.gliding);
    assert(col(&b, 255, 0, 0));
}

static void test_same_effect_keeps_running_and_tunes_glide(void)
{
    reset();
    set_script(&D.start, "a");
    set_param(&D.start, "speed", 1);
    tl_look_t *c = cue(10000, 10000);
    set_script(c, "a");
    set_param(c, "speed", 3);
    tl_state_t s = E(15000);
    assert(s.content == TL_SCRIPT && strcmp(s.script, "a") == 0);
    assert(s.content_cue == -1 && s.content_since_ms == 15000);
    assert(s.n_params == 1 && s.params[0].value == 2.0f && s.params[0].target == 3.0f);
    assert(s.gliding);
}

static void test_new_effect_cuts_its_tunes_and_restarts_its_clock(void)
{
    reset();
    set_script(&D.start, "a");
    set_param(&D.start, "speed", 1);
    tl_look_t *c = cue(10000, 10000);
    set_script(c, "b");
    set_param(c, "speed", 3);
    tl_state_t s = E(12000);
    assert(strcmp(s.script, "b") == 0 && s.content_cue == 0 && s.content_since_ms == 2000);
    assert(s.params[0].value == 3.0f && !s.gliding);
}

static void test_tune_kept_until_a_cue_names_it_again(void)
{
    reset();
    set_script(&D.start, "a");
    set_param(&D.start, "speed", 1);
    set_param(&D.start, "size", 5);
    tl_look_t *c = cue(10000, 0);
    set_script(c, "a");
    set_param(c, "speed", 4);
    tl_state_t s = E(20000);
    assert(s.n_params == 2);
    for (int i = 0; i < s.n_params; i++) {
        if (strcmp(s.params[i].name, "speed") == 0) assert(s.params[i].value == 4.0f);
        else assert(strcmp(s.params[i].name, "size") == 0 && s.params[i].value == 5.0f);
    }
}

static void test_loop_restarts_the_start_effect_clock_at_the_wrap(void)
{
    reset();
    D.loop_ms = 60000;
    set_script(&D.start, "a");
    assert(E(59000).content_since_ms == 59000);
    assert(E(1000).content_since_ms == 1000);
}

static void test_image_and_api_content(void)
{
    reset();
    tl_look_t *c = cue(1000, 0);
    c->content = TL_IMAGE; strcpy(c->image, "heart");
    tl_look_t *d = cue(2000, 0);
    d->content = TL_API;
    tl_state_t s = E(500);
    assert(s.content == TL_KEEP);
    s = E(1500);
    assert(s.content == TL_IMAGE && strcmp(s.image, "heart") == 0 && s.content_cue == 0);
    s = E(2500);
    assert(s.content == TL_API && s.content_cue == 1 && s.content_since_ms == 500);
}

static void test_power_cuts(void)
{
    reset();
    D.start.has_on = true; D.start.on = false;
    tl_look_t *c = cue(500, 0);
    c->has_on = true; c->on = true;
    assert(!E(499).on && E(499).has_on);
    assert(E(500).on);
    assert(tl_sets_power(&D));
    reset();
    cue(500, 0);
    assert(!tl_sets_power(&D));
}

static void test_is_timed(void)
{
    reset();
    assert(!tl_is_timed(&D));
    D.loop_ms = 1000;
    assert(tl_is_timed(&D));
    reset();
    cue(1000, 0);
    assert(tl_is_timed(&D));
}

static void test_length(void)
{
    reset();
    cue(10000, 5000);
    assert(tl_length_ms(&D) == 15000);
    D.loop_ms = 60000;
    assert(tl_length_ms(&D) == 60000);
}

#define S 1800000000000LL

static void test_position_run_once(void)
{
    reset();
    cue(10000, 5000);
    tl_pos_t p = tl_position(&D, true, S + 5000, S);
    assert(p.pos_ms == 5000 && !p.waiting && !p.ended);
    assert(tl_position(&D, true, S - 200, S).waiting);
    p = tl_position(&D, true, S + 15001, S);
    assert(p.pos_ms == 15000 && !p.waiting && p.ended);
    p = tl_position(&D, false, S + 5000, S);
    assert(p.pos_ms == 5000 && !p.ended);
}

static void test_position_loop_with_clock_ignores_start(void)
{
    reset();
    D.loop_ms = 3600000;
    cue(1000, 0);
    assert(tl_position(&D, true, 1797264000000LL + 61000, 12345).pos_ms == 61000);
    assert(!tl_position(&D, true, 1797264000000LL + 61000, 12345).waiting);
}

static void test_position_loop_without_clock_counts_from_start(void)
{
    reset();
    D.loop_ms = 60000;
    cue(1000, 0);
    assert(tl_position(&D, false, S + 125000, S).pos_ms == 5000);
    assert(tl_position(&D, false, S - 5, S).waiting);
}

static void test_next_wake(void)
{
    reset();
    set_bright(&D.start, 0);
    set_bright(cue(10000, 10000), 200);
    assert(tl_next_wake_ms(&D, 2000) == 8000);
    assert(tl_next_wake_ms(&D, 12000) == TL_GLIDE_STEP_MS);
    assert(tl_next_wake_ms(&D, 20000) < 0);
    assert(tl_next_wake_ms(&D, 19990) == TL_GLIDE_STEP_MS);
    D.loop_ms = 60000;
    assert(tl_next_wake_ms(&D, 25000) == 35000);
    assert(tl_next_wake_ms(&D, 59000) == 1000);
}

static void test_next_wake_scene_fade_at_the_wrap(void)
{
    reset();
    D.loop_ms = 60000;
    set_color(&D.start, 255, 0, 0);
    D.start.fade_ms = 10000;
    set_color(cue(30000, 0), 0, 0, 255);
    assert(tl_next_wake_ms(&D, 5000) == TL_GLIDE_STEP_MS);
    assert(tl_next_wake_ms(&D, 10000) == 20000);
}

static void test_validate(void)
{
    reset();
    set_color(cue(10000, 0), 1, 2, 3);
    assert(tl_validate(&D) == NULL);

    reset();
    for (int i = 0; i < 16; i++) cue(1000 * (i + 1), 0);
    assert(tl_validate(&D) == NULL);

    const char *at = "cue.at must be a number above 0 and at most 86400";
    reset(); cue(0, 0);
    assert(strcmp(tl_validate(&D), at) == 0);
    reset(); cue(86400001, 0);
    assert(strcmp(tl_validate(&D), at) == 0);
    reset(); cue(86400000, 0);
    assert(tl_validate(&D) == NULL);

    reset(); cue(2000, 0); cue(2000, 0);
    assert(strcmp(tl_validate(&D), "cue times must rise") == 0);
    reset(); cue(2000, 0); cue(1000, 0);
    assert(strcmp(tl_validate(&D), "cue times must rise") == 0);

    const char *fade = "fade must be a number from 0 to 3600";
    reset(); cue(1000, 3600001);
    assert(strcmp(tl_validate(&D), fade) == 0);
    reset(); cue(1000, -1);
    assert(strcmp(tl_validate(&D), fade) == 0);
    reset(); D.start.fade_ms = 3600001; D.loop_ms = 3600000;
    assert(strcmp(tl_validate(&D), fade) == 0);
    reset(); cue(1000, 3600000);
    assert(tl_validate(&D) == NULL);

    const char *loop = "loop must be a number from 1 to 3600";
    reset(); D.loop_ms = 999;
    assert(strcmp(tl_validate(&D), loop) == 0);
    reset(); D.loop_ms = 3600001;
    assert(strcmp(tl_validate(&D), loop) == 0);
    reset(); D.loop_ms = 1000;
    assert(tl_validate(&D) == NULL);

    const char *inside = "a cue must start before the loop ends and finish fading by then";
    reset(); D.loop_ms = 60000; cue(60000, 0);
    assert(strcmp(tl_validate(&D), inside) == 0);
    reset(); D.loop_ms = 60000; cue(50000, 10001);
    assert(strcmp(tl_validate(&D), inside) == 0);
    reset(); D.loop_ms = 60000; cue(50000, 10000);
    assert(tl_validate(&D) == NULL);

    const char *sf = "fade on the scene needs loop and must end before the first cue";
    reset(); D.start.fade_ms = 1000; cue(5000, 0);
    assert(strcmp(tl_validate(&D), sf) == 0);
    reset(); D.start.fade_ms = 5001; D.loop_ms = 60000; cue(5000, 0);
    assert(strcmp(tl_validate(&D), sf) == 0);
    reset(); D.start.fade_ms = 5000; D.loop_ms = 60000; cue(5000, 0);
    assert(tl_validate(&D) == NULL);

    const char *pr = "a cue with params needs its script";
    reset();
    set_param(cue(1000, 0), "speed", 1);
    assert(strcmp(tl_validate(&D), pr) == 0);
    reset();
    tl_look_t *c = cue(1000, 0);
    set_script(c, "a"); set_param(c, "speed", 1);
    assert(tl_validate(&D) == NULL);
    reset();
    set_param(&D.start, "speed", 1);
    assert(tl_validate(&D) == NULL);
}

static void tunes_glide_from_base_when_a_cue_continues_its_effect(void)
{
    reset();
    tl_look_t base = {0};
    set_script(&base, "a"); set_param(&base, "speed", 1);
    tl_look_t *c = cue(10000, 10000);
    set_script(c, "a"); set_param(c, "speed", 3);
    tl_state_t s = E_(&base, 15000);
    assert(s.params[0].value == 2.0f && s.params[0].target == 3.0f && s.gliding);
    assert(s.content_cue == TL_CUE_BASE && s.content_since_ms == 15000);
    assert(E_(&base, 20000).params[0].value == 3.0f);
}

static void a_cue_naming_another_effect_than_base_cuts(void)
{
    reset();
    tl_look_t base = {0};
    set_script(&base, "a"); set_param(&base, "speed", 1);
    tl_look_t *c = cue(10000, 10000);
    set_script(c, "b"); set_param(c, "speed", 3);
    tl_state_t s = E_(&base, 12000);
    assert(s.params[0].value == 3.0f && s.content_cue == 0 && s.content_since_ms == 2000);
}

static void start_look_owns_the_clock_even_when_base_runs_the_effect(void)
{
    reset();
    tl_look_t base = {0};
    set_script(&base, "a");
    set_script(&D.start, "a");
    tl_state_t s = E_(&base, 4000);
    assert(s.content_cue == -1 && s.content_since_ms == 4000);
}

static void tunes_glide_round_the_loop_wrap(void)
{
    reset();
    D.loop_ms = 60000;
    set_script(&D.start, "a"); set_param(&D.start, "speed", 1);
    D.start.fade_ms = 10000;
    tl_look_t *c = cue(30000, 0);
    set_script(c, "a"); set_param(c, "speed", 3);
    tl_state_t s = E(5000);
    assert(s.params[0].value == 2.0f && s.gliding);
    assert(s.content_cue == -1 && s.content_since_ms == 5000);
    assert(E(10000).params[0].value == 1.0f);
}

static void wrap_into_another_effect_cuts_tunes(void)
{
    reset();
    D.loop_ms = 60000;
    set_script(&D.start, "a"); set_param(&D.start, "speed", 1);
    D.start.fade_ms = 10000;
    tl_look_t *c = cue(30000, 0);
    set_script(c, "b"); set_param(c, "speed", 3);
    tl_state_t s = E(5000);
    assert(strcmp(s.script, "a") == 0 && s.params[0].value == 1.0f);
}

static void returning_to_base_effect_after_another_restarts_it(void)
{
    reset();
    tl_look_t base = {0};
    set_script(&base, "a"); set_param(&base, "speed", 1);
    set_script(cue(1000, 0), "b");
    tl_look_t *c = cue(10000, 10000);
    set_script(c, "a"); set_param(c, "speed", 3);
    tl_state_t s = E_(&base, 15000);
    assert(s.content_cue == 1 && s.content_since_ms == 5000);
    assert(s.params[0].value == 3.0f && !s.gliding);

    reset();
    set_script(&D.start, "b");
    c = cue(10000, 10000);
    set_script(c, "a"); set_param(c, "speed", 3);
    s = E_(&base, 15000);
    assert(s.content_cue == 0 && s.content_since_ms == 5000);
    assert(s.params[0].value == 3.0f && !s.gliding);
}

static void next_wake_reaches_the_end_of_a_run_once_scene(void)
{
    reset();
    set_script(cue(10000, 5000), "a");
    assert(tl_next_wake_ms(&D, 11000) == 4000);
    assert(tl_next_wake_ms(&D, 15000) == -1);
}

/* ---- a document's size follows its cues ---------------------------------- */

static void doc_size_follows_the_cues(void)
{
    assert(sizeof U >= tl_doc_size(TL_MAX_CUES));
    assert(tl_doc_size(0) == sizeof(tl_doc_t));
    assert(tl_doc_size(2) == sizeof(tl_doc_t) + 2 * sizeof(tl_look_t));
    assert(tl_doc_size(2) < 2400);                 /* three looks, about 2.3 KB */
    assert(tl_doc_size(16) == sizeof(tl_doc_t) + 16 * sizeof(tl_look_t));
    assert(tl_doc_size(16) > 17 * sizeof(tl_look_t));
}

static tl_doc_t *parse(const char *json, const char **bad)
{
    cJSON *j = cJSON_Parse(json);
    assert(j);
    memset(&A, 0, sizeof A);
    const char *checked = tl_json_check(j);
    assert(A.n == 1 && A.max == tl_doc_size(1));   /* however many cues */
    memset(&A, 0, sizeof A);
    tl_doc_t *d = tl_doc_from_json(j, bad);
    assert(checked == *bad || (checked && *bad && strcmp(checked, *bad) == 0));
    cJSON_Delete(j);
    return d;
}

static void two_cues_parse_into_the_room_of_two(void)
{
    const char *bad = "unset";
    tl_doc_t *d = parse("{\"color\":[1,2,3],\"loop\":60,"
                        "\"cues\":[{\"at\":10,\"fade\":2,\"script\":\"a\",\"params\":{\"speed\":2}},"
                                  "{\"at\":20,\"brightness\":9}]}", &bad);
    assert(d && bad == NULL);
    assert(A.n == 1 && A.last == tl_doc_size(2) && guard_intact());
    assert(d->n_cues == 2 && d->loop_ms == 60000 && d->start.has_color);
    assert(d->cues[0].at_ms == 10000 && d->cues[0].fade_ms == 2000 && strcmp(d->cues[0].script, "a") == 0);
    assert(d->cues[0].n_params == 1 && d->cues[0].params[0].value == 2.0f);
    assert(d->cues[1].at_ms == 20000 && d->cues[1].has_brightness && d->cues[1].brightness == 9);
    free(d);

    d = parse("{\"loop\":60}", &bad);
    assert(d && A.last == tl_doc_size(0) && guard_intact() && d->n_cues == 0);
    free(d);
}

/* {<head>"cues":[17 cues]} */
static const char *seventeen_cues(char *json, size_t cap, const char *head)
{
    size_t off = (size_t)snprintf(json, cap, "{%s\"cues\":[", head);
    for (int i = 0; i < 17; i++)
        off += (size_t)snprintf(json + off, cap - off, "%s{\"at\":%d}", i ? "," : "", i + 1);
    snprintf(json + off, cap - off, "]}");
    return json;
}

static void too_many_cues_size_nothing(void)
{
    char json[512];
    const char *bad = NULL;
    assert(parse(seventeen_cues(json, sizeof json, ""), &bad) == NULL);
    assert(strcmp(bad, "cues must be an array of at most 16 objects") == 0);
    assert(A.max <= tl_doc_size(0));

    assert(parse("{\"cues\":{\"at\":1}}", &bad) == NULL);
    assert(strcmp(bad, "cues must be an array of at most 16 objects") == 0);
    assert(A.max <= tl_doc_size(0));

    /* the order of the checks stays: fade before the cues' shape */
    assert(parse(seventeen_cues(json, sizeof json, "\"fade\":\"x\","), &bad) == NULL);
    assert(strcmp(bad, "fade must be a number from 0 to 3600") == 0);
}

static void no_memory_is_told_apart(void)
{
    const char *bad = NULL;
    cJSON *j = cJSON_Parse("{\"cues\":[{\"at\":1}]}");
    memset(&A, 0, sizeof A);
    A.fail = true;
    assert(tl_doc_from_json(j, &bad) == NULL && bad == tl_no_memory);
    assert(tl_json_check(j) == tl_no_memory);
    assert(strcmp(bad, "out of memory") == 0);
    cJSON_Delete(j);
    assert(parse("{\"cues\":[{\"at\":0}]}", &bad) == NULL && bad != tl_no_memory);
    assert(strcmp(bad, "cue.at must be a number above 0 and at most 86400") == 0);
}

/* Documents put together at random, from fields that are right and fields
 * that are not: parse() compares the check with the building. */
static const char *pick(const char *const *of, int n) { return of[rand() % n]; }
#define PICK(a) pick(a, (int)(sizeof a / sizeof a[0]))

static void the_check_and_the_building_agree(void)
{
    static const char *const at[] = { "\"at\":%d,", "\"at\":%d,", "\"at\":%d,", "\"at\":%d,", "\"at\":%d,",
                                      "\"at\":%d,", "\"at\":0,", "\"at\":\"x\",", "", "\"at\":90000," };
    static const char *const fade[] = { "", "", "", "\"fade\":1,", "\"fade\":0,", "\"fade\":9,", "\"fade\":-1,", "\"fade\":null," };
    static const char *const look[] = { "", "\"script\":\"a\",", "\"script\":\"a\",\"params\":{\"speed\":2},",
                                        "\"image\":\"img-001\",", "\"mode\":\"api\",", "\"params\":{\"speed\":2},",
                                        "\"script\":\"a\",\"params\":{\"a-tune-name-of-more-than-32-characters\":2},",
                                        "\"params\":{}," };
    static const char *const head[] = { "", "\"loop\":100,", "\"loop\":100,", "\"loop\":100,\"fade\":2,", "\"fade\":2,",
                                        "\"loop\":0,", "\"loop\":3,", "\"loop\":\"x\"," };
    srand(1);
    int good = 0;
    for (int i = 0; i < 20000; i++) {
        char json[4096];
        int n = rand() % 18, t = 0;
        size_t off = (size_t)snprintf(json, sizeof json, "{%s%s\"cues\":[", PICK(head), rand() % 4 ? "" : PICK(look));
        for (int c = 0; c < n; c++) {
            char when[32];
            t += rand() % 40 ? 1 + rand() % 5 : 0;
            snprintf(when, sizeof when, rand() % 4 ? at[0] : PICK(at), t);
            off += (size_t)snprintf(json + off, sizeof json - off, "%s{%s%s%s\"x\":0}", c ? "," : "", when,
                                    rand() % 4 ? "" : PICK(fade), rand() % 4 ? look[2] : PICK(look));
        }
        snprintf(json + off, sizeof json - off, "]}");
        const char *bad;
        tl_doc_t *d = parse(json, &bad);
        if (d) { good++; assert(guard_intact() && d->n_cues == n); }
        free(d);
    }
    assert(good > 1000 && good < 19000);   /* both kinds were tried */
}

static int n_tests;
#define T(f) do { f(); n_tests++; } while (0)

int main(void)
{
    T(test_cut_at_cue_time);
    T(test_glide_is_linear);
    T(test_later_cue_cuts_a_glide_short);
    T(test_glide_rounds_to_nearest);
    T(test_run_once_field_not_named_yet_is_left_alone);
    T(test_run_once_glide_without_base_cuts);
    T(test_loop_is_a_circle);
    T(test_loop_field_nobody_names_is_left_alone);
    T(test_scene_fade_glides_the_wrap);
    T(test_same_effect_keeps_running_and_tunes_glide);
    T(test_new_effect_cuts_its_tunes_and_restarts_its_clock);
    T(test_tune_kept_until_a_cue_names_it_again);
    T(test_loop_restarts_the_start_effect_clock_at_the_wrap);
    T(test_image_and_api_content);
    T(test_power_cuts);
    T(test_is_timed);
    T(test_length);
    T(test_position_run_once);
    T(test_position_loop_with_clock_ignores_start);
    T(test_position_loop_without_clock_counts_from_start);
    T(test_next_wake);
    T(test_next_wake_scene_fade_at_the_wrap);
    T(tunes_glide_from_base_when_a_cue_continues_its_effect);
    T(a_cue_naming_another_effect_than_base_cuts);
    T(start_look_owns_the_clock_even_when_base_runs_the_effect);
    T(tunes_glide_round_the_loop_wrap);
    T(wrap_into_another_effect_cuts_tunes);
    T(returning_to_base_effect_after_another_restarts_it);
    T(next_wake_reaches_the_end_of_a_run_once_scene);
    T(test_validate);
    T(doc_size_follows_the_cues);
    T(two_cues_parse_into_the_room_of_two);
    T(too_many_cues_size_nothing);
    T(no_memory_is_told_apart);
    T(the_check_and_the_building_agree);
    printf("test_timeline: %d tests ok\n", n_tests);
    return 0;
}
