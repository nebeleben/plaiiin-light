/* A lamp's custom form: stored as text in LAMP_FORM_PATH, applied as the
 * canonical-to-wire remap of led_control and the segment table the script
 * player hands to the runtime. See lamp_form.h. */
#include "lamp_form.h"
#include "lamp_form_decide.h"
#include "form_map.h"
#include "config_store.h"
#include "frame_store.h"
#include "js_api.h"
#include "js_storage.h"
#include "embedded_scripts.h"
#include "led_control.h"
#include "light_api.h"

#include "esp_log.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "lamp_form";

/* lamp_form_store and lamp_form_remove come from the HTTP and the BLE task. */
static StaticSemaphore_t s_mutex_buf;
static SemaphoreHandle_t s_mutex;

static void lock(void)   { if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY); }
static void unlock(void) { if (s_mutex) xSemaphoreGive(s_mutex); }

/* All on the heap, allocated by the first form stored (s_form) or applied (the
 * tables) and never freed: the player and led_control keep pointers into the
 * tables. A lamp that never has a form allocates nothing. */
static lamp_form_t *s_form;          /* the stored form */
static bool s_stored;
static uint16_t *s_map;              /* FORM_MAX_LEDS entries, map[canonical] = wire */
static plbc_segment_t *s_segs;       /* FORM_MAX_SEGMENTS entries */
static int s_n_segs;
static volatile bool s_applied;

bool lamp_form_supported(void)
{
    return strcmp(LAMPOS_FORM_STR, "strip") == 0;
}

bool lamp_form_stored(void)  { return s_stored; }
bool lamp_form_applied(void) { return s_applied; }

const lamp_form_t *lamp_form_get(void)
{
    return s_stored ? s_form : NULL;
}

const plbc_segment_t *lamp_form_segments(int *n)
{
    bool on = s_applied;
    if (n) *n = on ? s_n_segs : 0;
    return on ? s_segs : NULL;
}

size_t lamp_form_text(char *out, size_t max)
{
    if (!out || max == 0) return 0;
    out[0] = '\0';
    js_storage_files_lock();
    FILE *f = fopen(LAMP_FORM_PATH, "rb");
    size_t got = 0;
    if (f) {
        got = fread(out, 1, max - 1, f);
        fclose(f);
    }
    js_storage_files_unlock();
    out[got] = '\0';
    return got;
}

static bool tables_ready(void)
{
    if (!s_map) s_map = (uint16_t *)malloc(FORM_MAX_LEDS * sizeof(uint16_t));
    if (!s_segs) s_segs = (plbc_segment_t *)malloc(FORM_MAX_SEGMENTS * sizeof(plbc_segment_t));
    if (!s_map || !s_segs) {
        ESP_LOGW(TAG, "no memory for the form's tables: the form is not applied");
        return false;
    }
    return true;
}

/* Rewrites the tables and sets the remap. No player runs (boot, or halted).
 * led_control lets go of the table before it is rewritten. */
static void apply(const lamp_form_t *f)
{
    if (!tables_ready()) return;
    if (s_applied) {
        s_applied = false;
        led_control_set_remap(NULL, 0);
    }
    form_map_build(f, s_map);
    for (int i = 0; i < f->n_segments; i++) {
        const form_segment_t *g = &f->segments[i];
        s_segs[i] = (plbc_segment_t){ .first = g->first, .w = g->w, .h = g->h, .kind = g->kind };
    }
    s_n_segs = f->n_segments;
    led_control_set_remap(s_map, f->count);
    s_applied = led_control_has_remap();
    if (s_applied) ESP_LOGI(TAG, "form '%s' applied: %d LEDs in %d segments", f->name, f->count, f->n_segments);
    else ESP_LOGW(TAG, "form '%s' not applied: led_control refused %d LEDs", f->name, f->count);
}

static void unapply(void)
{
    if (!s_applied) return;
    s_applied = false;
    led_control_set_remap(NULL, 0);
    ESP_LOGI(TAG, "form removed: the lamp is a plain strip");
}

/* What is on the LEDs, noted before the remap changes so it can be put back. */
typedef struct {
    bool effect;
    char name[64];
    uint32_t clock_ms;
} live_light_t;

/* A running effect is halted, named or not: it measured the old grid, and the
 * tables must not change under it. Only a named one can be started again. */
