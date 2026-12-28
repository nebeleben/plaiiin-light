#include "http_server.h"
#include "http_timed.h"
#include "http_slowest.h"
#include "captive_portal.h"
#include "device_id.h"
#include "light_api.h"
#include "ws_server.h"
#include "ota_update.h"
#include "plaiiin_mqtt.h"
#include "config_store.h"
#include "led_control.h"
#include "js_storage.h"
#include "pairing.h"
#include "boot_guard.h"
#include "scene_api.h"
#include "buttons.h"
#include "time_sync.h"
#include "form_prompt.h"
#include "wormhole.h"
#include "wifi.h"
#include "js_api.h"
#include "lamp_form.h"
#include "image_api.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include "esp_rom_crc.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "http_server";

static void json_escape_append(const char *in, char *out, size_t out_len);

// Forward declarations for the embedded /api docs page so the content-negotiating
// /api handler below can fall through to the HTML page. The full block of
// extern declarations for the other portal pages lives further down.
extern const uint8_t api_html_start[] asm("_binary_api_html_gz_start");
extern const uint8_t api_html_end[]   asm("_binary_api_html_gz_end");

// GET /api - browsers (Accept: text/html) get the docs page; everything else
// gets the JSON device-info payload below.
static esp_err_t api_html_handler(httpd_req_t *req)
{
    portal_send_html(req, api_html_start, api_html_end, NULL);
    return ESP_OK;
}

