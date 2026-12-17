#pragma once
// Scene storage — one small JSON document per named scene on the "storage"
// SPIFFS partition (next to the user's scripts and images), as
// /storage/scene.<name>.json, or under a packed file name when the scene
// name has more than 19 characters (scene_file_name.h). The document is the
// scene (see scene_api.c); this layer only stores bytes and enforces
// names/limits.
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

#define SCENE_MAX_NAME   32      // [A-Za-z0-9_-]
#define SCENE_MAX_BYTES  4096    // a plain scene is a few hundred bytes; a timed one with 16 cues needs more
#define SCENE_MAX_COUNT  32

bool      scene_store_name_valid(const char *name);
bool      scene_store_exists(const char *name);
// Overwrites. ESP_ERR_INVALID_ARG bad name/size, ESP_ERR_NO_MEM at the cap
// (only for a NEW name — overwriting an existing scene is always allowed).
// ESP_FAIL: no space; the stored scene is then unchanged, a new name unused.
esp_err_t scene_store_write(const char *name, const char *json, size_t len);
// *out is malloc'd and NUL-terminated; caller frees. ESP_ERR_NOT_FOUND if absent.
esp_err_t scene_store_read(const char *name, char **out, size_t *len_out);
esp_err_t scene_store_delete(const char *name);
// Deletes every stored scene (full factory reset).
void      scene_store_erase_all(void);
// Calls cb(name, arg) once per stored scene (unordered); cb may be NULL.
// Returns the count, or -1 when out of memory (then cb was not called).
int       scene_store_list(void (*cb)(const char *name, void *arg), void *arg);
