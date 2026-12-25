#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "cJSON.h"
#include "oled_config.h"
#include "web_page.h"
#include "web_server.h"

#define WIFI_AP_SSID        "USB-MIC-LOGO"
#define CONFIG_BODY_MAX     1024

static const char *TAG = "OLED_WEB";
static httpd_handle_t s_httpd = NULL;
static uint8_t s_upload_buf[OLED_MASK_SIZE + 1];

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

static esp_err_t root_get_handler(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    return httpd_resp_send(r, WEB_PAGE_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t config_get_handler(httpd_req_t *r)
{
    oled_config_t cfg;
    oled_config_get(&cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "wave_diff_div", cfg.wave_diff_div);
    cJSON_AddNumberToObject(root, "dim_level", cfg.dim_level);
    cJSON_AddNumberToObject(root, "fill_edge", cfg.fill_edge);
    cJSON_AddNumberToObject(root, "attack_percent", cfg.attack_percent);
    cJSON_AddNumberToObject(root, "decay_percent", cfg.decay_percent);
    cJSON_AddNumberToObject(root, "effect", cfg.effect);
    cJSON_AddStringToObject(root, "effect_name", oled_effect_name(cfg.effect));
    cJSON_AddNumberToObject(root, "use_custom_mask", cfg.use_custom_mask);
    cJSON_AddStringToObject(root, "ssid", WIFI_AP_SSID);

    char *json = cJSON_PrintUnformatted(root);
    send_json(r, json ? json : "{}");
    free(json);
    cJSON_Delete(root);
    return ESP_OK;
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
    if (root == NULL) {
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_OK;
    }

    oled_config_t cfg;
    oled_config_get(&cfg);
    cJSON *item;
    if ((item = cJSON_GetObjectItem(root, "wave_diff_div")) && cJSON_IsNumber(item)) {
        cfg.wave_diff_div = (uint16_t)item->valuedouble;
    }
    if ((item = cJSON_GetObjectItem(root, "dim_level")) && cJSON_IsNumber(item)) {
        cfg.dim_level = (uint8_t)item->valuedouble;
    }
    if ((item = cJSON_GetObjectItem(root, "fill_edge")) && cJSON_IsNumber(item)) {
        cfg.fill_edge = (uint8_t)item->valuedouble;
    }
    if ((item = cJSON_GetObjectItem(root, "attack_percent")) && cJSON_IsNumber(item)) {
        cfg.attack_percent = (uint8_t)item->valuedouble;
    }
    if ((item = cJSON_GetObjectItem(root, "decay_percent")) && cJSON_IsNumber(item)) {
        cfg.decay_percent = (uint8_t)item->valuedouble;
    }
    if ((item = cJSON_GetObjectItem(root, "effect")) && cJSON_IsNumber(item)) {
        cfg.effect = (uint8_t)item->valuedouble;
    }
    cJSON_Delete(root);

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
        httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "mask must be 80x60 bytes");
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

static void register_handler(const char *uri, httpd_method_t method,
                             esp_err_t (*handler)(httpd_req_t *r))
{
    httpd_uri_t entry = {
        .uri      = uri,
        .method   = method,
        .handler  = handler,
        .user_ctx = NULL,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &entry));
}

void web_server_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t evt_err = esp_event_loop_create_default();
    if (evt_err != ESP_OK && evt_err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(evt_err);
    }
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));

    wifi_config_t ap_cfg = {0};
    strncpy((char *)ap_cfg.ap.ssid, WIFI_AP_SSID, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = strlen(WIFI_AP_SSID);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.beacon_interval = 100;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.task_priority = 5;
    hcfg.stack_size = 4096;
    hcfg.max_uri_handlers = 8;
    hcfg.lru_purge_enable = true;
    ESP_ERROR_CHECK(httpd_start(&s_httpd, &hcfg));

    register_handler("/", HTTP_GET, root_get_handler);
    register_handler("/api/config", HTTP_GET, config_get_handler);
    register_handler("/api/config", HTTP_POST, config_post_handler);
    register_handler("/api/mask", HTTP_GET, mask_get_handler);
    register_handler("/api/upload", HTTP_POST, upload_post_handler);
    register_handler("/api/reset", HTTP_POST, reset_post_handler);

    ESP_LOGI(TAG, "Config page ready: http://192.168.4.1 (Wi-Fi AP: %s)", WIFI_AP_SSID);
}