// GET /api - device info (reads NVS with Kconfig fallback)
static esp_err_t api_info_handler(httpd_req_t *req)
{
    // Content-negotiate: a browser hitting /api as a page wants HTML; CLI/JS
    // clients sending Accept: application/json (or no Accept) get JSON.
    char accept[128] = {0};
    if (httpd_req_get_hdr_value_str(req, "Accept", accept, sizeof(accept) - 1) == ESP_OK) {
        if (strstr(accept, "text/html") && !strstr(accept, "application/json")) {
            return api_html_handler(req);
        }
    }

    char node_name[64], vendor[64], api_ver[32];
    char lamp_type[32], lamp_form[32], model_name[64], model_version[32];

    config_get_str_or(CONFIG_KEY_NODE_NAME, node_name, sizeof(node_name), CONFIG_PLAIIIN_NODE_NAME);
    config_get_str_or(CONFIG_KEY_VENDOR_NAME, vendor, sizeof(vendor), CONFIG_PLAIIIN_VENDOR_NAME);
    config_get_str_or(CONFIG_KEY_API_VERSION, api_ver, sizeof(api_ver), CONFIG_PLAIIIN_API_VERSION);

    config_get_str_or(CONFIG_KEY_LAMP_TYPE, lamp_type, sizeof(lamp_type), CONFIG_PLAIIIN_LAMP_TYPE);
    config_get_str_or(CONFIG_KEY_LAMP_FORM, lamp_form, sizeof(lamp_form), CONFIG_PLAIIIN_FORM);
    config_get_str_or(CONFIG_KEY_MODEL_NAME, model_name, sizeof(model_name), CONFIG_PLAIIIN_MODEL_NAME);
    if (model_name[0] == '\0') snprintf(model_name, sizeof(model_name), "%s", node_name);
    config_get_str_or(CONFIG_KEY_MODEL_VERSION, model_version, sizeof(model_version), CONFIG_PLAIIIN_MODEL_VERSION);

    int32_t led_pin = config_get_i32_or(CONFIG_KEY_LED_PIN, CONFIG_PLAIIIN_LED_PIN);
    int32_t led_clk_pin = config_get_i32_or(CONFIG_KEY_LED_CLK_PIN, CONFIG_PLAIIIN_LED_CLK_PIN);
    int rotation       = led_control_get_rotation();
    int origin         = led_control_get_origin();
    bool serpentine    = led_control_get_serpentine();
    int serp_axis      = led_control_get_serp_axis();
    int led_count = led_control_get_count();

    char led_type_str[16] = {0};
    config_get_str_or(CONFIG_KEY_LED_TYPE, led_type_str, sizeof(led_type_str), CONFIG_PLAIIIN_LED_TYPE);

    int phys_w = led_control_get_physical_w();
    int phys_h = led_control_get_physical_h();
    int logical_w = led_control_get_logical_w();
    int logical_h = led_control_get_logical_h();
    int px_group_w = led_control_get_pixel_group_w();
    int px_group_h = led_control_get_pixel_group_h();
    int32_t btn_pwr  = config_get_i32_or(CONFIG_KEY_BTN_PWR_PIN,  CONFIG_PLAIIIN_BTN_PWR_PIN);
    int32_t btn_next = config_get_i32_or(CONFIG_KEY_BTN_NEXT_PIN, CONFIG_PLAIIIN_BTN_NEXT_PIN);
    int32_t btn_prev = config_get_i32_or(CONFIG_KEY_BTN_PREV_PIN, CONFIG_PLAIIIN_BTN_PREV_PIN);

    char json[1280];
    char form_name[6 * FORM_MAX_NAME + 1] = "";   // a \u00xx escape takes 6 bytes per input byte
    const lamp_form_t *cf = lamp_form_applied() ? lamp_form_get() : NULL;
    bool custom_form = cf != NULL;
    if (cf) json_escape_append(cf->name, form_name, sizeof(form_name));
    int n = snprintf(json, sizeof(json),
        "{\"vendor\":\"%s\",\"apiVersion\":\"%s\",\"firmwareVersion\":\"%s\","
        "\"nodeName\":\"%s\",\"deviceId\":\"%s\","
        "\"ledPin\":%ld,\"ledClkPin\":%ld,\"ledCount\":%d,\"ledType\":\"%s\","
        "\"lampType\":\"%s\",\"lampForm\":\"%s\",\"modelName\":\"%s\",\"modelVersion\":\"%s\","
        "\"physicalW\":%d,\"physicalH\":%d,"
        "\"logicalW\":%d,\"logicalH\":%d,"
        "\"pixelGroupW\":%d,\"pixelGroupH\":%d,"
        "\"rotation\":%d,\"origin\":%d,\"serpentine\":%s,\"serpentineAxis\":%d,"
        "\"buttonPwrPin\":%ld,\"buttonNextPin\":%ld,\"buttonPrevPin\":%ld,"
        "\"timedScenes\":%s,"
        "\"customForm\":%s,\"formName\":\"%s\"}",
        vendor, api_ver, CONFIG_PLAIIIN_FIRMWARE_VERSION,
        node_name, device_id_get(), (long)led_pin, (long)led_clk_pin, led_count,
        led_type_str, lamp_type, lamp_form, model_name, model_version,
        phys_w, phys_h, logical_w, logical_h, px_group_w, px_group_h,
        rotation, origin, serpentine ? "true" : "false", serp_axis,
        (long)btn_pwr, (long)btn_next, (long)btn_prev,
#ifdef CONFIG_PLAIIIN_TIMED_SCENES
        "true",
#else
        "false",
#endif
        custom_form ? "true" : "false", form_name);
    if (n < 0 || n >= (int)sizeof(json)) {
        ESP_LOGW(TAG, "info json truncated (%d/%u)", n, (unsigned)sizeof(json));
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// GET /api/storage -> {"total":N,"used":N,"free":N,"unusable":N,"files":N}
//   used + free + unusable = total
static esp_err_t storage_info_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    size_t total = 0, used = 0, free_b = 0, files = 0;
    esp_err_t err = js_storage_info(&total, &used, &free_b, &files);
    if (err != ESP_OK) {
        // SPIFFS not mounted (older flash without storage partition).
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"total\":0,\"used\":0,\"free\":0,\"unusable\":0,\"files\":0}");
        return ESP_OK;
    }
    /* free is what can be stored in addition. unusable is the rest of the
     * space no file takes: deleted data the file system can't hand out again
     * as things stand, and the reserve (has_room() in js_storage.c). It changes as files come and go. */
    size_t on_paper = (used > total) ? 0 : (total - used);
    size_t unusable = (free_b > on_paper) ? 0 : (on_paper - free_b);
    char json[160];
    snprintf(json, sizeof(json),
        "{\"total\":%u,\"used\":%u,\"free\":%u,\"unusable\":%u,\"files\":%u}",
        (unsigned)total, (unsigned)used, (unsigned)free_b, (unsigned)unusable, (unsigned)files);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// ---- timed handlers --------------------------------------------------------
//
// Every handler is registered through http_timed_register(): the server calls
// timed_handler(), which calls the real one and notes how long it took. Its
// entry here stands in for the handler's user_ctx, which the real handler
// gets back. All handlers run on the server's one task, and so do these notes
// and /api/health that reads them: no lock.

#define TIMED_MAX 128   // max_uri_handlers is 117

typedef struct {
    esp_err_t (*handler)(httpd_req_t *r);
    void *user_ctx;
} timed_entry_t;

static timed_entry_t s_timed[TIMED_MAX];
static int s_timed_count;
static http_slowest_t s_slowest;

static esp_err_t timed_handler(httpd_req_t *req)
{
    const timed_entry_t *e = req->user_ctx;
    req->user_ctx = e->user_ctx;
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = e->handler(req);
    int64_t now = esp_timer_get_time();
    http_slowest_note(&s_slowest, http_method_str(req->method), req->uri, (uint32_t)((now - t0) / 1000),
                      now / 1000000);
    return err;
}

esp_err_t http_timed_register(httpd_handle_t server, const httpd_uri_t *uri)
{
    if (s_timed_count >= TIMED_MAX) {   // not timed, but there
        ESP_LOGW(TAG, "%s %s: not timed, too many handlers", http_method_str(uri->method), uri->uri);
        return httpd_register_uri_handler(server, uri);
    }
    timed_entry_t *e = &s_timed[s_timed_count];
    e->handler = uri->handler;
    e->user_ctx = uri->user_ctx;
    httpd_uri_t timed = *uri;
    timed.handler = timed_handler;
    timed.user_ctx = e;
    esp_err_t err = httpd_register_uri_handler(server, &timed);
    if (err == ESP_OK) s_timed_count++;
    return err;
}

// GET /api/health -> {"freeHeap":N,"minHeap":N,"largestBlock":N,"uptime":N,"resetReason":"...","fps":N,"safeBoot":bool,
//                     "slowest":{"ms":N,"request":"METHOD /path","at":N},"slowRequests":N}
//
// "slowest": the request whose handler took longest since boot, and when it
// ended (seconds since boot); "slowRequests": how many took 5 s or more. A
// lamp that pings but does not answer for a while is busy with one request:
// this names it once it answers again.
//
// Hardware-test-suite metrics endpoint (read-only). "fps" reuses the same
// rolling-render-fps accessor as /api/state (js_api_get_fps()) rather than
// inventing a second source of truth.
static esp_err_t health_get_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;

    uint32_t free_heap = esp_get_free_heap_size();
    uint32_t min_heap = esp_get_minimum_free_heap_size();
    // Largest single allocation that can succeed right now: fragmentation
    // shows here long before freeHeap looks low.
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    int64_t uptime_s = esp_timer_get_time() / 1000000;
    int fps = (int)(js_api_get_fps() + 0.5f);

    const char *reset_reason;
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:  reset_reason = "poweron";  break;
        case ESP_RST_SW:       reset_reason = "sw";       break;
        case ESP_RST_PANIC:    reset_reason = "panic";    break;
        case ESP_RST_INT_WDT:  reset_reason = "int_wdt";  break;
        case ESP_RST_TASK_WDT: reset_reason = "task_wdt"; break;
        case ESP_RST_BROWNOUT: reset_reason = "brownout"; break;
        case ESP_RST_DEEPSLEEP: reset_reason = "deepsleep"; break;
        default:                reset_reason = "unknown";  break;
    }

    char json[384];
    snprintf(json, sizeof(json),
        "{\"freeHeap\":%u,\"minHeap\":%u,\"largestBlock\":%u,\"uptime\":%lld,\"resetReason\":\"%s\",\"fps\":%d,\"safeBoot\":%s,"
        "\"slowest\":{\"ms\":%lu,\"request\":\"%s\",\"at\":%lld},\"slowRequests\":%lu}",
        (unsigned)free_heap, (unsigned)min_heap, (unsigned)largest, (long long)uptime_s, reset_reason, fps,
        boot_guard_is_safe() ? "true" : "false", (unsigned long)s_slowest.ms, s_slowest.request,
        (long long)s_slowest.at_s, (unsigned long)s_slowest.slow);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// Phase 26 — per-lamp physical-form descriptor injected into AI compose
