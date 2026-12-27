#include "form_api.h"
#include "http_timed.h"
#include "lamp_form.h"
#include "form_text.h"
#include "js_player.h"
#include "js_storage.h"
#include "led_control.h"
#include "pairing.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <string.h>

#ifndef LAMPOS_FORM_STR
#define LAMPOS_FORM_STR ""   /* set by main/CMakeLists.txt via -DLAMPOS_FORM_STR=... */
#endif

static const char *TAG = "form_api";

/* Sends the object with the status line and frees it. */
static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *obj)
{
    char *s = obj ? cJSON_PrintUnformatted(obj) : NULL;
    cJSON_Delete(obj);
    if (!s) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, s);
    cJSON_free(s);
    return ESP_OK;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *msg, int line)
{
    cJSON *o = cJSON_CreateObject();
    if (o) {
        cJSON_AddStringToObject(o, "error", msg);
        cJSON_AddNumberToObject(o, "line", line);
    }
    return send_json(req, status, o);
}

static esp_err_t send_unsupported(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    if (o) {
        cJSON_AddStringToObject(o, "error", "forms need the strip firmware");
        cJSON_AddStringToObject(o, "build", LAMPOS_FORM_STR);
    }
    return send_json(req, "409 Conflict", o);
}

static void add_segment(cJSON *arr, const char *kind, int count, int w, int h, int first)
{
    cJSON *s = cJSON_CreateObject();
    if (!s) return;
    cJSON_AddStringToObject(s, "kind", kind);
    cJSON_AddNumberToObject(s, "count", count);
    cJSON_AddNumberToObject(s, "w", w);
    cJSON_AddNumberToObject(s, "h", h);
    cJSON_AddNumberToObject(s, "first", first);
    cJSON_AddItemToArray(arr, s);
}

static cJSON *segments_json(const lamp_form_t *f)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return NULL;
    for (int i = 0; i < f->n_segments; i++) {
        const form_segment_t *s = &f->segments[i];
#ifdef LAMPOS_FORM_STRIP
        add_segment(arr, form_kind_word(s->kind), s->w * s->h, s->w, s->h, s->first);
#else
        add_segment(arr, "strip", s->w * s->h, s->w, s->h, s->first);   /* never reached: no stored form */
#endif
    }
    return arr;
}

/* GET /api/form */
static esp_err_t form_get_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;

    const lamp_form_t *f = lamp_form_stored() ? lamp_form_get() : NULL;
    cJSON *o = cJSON_CreateObject();
    if (!o) return send_json(req, "500 Internal Server Error", NULL);
    cJSON_AddBoolToObject(o, "supported", lamp_form_supported());
    cJSON_AddBoolToObject(o, "custom", f != NULL);
    cJSON_AddBoolToObject(o, "applied", f != NULL && lamp_form_applied());
    if (f) {
        char *text = malloc(FORM_MAX_TEXT + 1);
        if (!text) { cJSON_Delete(o); return send_json(req, "500 Internal Server Error", NULL); }
        char *icon = malloc(FORM_MAX_ICON + 1);
        if (!icon) { free(text); cJSON_Delete(o); return send_json(req, "500 Internal Server Error", NULL); }
        size_t tlen = lamp_form_text(text, FORM_MAX_TEXT + 1);
        icon[0] = 0;
#ifdef LAMPOS_FORM_STRIP   /* the parser is linked in the strip build only; no stored form elsewhere */
        if (form_text_icon(text, tlen, icon, FORM_MAX_ICON + 1) == 0) icon[0] = 0;
#else
        (void)tlen;
#endif
        cJSON_AddStringToObject(o, "name", f->name);
        cJSON_AddNumberToObject(o, "count", f->count);
        cJSON_AddStringToObject(o, "text", text);
        cJSON_AddStringToObject(o, "note", f->note);
        cJSON_AddStringToObject(o, "icon", icon);
        free(icon);
        free(text);
        cJSON *segs = segments_json(f);
        if (segs) cJSON_AddItemToObject(o, "segments", segs);
    } else {
        int w = 0, h = 1;
        js_player_render_grid(&w, &h);
        cJSON_AddStringToObject(o, "name", "");
        cJSON_AddNumberToObject(o, "count", led_control_get_count());
        cJSON_AddStringToObject(o, "text", "");
        cJSON_AddStringToObject(o, "note", "");
        cJSON_AddStringToObject(o, "icon", "");
        cJSON *segs = cJSON_CreateArray();
        if (segs) {
            add_segment(segs, h > 1 ? "matrix" : "strip", w * h, w, h, 0);
            cJSON_AddItemToObject(o, "segments", segs);
        }
    }
    return send_json(req, "200 OK", o);
}

