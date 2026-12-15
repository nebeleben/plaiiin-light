#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sdkconfig.h"
#include "esp_http_server.h"
#include "timeline.h"

/**
 * The player of timed scenes: a task that works out the look for the present
 * position of the running timeline (tl_eval) and puts it up through quiet
 * paths only — nothing it does is written to NVS or the file system or sent
 * to the swarm. A manual change ends the run (scene_run_user_change at the
 * top of every shared manual entry point); power does not, unless the scene
 * sets power itself.
 *
 * Built only with CONFIG_PLAIIIN_TIMED_SCENES; otherwise every call below is
 * an inline no-op.
 */

typedef enum { SCENE_RUN_LOOK, SCENE_RUN_POWER } scene_run_change_t;
typedef struct { int64_t start_at_ms; bool has_start_at; bool on; int16_t brightness_cap; /* -1 = none */ } scene_run_opts_t;
typedef struct { bool timed, clock; const char *power; /* "scene" | "on" | "kept" */ } scene_run_info_t;
typedef struct { int32_t pos_ms, len_ms; bool loop, waiting; } scene_run_status_t;

#ifdef CONFIG_PLAIIIN_TIMED_SCENES

void scene_run_init(void);
/* Takes ownership of doc (heap). Returns 0 or an HTTP status with *why set.
 * With the clock, a run starts at opts->start_at_ms (unix ms) when given and
 * waits until then; "on" switches the lamp on at the start unless the scene
 * sets power; every brightness the run sets is capped at brightness_cap. */
int  scene_run_start(const char *name, tl_doc_t *doc, const scene_run_opts_t *opts, scene_run_info_t *info, const char **why);
/* A plain scene whose startAt (unix ms, the lamp has the clock) is still
 * ahead: the player waits for it and then activates the scene as
 * scene_api_activate_later does. False: not ahead, apply it now. */
bool scene_run_wait_plain(const char *name, const scene_run_opts_t *opts, bool sets_power);
/* Once at boot, after the scene store and the player are up: resumes the run
 * the lamp was playing (a loop plays on, a scene that runs once shows and
 * saves its final look). Skipped in safe boot. */
void scene_run_boot(void);
void scene_run_stop(void);                              /* another scene takes over: stop silently */
void scene_run_user_change(scene_run_change_t what);    /* a manual change is about to be applied */
bool scene_run_active(void);                            /* running or waiting */
bool scene_run_name(char *out, size_t cap);
bool scene_run_status(scene_run_status_t *out);
/** The lamp was switched on or off while a run goes on: puts the look up again. */
void scene_run_wake(void);
/** GET /api/debug/writes (admin): NVS and file writes since boot. */
esp_err_t scene_run_register(httpd_handle_t server);

/* Write counters for GET /api/debug/writes, bumped by config_store and the
 * file stores. */
extern volatile uint32_t scene_run_nvs_writes, scene_run_file_writes;
#define SCENE_RUN_COUNT_NVS_WRITE()  (scene_run_nvs_writes++)
#define SCENE_RUN_COUNT_FILE_WRITE() (scene_run_file_writes++)

/* Between scene_run.c and scene_run_boot.c: the run record (one NVS key:
 * the scene's name and brightness cap while a run plays) and the resume. */
void scene_run_record_save(const char *name, uint8_t cap);
void scene_run_record_clear(void);
int  scene_run_resume(const char *name, tl_doc_t *doc, uint8_t cap, const char **why);

#else

static inline void scene_run_init(void) {}
static inline bool scene_run_wait_plain(const char *name, const scene_run_opts_t *opts, bool sets_power) { (void)name; (void)opts; (void)sets_power; return false; }
static inline void scene_run_boot(void) {}
static inline void scene_run_stop(void) {}
static inline void scene_run_user_change(scene_run_change_t what) { (void)what; }
static inline bool scene_run_active(void) { return false; }
static inline bool scene_run_name(char *out, size_t cap) { (void)out; (void)cap; return false; }
static inline bool scene_run_status(scene_run_status_t *out) { (void)out; return false; }
static inline void scene_run_wake(void) {}
static inline esp_err_t scene_run_register(httpd_handle_t server) { (void)server; return ESP_OK; }
#define SCENE_RUN_COUNT_NVS_WRITE()  ((void)0)
#define SCENE_RUN_COUNT_FILE_WRITE() ((void)0)

#endif
