#include <string.h>
#include <strings.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "mdns.h"
#include "nvs.h"
#include "wifi_manager.h"

#define NVS_NAMESPACE       "oled_wifi"
#define NVS_KEY_STA_SSID    "sta_ssid"
#define NVS_KEY_STA_PASS    "sta_pass"
#define NVS_KEY_CONSOLE_PW  "console_pw"

#define AP_MAX_CONN         2
#define SCAN_MAX_AP         20
#define AUTH_FAIL_LIMIT     5
#define AUTH_LOCK_MS        30000

static const char *TAG = "WIFI_MGR";

static esp_netif_t *s_ap_netif = NULL;
static esp_netif_t *s_sta_netif = NULL;
static SemaphoreHandle_t s_retry_sem = NULL;
static esp_event_handler_instance_t s_wifi_evt = NULL;
static esp_event_handler_instance_t s_ip_evt = NULL;
static bool s_mdns_running = false;

static bool s_ap_mode = true;
static char s_sta_ssid[33] = {0};
static char s_console_pass[WIFI_PASS_MAX + 1] = {0};
static char s_current_ssid[33] = {0};

// 认证失败限速状态
static uint8_t s_auth_fails = 0;
static TickType_t s_auth_lock_until = 0;

// ---------------- NVS 凭据存取 ----------------

static esp_err_t nvs_read_str(const char *key, char *buf, size_t cap)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        buf[0] = '\0';
        return err;
    }
    size_t len = cap - 1;
    err = nvs_get_blob(handle, key, buf, &len);
    nvs_close(handle);
    if (err != ESP_OK) {
        buf[0] = '\0';
        return err;
    }
    if (len > cap - 1) {
        len = cap - 1;
    }
    buf[len] = '\0';
    return ESP_OK;
}

static esp_err_t nvs_write_blob(const char *key, const void *buf, size_t len)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, key, buf, len);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static esp_err_t nvs_erase_all_keys(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    nvs_erase_key(handle, NVS_KEY_STA_SSID);
    nvs_erase_key(handle, NVS_KEY_STA_PASS);
    err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

// 生成 10 位易读随机口令（排除 0/O/1/I/l 等易混淆字符），首次启动存入 NVS
static void ensure_console_password(void)
{
    static const char alphabet[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    esp_err_t err = nvs_read_str(NVS_KEY_CONSOLE_PW, s_console_pass, sizeof(s_console_pass));
    if (err == ESP_OK && strlen(s_console_pass) >= WIFI_PASS_MIN) {
        return;
    }

    for (int i = 0; i < 10; i++) {
        s_console_pass[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
    }
    s_console_pass[10] = '\0';

    err = nvs_write_blob(NVS_KEY_CONSOLE_PW, s_console_pass, strlen(s_console_pass) + 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "save console password failed: %s", esp_err_to_name(err));
    }
    ESP_LOGW(TAG, "==================================================");
    ESP_LOGW(TAG, "First boot: console / setup AP password = %s", s_console_pass);
    ESP_LOGW(TAG, "Please save it; it stays the same after reboot.");
    ESP_LOGW(TAG, "==================================================");
}

// ---------------- 常量时间比较与 Base64 ----------------

static bool ct_str_eq(const char *a, const char *b)
{
    char ba[WIFI_PASS_MAX + 1] = {0};
    char bb[WIFI_PASS_MAX + 1] = {0};
    strncpy(ba, a ? a : "", sizeof(ba) - 1);
    strncpy(bb, b ? b : "", sizeof(bb) - 1);
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < sizeof(ba); i++) {
        diff |= (uint8_t)ba[i] ^ (uint8_t)bb[i];
    }
    return diff == 0;
}

static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// 解码 Basic Auth 的 base64 串，返回写入字节数，-1 表示非法
static int b64_decode(const char *src, char *out, int out_max)
{
    int acc = 0, bits = 0, n = 0;
    while (*src) {
        if (*src == '=') break;
        int v = b64_val(*src++);
        if (v < 0) return -1;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= out_max - 1) return -1;
            out[n++] = (char)((acc >> bits) & 0xFF);
        }
    }
    out[n] = '\0';
    return n;
}

// ---------------- mDNS ----------------

// STA 拿到 IP 后广播 usb-mic-logo.local 与 _http._tcp 服务，便于在同一局域网免记 IP 访问
static void mdns_start(void)
{
    if (s_mdns_running) {
        return;
    }
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed: %s", esp_err_to_name(err));
        return;
    }
    s_mdns_running = true;

    err = mdns_hostname_set(WIFI_HOSTNAME);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS hostname set failed: %s", esp_err_to_name(err));
    }
    mdns_instance_name_set("USB MIC OLED");
    err = mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS service add failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "mDNS advertised: http://%s.local", WIFI_HOSTNAME);
}