// prompts. GET returns {form, default, override, hasOverride, effective};
// PUT replaces the editable override (empty body clears it); DELETE clears it.
// All three sit behind pairing_http_check, consistent with /api/mqtt etc.

// Append `in` to the JSON string already in `out`, escaping it as a JSON
// string body. `out` must already be NUL-terminated; stays within out_len.
static void json_escape_append(const char *in, char *out, size_t out_len)
{
    size_t o = strlen(out);
    for (const char *p = in; *p && o + 7 < out_len; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (c == '\r') { out[o++] = '\\'; out[o++] = 'r'; }
        else if (c == '\t') { out[o++] = '\\'; out[o++] = 't'; }
        else if (c < 0x20)  { o += snprintf(out + o, out_len - o, "\\u%04x", c); }
        else out[o++] = (char)c;
    }
    out[o] = '\0';
}

// GET /api/form-prompt
//
// Phase 29 — for form == "wormhole" the response gains a "mode" string and a
// "byMode":{"strip":…,"mirror":…} object carrying both firmware default
// descriptors so a client can preview/switch without a round-trip. "default"
// and "effective" reflect the current wh_mode; a user override still applies
// globally (it is "effective" for both modes). Non-wormhole responses are
// unchanged from Phase 26.
static esp_err_t form_prompt_get_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;

    char lamp_form[32];
    config_get_str_or(CONFIG_KEY_LAMP_FORM, lamp_form, sizeof(lamp_form), CONFIG_PLAIIIN_FORM);

    bool is_wormhole = wormhole_is_wormhole();

    // def holds a generated custom-form text (up to FORM_PROMPT_MAX) and ovr a
    // stored override (up to 2048 bytes, as the PUT accepts): heap, not stack.
    char *def = calloc(1, FORM_PROMPT_MAX);
    char *ovr = calloc(1, 2049);
    char *json = NULL;
    if (!def || !ovr) goto oom;
    form_prompt_build_default(def, FORM_PROMPT_MAX);
    bool has_override =
        (config_store_get_str(CONFIG_KEY_FORM_PROMPT, ovr, 2049) == ESP_OK && ovr[0]);

    // byMode always carries both firmware defaults regardless of override.
    char strip_desc[1024] = {0}, mirror_desc[1024] = {0};
    if (is_wormhole) {
        form_prompt_build_for_mode(0, strip_desc, sizeof(strip_desc));
        form_prompt_build_for_mode(1, mirror_desc, sizeof(mirror_desc));
    }

    // Worst case every byte escapes to \u00xx (6 bytes); the effective text is
    // def or ovr. 256 covers the keys and punctuation.
    size_t cap = 256 + 6 * (strlen(lamp_form) + strlen(def) + strlen(ovr) +
                            (has_override ? strlen(ovr) : strlen(def)) +
                            strlen(strip_desc) + strlen(mirror_desc));
    json = malloc(cap);
    if (!json) goto oom;
    json[0] = '\0';
    strcat(json, "{\"form\":\"");
    json_escape_append(lamp_form, json, cap);
    if (is_wormhole) {
        strcat(json, "\",\"mode\":\"");
        strcat(json, (wormhole_mode() == WORMHOLE_MODE_MIRROR) ? "mirror" : "strip");
    }
    strcat(json, "\",\"default\":\"");
    json_escape_append(def, json, cap);
    strcat(json, "\",\"override\":\"");
    if (has_override) json_escape_append(ovr, json, cap);
    strcat(json, has_override ? "\",\"hasOverride\":true,\"effective\":\""
                              : "\",\"hasOverride\":false,\"effective\":\"");
    json_escape_append(has_override ? ovr : def, json, cap);
    strcat(json, "\"");
    if (is_wormhole) {
        strcat(json, ",\"byMode\":{\"strip\":\"");
        json_escape_append(strip_desc, json, cap);
        strcat(json, "\",\"mirror\":\"");
        json_escape_append(mirror_desc, json, cap);
        strcat(json, "\"}");
    }
    strcat(json, "}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    free(json);
    free(ovr);
    free(def);
    return ESP_OK;

oom:
    free(json);
    free(ovr);
    free(def);
    return ESP_FAIL;
}