static void halt_live(live_light_t *l)
{
    memset(l, 0, sizeof(*l));
    if (!js_api_is_running()) return;
    const char *cur = js_api_current_name();
    if (cur && cur[0]) {
        l->effect = true;
        snprintf(l->name, sizeof(l->name), "%s", cur);
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
        if (!js_api_clock_ms(&l->clock_ms)) l->clock_ms = 0;
#endif
    }
    js_api_halt();
}

/* The same light through the new remap. An effect starts again quietly (no
 * NVS, swarm or MQTT; the selection is untouched) at the clock it had, so it
 * measures the new grid. A drawn frame or image is painted again from the
 * storage: the frame led_control holds is in the old order. A solid colour
 * looks the same in any order; a stream's next frame paints over it. */
static void restore_live(const live_light_t *l)
{
    if (!led_control_is_on()) return;   /* power-on puts the look up */
    if (l->effect) {
        if (js_api_is_running()) return;   /* something else was started meanwhile */
        if (js_api_start_at(l->name, l->clock_ms, esp_log_timestamp() & 0xFFFFFFu, NULL) != ESP_OK)
            ESP_LOGW(TAG, "effect '%s' did not start again", l->name);
        return;
    }
    char mode[16] = {0};
    light_api_get_mode(mode, sizeof(mode));
    if (strcmp(mode, "frame") == 0) (void)frame_store_display();
}

/* Takes the files lock itself (it is recursive). */
static bool file_exists(void)
{
    js_storage_files_lock();
    FILE *f = fopen(LAMP_FORM_PATH, "rb");
    bool found = f != NULL;
    if (f) fclose(f);
    js_storage_files_unlock();
    return found;
}

/* Reads and parses the stored file into *out. */
static bool load(lamp_form_t *out)
{
    char *text = (char *)malloc(FORM_MAX_TEXT + 2);
    if (!text) {
        ESP_LOGW(TAG, "no memory to read the stored form");
        return false;
    }
    js_storage_files_lock();
    FILE *f = fopen(LAMP_FORM_PATH, "rb");
    size_t len = 0;
    bool found = f != NULL;
    if (f) {
        len = fread(text, 1, FORM_MAX_TEXT + 1, f);   /* one more: the parser refuses a longer text */
        fclose(f);
    }
    js_storage_files_unlock();
    bool ok = false;
    if (found) {
        int line = 0;
        char err[96];
        ok = form_text_parse(text, len, out, &line, err, sizeof(err));
        if (!ok) ESP_LOGW(TAG, "stored form ignored, line %d: %s", line, err);
    }
    free(text);
    return ok;
}

void lamp_form_boot(void)
{
    if (!s_mutex) s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_buf);
    if (!lamp_form_supported()) return;
    if (!file_exists()) return;   /* no form: nothing allocated, nothing changes */

    lamp_form_t *form = (lamp_form_t *)malloc(sizeof(*form));
    if (!form) {
        ESP_LOGW(TAG, "no memory for the stored form: not applied");
        return;
    }
    lock();
    if (load(form)) {
        s_form = form;
        s_stored = true;
        int lamp_count = led_control_get_count();
        if (lamp_form_decide_apply(true, true, lamp_count, form->count)) apply(form);
        else ESP_LOGW(TAG, "stored form '%s' has %d LEDs, the lamp %d: not applied",
                      form->name, form->count, lamp_count);
    } else {
        free(form);
    }
    unlock();
}

static void erase_form_prompt(void)
{
    static const char *const keys[] = { CONFIG_KEY_FORM_PROMPT };
    if (config_store_erase_keys(keys, 1) != ESP_OK)
        ESP_LOGW(TAG, "the AI text override could not be erased");
}

static lamp_form_result_t write_text(const char *text, size_t len)
{
    esp_err_t err = js_storage_put_file(LAMP_FORM_PATH, text, len, NULL, 0, false);
    if (err == ESP_OK) return LAMP_FORM_OK;
    ESP_LOGW(TAG, "form text not stored: %s", esp_err_to_name(err));
    return err == JS_STORAGE_FULL ? LAMP_FORM_FULL : LAMP_FORM_IO;
}

/* The parsed form becomes the stored one. Takes ownership of *f. */
static void adopt(lamp_form_t *f)
{
    if (s_form) {
        memcpy(s_form, f, sizeof(*f));
        free(f);
    } else {
        s_form = f;
    }
    s_stored = true;
}

