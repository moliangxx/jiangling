/*
 * peer_link.c —— 板间 UART（S3 心跳/端点 + S4 拍照链路）
 *
 * 帧格式与 Arduino 版逐字节一致：`AA | SEQ | TYPE | LEN | PAYLOAD | CRC8`，
 * CRC8 覆盖 SEQ~PAYLOAD（不含帧头 0xAA），UART1 TX=GPIO1 / RX=GPIO2 @ 921600。
 * 副板只发 0xF2/0xF3/0xF4，不发 0xF1（总览 §3.6.3）。
 */
#include "peer_link.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/uart.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "app_state.h"
#include "board_pins.h"
#include "camera_http.h"
#include "wifi_sta.h"

static const char *TAG = "[PEER]";

#define PEER_HEAD 0xAA
#define PEER_WIFI_CFG 0xF0
#define PEER_CMD 0xF1
#define PEER_ACK 0xF2
#define PEER_STATE 0xF3
#define PEER_IP 0xF4
#define PEER_TIME 0xF5
#define PEER_HW 0xF6  // 2026-11-26：运行时硬件容量（Flash/PSRAM 实测，u16 MB）
#define PEER_LOG 0xF7  // 2026-11-27：副板文本日志（[level][module][UTF-8]），主板转 LOG 帧
#define PEER_MAX_PAYLOAD 97

#define ENDPOINT_PERIOD_MS 5000

// 副板转发的命令字（总览 §3.6.4：0xCC 拍照、0xE0 急停）
#define CMD_PHOTO_CAPTURE 0xCC
#define CMD_STOP 0xE0

static const uart_port_t k_uart = UART_NUM_1;

static SemaphoreHandle_t s_tx_lock = NULL;
static uint8_t s_rx_buf[5 + PEER_MAX_PAYLOAD];
static uint8_t s_rx_len = 0;

static uint16_t clamp_kb(size_t bytes) {
    const size_t kb = bytes / 1024;
    return kb >= 0xFFFE ? 0xFFFE : (uint16_t)kb;
}

static void send_frame(uint8_t type, uint8_t seq, const uint8_t *payload, uint8_t len) {
    if (len > PEER_MAX_PAYLOAD) {
        return;
    }
    uint8_t frame[5 + PEER_MAX_PAYLOAD];
    frame[0] = PEER_HEAD;
    frame[1] = seq;
    frame[2] = type;
    frame[3] = len;
    if (len > 0) {
        memcpy(frame + 4, payload, len);
    }
    frame[4 + len] = jl_crc8(frame + 1, (uint8_t)(3 + len));
    // 两个任务都可能发帧（net_task 发 0xF4、peer_task 发 0xF3/0xF2），加锁避免字节交错
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    uart_write_bytes(k_uart, (const char *)frame, (size_t)(5 + len));
    xSemaphoreGive(s_tx_lock);
}

// 前向声明：peer_send_log 复用自动帧出口（定义在下方）。
static void send_frame_auto(uint8_t type, const uint8_t *payload, uint8_t len);

// 副板文本日志转发（2026-11-27）：实机外接电源、看不到串口，把 [STAT]/拍照结果
// 经 0xF7 送到主板，再由主板变成 LOG 文本帧给 App。
// level：0=D 1=E 2=W 3=I；module 固定 10（LOG_MOD_TEXT）；文本按 UTF-8 边界截断到 95 B。
void peer_send_log(uint8_t level, const char *utf8) {
    if (utf8 == NULL || utf8[0] == '\0') {
        return;
    }
    uint8_t payload[PEER_MAX_PAYLOAD];
    payload[0] = level & 0x03;
    payload[1] = 10;  // LOG_MOD_TEXT
    size_t n = strlen(utf8);
    const size_t kMax = PEER_MAX_PAYLOAD - 2;
    if (n > kMax) {
        n = kMax;
        // 不要把 UTF-8 多字节字符截成半个：回退到字符边界。
        while (n > 0 && ((uint8_t)utf8[n] & 0xC0) == 0x80) {
            --n;
        }
    }
    memcpy(payload + 2, utf8, n);
    send_frame_auto(PEER_LOG, payload, (uint8_t)(2 + n));
}

