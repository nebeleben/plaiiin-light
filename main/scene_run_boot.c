// A timed scene across a reboot or a power cut (see scene_run.h).
//
// While a run plays, one NVS key holds "<cap> <name>": that a run is active,
// the scene's name and the brightness cap it was started with. It is written
// once when a run starts and erased once when it ends, never per step, and
// no position is stored. At boot a loop plays on (from 0 on the lamp's timer,
// moving to the clock position once the clock is there) and a scene that runs
// once shows its final look, which the player saves, and the record goes.
// Only after a power-on, a software reset (reboot route, OTA) or an external
// reset: after a panic, a watchdog or a brown-out, and in safe boot, the
// record is dropped and the lamp keeps what the boot restored, so a run that
// crashes the lamp cannot restart it forever (there is no OTA rollback).
#include "scene_run.h"

#ifdef CONFIG_PLAIIIN_TIMED_SCENES

#include "scene_store.h"
#include "timeline_json.h"
#include "config_store.h"
#include "boot_guard.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_system.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "scene_run";

#define RECORD_KEY "tl_run"

void scene_run_record_save(const char *name, uint8_t cap)
{
    char rec[8 + SCENE_MAX_NAME + 1];
    snprintf(rec, sizeof(rec), "%u %s", (unsigned)cap, name);
    config_store_set_str(RECORD_KEY, rec);
}

void scene_run_record_clear(void)
{
    const char *keys[] = { RECORD_KEY };
    config_store_erase_keys(keys, 1);
}

// The scene's timeline from the store, or NULL (gone, corrupt or no longer timed).
static tl_doc_t *load(const char *name)
{
    char *json = NULL;
    if (scene_store_read(name, &json, NULL) != ESP_OK) return NULL;
    cJSON *doc = cJSON_Parse(json);
    free(json);
    const char *bad;
    tl_doc_t *tl = doc ? tl_doc_from_json(doc, &bad) : NULL;
    if (tl && !tl_is_timed(tl)) {
        free(tl);
        tl = NULL;
    }
    cJSON_Delete(doc);
    return tl;
}

void scene_run_boot(void)
{
    char rec[8 + SCENE_MAX_NAME + 1] = {0};
    config_get_str_or(RECORD_KEY, rec, sizeof(rec), "");
    char *sp = strchr(rec, ' ');
    if (!sp) return;   // no run was playing
    esp_reset_reason_t why_reset = esp_reset_reason();
    if (boot_guard_is_safe() ||
        (why_reset != ESP_RST_POWERON && why_reset != ESP_RST_SW && why_reset != ESP_RST_EXT)) {
        ESP_LOGW(TAG, "not resuming '%s' after reset reason %d%s", sp + 1, (int)why_reset,
                 boot_guard_is_safe() ? " (safe boot)" : "");
        scene_run_record_clear();
        return;
    }
    *sp = 0;
    const char *name = sp + 1;
    int cap = atoi(rec);
    tl_doc_t *tl = scene_store_name_valid(name) && cap >= 0 && cap <= 255 ? load(name) : NULL;
    const char *why = "scene gone or no longer timed";
    if (!tl || scene_run_resume(name, tl, (uint8_t)cap, &why) != 0) {
        ESP_LOGW(TAG, "not resuming '%s': %s", name, why);
        scene_run_record_clear();
        return;
    }
    ESP_LOGI(TAG, "resumed '%s' after a reboot", name);
}

#endif
