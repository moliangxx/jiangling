/*
 * JiangLing_vedio_idf —— 副板正式固件（S2/S3/S4）
 *
 * 行为与已删除的 Arduino 版（2026-11-26 前在 ../JiangLing_vedio）等价：
 *   1. 摄像头出 JPEG，HTTP :81 提供 /stream（MJPEG）、/jpg（单帧）、/photo/<id>（拍照）；
 *   2. WiFi STA 状态机 + UDP 8083 发现广播（19 B 定长报文）；
 *   3. 板间 UART：0xF3 心跳 200 ms、0xF4 端点 5 s、0xF0 换凭据、0xF1 转发 0xCC/0xE0。
 *
 * 分辨率与帧率默认 VGA 640x480 / 15 fps（真机反馈 QVGA 偏糊），
 * 档位在 board_pins.h 的 VIDEO_PROFILE_OPTIMIZED 切换；**待 [VISION] 实测数字校准**。
 *
 * 迁移清单见 index/项目策略/AI与网络方案/10-副板ESP-IDF迁移清单.md §5。
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "nvs_flash.h"

#include "app_state.h"
#include "camera_http.h"
#include "peer_link.h"
#include "wifi_sta.h"

static const char *TAG = "[BOOT]";

// 期望值（N16R8）：16 MB Flash、8 MB PSRAM、app0 4 MiB、model 8 MiB
#define EXPECT_FLASH_BYTES (16u * 1024u * 1024u)
#define EXPECT_PSRAM_BYTES (8u * 1024u * 1024u)
#define EXPECT_APP_BYTES (4u * 1024u * 1024u)
#define EXPECT_MODEL_BYTES (8u * 1024u * 1024u)
#define MODEL_PART_SUBTYPE 0x40

// ==================== 开机自检（S1 验收项，保留为启动日志）====================

static void boot_self_test(void) {
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    ESP_LOGI(TAG, "chip=%s rev v%u.%u cores=%u  idf=v%d.%d.%d", CONFIG_IDF_TARGET,
             chip.revision / 100, chip.revision % 100, chip.cores, ESP_IDF_VERSION_MAJOR,
             ESP_IDF_VERSION_MINOR, ESP_IDF_VERSION_PATCH);
    ESP_LOGI(TAG, "sta mac=%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4],
             mac[5]);

    uint32_t flash_size = 0;
    esp_flash_get_size(NULL, &flash_size);
    ESP_LOGI(TAG, "flash=%u KB%s", (unsigned)(flash_size / 1024),
             flash_size == EXPECT_FLASH_BYTES ? " (ok)" : " (unexpected)");

    const size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "psram=%u KB%s", (unsigned)(psram_total / 1024),
             psram_total >= (EXPECT_PSRAM_BYTES * 15 / 16) ? " (ok)" : " (missing/small)");

    const esp_partition_t *app =
        esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    const esp_partition_t *model = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)MODEL_PART_SUBTYPE, "model");
    ESP_LOGI(TAG, "part app0=%u KB%s  model=%u KB%s",
             app ? (unsigned)(app->size / 1024) : 0u,
             (app && app->size == EXPECT_APP_BYTES) ? " (ok)" : "",
             model ? (unsigned)(model->size / 1024) : 0u,
             (model && model->size == EXPECT_MODEL_BYTES) ? " (ok)" : "");
}

// ==================== 网络任务：WiFi 状态机 + 端点 + 发现广播 ====================

static void net_task(void *arg) {
    (void)arg;
    bool endpoint_dirty = true;
    uint32_t last_endpoint_ms = 0;
    uint32_t last_heartbeat_ms = 0;
    uint32_t last_hw_ms = 0;

    for (;;) {
        const uint32_t now_ms = jl_millis();

        // 0xF3 心跳放在这里而不是 peer_task：拍照会占用 peer_task 1~2 s，
        // 而主板 600 ms 收不到心跳就判副板离线
        if ((uint32_t)(now_ms - last_heartbeat_ms) >= 200) {
            last_heartbeat_ms = now_ms;
            peer_send_state();
        }

        if ((uint32_t)(now_ms - last_hw_ms) >= 5000) {
            // 0xF6：Flash/PSRAM 实际容量（运行时读，供主板 0x92 转发）
            last_hw_ms = now_ms;
            peer_send_hw();
        }

        if (wifi_update(now_ms)) {
            // 刚连上或刚掉线：端点立刻补发一帧 0xF4，UDP 发现也连发 3 帧
            endpoint_dirty = true;
            discovery_burst();
        }
        if (g_app.stage == 3 &&
            (endpoint_dirty || (uint32_t)(now_ms - last_endpoint_ms) >= 5000)) {
            peer_send_endpoint();
            endpoint_dirty = false;
            last_endpoint_ms = now_ms;
        }

        discovery_tick(now_ms);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

// ==================== 入口 ====================

void app_main(void) {
    ESP_LOGI(TAG, "===== JiangLing_vedio_idf (ESP-IDF) boot =====");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "nvs init: %s, erasing", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    boot_self_test();

    // 顺序与 Arduino 版一致：UART → 摄像头 → WiFi → HTTP（httpd 必须在 lwIP 起来之后）
    peer_boot();
    camera_boot();
    wifi_boot();
    camera_http_start();
    discovery_start();

    xTaskCreate(net_task, "net_task", 4096, NULL, 4, NULL);
    xTaskCreate(peer_task, "peer_task", 4096, NULL, 5, NULL);

    ESP_LOGI(TAG, "===== boot done, tasks running =====");
}
