#include <stdio.h>
#include <string.h>
#include <stdint.h>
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

#define WAVE_POINTS                 128      // 屏幕宽度，每个 x 一个采样点
#define WAVE_DIFF_DIV               120      // 一阶差分高通后的幅度→像素系数，越小越灵敏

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
static int8_t wave_buf[WAVE_POINTS];   // 带符号波形偏移，-31~+31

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

/**
 * @brief 把最新一帧 32bit I2S 原始采样做一阶差分高通后归一化成 WAVE_POINTS 个带符号波形点
 * 仅由 i2s_capture_task 调用，更新后通过临界区发布快照给显示任务。
 * 差分 s[i] - s[i-1] 抑制风扇/电流等低频稳态噪声，保留键盘敲击的高频边沿；
 * 每列取幅度最大的带符号差分（避免列内正负抵消），由 display_task 连成连续折线。
 */
static void update_waveform(const int32_t *raw, int n)
{
    int8_t local[WAVE_POINTS];
    int32_t level[WAVE_POINTS];
    int32_t prev = (n > 0) ? (raw[0] >> 11) : 0;

    // 每列取 |d| 最大的带符号差分，保留高频敲击的振荡相位
    for (int x = 0; x < WAVE_POINTS; x++) {
        int begin = (x * n) / WAVE_POINTS;
        int end = ((x + 1) * n) / WAVE_POINTS;
        if (end <= begin) {
            end = begin + 1;
        }
        int32_t best = 0;
        uint32_t best_mag = 0;
        for (int i = begin; i < end && i < n; i++) {
            int32_t s = raw[i] >> 11;  // INMP441 有效数据在高位
            int32_t d = s - prev;
            prev = s;
            uint32_t mag = (d < 0) ? (uint32_t)(-(int64_t)d) : (uint32_t)d;
            if (mag > best_mag) {
                best_mag = mag;
                best = d;
            }
        }
        level[x] = best;
    }

    for (int x = 0; x < WAVE_POINTS; x++) {
        int v = level[x] / WAVE_DIFF_DIV;
        if (v > 31) v = 31;
        if (v < -31) v = -31;
        local[x] = (int8_t)v;
    }

    portENTER_CRITICAL(&s_wave_mux);
    memcpy(wave_buf, local, sizeof(local));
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

// 在屏幕上画波形：把相邻点连成连续折线（示波器风格）
static void draw_waveform(void)
{
    int8_t local[WAVE_POINTS];
    portENTER_CRITICAL(&s_wave_mux);
    memcpy(local, wave_buf, sizeof(local));
    portEXIT_CRITICAL(&s_wave_mux);

    u8g2_ClearBuffer(&u8g2);
    const int mid = 32;  // 128x64 屏幕中线
    u8g2_DrawHLine(&u8g2, 0, mid, WAVE_POINTS);  // 中线参考

    for (int x = 1; x < WAVE_POINTS; x++) {
        u8g2_DrawLine(&u8g2, x - 1, mid - local[x - 1], x, mid - local[x]);
    }

    u8g2_SendBuffer(&u8g2);
}

static void display_task(void *arg)
{
    (void)arg;
    while (1) {
        draw_waveform();
        vTaskDelay(pdMS_TO_TICKS(20));  // 约 50fps，可调
    }
}

// ==================== 主函数 ====================
void app_main(void)
{
    ESP_LOGI(TAG, "Starting USB Microphone...");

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
    memset(wave_buf, 0, sizeof(wave_buf));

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

    ESP_LOGI(TAG, "USB Microphone ready. Plug into PC native USB port.");
}
