/*
 * wifi_sta.h —— WiFi STA 状态机 + UDP 8083 发现广播（S3）
 *
 * 行为与 Arduino 版一致：
 *   - 凭据只用 board_pins.h 的编译期常量（2026-11-26 起不读 NVS，也不写 NVS）
 *   - 永不放弃：前 3 次 20 s 重试，之后 30 s 一次，stage 保持 1（不进入 5）
 *   - 连上后向 255.255.255.255 与子网广播地址各发一份 19 B 发现报文（UDP 8083）
 */
#ifndef JIANGLING_VEDIO_IDF_WIFI_STA_H
#define JIANGLING_VEDIO_IDF_WIFI_STA_H

#include <stdbool.h>
#include <stdint.h>

/** 建 netif / 事件循环 / WiFi，用编译期常量凭据开始连接；必须在 HTTP 服务之前调用 */
void wifi_boot(void);

/** 状态机 tick（建议 20~50 ms 调一次）：返回 true 表示「端点变了」（刚连上或刚掉线） */
bool wifi_update(uint32_t now_ms);

/** 取当前 IPv4（stage==3 时有效） */
bool wifi_get_ip(uint8_t out[4]);

/** 当前 RSSI（dBm）；未连上返回 0x7F（与 0xF3 的未知值一致） */
int8_t wifi_rssi(void);

/** 主板 0xF0 下发新凭据：只改 RAM 并立即重连（不写 NVS，重启回常量）。ssid_len 必须 1~32 */
void wifi_apply_credentials(const char *ssid, uint8_t ssid_len, const char *pass, uint8_t pass_len);

/** 建立发现广播 socket（需在 WiFi 初始化之后） */
void discovery_start(void);

/** 发现广播 tick：连上后 3 帧突发（200 ms 间隔），之后每 2 s 一帧 */
void discovery_tick(uint32_t now_ms);

/** 端点变化时调用：立即补发 3 帧突发，别让 App 等满 2 s */
void discovery_burst(void);

#endif  // JIANGLING_VEDIO_IDF_WIFI_STA_H
