#include "scene_store.h"
#include "esp_log.h"
#include "js_storage.h"
#include "scene_file_name.h"
#include "sdkconfig.h"
#include "scene_run.h"   // write counter for GET /api/debug/writes
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "scene_store";
static const char *BASE_PATH = "/storage";   // same mount js_storage uses

// scene_file_name.h fits every scene name into the 30 characters a file name
// has here; both sides of that have to hold.
_Static_assert(SCENE_FILE_NAME_MAX == SCENE_MAX_NAME, "scene_file_name.h out of step with SCENE_MAX_NAME");
_Static_assert(CONFIG_SPIFFS_OBJ_NAME_LEN >= 32, "scene file names need 30 characters after the '/'");

bool scene_store_name_valid(const char *name)
{
    if (!name || !*name) return false;
    size_t len = strlen(name);
    if (len > SCENE_MAX_NAME) return false;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    }
    return true;
}

// The path of a scene's file. The name must be valid (scene_store_name_valid).
static void full_path(const char *name, char *out, size_t cap)
{
    char file[SCENE_FILE_CAP] = {0};
    scene_file_from_name(name, file);
    snprintf(out, cap, "%s/%s", BASE_PATH, file);
}

bool scene_store_exists(const char *name)
{
    if (!scene_store_name_valid(name)) return false;
    char path[96];
    full_path(name, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

static void count_cb(const char *name, void *arg) { (void)name; (*(int *)arg)++; }

esp_err_t scene_store_write(const char *name, const char *json, size_t len)
{
    if (!scene_store_name_valid(name) || !json || len == 0 || len > SCENE_MAX_BYTES)
        return ESP_ERR_INVALID_ARG;
    if (!scene_store_exists(name)) {
        int n = 0;
        scene_store_list(count_cb, &n);
        if (n >= SCENE_MAX_COUNT) return ESP_ERR_NO_MEM;
    }
    char path[96];
    full_path(name, path, sizeof(path));
    SCENE_RUN_COUNT_FILE_WRITE();
    // Whole or not at all: a write that fails leaves the stored scene as it was.
    if (js_storage_put_file(path, json, len, NULL, 0) != ESP_OK) return ESP_FAIL;
    ESP_LOGI(TAG, "saved scene '%s' (%u B)", name, (unsigned)len);
    return ESP_OK;
}

esp_err_t scene_store_read(const char *name, char **out, size_t *len_out)
{
    if (!scene_store_name_valid(name) || !out) return ESP_ERR_INVALID_ARG;
    char path[96];
    full_path(name, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return ESP_ERR_NOT_FOUND;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > SCENE_MAX_BYTES) { fclose(f); return ESP_ERR_INVALID_SIZE; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return ESP_ERR_NO_MEM; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = 0;
    *out = buf;
    if (len_out) *len_out = n;
    return ESP_OK;
}

esp_err_t scene_store_delete(const char *name)
{
    if (!scene_store_name_valid(name)) return ESP_ERR_INVALID_ARG;
    char path[96];
    full_path(name, path, sizeof(path));
    if (remove(path) != 0) return ESP_ERR_NOT_FOUND;
    ESP_LOGI(TAG, "deleted scene '%s'", name);
    return ESP_OK;
}

int scene_store_list(void (*cb)(const char *name, void *arg), void *arg)
{
    DIR *d = opendir(BASE_PATH);
    if (!d) return 0;
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char name[SCENE_MAX_NAME + 1];
        if (!scene_name_from_file(e->d_name, name)) continue;
        count++;
        if (cb) cb(name, arg);
    }
    closedir(d);
    return count;
}