/* Reads the body (at most FORM_MAX_TEXT bytes) into a new NUL-terminated buffer.
 * On failure the answer is already sent. */
static char *read_body(httpd_req_t *req, size_t *len)
{
    if (req->content_len > FORM_MAX_TEXT) {
        send_error(req, "400 Bad Request", "text is longer than 2048 bytes", 0);
        return NULL;
    }
    size_t n = req->content_len;
    char *buf = malloc(n + 1);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return NULL;
    }
    size_t got = 0;
    while (got < n) {
        int r = httpd_req_recv(req, buf + got, n - got);
        if (r <= 0) {
            free(buf);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");
            return NULL;
        }
        got += (size_t)r;
    }
    buf[n] = '\0';
    *len = n;
    return buf;
}

/* ?setCount=<n>, or -1 when absent or not a number. */
static int query_set_count(httpd_req_t *req)
{
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0) return -1;
    char *q = malloc(qlen + 1);
    if (!q) return -1;
    int v = -1;
    char val[12];
    if (httpd_req_get_url_query_str(req, q, qlen + 1) == ESP_OK &&
        httpd_query_key_value(q, "setCount", val, sizeof(val)) == ESP_OK) {
        char *end = NULL;
        long l = strtol(val, &end, 10);
        if (end != val && *end == '\0' && l >= 0 && l <= 100000) v = (int)l;
    }
    free(q);
    return v;
}

static esp_err_t send_count_conflict(httpd_req_t *req, const char *text, size_t len)
{
    /* lamp_form_store does not return the form's total: parse the text again. */
    lamp_form_t *f = malloc(sizeof(*f));
    int total = 0, line = 0;
    char err[96];
#ifdef LAMPOS_FORM_STRIP
    if (f && form_text_parse(text, len, f, &line, err, sizeof(err))) total = f->count;
#else
    (void)text; (void)len; (void)line; (void)err;   /* never reached: forms need the strip build */
#endif
    free(f);
    cJSON *o = cJSON_CreateObject();
    if (o) {
        cJSON_AddStringToObject(o, "error", "count");
        cJSON_AddNumberToObject(o, "current", led_control_get_count());
        cJSON_AddNumberToObject(o, "new", total);
    }
    return send_json(req, "409 Conflict", o);
}

/* PUT /api/form */
static esp_err_t form_put_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_ADMIN) != ESP_OK) return ESP_FAIL;
    if (!lamp_form_supported()) return send_unsupported(req);
    size_t len = 0;
    char *text = read_body(req, &len);
    if (!text) return ESP_FAIL;
    int agreed = query_set_count(req);

    int err_line = 0;
    char err[96] = {0};
    lamp_form_result_t r = lamp_form_store(text, len, agreed, &err_line, err, sizeof(err));
    esp_err_t ret;
    switch (r) {
    case LAMP_FORM_UNSUPPORTED:
        ret = send_unsupported(req);
        break;
    case LAMP_FORM_BAD_TEXT:
        ret = send_error(req, "400 Bad Request", err, err_line);
        break;
    case LAMP_FORM_COUNT:
        ret = send_count_conflict(req, text, len);
        break;
    case LAMP_FORM_FULL: {
        cJSON *o = cJSON_CreateObject();
        if (o) {
            cJSON_AddStringToObject(o, "error", JS_STORAGE_FULL_MSG);
            cJSON_AddNumberToObject(o, "code", 507);
        }
        ret = send_json(req, "507 Insufficient Storage", o);
        break;
    }
    case LAMP_FORM_IO: {
        cJSON *o = cJSON_CreateObject();
        if (o) cJSON_AddStringToObject(o, "error", "save failed");
        ret = send_json(req, "500 Internal Server Error", o);
        break;
    }
    case LAMP_FORM_OK:
    case LAMP_FORM_OK_RESTART: {
        bool restart = (r == LAMP_FORM_OK_RESTART);
        cJSON *o = cJSON_CreateObject();
        if (o) {
            cJSON_AddStringToObject(o, "status", "ok");
            cJSON_AddBoolToObject(o, "restart", restart);
            cJSON_AddBoolToObject(o, "segmentsEffect", lamp_form_segments_effect_present());
        }
        ret = send_json(req, "200 OK", o);
        if (restart) {
            free(text);
            ESP_LOGI(TAG, "form stored with a new LED count: restarting");
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        }
        break;
    }
    default: {   /* a result this handler does not know: never report it as stored */
        ESP_LOGE(TAG, "form store: unexpected result %d", (int)r);
        cJSON *o = cJSON_CreateObject();
        if (o) cJSON_AddStringToObject(o, "error", "save failed");
        ret = send_json(req, "500 Internal Server Error", o);
        break;
    }
    }
    free(text);
    return ret;
}