static void mdns_stop(void)
{
    if (s_mdns_running) {
        mdns_free();
        s_mdns_running = false;
    }
}

// ---------------- 事件处理 ----------------

static void retry_task(void *arg)
{
    (void)arg;
    while (1) {
        xSemaphoreTake(s_retry_sem, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(5000));
        if (!s_ap_mode) {
            ESP_LOGI(TAG, "Retrying STA connection to %s", s_sta_ssid);
            esp_wifi_connect();
        }
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!s_ap_mode) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "STA disconnected (reason=%d)", ev ? ev->reason : -1);
        if (!s_ap_mode && s_retry_sem) {
            xSemaphoreGive(s_retry_sem);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *ev = (wifi_event_ap_staconnected_t *)data;
        if (ev) {
            ESP_LOGI(TAG, "Setup AP client connected: " MACSTR, MAC2STR(ev->mac));
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "STA connected. Web console: http://" IPSTR " or http://%s.local",
                 IP2STR(&ev->ip_info.ip), WIFI_HOSTNAME);
        snprintf(s_current_ssid, sizeof(s_current_ssid), "%s", s_sta_ssid);
        mdns_start();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        mdns_stop();
    }
}

static void configure_ap(wifi_config_t *ap_cfg)
{
    memset(ap_cfg, 0, sizeof(*ap_cfg));
    strncpy((char *)ap_cfg->ap.ssid, WIFI_AP_SSID, sizeof(ap_cfg->ap.ssid) - 1);
    ap_cfg->ap.ssid_len = strlen(WIFI_AP_SSID);
    strncpy((char *)ap_cfg->ap.password, s_console_pass, sizeof(ap_cfg->ap.password) - 1);
    ap_cfg->ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_cfg->ap.max_connection = AP_MAX_CONN;
    ap_cfg->ap.channel = 1;
    ap_cfg->ap.beacon_interval = 100;
}

static void configure_sta(wifi_config_t *sta_cfg, const char *ssid, const char *pass)
{
    memset(sta_cfg, 0, sizeof(*sta_cfg));
    strncpy((char *)sta_cfg->sta.ssid, ssid, sizeof(sta_cfg->sta.ssid) - 1);
    strncpy((char *)sta_cfg->sta.password, pass, sizeof(sta_cfg->sta.password) - 1);
    sta_cfg->sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    sta_cfg->sta.pmf_cfg.capable = true;
    sta_cfg->sta.pmf_cfg.required = false;
}

static void delayed_restart_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
}

static void schedule_restart(void)
{
    if (xTaskCreate(delayed_restart_task, "restart", 2048, NULL, 5, NULL) != pdPASS) {
        esp_restart();
    }
}

// ---------------- 对外接口 ----------------

void wifi_manager_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t evt_err = esp_event_loop_create_default();
    if (evt_err != ESP_OK && evt_err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(evt_err);
    }

    s_ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(s_sta_netif, WIFI_HOSTNAME);

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                         &wifi_event_handler, NULL, &s_wifi_evt));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                                         &wifi_event_handler, NULL, &s_ip_evt));

    s_retry_sem = xSemaphoreCreateBinary();
    xTaskCreate(retry_task, "wifi_retry", 2048, NULL, 4, NULL);

    ensure_console_password();

    char sta_pass[65] = {0};
    esp_err_t ssid_err = nvs_read_str(NVS_KEY_STA_SSID, s_sta_ssid, sizeof(s_sta_ssid));
    esp_err_t pass_err = nvs_read_str(NVS_KEY_STA_PASS, sta_pass, sizeof(sta_pass));

    wifi_config_t cfg;
    if (ssid_err == ESP_OK && pass_err == ESP_OK && s_sta_ssid[0] != '\0') {
        s_ap_mode = false;
        configure_sta(&cfg, s_sta_ssid, sta_pass);
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
        ESP_ERROR_CHECK(esp_netif_set_default_netif(s_sta_netif));
        ESP_ERROR_CHECK(esp_wifi_start());
        snprintf(s_current_ssid, sizeof(s_current_ssid), "%s", s_sta_ssid);
        ESP_LOGI(TAG, "STA mode: connecting to router '%s' (console http://%s.local)",
                 s_sta_ssid, WIFI_HOSTNAME);
    } else {
        s_ap_mode = true;
        configure_ap(&cfg);
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
        ESP_ERROR_CHECK(esp_wifi_start());
        snprintf(s_current_ssid, sizeof(s_current_ssid), "%s", WIFI_AP_SSID);
        ESP_LOGW(TAG, "Provisioning AP: %s / password: %s (http://192.168.4.1)",
                 WIFI_AP_SSID, s_console_pass);
    }
}

