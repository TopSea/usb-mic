#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "esp_system.h"
#include "u8g2.h"
#include "esp_log.h"
#include "usb_device_uac.h"
#include "oled_config.h"
#include "wifi_manager.h"
#include "web_server.h"

// ==================== 配置区 ====================
#define I2C_MASTER_SCL_IO           GPIO_NUM_9
#define I2C_MASTER_SDA_IO           GPIO_NUM_8
#define I2C_MASTER_FREQ_HZ          400000

// ================= 音频参数 =================
#define SAMPLE_RATE     48000
#define I2S_BITS        32      // INMP441 输出 24位数据，通常存放在32位槽中
#define USB_BITS        16      // USB 麦克风输出 16位

// INMP441 I2S 引脚（按你的实际接线修改，避开 GPIO 8/9）
#define I2S_BCK_PIN     GPIO_NUM_5
#define I2S_WS_PIN      GPIO_NUM_4
#define I2S_DIN_PIN     GPIO_NUM_6
#define I2S_PORT        I2S_NUM_0

// 根据 10ms 间隔计算每次读取的样本数/字节数 (48kHz * 10ms = 480 samples)
#define MIC_INTERVAL_MS             10
#define USB_CHUNK_SAMPLES           (SAMPLE_RATE / 1000 * MIC_INTERVAL_MS)        // 480
#define USB_CHUNK_SIZE              (USB_CHUNK_SAMPLES * (USB_BITS / 8))          // 960 bytes
#define USB_AUDIO_BUF_CHUNKS        16
#define USB_AUDIO_BUF_SIZE          (USB_CHUNK_SIZE * USB_AUDIO_BUF_CHUNKS)       // 160ms 缓冲

static i2c_master_bus_handle_t i2c_bus = NULL;
static i2c_master_dev_handle_t i2c_dev = NULL;
static i2s_chan_handle_t rx_handle = NULL;

// I2S 只由 i2s_capture_task 单一读取；USB 回调与 OLED 显示从这里取数据，互不争抢 I2S 锁
static StreamBufferHandle_t s_usb_audio_buf = NULL;
static portMUX_TYPE s_wave_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_wave_level = 0;       // 当前波形幅度（0~31），由采集任务更新、显示任务读取

u8g2_t u8g2;
static const char *TAG = "MIC_WAVE";

// ==================== I2C / OLED ====================
esp_err_t i2c_master_init(void)
{
    i2c_master_bus_config_t i2c_bus_config = {
        .i2c_port = -1,
        .sda_io_num = I2C_MASTER_SDA_IO,
        .scl_io_num = I2C_MASTER_SCL_IO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 1,
        .flags = {
            .enable_internal_pullup = true
        }
    };
    esp_err_t err = i2c_new_master_bus(&i2c_bus_config, &i2c_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus initialization failed");
        return err;
    }

    i2c_device_config_t i2c_dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x3C,
        .scl_speed_hz = I2C_MASTER_FREQ_HZ,
        .scl_wait_us = 1000,
        .flags = {
            .disable_ack_check = false
        }
    };

    return i2c_master_bus_add_device(i2c_bus, &i2c_dev_config, &i2c_dev);
}

uint8_t u8x8_gpio_and_delay_esp32(u8x8_t *u8x8, uint8_t msg, uint8_t arg_int, void *arg_ptr)
{
    (void)u8x8;
    (void)arg_ptr;
    switch (msg) {
        case U8X8_MSG_GPIO_AND_DELAY_INIT:
            break;
        case U8X8_MSG_DELAY_MILLI:
            vTaskDelay(pdMS_TO_TICKS(arg_int));
            break;
        // 硬件 I2C 由 i2c_master 控制时序，不需要位操作延时
        case U8X8_MSG_DELAY_10MICRO:
        case U8X8_MSG_DELAY_100NANO:
            break;
        default:
            return 0;
    }
    return 1;
}

uint8_t u8x8_byte_esp32_i2c(u8x8_t *u8x8, uint8_t msg, uint8_t arg_int, void *arg_ptr)
{
    (void)u8x8;
    static uint8_t buffer[32];
    static uint8_t buf_idx;
    uint8_t *data;

    switch (msg) {
        case U8X8_MSG_BYTE_SEND:
            data = (uint8_t *)arg_ptr;
            while (arg_int > 0) {
                if (buf_idx >= sizeof(buffer)) {
                    i2c_master_transmit(i2c_dev, buffer, buf_idx, 1000 / portTICK_PERIOD_MS);
                    buf_idx = 0;
                }
                buffer[buf_idx++] = *data++;
                arg_int--;
            }
            break;
        case U8X8_MSG_BYTE_INIT:
            break;
        case U8X8_MSG_BYTE_SET_DC:
            break;
        case U8X8_MSG_BYTE_START_TRANSFER:
            buf_idx = 0;
            break;
        case U8X8_MSG_BYTE_END_TRANSFER:
            if (buf_idx > 0) {
                i2c_master_transmit(i2c_dev, buffer, buf_idx, 1000 / portTICK_PERIOD_MS);
                buf_idx = 0;
            }
            break;
        default:
            return 0;
    }
    return 1;
}