// PUT /api/form-prompt — body is the raw override text (empty body clears it).
static esp_err_t form_prompt_put_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_CREATOR) != ESP_OK) return ESP_FAIL;
    int content_len = req->content_len;
    if (content_len < 0 || content_len > 2048) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");
        return ESP_FAIL;
    }
    char *buf = malloc(content_len + 1);
    if (!buf) return ESP_FAIL;
    int received = 0;
    while (received < content_len) {
        int ret = httpd_req_recv(req, buf + received, content_len - received);
        if (ret <= 0) { free(buf); return ESP_FAIL; }
        received += ret;
    }
    buf[content_len] = '\0';

    esp_err_t err;
    if (content_len == 0) {
        const char *keys[] = { CONFIG_KEY_FORM_PROMPT };
        err = config_store_erase_keys(keys, 1);
    } else {
        err = config_store_set_str(CONFIG_KEY_FORM_PROMPT, buf);
    }
    free(buf);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

// DELETE /api/form-prompt — clears the override, reverting to the default.
static esp_err_t form_prompt_delete_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_CREATOR) != ESP_OK) return ESP_FAIL;
    const char *keys[] = { CONFIG_KEY_FORM_PROMPT };
    config_store_erase_keys(keys, 1);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

// Embedded static files
extern const uint8_t style_css_start[] asm("_binary_style_css_gz_start");
extern const uint8_t style_css_end[]   asm("_binary_style_css_gz_end");
extern const uint8_t shade_runtime_js_start[] asm("_binary_shade_runtime_js_gz_start");
extern const uint8_t shade_runtime_js_end[]   asm("_binary_shade_runtime_js_gz_end");
extern const uint8_t openapi_json_gz_start[]  asm("_binary_openapi_json_gz_start");
extern const uint8_t openapi_json_gz_end[]    asm("_binary_openapi_json_gz_end");

// GET /api/openapi.json — the machine-readable API contract (OpenAPI 3), so an
// AI agent or any tool-binding client can discover every operation from the
// lamp itself. Built from docs/openapi.json at compile time and embedded
// pre-gzipped (the C5 app slot is tight); every HTTP client and browser
// transparently decodes Content-Encoding: gzip. Deliberately unauthenticated,
// like GET /api/pair: it documents the API, it exposes no lamp state, and an
// agent needs it *before* it can pair.
static esp_err_t openapi_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");
    return httpd_resp_send(req, (const char *)openapi_json_gz_start,
                           openapi_json_gz_end - openapi_json_gz_start);
}
extern const uint8_t control_html_start[] asm("_binary_control_html_gz_start");
extern const uint8_t control_html_end[]   asm("_binary_control_html_gz_end");
extern const uint8_t test_html_start[] asm("_binary_test_html_gz_start");
extern const uint8_t test_html_end[]   asm("_binary_test_html_gz_end");
extern const uint8_t compose_html_start[] asm("_binary_compose_html_gz_start");
extern const uint8_t compose_html_end[]   asm("_binary_compose_html_gz_end");
extern const uint8_t draw_html_start[] asm("_binary_draw_html_gz_start");
extern const uint8_t draw_html_end[]   asm("_binary_draw_html_gz_end");
extern const uint8_t mqtt_html_start[] asm("_binary_mqtt_html_gz_start");
extern const uint8_t mqtt_html_end[]   asm("_binary_mqtt_html_gz_end");
extern const uint8_t ntp_html_start[] asm("_binary_ntp_html_gz_start");
extern const uint8_t ntp_html_end[]   asm("_binary_ntp_html_gz_end");
extern const uint8_t js_html_start[] asm("_binary_js_html_gz_start");
extern const uint8_t js_html_end[]   asm("_binary_js_html_gz_end");
// api_html_{start,end} forward-declared near the top of the file.

