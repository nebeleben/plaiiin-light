#include "image_store.h"
#include "frame_store.h"
#include "led_control.h"

#include "esp_log.h"
#include "js_storage.h"
#include "scene_run.h"   // write counter for GET /api/debug/writes
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "image_store";
static const char MAGIC[4] = {'P', 'L', 'F', 'R'};

/* Slot number (1..IMAGE_STORE_MAX) for a well-formed "img-NNN" name, else -1.
 * Strict: exactly 7 chars, three digits — this is also the path-traversal
 * guard for names arriving from HTTP. */
static int slot_from_name(const char *name)
{
    if (!name || strlen(name) != 7 || strncmp(name, "img-", 4) != 0) return -1;
    for (int i = 4; i < 7; i++) {
        if (name[i] < '0' || name[i] > '9') return -1;
    }
    int n = (name[4] - '0') * 100 + (name[5] - '0') * 10 + (name[6] - '0');
    return (n >= 1 && n <= IMAGE_STORE_MAX) ? n : -1;
}

static void slot_path(int slot, char *out, size_t cap)
{
    snprintf(out, cap, "/storage/img-%03d.pli", slot);
}

static void label_path(int slot, char *out, size_t cap)
{
    snprintf(out, cap, "/storage/img-%03d.lbl", slot);
}

static bool remove_file(const char *path)
{
    js_storage_files_lock();
    bool gone = remove(path) == 0;
    js_storage_files_unlock();
    return gone;
}

/* A label is 1..IMAGE_STORE_LABEL_MAX bytes with no control characters
 * (UTF-8 above 0x7F passes through). */
static bool label_ok(const char *label)
{
    size_t len = strlen(label);
    if (len == 0 || len > IMAGE_STORE_LABEL_MAX) return false;
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)label[i] < 0x20 || label[i] == 0x7F) return false;
    }
    return true;
}

static esp_err_t write_label(int slot, const char *label)
{
    char path[32];
    label_path(slot, path, sizeof(path));
    if (!label || !*label) { remove_file(path); return ESP_OK; }
    SCENE_RUN_COUNT_FILE_WRITE();
    // Whole or not at all: a write that fails leaves the stored label as it was.
    return js_storage_put_file(path, label, strlen(label), NULL, 0) == ESP_OK ? ESP_OK : ESP_FAIL;
}

static void read_label(int slot, char *out, size_t cap)
{
    out[0] = '\0';
    char path[32];
    label_path(slot, path, sizeof(path));
    js_storage_files_lock();
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(out, 1, cap - 1, f) : 0;
    if (f) fclose(f);
    js_storage_files_unlock();
    out[n] = '\0';
}

/* Read just the header of one slot file. Returns ESP_OK with *w and *h filled,
 * ESP_ERR_NOT_FOUND when absent or the magic is wrong. */
static esp_err_t slot_header(int slot, int *w, int *h)
{
    char path[32];
    slot_path(slot, path, sizeof(path));
    uint8_t hdr[8];
    js_storage_files_lock();
    FILE *f = fopen(path, "rb");
    bool ok = f && fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr)
           && memcmp(hdr, MAGIC, 4) == 0;
    if (f) fclose(f);
    js_storage_files_unlock();
    if (!ok) return ESP_ERR_NOT_FOUND;
    *w = hdr[4] | (hdr[5] << 8);
    *h = hdr[6] | (hdr[7] << 8);
    return ESP_OK;
}

