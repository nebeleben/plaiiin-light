// The tunes of a hardcoded effect as gen_hardcoded.py writes the code for
// them: saved whole, read back as saved, and unchanged when the save fails.
// Runs on the generated files of the tower's dynfire (six tunes) and of the
// carousel (three).
#include "carousel_params.h"
#include "dynfire_params.h"
#include "config_store.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

// ---- the settings store: one value per key ----------------------------------
static struct { char key[16]; char value[2048]; } s_nvs[4];
static esp_err_t s_save = ESP_OK;

static char *slot(const char *key)
{
    for (int i = 0; i < 4; i++) {
        if (!s_nvs[i].key[0]) strcpy(s_nvs[i].key, key);
        if (strcmp(s_nvs[i].key, key) == 0) return s_nvs[i].value;
    }
    assert(!"too many keys");
    return NULL;
}

esp_err_t config_store_set_str(const char *key, const char *value)
{
    if (s_save == ESP_OK) strcpy(slot(key), value);
    return s_save;
}

void config_get_str_or(const char *key, char *out, size_t cap, const char *fallback)
{
    const char *v = slot(key);
    snprintf(out, cap, "%s", v[0] && strlen(v) < cap ? v : fallback);
}

static int put(int (*apply)(const char *, size_t), const char *json) { return apply(json, strlen(json)); }

static void test_six_tunes_are_saved_and_come_back(void)
{
    float defaults[DYNFIRE_PARAM_COUNT];
    memcpy(defaults, dynfire_params, sizeof(defaults));
    assert(put(dynfire_apply_params_json, "{\"speed\":7.25,\"cooling\":2.5,\"sparkMin\":200}") == 3);
    float set[DYNFIRE_PARAM_COUNT];
    memcpy(set, dynfire_params, sizeof(set));
    assert(set[DYNFIRE_PARAM_speed] == 7.25f && set[DYNFIRE_PARAM_sparkMin] == 200);

    memcpy(dynfire_params, defaults, sizeof(defaults));   // a restart
    dynfire_params_load_nvs();
    assert(memcmp(dynfire_params, set, sizeof(set)) == 0);
}

static void test_a_start_keeps_the_tunes(void)   // every start reads them back
{
    assert(put(carousel_apply_params_json, "{\"dwell\":12,\"fade\":0.5}") == 2);
    for (int i = 0; i < 3; i++) carousel_params_load_nvs();
    assert(carousel_params[CAROUSEL_PARAM_dwell] == 12 && carousel_params[CAROUSEL_PARAM_fade] == 0.5f);
    assert(carousel_params[CAROUSEL_PARAM_shuffle] == 0);
}

static void test_what_older_firmware_saved_is_read(void)   // the whole GET answer
{
    char json[1024];
    assert(put(carousel_apply_params_live, "{\"dwell\":33,\"fade\":4,\"shuffle\":1}") == 3);
    assert(carousel_get_params_json(json, sizeof(json)) > 0);
    strcpy(slot("hc_p_carousel"), json);
    assert(put(carousel_apply_params_live, "{\"dwell\":5,\"fade\":1,\"shuffle\":0}") == 3);
    carousel_params_load_nvs();
    assert(carousel_params[CAROUSEL_PARAM_dwell] == 33 && carousel_params[CAROUSEL_PARAM_fade] == 4);
    assert(carousel_params[CAROUSEL_PARAM_shuffle] == 1);
}

static void test_a_failed_save_changes_nothing(void)
{
    float before[DYNFIRE_PARAM_COUNT];
    char saved[2048];
    memcpy(before, dynfire_params, sizeof(before));
    strcpy(saved, slot("hc_p_dynfire"));
    s_save = ESP_FAIL;
    assert(put(dynfire_apply_params_json, "{\"speed\":1}") == -1);
    s_save = ESP_OK;
    assert(memcmp(dynfire_params, before, sizeof(before)) == 0);
    assert(strcmp(saved, slot("hc_p_dynfire")) == 0);
}

static void test_limits_and_rubbish(void)
{
    assert(put(dynfire_apply_params_json, "{\"speed\":99,\"sparkMax\":-5}") == 2);
    assert(dynfire_params[DYNFIRE_PARAM_speed] == 10 && dynfire_params[DYNFIRE_PARAM_sparkMax] == 0);
    assert(put(dynfire_apply_params_json, "{\"nosuch\":1}") == 0);
    assert(put(dynfire_apply_params_json, "{\"speed\":\"x\"}") == 0);
    assert(put(dynfire_apply_params_json, "") == 0);
    assert(dynfire_params[DYNFIRE_PARAM_speed] == 10);
}

static void test_the_longest_numbers_fit(void)
{
    assert(put(dynfire_apply_params_json, "{\"speed\":1.234567e0,\"cooling\":0.512345678,\"sparkMin\":0.000123456789,"
               "\"sparkMax\":123.456789,\"hueRange\":1.23456789e-30,\"reverse\":1.23456e-38}") == 6);
    dynfire_params_load_nvs();
    assert(dynfire_params[DYNFIRE_PARAM_hueRange] > 0);
}

int main(void)
{
    test_six_tunes_are_saved_and_come_back();
    test_a_start_keeps_the_tunes();
    test_what_older_firmware_saved_is_read();
    test_a_failed_save_changes_nothing();
    test_limits_and_rubbish();
    test_the_longest_numbers_fit();
    printf("test_hardcoded_params: 6 tests ok\n");
    return 0;
}