// A portal file as it is embedded: packed by scripts/gen-portal-gz.py, which
// describes the format. What the gzip trailer needs comes first, then the
// stream in two parts, cut at </head>, where a page gets its <meta> tags.
typedef struct {
    char     magic[4];
    uint32_t head_len, tail_len;       // bytes of the two compressed parts
    uint32_t head_plain, tail_plain;   // bytes they unpack to
    uint32_t crc_head, crc_tail;       // CRC-32 of each part's plain bytes
    uint32_t shift[32];                // a CRC carried over tail_plain bytes
} packed_file_t;

// Sends an embedded portal file, gzip-encoded as it is stored (every browser
// takes that, like /api/openapi.json). `extra` is NUL-terminated HTML that
// goes in right before </head>: the pairing token (when the request was
// authenticated), the AI key (compose.html only) and the auth script. It
// travels as one stored block between the two compressed parts, and the
// trailer's checksum is worked out from the parts' own. NULL/"" or a file
// without </head> (CSS, JS): the file as it is.
static void send_packed(httpd_req_t *req, const uint8_t *start, const uint8_t *end, const char *extra)
{
    packed_file_t f;
    size_t size = (size_t)(end - start);
    if (size < sizeof(f)) { httpd_resp_send_500(req); return; }
    memcpy(&f, start, sizeof(f));
    if (memcmp(f.magic, "PLGZ", 4) != 0 || (size_t)f.head_len + f.tail_len != size - sizeof(f)) {
        httpd_resp_send_500(req);
        return;
    }
    const uint8_t *head = start + sizeof(f), *tail = head + f.head_len;
    size_t n = (extra && f.tail_plain) ? strlen(extra) : 0;
    if (n > 0xFFFF) n = 0;   // more than a stored block holds: never, the callers' buffers are 2 KB

    uint32_t crc = n ? esp_rom_crc32_le(f.crc_head, (const uint8_t *)extra, n) : f.crc_head;
    uint32_t carried = 0;
    for (int i = 0; i < 32; i++)
        if (crc >> i & 1) carried ^= f.shift[i];
    const uint32_t trailer[2] = { carried ^ f.crc_tail, f.head_plain + (uint32_t)n + f.tail_plain };

    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_send_chunk(req, (const char *)head, f.head_len);
    if (n) {
        const uint8_t block[5] = { 0, n & 0xFF, n >> 8, ~n & 0xFF, (~n >> 8) & 0xFF };   // stored, not the last
        httpd_resp_send_chunk(req, (const char *)block, sizeof(block));
        httpd_resp_send_chunk(req, extra, n);
    }
    httpd_resp_send_chunk(req, (const char *)tail, f.tail_len);
    httpd_resp_send_chunk(req, (const char *)trailer, sizeof(trailer));
    httpd_resp_send_chunk(req, NULL, 0);   // terminate chunked response
}

static void send_html_with_meta(httpd_req_t *req, const uint8_t *start, const uint8_t *end,
                                const char *extra_meta)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    send_packed(req, start, end, extra_meta);
}

