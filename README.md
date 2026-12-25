# ESP32-S3 USB 麦克风 · OLED 图形波形

基于 ESP-IDF 5.5.6 的 USB UAC 麦克风固件：INMP441 采集 48kHz 音频经 USB 传输到电脑，同时用 128×64 SSD1306 OLED 以「图片掩模 + 声音驱动扩散亮起」的方式显示波形。默认显示 ROG LOGO，可通过 Wi-Fi 内嵌网页更换图形、调整参数与选择扩散效果。

## 硬件接线

| 模块 | 引脚 | ESP32-S3 GPIO |
|---|---|---|
| INMP441 | BCK | GPIO 5 |
| INMP441 | WS / LRCK | GPIO 4 |
| INMP441 | DOUT / DIN | GPIO 6 |
| INMP441 | L/R | GND（左声道） |
| SSD1306 OLED (I2C, 0x3C) | SCL | GPIO 9 |
| SSD1306 OLED (I2C, 0x3C) | SDA | GPIO 8 |

音频为 48kHz / 32bit 槽（INMP441 有效 24bit）单声道，USB 端输出 16bit；I2S 由单一采集任务读取，USB 回调与 OLED 显示通过流缓冲/临界区共享数据，互不争抢 I2S 锁。

## 编译与烧录

需要 ESP-IDF **v5.5.6**（首次编译需联网，组件管理器会拉取 `espressif/usb_device_uac`、`nixy4/u8g2`、`espressif/mdns` 等依赖，并生成 `dependencies.lock`）。

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p <串口> flash monitor
```

分区表使用 `partitions_singleapp_large`（1500KB app，24KB NVS），由仓库根目录的 `sdkconfig.defaults` 固化，新环境首次构建会自动套用，无需手动进 `menuconfig`。自动生成的 `sdkconfig` 被 `.gitignore` 忽略；若本地已有旧 `sdkconfig` 需要重新套用默认值，删除它再执行 `idf.py build`（或 `idf.py set-target esp32s3`）。

烧录后把 USB 线接到 ESP32-S3 的**原生 USB 口**（不是 USB-UART 桥），电脑会识别为 USB 麦克风。

## 首次配网与访问安全

设备不使用开放热点，默认也没有长期暴露的 Wi-Fi：

1. **首次启动**没有路由器凭据，会开启一次性配网热点 `USB-MIC-SETUP`（WPA2-PSK，最多 2 台客户端）。
2. 首次启动会随机生成 10 位口令，打印到串口日志，并**在开机前 8 秒显示在 OLED 上**，写入 NVS 后重启不变。该口令同时是配网热点密码和网页登录密码（用户名 `admin`）。
3. 连上热点后访问 `http://192.168.4.1`，浏览器弹出 Basic Auth 登录框，输入 `admin` + 上述口令。在「Wi-Fi 与访问安全」卡片中扫描/填写家里路由器并点「连接并重启」。
4. 重启后设备仅以 **STA 模式**连接路由器，**不再发射热点**。控制台地址会是：
   - 串口打印的 `STA connected. Web console: http://<IP> or http://usb-mic-logo.local`
   - 开机 8 秒 OLED 显示的路由器名、口令与设备 IP
   - 同一局域网内访问 `http://usb-mic-logo.local`（mDNS 应答，需客户端支持 `.local` 解析；Windows 可能需启用系统 mDNS 功能，或直接用 IP）
   - 路由器 DHCP 客户端列表中的主机名 `usb-mic-logo`

STA 模式下仍可修改控制台口令，或点「忘记路由器 / 重新配网」回到配网热点。所有 HTTP 接口均受 Basic Auth 保护，口令比较为常量时间实现，连续 5 次认证失败锁定 30 秒；响应统一附带 `Cache-Control: no-store`、`X-Content-Type-Options: nosniff`、`X-Frame-Options: DENY`、`Referrer-Policy: no-referrer`。

## 网页控制台功能

- **上传图片**：浏览器 Canvas 将图片按 2:1（屏幕比例 128×64）居中裁切并转换为 80×60 对应的全屏灰度掩模（8192 字节），POST 到设备后存入 NVS，断电不丢。长边超过 1200px 或文件超过 1MB 时先打开裁剪窗口，可拖动蓝框、调整「裁剪范围」滑杆；窗口内可勾选反色。上传时自动识别白底黑图 / 黑底白图极性，把背景归零，只点亮图形部分。
- **反色按钮**：对当前 128×64 掩模逐像素取反并保存到 NVS；「恢复默认 ROG LOGO」会同时清除反色与自定义图形。
- **参数滑杆**：5 项参数调整即保存，7 种扩散效果点击即切换并保存。
- **动画预览**：7 张效果卡片与图形预览画布均为 128×64 像素 1:1 显示，按当前图形和参数实时跑呼吸动画，渲染公式（距离场、增益、8×8 Bayer 有序抖动）与固件一致。

