/*
 * comm/dat/TelemetryDataPublisher.cpp —— 持续性遥测数据推送实现
 *
 * 调度口径（2026-11-29 收束）：
 *   电量 30 s、红外测速 500 ms 沿用、超声 1 s；云台 100 ms、WiFi 心跳 5 s 不变。
 *   边沿补发与合并窗口沿用原 CommandManager 实现，只换归属，不改帧内容。
 */
#include "TelemetryDataPublisher.h"

#include "../../motion/MotionManager.h"
#include "../../sensor/Sensor.h"
#include "../../sensor/Ultrasonic.h"
#include "../cmd/Cmd.h"
#include "../log/Log.h"
#include "../wifi/Wifi.h"
#include "Data.h"

using namespace JiangLingProtocol;

void TelemetryDataPublisher::begin() {
  resetPrimed();
  _lastBatDiagMs = 0;
}

void TelemetryDataPublisher::reset(uint32_t nowMs) {
  (void)nowMs;
  resetPrimed();
}

void TelemetryDataPublisher::resetPrimed() {
  _wifiStatusPrimed = false;
  _lastWifiMode = 0;
  _lastWifiState = 0;
  _lastWifiStatusAtMs = 0;
  resetSessionPrimed();
}

void TelemetryDataPublisher::resetSessionPrimed() {
  _batPrimed = false;
  _lastBatAtMs = 0;
  _lastBatEdgeAtMs = 0;
  _lastBatRaw = 0;

  _wheelPrimed = false;
  _lastWheelAtMs = 0;
  _lastWheelEdgeAtMs = 0;
  _lastWheelRaw = 0;

  _gimbalPrimed = false;
  _lastGimbalAtMs = 0;

  _usPrimed = false;
  _lastUsAtMs = 0;
  _lastUsEdgeAtMs = 0;
  _lastUsCm = DAT_INVALID_U16;
}

