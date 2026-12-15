// Private to the timed-scene player (scene_run.c) and its look-applying
// helpers (scene_run_apply.c). Not for other modules.
#pragma once

#include "scene_run.h"

#ifdef CONFIG_PLAIIIN_TIMED_SCENES

#include "esp_timer.h"

typedef struct {               // what the player put up last
    tl_look_t look;            // content, colour, brightness, power, tunes (as applied)
    bool lit;                  // the lamp was on at the last step
    bool content_up;           // the content shows (not while the lamp is off)
    int16_t cue;               // content_cue of the effect's clock
    int64_t origin_ms;         // lamp timer at the effect's time 0
    bool gliding;
} applied_t;

// The run's working state: allocated with the run and freed when it ends, so
// the player holds this memory only while a run plays.
typedef struct {
    tl_state_t st;                       // the look at the present position
    applied_t ap;                        // what the player put up last
    tl_look_t base;                      // what the lamp showed when a run-once scene began
    tl_param_t vals[TL_MAX_PARAMS];      // tunes being applied
    char json[1024];                     // tunes as JSON
} run_state_t;

static inline int64_t sr_timer_ms(void) { return esp_timer_get_time() / 1000; }

// All of these run under the player's lock (scene_run.c), except
// sr_check_content, which only reads the stores.

// {"name":value,...} into r->json; false if it does not fit.
bool sr_params_json(run_state_t *r, const tl_param_t *p, int n);
// 0 when the look's effect or image is on the lamp (or it has none), else the
// HTTP status a plain scene answers with (*why says why).
int sr_check_content(const tl_look_t *l, const char **why);
// A new run: content found missing is logged again.
void sr_forget_missing(void);
// The look as the lamp's lasting state, brightness at most cap (r->json is
// the scratch for its tunes).
void sr_save_look(run_state_t *r, const tl_look_t *l, uint8_t cap);
// The lamp's base colour on every pixel, unsaved.
void sr_paint_solid(void);
// The lamp's own effect or frame back after a power-on; false in api mode.
bool sr_resume_own_content(void);
// Switched on while the look keeps the content: what showed comes back.
void sr_resume_content(run_state_t *r, const char *scene);
// The tunes of the look into r->vals; true when they differ from what was applied.
bool sr_tunes(run_state_t *r, const tl_state_t *st);
void sr_record_tunes(run_state_t *r, int n);
// Puts the look's content up. True at a cut (the content changed).
bool sr_put_content(run_state_t *r, const tl_state_t *st, bool lit, const char *scene, int64_t at_ms);

#endif
