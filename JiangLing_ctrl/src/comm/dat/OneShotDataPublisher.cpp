/*
 * comm/dat/OneShotDataPublisher.cpp —— 一次性 / 会话态数据推送实现
 *
 * 代码从 CommandManager 里抽出，行为逐字节沿用原实现；只改调度归属：
 *   sendInfoRound() ← applyPendingActions() / WiFi 握手完成
 *   update()        ← CommandManager::update()
 */
#include "OneShotDataPublisher.h"

#include <cstring>

#include "../../ai/AiManager.h"
#include "../../config/Pin.h"
#include "../../motion/ServoControl.h"
#include "../../sensor/Ultrasonic.h"
#include "../cmd/Cmd.h"
#include "../log/Log.h"
#include "../subBoard/PeerLink.h"
#include "../wifi/Wifi.h"
#include "Data.h"

using namespace JiangLingProtocol;

constexpr char OneShotDataPublisher::MODEL_NAME[];

namespace {
// 字节 → KB 上报；0xFFFE 为“极大值”占位，0xFFFF 保留给“无效”。
uint16_t memoryKb(size_t bytes) {
  const size_t kb = bytes / 1024;
  return kb >= DAT_INVALID_U16 ? static_cast<uint16_t>(DAT_INVALID_U16 - 1)
                               : static_cast<uint16_t>(kb);
}
}  // namespace

void OneShotDataPublisher::begin() {
  Cmd.registerExtHandler(EXT_FAMILY_STABLE_PUSH, &ExtStablePushThunk, this);
}

void OneShotDataPublisher::reset(uint32_t nowMs) {
  _pushPhase = PushPhase::Idle;
  _announceStartMs = 0;
  _announceNextMs = 0;
  _lastStablePushMs = 0;
  std::memset(_announceIp, 0, sizeof(_announceIp));
  _announceWifiState = 0xFF;

  std::memset(_snapInitState, 0, sizeof(_snapInitState));
  std::memset(_snapEndpoint, 0, sizeof(_snapEndpoint));
  std::memset(_snapDeviceId, 0, sizeof(_snapDeviceId));
  std::memset(_snapClientId, 0, sizeof(_snapClientId));
  std::memset(_snapActivation, 0, sizeof(_snapActivation));
  _snapInitStateValid = false;
  _snapEndpointValid = false;
  _snapDeviceIdValid = false;
  _snapClientIdValid = false;
  _snapActivationValid = false;

  _subInfoPrimed = false;
  _lastSubInfoAtMs = nowMs;
  _peerInfoPrimed = false;
  _lastPeerInfoAtMs = 0;

  // 新 TCP 链路 = 新 App 会话：重新广播一轮稳定数据集并加快 UDP 发现。
  enterAnnounce(nowMs);
}

void OneShotDataPublisher::enterAnnounce(uint32_t nowMs) {
  const bool wasAnnounce = (_pushPhase == PushPhase::Announce);
  _pushPhase = PushPhase::Announce;
  _announceStartMs = nowMs;
  _announceNextMs = nowMs;
  Wifi.setDiscoveryStable(false);
  if (!wasAnnounce) {
    Serial.printf("[PUSH] 进入广播期：稳定数据集 1 s/轮，最长 %u ms\n",
                  static_cast<unsigned>(STABLE_ANNOUNCE_MAX_MS));
  }
}

void OneShotDataPublisher::enterStable() {
  if (_pushPhase == PushPhase::Stable) {
    return;
  }
  _pushPhase = PushPhase::Stable;
  Wifi.setDiscoveryStable(true);
  Serial.printf("[PUSH] 进入稳定期：稳定数据改为变化即推，UDP 广播降为 %u ms\n",
                static_cast<unsigned>(WIFI_DISCOVERY_STABLE_INTERVAL_MS));
}

