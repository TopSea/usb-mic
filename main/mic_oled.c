#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "u8g2.h"
#include "esp_log.h"
#include "usb_device_uac.h"

// ==================== 配置区 ====================
#define I2C_MASTER_SCL_IO           GPIO_NUM_9
#define I2C_MASTER_SDA_IO           GPIO_NUM_8
#define I2C_MASTER_NUM              I2C_NUM_0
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

#define I2S_SAMPLE_RATE             48000
#define WAVE_POINTS                 128      // 屏幕宽度，每个 x 一个采样点
#define MIC_BUF_SAMPLES             512      // 每次读取的样本数

i2c_master_bus_handle_t i2c_bus = NULL;
i2c_master_dev_handle_t i2c_dev = NULL;
static i2s_chan_handle_t rx_handle = NULL;   // 新增：I2S RX 通道句柄

// 根据 10ms 间隔计算每次读取的字节数 (48kHz * 16bit * 1ch * 10ms / 1000)
#define MIC_INTERVAL_MS 10
#define USB_CHUNK_SIZE  (SAMPLE_RATE / 1000 * MIC_INTERVAL_MS * (USB_BITS / 8)) // 960 bytes

static int32_t i2s_raw_buf[USB_CHUNK_SIZE / 2]; // 32位原始数据缓冲区

u8g2_t u8g2;
static const char *TAG = "MIC_WAVE";

// 波形缓存：每个屏幕 x 对应一个归一化幅度（0~31）
static uint8_t wave_buf[WAVE_POINTS];
static int32_t mic_samples[MIC_BUF_SAMPLES];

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
    switch (msg) {
        case U8X8_MSG_GPIO_AND_DELAY_INIT:
            break;
        case U8X8_MSG_DELAY_MILLI:
            vTaskDelay(pdMS_TO_TICKS(arg_int));
            break;
        case U8X8_MSG_DELAY_10MICRO:
            vTaskDelay(pdMS_TO_TICKS(0.01 * arg_int));
            break;
        case U8X8_MSG_DELAY_100NANO:
            vTaskDelay(pdMS_TO_TICKS(0.0001));
            break;
        default:
            return 0;
    }
    return 1;
}

uint8_t u8x8_byte_esp32_i2c(u8x8_t *u8x8, uint8_t msg, uint8_t arg_int, void *arg_ptr)
{
    static uint8_t buffer[32];
    static uint8_t buf_idx;
    uint8_t *data;

    switch (msg) {
        case U8X8_MSG_BYTE_SEND:
            data = (uint8_t *)arg_ptr;
            while (arg_int > 0) {
                buffer[buf_idx++] = *data;
                data++;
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
            i2c_master_transmit(i2c_dev, buffer, buf_idx, 1000 / portTICK_PERIOD_MS);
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
 * 当 USB 主机请求音频数据时，此函数会被调用。
 */
static esp_err_t uac_input_cb(uint8_t *buf, size_t len, size_t *bytes_read, void *cb_ctx)
{
    size_t i2s_bytes_read = 0;
    esp_err_t ret = i2s_channel_read(rx_handle, i2s_raw_buf, len * 2,
                                     &i2s_bytes_read, portMAX_DELAY);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S Read Error");
        *bytes_read = 0;
        return ESP_FAIL;
    }

    int16_t *usb_buf = (int16_t *)buf;
    int samples = i2s_bytes_read / 4;

    for (int i = 0; i < samples; i++) {
        usb_buf[i] = (int16_t)(i2s_raw_buf[i] >> 16);
    }

    *bytes_read = samples * (USB_BITS / 8);
    return ESP_OK;
}

// 读取一次音频，把幅度归一化后写入 wave_buf（覆盖最旧的点）
void update_wave_buffer(void)
{
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(rx_handle, mic_samples,
                                     sizeof(mic_samples), &bytes_read,
                                     100 / portTICK_PERIOD_MS);
    if (err != ESP_OK || bytes_read == 0) {
        return;
    }

    int n = bytes_read / sizeof(int32_t);
    if (n < WAVE_POINTS) {
        return;
    }

    // 把 n 个样本降采样成 WAVE_POINTS 个点
    int step = n / WAVE_POINTS;
    if (step < 1) step = 1;

    for (int x = 0; x < WAVE_POINTS; x++) {
        int32_t peak = 0;
        for (int k = 0; k < step; k++) {
            int idx = x * step + k;
            if (idx >= n) break;
            int32_t s = mic_samples[idx] >> 11;  // INMP441 有效数据在高位
            if (s < 0) s = -s;
            if (s > peak) peak = s;
        }

        // 映射到 0~31 像素高度，系数按环境噪声调整
        int h = peak / 2000;
        h -= 2;
        if (h > 31) h = 31;
        if (h < 0) h = 0;
        wave_buf[x] = (uint8_t)h;
    }
}

// 在屏幕上画波形：以屏幕中线为基准，上下对称画柱状/折线
void draw_waveform(void)
{
    u8g2_ClearBuffer(&u8g2);
    const int mid = 32;  // 128x64 屏幕中线

    // 每个 x 画一条竖线，高度由 wave_buf 决定，上下对称
    for (int x = 0; x < WAVE_POINTS; x++) {
        int h = wave_buf[x] / 2;
        if (h > 0) {
            u8g2_DrawVLine(&u8g2, x, mid - h, h * 2 + 1);
        }
    }

    u8g2_SendBuffer(&u8g2);
}

// ==================== 主函数 ====================
void app_main(void)
{
    ESP_LOGI(TAG, "Starting USB Microphone...");

    // 配置 I2S（新版 API）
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
    // 配置并初始化 USB UAC
    uac_device_config_t uac_config = {
        .input_cb = uac_input_cb,
        .output_cb = NULL,
        .cb_ctx = NULL,
    };

    ESP_ERROR_CHECK(uac_device_init(&uac_config));
    ESP_LOGI(TAG, "USB Microphone ready. Plug into PC native USB port.");
   
    ESP_ERROR_CHECK(i2c_master_init());

    u8g2_display_init(&u8g2);

    memset(wave_buf, 0, sizeof(wave_buf));

    while (1) {
        update_wave_buffer();
        draw_waveform();
        vTaskDelay(pdMS_TO_TICKS(20));  // 约 50fps，可调
    }
}