esp_err_t image_store_save_current(const char *label, char *out_name, size_t out_cap)
{
    if (!out_name || out_cap < IMAGE_STORE_NAME_CAP) return ESP_ERR_INVALID_ARG;
    if (label && *label && !label_ok(label)) return ESP_ERR_INVALID_ARG;

    /* The frame as frame_store_load() gives it: only one that fits the current
     * logical grid, and in memory (at most 1024 pixels), so the image can be
     * stored whole or not at all. */
    int w = led_control_get_logical_w();
    int h = led_control_get_logical_h();
    uint8_t *rgb = NULL;
    size_t len = 0;
    esp_err_t err = frame_store_load(w, h, &rgb, &len);
    if (err == ESP_ERR_NO_MEM) return ESP_FAIL;   /* ESP_ERR_NO_MEM means: all slots taken */
    if (err != ESP_OK) return ESP_ERR_NOT_FOUND;

    int slot = -1;
    for (int s = 1; s <= IMAGE_STORE_MAX; s++) {
        int sw, sh;
        if (slot_header(s, &sw, &sh) != ESP_OK) { slot = s; break; }
    }
    if (slot < 0) { free(rgb); return ESP_ERR_NO_MEM; }

    uint8_t hdr[8] = {MAGIC[0], MAGIC[1], MAGIC[2], MAGIC[3],
                      (uint8_t)(w & 0xFF), (uint8_t)((w >> 8) & 0xFF),
                      (uint8_t)(h & 0xFF), (uint8_t)((h >> 8) & 0xFF)};
    char path[32];
    slot_path(slot, path, sizeof(path));
    SCENE_RUN_COUNT_FILE_WRITE();
    err = js_storage_put_file(path, hdr, sizeof(hdr), rgb, len);
    free(rgb);
    if (err != ESP_OK) return ESP_FAIL;
    /* Also clears a stale label left by an image deleted on older firmware. */
    if (write_label(slot, label) != ESP_OK) { remove_file(path); return ESP_FAIL; }

    snprintf(out_name, out_cap, "img-%03d", slot);
    ESP_LOGI(TAG, "Saved %dx%d frame as %s", w, h, out_name);
    return ESP_OK;
}

int image_store_list(image_store_entry_t *out, int max)
{
    if (!out || max <= 0) return 0;
    int count = 0;
    for (int s = 1; s <= IMAGE_STORE_MAX && count < max; s++) {
        int w, h;
        if (slot_header(s, &w, &h) != ESP_OK) continue;
        snprintf(out[count].name, IMAGE_STORE_NAME_CAP, "img-%03d", s);
        read_label(s, out[count].label, sizeof(out[count].label));
        out[count].w = w;
        out[count].h = h;
        count++;
    }
    return count;
}

/* Under js_storage_files_lock(). */
static esp_err_t load_locked(const char *path, int *out_w, int *out_h,
                             uint8_t **out, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return ESP_ERR_NOT_FOUND;
    uint8_t hdr[8];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)
        || memcmp(hdr, MAGIC, 4) != 0) {
        fclose(f);
        return ESP_ERR_NOT_FOUND;
    }
    int w = hdr[4] | (hdr[5] << 8);
    int h = hdr[6] | (hdr[7] << 8);
    /* Same sanity ceiling as the hardcoded runtime (HC_RENDER_MAX_PIXELS). */
    if (w <= 0 || h <= 0 || w * h > 1024) { fclose(f); return ESP_ERR_NOT_FOUND; }
    size_t len = (size_t)(w * h * 3);
    uint8_t *buf = malloc(len);
    if (!buf) { fclose(f); return ESP_ERR_NO_MEM; }
    size_t got = fread(buf, 1, len, f);
    fclose(f);
    if (got != len) { free(buf); return ESP_ERR_NOT_FOUND; }
    *out_w = w;
    *out_h = h;
    *out = buf;
    *out_len = len;
    return ESP_OK;
}

esp_err_t image_store_load(const char *name, int *out_w, int *out_h,
                           uint8_t **out, size_t *out_len)
{
    if (!out_w || !out_h || !out || !out_len) return ESP_ERR_INVALID_ARG;
    int slot = slot_from_name(name);
    if (slot < 0) return ESP_ERR_NOT_FOUND;
    char path[32];
    slot_path(slot, path, sizeof(path));
    js_storage_files_lock();
    esp_err_t err = load_locked(path, out_w, out_h, out, out_len);
    js_storage_files_unlock();
    return err;
}

esp_err_t image_store_delete(const char *name)
{
    int slot = slot_from_name(name);
    if (slot < 0) return ESP_ERR_INVALID_ARG;
    char path[32];
    slot_path(slot, path, sizeof(path));
    if (!remove_file(path)) return ESP_ERR_NOT_FOUND;
    write_label(slot, NULL);
    return ESP_OK;
}

esp_err_t image_store_set_label(const char *name, const char *label)
{
    int slot = slot_from_name(name);
    if (slot < 0) return ESP_ERR_INVALID_ARG;
    if (label && *label && !label_ok(label)) return ESP_ERR_INVALID_ARG;
    int w, h;
    if (slot_header(slot, &w, &h) != ESP_OK) return ESP_ERR_NOT_FOUND;
    return write_label(slot, label);
}

void image_store_erase_all(void)
{
    for (int s = 1; s <= IMAGE_STORE_MAX; s++) {
        char path[32];
        slot_path(s, path, sizeof(path));
        remove_file(path);
        write_label(s, NULL);
    }
}