void OneShotDataPublisher::onExtStablePush(const uint8_t* args,
                                           uint8_t argsLength) {
  if (args == nullptr || argsLength < 1) {
    Serial.printf("[PUSH] CMD_EXT(1) 参数非法 LEN=%u；忽略\n",
                  static_cast<unsigned>(argsLength));
    return;
  }
  const uint8_t op = args[0];
  if (op == EXT_STABLE_OP_CONFIRM) {
    enterStable();  // 幂等：重复确认不报错、不重复打印
  } else if (op == EXT_STABLE_OP_REANNOUNCE) {
    enterAnnounce(millis());
  } else {
    Serial.printf("[PUSH] CMD_EXT(1) 未知 op=%u；忽略\n",
                  static_cast<unsigned>(op));
  }
}

void OneShotDataPublisher::ExtStablePushThunk(void* context, uint8_t seq,
                                              uint8_t familyId,
                                              const uint8_t* args,
                                              uint8_t argsLength) {
  (void)seq;
  (void)familyId;
  if (context == nullptr) {
    return;
  }
  static_cast<OneShotDataPublisher*>(context)->onExtStablePush(args, argsLength);
}

void OneShotDataPublisher::update(uint32_t nowMs) {
  if (!Wifi.hasTcpClient()) {
    _pushPhase = PushPhase::Idle;
    return;
  }

  serviceStablePush(nowMs);

  // 副板信息属于会话态：仍以握手就绪为前提，断链复位由 reset() 完成。
  if (!Cmd.isSessionReady()) {
    return;
  }

  // 0x92：未拿到实测容量就每 5 s 重发；一旦 0xF6 到达就不再发。
  if (PeerLink::enabled() && !_subInfoPrimed &&
      static_cast<uint32_t>(nowMs - _lastSubInfoAtMs) >= DAT_SLOW_PERIOD_MS) {
    sendSubInfoFrame();
    _lastSubInfoAtMs = nowMs;
    if (PeerLink::subFlashMb() != 0) {
      _subInfoPrimed = true;
    }
  }

  // 0x8A：副板在线（收到过 0xF3）就 5 s 转推一次心跳里的内存。
  if (PeerLink::enabled() && PeerLink::online()) {
    const bool due = !_peerInfoPrimed ||
                     static_cast<uint32_t>(nowMs - _lastPeerInfoAtMs) >=
                         DAT_SLOW_PERIOD_MS;
    if (due) {
      uint8_t payload[DAT_PEER_INFO_LEN];
      writeU16(payload, PeerLink::psramFreeKb());
      writeU16(payload + 2, PeerLink::heapFreeKb());
      writeU16(payload + 4, PeerLink::heapTotalKb());
      Dat.add(DAT_PEER_INFO, payload, DAT_PEER_INFO_LEN);
      _lastPeerInfoAtMs = nowMs;
      _peerInfoPrimed = true;
    }
  } else {
    _peerInfoPrimed = false;
  }
}

