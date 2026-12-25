#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "esp_http_server.h"
#include "esp_log.h"
#include "cJSON.h"
#include "oled_config.h"
#include "wifi_manager.h"
#include "web_page.h"
#include "web_server.h"

#define CONFIG_BODY_MAX     512
#define WIFI_BODY_MAX       256
#define AUTH_REALM          "Basic realm=\"USB MIC OLED\", charset=\"UTF-8\""

static const char *TAG = "OLED_WEB";
static httpd_handle_t s_httpd = NULL;
static uint8_t s_upload_buf[OLED_MASK_SIZE];

static void send_json(httpd_req_t *r, const char *json)
{
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    httpd_resp_send(r, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t read_body(httpd_req_t *r, char *buf, size_t buf_size)
{
    size_t total = 0;
    while (total < r->content_len) {
        size_t want = r->content_len - total;
        if (want > buf_size - total) {
            return ESP_ERR_INVALID_SIZE;
        }
        int got = httpd_req_recv(r, buf + total, want);
        if (got <= 0) {
            return ESP_FAIL;
        }
        total += (size_t)got;
    }
    buf[total] = '\0';
    return ESP_OK;
}

// 所有接口统一鉴权 + 安全响应头
static esp_err_t auth_gate(httpd_req_t *r)
{
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_hdr(r, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(r, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(r, "Referrer-Policy", "no-referrer");

    char hdr[160];
    if (httpd_req_get_hdr_value_str(r, "Authorization", hdr, sizeof(hdr)) != ESP_OK ||
        !wifi_manager_auth_ok(hdr)) {
        httpd_resp_set_status(r, "401 Unauthorized");
        httpd_resp_set_hdr(r, "WWW-Authenticate", AUTH_REALM);
        return httpd_resp_send(r, "Unauthorized", HTTPD_RESP_USE_STRLEN);
    }

    esp_err_t (*real_handler)(httpd_req_t *) = (esp_err_t (*)(httpd_req_t *))r->user_ctx;
    return real_handler(r);
}

static esp_err_t root_get_handler(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    return httpd_resp_send(r, WEB_PAGE_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t config_get_handler(httpd_req_t *r)
{
    oled_config_t cfg;
    oled_config_get(&cfg);

    char ip[32];
    wifi_manager_get_ip(ip, sizeof(ip));

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "wave_diff_div", cfg.wave_diff_div);
    cJSON_AddNumberToObject(root, "dim_level", cfg.dim_level);
    cJSON_AddNumberToObject(root, "fill_edge", cfg.fill_edge);
    cJSON_AddNumberToObject(root, "attack_percent", cfg.attack_percent);
    cJSON_AddNumberToObject(root, "decay_percent", cfg.decay_percent);
    cJSON_AddNumberToObject(root, "effect", cfg.effect);
    cJSON_AddStringToObject(root, "effect_name", oled_effect_name(cfg.effect));
    cJSON_AddNumberToObject(root, "use_custom_mask", cfg.use_custom_mask);
    cJSON_AddBoolToObject(root, "ap_mode", wifi_manager_is_ap_mode());
    cJSON_AddStringToObject(root, "wifi_ssid", wifi_manager_get_ssid());
    cJSON_AddStringToObject(root, "ip", ip);
    cJSON_AddStringToObject(root, "hostname", WIFI_HOSTNAME);

    char *json = cJSON_PrintUnformatted(root);
    send_json(r, json ? json : "{}");
    free(json);
    cJSON_Delete(root);
    return ESP_OK;
}

static bool get_int_field(cJSON *root, const char *name, int *out, int lo, int hi)
{
    cJSON *it = cJSON_GetObjectItem(root, name);
    if (!cJSON_IsNumber(it)) {
        return false;
    }
    double v = it->valuedouble;
    if (v < lo || v > hi || v != (double)(int)v) {
        return false;
    }
    *out = (int)v;
    return true;
}

static esp_err_t config_post_handler(httpd_req_t *r)
{
    if (r->content_len == 0 || r->content_len > CONFIG_BODY_MAX) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid body length");
        return ESP_OK;
    }
    char body[CONFIG_BODY_MAX];
    if (read_body(r, body, sizeof(body) - 1) != ESP_OK) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "failed to read body");
        return ESP_OK;
    }

    cJSON *root = cJSON_Parse(body);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_OK;
    }

    oled_config_t cfg;
    oled_config_get(&cfg);
    int v;
    bool ok = true;
    if (cJSON_HasObjectItem(root, "wave_diff_div")) {
        ok &= get_int_field(root, "wave_diff_div", &v, 2, 500);
        if (ok) cfg.wave_diff_div = (uint16_t)v;
    }
    if (cJSON_HasObjectItem(root, "dim_level")) {
        ok &= get_int_field(root, "dim_level", &v, 0, 255);
        if (ok) cfg.dim_level = (uint8_t)v;
    }
    if (cJSON_HasObjectItem(root, "fill_edge")) {
        ok &= get_int_field(root, "fill_edge", &v, 1, 64);
        if (ok) cfg.fill_edge = (uint8_t)v;
    }
    if (cJSON_HasObjectItem(root, "attack_percent")) {
        ok &= get_int_field(root, "attack_percent", &v, 1, 100);
        if (ok) cfg.attack_percent = (uint8_t)v;
    }
    if (cJSON_HasObjectItem(root, "decay_percent")) {
        ok &= get_int_field(root, "decay_percent", &v, 1, 100);
        if (ok) cfg.decay_percent = (uint8_t)v;
    }
    if (cJSON_HasObjectItem(root, "effect")) {
        ok &= get_int_field(root, "effect", &v, 0, OLED_EFFECT_COUNT - 1);
        if (ok) cfg.effect = (uint8_t)v;
    }
    cJSON_Delete(root);

    if (!ok) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "parameter out of range");
        return ESP_OK;
    }
    esp_err_t err = oled_config_set(&cfg);
    send_json(r, err == ESP_OK ? "{\"ok\":true}" : "{\"ok\":false}");
    return ESP_OK;
}

