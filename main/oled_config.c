#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "oled_config.h"
#include "rog_logo.h"

#define NVS_NAMESPACE   "oled_cfg"
#define NVS_KEY_CFG     "cfg"
#define NVS_KEY_MASK    "mask"

static const char *TAG = "OLED_CFG";

static const oled_config_t s_default_cfg = {
    .wave_diff_div   = 60,
    .dim_level       = 15,
    .fill_edge       = 14,
    .attack_percent  = 12,
    .decay_percent   = 3,
    .effect          = OLED_EFFECT_BOTTOM_UP,
    .use_custom_mask = 0,
};

static const char *const s_effect_names[OLED_EFFECT_COUNT] = {
    "bottom_up",
    "top_down",
    "left_out",
    "right_out",
    "center_vertical",
    "center_horizontal",
    "center_radial",
};

static portMUX_TYPE s_cfg_mux = portMUX_INITIALIZER_UNLOCKED;
static oled_config_t s_cfg = {
    .wave_diff_div   = 60,
    .dim_level       = 15,
    .fill_edge       = 14,
    .attack_percent  = 12,
    .decay_percent   = 3,
    .effect          = OLED_EFFECT_BOTTOM_UP,
    .use_custom_mask = 0,
};
static uint8_t s_default_mask[OLED_MASK_SIZE];
static uint8_t s_custom_mask[OLED_MASK_SIZE];
static const uint8_t *s_active_mask = s_default_mask;
static volatile bool s_effect_reset = false;

// 把默认 ROG LOGO（80x60）居中铺到 128x64 全屏掩模中，其余像素为 0
static void build_default_mask(void)
{
    memset(s_default_mask, 0, sizeof(s_default_mask));
    for (int y = 0; y < ROG_LOGO_H; y++) {
        memcpy(&s_default_mask[(ROG_LOGO_Y + y) * OLED_MASK_W + ROG_LOGO_X],
               &rog_logo_ink[y * ROG_LOGO_W], ROG_LOGO_W);
    }
}

static void clamp_config(oled_config_t *cfg)
{
    if (cfg->wave_diff_div < 10) cfg->wave_diff_div = 10;
    if (cfg->wave_diff_div > 255) cfg->wave_diff_div = 255;
    if (cfg->fill_edge < 2) cfg->fill_edge = 2;
    if (cfg->fill_edge > 40) cfg->fill_edge = 40;
    if (cfg->attack_percent < 1) cfg->attack_percent = 1;
    if (cfg->attack_percent > 50) cfg->attack_percent = 50;
    if (cfg->decay_percent < 1) cfg->decay_percent = 1;
    if (cfg->decay_percent > 30) cfg->decay_percent = 30;
    if (cfg->effect >= OLED_EFFECT_COUNT) cfg->effect = OLED_EFFECT_BOTTOM_UP;
    cfg->use_custom_mask = cfg->use_custom_mask ? 1 : 0;
}

static esp_err_t nvs_save_config(const oled_config_t *cfg)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, NVS_KEY_CFG, cfg, sizeof(*cfg));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

void oled_config_init(void)
{
    build_default_mask();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    nvs_handle_t handle;
    err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        oled_config_t saved;
        size_t len = sizeof(saved);
        if (nvs_get_blob(handle, NVS_KEY_CFG, &saved, &len) == ESP_OK && len == sizeof(saved)) {
            clamp_config(&saved);
            portENTER_CRITICAL(&s_cfg_mux);
            s_cfg = saved;
            portEXIT_CRITICAL(&s_cfg_mux);
        }

        len = sizeof(s_custom_mask);
        if (nvs_get_blob(handle, NVS_KEY_MASK, s_custom_mask, &len) == ESP_OK &&
            len == OLED_MASK_SIZE) {
            portENTER_CRITICAL(&s_cfg_mux);
            if (s_cfg.use_custom_mask) {
                s_active_mask = s_custom_mask;
            }
            portEXIT_CRITICAL(&s_cfg_mux);
        } else {
            portENTER_CRITICAL(&s_cfg_mux);
            s_cfg.use_custom_mask = 0;
            s_active_mask = s_default_mask;
            portEXIT_CRITICAL(&s_cfg_mux);
        }
        nvs_close(handle);
        ESP_LOGI(TAG, "Loaded config: effect=%s diff=%u dim=%u edge=%u attack=%u decay=%u custom=%u",
                 oled_effect_name(s_cfg.effect), s_cfg.wave_diff_div, s_cfg.dim_level,
                 s_cfg.fill_edge, s_cfg.attack_percent, s_cfg.decay_percent,
                 s_cfg.use_custom_mask);
    } else {
        ESP_LOGI(TAG, "No saved config, using default ROG logo");
    }
}

void oled_config_get(oled_config_t *cfg)
{
    portENTER_CRITICAL(&s_cfg_mux);
    *cfg = s_cfg;
    portEXIT_CRITICAL(&s_cfg_mux);
}

void oled_display_snapshot(oled_config_t *cfg, const uint8_t **mask)
{
    portENTER_CRITICAL(&s_cfg_mux);
    *cfg = s_cfg;
    *mask = s_active_mask;
    portEXIT_CRITICAL(&s_cfg_mux);
}