// 副板主动发的自动帧（0xF3 心跳 / 0xF4 端点 / 0xF6 容量 / 0xF7 文本）的 SEQ 字段固定填 0。
// 依据（2026-11-26 核查）：主板 `PeerLink::handleFrame()` 只按 TYPE/LEN/PAYLOAD 解析，
// `parseBuffer()` 虽然会校验 CRC（含 SEQ），但从不读取、不比较 SEQ，也不做去重或乱序判断。
// 因此副板本地自增计数器对板间链路没有任何实际作用，这里不再维护 `s_seq`。
// 注意：命令回执（0xF2）与拍照去重用的是“主板下发帧的 SEQ”，见 reply_cmd() / handle_photo()，
// 那是另一回事，仍然保留原样回显。
static void send_frame_auto(uint8_t type, const uint8_t *payload, uint8_t len) {
    send_frame(type, 0, payload, len);
}

// 0xF3 LEN=10：[stage][wifiState][flags][rssi] + PSRAM/堆剩余/堆总量（u16 大端 KB）
void peer_send_state(void) {
    uint8_t payload[10] = {0};
    payload[0] = g_app.stage;
    payload[1] = (g_app.stage == 3) ? 1 : 0;  // 与主板 WifiStateValue 对齐：1 = LAN only

    const bool ip_valid = (g_app.ip[0] | g_app.ip[1] | g_app.ip[2] | g_app.ip[3]) != 0;
    const bool ready = g_app.camera_ready && g_app.stage == 3 && ip_valid;
    uint8_t flags = 0;
    if (g_app.camera_ready) {
        flags |= 1 << 0;
    }
    if (g_app.streaming) {
        flags |= 1 << 1;
    }
    if (ready) {
        flags |= 1 << 2;  // bit2 READY：摄像头 + WiFi + 端点都已就绪
    }
    payload[2] = flags;
    payload[3] = (g_app.stage == 3) ? (uint8_t)wifi_rssi() : 0x7F;

    // 内存口径：PSRAM 剩余 / 内部堆剩余 / 内部堆总量，KB；
    // 无 PSRAM 用 0xFFFF，其余饱和度上限 0xFFFE（0xFFFF 保留给无效）。
    const size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    const uint16_t psram_kb =
        psram_total == 0 ? 0xFFFF : clamp_kb(heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    const uint16_t heap_free_kb = clamp_kb(heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    const uint16_t heap_total_kb = clamp_kb(heap_caps_get_total_size(MALLOC_CAP_INTERNAL));
    payload[4] = (uint8_t)(psram_kb >> 8);
    payload[5] = (uint8_t)(psram_kb & 0xFF);
    payload[6] = (uint8_t)(heap_free_kb >> 8);
    payload[7] = (uint8_t)(heap_free_kb & 0xFF);
    payload[8] = (uint8_t)(heap_total_kb >> 8);
    payload[9] = (uint8_t)(heap_total_kb & 0xFF);

    send_frame_auto(PEER_STATE, payload, sizeof(payload));
}

// 0xF6 LEN=4：副板运行时实测硬件容量，MB，u16 大端（2026-11-26）
// [0~1] Flash 实际容量（esp_flash_get_size）/ [2~3] PSRAM 实际容量（SPIRAM 堆总量）
// 不读 sdkconfig、不写死常量；主板收到后随 0x92 转发给 App。
void peer_send_hw(void) {
    uint32_t flash_bytes = 0;
    if (esp_flash_get_size(NULL, &flash_bytes) != ESP_OK) {
        flash_bytes = 0;
    }
    const size_t psram_bytes = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    const uint16_t flash_mb = (uint16_t)(flash_bytes / (1024u * 1024u));
    const uint16_t psram_mb = (uint16_t)(psram_bytes / (1024u * 1024u));

    uint8_t payload[4];
    payload[0] = (uint8_t)(flash_mb >> 8);
    payload[1] = (uint8_t)(flash_mb & 0xFF);
    payload[2] = (uint8_t)(psram_mb >> 8);
    payload[3] = (uint8_t)(psram_mb & 0xFF);
    send_frame_auto(PEER_HW, payload, sizeof(payload));
}

// 0xF4 LEN=6：ipv4 + 视频端口（u16 大端）；每 5 s 幂等重发
void peer_send_endpoint(void) {
    if (g_app.stage != 3) {
        return;
    }
    uint8_t payload[6];
    for (uint8_t i = 0; i < 4; ++i) {
        payload[i] = g_app.ip[i];
    }
    payload[4] = (uint8_t)(VIDEO_PORT >> 8);
    payload[5] = (uint8_t)(VIDEO_PORT & 0xFF);
    send_frame_auto(PEER_IP, payload, sizeof(payload));
}

// 命令回执：把主板下发帧（0xF0/0xF1）的 SEQ 原样回显到 0xF2，供主板按 (SEQ, cmdType) 对账。
// 这是“回执匹配”用途，必须保留；与上面自动帧固定填 0 的 SEQ 不是同一回事。
// 现状（2026-11-27 更新）：主板已实现 0xF1 拍照下发与 0xF2 回执匹配，
// 本函数回显的 SEQ 已真正参与主板的 (SEQ, cmdType) 对账。
static void reply_cmd(uint8_t cmd, uint8_t status, uint8_t seq) {
    uint8_t ack[2] = {cmd, status};
    send_frame(PEER_ACK, seq, ack, sizeof(ack));
}

// 0xCC 拍照：0xF2 LEN=18，布局见 命令.md「副板 → 主板的结果帧」，
// 与主板下发的快门命令用同一个板间 SEQ 对应（原样回显，不自增）
static bool s_has_photo_ack = false;
static uint8_t s_last_photo_seq = 0;
static uint8_t s_last_photo_ack[18];

static void handle_photo(uint8_t seq) {
    // 主板 200 ms 重传时副板可能还在抓拍（UART 帧排在缓冲里），同一 SEQ 直接重发缓存结果，
    // 否则会连拍好几张
    if (s_has_photo_ack && seq == s_last_photo_seq) {
        ESP_LOGW(TAG, "duplicate photo seq=%u, resend ack", seq);
        send_frame(PEER_ACK, seq, s_last_photo_ack, sizeof(s_last_photo_ack));
        return;
    }

    camera_pause_stream(2000);  // 拍照瞬间暂停推流，拍完最多 2 s 自动恢复

    jl_photo_meta_t meta = {0};
    const uint8_t err = camera_capture_photo(&meta);

    uint8_t ack[18] = {0};
    ack[0] = CMD_PHOTO_CAPTURE;
    ack[1] = (err == JL_PHOTO_OK) ? 3 : 5;
    ack[2] = err;
    if (err == JL_PHOTO_OK) {
        ack[3] = (uint8_t)(meta.photo_id >> 24);
        ack[4] = (uint8_t)(meta.photo_id >> 16);
        ack[5] = (uint8_t)(meta.photo_id >> 8);
        ack[6] = (uint8_t)(meta.photo_id);
        ack[7] = (uint8_t)(meta.bytes >> 24);
        ack[8] = (uint8_t)(meta.bytes >> 16);
        ack[9] = (uint8_t)(meta.bytes >> 8);
        ack[10] = (uint8_t)(meta.bytes);
        ack[11] = (uint8_t)(meta.width >> 8);
        ack[12] = (uint8_t)(meta.width);
        ack[13] = (uint8_t)(meta.height >> 8);
        ack[14] = (uint8_t)(meta.height);
        ack[15] = (uint8_t)(meta.capture_ms >> 8);
        ack[16] = (uint8_t)(meta.capture_ms);
        ack[17] = 0;  // 保留
    }
    // 缓存本次结果：同一 SEQ 的重传只重发这一帧，不再抓拍
    memcpy(s_last_photo_ack, ack, sizeof(ack));
    s_last_photo_seq = seq;
    s_has_photo_ack = true;
    send_frame(PEER_ACK, seq, ack, sizeof(ack));

    // 2026-11-27：拍照结果同时以文本日志送主板 → App（实机外接电源、看不到串口）。
    char logbuf[96];
    if (err == JL_PHOTO_OK) {
        snprintf(logbuf, sizeof(logbuf), "拍照成功 id=%u %ux%u %uB %ums",
                 (unsigned)meta.photo_id, (unsigned)meta.width, (unsigned)meta.height,
                 (unsigned)meta.bytes, (unsigned)meta.capture_ms);
        peer_send_log(3, logbuf);  // I
    } else {
        snprintf(logbuf, sizeof(logbuf), "拍照失败 err=%u seq=%u", (unsigned)err,
                 (unsigned)seq);
        peer_send_log(1, logbuf);  // E
    }
}

static void handle_frame(uint8_t type, uint8_t seq, const uint8_t *payload, uint8_t len) {
    switch (type) {
        case PEER_WIFI_CFG: {
            // 布局同 0xC5：[ssidLen][SSID][密码...]，只改 RAM 并重连；不写 NVS，重启回 board_pins.h 常量
            if (len < 2) {
                return;
            }
            const uint8_t ssid_len = payload[0];
            if (ssid_len == 0 || ssid_len > 32 || (uint8_t)(1 + ssid_len) > len) {
                return;
            }
            const char *ssid = (const char *)(payload + 1);
            const char *pass = (const char *)(payload + 1 + ssid_len);
            const uint8_t pass_len = (uint8_t)(len - 1 - ssid_len);
            ESP_LOGI(TAG, "wifi cfg: ssid=%.*s", (int)ssid_len, ssid);
            wifi_apply_credentials(ssid, ssid_len, pass_len > 0 ? pass : NULL, pass_len);
            reply_cmd(type, 3, seq);
            break;
        }
        case PEER_CMD: {
            // 转发命令：0xCC 拍照、0xE0 急停；其余统一回 6（CANNOT）
            if (len < 1) {
                return;
            }
            const uint8_t cmd = payload[0];
            if (cmd == CMD_PHOTO_CAPTURE) {
                handle_photo(seq);
            } else if (cmd == CMD_STOP) {
                camera_pause_stream(1500);  // 副板侧停视频推流（云台在主板上）
                reply_cmd(cmd, 3, seq);
            } else {
                ESP_LOGW(TAG, "cmd 0x%02X not supported", cmd);
                reply_cmd(cmd, 6, seq);
            }
            break;
        }
        case PEER_TIME: {
            // 0xF5 可选后置，只用于日志对齐；副板无 RTC，不参与业务
            if (len >= 4) {
                const uint32_t uptime = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                                        ((uint32_t)payload[2] << 8) | (uint32_t)payload[3];
                ESP_LOGI(TAG, "time sync: main uptime=%u ms, local=%u ms", (unsigned)uptime,
                         (unsigned)jl_millis());
            }
            break;
        }
        default:
            break;
    }
}

// 逐字节收 + 丢字节重扫 AA + LEN>97 丢弃 + CRC 校验，与 Arduino 版 pollPeerUart 等价
static void poll_rx(void) {
    while (s_rx_len >= 5) {
        if (s_rx_buf[0] != PEER_HEAD) {
            uint8_t drop = 1;
            while (drop < s_rx_len && s_rx_buf[drop] != PEER_HEAD) {
                ++drop;
            }
            memmove(s_rx_buf, s_rx_buf + drop, (size_t)(s_rx_len - drop));
            s_rx_len = (uint8_t)(s_rx_len - drop);
            continue;
        }
        const uint8_t len = s_rx_buf[3];
        const uint8_t total = (uint8_t)(5 + len);
        if (len > PEER_MAX_PAYLOAD) {
            memmove(s_rx_buf, s_rx_buf + 1, (size_t)(s_rx_len - 1));
            --s_rx_len;
            continue;
        }
        if (s_rx_len < total) {
            return;
        }
        if (jl_crc8(s_rx_buf + 1, (uint8_t)(3 + len)) == s_rx_buf[4 + len]) {
            handle_frame(s_rx_buf[2], s_rx_buf[1], s_rx_buf + 4, len);
            memmove(s_rx_buf, s_rx_buf + total, (size_t)(s_rx_len - total));
            s_rx_len = (uint8_t)(s_rx_len - total);
        } else {
            // CRC 错：只丢 1 字节重扫，避免把紧随其后的合法帧一起丢掉
            memmove(s_rx_buf, s_rx_buf + 1, (size_t)(s_rx_len - 1));
            --s_rx_len;
        }
    }
}

void peer_boot(void) {
    if (s_tx_lock == NULL) {
        s_tx_lock = xSemaphoreCreateMutex();
    }
    const uart_config_t cfg = {
        .baud_rate = PEER_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(k_uart, 4096, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(k_uart, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(k_uart, PEER_UART_TX, PEER_UART_RX, UART_PIN_NO_CHANGE,
                                 UART_PIN_NO_CHANGE));
    ESP_LOGI(TAG, "uart%d: TX=GPIO%d RX=GPIO%d @ %d 8N1", (int)k_uart, PEER_UART_TX, PEER_UART_RX,
             PEER_UART_BAUD);
}

void peer_task(void *arg) {
    (void)arg;
    uint8_t chunk[128];

    // 心跳不在这里发：拍照会阻塞本任务 1~2 s，而主板 600 ms 无 0xF3 就判离线，
    // 心跳由 net_task（纯调度，不阻塞）负责，见 main.c
    for (;;) {
        const int n = uart_read_bytes(k_uart, chunk, sizeof(chunk), pdMS_TO_TICKS(50));
        for (int i = 0; i < n; ++i) {
            if (s_rx_len >= sizeof(s_rx_buf)) {
                memmove(s_rx_buf, s_rx_buf + 1, sizeof(s_rx_buf) - 1);
                --s_rx_len;
            }
            s_rx_buf[s_rx_len++] = chunk[i];
        }
        if (n > 0) {
            poll_rx();
        }
    }
}
