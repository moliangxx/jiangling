/*
 * comm/cmd/CommandManager.h —— 命令执行与分发管理器（唯一入口：WiFi → cmd）
 *
 * 职责：
 *   1. 作为 Cmd 的 ActionHandler，执行非动作类命令主体（音频 / 录音 / 信息补拉 / 配网）；
 *      动作类命令（0xE0 / 0xE1~0xE4 / 0xEB / 0xEC / 0xE5 / 0xE6）由 MotionManager 执行；
 *   2. 在 DAT_ACK 发出之后执行「先回复再动作」的待办（播放测试音、启动录音、补发 DAT_INFO、换网）；
 *   3. 统筹 DAT 推送入口：一次性 / 会话态数据交 OneShotDataPublisher，
 *      持续性遥测（电量 / 测速 / 超声 / WiFi 心跳 / 云台）交 TelemetryDataPublisher，
 *      本类只调用它们的 begin/reset/update，不再自己拼 DAT；
 *   4. 对外提供 stopAll()，供 WiFi 链路断开时立即停车。
 *
 * 协作：
 *   Wifi.cpp 收到 TCP 8080（或历史 UDP 8081）的 CMD 后交给 Cmd::add()，本类只被 Cmd 回调；
 *   组帧 / 去重 / 会话 / DAT_ACK 全部在 Cmd 内完成，本类只执行命令主体；
 *   确有异步终态的命令用 Cmd::pushActionState() 补 DAT_ACTION_STATE(0x8F)。
 */
#ifndef COMMAND_MANAGER_H
#define COMMAND_MANAGER_H

#include <Arduino.h>

#include "../../config/Protocol.h"

class CommandManager {
  public:
    void begin();
    // 主循环调用：运动/云台超时自停 + DAT 周期调度，全程非阻塞。
    void update();
    // DAT_ACK 发出后执行待办动作；由 WiFi 的发送循环在发完回执后调用。
    void applyPendingActions();
    // 取板间 0xF2 回执并转成 DAT_PHOTO_RESULT(0x9A) + DAT_ACTION_STATE(0x8F)。
    void pollPeerCmdResult();
    // 组一帧 0x9A DAT_PHOTO_RESULT 并入 DAT 队列（拍照终态与 0xCD 重放共用）。
    void sendPhotoResult(uint8_t status, uint8_t err, uint32_t photoId,
                         uint32_t bytes, uint16_t width, uint16_t height,
                         uint16_t captureMs, const uint8_t ip[4], uint16_t port);
    // 任一条链路断开时立即停车：由 MotionManager 清目标、清计时，不等超时。
    void stopAll();
    // 新 TCP 客户端接入（= 新 App 会话）：稳定数据推送进入广播期（数据.md §3.6）。
    void onClientAttached();
    // 板 → App 只能发 DAT_REQ：当前唯一调用点是请求码 2（录音）。
    bool requestRecording();

  private:
    // 0xCA 回完 DAT_ACK 再重启的缓冲时间，保证回执已写进 TCP。
    static constexpr uint32_t INIT_RESTART_DELAY_MS = 150;

    static void ActionThunk(void* context, uint8_t seq, uint8_t cmdType,
                            const uint8_t* payload, uint8_t payloadLength);
    void execute(uint8_t seq, uint8_t cmdType, const uint8_t* payload,
                 uint8_t payloadLength);
    // 2026-11-28 起只处理 0xCA：等回执写出后重启（配网换网路径已废弃）。
    void pollInitCommit(uint32_t nowMs);

    // DAT_ACK 之后要做的动作。
    uint8_t _pendingAudioAction;   // 0xFF = 无
    uint8_t _pendingRecordSeconds;
    bool _infoRoundPending;
    uint8_t _pendingDisplayType;
    uint8_t _pendingDisplayValue;
    bool _pendingDisplayValid;

    // 拍照链路（2026-11-27）：App 0xCC → 主板 0xF1 → 副板 0xF2 → 主板 0x93。
    // _photoActive 表示有一条在途拍照；_photoAppSeq 是 App 下发的 SEQ（回 0x8F 用）。
    bool _photoActive;
    uint8_t _photoAppSeq;
    uint8_t _peerCmdSeq;  // 板间 0xF1 的 SEQ 计数器（0 留给自动帧，从 1 开始）

    // 最近一次拍照结果元数据（成功/失败都缓存），供 0xCD CMD_PHOTO_STATUS 重放；
    // 只存元数据、不存图。只在主板重启时丢失，重连/换 App 不清。
    struct PhotoCache {
      bool valid;
      uint8_t status;  // 3 成功 / 5 失败
      uint8_t err;
      uint32_t photoId;
      uint32_t bytes;
      uint16_t width;
      uint16_t height;
      uint16_t captureMs;
      uint8_t ip[4];
      uint16_t port;
    };
    PhotoCache _lastPhoto;

    // 2026-11-28：配网整组（0xC4/0xC5/0xC6/0xC8/0xC9）废弃，换网待办字段一并删除；
    // 只剩 0xCA 的「等回执写出再重启」。
    uint32_t _restartAtMs;       // 0 = 不重启
};

extern CommandManager CommandMgr;

#endif  // COMMAND_MANAGER_H
