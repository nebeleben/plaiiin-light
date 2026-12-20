#include "wifi.h"
#include "config_store.h"
#include "pairing.h"
#include "captive_dns.h"
#include "device_id.h"
#include "net_name.h"
#include "esp_wifi.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "soc/soc_caps.h"
#include <string.h>

static const char *TAG = "wifi";
static plaiiin_wifi_mode_t s_mode = PLAIIIN_WIFI_NONE;
static bool s_connected = false;
static esp_netif_t *s_sta_netif = NULL;

// The STA netif may be needed outside STA mode: wifi_scan_aps() borrows a
// station interface while onboarding (AP or WiFi-off states). Create once —
// esp_netif_create_default_wifi_sta aborts on a duplicate.
static esp_netif_t *ensure_sta_netif(void)
{
    if (!s_sta_netif) s_sta_netif = esp_netif_create_default_wifi_sta();
    return s_sta_netif;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    // Auto-(re)connect only applies to real STA mode. During an onboarding
    // scan the STA interface comes up with no target configured — connecting
    // would fail and the retry loop would fight the scan.
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (s_mode == PLAIIIN_WIFI_STA) {
#if SOC_WIFI_SUPPORT_5G
            // A dual-band chip (ESP32-C5) stays on 2.4 GHz. Swarm packets go
            // out on the channel the lamp shares with its access point, and
            // every other lamp is 2.4 GHz only: on a 5 GHz channel this lamp
            // would hear none of them and none would hear it. Wi-Fi must be
            // started for this call, so it sits here, before the connect.
            esp_err_t berr = esp_wifi_set_band_mode(WIFI_BAND_MODE_2G_ONLY);
            if (berr != ESP_OK) ESP_LOGW(TAG, "2.4 GHz only not set: %s", esp_err_to_name(berr));
#endif
            esp_wifi_connect();
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        if (s_mode == PLAIIIN_WIFI_STA) {
            ESP_LOGW(TAG, "Disconnected, retrying...");
            esp_wifi_connect();
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Connected, IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_connected = true;
    }
}

static esp_err_t start_sta(void)
{
    char ssid[64] = {0};
    char pass[64] = {0};
    config_store_get_str(CONFIG_KEY_WIFI_SSID, ssid, sizeof(ssid));
    config_store_get_str(CONFIG_KEY_WIFI_PASS, pass, sizeof(pass));

    esp_netif_t *sta_netif = ensure_sta_netif();

    // The name the router lists the lamp under. It goes out with the address
    // request, so it has to be set before the connect; a rename reboots the
    // lamp, which brings the new name here.
    char node[64];
    char net_name[NET_NAME_SIZE];
    config_get_str_or(CONFIG_KEY_NODE_NAME, node, sizeof(node), CONFIG_PLAIIIN_NODE_NAME);
    net_name_from_lamp(node, net_name);
    esp_err_t herr = esp_netif_set_hostname(sta_netif, net_name);
    if (herr != ESP_OK) ESP_LOGW(TAG, "network name not set: %s", esp_err_to_name(herr));
    else ESP_LOGI(TAG, "network name: %s", net_name);

    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, pass, sizeof(wifi_config.sta.password) - 1);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    // Mode must be visible BEFORE esp_wifi_start(): the STA_START handler
    // (event task) gates its esp_wifi_connect() on s_mode, and the event can
    // fire before esp_wifi_start() returns.
    s_mode = PLAIIIN_WIFI_STA;
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_LOGI(TAG, "STA mode, connecting to '%s' (power save off)", ssid);
    return ESP_OK;
}

static esp_err_t start_ap(void)
{
    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();

    // Build SSID = <node_name>-<MAC suffix>. node_name comes from NVS so a
    // profile-burned lamp ("tower8v2") shows up as "tower8v2-3FA8" instead of
    // a generic "PlaiiinLight-3FA8". Falls back to the Kconfig prefix on a
    // brand-new chip with no profile yet.
    // A profile-burned lamp already carries that suffix in its node name
    // ("tower8v2-3FA8", see CONFIG_KEY_NAME_PENDING) — then the SSID is the
    // node name as-is, so lamp name and AP name are identical.
    char suffix[DEVICE_SUFFIX_LEN + 1];
    device_id_suffix(suffix, sizeof(suffix));
    char node[27];  // 26 + "-" + 4-char suffix + NUL = 32 = max SSID
    config_get_str_or(CONFIG_KEY_NODE_NAME, node, sizeof(node),
                      CONFIG_PLAIIIN_WIFI_AP_SSID_PREFIX);
    char ssid[32];
    size_t nlen = strlen(node);
    if (nlen > DEVICE_SUFFIX_LEN + 1 &&
        node[nlen - DEVICE_SUFFIX_LEN - 1] == '-' &&
        strcmp(node + nlen - DEVICE_SUFFIX_LEN, suffix) == 0) {
        snprintf(ssid, sizeof(ssid), "%s", node);
    } else {
        snprintf(ssid, sizeof(ssid), "%s-%s", node, suffix);
    }

    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.ap.ssid, ssid, sizeof(wifi_config.ap.ssid) - 1);
    wifi_config.ap.ssid_len = strlen(ssid);
    wifi_config.ap.max_connection = 4;
    wifi_config.ap.channel = 1;

    const char *ap_pass = CONFIG_PLAIIIN_WIFI_AP_PASSWORD;
    if (strlen(ap_pass) >= 8) {
        strncpy((char *)wifi_config.ap.password, ap_pass, sizeof(wifi_config.ap.password) - 1);
        wifi_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        wifi_config.ap.authmode = WIFI_AUTH_OPEN;
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));

    // Offer the AP's own IP as the DHCP DNS server (option 6) so clients that
    // honor it resolve captive-probe hostnames straight to us, no wildcard
    // DNS responder needed for those. ap_netif is freshly created here, so
    // DHCPS is still ESP_NETIF_DHCP_INIT — it isn't running yet (per IDF
    // v5.3.2, that only happens when esp_wifi_start() fires
    // WIFI_EVENT_AP_START). This stop/set/option/start sequence primes the
    // OFFER_DNS option into the not-yet-running server's state (tolerated
    // from INIT) so it's already in place once esp_wifi_start() actually
    // starts the DHCP server and clients can begin requesting leases.
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = ESP_IP4TOADDR(192, 168, 4, 1);
    uint8_t offer_dns = 1;  /* enable DHCP option 6 (DNS server) */
    ESP_ERROR_CHECK(esp_netif_dhcps_stop(ap_netif));
    ESP_ERROR_CHECK(esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns));
    ESP_ERROR_CHECK(esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET,
                      ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns, sizeof(offer_dns)));
    ESP_ERROR_CHECK(esp_netif_dhcps_start(ap_netif));

    ESP_ERROR_CHECK(esp_wifi_start());

    s_mode = PLAIIIN_WIFI_AP;
    captive_dns_start();
    ESP_LOGI(TAG, "AP mode started: '%s'", ssid);
    return ESP_OK;
}