// Build the per-page <meta> block. Always includes plk-paired so the page
// JS knows whether to require Authorization on its fetches. Includes
// plk-token (the admin token) only when the request itself carried the
// admin token — a user/creator/ai share key must never be upgraded to it
// by loading a page (so an
// un-paired browser visiting a paired device can't just load /compose to
// scrape the token). compose.html (page_id="compose") additionally gets
// plk-aikey when present in NVS — replaces the network-exposed /api/ai/key.
static void build_meta_block(httpd_req_t *req, const char *page_id,
                             char *out, size_t out_len)
{
    bool paired = pairing_is_paired();
    bool authed = false;
    if (paired) {
        // pairing_http_check sends a 401 on failure; here we just want a
        // boolean. Recheck the header ourselves.
        char hdr[128] = {0};
        if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr) - 1) == ESP_OK
            && strncmp(hdr, "Bearer ", 7) == 0
            && pairing_role_for_token(hdr + 7) == PL_ROLE_ADMIN) {
            authed = true;
        }
    }
    int off = 0;
    off += snprintf(out + off, out_len - off,
                    "<meta name=\"plk-paired\" content=\"%s\">",
                    paired ? "true" : "false");
    if (paired && authed) {
        char tok[64] = {0};
        if (pairing_get_token(tok, sizeof(tok)) == ESP_OK && tok[0]) {
            off += snprintf(out + off, out_len - off,
                            "<meta name=\"plk-token\" content=\"%s\">", tok);
        }
    }
    // The AI provider key is a secret of the same weight as the admin token
    // (GET /api/ai/key is admin-only), so it rides along under the same rule.
    if (page_id && strcmp(page_id, "compose") == 0 && (!paired || authed)) {
        char key[256] = {0};
        if (config_store_get_str(CONFIG_KEY_AI_API_KEY, key, sizeof(key)) == ESP_OK && key[0]) {
            off += snprintf(out + off, out_len - off,
                            "<meta name=\"plk-aikey\" content=\"%s\">", key);
        }
    }
    // Shared inline bootstrapper. Reads ?t= or <meta plk-token>, persists in
    // localStorage, and wraps fetch() to add Authorization on /api/ calls.
    // ~700 bytes; small enough to inline on every page (and keeps everything
    // self-contained — no extra HTTP round-trip for an external auth.js).
    static const char auth_js[] =
        "<script>(function(){"
        "var m=function(n){var e=document.querySelector('meta[name=\"'+n+'\"]');return e?e.content:'';};"
        "var paired=m('plk-paired')==='true';"
        "var u=new URL(location.href);var qt=u.searchParams.get('t');"
        "if(qt){localStorage.setItem('plk_token',qt);u.searchParams.delete('t');history.replaceState({},'',u.toString());}"
        "var mt=m('plk-token');if(mt)localStorage.setItem('plk_token',mt);"
        "var of=window.fetch;window.fetch=function(i,it){it=it||{};"
        "var url=typeof i==='string'?i:(i&&i.url);"
        "var isApi=paired&&url&&url.indexOf('/api/')===0;"
        "if(isApi){"
        "var t=localStorage.getItem('plk_token');"
        "if(t){if(it.headers instanceof Headers){it.headers.set('Authorization','Bearer '+t);}"
        "else{it.headers=Object.assign({},it.headers||{},{'Authorization':'Bearer '+t});}}}"
        // 401 from a paired /api/* call → the stored token was stale (the
        // user re-paired in the macOS app, factory-reset the lamp, etc.).
        // Drop it from localStorage and re-render the banner so the user
        // gets the bootstrap CTA immediately rather than seeing buttons
        // silently do nothing.
        "var pr=of(i,it);"
        "if(isApi){pr.then(function(r){"
        "if(r&&r.status===401){localStorage.removeItem('plk_token');plkBanner();}"
        "return r;}).catch(function(){});}"
        "return pr;};"
        "window.plkWSPath=function(p){var t=localStorage.getItem('plk_token');"
        "return paired&&t?p+(p.indexOf('?')<0?'?':'&')+'token='+encodeURIComponent(t):p;};"
        "window.plkAIKey=function(){return m('plk-aikey');};"
        // Friendlier failure mode when the device is paired but this browser
        // has no token: prepend a banner with a one-liner explaining how to
        // bootstrap. Without it the user just sees on/off do nothing because
        // every /api/* call silently 401s.
        "function plkBanner(){"
        "if(!paired||localStorage.getItem('plk_token'))return;"
        "if(document.getElementById('plk-banner'))return;"
        "var b=document.createElement('div');b.id='plk-banner';"
        "b.style.cssText='position:sticky;top:0;z-index:9999;padding:10px 14px;background:#b85c00;color:#fff;font:14px/1.4 -apple-system,system-ui,sans-serif;text-align:center;box-shadow:0 1px 4px rgba(0,0,0,.3);';"
        "b.innerHTML='\\u26a0 This lamp is paired. Open <b>Show pair-browser QR</b> in the macOS app and scan, or paste the URL into this browser, to grant access.';"
        "document.body.insertBefore(b,document.body.firstChild);}"
        "if(document.readyState==='loading')document.addEventListener('DOMContentLoaded',plkBanner);else plkBanner();"
        "})();</script>";
    off += snprintf(out + off, out_len - off, "%s", auth_js);
}

static void send_html(httpd_req_t *req, const uint8_t *start, const uint8_t *end)
{
    // Inline auth.js shim alone is ~880 bytes; with plk-token + plk-aikey
    // metas we need real headroom or snprintf will silently truncate
    // mid-<script>, leaving the page with an unterminated tag that swallows
    // everything until the next </script> in the body. Pages that didn't
    // depend on inline body JS (e.g. /mqtt) still rendered; ones that did
    // (compose, control, stream, scripts) showed a "black page".
    char meta[2048] = {0};
    build_meta_block(req, NULL, meta, sizeof(meta));
    send_html_with_meta(req, start, end, meta);
}

static void send_html_for(httpd_req_t *req, const uint8_t *start, const uint8_t *end,
                          const char *page_id)
{
    // Inline auth.js shim alone is ~880 bytes; with plk-token + plk-aikey
    // metas we need real headroom or snprintf will silently truncate
    // mid-<script>, leaving the page with an unterminated tag that swallows
    // everything until the next </script> in the body. Pages that didn't
    // depend on inline body JS (e.g. /mqtt) still rendered; ones that did
    // (compose, control, stream, scripts) showed a "black page".
    char meta[2048] = {0};
    build_meta_block(req, page_id, meta, sizeof(meta));
    send_html_with_meta(req, start, end, meta);
}

// Public hook for page handlers in other compilation units (captive_portal,
// ota_update) — delegates to send_html_for so the meta + auth.js injection
// (Phase 9 banner + bearer-token plumbing) only lives in one place.
void portal_send_html(httpd_req_t *req, const uint8_t *start, const uint8_t *end,
                      const char *page_id)
{
    send_html_for(req, start, end, page_id);
}

