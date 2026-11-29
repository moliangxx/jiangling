/*
 * camera_http.h —— 摄像头、MJPEG 推流与拍照（S2 / S4）
 *
 * 与 Arduino 版行为对齐：
 *   - /stream  multipart/x-mixed-replace，boundary 字符串逐字节一致
 *   - /jpg     单帧 JPEG
 *   - 帧率上限由 VIDEO_TARGET_FPS 决定（默认 QVGA/15fps，**待 [VISION] 实测校准**）
 * 新增（S4 拍照链路，见 命令.md「拍照命令的时序与结果语义」）：
 *   - /photo/<photoId>、/photo/latest  取上一张满性能照片（UXGA）
 */
#ifndef JIANGLING_VEDIO_IDF_CAMERA_HTTP_H
#define JIANGLING_VEDIO_IDF_CAMERA_HTTP_H

#include <stdbool.h>
#include <stdint.h>

/** 拍照错误码，取值与 命令.md 拍照 err 表一致 */
#define JL_PHOTO_OK 0
#define JL_PHOTO_ERR_ENCODE 3
#define JL_PHOTO_ERR_BUSY 4
#define JL_PHOTO_ERR_CAMERA 5
#define JL_PHOTO_ERR_OTHER 0xFF

typedef struct {
    uint32_t photo_id;
    uint32_t bytes;
    uint16_t width;
    uint16_t height;
    uint16_t capture_ms;
} jl_photo_meta_t;

/** 初始化摄像头；失败只降级（g_app.camera_ready=false），不重启 */
bool camera_boot(void);

/** 起 HTTP 服务（端口 VIDEO_PORT）；必须在 WiFi 拉起 lwIP 之后调用 */
bool camera_http_start(void);

/** 满性能拍照（UXGA、质量优先），成功返回 JL_PHOTO_OK 并填 out */
uint8_t camera_capture_photo(jl_photo_meta_t *out);

/** 暂停推流 ms 毫秒（急停 0xE0 用） */
void camera_pause_stream(uint32_t ms);

#endif  // JIANGLING_VEDIO_IDF_CAMERA_HTTP_H