// Tear down the provisioning SoftAP at runtime. Called when a lamp is claimed
// over BLE (it no longer needs an open captive portal anyone in range could
// reach). No-op unless we're actually in AP mode. Soft-fails rather than
// ESP_ERROR_CHECK so a hiccup here never crashes a freshly-claimed lamp.
esp_err_t wifi_provisioning_ap_stop(void)
{
    if (s_mode != PLAIIIN_WIFI_AP) return ESP_OK;
    ESP_LOGI(TAG, "stopping provisioning AP (lamp claimed over BLE)");
    captive_dns_stop();
    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_stop err=%s", esp_err_to_name(err));
        return err;
    }
    esp_wifi_set_mode(WIFI_MODE_NULL);
    s_mode = PLAIIIN_WIFI_NONE;
    return ESP_OK;
}

// Scan for nearby APs regardless of the current WiFi state. esp_wifi_scan
// only runs on an active STA interface, but the BLE onboarding sheet needs
// the list precisely when there is none: a fresh lamp runs the provisioning
// SoftAP (AP-only), and a claimed-but-unconfigured lamp has WiFi off
// entirely. Borrow a STA interface for the duration of the scan and restore
// the previous state afterwards. `count` is capacity in / results out.
esp_err_t wifi_scan_aps(wifi_ap_record_t *records, uint16_t *count)
{
    uint16_t capacity = *count;
    *count = 0;
    bool restore_ap = false, stop_after = false;

    switch (s_mode) {
    case PLAIIIN_WIFI_STA:
        break;                          // STA is up — scan works directly
    case PLAIIIN_WIFI_AP:
        ensure_sta_netif();
        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG,
                            "scan: APSTA switch failed");
        restore_ap = true;
        break;
    case PLAIIIN_WIFI_NONE:
        ensure_sta_netif();
        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG,
                            "scan: STA switch failed");
        if (esp_wifi_start() != ESP_OK) {
            esp_wifi_set_mode(WIFI_MODE_NULL);
            return ESP_FAIL;
        }
        stop_after = true;
        break;
    }

    wifi_scan_config_t cfg = {0};
    esp_err_t err = esp_wifi_scan_start(&cfg, true);   // blocking
    if (err == ESP_OK) {
        uint16_t found = 0;
        esp_wifi_scan_get_ap_num(&found);
        if (found > capacity) found = capacity;
        err = esp_wifi_scan_get_ap_records(&found, records);
        if (err == ESP_OK) *count = found;
    } else {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
    }

    if (restore_ap) esp_wifi_set_mode(WIFI_MODE_AP);
    if (stop_after) {
        esp_wifi_stop();
        esp_wifi_set_mode(WIFI_MODE_NULL);
    }
    return err;
}

esp_err_t wifi_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    if (config_store_has_wifi()) {
        return start_sta();
    } else if (pairing_is_paired() || pairing_is_provisioned()) {
        // No WiFi creds, but the lamp is either currently claimed OR was claimed
        // before and then released from the owner's app. Either way it must NOT
        // bring up the open provisioning AP: that AP is unauthenticated (the
        // captive portal grants admin to anyone in radio range), so reopening it
        // on unpair would silently expose full control to a passer-by. The lamp
        // keeps advertising over BLE so the owner can drive / re-claim it; only a
        // factory reset (which clears CONFIG_KEY_PROVISIONED) returns it to AP
        // onboarding. See SECURITY.md.
        ESP_LOGI(TAG, "no WiFi creds but provisioned/paired — skipping AP (BLE-only)");
        s_mode = PLAIIIN_WIFI_NONE;
        return ESP_OK;
    } else {
        return start_ap();
    }
}

plaiiin_wifi_mode_t wifi_get_mode(void)
{
    return s_mode;
}

bool wifi_is_connected(void)
{
    return s_connected;
}