static esp_err_t style_css_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/css");
    send_packed(req, style_css_start, style_css_end, NULL);
    return ESP_OK;
}

/* Shared shade() preview emulator — loaded by /compose and /js. */
static esp_err_t shade_runtime_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/javascript");
    send_packed(req, shade_runtime_js_start, shade_runtime_js_end, NULL);
    return ESP_OK;
}

static esp_err_t control_page_handler(httpd_req_t *req) { send_html(req, control_html_start, control_html_end); return ESP_OK; }
// Root: send a freshly-typed IP straight to the dashboard. In AP (onboarding)
// mode the device isn't on a network yet, so route to /network instead — same
// split the captive-portal probe handlers use.
static esp_err_t root_redirect_handler(httpd_req_t *req)
{
    const char *target = (wifi_get_mode() == PLAIIIN_WIFI_AP) ? CAPTIVE_PORTAL_URL : "/control";
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", target);
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}
static esp_err_t test_page_handler(httpd_req_t *req) { send_html(req, test_html_start, test_html_end); return ESP_OK; }
static esp_err_t compose_page_handler(httpd_req_t *req) { send_html_for(req, compose_html_start, compose_html_end, "compose"); return ESP_OK; }
// page_id "draw" gets plk-token (for authenticated POST /api/frame) but NOT the
// compose-only AI-key branch in build_meta_block.
static esp_err_t draw_page_handler(httpd_req_t *req) { send_html_for(req, draw_html_start, draw_html_end, "draw"); return ESP_OK; }
static esp_err_t mqtt_page_handler(httpd_req_t *req) { send_html(req, mqtt_html_start, mqtt_html_end); return ESP_OK; }
static esp_err_t ntp_page_handler(httpd_req_t *req) { send_html(req, ntp_html_start, ntp_html_end); return ESP_OK; }
static esp_err_t js_page_handler(httpd_req_t *req) { send_html(req, js_html_start, js_html_end); return ESP_OK; }

// GET /api/mqtt is owned by ai_key_api.c (mqtt_get_handler) — it returns a
// superset payload that serves both native clients ("enabled") and the
// captive-portal page ("active"/"nodeName"). A second handler here would be
// rejected as a duplicate URI and only risk shadowing that one, so it's gone.

// POST /mqtt - save MQTT config
static esp_err_t mqtt_save_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_ADMIN) != ESP_OK) return ESP_FAIL;
    int content_len = req->content_len;
    if (content_len <= 0 || content_len > 512) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");
        return ESP_FAIL;
    }

    char *buf = malloc(content_len + 1);
    if (!buf) return ESP_FAIL;
    int received = 0;
    while (received < content_len) {
        int ret = httpd_req_recv(req, buf + received, content_len - received);
        if (ret <= 0) { free(buf); return ESP_FAIL; }
        received += ret;
    }
    buf[content_len] = '\0';

    // Parse mqtt_active
    char *p = strstr(buf, "mqtt_active=");
    if (p) {
        p += 12;
        int32_t val = (*p == '1') ? 1 : 0;
        config_store_set_i32(CONFIG_KEY_MQTT_ACTIVE, val);
    }

    // Parse mqtt_host
    p = strstr(buf, "mqtt_host=");
    if (p) {
        p += 10;
        char host[128] = {0};
        char *end = strchr(p, '&');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > sizeof(host) - 1) len = sizeof(host) - 1;
        memcpy(host, p, len);
        if (strlen(host) > 0) config_store_set_str(CONFIG_KEY_MQTT_HOST, host);
    }

    // Parse mqtt_port
    p = strstr(buf, "mqtt_port=");
    if (p) {
        p += 10;
        int32_t port = (int32_t)atoi(p);
        if (port > 0) config_store_set_i32(CONFIG_KEY_MQTT_PORT, port);
    }

    free(buf);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_sendstr(req,
        "<html><body style='background:#131620;color:#c8ccd8;font-family:sans-serif;text-align:center;padding-top:60px'>"
        "<h2 style='color:#7c8cf5'>MQTT Settings Saved</h2>"
        "<p style='color:#6b7084'>Device will reboot in 2 seconds...</p></body></html>");

    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
    return ESP_OK;
}

