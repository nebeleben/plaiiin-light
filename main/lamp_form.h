/* A lamp's custom form: the form text kept on the storage, and the form applied
 * to the LEDs (the canonical-to-wire remap in led_control, the segment table the
 * scripts see). Only the strip build takes a form. A lamp with no stored form
 * runs as before: nothing is allocated and no remap is set. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "form_text.h"
#include "plbc.h"

#define LAMP_FORM_PATH "/storage/_form.txt"   /* '_': internal, no script listing shows it */

/* Once at boot, after led_control_init and js_storage_init and before any
 * player starts: loads the stored form and applies it when the decision says
 * so (lamp_form_decide_apply). */
void lamp_form_boot(void);

bool lamp_form_supported(void);            /* the strip build */
bool lamp_form_stored(void);
bool lamp_form_applied(void);
/* The stored form, or NULL. Valid until the next lamp_form_store. */
const lamp_form_t *lamp_form_get(void);
/* The stored text into out (NUL-terminated, at most max-1 bytes); its length,
 * 0 when none is stored. */
size_t lamp_form_text(char *out, size_t max);
/* The applied form's segment table and its length, or NULL and 0. The table
 * stays valid for as long as the firmware runs. */
const plbc_segment_t *lamp_form_segments(int *n);

typedef enum {
    LAMP_FORM_OK,            /* stored and applied */
    LAMP_FORM_OK_RESTART,    /* stored with its LED count; the caller restarts the lamp */
    LAMP_FORM_UNSUPPORTED,   /* not the strip build */
    LAMP_FORM_BAD_TEXT,      /* the text does not parse; err_line and err say why */
    LAMP_FORM_COUNT,         /* other LED count than the lamp's, not agreed */
    LAMP_FORM_FULL,          /* no room on the storage */
    LAMP_FORM_IO,            /* the text or the LED count could not be saved */
} lamp_form_result_t;

/* agreed_count < 0 = no agreement. On LAMP_FORM_BAD_TEXT err_line and err are
 * filled. Every refusal leaves the stored form, the applied form and the LED
 * count as they were. On LAMP_FORM_OK_RESTART the text and the new LED count
 * are saved and nothing is applied; the caller restarts the lamp. A store
 * also erases the AI text override (CONFIG_KEY_FORM_PROMPT). */
lamp_form_result_t lamp_form_store(const char *text, size_t len, int agreed_count,
                                   int *err_line, char *err, size_t err_size);

/* True when a script named "segments" is on the storage. A successful
 * lamp_form_store installs the embedded wiring-check effect under that name
 * unless a script of that name exists. Always false off the strip build. */
bool lamp_form_segments_effect_present(void);

/* Deletes the stored form; the lamp is a plain strip at once. ESP_FAIL: the
 * file could not be deleted, nothing changed. */
esp_err_t lamp_form_remove(void);

/* Deletes the stored file only, for factory_reset_full (which restarts the lamp). */
void lamp_form_erase(void);