/* Saves the text and the new LED count, both or neither. */
static lamp_form_result_t store_for_restart(const char *text, size_t len, int count)
{
    int32_t old = 0;
    bool had = config_store_get_i32(CONFIG_KEY_LED_COUNT, &old) == ESP_OK;
    if (config_store_set_i32(CONFIG_KEY_LED_COUNT, count) != ESP_OK) {
        ESP_LOGW(TAG, "LED count %d not saved", count);
        return LAMP_FORM_IO;
    }
    lamp_form_result_t r = write_text(text, len);
    if (r != LAMP_FORM_OK) {
        static const char *const keys[] = { CONFIG_KEY_LED_COUNT };
        esp_err_t back = had ? config_store_set_i32(CONFIG_KEY_LED_COUNT, old)
                             : config_store_erase_keys(keys, 1);
        if (back != ESP_OK) ESP_LOGE(TAG, "LED count not put back");
        return r;
    }
    return LAMP_FORM_OK_RESTART;
}

bool lamp_form_segments_effect_present(void) { return js_storage_exists("segments"); }

/* The wiring-check effect, so a new form can be tried at once. An existing
 * script of that name is left alone; a failure only costs the effect. */
static void install_segments_effect(void)
{
    extern const uint8_t segments_js_start[] asm("_binary_segments_js_start");
    extern const uint8_t segments_js_end[]   asm("_binary_segments_js_end");
    if (js_storage_exists("segments")) return;
    esp_err_t e = install_embedded_script("segments", segments_js_start, segments_js_end);
    if (e != ESP_OK) ESP_LOGW(TAG, "segments effect not installed: %s", esp_err_to_name(e));
}

lamp_form_result_t lamp_form_store(const char *text, size_t len, int agreed_count,
                                   int *err_line, char *err, size_t err_size)
{
    if (!lamp_form_supported()) return LAMP_FORM_UNSUPPORTED;
    int line_local = 0;
    char err_local[8];
    if (!err_line) err_line = &line_local;
    if (!err || err_size == 0) { err = err_local; err_size = sizeof(err_local); }
    if (!text) text = "";

    lamp_form_t *f = (lamp_form_t *)malloc(sizeof(*f));
    if (!f) return LAMP_FORM_IO;
    if (!form_text_parse(text, len, f, err_line, err, err_size)) {
        free(f);
        return LAMP_FORM_BAD_TEXT;
    }

    lock();
    lamp_form_result_t r;
    switch (lamp_form_decide_store(true, led_control_get_count(), f->count, agreed_count)) {
    case FORM_STORE_OK:
        r = write_text(text, len);
        if (r != LAMP_FORM_OK) { free(f); break; }
        adopt(f);
        erase_form_prompt();
        if (tables_ready()) {
            live_light_t l;
            halt_live(&l);
            apply(s_form);
            restore_live(&l);
        }
        break;
    case FORM_STORE_OK_RESTART:
        r = store_for_restart(text, len, f->count);
        if (r != LAMP_FORM_OK_RESTART) { free(f); break; }
        adopt(f);
        erase_form_prompt();
        ESP_LOGI(TAG, "form '%s' stored with %d LEDs: restart to apply", s_form->name, s_form->count);
        break;
    case FORM_STORE_UNSUPPORTED:
        free(f);
        r = LAMP_FORM_UNSUPPORTED;
        break;
    case FORM_STORE_COUNT:
    default:
        free(f);
        r = LAMP_FORM_COUNT;
        break;
    }
    unlock();
    if (r == LAMP_FORM_OK || r == LAMP_FORM_OK_RESTART) install_segments_effect();
    return r;
}

esp_err_t lamp_form_remove(void)
{
    lock();
    js_storage_files_lock();
    remove(LAMP_FORM_PATH);
    bool still = file_exists();
    js_storage_files_unlock();
    if (still) {
        unlock();
        ESP_LOGW(TAG, "stored form could not be deleted");
        return ESP_FAIL;
    }
    /* s_stored stays true until the form is no longer applied: readers that see
     * lamp_form_applied() rely on lamp_form_get() not being NULL (halt_live can
     * wait about a second for the player). */
    if (s_applied) {
        live_light_t l;
        halt_live(&l);
        unapply();
        s_stored = false;
        restore_live(&l);
    } else {
        s_stored = false;
    }
    unlock();
    return ESP_OK;
}

void lamp_form_erase(void)
{
    js_storage_files_lock();
    remove(LAMP_FORM_PATH);
    js_storage_files_unlock();
}
