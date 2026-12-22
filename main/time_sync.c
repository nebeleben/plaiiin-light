#include "time_sync.h"
#include "http_timed.h"
#include "config_store.h"
#include "pairing.h"
#include "wifi.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "time_sync";

/* The SNTP client keeps a pointer to its server name, not a copy: the string
 * must outlive the client. Only written while the client is stopped. */
static char s_host[TIME_HOST_CAP];
/* Client running? Guarded by s_lock. */
static bool s_running;
/* esp_timer time (µs since boot) of the last sync since the last start; 0 =
 * none. Monotonic, so a clock step on sync cannot distort the age. Written by
 * the sync callback on the lwIP thread, hence the spinlock. */
static int64_t s_last_sync_us;
static portMUX_TYPE s_sync_mux = portMUX_INITIALIZER_UNLOCKED;

/* start/restart run from the connect watcher and from the HTTP server task.
 * Created on first use; a losing racer deletes its own copy. */
static _Atomic(SemaphoreHandle_t) s_lock;

static SemaphoreHandle_t lock_handle(void)
{
    SemaphoreHandle_t h = atomic_load(&s_lock);
    if (h) return h;
    SemaphoreHandle_t fresh = xSemaphoreCreateMutex();
    if (!fresh) return NULL;
    SemaphoreHandle_t expected = NULL;
    if (atomic_compare_exchange_strong(&s_lock, &expected, fresh)) return fresh;
    vSemaphoreDelete(fresh);
    return expected;
}

static void set_last_sync(int64_t us)
{
    portENTER_CRITICAL(&s_sync_mux);
    s_last_sync_us = us;
    portEXIT_CRITICAL(&s_sync_mux);
}

static int64_t get_last_sync(void)
{
    portENTER_CRITICAL(&s_sync_mux);
    int64_t us = s_last_sync_us;
    portEXIT_CRITICAL(&s_sync_mux);
    return us;
}

/* Burst state. Only touched on the lwIP thread inside sntp_sync_time, and in
 * start_locked() while the client is stopped, so it needs no lock. */
static time_burst_t s_burst;

/* Replaces ESP-IDF's weak sntp_sync_time. lwIP calls it on its own thread for
 * every accepted reply, with the server's transmit time. Must not block and
 * must not take s_lock (stop_locked() waits for the lwIP thread under it). */
void sntp_sync_time(struct timeval *tv)
{
    int64_t mono = esp_timer_get_time();
    int64_t server_us = (int64_t)tv->tv_sec * 1000000LL + tv->tv_usec;
    time_burst_step_t st = time_burst_sample(&s_burst, server_us, mono);

    if (st.set_clock) {
        struct timeval before;
        gettimeofday(&before, NULL);
        int64_t now_us = st.off_us + esp_timer_get_time();
        struct timeval now = { .tv_sec = (time_t)(now_us / 1000000LL),
                               .tv_usec = (suseconds_t)(now_us % 1000000LL) };
        int64_t step_us = now_us - ((int64_t)before.tv_sec * 1000000LL + before.tv_usec);
        settimeofday(&now, NULL);
        sntp_set_sync_status(SNTP_SYNC_STATUS_COMPLETED);
        set_last_sync(esp_timer_get_time());
        ESP_LOGI(TAG, "time set from %s, step %lld ms", s_host, (long long)(step_us / 1000));
    } else {
        ESP_LOGD(TAG, "reply from %s, clock left as is", s_host);
    }
    sntp_set_sync_interval(st.burst_done ? TIME_SYNC_INTERVAL_MS : TIME_BURST_GAP_MS);
}

static void read_settings(bool *on, char host[TIME_HOST_CAP])
{
    *on = config_get_i32_or(CONFIG_KEY_NTP_ON, 0) != 0;
    config_get_str_or(CONFIG_KEY_NTP_HOST, host, TIME_HOST_CAP, "");
}

static esp_err_t start_locked(void)
{
    if (s_running) return ESP_OK;
    bool on;
    char host[TIME_HOST_CAP];
    read_settings(&on, host);
    if (!time_sync_should_run(on, host, wifi_is_connected())) return ESP_OK;

    memcpy(s_host, host, sizeof(s_host));
    set_last_sync(0);
    time_burst_reset(&s_burst);   // the client is stopped: no lwIP thread touches it
    sntp_set_sync_interval(TIME_SYNC_INTERVAL_MS);   // before the client starts
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(s_host);
    cfg.wait_for_sync = false;   // nobody blocks on a sync; skip the semaphore
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "time sync could not start: %s", esp_err_to_name(err));
        return err;
    }
    s_running = true;
    ESP_LOGI(TAG, "time sync on: %s, %d replies every %u min", s_host,
             TIME_BURST_SAMPLES, (unsigned)(TIME_SYNC_INTERVAL_MS / 60000u));
    return ESP_OK;
}

static void stop_locked(void)
{
    if (!s_running) return;
    // Synchronous through the lwIP thread: no sync callback runs after this.
    esp_netif_sntp_deinit();
    s_running = false;
    set_last_sync(0);
    ESP_LOGI(TAG, "time sync off");
}

esp_err_t time_sync_start(void)
{
    SemaphoreHandle_t lock = lock_handle();
    if (!lock) return ESP_ERR_NO_MEM;
    xSemaphoreTake(lock, portMAX_DELAY);
    esp_err_t err = start_locked();
    xSemaphoreGive(lock);
    return err;
}

esp_err_t time_sync_restart(void)
{
    SemaphoreHandle_t lock = lock_handle();
    if (!lock) return ESP_ERR_NO_MEM;
    xSemaphoreTake(lock, portMAX_DELAY);
    stop_locked();
    esp_err_t err = start_locked();
    xSemaphoreGive(lock);
    return err;
}