static esp_err_t mask_get_handler(httpd_req_t *r)
{
    oled_config_t cfg;
    const uint8_t *mask;
    oled_display_snapshot(&cfg, &mask);
    httpd_resp_set_type(r, "application/octet-stream");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, (const char *)mask, OLED_MASK_SIZE);
}

static esp_err_t upload_post_handler(httpd_req_t *r)
{
    if (r->content_len != OLED_MASK_SIZE) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "mask must be 128x64 (8192) bytes");
        return ESP_OK;
    }
    if (read_body(r, (char *)s_upload_buf, OLED_MASK_SIZE) != ESP_OK) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "failed to read mask");
        return ESP_OK;
    }
    esp_err_t err = oled_set_custom_mask(s_upload_buf, OLED_MASK_SIZE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "upload rejected: %s", esp_err_to_name(err));
        char body[96];
        snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", esp_err_to_name(err));
        send_json(r, body);
    } else {
        send_json(r, "{\"ok\":true}");
    }
    return ESP_OK;
}

static esp_err_t reset_post_handler(httpd_req_t *r)
{
    oled_reset_defaults();
    send_json(r, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t wifi_scan_handler(httpd_req_t *r)
{
    if (!wifi_manager_is_ap_mode()) {
        httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "scan only in setup mode");
        return ESP_OK;
    }
    static wifi_ap_record_t records[20];
    uint16_t count = 0;
    esp_err_t err = wifi_manager_scan(records, &count);
    if (err != ESP_OK) {
        char body[96];
        snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", esp_err_to_name(err));
        send_json(r, body);
        return ESP_OK;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *arr = cJSON_AddArrayToObject(root, "aps");
    for (uint16_t i = 0; i < count; i++) {
        cJSON *ap = cJSON_CreateObject();
        cJSON_AddStringToObject(ap, "ssid", (const char *)records[i].ssid);
        cJSON_AddNumberToObject(ap, "rssi", records[i].rssi);
        cJSON_AddNumberToObject(ap, "auth", records[i].authmode);
        cJSON_AddItemToArray(arr, ap);
    }
    char *json = cJSON_PrintUnformatted(root);
    send_json(r, json ? json : "{\"ok\":true,\"aps\":[]}");
    free(json);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t wifi_connect_handler(httpd_req_t *r)
{
    if (r->content_len == 0 || r->content_len > WIFI_BODY_MAX) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid body length");
        return ESP_OK;
    }
    char body[WIFI_BODY_MAX];
    if (read_body(r, body, sizeof(body) - 1) != ESP_OK) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "failed to read body");
        return ESP_OK;
    }
    cJSON *root = cJSON_Parse(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_OK;
    }
    cJSON *jssid = cJSON_GetObjectItem(root, "ssid");
    cJSON *jpass = cJSON_GetObjectItem(root, "pass");
    const char *ssid = cJSON_IsString(jssid) ? jssid->valuestring : NULL;
    const char *pass = cJSON_IsString(jpass) ? jpass->valuestring : "";
    esp_err_t err = wifi_manager_connect(ssid, pass);
    cJSON_Delete(root);

    if (err != ESP_OK) {
        char resp[96];
        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", esp_err_to_name(err));
        send_json(r, resp);
    } else {
        send_json(r, "{\"ok\":true,\"rebooting\":true}");
    }
    return ESP_OK;
}