void OneShotDataPublisher::serviceStablePush(uint32_t nowMs) {
  // 触发源：WiFi 三态跳变（含重连成功 / 掉线）或出口 IP 变化 → 重开广播期。
  uint8_t ipNow[4] = {0, 0, 0, 0};
  Wifi.localIpBytes(ipNow);
  const uint8_t wifiStateNow = static_cast<uint8_t>(Wifi.state());
  if (wifiStateNow != _announceWifiState ||
      std::memcmp(ipNow, _announceIp, sizeof(_announceIp)) != 0) {
    std::memcpy(_announceIp, ipNow, sizeof(_announceIp));
    _announceWifiState = wifiStateNow;
    enterAnnounce(nowMs);
  }
  if (_pushPhase == PushPhase::Idle) {
    enterAnnounce(nowMs);
  }

  // App 崩溃 / 丢包不发确认时，10 s 后自己退出广播期。
  if (_pushPhase == PushPhase::Announce &&
      static_cast<uint32_t>(nowMs - _announceStartMs) >= STABLE_ANNOUNCE_MAX_MS) {
    enterStable();
  }

  const bool roundDue = (_pushPhase == PushPhase::Announce) &&
                        static_cast<int32_t>(nowMs - _announceNextMs) >= 0;
  if (roundDue) {
    _announceNextMs = nowMs + STABLE_ANNOUNCE_PERIOD_MS;
  }
  const bool changeAllowed =
      static_cast<uint32_t>(nowMs - _lastStablePushMs) >=
      STABLE_CHANGE_MIN_INTERVAL_MS;

  auto pushIfChanged = [&](uint8_t type, const uint8_t* payload, uint8_t len,
                           uint8_t* snap, bool& valid) {
    const bool changed = !valid || std::memcmp(payload, snap, len) != 0;
    if (!roundDue && !(changed && changeAllowed)) {
      return;
    }
    Dat.add(type, payload, len);
    std::memcpy(snap, payload, len);
    valid = true;
    _lastStablePushMs = nowMs;
  };

  // 主板地址 / 阶段 / 网络三态（含 flags）。
  uint8_t p87[DAT_INIT_STATE_LEN];
  if (Wifi.buildInitStatePayload(p87)) {
    pushIfChanged(DAT_INIT_STATE, p87, DAT_INIT_STATE_LEN, _snapInitState,
                  _snapInitStateValid);
  }

  // 副板地址 / 视频端点。
  uint8_t peerIp[4] = {0, 0, 0, 0};
  uint16_t peerPort = 0;
  PeerLink::endpoint(peerIp, &peerPort);
  uint8_t p88[DAT_VIDEO_ENDPOINT_LEN];
  p88[0] = PeerLink::ready() ? 1 : 0;
  for (uint8_t i = 0; i < 4; ++i) {
    p88[1 + i] = peerIp[i];
  }
  writeU16(p88 + 5, peerPort);
  pushIfChanged(DAT_VIDEO_ENDPOINT, p88, DAT_VIDEO_ENDPOINT_LEN, _snapEndpoint,
                _snapEndpointValid);

  // AI 信息：设备码 / Client-Id / 激活码。
  uint8_t p8b[DAT_DEVICE_ID_LEN] = {0, 0, 0, 0, 0, 0};
  if (Wifi.macBytes(p8b)) {
    pushIfChanged(DAT_DEVICE_ID, p8b, DAT_DEVICE_ID_LEN, _snapDeviceId,
                  _snapDeviceIdValid);
  }

  const String clientId = Ai.clientId();
  if (clientId.length() == DAT_CLIENT_ID_LEN) {
    pushIfChanged(DAT_CLIENT_ID,
                  reinterpret_cast<const uint8_t*>(clientId.c_str()),
                  DAT_CLIENT_ID_LEN, _snapClientId, _snapClientIdValid);
  }

  const String actCode = Ai.activationCode();
  if (actCode.length() == DAT_AI_ACTIVATION_LEN) {
    pushIfChanged(DAT_AI_ACTIVATION,
                  reinterpret_cast<const uint8_t*>(actCode.c_str()),
                  DAT_AI_ACTIVATION_LEN, _snapActivation, _snapActivationValid);
  }
}

