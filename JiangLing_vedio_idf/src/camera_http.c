#include "camera_http.h"

#include "peer_link.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"

#include "app_state.h"
#include "board_pins.h"

static const char *TAG = "[CAM]";

// 与 Arduino 版完全一致的 multipart 分隔串，App/浏览器已适配，不要改。
static const char *kBoundary = "123456789000000000000987654321";
static const char *kContentType = "multipart/x-mixed-replace;boundary=123456789000000000000987654321";

// 出帧统计：每 2 s 一行 [STAT]，只读计数，不影响分辨率/帧率
#define VIDEO_STAT_ENABLE 1
#define VIDEO_STAT_PERIOD_MS 2000

// 陈旧帧丢弃阈值（2026-11-27 延迟治理）：帧龄 = 现在 - 该帧在驱动里的 VSYNC 采集时刻。
// 链路带宽小于出帧速率时，帧会先堵在 TCP 发送缓冲 / App 接收缓冲里，
// 表现为「画面延迟几秒」；超过该阈值就直接丢掉不发送，让链路快速排空，只送新画面。
// 150 ms ≈ VGA 12 fps 的 2 帧，肉眼刚好察觉不到；调大可保流畅、调小可保实时。
#ifndef VIDEO_MAX_FRAME_AGE_MS
#define VIDEO_MAX_FRAME_AGE_MS 150
#endif

static SemaphoreHandle_t s_cam_lock = NULL;    // 串行化 fb_get/fb_return（推流、单帧、拍照共用）
static SemaphoreHandle_t s_photo_lock = NULL;  // 保护最近一张照片缓冲

static uint8_t *s_photo_buf = NULL;
static size_t s_photo_len = 0;
static uint32_t s_photo_seq = 0;
static jl_photo_meta_t s_photo_meta = {0, 0, 0, 0, 0};

static volatile bool s_paused = false;
static uint32_t s_pause_until_ms = 0;

#if VIDEO_STAT_ENABLE
static uint32_t s_stat_frames = 0;
static uint32_t s_stat_bytes = 0;
static uint32_t s_stat_window_start_ms = 0;
// 延迟量化（2026-11-27）：帧龄（采集→发送）与单帧发送耗时，以及被丢弃的陈旧帧数
static uint32_t s_stat_age_sum_ms = 0;
static uint32_t s_stat_age_max_ms = 0;
static uint32_t s_stat_send_sum_ms = 0;
static uint32_t s_stat_send_max_ms = 0;
static uint32_t s_stat_dropped = 0;
#endif

// 帧龄（ms）：cam_hal.c 在 VSYNC 时刻用 esp_timer_get_time() 写 fb->timestamp，
// 与这里同一个时钟源，因此可以直接相减得到「这一帧在缓冲区里等了多少毫秒」。
static uint32_t frame_age_ms(const camera_fb_t *fb) {
    if (fb == NULL) {
        return 0;
    }
    const int64_t cap_us =
        (int64_t)fb->timestamp.tv_sec * 1000000 + (int64_t)fb->timestamp.tv_usec;
    const int64_t now_us = (int64_t)esp_timer_get_time();
    if (cap_us <= 0 || now_us <= cap_us) {
        return 0;
    }
    return (uint32_t)((now_us - cap_us) / 1000);
}

static bool init_camera(void) {
    camera_config_t config = {0};
    config.ledc_channel = LEDC_CHANNEL_0;
    config.ledc_timer = LEDC_TIMER_0;
    config.pin_d0 = CAM_PIN_D0;
    config.pin_d1 = CAM_PIN_D1;
    config.pin_d2 = CAM_PIN_D2;
    config.pin_d3 = CAM_PIN_D3;
    config.pin_d4 = CAM_PIN_D4;
    config.pin_d5 = CAM_PIN_D5;
    config.pin_d6 = CAM_PIN_D6;
    config.pin_d7 = CAM_PIN_D7;
    config.pin_xclk = CAM_PIN_XCLK;
    config.pin_pclk = CAM_PIN_PCLK;
    config.pin_vsync = CAM_PIN_VSYNC;
    config.pin_href = CAM_PIN_HREF;
    config.pin_sccb_sda = CAM_PIN_SIOD;
    config.pin_sccb_scl = CAM_PIN_SIOC;
    config.pin_pwdn = CAM_PIN_PWDN;
    config.pin_reset = CAM_PIN_RESET;
    config.xclk_freq_hz = 20000000;
    config.pixel_format = PIXFORMAT_JPEG;
    config.frame_size = VIDEO_FRAME_SIZE;   // 默认 QVGA，档位见 board_pins.h
    config.jpeg_quality = VIDEO_JPEG_QUALITY;
    config.fb_count = 2;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;

    const esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "init failed: %s", esp_err_to_name(err));
        return false;
    }
    sensor_t *sensor = esp_camera_sensor_get();
    ESP_LOGI(TAG, "ready, pid=0x%02x, %dx%d", sensor ? sensor->id.PID : 0,
             (int)(VIDEO_FRAME_SIZE == FRAMESIZE_QVGA ? 320 : 640),
             (int)(VIDEO_FRAME_SIZE == FRAMESIZE_QVGA ? 240 : 480));
    return true;
}