void u8g2_display_init(u8g2_t *pu8g2)
{
    u8g2_Setup_ssd1306_i2c_128x64_noname_f(pu8g2, U8G2_R0,
                                             u8x8_byte_esp32_i2c,
                                             u8x8_gpio_and_delay_esp32);
    u8g2_InitDisplay(pu8g2);
    vTaskDelay(pdMS_TO_TICKS(100));
    u8g2_SetPowerSave(pu8g2, 0);
    u8g2_ClearBuffer(pu8g2);
    u8g2_SendBuffer(pu8g2);
}

/**
 * @brief USB 麦克风输入回调函数
 * 由 usb_mic_task 调用，只从共享缓冲取现成 PCM，绝不阻塞在 I2S 上。
 * 缓冲欠载时补静音，避免 USB 音频断流或返回零长度包。
 */
static esp_err_t uac_input_cb(uint8_t *buf, size_t len, size_t *bytes_read, void *cb_ctx)
{
    (void)cb_ctx;
    *bytes_read = 0;
    if (s_usb_audio_buf == NULL || buf == NULL) {
        return ESP_OK;
    }

    size_t got = 0;
    const TickType_t start = xTaskGetTickCount();
    const TickType_t max_wait = pdMS_TO_TICKS(2);
    while (got < len) {
        size_t n = xStreamBufferReceive(s_usb_audio_buf, buf + got, len - got,
                                        got == 0 ? max_wait : 0);
        if (n == 0) {
            break;
        }
        got += n;
        if (xTaskGetTickCount() - start >= max_wait) {
            break;
        }
    }

    if (got < len) {
        memset(buf + got, 0, len - got);
    }
    *bytes_read = len;
    return ESP_OK;
}

// 整数平方根：用于波形幅度的软压缩，避免中等音量铺不满
static int isqrt_int(int v)
{
    int r = 0;
    while ((r + 1) * (r + 1) <= v) {
        r++;
    }
    return r;
}

/**
 * @brief 根据一帧 PCM 计算波形幅度
 * 仅由 i2s_capture_task 调用，更新后通过临界区发布给显示任务。
 * 一阶差分 |s[i] - s[i-1]| 抑制低频稳态环境噪声，帧内取均值避免毛刺；
 * 幅度平滑（快升慢降）由显示任务在做 LOGO 亮度填充时统一完成。
 */
static void update_waveform(const int32_t *raw, int n)
{
    oled_config_t cfg;
    oled_config_get(&cfg);

    int32_t prev = (n > 0) ? (raw[0] >> 11) : 0;
    uint64_t sum = 0;

    for (int i = 0; i < n; i++) {
        int32_t s = raw[i] >> 11;  // INMP441 有效数据在高位
        int32_t d = s - prev;
        prev = s;
        sum += (d < 0) ? (uint32_t)(-(int64_t)d) : (uint32_t)d;
    }

    // 波形运算随扩散效果变化：按该效果需要照亮的总行程调整增益，
    // 使左→右与中心→左右、自下而上与中心→上下在同一音量下铺满程度一致。
    const int coverage_q8 = oled_effect_coverage_q8(cfg.effect);
    const int ref_q8 = (OLED_MASK_H - 1) * 256;
    int gain_q8 = (coverage_q8 * 256) / ref_q8;
    if (gain_q8 < 256) gain_q8 = 256;   // 最短 1.0x
    if (gain_q8 > 512) gain_q8 = 512;   // 最长 2.0x
    int eff_div = ((int)cfg.wave_diff_div * 256) / gain_q8;
    if (eff_div < 2) eff_div = 2;

    int h = (n > 0) ? (int)((sum / (uint64_t)n) / eff_div) - 2 : 0;
    if (h > 31) h = 31;
    if (h < 0) h = 0;
    // 平方根软压缩：静音仍是 0，中等说话音量也能把亮起前沿推到图形边缘
    h = isqrt_int(h * 31);

    portENTER_CRITICAL(&s_wave_mux);
    s_wave_level = (uint8_t)h;
    portEXIT_CRITICAL(&s_wave_mux);
}