### 参数说明

| 参数 | 默认值 | 范围 | 说明 |
|---|---|---|---|
| `wave_diff_div` | 60 | 10 ~ 255 | 波形灵敏度，越小越灵敏；按当前效果总覆盖行程自适应增益 |
| `dim_level` | 15 | 0 ~ 255 | 静音时图形的基础亮度（抖动占空比） |
| `fill_edge` | 14 | 2 ~ 40 | 亮起前沿的柔和过渡宽度（像素） |
| `attack_percent` | 12 | 1 ~ 50 | 每显示帧（20ms）向目标亮度靠近的比例 |
| `decay_percent` | 3 | 1 ~ 30 | 每显示帧（20ms）安静时回落的比例 |

### 扩散效果

| 编号 | 效果 |
|---|---|
| 0 | 自底部向上亮起（默认） |
| 1 | 自顶部向下亮起 |
| 2 | 从左侧向右扩散 |
| 3 | 从右侧向左扩散 |
| 4 | 从中间向上下两边扩散 |
| 5 | 从中间向左右两边扩散 |
| 6 | 从中心向四周扩散（菱形） |

波形幅度由一阶差分 `|s[i] - s[i-1]|` 提取以抑制稳态环境噪声，再按效果的实际可见行程与总覆盖行程做增益补偿和整数平方根软压缩，使横向与中心扩散在同音量下都能铺满。

## HTTP API

所有接口均需 HTTP Basic Auth（`admin` + 控制台口令）。

| 方法与路径 | 说明 |
|---|---|
| `GET /` | 内嵌控制台网页 |
| `GET /api/config` | 读取当前参数与状态 |
| `POST /api/config` | 更新参数（JSON，严格范围校验，越界返回 400） |
| `GET /api/mask` | 读取当前 128×64 灰度掩模（8192 字节） |
| `POST /api/upload` | 上传新掩模（`application/octet-stream`，8192 字节） |
| `POST /api/reset` | 恢复默认参数与 ROG LOGO |
| `GET /api/wifi/scan` | 扫描周边路由器（仅配网 APSTA 模式） |
| `POST /api/wifi/connect` | 保存路由器凭据并重启进入 STA |
| `POST /api/wifi/forget` | 清除凭据并重启回到配网热点 |
| `POST /api/password` | 修改控制台口令 |

## 文件结构

| 文件 | 职责 |
|---|---|
| `main/mic_oled.c` | I2S 采集、USB UAC 回调、OLED 距离场渲染、开机信息显示 |
| `main/rog_logo.h` | 默认 ROG LOGO 的 80×60 灰度掩模（居中铺入 128×64） |
| `main/oled_config.h/.c` | NVS 参数与自定义掩模持久化、扩散距离/行程计算 |
| `main/wifi_manager.h/.c` | STA 配网、凭据与口令 NVS 存储、mDNS 应答、Basic Auth 校验 |
| `main/web_server.h/.c` | HTTP 服务、鉴权门控、安全响应头、参数校验与全部 API |
| `main/web_page.h` | 内嵌控制台 HTML/CSS/JS（UTF-8 字节转义，无外部文件系统依赖） |
| `sdkconfig.defaults` | 固化分区表 `partitions_singleapp_large` |

## 常见问题

- **找不到设备 IP**：看开机 8 秒 OLED 显示或串口日志；也可在路由器 DHCP 客户端列表找 `usb-mic-logo`。
- **`.local` 打不开**：需客户端支持 mDNS（手机浏览器通常支持，Windows 可启用系统「mDNS」可选功能）；直接用 IP 最稳妥。
- **反复上传后提示设备保存失败**：NVS 分区为 24KB，掩模写入前会先擦除旧键释放空间；若仍报空间不足，可增大 NVS 分区或先恢复默认图形。
- **换机编译后构建失败或分区不符**：确认根目录 `sdkconfig.defaults` 存在；若本地留有旧的 `sdkconfig`，删除后重新 `idf.py build` 即可套用大分区表。NVS 中保存的图形与参数在正确分区表下会保留。