bool camera_boot(void) {
    if (s_cam_lock == NULL) {
        s_cam_lock = xSemaphoreCreateMutex();
    }
    if (s_photo_lock == NULL) {
        s_photo_lock = xSemaphoreCreateMutex();
    }
    g_app.camera_ready = init_camera();
    return g_app.camera_ready;
}

void camera_pause_stream(uint32_t ms) {
    s_pause_until_ms = jl_millis() + ms;
    s_paused = true;
}

// ==================== HTTP 处理 ====================

// 关掉 Nagle（2026-11-27）：MJPEG 每帧分「头部小块 + JPEG 大块」两次 chunk 写，
// Nagle 会把小块攒着等 ACK，造成每帧额外 40~200 ms 的排队抖动。这里对 httpd
// 已接受的 socket 直接 setsockopt，比等全局配置生效更直接。
static void set_tcp_nodelay(httpd_req_t *req) {
    const int fd = httpd_req_to_sockfd(req);
    if (fd < 0) {
        return;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

// MJPEG 长连接：帧率上限 VIDEO_TARGET_FPS（默认 15，待 [VISION] 实测校准）
static esp_err_t stream_handler(httpd_req_t *req) {
    set_tcp_nodelay(req);
    httpd_resp_set_type(req, kContentType);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    const uint32_t frame_interval_ms = 1000 / VIDEO_TARGET_FPS;
    g_app.streaming = true;
#if VIDEO_STAT_ENABLE
    s_stat_frames = 0;
    s_stat_bytes = 0;
    s_stat_window_start_ms = jl_millis();
#endif

    esp_err_t ret = ESP_OK;
    while (true) {
        if (s_paused) {
            const int32_t left = (int32_t)(s_pause_until_ms - jl_millis());
            if (left > 0) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            s_paused = false;
        }

        const uint32_t start_ms = jl_millis();
        xSemaphoreTake(s_cam_lock, portMAX_DELAY);
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb == NULL) {
            xSemaphoreGive(s_cam_lock);
            ret = ESP_FAIL;
            break;
        }

        // 陈旧帧直接丢弃（2026-11-27）：这一帧从 VSYNC 采集到现在已经等了太久，
        // 再发出去只会把延迟固定在链路上。丢帧时立刻取下一帧，链路会在几百毫秒内排空。
        const uint32_t age_ms = frame_age_ms(fb);
        if (age_ms > VIDEO_MAX_FRAME_AGE_MS) {
            esp_camera_fb_return(fb);
            xSemaphoreGive(s_cam_lock);
#if VIDEO_STAT_ENABLE
            s_stat_dropped += 1;
#endif
            continue;
        }

        char part[128];  // 定长部分 81 B + 最多 10 位 Content-Length
        const int part_len =
            snprintf(part, sizeof(part),
                     "\r\n--%s\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                     kBoundary, (unsigned int)fb->len);
        const size_t sent_len = fb->len;
        const uint32_t send_start_ms = jl_millis();
        ret = httpd_resp_send_chunk(req, part, part_len);
        if (ret == ESP_OK) {
            ret = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);
        }
        const uint32_t send_ms = jl_millis() - send_start_ms;
        esp_camera_fb_return(fb);
        xSemaphoreGive(s_cam_lock);
        if (ret != ESP_OK) {
            break;  // 客户端断开
        }

#if VIDEO_STAT_ENABLE
        s_stat_frames += 1;
        s_stat_bytes += (uint32_t)sent_len;
        s_stat_age_sum_ms += age_ms;
        s_stat_send_sum_ms += send_ms;
        if (age_ms > s_stat_age_max_ms) {
            s_stat_age_max_ms = age_ms;
        }
        if (send_ms > s_stat_send_max_ms) {
            s_stat_send_max_ms = send_ms;
        }
        const uint32_t now_ms = jl_millis();
        const uint32_t window_ms = now_ms - s_stat_window_start_ms;
        if (window_ms >= VIDEO_STAT_PERIOD_MS) {
            const float fps = s_stat_frames * 1000.0f / (float)window_ms;
            const uint32_t avg_len =
                (s_stat_frames == 0 ? 0 : s_stat_bytes / s_stat_frames);
            const uint32_t avg_age =
                (s_stat_frames == 0 ? 0 : s_stat_age_sum_ms / s_stat_frames);
            const uint32_t avg_send =
                (s_stat_frames == 0 ? 0 : s_stat_send_sum_ms / s_stat_frames);
            ESP_LOGI(TAG,
                     "[STAT] fps=%.1f frames=%u avgLen=%u window=%ums "
                     "age=%u/%ums send=%u/%ums drop=%u",
                     fps, (unsigned)s_stat_frames, (unsigned)avg_len,
                     (unsigned)window_ms, (unsigned)avg_age,
                     (unsigned)s_stat_age_max_ms, (unsigned)avg_send,
                     (unsigned)s_stat_send_max_ms, (unsigned)s_stat_dropped);
            // 2026-11-27：同一条统计经 0xF7 送主板 → LOG 文本帧 → App 日志页。
            // age 是「画面已经旧了多少毫秒」，send 是单帧真正写进 socket 的耗时，
            // drop 是主动丢掉的陈旧帧数：三者合起来能直接判断延迟是链路慢还是队列积压。
            char logbuf[96];
            snprintf(logbuf, sizeof(logbuf),
                     "视频 fps=%.1f age=%u/%ums send=%u/%ums drop=%u",
                     fps, (unsigned)avg_age, (unsigned)s_stat_age_max_ms,
                     (unsigned)avg_send, (unsigned)s_stat_send_max_ms,
                     (unsigned)s_stat_dropped);
            peer_send_log(3, logbuf);  // I
            s_stat_frames = 0;
            s_stat_bytes = 0;
            s_stat_age_sum_ms = 0;
            s_stat_age_max_ms = 0;
            s_stat_send_sum_ms = 0;
            s_stat_send_max_ms = 0;
            s_stat_dropped = 0;
            s_stat_window_start_ms = now_ms;
        }
#endif

        const uint32_t spent_ms = jl_millis() - start_ms;
        if (spent_ms < frame_interval_ms) {
            vTaskDelay(pdMS_TO_TICKS(frame_interval_ms - spent_ms));
        } else {
            vTaskDelay(1);
        }
    }
    g_app.streaming = false;
    return ret;
}

// 单帧：App 取静帧 / 自检用
static esp_err_t jpg_handler(httpd_req_t *req) {
    set_tcp_nodelay(req);
    xSemaphoreTake(s_cam_lock, portMAX_DELAY);
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb == NULL) {
        xSemaphoreGive(s_cam_lock);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    const esp_err_t ret = httpd_resp_send(req, (const char *)fb->buf, fb->len);
    esp_camera_fb_return(fb);
    xSemaphoreGive(s_cam_lock);
    return ret;
}

// /photo/<photoId> 与 /photo/latest：只保留最近一张，ID 不符即 404
static esp_err_t photo_handler(httpd_req_t *req) {
    set_tcp_nodelay(req);
    static const char *kPrefix = "/photo/";
    const char *tail = req->uri + strlen(kPrefix);
    bool latest = (strcmp(tail, "latest") == 0);
    uint32_t want = 0;
    if (!latest) {
        for (const char *p = tail; *p; ++p) {
            if (*p < '0' || *p > '9') {
                httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "bad photo id");
                return ESP_FAIL;
            }
            want = want * 10 + (uint32_t)(*p - '0');
        }
    }

    xSemaphoreTake(s_photo_lock, portMAX_DELAY);
    if (s_photo_buf == NULL || (!latest && want != s_photo_meta.photo_id)) {
        xSemaphoreGive(s_photo_lock);
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "photo not found");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t ret = httpd_resp_send(req, (const char *)s_photo_buf, (ssize_t)s_photo_len);
    xSemaphoreGive(s_photo_lock);
    return ret;
}

