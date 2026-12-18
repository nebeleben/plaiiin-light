#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

/** The answer of every write below when there is no room for it: given at
 *  once, with nothing written. 24 KB are kept back from effects, scenes and
 *  images, see has_room() in js_storage.c. */
#define JS_STORAGE_FULL      ((esp_err_t)0x5f01)
#define JS_STORAGE_FULL_MSG  "storage full: delete an effect, scene or image first"

/** Mounts the storage SPIFFS partition and exposes JS CRUD helpers. */
esp_err_t js_storage_init(void);

/** Returns a JSON array of names: ["sparkle","sunrise",...] */
esp_err_t js_storage_list(char *out, size_t max_len);

/** Reads a script by name. `out` must be freed by the caller on success. */
esp_err_t js_storage_read(const char *name, char **out, size_t *len_out);
// Read at most cap-1 leading bytes of a stored script's source into buf (NUL-
// terminated). For header metadata (// @description, // @tags) without
// pulling the whole file off SPIFFS. ESP_ERR_NOT_FOUND if absent.
esp_err_t js_storage_read_head(const char *name, char *buf, size_t cap);

/** True for a name an effect can be stored under: 1 to 32 of A-Z a-z 0-9 _ - .
 *  and not starting with a '.'. The writes below answer ESP_ERR_INVALID_ARG
 *  for any other name. (How the name becomes file names: js_file_name.h.) */
bool js_storage_name_ok(const char *name);

/** Writes a script by name. Overwrites if it exists. If the write fails, the
 *  stored script is unchanged and nothing new is stored. */
esp_err_t js_storage_write(const char *name, const char *source, size_t len);
/** Writes an effect: its source and the code compiled from it. Overwrites if
 *  it exists. Both are stored in full before either stored file is replaced,
 *  so if there is no space the stored effect is unchanged, and a new name
 *  stays unused. ESP_FAIL: the source could not be stored.
 *  ESP_ERR_NOT_FINISHED: the compiled code could not. */
esp_err_t js_storage_write_effect(const char *name, const char *source, size_t len,
                                  const void *bc, size_t bc_len);

esp_err_t js_storage_remove(const char *name);

/** Stores a file of the storage that is not an effect (a scene, the drawn
 *  frame, an image, an image label) under its full path, e.g.
 *  "/storage/frame.bin": head, then body (body may be NULL). Overwrites if it
 *  exists. may_use_reserve: for what the lamp needs in everyday use, not for
 *  what people store. The bytes go to a working file first, which then takes the place
 *  of the stored one, so if the write fails the stored file is unchanged and
 *  a new path stays unused. Never write such a file with fopen("wb"): that
 *  empties the stored file before the write can fail. */
esp_err_t js_storage_put_file(const char *path, const void *head, size_t head_len,
                              const void *body, size_t body_len, bool may_use_reserve);

/** Held by everything that reads, lists or removes files of the storage, from
 *  before the file or directory is opened until it is closed. A write
 *  exchanges the stored file for the new one in two steps; without this a
 *  reader on another task finds no file in between, or reads on in a file
 *  that has been removed. The functions of this header take it themselves.
 *  The same task may take it again. Hold it for the file access only: never
 *  while writing a file or sending an answer. */
void js_storage_files_lock(void);
void js_storage_files_unlock(void);

/** True if a script with this exact name (no .js suffix) exists on disk. */
bool js_storage_exists(const char *name);

/** Phase 23 — compiled bytecode is stored alongside the .js source as a
 *  separate <name>.bc file. The .js is the source of truth for editing;
 *  the .bc is what the runtime player loads. Writing the .js (via
 *  PUT /api/js/<name>) recompiles and overwrites the .bc.
 *  read_bc allocates *out (caller frees). If write_bc fails, the stored
 *  bytecode is unchanged. */
esp_err_t js_storage_write_bc(const char *name, const void *buf, size_t len);
esp_err_t js_storage_read_bc(const char *name, void **out, size_t *len_out);
esp_err_t js_storage_remove_bc(const char *name);

/** True if a compiled <name>.bc exists on disk. */
bool js_storage_bc_exists(const char *name);

/** True if a compiled <name>.bc exists AND its header magic + version match
 *  the firmware's current PLBC format. Used by the boot recompile pass so a
 *  firmware upgrade that bumps the .bc format rebuilds stale bytecode from the
 *  .js (instead of leaving the player unable to load it). */
bool js_storage_bc_current(const char *name);

/** Collect JS script names (without the .js suffix) into `out`, sorted
 *  alphabetically (strcmp). Caller supplies the buffer.
 *  Returns the number of names actually written, capped at `max_names`. */
int js_storage_collect_sorted(char (*out)[64], int max_names);

/** Returns the storage's usage in bytes. used: what the stored files take.
 *  free_out: what can be stored in addition. That is less than total minus
 *  used, because the file system can't hand out all the space of deleted
 *  data again (see usable_pages() in js_storage.c), and 24 KB are kept back.
 *  file_count counts only *.js entries in the root. */
esp_err_t js_storage_info(size_t *total, size_t *used, size_t *free_out, size_t *file_count);