esp_err_t oled_config_set(const oled_config_t *cfg)
{
    oled_config_t next = *cfg;
    clamp_config(&next);

    portENTER_CRITICAL(&s_cfg_mux);
    bool effect_changed = (next.effect != s_cfg.effect);
    bool mask_changed = (next.use_custom_mask != s_cfg.use_custom_mask);
    s_cfg = next;
    if (mask_changed) {
        s_active_mask = next.use_custom_mask ? s_custom_mask : s_default_mask;
    }
    portEXIT_CRITICAL(&s_cfg_mux);

    if (effect_changed) {
        s_effect_reset = true;
    }
    return nvs_save_config(&next);
}

esp_err_t oled_set_custom_mask(const uint8_t *mask, size_t len)
{
    if (mask == NULL || len != OLED_MASK_SIZE) {
        return ESP_ERR_INVALID_SIZE;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    // NVS 分区仅 24KB，8KB 掩模覆盖写入时新旧块会同时占用页面导致空间不足；
    // 先删除并提交释放旧块，再写入新掩模。
    err = nvs_erase_key(handle, NVS_KEY_MASK);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, NVS_KEY_MASK, mask, OLED_MASK_SIZE);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "save custom mask failed: %s", esp_err_to_name(err));
        return err;
    }

    oled_config_t cfg;
    portENTER_CRITICAL(&s_cfg_mux);
    memcpy(s_custom_mask, mask, OLED_MASK_SIZE);
    s_active_mask = s_custom_mask;
    s_cfg.use_custom_mask = 1;
    cfg = s_cfg;
    portEXIT_CRITICAL(&s_cfg_mux);
    return nvs_save_config(&cfg);
}

void oled_reset_defaults(void)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_erase_key(handle, NVS_KEY_MASK);
        nvs_erase_key(handle, NVS_KEY_CFG);
        nvs_commit(handle);
        nvs_close(handle);
    }

    portENTER_CRITICAL(&s_cfg_mux);
    s_cfg = s_default_cfg;
    s_active_mask = s_default_mask;
    portEXIT_CRITICAL(&s_cfg_mux);
    s_effect_reset = true;
}

bool oled_consume_effect_reset(void)
{
    bool reset = s_effect_reset;
    s_effect_reset = false;
    return reset;
}

const char *oled_effect_name(uint8_t effect)
{
    if (effect >= OLED_EFFECT_COUNT) {
        return "unknown";
    }
    return s_effect_names[effect];
}

// 当前像素距扩散起点的距离（Q8，1px = 256），0 表示最先亮起
int oled_effect_dist_q8(uint8_t effect, int x, int y)
{
    switch (effect) {
    case OLED_EFFECT_BOTTOM_UP:
        return (OLED_MASK_H - 1 - y) * 256;
    case OLED_EFFECT_TOP_DOWN:
        return y * 256;
    case OLED_EFFECT_LEFT_OUT:
        return x * 256;
    case OLED_EFFECT_RIGHT_OUT:
        return (OLED_MASK_W - 1 - x) * 256;
    case OLED_EFFECT_CENTER_VERTICAL:
        return abs(2 * y - (OLED_MASK_H - 1)) * 128;
    case OLED_EFFECT_CENTER_HORIZONTAL:
        return abs(2 * x - (OLED_MASK_W - 1)) * 128;
    case OLED_EFFECT_CENTER_RADIAL:
    default:
        return (abs(2 * x - (OLED_MASK_W - 1)) +
                abs(2 * y - (OLED_MASK_H - 1))) * 128;
    }
}

// 当前掩模下该效果的实际最大行程（只统计有内容的像素），按效果与掩模指针缓存
int oled_effect_span_q8(uint8_t effect)
{
    portENTER_CRITICAL(&s_cfg_mux);
    const uint8_t *active = s_active_mask;
    portEXIT_CRITICAL(&s_cfg_mux);

    static uint8_t s_cached_effect = 0xFF;
    static const uint8_t *s_cached_mask = NULL;
    static int s_cached_span_q8 = 256;
    if (effect == s_cached_effect && active == s_cached_mask) {
        return s_cached_span_q8;
    }

    int max_dist = 0;
    for (int y = 0; y < OLED_MASK_H; y++) {
        for (int x = 0; x < OLED_MASK_W; x++) {
            if (active[y * OLED_MASK_W + x] == 0) {
                continue;
            }
            int d = oled_effect_dist_q8(effect, x, y);
            if (d > max_dist) {
                max_dist = d;
            }
        }
    }
    s_cached_effect = effect;
    s_cached_mask = active;
    s_cached_span_q8 = (max_dist > 0) ? max_dist : 256;
    return s_cached_span_q8;
}

// 该效果需要照亮的总行程：中心向两侧同时扩散，总覆盖是单侧行程的两倍
int oled_effect_coverage_q8(uint8_t effect)
{
    int span = oled_effect_span_q8(effect);
    switch (effect) {
    case OLED_EFFECT_CENTER_VERTICAL:
    case OLED_EFFECT_CENTER_HORIZONTAL:
    case OLED_EFFECT_CENTER_RADIAL:
        return span * 2;
    default:
        return span;
    }
}