/**
 * @brief 唯一的 I2S 读取者： continuously 采集麦克风，同时喂给 USB 和 OLED
 */
static void i2s_capture_task(void *arg)
{
    (void)arg;
    static int32_t raw_buf[USB_CHUNK_SAMPLES];
    static int16_t pcm_buf[USB_CHUNK_SAMPLES];
    const size_t raw_bytes = sizeof(raw_buf);

    // 预填一小段静音，避免 USB 刚开始录音时缓冲欠载
    static const uint8_t silence[USB_CHUNK_SIZE] = {0};
    xStreamBufferSend(s_usb_audio_buf, silence, sizeof(silence), 0);

    while (1) {
        size_t bytes_read = 0;
        esp_err_t err = i2s_channel_read(rx_handle, raw_buf, raw_bytes,
                                         &bytes_read, portMAX_DELAY);
        if (err != ESP_OK || bytes_read < raw_bytes) {
            continue;
        }

        int n = (int)(bytes_read / sizeof(int32_t));
        for (int i = 0; i < n; i++) {
            pcm_buf[i] = (int16_t)(raw_buf[i] >> 16);
        }
        size_t pcm_bytes = (size_t)n * sizeof(int16_t);

        // 缓冲满（例如主机暂停录音）时丢弃最旧的一块，保证 USB 拿到最新音频
        if (xStreamBufferSpacesAvailable(s_usb_audio_buf) < pcm_bytes) {
            uint8_t discard[USB_CHUNK_SIZE];
            xStreamBufferReceive(s_usb_audio_buf, discard, sizeof(discard), 0);
        }
        xStreamBufferSend(s_usb_audio_buf, pcm_buf, pcm_bytes, 0);

        update_waveform(raw_buf, n);
    }
}

// 8x8 有序抖动矩阵（Bayer），在单色 OLED 上用像素密度模拟灰度亮度
static const uint8_t s_bayer8[64] = {
     0, 32,  8, 40,  2, 34, 10, 42,
    48, 16, 56, 24, 50, 18, 58, 26,
    12, 44,  4, 36, 14, 46,  6, 38,
    60, 28, 52, 20, 62, 30, 54, 22,
     3, 35, 11, 43,  1, 33,  9, 41,
    51, 19, 59, 27, 49, 17, 57, 25,
    15, 47,  7, 39, 13, 45,  5, 37,
    63, 31, 55, 23, 61, 29, 53, 21,
};

/**
 * @brief 只绘制图形掩模：静音时低亮度常亮，录到声音后按所选扩散效果从起点慢慢变亮
 * 所有像素都受当前掩模（默认 ROG LOGO 或用户上传图片）约束，掩模外不显示任何内容。
 */
static void draw_logo(void)
{
    oled_config_t cfg;
    const uint8_t *mask;
    oled_display_snapshot(&cfg, &mask);

    portENTER_CRITICAL(&s_wave_mux);
    uint8_t amp = s_wave_level;
    portEXIT_CRITICAL(&s_wave_mux);

    const int edge_q8 = (int)cfg.fill_edge * 256;
    const int span_q8 = oled_effect_span_q8(cfg.effect);
    // 波形幅度映射到实际可见行程（Q8 固定点），快升慢降形成“慢慢变亮/缓缓回落”
    uint32_t target = ((uint32_t)amp * (span_q8 + edge_q8)) / 31;
    static uint32_t s_fill_q8 = 0;
    if (oled_consume_effect_reset()) {
        s_fill_q8 = 0;
    }
    if (target > s_fill_q8) {
        s_fill_q8 += (target - s_fill_q8) * cfg.attack_percent / 100;
    } else {
        s_fill_q8 -= (s_fill_q8 - target) * cfg.decay_percent / 100;
    }

    u8g2_ClearBuffer(&u8g2);
    // SSD1306 页缓冲：每 8 行一页，每页 128 字节，字节内 bit0 为顶部行
    uint8_t *fb = u8g2_GetBufferPtr(&u8g2);
    const int dim = cfg.dim_level;
    const int span = 255 - dim;

    for (int y = 0; y < OLED_MASK_H; y++) {
        const uint8_t *ink_row = &mask[y * OLED_MASK_W];
        const uint8_t *bayer_row = &s_bayer8[(y & 7) * 8];
        const int page_base = (y >> 3) * 128;
        const uint8_t bit = (uint8_t)(1U << (y & 7));

        for (int x = 0; x < OLED_MASK_W; x++) {
            uint8_t ink = ink_row[x];
            if (ink == 0) {
                continue;  // 掩模外保持熄灭
            }
            int fill_q8 = (int)s_fill_q8 - oled_effect_dist_q8(cfg.effect, x, y);
            if (fill_q8 > edge_q8) fill_q8 = edge_q8;
            if (fill_q8 < 0) fill_q8 = 0;
            int bright = dim + (span * fill_q8) / edge_q8;

            uint8_t threshold = (uint8_t)(bayer_row[x & 7] << 2);  // 0..252
            if (((bright * ink) >> 8) <= threshold) {
                continue;
            }
            fb[page_base + x] |= bit;
        }
    }

    u8g2_SendBuffer(&u8g2);
}