static esp_err_t wifi_forget_handler(httpd_req_t *r)
{
    esp_err_t err = wifi_manager_forget();
    if (err != ESP_OK) {
        char resp[96];
        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", esp_err_to_name(err));
        send_json(r, resp);
    } else {
        send_json(r, "{\"ok\":true,\"rebooting\":true}");
    }
    return ESP_OK;
}

static esp_err_t password_post_handler(httpd_req_t *r)
{
    if (r->content_len == 0 || r->content_len > WIFI_BODY_MAX) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid body length");
        return ESP_OK;
    }
    char body[WIFI_BODY_MAX];
    if (read_body(r, body, sizeof(body) - 1) != ESP_OK) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "failed to read body");
        return ESP_OK;
    }
    cJSON *root = cJSON_Parse(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_OK;
    }
    cJSON *jcur = cJSON_GetObjectItem(root, "current");
    cJSON *jnew = cJSON_GetObjectItem(root, "new");
    const char *cur = cJSON_IsString(jcur) ? jcur->valuestring : "";
    const char *new_pw = cJSON_IsString(jnew) ? jnew->valuestring : NULL;
    esp_err_t err = wifi_manager_set_password(cur, new_pw);
    cJSON_Delete(root);

    if (err != ESP_OK) {
        char resp[96];
        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", esp_err_to_name(err));
        send_json(r, resp);
    } else {
        send_json(r, "{\"ok\":true,\"rebooting\":true}");
    }
    return ESP_OK;
}

static void register_handler(const char *uri, httpd_method_t method,
                             esp_err_t (*handler)(httpd_req_t *r))
{
    httpd_uri_t entry = {
        .uri      = uri,
        .method   = method,
        .handler  = auth_gate,
        .user_ctx = (void *)handler,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &entry));
}

void web_server_start(void)
{
    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.task_priority = 5;
    hcfg.stack_size = 4096;
    hcfg.max_uri_handlers = 12;
    hcfg.lru_purge_enable = true;
    ESP_ERROR_CHECK(httpd_start(&s_httpd, &hcfg));

    register_handler("/", HTTP_GET, root_get_handler);
    register_handler("/api/config", HTTP_GET, config_get_handler);
    register_handler("/api/config", HTTP_POST, config_post_handler);
    register_handler("/api/mask", HTTP_GET, mask_get_handler);
    register_handler("/api/upload", HTTP_POST, upload_post_handler);
    register_handler("/api/reset", HTTP_POST, reset_post_handler);
    register_handler("/api/wifi/scan", HTTP_GET, wifi_scan_handler);
    register_handler("/api/wifi/connect", HTTP_POST, wifi_connect_handler);
    register_handler("/api/wifi/forget", HTTP_POST, wifi_forget_handler);
    register_handler("/api/password", HTTP_POST, password_post_handler);

    ESP_LOGI(TAG, "Web console ready. Mode: %s",
             wifi_manager_is_ap_mode() ? "Setup AP (WPA2)" : "STA (LAN)");
}