void time_sync_get_status(time_sync_status_t *out)
{
    memset(out, 0, sizeof(*out));
    read_settings(&out->enabled, out->server);

    bool running = false;
    SemaphoreHandle_t lock = lock_handle();
    if (lock) {
        xSemaphoreTake(lock, portMAX_DELAY);
        running = s_running;
        xSemaphoreGive(lock);
    }
    int64_t last = get_last_sync();

    out->synced = running && last > 0;
    out->last_sync_age_s = -1;
    out->now_ms = -1;
    if (out->synced) {
        out->last_sync_age_s = (esp_timer_get_time() - last) / 1000000;
        struct timeval tv;
        gettimeofday(&tv, NULL);
        out->now_ms = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    }
}

// ---------- GET/POST /api/ntp ------------------------------------------------

#define NTP_BODY_MAX 255

static esp_err_t ntp_bad_request(httpd_req_t *req, const char *msg)
{
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"status\":\"error\",\"message\":\"%s\"}", msg);
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    return ESP_FAIL;
}

static esp_err_t ntp_send_status(httpd_req_t *req)
{
    time_sync_status_t st;
    time_sync_get_status(&st);

    cJSON *o = cJSON_CreateObject();
    if (o) {
        cJSON_AddBoolToObject(o, "enabled", st.enabled);
        cJSON_AddStringToObject(o, "server", st.server);
        cJSON_AddBoolToObject(o, "synced", st.synced);
        if (st.last_sync_age_s >= 0) cJSON_AddNumberToObject(o, "lastSyncAgeS", (double)st.last_sync_age_s);
        else                         cJSON_AddNullToObject(o, "lastSyncAgeS");
        if (st.now_ms >= 0) cJSON_AddNumberToObject(o, "now", (double)st.now_ms);
        else                cJSON_AddNullToObject(o, "now");
    }
    char *body = o ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return ESP_OK;
}

static esp_err_t ntp_get_handler(httpd_req_t *req)
{
    if (pairing_http_check(req, PL_ROLE_USER) != ESP_OK) return ESP_FAIL;
    return ntp_send_status(req);
}

// POST /api/ntp {"enabled":bool,"server":"..."} — both optional; only sent
// fields change, "server":"" clears. Admin: it changes what the lamp talks to.
static esp_err_t ntp_post_handler(httpd_req_t *req)
{
    static const char *const NOT_OBJECT = "body must be a JSON object";
    if (pairing_http_check(req, PL_ROLE_ADMIN) != ESP_OK) return ESP_FAIL;

    char buf[NTP_BODY_MAX + 1] = {0};
    int len = req->content_len;
    if (len <= 0 || len > NTP_BODY_MAX) return ntp_bad_request(req, NOT_OBJECT);
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) return ntp_bad_request(req, NOT_OBJECT);
        got += r;
    }

    cJSON *doc = cJSON_ParseWithOpts(buf, NULL, true);
    if (!cJSON_IsObject(doc)) {
        cJSON_Delete(doc);
        return ntp_bad_request(req, NOT_OBJECT);
    }
    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(doc, "enabled");
    const cJSON *server = cJSON_GetObjectItemCaseSensitive(doc, "server");
    if (enabled && !cJSON_IsBool(enabled)) {
        cJSON_Delete(doc);
        return ntp_bad_request(req, "enabled must be true or false");
    }
    if (server && !cJSON_IsString(server)) {
        cJSON_Delete(doc);
        return ntp_bad_request(req, time_set_message(TIME_SET_BAD_HOST));
    }

    bool on;
    char host[TIME_HOST_CAP];
    read_settings(&on, host);
    const bool was_on = on;
    char was_host[TIME_HOST_CAP];
    memcpy(was_host, host, sizeof(was_host));
    bool want_on = cJSON_IsTrue(enabled);
    time_set_result_t res = time_settings_apply(&on, host,
                                                enabled ? &want_on : NULL,
                                                server ? server->valuestring : NULL);
    cJSON_Delete(doc);   // after apply: it copied the server string into host
    if (res != TIME_SET_OK) return ntp_bad_request(req, time_set_message(res));

    if ((server && config_store_set_str(CONFIG_KEY_NTP_HOST, host) != ESP_OK) ||
        (enabled && config_store_set_i32(CONFIG_KEY_NTP_ON, on ? 1 : 0) != ESP_OK)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not store setting");
        return ESP_FAIL;
    }
    // Restart when something changed. An identical POST keeps a client that
    // has a sync, but still restarts one that has none (it may sit in lwIP's
    // retry backoff after an unreachable server); start() is a no-op while
    // it runs. Both log their own failures; the stored settings stand.
    if (on != was_on || strcmp(host, was_host) != 0) time_sync_restart();
    else if (get_last_sync() == 0) time_sync_restart();
    else time_sync_start();
    return ntp_send_status(req);
}

esp_err_t time_sync_api_register(httpd_handle_t server)
{
    const httpd_uri_t routes[] = {
        { .uri = "/api/ntp", .method = HTTP_GET,  .handler = ntp_get_handler },
        { .uri = "/api/ntp", .method = HTTP_POST, .handler = ntp_post_handler },
    };
    esp_err_t first_err = ESP_OK;
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        esp_err_t err = http_timed_register(server, &routes[i]);
        if (err != ESP_OK) {
            // Almost always max_uri_handlers in http_server.c being too low.
            ESP_LOGE(TAG, "register %s failed: %s", routes[i].uri, esp_err_to_name(err));
            if (first_err == ESP_OK) first_err = err;
        }
    }
    return first_err;
}
