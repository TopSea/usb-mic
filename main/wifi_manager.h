#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_wifi_types.h"

// 首次配网热点（WPA2-PSK，密码与控制台口令相同，见串口输出）
#define WIFI_AP_SSID        "USB-MIC-SETUP"
#define WIFI_CONSOLE_USER   "admin"
#define WIFI_HOSTNAME       "usb-mic-logo"
#define WIFI_PASS_MIN       8
#define WIFI_PASS_MAX       32

void wifi_manager_start(void);
bool wifi_manager_is_ap_mode(void);
void wifi_manager_get_ip(char *buf, size_t len);
const char *wifi_manager_get_ssid(void);
const char *wifi_manager_get_console_password(void);

// HTTP Basic Auth 校验（含常量时间比较与失败限速）
bool wifi_manager_auth_ok(const char *auth_header);

// 扫描周边路由器（需处于配网 APSTA 模式）
esp_err_t wifi_manager_scan(wifi_ap_record_t *out, uint16_t *count);

// 保存路由器凭据并安排重启进入 STA；或清除凭据重启进入配网 AP
esp_err_t wifi_manager_connect(const char *ssid, const char *pass);
esp_err_t wifi_manager_forget(void);
esp_err_t wifi_manager_set_password(const char *current, const char *new_pass);

#endif // WIFI_MANAGER_H
