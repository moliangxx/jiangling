/*
 * comm/dat/TelemetryDataPublisher.h —— 持续性遥测数据推送（DAT）
 *
 * 管什么（周期 + 边沿）：
 *   - 0x86 WiFi 状态 / 回程心跳：连上立即一帧，5 s 周期，mode/state 跳变补帧；
 *   - 0x80 电量：30 s 周期 + 0.10 V 边沿（诊断文本仍 5 s 一条）；
 *   - 0x82 红外测速：沿用既有 500 ms 周期 + 0.25 r/s 边沿（GPIO38 单路）；
 *   - 0x81 超声波：1 s 周期 + 5 cm 边沿（ULTRASONIC_ENABLE 门控）；
 *   - 0x91 云台角度：100 ms，仅在舵机已启用输出后推送。
 *
 * 不管什么：
 *   - 不碰一次性 / 会话态数据（主板内存、AI 信息、副板信息、双板地址），
 *     那是 OneShotDataPublisher 的事；
 *   - 不采传感器、不执行命令、不写 socket：只按节拍往 Dat 队列放 TYPE + PAYLOAD。
 *
 * 入口：begin() 初始化状态；reset() 新 TCP 会话；update() 由 CommandManager 每轮调用。
 */
#ifndef JIANGLING_TELEMETRY_DATA_PUBLISHER_H
#define JIANGLING_TELEMETRY_DATA_PUBLISHER_H

#include <Arduino.h>

#include "../../config/Protocol.h"

class TelemetryDataPublisher {
  public:
    void begin();

    // 新 TCP 会话：所有「首帧补基线」标志复位，重连后先推一遍最新值。
    void reset(uint32_t nowMs);

    // 每轮调度：先 WiFi 心跳，再会话就绪后的电量 / 转速 / 云台 / 超声。
    void update(uint32_t nowMs);

  private:
    static constexpr uint32_t DAT_WIFI_PERIOD_MS = 5000;
    static constexpr uint32_t DAT_BAT_PERIOD_MS = 30000;
    static constexpr uint32_t DAT_BAT_DIAG_PERIOD_MS = 5000;
    static constexpr uint32_t DAT_WHEEL_PERIOD_MS = 500;   // 红外测速沿用原节拍
    static constexpr uint32_t DAT_GIMBAL_PERIOD_MS = 100;
    static constexpr uint32_t DAT_US_PERIOD_MS = 1000;
    static constexpr uint32_t DAT_EDGE_MIN_INTERVAL_MS = 100;

    static constexpr uint16_t DAT_BAT_EDGE_RAW = 10;    // 0.10 V
    static constexpr uint16_t DAT_WHEEL_EDGE_RAW = 25;  // 0.25 r/s
    static constexpr uint16_t DAT_US_EDGE_RAW = 5;      // 5 cm

    void sendWifiStatus(uint32_t nowMs);
    void resetPrimed();
    void resetSessionPrimed();

    uint32_t _lastWifiStatusAtMs = 0;
    bool _wifiStatusPrimed = false;
    uint8_t _lastWifiMode = 0;
    uint8_t _lastWifiState = 0;

    uint32_t _lastBatAtMs = 0;
    uint32_t _lastBatEdgeAtMs = 0;
    uint32_t _lastBatDiagMs = 0;
    uint16_t _lastBatRaw = 0;
    bool _batPrimed = false;

    uint32_t _lastWheelAtMs = 0;
    uint32_t _lastWheelEdgeAtMs = 0;
    int16_t _lastWheelRaw = 0;
    bool _wheelPrimed = false;

    uint32_t _lastGimbalAtMs = 0;
    bool _gimbalPrimed = false;

    uint32_t _lastUsAtMs = 0;
    uint32_t _lastUsEdgeAtMs = 0;
    uint16_t _lastUsCm = JiangLingProtocol::DAT_INVALID_U16;
    bool _usPrimed = false;
};

extern TelemetryDataPublisher TelemetryData;

#endif  // JIANGLING_TELEMETRY_DATA_PUBLISHER_H