/* DELETE /api/form */
static esp_err_t form_delete_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_ADMIN) != ESP_OK) return ESP_FAIL;
    if (!lamp_form_supported()) return send_unsupported(req);
    if (lamp_form_remove() != ESP_OK) {
        cJSON *o = cJSON_CreateObject();
        if (o) cJSON_AddStringToObject(o, "error", "save failed");
        return send_json(req, "500 Internal Server Error", o);
    }
    cJSON *o = cJSON_CreateObject();
    if (o) cJSON_AddStringToObject(o, "status", "ok");
    return send_json(req, "200 OK", o);
}

/* POST /api/form/check */
static esp_err_t form_check_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    if (!lamp_form_supported()) return send_unsupported(req);
    size_t len = 0;
    char *text = read_body(req, &len);
    if (!text) return ESP_FAIL;
    lamp_form_t *f = malloc(sizeof(*f));
    int line = 0;
    char err[96] = {0};
    esp_err_t ret;
    if (!f) {
        ret = send_json(req, "500 Internal Server Error", NULL);
#ifdef LAMPOS_FORM_STRIP
    } else if (!form_text_parse(text, len, f, &line, err, sizeof(err))) {
        ret = send_error(req, "400 Bad Request", err, line);
#else
    } else if (line < 0) {   /* never reached: forms need the strip build */
        ret = send_error(req, "400 Bad Request", err, line);
#endif
    } else {
        cJSON *o = cJSON_CreateObject();
        if (o) {
            cJSON_AddBoolToObject(o, "ok", true);
            cJSON_AddStringToObject(o, "name", f->name);
            cJSON_AddNumberToObject(o, "count", f->count);
            cJSON_AddStringToObject(o, "note", f->note);
            cJSON *segs = segments_json(f);
            if (segs) cJSON_AddItemToObject(o, "segments", segs);
        }
        ret = send_json(req, "200 OK", o);
    }
    free(f);
    free(text);
    return ret;
}

esp_err_t form_api_register(httpd_handle_t server)
{
    const httpd_uri_t routes[] = {
        { .uri = "/api/form",       .method = HTTP_GET,    .handler = form_get_handler },
        { .uri = "/api/form",       .method = HTTP_PUT,    .handler = form_put_handler },
        { .uri = "/api/form",       .method = HTTP_DELETE, .handler = form_delete_handler },
        { .uri = "/api/form/check", .method = HTTP_POST,   .handler = form_check_handler },
    };
    esp_err_t first_err = ESP_OK;
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        esp_err_t err = http_timed_register(server, &routes[i]);
        if (err != ESP_OK) {
            /* Almost always max_uri_handlers in http_server.c being too low. A missing
             * route answers 404, which every client reads as firmware without forms. */
            ESP_LOGE(TAG, "register %s (method %d) failed: %s", routes[i].uri, (int)routes[i].method,
                     esp_err_to_name(err));
            if (first_err == ESP_OK) first_err = err;
        }
    }
    return first_err;
}