// 开机 8 秒在 OLED 上短暂显示配网/控制台信息，随后切回纯 LOGO 显示
#define BOOT_INFO_MS                8000

static void draw_boot_info(void)
{
    char l1[32], l2[32], l3[32];
    const char *pw = wifi_manager_get_console_password();
    if (wifi_manager_is_ap_mode()) {
        snprintf(l1, sizeof(l1), "%s", WIFI_AP_SSID);
        snprintf(l2, sizeof(l2), "PASS: %s", pw);
        snprintf(l3, sizeof(l3), "192.168.4.1");
    } else {
        const char *ssid = wifi_manager_get_ssid();
        char ip[32];
        wifi_manager_get_ip(ip, sizeof(ip));
        snprintf(l1, sizeof(l1), "STA: %.14s", ssid ? ssid : "");
        snprintf(l2, sizeof(l2), "PASS: %s", pw);
        snprintf(l3, sizeof(l3), "http://%.20s", ip);
    }

    u8g2_ClearBuffer(&u8g2);
    u8g2_SetFont(&u8g2, u8g2_font_6x10_tf);
    u8g2_DrawStr(&u8g2, 8, 15, l1);
    u8g2_DrawStr(&u8g2, 8, 36, l2);
    u8g2_DrawStr(&u8g2, 8, 57, l3);
    u8g2_SendBuffer(&u8g2);
}

static void display_task(void *arg)
{
    (void)arg;
    TickType_t start = xTaskGetTickCount();
    while (1) {
        if (xTaskGetTickCount() - start < pdMS_TO_TICKS(BOOT_INFO_MS)) {
            draw_boot_info();
        } else {
            draw_logo();
        }
        vTaskDelay(pdMS_TO_TICKS(20));  // 约 50fps，可调
    }
}

// ==================== 主函数 ====================
void app_main(void)
{
    ESP_LOGI(TAG, "Starting USB Microphone...");
    oled_config_init();
    wifi_manager_start();

    // 1. 配置 I2S（新版 API）
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num  = 8;
    chan_cfg.dma_frame_num = 64;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, NULL, &rx_handle));

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
                        I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_BCK_PIN,
            .ws   = I2S_WS_PIN,
            .dout = I2S_GPIO_UNUSED,
            .din  = I2S_DIN_PIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };
    // INMP441 L/R 接地 -> 左声道
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_handle, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_handle));

    // 2. 创建 USB 音频共享缓冲与单一 I2S 采集任务
    s_usb_audio_buf = xStreamBufferCreate(USB_AUDIO_BUF_SIZE, 1);
    ESP_ERROR_CHECK(s_usb_audio_buf == NULL ? ESP_ERR_NO_MEM : ESP_OK);
    s_wave_level = 0;

    BaseType_t ret = xTaskCreate(i2s_capture_task, "i2s_capture", 4096, NULL, 4, NULL);
    ESP_ERROR_CHECK(ret == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

    // 3. 配置并初始化 USB UAC
    uac_device_config_t uac_config = {
        .input_cb = uac_input_cb,
        .output_cb = NULL,
        .cb_ctx = NULL,
    };
    ESP_ERROR_CHECK(uac_device_init(&uac_config));

    // 4. 初始化 OLED 并启动独立显示任务（永不访问 I2S）
    ESP_ERROR_CHECK(i2c_master_init());
    u8g2_display_init(&u8g2);

    ret = xTaskCreate(display_task, "oled_display", 4096, NULL, 2, NULL);
    ESP_ERROR_CHECK(ret == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

    // 5. 启动 Wi-Fi 热点与内嵌配置网页
    web_server_start();

    ESP_LOGI(TAG, "USB Microphone ready. Plug into PC native USB port.");
}