void OneShotDataPublisher::sendInfoRound() {
  // DAT_INFO 拆成三个定长 TYPE，PAYLOAD 内不再带子类型字节。
  uint8_t version[DAT_INFO_VERSION_LEN];
  std::memset(version, 0, sizeof(version));
  version[0] = FW_MAJOR;
  version[1] = FW_MINOR;
  version[2] = FW_PATCH;
  version[3] = PROTOCOL_VERSION;
  std::memcpy(version + 4, MODEL_NAME, sizeof(MODEL_NAME) - 1);
  Dat.add(DAT_INFO_VERSION, version, DAT_INFO_VERSION_LEN);

  uint8_t power[DAT_INFO_POWER_LEN];
  power[0] = BATTERY_CELLS;
  power[1] = BATTERY_CHEMISTRY;
  writeU16(power + 2, WHEEL_DIAMETER_MM);
  power[4] = MAX_GEAR_PERCENT;
  Dat.add(DAT_INFO_POWER, power, DAT_INFO_POWER_LEN);

  const uint32_t flashBytes = ESP.getFlashChipSize();
  const uint32_t psramBytes = ESP.getPsramSize();
  const uint16_t flashMb =
      flashBytes == 0 ? DAT_INVALID_U16
                      : static_cast<uint16_t>(flashBytes / (1024UL * 1024UL));
  const uint16_t psramKb = psramBytes == 0 ? 0 : memoryKb(psramBytes);

  uint8_t storage[DAT_INFO_STORAGE_LEN];
  writeU16(storage, flashMb);
  writeU16(storage + 2, psramKb);
  uint16_t caps = 0;
#if TFT_ENABLE
  caps |= CAP_DISPLAY;
#endif
#if GIMBAL_ENABLE
  caps |= CAP_GIMBAL;
#endif
#if ULTRASONIC_ENABLE
  caps |= CAP_US;
#endif
  writeU16(storage + 4, caps);
  Dat.add(DAT_INFO_STORAGE, storage, DAT_INFO_STORAGE_LEN);

  // 副板信息：容量 / 剩余全部取副板 0xF6 / 0xF3 的运行时实测值。
  sendSubInfoFrame();
  _subInfoPrimed = PeerLink::subFlashMb() != 0;
  _lastSubInfoAtMs = millis();

  // 主板内存 / 日志统计快照，与本轮静态信息同发。
  const uint32_t psramSize = ESP.getPsramSize();
  const uint16_t ramFree = memoryKb(ESP.getFreeHeap());
  const uint16_t ramMin = memoryKb(ESP.getMinFreeHeap());
  const uint16_t psramFree =
      psramSize > 0 ? memoryKb(ESP.getFreePsram()) : DAT_INVALID_U16;
  const uint16_t psramMin =
      psramSize > 0 ? memoryKb(ESP.getMinFreePsram()) : DAT_INVALID_U16;
  const uint32_t uptimeSeconds = millis() / 1000;
  const uint32_t logDropped = Log.droppedCount();

  uint8_t memory[DAT_MEM_LEN];
  writeU16(memory, ramFree);
  writeU16(memory + 2, psramFree);
  writeU16(memory + 4, ramMin);
  writeU16(memory + 6, psramMin);
  writeU16(memory + 8, static_cast<uint16_t>(uptimeSeconds >> 16));
  writeU16(memory + 10, static_cast<uint16_t>(uptimeSeconds & 0xFFFFU));
  const uint16_t logPending = Log.pendingCount();
  memory[12] = logPending > 0xFF ? 0xFF : static_cast<uint8_t>(logPending);
  memory[13] = 0xFF;
  writeU16(memory + 14, logDropped > 0xFFFEU ? static_cast<uint16_t>(0xFFFE)
                                             : static_cast<uint16_t>(logDropped));
  Dat.add(DAT_MEM, memory, DAT_MEM_LEN);
}

void OneShotDataPublisher::sendSubInfoFrame() {
  uint8_t subInfo[DAT_SUB_INFO_LEN];
  std::memset(subInfo, 0, sizeof(subInfo));
  std::memcpy(subInfo, "JL-Video", 8);
  writeU16(subInfo + 8, PeerLink::subFlashMb());
  writeU16(subInfo + 10, PeerLink::subPsramMb());
  writeU16(subInfo + 12, PeerLink::psramFreeKb());
  writeU16(subInfo + 14, PeerLink::heapFreeKb());
  Dat.add(DAT_SUB_INFO, subInfo, DAT_SUB_INFO_LEN);
}

OneShotDataPublisher OneShotData;
