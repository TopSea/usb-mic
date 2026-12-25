#ifndef OLED_CONFIG_H
#define OLED_CONFIG_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

// 掩模与 OLED 全屏 128x64 一一对应，默认 ROG LOGO 居中放置在其中（80x60）
#define OLED_MASK_W         128
#define OLED_MASK_H         64
#define OLED_MASK_SIZE      (OLED_MASK_W * OLED_MASK_H)

// 扩散/波形效果列表（网页端顺序与此一致）
typedef enum {
    OLED_EFFECT_BOTTOM_UP = 0,      // 自底部向上亮起（默认）
    OLED_EFFECT_TOP_DOWN,           // 自顶部向下亮起
    OLED_EFFECT_LEFT_OUT,           // 从左侧向右扩散
    OLED_EFFECT_RIGHT_OUT,          // 从右侧向左扩散
    OLED_EFFECT_CENTER_VERTICAL,    // 从中间向上下两边扩散
    OLED_EFFECT_CENTER_HORIZONTAL,  // 从中间向左右两边扩散
    OLED_EFFECT_CENTER_RADIAL,      // 从中心向四周扩散
    OLED_EFFECT_COUNT
} oled_effect_t;

typedef struct {
    uint16_t wave_diff_div;    // 波形灵敏度，越小越灵敏（10~255），默认 60
    uint8_t  dim_level;        // 静音基础亮度（0~255），默认 15
    uint8_t  fill_edge;        // 亮起过渡柔和度（2~40 像素），默认 14
    uint8_t  attack_percent;   // 每帧变亮速度（1~50%），默认 12
    uint8_t  decay_percent;    // 每帧回落速度（1~30%），默认 3
    uint8_t  effect;           // oled_effect_t，默认 OLED_EFFECT_BOTTOM_UP
    uint8_t  use_custom_mask;  // 0=默认 ROG LOGO，1=用户上传图片
} oled_config_t;

void oled_config_init(void);
void oled_config_get(oled_config_t *cfg);
void oled_display_snapshot(oled_config_t *cfg, const uint8_t **mask);
esp_err_t oled_config_set(const oled_config_t *cfg);
esp_err_t oled_set_custom_mask(const uint8_t *mask, size_t len);
void oled_reset_defaults(void);
bool oled_consume_effect_reset(void);
const char *oled_effect_name(uint8_t effect);

// 扩散距离与当前掩模下的实际行程（Q8，1px = 256），供波形运算与显示共用
int oled_effect_dist_q8(uint8_t effect, int x, int y);
int oled_effect_span_q8(uint8_t effect);
int oled_effect_coverage_q8(uint8_t effect);

#endif // OLED_CONFIG_H
