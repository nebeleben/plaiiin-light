/* lamp_form.h for the builds that take no custom form (every form but strip):
 * nothing is stored, applied or allocated, and the parser is not linked. */
#include "lamp_form.h"

void lamp_form_boot(void) {}
bool lamp_form_supported(void) { return false; }
bool lamp_form_stored(void) { return false; }
bool lamp_form_applied(void) { return false; }
bool lamp_form_segments_effect_present(void) { return false; }
const lamp_form_t *lamp_form_get(void) { return NULL; }

size_t lamp_form_text(char *out, size_t max)
{
    if (out && max > 0) out[0] = '\0';
    return 0;
}

const plbc_segment_t *lamp_form_segments(int *n)
{
    if (n) *n = 0;
    return NULL;
}

lamp_form_result_t lamp_form_store(const char *text, size_t len, int agreed_count,
                                   int *err_line, char *err, size_t err_size)
{
    (void)text; (void)len; (void)agreed_count;
    if (err_line) *err_line = 0;
    if (err && err_size > 0) err[0] = '\0';
    return LAMP_FORM_UNSUPPORTED;
}

esp_err_t lamp_form_remove(void) { return ESP_ERR_NOT_SUPPORTED; }
void lamp_form_erase(void) {}