bool wifi_manager_is_ap_mode(void)
{
    return s_ap_mode;
}

void wifi_manager_get_ip(char *buf, size_t len)
{
    if (!buf || len == 0) {
        return;
    }
    esp_netif_ip_info_t info;
    esp_netif_t *netif = s_ap_mode ? s_ap_netif : s_sta_netif;
    if (netif && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0) {
        snprintf(buf, len, IPSTR, IP2STR(&info.ip));
    } else {
        snprintf(buf, len, "%s", s_ap_mode ? "192.168.4.1" : "connecting...");
    }
}

const char *wifi_manager_get_ssid(void)
{
    return s_current_ssid;
}

const char *wifi_manager_get_console_password(void)
{
    return s_console_pass;
}

bool wifi_manager_auth_ok(const char *auth_header)
{
    TickType_t now = xTaskGetTickCount();
    if (s_auth_lock_until && now < s_auth_lock_until) {
        return false;
    }
    if (s_auth_lock_until && now >= s_auth_lock_until) {
        s_auth_lock_until = 0;
        s_auth_fails = 0;
    }

    bool ok = false;
    if (auth_header && strncasecmp(auth_header, "Basic ", 6) == 0) {
        char decoded[WIFI_PASS_MAX + 32];
        int n = b64_decode(auth_header + 6, decoded, sizeof(decoded) - 1);
        if (n > 0) {
            char *colon = strchr(decoded, ':');
            if (colon) {
                *colon = '\0';
                ok = ct_str_eq(decoded, WIFI_CONSOLE_USER) &&
                     ct_str_eq(colon + 1, s_console_pass);
            }
        }
    }

    if (!ok) {
        s_auth_fails++;
        if (s_auth_fails >= AUTH_FAIL_LIMIT) {
            s_auth_lock_until = now + pdMS_TO_TICKS(AUTH_LOCK_MS);
            s_auth_fails = 0;
            ESP_LOGW(TAG, "Too many auth failures, locked for %d s", AUTH_LOCK_MS / 1000);
        }
    } else {
        s_auth_fails = 0;
    }
    return ok;
}

esp_err_t wifi_manager_scan(wifi_ap_record_t *out, uint16_t *count)
{
    if (!s_ap_mode || !out || !count) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_wifi_scan_start(NULL, true);
    if (err != ESP_OK) {
        return err;
    }
    uint16_t found = 0;
    err = esp_wifi_scan_get_ap_num(&found);
    if (err != ESP_OK) {
        return err;
    }
    if (found > SCAN_MAX_AP) {
        found = SCAN_MAX_AP;
    }
    err = esp_wifi_scan_get_ap_records(&found, out);
    if (err == ESP_OK) {
        *count = found;
    }
    return err;
}

esp_err_t wifi_manager_connect(const char *ssid, const char *pass)
{
    if (!ssid || !*ssid || strlen(ssid) > 32 || !pass || strlen(pass) > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(pass) > 0 && strlen(pass) < 8) {
        return ESP_ERR_INVALID_ARG;  // WPA2 口令至少 8 位
    }

    esp_err_t err = nvs_write_blob(NVS_KEY_STA_SSID, ssid, strlen(ssid) + 1);
    if (err == ESP_OK) {
        err = nvs_write_blob(NVS_KEY_STA_PASS, pass, strlen(pass) + 1);
    }
    if (err == ESP_OK) {
        schedule_restart();
    }
    return err;
}

esp_err_t wifi_manager_forget(void)
{
    esp_err_t err = nvs_erase_all_keys();
    if (err == ESP_OK) {
        schedule_restart();
    }
    return err;
}

esp_err_t wifi_manager_set_password(const char *current, const char *new_pass)
{
    size_t n = new_pass ? strlen(new_pass) : 0;
    if (!ct_str_eq(current, s_console_pass) || n < WIFI_PASS_MIN || n > WIFI_PASS_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < n; i++) {
        if ((uint8_t)new_pass[i] < 33 || (uint8_t)new_pass[i] > 126) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    esp_err_t err = nvs_write_blob(NVS_KEY_CONSOLE_PW, new_pass, n + 1);
    if (err == ESP_OK) {
        ESP_LOGW(TAG, "Console password updated; device restarting");
        schedule_restart();
    }
    return err;
}