void TelemetryDataPublisher::update(uint32_t nowMs) {
  // 没有回程链路时不排队；重连后由 reset() / 首帧补基线重新推一遍。
  if (!Wifi.hasTcpClient()) {
    resetPrimed();
    return;
  }

  // 0x86 兼作回程心跳：不要求握手，连上立即一帧，5 s 周期，mode/state 跳变补帧。
  const bool wifiDue = !_wifiStatusPrimed ||
                       static_cast<uint32_t>(nowMs - _lastWifiStatusAtMs) >=
                           DAT_WIFI_PERIOD_MS;
  const bool wifiChanged = _wifiStatusPrimed &&
                           (static_cast<uint8_t>(Wifi.mode()) != _lastWifiMode ||
                            static_cast<uint8_t>(Wifi.state()) != _lastWifiState);
  if (wifiDue || wifiChanged) {
    sendWifiStatus(nowMs);
  }

  // 其余遥测以会话就绪为前提；未握手时保持「未发过」，就绪后先补基线。
  if (!Cmd.isSessionReady()) {
    resetSessionPrimed();
    return;
  }

  // 0x80 DAT_BAT：30 s 周期 + 0.10 V 边沿；电压来自 GPIO8（5:1 分压）。
  const uint16_t batRaw = Sensor::batteryRaw();
  const bool batDue = !_batPrimed ||
                      static_cast<uint32_t>(nowMs - _lastBatAtMs) >=
                          DAT_BAT_PERIOD_MS;
  const uint16_t batDelta = batRaw > _lastBatRaw ? batRaw - _lastBatRaw
                                                 : _lastBatRaw - batRaw;
  const bool batEdge =
      _batPrimed && batDelta >= DAT_BAT_EDGE_RAW &&
      static_cast<uint32_t>(nowMs - _lastBatEdgeAtMs) >= DAT_EDGE_MIN_INTERVAL_MS;
  if (batDue || batEdge) {
    uint8_t payload[DAT_BAT_LEN];
    writeU16(payload, batRaw);
    Dat.add(DAT_BAT, payload, DAT_BAT_LEN);
    _lastBatAtMs = nowMs;
    _lastBatEdgeAtMs = nowMs;
    _lastBatRaw = batRaw;
    _batPrimed = true;
  }

  // 电量诊断文本仍保持 5 s 一条：方便实机无串口时定位 0xFFFF / 分压比错误。
  if (static_cast<uint32_t>(nowMs - _lastBatDiagMs) >= DAT_BAT_DIAG_PERIOD_MS) {
    _lastBatDiagMs = nowMs;
    char diag[96];
    if (batRaw == DAT_INVALID_U16) {
      snprintf(diag, sizeof(diag),
               "BAT raw=0xFFFF 未采到样本(GPIO8/分压/SENSOR_ENABLE)");
    } else {
      snprintf(diag, sizeof(diag), "BAT raw=%u -> %u.%02uV primed=%u",
               static_cast<unsigned>(batRaw), static_cast<unsigned>(batRaw / 100),
               static_cast<unsigned>(batRaw % 100),
               static_cast<unsigned>(_batPrimed ? 1 : 0));
    }
    Log.text(Logger::Level::Info, LOG_MOD_TEXT, diag);
  }

  // 0x82 DAT_WHEEL：红外测速（GPIO38 PCNT），500 ms 周期 + 0.25 r/s 边沿。
  if (Sensor::speedReady()) {
    const int16_t wheelRaw = Sensor::wheelRaw();
    const bool wheelDue = !_wheelPrimed ||
                          static_cast<uint32_t>(nowMs - _lastWheelAtMs) >=
                              DAT_WHEEL_PERIOD_MS;
    int32_t wheelDelta = static_cast<int32_t>(wheelRaw) - _lastWheelRaw;
    if (wheelDelta < 0) {
      wheelDelta = -wheelDelta;
    }
    const bool wheelEdge =
        _wheelPrimed && wheelRaw != DAT_INVALID_I16 &&
        wheelDelta >= DAT_WHEEL_EDGE_RAW &&
        static_cast<uint32_t>(nowMs - _lastWheelEdgeAtMs) >=
            DAT_EDGE_MIN_INTERVAL_MS;
    if (wheelDue || wheelEdge) {
      uint8_t payload[DAT_WHEEL_LEN];
      writeI16(payload, wheelRaw);
      Dat.add(DAT_WHEEL, payload, DAT_WHEEL_LEN);
      _lastWheelAtMs = nowMs;
      _lastWheelEdgeAtMs = nowMs;
      _lastWheelRaw = wheelRaw;
      _wheelPrimed = true;
    }
  }

  // 0x91 DAT_GIMBAL：100 ms，仅舵机已启用输出后推；上电静默期不发。
  if (Motion.servoOutputActive()) {
    const bool due = !_gimbalPrimed ||
                     static_cast<uint32_t>(nowMs - _lastGimbalAtMs) >=
                         DAT_GIMBAL_PERIOD_MS;
    if (due) {
      uint8_t payload[DAT_GIMBAL_LEN];
      writeI16(payload, Motion.servoPanDeg());
      writeI16(payload + 2, Motion.servoTiltDeg());
      Dat.add(DAT_GIMBAL, payload, DAT_GIMBAL_LEN);
      _lastGimbalAtMs = nowMs;
      _gimbalPrimed = true;
    }
  } else {
    _gimbalPrimed = false;
  }

  // 0x81 DAT_US：1 s 周期 + 5 cm 边沿；无效值（0xFFFF）不参与边沿比较。
  if (Ultrasonic::ready()) {
    const uint16_t usCm = Ultrasonic::distanceCm();
    const bool usDue = !_usPrimed ||
                       static_cast<uint32_t>(nowMs - _lastUsAtMs) >=
                           DAT_US_PERIOD_MS;
    const uint16_t usDelta = usCm > _lastUsCm ? usCm - _lastUsCm : _lastUsCm - usCm;
    const bool usEdge =
        _usPrimed && usCm != DAT_INVALID_U16 && _lastUsCm != DAT_INVALID_U16 &&
        usDelta >= DAT_US_EDGE_RAW &&
        static_cast<uint32_t>(nowMs - _lastUsEdgeAtMs) >= DAT_EDGE_MIN_INTERVAL_MS;
    if (usDue || usEdge) {
      uint8_t payload[DAT_US_LEN];
      writeU16(payload, usCm);
      Dat.add(DAT_US, payload, DAT_US_LEN);
      _lastUsAtMs = nowMs;
      _lastUsEdgeAtMs = nowMs;
      _lastUsCm = usCm;
      _usPrimed = true;
    }
  }
}

void TelemetryDataPublisher::sendWifiStatus(uint32_t nowMs) {
  uint8_t payload[DAT_WIFI_STATUS_LEN];
  payload[0] = static_cast<uint8_t>(Wifi.mode());
  payload[1] = static_cast<uint8_t>(Wifi.state());
  Wifi.localIpBytes(&payload[2]);
  writeU16(payload + 6,
           Wifi.state() == WifiState::Disconnected
               ? DAT_INVALID_U16
               : static_cast<uint16_t>(static_cast<int16_t>(Wifi.rssi())));
  Dat.add(DAT_WIFI_STATUS, payload, DAT_WIFI_STATUS_LEN);
  _lastWifiStatusAtMs = nowMs;
  _lastWifiMode = payload[0];
  _lastWifiState = payload[1];
  _wifiStatusPrimed = true;
}

TelemetryDataPublisher TelemetryData;
