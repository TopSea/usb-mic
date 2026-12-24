#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s.h"
#include "esp_log.h"
#include "usb_device_uac.h"
#include "driver/gpio.h"

static const char *TAG = "USB_MIC";

// ================= I2S 引脚配置 (请根据你的实际接线修改) =================
#define I2S_BCK_PIN     GPIO_NUM_5
#define I2S_WS_PIN      GPIO_NUM_4
#define I2S_DIN_PIN     GPIO_NUM_6
#define I2S_PORT        I2S_NUM_0

// ================= 音频参数 =================
#define SAMPLE_RATE     48000
#define I2S_BITS        32      // INMP441 输出 24位数据，通常存放在32位槽中
#define USB_BITS        16      // USB 麦克风输出 16位

// 根据 10ms 间隔计算每次读取的字节数 (48kHz * 16bit * 1ch * 10ms / 1000)
#define MIC_INTERVAL_MS 10
#define USB_CHUNK_SIZE  (SAMPLE_RATE / 1000 * MIC_INTERVAL_MS * (USB_BITS / 8)) // 960 bytes

static int32_t i2s_raw_buf[USB_CHUNK_SIZE / 2]; // 32位原始数据缓冲区

/**
 * @brief USB 麦克风输入回调函数
 * 当 USB 主机请求音频数据时，此函数会被调用。
 */
static esp_err_t uac_input_cb(uint8_t *buf, size_t len, size_t *bytes_read, void *cb_ctx)
{
    size_t i2s_bytes_read = 0;
    // 从 I2S 读取原始数据。注意：要读取的字节数需要乘以 2（因为 I2S 是 32位/样本，而 USB 是 16位/样本）
    esp_err_t ret = i2s_read(I2S_PORT, i2s_raw_buf, len * 2, &i2s_bytes_read, portMAX_DELAY);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S Read Error");
        *bytes_read = 0;
        return ESP_FAIL;
    }

    // 数据格式转换：INMP441 的 24位数据在 32位容器中通常左对齐（高位有效）
    // 我们需要提取高 16 位，并存入 USB 的 16位缓冲区
    int16_t *usb_buf = (int16_t *)buf;
    int samples = i2s_bytes_read / 4; // 32位样本数
    
    for (int i = 0; i < samples; i++) {
        // 右移 16 位，丢弃低 16 位（包含噪声和无效位），保留高 16 位作为有效 PCM
        // 具体的移位量可能因 INMP441 模块的时序略有不同，如果声音极小或全是杂音，可尝试调整移位量
        usb_buf[i] = (int16_t)(i2s_raw_buf[i] >> 16);
    }

    *bytes_read = samples * (USB_BITS / 8);
    return ESP_OK;
}

void app_main(void)
{
    ESP_LOGI(TAG, "Starting USB Microphone...");

    // 1. 配置 I2S
    i2s_config_t i2s_config = {
        .mode = I2S_MODE_MASTER | I2S_MODE_RX,
        .sample_rate = SAMPLE_RATE,
        .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
        .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT, // INMP441 L/R 接地选择左声道
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 8,
        .dma_buf_len = 64,
        .use_apll = false,
    };
    
    i2s_pin_config_t pin_config = {
        .bck_io_num = I2S_BCK_PIN,
        .ws_io_num = I2S_WS_PIN,
        .data_out_num = I2S_PIN_NO_CHANGE,
        .data_in_num = I2S_DIN_PIN,
    };

    ESP_ERROR_CHECK(i2s_driver_install(I2S_PORT, &i2s_config, 0, NULL));
    ESP_ERROR_CHECK(i2s_set_pin(I2S_PORT, &pin_config));
    ESP_ERROR_CHECK(i2s_zero_dma_buffer(I2S_PORT));

    // 2. 配置并初始化 USB UAC
    uac_device_config_t uac_config = {
        .input_cb = uac_input_cb, // 绑定麦克风回调
        .output_cb = NULL,        // 不需要扬声器
        .cb_ctx = NULL,
    };

    ESP_ERROR_CHECK(uac_device_init(&uac_config));
    
    ESP_LOGI(TAG, "USB Microphone ready. Plug into PC native USB port.");
}