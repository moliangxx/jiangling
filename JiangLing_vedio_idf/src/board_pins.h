/*
 * board_pins.h —— 副板引脚与链路参数（唯一改引脚的地方）
 *
 * 本文件是副板唯一的引脚定义文件（原 Arduino 版 ../JiangLing_vedio 已于 2026-11-26 删除）；
 *
 * 与主板的连接（见 05-接线文档 §2.14）：
 *   副板 GPIO1 (TX) → 主板 GPIO20
 *   副板 GPIO2 (RX) ← 主板 GPIO19
 *   另需共地，5 V 从 DC93512 OUT1 取。
 */
#ifndef JIANGLING_VEDIO_BOARD_PINS_H
#define JIANGLING_VEDIO_BOARD_PINS_H

// ==================== 板间 UART ====================
#define PEER_UART_TX 1
#define PEER_UART_RX 2
#define PEER_UART_BAUD 921600

// ==================== OV3660（DVP）====================
// 实测（2026-11 实机）：esp_camera 自检 PID = 0x3660，确认芯片是 OV3660；
// 模组丝印印的「OV2640」与实物不符，以 PID 为准。下列 DVP 引脚族已实测可用。
// PWDN / RESET 在该板上未引出，用 -1 表示不控制。
#define CAM_PIN_PWDN -1
#define CAM_PIN_RESET -1
#define CAM_PIN_XCLK 15
#define CAM_PIN_SIOD 4
#define CAM_PIN_SIOC 5
#define CAM_PIN_D7 16
#define CAM_PIN_D6 17
#define CAM_PIN_D5 18
#define CAM_PIN_D4 12
#define CAM_PIN_D3 10
#define CAM_PIN_D2 8
#define CAM_PIN_D1 9
#define CAM_PIN_D0 11
#define CAM_PIN_VSYNC 6
#define CAM_PIN_HREF 7
#define CAM_PIN_PCLK 13

// ==================== 视频参数 ====================
#define VIDEO_PORT 81

// ------------------------------------------------------------
// 视频档位开关
//   0 = 高清档（默认）：640×480 / 15 fps / q12
//   1 = 省流档        ：320×240 / 15 fps / q12
//
// 为什么默认 VGA：真机反馈 QVGA「很流畅但很糊」，说明链路带宽与编码算力都有余量，
// 优先补清晰度而不是帧率。不做「静置 VGA / 运动降 QVGA」的动态档位，因为每次
// 切 FRAMESIZE 都要重配传感器（约 200~400 ms 黑屏 + AE/AWB 重新收敛），
// 画面会抖一下，而运动检测要到 S7 才有；等 [VISION] 实测数字出来再评估。
//
// 若串口 [STAT] 出现 fps < 12 或 avgLen > 45 KB，把本开关改成 1（或只把 VGA 帧率降到 12）。
// 改完必须重刷副板固件。待 [VISION] 实测数字校准。
// ------------------------------------------------------------
#define VIDEO_PROFILE_OPTIMIZED 0

#if VIDEO_PROFILE_OPTIMIZED
#define VIDEO_FRAME_SIZE FRAMESIZE_QVGA  // 320x240
#define VIDEO_JPEG_QUALITY 12            // 0~63，越小越清晰
#define VIDEO_TARGET_FPS 15
#else
// 2026-11-27：保持 VGA（画面不能再降），质量由 12 提到 8，帧率降到 12 fps。
// 估算带宽：VGA q8 单帧约 35~55 KB，12 fps ≈ 3.4~5.3 Mbps；热点内余量足够。
// 若串口 [STAT] 出现 fps 明显低于 10 或 avgLen > 70 KB，把质量回调到 10 或帧率降到 10。
#define VIDEO_FRAME_SIZE FRAMESIZE_VGA   // 640x480
#define VIDEO_JPEG_QUALITY 8             // 0~63，越小越清晰
#define VIDEO_TARGET_FPS 12
#endif

// ==================== WiFi（与主板同一套默认热点）====================
#ifndef WIFI_SSID
#define WIFI_SSID "jianglingApp"
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD "31957172"
#endif

#endif  // JIANGLING_VEDIO_BOARD_PINS_H