bool camera_http_start(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = VIDEO_PORT;
    cfg.ctrl_port = VIDEO_PORT + 1;
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "http start failed on port %d", VIDEO_PORT);
        return false;
    }

    const httpd_uri_t stream_uri = {
        .uri = "/stream", .method = HTTP_GET, .handler = stream_handler, .user_ctx = NULL};
    const httpd_uri_t jpg_uri = {
        .uri = "/jpg", .method = HTTP_GET, .handler = jpg_handler, .user_ctx = NULL};
    const httpd_uri_t photo_uri = {
        .uri = "/photo/*", .method = HTTP_GET, .handler = photo_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server, &stream_uri);
    httpd_register_uri_handler(server, &jpg_uri);
    httpd_register_uri_handler(server, &photo_uri);

    g_app.http_ready = true;
    ESP_LOGI(TAG, "MJPEG ready: http://<ip>:%d/stream", VIDEO_PORT);
    return true;
}

// ==================== 满性能拍照（S4） ====================

uint8_t camera_capture_photo(jl_photo_meta_t *out) {
    if (!g_app.camera_ready) {
        return JL_PHOTO_ERR_CAMERA;
    }
    if (out == NULL) {
        return JL_PHOTO_ERR_OTHER;
    }
    // 上一张还没拍完就判忙（命令.md err=4）
    if (xSemaphoreTake(s_cam_lock, pdMS_TO_TICKS(1500)) != pdTRUE) {
        return JL_PHOTO_ERR_BUSY;
    }

    sensor_t *sensor = esp_camera_sensor_get();
    if (sensor == NULL) {
        xSemaphoreGive(s_cam_lock);
        return JL_PHOTO_ERR_CAMERA;
    }

    const framesize_t old_size = sensor->status.framesize;
    const int old_quality = sensor->status.quality;
    const uint32_t t0 = jl_millis();

    // 拍照「满性能」：UXGA + 最高画质（q4，2026-11-27 由 6 提到 4），
    // 与视频的 VGA q8 是两套独立配置（命令.md）。
    sensor->set_framesize(sensor, FRAMESIZE_UXGA);
    sensor->set_quality(sensor, 4);

    // 丢 2 帧避开旧的曝光/白平衡
    for (int i = 0; i < 2; ++i) {
        camera_fb_t *warm = esp_camera_fb_get();
        if (warm != NULL) {
            esp_camera_fb_return(warm);
        }
    }

    camera_fb_t *fb = esp_camera_fb_get();
    const uint32_t t1 = jl_millis();

    uint8_t err = JL_PHOTO_OK;
    uint8_t *copy = NULL;
    size_t copy_len = 0;
    uint16_t copy_w = 0;
    uint16_t copy_h = 0;

    if (fb == NULL) {
        err = JL_PHOTO_ERR_CAMERA;
    } else if (fb->format != PIXFORMAT_JPEG) {
        err = JL_PHOTO_ERR_ENCODE;
    } else {
        copy = (uint8_t *)heap_caps_malloc(fb->len, MALLOC_CAP_SPIRAM);
        if (copy == NULL) {
            err = JL_PHOTO_ERR_OTHER;
        } else {
            memcpy(copy, fb->buf, fb->len);
            copy_len = fb->len;
            copy_w = (uint16_t)fb->width;
            copy_h = (uint16_t)fb->height;
        }
    }
    if (fb != NULL) {
        esp_camera_fb_return(fb);
    }

    // 恢复视频档位，并丢一帧让新参数生效
    sensor->set_framesize(sensor, old_size);
    sensor->set_quality(sensor, old_quality);
    {
        camera_fb_t *warm = esp_camera_fb_get();
        if (warm != NULL) {
            esp_camera_fb_return(warm);
        }
    }
    xSemaphoreGive(s_cam_lock);

    if (err != JL_PHOTO_OK) {
        if (copy != NULL) {
            heap_caps_free(copy);
        }
        ESP_LOGW(TAG, "photo failed, err=%u", (unsigned)err);
        out->photo_id = 0;
        out->bytes = 0;
        out->width = 0;
        out->height = 0;
        out->capture_ms = (uint16_t)(t1 - t0);
        return err;
    }

    xSemaphoreTake(s_photo_lock, portMAX_DELAY);
    if (s_photo_buf != NULL) {
        heap_caps_free(s_photo_buf);
    }
    s_photo_buf = copy;
    s_photo_len = copy_len;
    s_photo_meta.photo_id = ++s_photo_seq;
    s_photo_meta.bytes = (uint32_t)copy_len;
    s_photo_meta.width = copy_w;
    s_photo_meta.height = copy_h;
    s_photo_meta.capture_ms = (uint16_t)(t1 - t0);
    *out = s_photo_meta;
    xSemaphoreGive(s_photo_lock);

    ESP_LOGI(TAG, "photo ok id=%u %ux%u %uB %ums", (unsigned)out->photo_id, out->width,
             out->height, (unsigned)out->bytes, out->capture_ms);
    return JL_PHOTO_OK;
}
