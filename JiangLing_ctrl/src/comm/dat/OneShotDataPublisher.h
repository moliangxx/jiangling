/*
 * comm/dat/OneShotDataPublisher.h —— 一次性 / 会话态数据推送（DAT）
 *
 * 管什么：
 *   1. 握手或 CMD_REQ_INFO 后的一轮静态信息：0x83 版本 / 0x84 电源 / 0x85 存储 /
 *      0x92 副板信息 / 0x90 主板内存；
 *   2. 会话态快照：0x87 主板地址与阶段、0x88 副板地址与视频端点、
 *      0x8B 设备码、0x8C Client-Id、0x8D AI 激活码；
 *   3. 副板在线期间的 0x8A 副板内存、0x92 容量未就绪时的重试补发；
 *   4. 稳定数据推送开关（CMD_EXT familyId=1）的状态机：广播期 1 s/轮，
 *      App 确认后进稳定期，只推变化。
 *
 * 不管什么：
 *   - 不碰周期遥测（电量 / 转速 / 超声 / 心跳），那是 TelemetryDataPublisher 的事；
 *   - 不解析命令、不组帧、不写 socket：只往 Dat 队列里放 TYPE + PAYLOAD。
 *
 * 入口：begin() 注册扩展命令；reset() 新 TCP 会话；sendInfoRound() 补拉静态轮；
 *       update() 由 CommandManager::update() 每轮调一次。
 */
#ifndef JIANGLING_ONESHOT_DATA_PUBLISHER_H
#define JIANGLING_ONESHOT_DATA_PUBLISHER_H

#include <Arduino.h>

#include "../../config/Protocol.h"

class OneShotDataPublisher {
  public:
    // 注册 CMD_EXT familyId=1（稳定数据推送开关）。
    void begin();

    // 新 TCP 客户端接入：清空快照、重开广播期，保证新会话能拿到完整一套。
    void reset(uint32_t nowMs);

    // 0x83 → 0x84 → 0x85 → 0x92 → 0x90，握手后与 CMD_REQ_INFO 补拉共用。
    void sendInfoRound();

    // 每轮调度：稳定数据集、副板内存补发、0x92 容量重试。
    void update(uint32_t nowMs);

    // CMD_EXT familyId=1 的回调桩（注册到 Cmd）。
    static void ExtStablePushThunk(void* context, uint8_t seq, uint8_t familyId,
                                   const uint8_t* args, uint8_t argsLength);

  private:
    static constexpr uint32_t STABLE_ANNOUNCE_PERIOD_MS = 1000;
    static constexpr uint32_t STABLE_ANNOUNCE_MAX_MS = 10000;
    static constexpr uint32_t STABLE_CHANGE_MIN_INTERVAL_MS = 200;
    static constexpr uint32_t DAT_SLOW_PERIOD_MS = 5000;

    static constexpr uint8_t FW_MAJOR = 1;
    static constexpr uint8_t FW_MINOR = 10;
    static constexpr uint8_t FW_PATCH = 0;
    static constexpr char MODEL_NAME[] = "JiangLing-AI";
    static constexpr uint8_t BATTERY_CELLS = 2;
    static constexpr uint8_t BATTERY_CHEMISTRY = 0;
    static constexpr uint16_t WHEEL_DIAMETER_MM = 68;
    static constexpr uint8_t MAX_GEAR_PERCENT = 100;

    enum class PushPhase : uint8_t { Idle, Announce, Stable };

    void enterAnnounce(uint32_t nowMs);
    void enterStable();
    void onExtStablePush(const uint8_t* args, uint8_t argsLength);
    void serviceStablePush(uint32_t nowMs);
    void sendSubInfoFrame();

    PushPhase _pushPhase = PushPhase::Idle;
    uint32_t _announceStartMs = 0;
    uint32_t _announceNextMs = 0;
    uint32_t _lastStablePushMs = 0;
    uint8_t _announceIp[4] = {0, 0, 0, 0};
    uint8_t _announceWifiState = 0xFF;

    // 与「上次实际发出」的字节比较：被队列挤掉的帧下一轮还会再触发。
    uint8_t _snapInitState[JiangLingProtocol::DAT_INIT_STATE_LEN] = {};
    uint8_t _snapEndpoint[JiangLingProtocol::DAT_VIDEO_ENDPOINT_LEN] = {};
    uint8_t _snapDeviceId[JiangLingProtocol::DAT_DEVICE_ID_LEN] = {};
    uint8_t _snapClientId[JiangLingProtocol::DAT_CLIENT_ID_LEN] = {};
    uint8_t _snapActivation[JiangLingProtocol::DAT_AI_ACTIVATION_LEN] = {};
    bool _snapInitStateValid = false;
    bool _snapEndpointValid = false;
    bool _snapDeviceIdValid = false;
    bool _snapClientIdValid = false;
    bool _snapActivationValid = false;

    // 0x92：副板 0xF6 容量未到时每 5 s 重试，拿到实测值后停。
    bool _subInfoPrimed = false;
    uint32_t _lastSubInfoAtMs = 0;

    // 0x8A：副板在线时 5 s 转推一次心跳里的内存。
    bool _peerInfoPrimed = false;
    uint32_t _lastPeerInfoAtMs = 0;
};

extern OneShotDataPublisher OneShotData;

#endif  // JIANGLING_ONESHOT_DATA_PUBLISHER_H
