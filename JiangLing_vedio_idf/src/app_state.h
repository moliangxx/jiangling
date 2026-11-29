/*
 * app_state.h —— 副板全局运行状态（唯一一份，跨任务共享）
 *
 * 只放「谁都需要读」的少量状态：WiFi 阶段、IP、摄像头/推流就绪。
 * 帧收发、HTTP、拍照各自封装在自己的模块里，不要把业务状态往这里堆。
 */
#ifndef JIANGLING_VEDIO_IDF_APP_STATE_H
#define JIANGLING_VEDIO_IDF_APP_STATE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    volatile uint8_t stage;        // 0 启动 / 1 连网中 / 3 已连 / 5 失败（当前策略不进入 5）
    volatile uint8_t ip[4];        // stage==3 时有效
    volatile bool camera_ready;    // 摄像头初始化成功
    volatile bool http_ready;      // HTTP :81 已起
    volatile bool streaming;       // 有客户端在拉 /stream（供 0xF3 flags.bit1）
} jl_app_state_t;

extern jl_app_state_t g_app;

/** 毫秒级单调时钟（等价 Arduino millis()，不回绕到 0 前按 u32 差值用） */
uint32_t jl_millis(void);

/** CRC-8/ATM：多项式 0x07、初值 0x00，与主板 PeerLink / V21 完全一致 */
uint8_t jl_crc8(const uint8_t *data, uint8_t len);

#endif  // JIANGLING_VEDIO_IDF_APP_STATE_H
