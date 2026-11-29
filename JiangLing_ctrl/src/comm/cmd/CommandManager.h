/*
 * comm/cmd/CommandManager.h —— 命令执行与分发管理器（唯一入口：WiFi → cmd）
 *
 * 职责：
 *   1. 作为 Cmd 的 ActionHandler，执行非动作类命令主体（音频 / 录音 / 信息补拉 / 配网）；
 *      动作类命令（0xE0 / 0xE1~0xE4 / 0xEB / 0xEC / 0xE5 / 0xE6）由 MotionManager 执行；
 *   2. 在 DAT_ACK 发出之后执行「先回复再动作」的待办（播放测试音、启动录音、补发 DAT_INFO、换网）；
 *   3. 调度运行期 DAT：0x80 电压 5 s、0x82 转速 0.5 s、0x81 超声 0.5 s、0x89 红外 0.5 s、
 *      0x86 WiFi 状态 5 s、0x88 副板视频端点（事件型）、0x8A 副板内存 5 s；均含跳变补发；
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
    // 一轮一次性 DAT（0x83~0x85 + 0x90）；握手 ACK 后与 CMD_REQ_INFO 时调用。
    void sendDeviceInfoRound();
    // 单独发 0x92 DAT_SUB_INFO（副板容量/剩余）；sendDeviceInfoRound 与数据到位补发共用。
    void sendSubInfoFrame();
    // 取板间 0xF2 回执并转成 DAT_PHOTO_RESULT(0x93) + DAT_ACTION_STATE(0x8F)。
    void pollPeerCmdResult();
    // 组一帧 0x9A DAT_PHOTO_RESULT 并入 DAT 队列（拍照终态与 0xCD 重放共用）。
    void sendPhotoResult(uint8_t status, uint8_t err, uint32_t photoId,
                         uint32_t bytes, uint16_t width, uint16_t height,
                         uint16_t captureMs, const uint8_t ip[4], uint16_t port);
    // 任一条链路断开时立即停车：由 MotionManager 清目标、清计时，不等超时。
    void stopAll();
    // 新 TCP 客户端接入（= 新 App 会话）：稳定数据推送进入广播期（数据.md §3.6）。
    void onClientAttached();
    // CMD_EXT familyId=1「稳定数据推送开关」回调（Cmd 扩展分派表登记）。
    static void ExtStablePushThunk(void* context, uint8_t seq, uint8_t familyId,
                                   const uint8_t* args, uint8_t argsLength);
    // 板 → App 只能发 DAT_REQ：当前唯一调用点是请求码 2（录音）。
    bool requestRecording();

  private:
    static constexpr uint32_t DAT_SLOW_PERIOD_MS = 5000;   // 电压 / WiFi 状态
    static constexpr uint32_t DAT_WHEEL_PERIOD_MS = 500;   // 转速（快变）
    static constexpr uint32_t DAT_GIMBAL_PERIOD_MS = 100;  // 舵机角度（实时）
    static constexpr uint32_t DAT_EDGE_MIN_INTERVAL_MS = 100;
    static constexpr uint16_t DAT_BAT_EDGE_RAW = 10;       // 电压 0.10 V
    static constexpr uint16_t DAT_WHEEL_EDGE_RAW = 25;     // 转速 0.25 r/s
    static constexpr uint16_t DAT_US_EDGE_RAW = 5;         // 距离 5 cm

    // 0xC8 提交后等待新网络就绪的上限；超时补 DAT_ACTION_STATE state=4，连接保持、可重试。
    // 2026-11-28：0xC8 换网已废弃，20 s 换网超时不再需要。
    // 0xCA 回完 DAT_ACK 再重启的缓冲时间，保证回执已写进 TCP。
    static constexpr uint32_t INIT_RESTART_DELAY_MS = 150;

    static constexpr uint8_t FW_MAJOR = 1;
    static constexpr uint8_t FW_MINOR = 10;
    static constexpr uint8_t FW_PATCH = 0;
    static constexpr char MODEL_NAME[] = "JiangLing-AI";
    static constexpr uint8_t BATTERY_CELLS = 2;
    static constexpr uint8_t BATTERY_CHEMISTRY = 0;
    static constexpr uint16_t WHEEL_DIAMETER_MM = 68;
    static constexpr uint8_t MAX_GEAR_PERCENT = 100;

    static void ActionThunk(void* context, uint8_t seq, uint8_t cmdType,
                            const uint8_t* payload, uint8_t payloadLength);
    void execute(uint8_t seq, uint8_t cmdType, const uint8_t* payload,
                 uint8_t payloadLength);
    void sendDatIfDue(uint32_t nowMs);
    void sendWifiStatus(uint32_t nowMs);
    // 2026-11-28 起只处理 0xCA：等回执写出后重启（配网换网路径已废弃）。
    void pollInitCommit(uint32_t nowMs);

    // ---- 稳定数据推送开关（数据.md §3.6）----
    // 状态机：Idle（无 TCP 客户端）→ Announce（广播期，1 s 一轮）→ Stable（稳定期，只推变化）。
    enum class PushPhase : uint8_t { Idle, Announce, Stable };
    static constexpr uint32_t STABLE_ANNOUNCE_PERIOD_MS = 1000;
    static constexpr uint32_t STABLE_ANNOUNCE_MAX_MS = 10000;  // 超时兜底：App 不确认也退出
    static constexpr uint32_t STABLE_CHANGE_MIN_INTERVAL_MS = 200;  // 变化推送合并窗口
    void enterAnnounce(uint32_t nowMs);
    void enterStable();
    void serviceStablePush(uint32_t nowMs);
    void onExtStablePush(const uint8_t* args, uint8_t argsLength);

    PushPhase _pushPhase;
    uint32_t _announceStartMs;
    uint32_t _announceNextMs;
    uint32_t _lastStablePushMs;
    uint8_t _announceIp[4];        // 上次看到的出口 IP：变化即重开广播期
    uint8_t _announceWifiState;    // 上次看到的网络三态：重连即重开广播期
    // 稳定数据集快照：与「上次实际发出」的字节比较，不一致才补推一帧。
    uint8_t _snapInitState[JiangLingProtocol::DAT_INIT_STATE_LEN];
    uint8_t _snapEndpoint[JiangLingProtocol::DAT_VIDEO_ENDPOINT_LEN];
    uint8_t _snapDeviceId[JiangLingProtocol::DAT_DEVICE_ID_LEN];
    uint8_t _snapClientId[JiangLingProtocol::DAT_CLIENT_ID_LEN];
    uint8_t _snapActivation[JiangLingProtocol::DAT_AI_ACTIVATION_LEN];
    bool _snapInitStateValid;
    bool _snapEndpointValid;
    bool _snapDeviceIdValid;
    bool _snapClientIdValid;
    bool _snapActivationValid;

    // DAT_ACK 之后要做的动作。
    uint8_t _pendingAudioAction;   // 0xFF = 无
    uint8_t _pendingRecordSeconds;
    bool _infoRoundPending;
    uint8_t _pendingDisplayType;
    uint8_t _pendingDisplayValue;
    bool _pendingDisplayValid;

    // DAT 调度：电压与 WiFi 状态各 5 s，就绪后先补一条基线。
    uint32_t _lastBatAtMs;
    uint32_t _lastBatEdgeAtMs;
    bool _batPrimed;
    uint16_t _lastBatRaw;
    // 电量诊断（2026-11-27）：每 5 s 把原始采样经 LOG 文本帧送 App，
    // 区分「GPIO8 没信号」与「上报/解析问题」；实机无串口时这是唯一取证手段。
    uint32_t _lastBatDiagMs;
    uint32_t _lastWifiStatusAtMs;
    bool _wifiStatusPrimed;
    uint8_t _lastWifiMode;
    uint8_t _lastWifiState;

    // DAT_WHEEL：只接左后轮一路测速，LEN=2，上报 GPIO15 的真实读数。
    uint32_t _lastWheelAtMs;
    uint32_t _lastWheelEdgeAtMs;
    bool _wheelPrimed;
    int16_t _lastWheelRaw;

    // DAT_GIMBAL：100 ms 实时角度；仅舵机已启用输出后推送。
    uint32_t _lastGimbalAtMs;
    bool _gimbalPrimed;

    // DAT_US：超声波 0.5 s 周期 + 5 cm 边沿；无效值（0xFFFF）不参与边沿比较。
    uint32_t _lastUsAtMs;
    uint32_t _lastUsEdgeAtMs;
    bool _usPrimed;
    uint16_t _lastUsCm;

    // 0x89 DAT_IR 已废弃（红外改作转速传感器，走 DAT_WHEEL），不再保留状态。

    // DAT_VIDEO_ENDPOINT / DAT_DEVICE_ID / DAT_CLIENT_ID / DAT_AI_ACTIVATION
    // 统一由 serviceStablePush() 的字节快照驱动（见上方 _snap*），不再单独保留「已推过」标志。

    // DAT_PEER_INFO：副板就绪后 5 s 周期转推副板内存（0xF3 心跳 [4~9]）。
    bool _peerInfoPrimed;
    uint32_t _lastPeerInfoAtMs;

    // 0x92 DAT_SUB_INFO：副板容量/剩余。握手时副板 0xF6 往往还没到，首发会是 0，
    // 因此补一个「数据到位后再补发一次」的标志（2026-11-27）。
    bool _subInfoPrimed;
    uint32_t _lastSubInfoAtMs;  // 0x92 未拿到实测容量时的 5 s 重试节拍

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