httpd_handle_t http_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = CONFIG_PLAIIIN_HTTP_PORT;
    // Sized with headroom: every page + REST endpoint costs one slot, so this
    // grows whenever we add an /api/* route. Hitting the cap causes silent
    // failures in late registrations (e.g. /api/stop returning 404).
    // PlanV3 V2.5 Task 3 fix round 1: the swarm provisioning endpoints
    // pushed the real count past 80 (captive_portal_register(), js_api's
    // 12-route register_or_warn() loop, ai_key_api, reset_key_api, and
    // keys_api ALL register onto this same server — there is only one
    // httpd_start() call in this codebase, no separate AP-mode instance).
    // Bumped to 96 for headroom. http_timed_register() fails
    // *silently* (ESP_ERR_HTTPD_HANDLERS_FULL, unchecked at most call
    // sites) once this cap is hit, so any future module adding routes
    // must re-total the whole registration call graph, not just its own
    // new handlers.
    config.max_uri_handlers = 117;   // +2: GET/POST /api/ntp, +1: GET /ntp page, +1: GET /api/debug/writes, +4: /api/form (GET, PUT, DELETE, POST check), +1: DELETE /api/frame
    config.uri_match_fn = httpd_uri_match_wildcard;
    // JS validation runs mjs_exec on the request thread — needs more stack than default 4 KB.
    config.stack_size = 16 * 1024;
    // Evict the least-recently-used socket when all slots (max_open_sockets,
    // default 7) are taken. Without this, clients that churn keep-alive
    // connections (Node fetch closes idle sockets after ~4 s and reopens per
    // poll) strand server-side sockets in CLOSE_WAIT until every slot is dead
    // and the lamp refuses new connections entirely — recoverable only by
    // reboot. Observed wedging half the lab fleet under Homebridge + app polling.
    config.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(err));
        return NULL;
    }

    httpd_uri_t style = {
        .uri = "/style.css",
        .method = HTTP_GET,
        .handler = style_css_handler
    };
    http_timed_register(server, &style);

    httpd_uri_t shade_runtime = {
        .uri = "/shade-runtime.js",
        .method = HTTP_GET,
        .handler = shade_runtime_handler
    };
    http_timed_register(server, &shade_runtime);

    httpd_uri_t api_info = {
        .uri = "/api",
        .method = HTTP_GET,
        .handler = api_info_handler
    };
    http_timed_register(server, &api_info);

    httpd_uri_t storage_info = {
        .uri = "/api/storage",
        .method = HTTP_GET,
        .handler = storage_info_handler
    };
    http_timed_register(server, &storage_info);

    httpd_uri_t health_info = {
        .uri = "/api/health",
        .method = HTTP_GET,
        .handler = health_get_handler
    };
    http_timed_register(server, &health_info);

    httpd_uri_t openapi = {
        .uri = "/api/openapi.json", .method = HTTP_GET,
        .handler = openapi_get_handler, .user_ctx = NULL,
    };
    http_timed_register(server, &openapi);

    httpd_uri_t root_redirect = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_redirect_handler
    };
    http_timed_register(server, &root_redirect);

    httpd_uri_t control_page = {
        .uri = "/control",
        .method = HTTP_GET,
        .handler = control_page_handler
    };
    http_timed_register(server, &control_page);

    httpd_uri_t test_page = {
        .uri = "/stream",
        .method = HTTP_GET,
        .handler = test_page_handler
    };
    http_timed_register(server, &test_page);

    httpd_uri_t compose_page = {
        .uri = "/compose",
        .method = HTTP_GET,
        .handler = compose_page_handler
    };
    http_timed_register(server, &compose_page);

    httpd_uri_t draw_page = {
        .uri = "/draw",
        .method = HTTP_GET,
        .handler = draw_page_handler
    };
    http_timed_register(server, &draw_page);

    httpd_uri_t mqtt_page = { .uri = "/mqtt", .method = HTTP_GET, .handler = mqtt_page_handler };
    http_timed_register(server, &mqtt_page);
    httpd_uri_t ntp_page = { .uri = "/ntp", .method = HTTP_GET, .handler = ntp_page_handler };
    http_timed_register(server, &ntp_page);
    httpd_uri_t js_page = { .uri = "/js", .method = HTTP_GET, .handler = js_page_handler };
    http_timed_register(server, &js_page);
    // GET /api/mqtt is registered by ai_key_api_register() (single source of
    // truth, superset payload); only the captive-portal page + save POST here.
    httpd_uri_t mqtt_save = { .uri = "/mqtt", .method = HTTP_POST, .handler = mqtt_save_handler };
    http_timed_register(server, &mqtt_save);

    httpd_uri_t form_prompt_get = { .uri = "/api/form-prompt", .method = HTTP_GET, .handler = form_prompt_get_handler };
    http_timed_register(server, &form_prompt_get);
    httpd_uri_t form_prompt_put = { .uri = "/api/form-prompt", .method = HTTP_PUT, .handler = form_prompt_put_handler };
    http_timed_register(server, &form_prompt_put);
    httpd_uri_t form_prompt_del = { .uri = "/api/form-prompt", .method = HTTP_DELETE, .handler = form_prompt_delete_handler };
    http_timed_register(server, &form_prompt_del);

    captive_portal_register(server);
    // Err-handler registration, not a URI handler -> costs zero
    // max_uri_handlers slots regardless of ordering vs the calls above.
    captive_portal_register_err_handler(server);
    light_api_register(server);
    image_api_register(server);
    scene_api_register(server);
    buttons_api_register(server);
    time_sync_api_register(server);
    ws_server_register(server);
    ota_update_register(server);

    ESP_LOGI(TAG, "HTTP server started on port %d", CONFIG_PLAIIIN_HTTP_PORT);
    return server;
}

void http_server_stop(httpd_handle_t server)
{
    if (server) {
        httpd_stop(server);
    }
}
