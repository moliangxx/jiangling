/*
 * comm/cmd/CommandManager.cpp —— 命令执行与 DAT 调度
 *
 * 运行期命令与初始化命令（0xC4~0xCA）共用这一条 WiFi 链路：
 * App 实际走 TCP 8080 长连接（命令下行与 DAT/LOG 回程同一条连接）；
 * UDP 8081 仅保留为历史兼容入口，当前 App 不使用。
 * 蓝牙已于 2026-11-11 整体移除，不存在第二条执行路径。
 */
#include "CommandManager.h"

#include <cstring>

#include "../../ai/AiManager.h"
#include "../../config/Protocol.h"
#include "Cmd.h"
#include "../dat/Data.h"
#include "../log/Log.h"
#include "../../audio/Mic.h"
#include "../../audio/Record.h"
#include "../../audio/Speaker.h"
#include "../../motion/MotionManager.h"
#include "../subBoard/PeerLink.h"
#include "../../config/Pin.h"
#if TFT_ENABLE
#include "../../screen/TFT.h"
#endif
#include "../../sensor/Sensor.h"
#include "../../sensor/Ultrasonic.h"
#include "../wifi/Voice.h"
#include "../wifi/Wifi.h"

// 行为取舍开关（可单独关闭，不写死在逻辑里）：
// 通话期间收到 CMD_RECORD(0xD2) 拒收并打 W（忙），不打断正在进行的语音通话。
#ifndef RECORD_BLOCK_DURING_VOICE
#define RECORD_BLOCK_DURING_VOICE 1
#endif

using namespace JiangLingProtocol;

namespace {
// 仅用于拼屏幕上的 CMD 文本；主板 TFT 关闭（TFT_ENABLE=0）时连同调用点一起不参与编译。
#if TFT_ENABLE
String asText(uint8_t value) {
  return String(static_cast<unsigned int>(value));
}

// 命令码按协议原文显示为十六进制（如 0xEC），不做中文翻译（2026-11-26 屏幕横屏改版要求）。
String asHex(uint8_t value) {
  char buf[7];
  snprintf(buf, sizeof(buf), "0x%02X", static_cast<unsigned int>(value));
  return String(buf);
}
#endif

// 字节 → KB 上报；0xFFFE 为“极大值”占位，0xFFFF 保留给“无效”。
uint16_t memoryKb(size_t bytes) {
  const size_t kb = bytes / 1024;
  return kb >= DAT_INVALID_U16 ? static_cast<uint16_t>(DAT_INVALID_U16 - 1)
                               : static_cast<uint16_t>(kb);
}

// 命令的简单回复（2026-11-28，DAT_CMD_REPLY=0x9F）：[seq][result]。
// 只回结果码（0 失败 / 1 成功 / 2 未执行），失败原因一律写日志，不进本帧。
void sendCmdReply(uint8_t seq, uint8_t result) {
  uint8_t payload[DAT_CMD_REPLY_LEN];
  payload[0] = seq;
  payload[1] = result;
  Dat.add(DAT_CMD_REPLY, payload, DAT_CMD_REPLY_LEN);
}
}  // namespace

void CommandManager::begin() {
  // 运动层（电机驱动 + 舵机）由 main 在 Motion.begin() 里先行就绪。
  // 非动作命令只有 WiFi 一条入口，Cmd 的回调只注册这一份。
  Cmd.setActionHandler(&CommandManager::ActionThunk, this);
  // CMD_EXT familyId=1：稳定数据推送开关（数据.md §3.6 / 回复.md §0.6）。
  Cmd.registerExtHandler(JiangLingProtocol::EXT_FAMILY_STABLE_PUSH,
                         &CommandManager::ExtStablePushThunk, this);
  // 待办动作必须显式初始化：静态零初始化会让 _pendingAudioAction 等于 0，
  // 而 0 正是 AUDIO_TEST_STARTUP_CHIME，首条 DAT_ACK 之后会误播上电提示音。
  _pendingAudioAction = 0xFF;
  _pendingRecordSeconds = 0;
  _infoRoundPending = false;
  _pendingDisplayType = 0;
  _pendingDisplayValue = 0;
  _pendingDisplayValid = false;
  _lastBatAtMs = 0;
  _lastBatEdgeAtMs = 0;
  _lastBatDiagMs = 0;
  _lastWifiStatusAtMs = 0;
  _lastWheelAtMs = 0;
  _lastWheelEdgeAtMs = 0;
  _wheelPrimed = false;
  _lastWheelRaw = 0;
  _lastGimbalAtMs = 0;
  _gimbalPrimed = false;
  _lastUsAtMs = 0;
  _lastUsEdgeAtMs = 0;
  _usPrimed = false;
  _lastUsCm = 0xFFFF;
  _pushPhase = PushPhase::Idle;
  _announceStartMs = 0;
  _announceNextMs = 0;
  _lastStablePushMs = 0;
  for (uint8_t i = 0; i < 4; ++i) {
    _announceIp[i] = 0;
  }
  _announceWifiState = 0xFF;
  _snapInitStateValid = false;
  _snapEndpointValid = false;
  _snapDeviceIdValid = false;
  _snapClientIdValid = false;
  _snapActivationValid = false;
  _peerInfoPrimed = false;
  _lastPeerInfoAtMs = 0;
  _subInfoPrimed = false;
  _lastSubInfoAtMs = 0;
  _photoActive = false;
  _photoAppSeq = 0;
  _peerCmdSeq = 0;
  std::memset(&_lastPhoto, 0, sizeof(_lastPhoto));
  _lastPhoto.valid = false;
  _restartAtMs = 0;
}

void CommandManager::update() {
  const uint32_t nowMs = millis();
  // 传感器采样与窗口结算独立于网络：断链期间也要持续刷新，重连后首帧即真实值。
  Sensor::update(nowMs);
  Ultrasonic::update(nowMs);
  PeerLink::update(nowMs);
  // 板间 0xF2 回执 → App 的 0x93 / 0x8F（拍照链路，2026-11-27）。
  pollPeerCmdResult();
  // 超时自停与链路无关：断链时更要保证车停下来（120ms 计时在 MotionManager 内）。
  Motion.update(nowMs);
  pollInitCommit(nowMs);
  sendDatIfDue(nowMs);
}

void CommandManager::stopAll() {
  Motion.stopAll(millis());
  // 清掉 DAT_ACK 之后的待办动作，避免断链后还去启动录音/播放。
  _pendingAudioAction = 0xFF;
  _pendingRecordSeconds = 0;
  _infoRoundPending = false;
}

void CommandManager::onClientAttached() {
  // 2026-11-26 重连规则改为「直接丢弃」：每条新 TCP 连接都从零开始。
  // - 命令：清空待执行/去重表并复位会话标志，App 端命令序号从 0 重新开始；
  // - 数据队列、日志队列：整队清空，旧连接的残留一律不发，不补发、不续传；
  // - 缓存业务数据（初始化配置、配网参数、设备静态信息）不动。
  Cmd.clear();
  Cmd.resetSession();
  Dat.clear();
  Log.clear();
  _batPrimed = false;
  _wifiStatusPrimed = false;
  _wheelPrimed = false;
  _gimbalPrimed = false;
  _usPrimed = false;
  _peerInfoPrimed = false;
  // 0x92 的「已发过真实容量」标志也要复位：新会话重新等副板 0xF6 到位后再补发。
  _subInfoPrimed = false;
  _lastSubInfoAtMs = millis();
  // 新会话丢弃旧会话的在途拍照：副板回执回来时 App 已换会话，不再转给新连接。
  _photoActive = false;

  // 新 TCP 链路 = 新 App 会话：进入广播期，把稳定数据集重新推一轮，
  // 保证 App 重启 / 换手机 / 重连都能拿到地址与设备码（数据.md §3.6）。
  enterAnnounce(millis());
}

void CommandManager::enterAnnounce(uint32_t nowMs) {
  const bool wasAnnounce = (_pushPhase == PushPhase::Announce);
  _pushPhase = PushPhase::Announce;
  _announceStartMs = nowMs;
  _announceNextMs = nowMs;
  // 回到广播期时 UDP 8082 也回到 5 s 档，保证 App 重启后能尽快重新发现地址。
  Wifi.setDiscoveryStable(false);
  if (!wasAnnounce) {
    // 只在状态跃迁时留一行，稳定期内不重复刷屏。
    Serial.printf("[PUSH] 进入广播期：稳定数据集 1 s/轮，最长 %u ms\n",
                  static_cast<unsigned>(STABLE_ANNOUNCE_MAX_MS));
  }
}

void CommandManager::enterStable() {
  if (_pushPhase == PushPhase::Stable) {
    return;
  }
  _pushPhase = PushPhase::Stable;
  Wifi.setDiscoveryStable(true);
  Serial.printf("[PUSH] 进入稳定期：稳定数据改为变化即推，UDP 广播降为 %u ms\n",
                static_cast<unsigned>(WIFI_DISCOVERY_STABLE_INTERVAL_MS));
}

void CommandManager::onExtStablePush(const uint8_t* args, uint8_t argsLength) {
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

void CommandManager::ExtStablePushThunk(void* context, uint8_t seq,
                                        uint8_t familyId, const uint8_t* args,
                                        uint8_t argsLength) {
  (void)seq;
  (void)familyId;
  if (context == nullptr) {
    return;
  }
  static_cast<CommandManager*>(context)->onExtStablePush(args, argsLength);
}

void CommandManager::ActionThunk(void* context, uint8_t seq, uint8_t cmdType,
                                 const uint8_t* payload, uint8_t payloadLength) {
  static_cast<CommandManager*>(context)->execute(seq, cmdType, payload,
                                                 payloadLength);
}

void CommandManager::execute(uint8_t seq, uint8_t cmdType,
                             const uint8_t* payload, uint8_t payloadLength) {
  // 协议层校验（SEQ、会话、参数范围、去重）已在 Command::add() 完成，
  // DAT_ACK 也已在校验通过后先入队；这里只执行命令主体并记录回执之后要做的动作。
  // 执行失败只打 W 日志；确有异步终态的命令由本类或 MotionManager 补 0x8F。
  bool displayValid = true;
  uint8_t value = 0;
  uint8_t audioAction = 0xFF;  // 0xFF = 不触发播放
  uint8_t recordSeconds = 0;

  switch (cmdType) {
    case CMD_REQ_INFO:
      // DAT_INFO 在 DAT_ACK 之后补发一轮，由 applyPendingActions() 触发。
      _infoRoundPending = true;
      break;
    case CMD_AUDIO_TEST:
      value = payload[0];
      audioAction = payload[0];
      if (audioAction == AUDIO_TEST_STOP) {
        // 播放器是“排队写 DMA”模型，没有待播音时停止是空操作；只回执。
      } else if (!Speaker::isReady()) {
        // 音频初始化失败时拒收并保持不播放（不静默丢弃）。
        audioAction = 0xFF;
        displayValid = false;
        JL_LOGW(LOG_MOD_AUDIO, AUDIO_LOG_TEST_AUDIO_NOT_READY,
                LOG_SERIAL_TEXT("CMD_AUDIO_TEST rejected; audio not initialized."));
      } else if (Record::isBusy()) {
        audioAction = 0xFF;
        displayValid = false;
        JL_LOGW(LOG_MOD_AUDIO, AUDIO_LOG_TEST_RECORD_BUSY,
                LOG_SERIAL_TEXT("CMD_AUDIO_TEST rejected; recording/playback running."));
      }
      break;
    case CMD_VOLUME:
      value = payload[0];
      if (!Speaker::isReady()) {
        displayValid = false;
        JL_LOGW(LOG_MOD_SPEAKER, SPK_LOG_NOT_READY,
                LOG_SERIAL_TEXT("CMD_VOLUME rejected; speaker is not ready."));
      } else {
        Speaker::setVolume(payload[0]);
      }
      break;
    case CMD_RECORD:
      value = payload[0];
      if (!Record::isReady()) {
        displayValid = false;
        JL_LOGW(LOG_MOD_RECORD, REC_LOG_NOT_READY,
                LOG_SERIAL_TEXT("CMD_RECORD rejected; recording buffer not ready."));
      } else if (!Mic::isReady()) {
        displayValid = false;
        JL_LOGW(LOG_MOD_RECORD, REC_LOG_MIC_NOT_READY,
                LOG_SERIAL_TEXT("CMD_RECORD rejected; microphone is not ready."));
      } else if (Record::isBusy()) {
        displayValid = false;
        JL_LOGW(LOG_MOD_RECORD, REC_LOG_BUSY,
                LOG_SERIAL_TEXT("CMD_RECORD rejected; recording/playback running."));
#if RECORD_BLOCK_DURING_VOICE
      } else if (Voice::isActive()) {
        // 通话优先：录音会抢麦克风并打断对讲，直接回忙，不动通话状态。
        displayValid = false;
        JL_LOGW(LOG_MOD_RECORD, REC_LOG_BUSY,
                LOG_SERIAL_TEXT("CMD_RECORD rejected; voice call in progress."));
#endif
      } else if (payload[0] > Record::maxSeconds()) {
        displayValid = false;
        JL_LOGW(LOG_MOD_RECORD, REC_LOG_TOO_LONG,
                LOG_SERIAL_TEXT("CMD_RECORD seconds exceed buffer capacity."));
      } else {
        recordSeconds = payload[0];
      }
      break;
    case CMD_VOICE_CONTROL:
      // 语音按钮：只置 AI 标志，WSS/喇叭操作全部留给 AI 任务。
      value = payload[0];
      if (payload[0] > VOICE_CONTROL_PARAM_MAX) {
        displayValid = false;
        Serial.printf("[Command] CMD_VOICE_CONTROL 参数非法：%u\n",
                      static_cast<unsigned>(payload[0]));
      } else if (!Ai.isStarted()) {
        displayValid = false;
        JL_LOGW(LOG_MOD_AUDIO, AUDIO_LOG_TEST_AUDIO_NOT_READY,
                LOG_SERIAL_TEXT("CMD_VOICE_CONTROL rejected; AI channel not started."));
      } else if (payload[0] == VOICE_CONTROL_START) {
        Ai.wake();
      } else if (payload[0] == VOICE_CONTROL_STOP) {
        Ai.closeSession();
      } else {
        Ai.requestAbort();
      }
      break;
    case CMD_WIFI_STATUS:
      // 状态由 DAT_WIFI_STATUS(0x86) 上报，本命令只回 DAT_ACK。
      break;
    case CMD_WIFI_LIST:
      // 0xCE 查看：逐条回 DAT_WIFI_LIST(0x96)，全部发完再回一条 result=1 作为结束标志。
      // 只报 SSID，不回密码。
      {
        const uint8_t count = Wifi.storedCount();
        for (uint8_t index = 0; index < count; ++index) {
          String ssid;
          String password;
          if (!Wifi.storedAt(index, ssid, password)) {
            continue;
          }
          uint8_t entry[DAT_WIFI_LIST_MAX_LEN];
          entry[0] = count;
          entry[1] = index;
          uint8_t flags = 0;
          if (index == 0) {
            flags |= WIFI_LIST_FLAG_DEFAULT;
          }
          if (Wifi.isCurrentSsid(ssid)) {
            flags |= WIFI_LIST_FLAG_CONNECTED;
          }
          entry[2] = flags;
          uint8_t ssidLen = static_cast<uint8_t>(ssid.length());
          if (ssidLen > WIFI_SSID_MAX_BYTES) {
            ssidLen = WIFI_SSID_MAX_BYTES;
          }
          entry[3] = ssidLen;
          std::memcpy(entry + DAT_WIFI_LIST_HEADER_LEN, ssid.c_str(), ssidLen);
          Dat.add(DAT_WIFI_LIST, entry,
                  static_cast<uint8_t>(DAT_WIFI_LIST_HEADER_LEN + ssidLen));
        }
        sendCmdReply(seq, CMD_REPLY_OK);
      }
      break;
    case CMD_WIFI_ADD:
      // 0xCF 添加：只写存储，不立即换网（换网仍走 0xC5 + 0xC8；掉线后扫描匹配会自己试到）。
      // 同 SSID 覆盖密码；满 10 条或凭据非法回 result=0，原因由 Wifi/本类打日志。
      {
        uint8_t slot = 0;
        if (Wifi.storeAddFromPayload(payload, payloadLength, &slot)) {
          sendCmdReply(seq, CMD_REPLY_OK);
        } else {
          sendCmdReply(seq, CMD_REPLY_FAILED);
        }
      }
      break;
    case CMD_WIFI_DELETE:
      // 0xD5 删除：槽 0 是出厂默认，拒绝并回 result=2（未执行）；越界/写失败回 result=0。
      if (payload[0] == 0) {
        sendCmdReply(seq, CMD_REPLY_SKIPPED);
        JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
                LOG_SERIAL_TEXT("CMD_WIFI_DELETE skipped; default WiFi cannot be removed."));
      } else if (!Wifi.storeRemove(payload[0])) {
        sendCmdReply(seq, CMD_REPLY_FAILED);
      } else {
        sendCmdReply(seq, CMD_REPLY_OK);
      }
      break;
    case CMD_INIT_FACTORY_RESET:
      if (payloadLength != 1 || payload[0] != INIT_FACTORY_MAGIC) {
        displayValid = false;
        JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
                LOG_SERIAL_TEXT("CMD_INIT_FACTORY_RESET rejected; bad magic."));
      } else {
        Wifi.factoryReset();
        _restartAtMs = millis() + INIT_RESTART_DELAY_MS;
        if (_restartAtMs == 0) {
          _restartAtMs = 1;  // 0 保留为「不重启」
        }
      }
      break;
    case CMD_PHOTO:
      // 拍照（2026-11-27）：主板把命令经板间 0xF1 转给副板，副板满性能拍一张；
      // 照片本体由副板 WiFi 直连 `/photo/<id>` 给 App，不经串口/主板。
      // 这里只回 DAT_ACK（已收到）+ 异步 DAT_PHOTO_RESULT(0x93)（拍完的终态）。
      value = 0;
      // 2026-11-27：在线判定与实际链路解耦。原来看 PeerLink::ready()（要求 0xF3.flags.bit2 +
      // 端点就绪），视频走副板 WiFi 直连时这个条件可能一直不满足，导致「明明在线却报副板离线」。
      // 现在只要板间链路启用就下发 0xF1，真正的失败由 0xF2 回执 / 8 s 超时给出。
      if (!PeerLink::enabled()) {
        displayValid = false;
        uint8_t fail[DAT_PHOTO_RESULT_LEN];
        std::memset(fail, 0, sizeof(fail));
        fail[0] = CMD_PHOTO;
        fail[1] = 5;  // status=5 失败
        fail[2] = 8;  // err=8 副板离线（命令.md 错误码）
        Dat.add(DAT_PHOTO_RESULT, fail, DAT_PHOTO_RESULT_LEN);
        Cmd.pushActionState(seq, CMD_PHOTO, DAT_ACTION_FAILED,
                            DAT_ACTION_REASON_PEER_OFFLINE);
        JL_LOGW(LOG_MOD_DAT, DAT_LOG_REQ_REJECTED,
                LOG_SERIAL_TEXT("CMD_PHOTO rejected; peer link disabled."));
      } else if (_photoActive) {
        displayValid = false;
        Cmd.pushActionState(seq, CMD_PHOTO, DAT_ACTION_REJECTED,
                            DAT_ACTION_REASON_BUSY);
        JL_LOGW(LOG_MOD_DAT, DAT_LOG_REQ_REJECTED,
                LOG_SERIAL_TEXT("CMD_PHOTO rejected; photo already in flight."));
      } else {
        ++_peerCmdSeq;
        if (_peerCmdSeq == 0) {
          ++_peerCmdSeq;  // 0 保留给自动帧
        }
        if (!PeerLink::sendCmd(CMD_PHOTO, _peerCmdSeq)) {
          // 2026-11-28：sendCmd 失败只可能是「上一条 0xF1 还在途」，
          // 原先把这里也标成 PEER_OFFLINE，App 就显示「副板离线」——与实际不符。
          displayValid = false;
          uint8_t busy[DAT_PHOTO_RESULT_LEN];
          std::memset(busy, 0, sizeof(busy));
          busy[0] = CMD_PHOTO;
          busy[1] = 5;  // status=5 失败
          busy[2] = 5;  // err=5 副板忙（命令在途），不是离线
          Dat.add(DAT_PHOTO_RESULT, busy, DAT_PHOTO_RESULT_LEN);
          Cmd.pushActionState(seq, CMD_PHOTO, DAT_ACTION_REJECTED,
                              DAT_ACTION_REASON_BUSY);
          JL_LOGW(LOG_MOD_DAT, DAT_LOG_REQ_REJECTED,
                  LOG_SERIAL_TEXT("CMD_PHOTO send failed; peer link busy."));
        } else {
          _photoActive = true;
          _photoAppSeq = seq;
        }
      }
      break;
    case CMD_PHOTO_STATUS:
      // 0xCD：幂等只读，用最近一次结果缓存回答，不重新拍照、不占串口。
      // photoId 一致 → 重放缓存（成功含完整元数据；失败重放失败码）；否则 → err=6 图 ID 已失效。
      {
        const uint32_t queryId = (static_cast<uint32_t>(payload[0]) << 24) |
                                 (static_cast<uint32_t>(payload[1]) << 16) |
                                 (static_cast<uint32_t>(payload[2]) << 8) |
                                 static_cast<uint32_t>(payload[3]);
        if (_photoActive) {
          // 0xCD 查询命中「有拍照在途」：status=4 明确表示进行中，避免 App 误判为失败。
          const uint8_t zeroIp[4] = {0, 0, 0, 0};
          sendPhotoResult(4, 0, queryId, 0, 0, 0, 0, zeroIp, 0);
        } else if (_lastPhoto.valid && queryId != 0 && queryId == _lastPhoto.photoId) {
          sendPhotoResult(_lastPhoto.status, _lastPhoto.err, _lastPhoto.photoId,
                          _lastPhoto.bytes, _lastPhoto.width, _lastPhoto.height,
                          _lastPhoto.captureMs, _lastPhoto.ip, _lastPhoto.port);
        } else {
          const uint8_t zeroIp[4] = {0, 0, 0, 0};
          sendPhotoResult(5, 6, queryId, 0, 0, 0, 0, zeroIp, 0);
        }
      }
      break;
    default:
      break;
  }

  _pendingAudioAction = audioAction;
  _pendingRecordSeconds = recordSeconds;
  _pendingDisplayType = cmdType;
  _pendingDisplayValue = value;
  _pendingDisplayValid = displayValid;
}

void CommandManager::applyPendingActions() {
  // 音频自检：先回 DAT_ACK，再让播放器直接出声。Speaker::playTestTone 内部用 0 tick
  // 写 DMA，DMA 满时返回 0，不阻塞主循环。
  if (_pendingAudioAction == AUDIO_TEST_STARTUP_CHIME) {
    Speaker::playTestTone(880, 200);
  } else if (_pendingAudioAction == AUDIO_TEST_1KHZ) {
    Speaker::playTestTone(1000, 200);
  }
  _pendingAudioAction = 0xFF;

  // 录音：DAT_ACK 已发出，这里才开始采集；Record::update() 在 loop() 里推进，
  // 录满后自动回放，不需要 App 再发命令。
  if (_pendingRecordSeconds > 0) {
    const Record::StartCode startCode =
        Record::start(static_cast<uint16_t>(_pendingRecordSeconds));
    switch (startCode) {
      case Record::START_OK:
        break;
      case Record::START_BUSY:
        JL_LOGW(LOG_MOD_RECORD, REC_LOG_START_BUSY,
                LOG_SERIAL_TEXT("CMD_RECORD start failed; busy."));
        break;
      case Record::START_NO_MIC:
        JL_LOGW(LOG_MOD_RECORD, REC_LOG_START_NO_MIC,
                LOG_SERIAL_TEXT("CMD_RECORD start failed; no microphone."));
        break;
      case Record::START_TOO_LONG:
        JL_LOGW(LOG_MOD_RECORD, REC_LOG_START_TOO_LONG,
                LOG_SERIAL_TEXT("CMD_RECORD start failed; too long."));
        break;
      case Record::START_NO_BUFFER:
        JL_LOGW(LOG_MOD_RECORD, REC_LOG_START_NO_BUFFER,
                LOG_SERIAL_TEXT("CMD_RECORD start failed; no buffer."));
        break;
      default:
        break;
    }
  }
  _pendingRecordSeconds = 0;

  // DAT_INFO 只在握手后和 CMD_REQ_INFO 时各发一轮，不做周期发送。
  if (_infoRoundPending) {
    _infoRoundPending = false;
    sendDeviceInfoRound();
  }

  if (!_pendingDisplayValid) {
    return;
  }
  _pendingDisplayValid = false;

  // 屏幕在主板：TFT_ENABLE=0 时不组装屏幕文本，也不调用 TFT。
#if TFT_ENABLE
  // 命令码用协议原文十六进制（0xEB），参数值保持十进制；全程不做中文翻译。
  // 2026-11-28：原来用 itemOf() 取低 4 位，0xEB 会被显示成「CMD 0x0B」，已改为整字节。
  // 运动类（0xEB/0xEC/0xE5/0xE6 与 0xE0）不经过本类，屏幕由 MotionManager 直接写。
  String display = String("CMD ") + asHex(_pendingDisplayType);
  // 只有带数值参数的命令才显示 LEVEL/ANGLE；初始化命令与纯无参命令只显示 item。
  const bool hasParam =
      _pendingDisplayType == CMD_AUDIO_TEST || _pendingDisplayType == CMD_VOLUME ||
      _pendingDisplayType == CMD_RECORD;
  if (hasParam) {
    const bool isGimbal =
        _pendingDisplayType == CMD_PITCH || _pendingDisplayType == CMD_YAW;
    display += isGimbal ? String(" ANGLE=") : String(" LEVEL=");
    display += asText(_pendingDisplayValue);
  }
  TFT.showCommand(display);
#endif
}

void CommandManager::pollInitCommit(uint32_t nowMs) {
  // 2026-11-28：配网整组（0xC4/0xC5/0xC6/0xC8/0xC9）已废弃，换网不再由 App 触发；
  // 这里只保留 0xCA 的「回执先写出、再重启」这一件事。
  // 0xCA：回执已随上一轮 TCP 写出，这里再重启，保证 App 能收到回执。
  if (_restartAtMs != 0 && static_cast<int32_t>(nowMs - _restartAtMs) >= 0) {
    ESP.restart();
  }
}

void CommandManager::sendDatIfDue(uint32_t nowMs) {
  // 没有 TCP 客户端时不排队：重连后先补一条最新基线。
  if (!Wifi.hasTcpClient()) {
    _batPrimed = false;
    _wifiStatusPrimed = false;
    _wheelPrimed = false;
    _gimbalPrimed = false;
    _peerInfoPrimed = false;
    return;
  }

  // DAT_WIFI_STATUS（0x86）兼作回程心跳：只要 TCP 客户端在就发，**不要求会话已初始化**，
  // AP 模式同样发。客户端一连上立即一帧，之后每 5 s 一帧，mode/state 跳变立即补帧；
  // 因此任意 9 s 窗口内至少有一帧回程数据（见《数据.md》§2.2 / §5）。
  const uint8_t modeNow = static_cast<uint8_t>(Wifi.mode());
  const uint8_t stateNow = static_cast<uint8_t>(Wifi.state());
  const bool wifiDue =
      !_wifiStatusPrimed ||
      static_cast<uint32_t>(nowMs - _lastWifiStatusAtMs) >= DAT_SLOW_PERIOD_MS;
  const bool wifiChanged = _wifiStatusPrimed &&
                           (modeNow != _lastWifiMode || stateNow != _lastWifiState);
  if (wifiDue || wifiChanged) {
    sendWifiStatus(nowMs);
  }

  // 稳定数据集 S（0x87 / 0x88 / 0x8B / 0x8C / 0x8D）：由设备侧状态驱动，
  // 不受会话握手门禁（数据.md §3.6）。
  serviceStablePush(nowMs);

  // 其余遥测 DAT（0x80 / 0x81 / 0x82 / 0x8A）仍以会话就绪为前提。
  if (!Cmd.isSessionReady()) {
    _batPrimed = false;
    _wheelPrimed = false;
    _gimbalPrimed = false;
    return;
  }

  // DAT_BAT：PAYLOAD = [电压 u16 大端(0.01 V)]；电量百分比由 App 换算。
  // 电压来自 GPIO8 的 Voltage Sensor（5:1 分压 + 滑动平均），未采到样本时为 0xFFFF。
  const uint16_t batRaw = Sensor::batteryRaw();
  const bool batDue =
      !_batPrimed ||
      static_cast<uint32_t>(nowMs - _lastBatAtMs) >= DAT_SLOW_PERIOD_MS;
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

  // 电量诊断（2026-11-27）：实机接外接电源、看不到主板串口时，把原始采样推给 App。
  //   0xFFFF = ADC 一个样本都没采到（GPIO8 没接 / 分压没信号 / SENSOR_ENABLE=0）；
  //   其它值 = 0.01 V 原始值，能直接看出分压比是否算错（例如整机 8.4 V 却读到 1.2 V）。
  if (static_cast<uint32_t>(nowMs - _lastBatDiagMs) >= 5000) {
    _lastBatDiagMs = nowMs;
    char diag[96];
    if (batRaw == DAT_INVALID_U16) {
      snprintf(diag, sizeof(diag),
               "BAT raw=0xFFFF 未采到样本(GPIO8/分压/SENSOR_ENABLE)");
    } else {
      snprintf(diag, sizeof(diag), "BAT raw=%u -> %u.%02uV primed=%u",
               static_cast<unsigned>(batRaw),
               static_cast<unsigned>(batRaw / 100),
               static_cast<unsigned>(batRaw % 100),
               static_cast<unsigned>(_batPrimed ? 1 : 0));
    }
    Log.text(Logger::Level::Info, LOG_MOD_TEXT, diag);
  }

  // DAT_WHEEL：PAYLOAD = [单路转速 int16]，单位 0.01 r/s，0xFFFF 无效。
  // 本版只接左后轮一路（GPIO15），因此 LEN=2；不再填右轮占位值。
  if (Sensor::speedReady()) {
    const int16_t wheelRaw = Sensor::wheelRaw();
    const bool wheelDue =
        !_wheelPrimed ||
        static_cast<uint32_t>(nowMs - _lastWheelAtMs) >= DAT_WHEEL_PERIOD_MS;
    int32_t wheelDelta = static_cast<int32_t>(wheelRaw) - _lastWheelRaw;
    if (wheelDelta < 0) {
      wheelDelta = -wheelDelta;
    }
    const bool wheelEdge =
        _wheelPrimed && wheelRaw != DAT_INVALID_I16 &&
        wheelDelta >= DAT_WHEEL_EDGE_RAW &&
        static_cast<uint32_t>(nowMs - _lastWheelEdgeAtMs) >= DAT_EDGE_MIN_INTERVAL_MS;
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

  // DAT_GIMBAL (0x91)：PAYLOAD = [pan int16][tilt int16]，单位 1°，大端。
  // 仅在舵机已启用输出（首条 0xEC / 0xE5 / 0xE6 之后）时推送；上电静默期不发。
  if (Motion.servoOutputActive()) {
    const bool gimbalDue =
        !_gimbalPrimed ||
        static_cast<uint32_t>(nowMs - _lastGimbalAtMs) >= DAT_GIMBAL_PERIOD_MS;
    if (gimbalDue) {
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

  // DAT_US：PAYLOAD = [距离 u16 大端，cm]，0xFFFF 无效。
  // 500 ms 周期 + 5 cm 边沿；无效值不参与边沿比较，也不刷新基线。
  if (Ultrasonic::ready()) {
    const uint16_t usCm = Ultrasonic::distanceCm();
    const bool usDue =
        !_usPrimed ||
        static_cast<uint32_t>(nowMs - _lastUsAtMs) >= DAT_WHEEL_PERIOD_MS;
    const uint16_t usDelta = usCm > _lastUsCm ? usCm - _lastUsCm : _lastUsCm - usCm;
    const bool usEdge =
        _usPrimed && usCm != DAT_INVALID_U16 && _lastUsCm != DAT_INVALID_U16 &&
        usDelta >= DAT_US_EDGE_RAW &&
        static_cast<uint32_t>(nowMs - _lastUsEdgeAtMs) >= DAT_EDGE_MIN_INTERVAL_MS;
    if (usDue || usEdge) {
      uint8_t payload[2];
      writeU16(payload, usCm);
      Dat.add(DAT_US, payload, 2);
      _lastUsAtMs = nowMs;
      _lastUsEdgeAtMs = nowMs;
      _lastUsCm = usCm;
      _usPrimed = true;
    }
  }

  // 0x89 DAT_IR 已废弃（2026-11-13）：红外改为左后轮转速传感器，DO 走 GPIO15，
  // 转速统一由上面的 DAT_WHEEL 上报，这里不再产生任何帧。

  // DAT_VIDEO_ENDPOINT（0x88）已并入 serviceStablePush() 的稳定数据集。

  // 0x92 DAT_SUB_INFO：2026-11-27 改为「未拿到实测容量就每 5 s 重发」。
  // 原逻辑只在首次拿到 subFlashMb 时补发一次；如果 0xF6 一直没到（串口/接线问题），
  // App 会永远停在 0。现在持续重试，一旦 0xF6 到达就不再发（_subInfoPrimed）。
  if (PeerLink::enabled() && !_subInfoPrimed &&
      static_cast<uint32_t>(nowMs - _lastSubInfoAtMs) >= DAT_SLOW_PERIOD_MS) {
    sendSubInfoFrame();
    _lastSubInfoAtMs = nowMs;
    if (PeerLink::subFlashMb() != 0) {
      _subInfoPrimed = true;
    }
  }

  // DAT_PEER_INFO：副板**在线**（收到过 0xF3 心跳）就 5 s 转推副板内存。
  // 2026-11-27：门槛由 ready()（还要求端点 + flags.bit2）降到 online()——
  // 视频走副板 WiFi 直连时 ready 可能长期不满足，导致 App 一直看不到副板堆栈/内存。
  if (PeerLink::enabled() && PeerLink::online()) {
    const bool peerInfoDue =
        !_peerInfoPrimed ||
        static_cast<uint32_t>(nowMs - _lastPeerInfoAtMs) >= DAT_SLOW_PERIOD_MS;
    if (peerInfoDue) {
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

void CommandManager::serviceStablePush(uint32_t nowMs) {
  if (!Wifi.hasTcpClient()) {
    // 没有回程链路时不排队：重连后按广播期重新来一轮。
    _pushPhase = PushPhase::Idle;
    return;
  }

  // 触发源：WiFi 三态跳变（含重连成功 / 掉线）或出口 IP 变化 → 重开广播期。
  // 这些事件与 App 发没发命令无关（数据.md §3.6）。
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

  // 超时兜底：App 崩溃 / 丢包不发确认时，10 s 后自己退出广播期。
  if (_pushPhase == PushPhase::Announce &&
      static_cast<uint32_t>(nowMs - _announceStartMs) >= STABLE_ANNOUNCE_MAX_MS) {
    enterStable();
  }

  const bool roundDue = (_pushPhase == PushPhase::Announce) &&
                        static_cast<int32_t>(nowMs - _announceNextMs) >= 0;
  if (roundDue) {
    _announceNextMs = nowMs + STABLE_ANNOUNCE_PERIOD_MS;
  }
  // 稳定期的变化推送按 200 ms 合并；广播期每轮全推，不受限。
  const bool changeAllowed =
      static_cast<uint32_t>(nowMs - _lastStablePushMs) >=
      STABLE_CHANGE_MIN_INTERVAL_MS;

  // 与「上次实际发出」的字节比较：被队列挤掉的帧下一轮还会再触发。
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

  // 0x87 主板阶段 / 地址 / 网络三态（含 flags）。
  uint8_t p87[DAT_INIT_STATE_LEN];
  if (Wifi.buildInitStatePayload(p87)) {
    pushIfChanged(DAT_INIT_STATE, p87, DAT_INIT_STATE_LEN, _snapInitState,
                  _snapInitStateValid);
  }

  // 0x88 副板视频端点：state / ipv4 / port。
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

  // 0x8B 设备码（WiFi STA MAC）：运行期恒定，只在广播期推。
  uint8_t p8b[DAT_DEVICE_ID_LEN] = {0, 0, 0, 0, 0, 0};
  if (Wifi.macBytes(p8b)) {
    pushIfChanged(DAT_DEVICE_ID, p8b, DAT_DEVICE_ID_LEN, _snapDeviceId,
                  _snapDeviceIdValid);
  }

  // 0x8C Client-Id：运行期恒定，只在广播期推。
  const String clientId = Ai.clientId();
  if (clientId.length() == DAT_CLIENT_ID_LEN) {
    pushIfChanged(DAT_CLIENT_ID,
                  reinterpret_cast<const uint8_t*>(clientId.c_str()),
                  DAT_CLIENT_ID_LEN, _snapClientId, _snapClientIdValid);
  }

  // 0x8D 激活码：首次到达 / 改值时推（变化即推，稳定期同样生效）。
  const String actCode = Ai.activationCode();
  if (actCode.length() == DAT_AI_ACTIVATION_LEN) {
    pushIfChanged(DAT_AI_ACTIVATION,
                  reinterpret_cast<const uint8_t*>(actCode.c_str()),
                  DAT_AI_ACTIVATION_LEN, _snapActivation, _snapActivationValid);
  }
}

void CommandManager::sendWifiStatus(uint32_t nowMs) {
  uint8_t payload[DAT_WIFI_STATUS_LEN];
  payload[0] = static_cast<uint8_t>(Wifi.mode());
  payload[1] = static_cast<uint8_t>(Wifi.state());
  Wifi.localIpBytes(&payload[2]);
  // 未连网络时 RSSI 无意义，用 0xFFFF 表示不可用。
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

void CommandManager::sendDeviceInfoRound() {
  // DAT_INFO 拆成三个定长 TYPE，PAYLOAD 内不再带子类型字节。
  uint8_t version[DAT_INFO_VERSION_LEN];
  std::memset(version, 0, sizeof(version));
  version[0] = FW_MAJOR;
  version[1] = FW_MINOR;
  version[2] = FW_PATCH;
  version[3] = PROTOCOL_VERSION;
  // 型号固定 ASCII 16 B，不足补 0x00，不得含中文。
  std::memcpy(version + 4, MODEL_NAME, sizeof(MODEL_NAME) - 1);
  Dat.add(DAT_INFO_VERSION, version, DAT_INFO_VERSION_LEN);

  uint8_t power[DAT_INFO_POWER_LEN];
  power[0] = BATTERY_CELLS;
  power[1] = BATTERY_CHEMISTRY;
  writeU16(power + 2, WHEEL_DIAMETER_MM);  // 只报 mm，App 自行换算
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
  // 能力位图：屏幕按 TFT_ENABLE 置位；云台 / 超声按编译开关与副板握手情况置位。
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

  // 0x92 DAT_SUB_INFO：副板信息。型号是固定标识；容量与剩余全部来自副板 0xF6 / 0xF3
  // 的运行时实测值（2026-11-26 起不再用副板工程配置常量）。副板未上报时填 0，App 显示「—」。
  // 若此刻副板还没上报，_subInfoPrimed 保持 false，等数据到位在 sendDatIfDue() 里补发。
  sendSubInfoFrame();
  _subInfoPrimed = PeerLink::subFlashMb() != 0;

  // 一次性数据一轮：内存/日志统计只在这里发出（握手或 CMD_REQ_INFO 补拉）。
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

void CommandManager::sendSubInfoFrame() {
  // 0x92 DAT_SUB_INFO（LEN=16）：型号 8 B + Flash MB + PSRAM MB + PSRAM 剩余 KB + 堆剩余 KB。
  // 全部取副板运行时实测（0xF6 容量 / 0xF3 心跳）；未上报的项填 0，App 显示「—」。
  uint8_t subInfo[DAT_SUB_INFO_LEN];
  std::memset(subInfo, 0, sizeof(subInfo));
  std::memcpy(subInfo, "JL-Video", 8);
  writeU16(subInfo + 8, PeerLink::subFlashMb());
  writeU16(subInfo + 10, PeerLink::subPsramMb());
  writeU16(subInfo + 12, PeerLink::psramFreeKb());
  writeU16(subInfo + 14, PeerLink::heapFreeKb());
  Dat.add(DAT_SUB_INFO, subInfo, DAT_SUB_INFO_LEN);
}

void CommandManager::pollPeerCmdResult() {
  PeerLink::CmdResult result;
  if (!PeerLink::takeCmdResult(&result)) {
    return;
  }
  if (result.cmd != CMD_PHOTO) {
    return;  // 当前只下发拍照，其它命令忽略
  }

  const bool done = (result.status == 3);  // 副板 0xF2 status 3 = 完成
  const bool timeout = (result.status == 0xFE);
  uint8_t err = 0;
  uint32_t photoId = 0;
  uint32_t bytes = 0;
  uint16_t width = 0;
  uint16_t height = 0;
  uint16_t captureMs = 0;
  if (done && result.len >= 18) {
    err = result.payload[2];
    photoId = (static_cast<uint32_t>(result.payload[3]) << 24) |
              (static_cast<uint32_t>(result.payload[4]) << 16) |
              (static_cast<uint32_t>(result.payload[5]) << 8) |
              static_cast<uint32_t>(result.payload[6]);
    bytes = (static_cast<uint32_t>(result.payload[7]) << 24) |
            (static_cast<uint32_t>(result.payload[8]) << 16) |
            (static_cast<uint32_t>(result.payload[9]) << 8) |
            static_cast<uint32_t>(result.payload[10]);
    width = static_cast<uint16_t>((result.payload[11] << 8) | result.payload[12]);
    height = static_cast<uint16_t>((result.payload[13] << 8) | result.payload[14]);
    captureMs = static_cast<uint16_t>((result.payload[15] << 8) | result.payload[16]);
  } else if (timeout) {
    // 超时时再区分：有心跳但没回执 = 串口/副板任务超时(7)；连心跳都没有 = 副板离线(8)。
    err = PeerLink::online() ? 7 : 8;
  } else if (result.len >= 3) {
    err = result.payload[2];
  } else {
    err = 0xFF;
  }

  // 0x9A ACK_PHOTO（LEN=23）：副板地址由主板从 0xF4 缓存补齐，副板不自己报 IP。
  uint8_t ip[4] = {0, 0, 0, 0};
  uint16_t port = 0;
  PeerLink::endpoint(ip, &port);

  // 缓存最近一次结果（成功/失败都缓存），供 0xCD CMD_PHOTO_STATUS 重放。
  _lastPhoto.valid = true;
  _lastPhoto.status = done ? 3 : 5;
  _lastPhoto.err = err;
  _lastPhoto.photoId = photoId;
  _lastPhoto.bytes = bytes;
  _lastPhoto.width = width;
  _lastPhoto.height = height;
  _lastPhoto.captureMs = captureMs;
  std::memcpy(_lastPhoto.ip, ip, 4);
  _lastPhoto.port = port;

  sendPhotoResult(done ? 3 : 5, err, photoId, bytes, width, height, captureMs, ip, port);

  if (_photoActive) {
    // 用 App 侧的 SEQ 回 0x8F，App 的待确认队列才能按 seq 关单。
    const uint8_t state = done ? DAT_ACTION_DONE : DAT_ACTION_FAILED;
    const uint8_t reason = done ? DAT_ACTION_REASON_NONE
                                : (timeout ? DAT_ACTION_REASON_TIMEOUT
                                           : DAT_ACTION_REASON_HW_FAIL);
    Cmd.pushActionState(_photoAppSeq, CMD_PHOTO, state, reason);
    _photoActive = false;
  }
}

void CommandManager::sendPhotoResult(uint8_t status, uint8_t err, uint32_t photoId,
                                     uint32_t bytes, uint16_t width, uint16_t height,
                                     uint16_t captureMs, const uint8_t ip[4],
                                     uint16_t port) {
  // 0x9A ACK_PHOTO（LEN=23）：[0]cmdType [1]status [2]err [3~6]photoId [7~10]bytes
  // [11~12]w [13~14]h [15~16]captureMs [17~20]ipv4 [21~22]port。
  uint8_t payload[DAT_PHOTO_RESULT_LEN];
  std::memset(payload, 0, sizeof(payload));
  payload[0] = CMD_PHOTO;
  payload[1] = status;
  payload[2] = err;
  payload[3] = static_cast<uint8_t>(photoId >> 24);
  payload[4] = static_cast<uint8_t>(photoId >> 16);
  payload[5] = static_cast<uint8_t>(photoId >> 8);
  payload[6] = static_cast<uint8_t>(photoId);
  payload[7] = static_cast<uint8_t>(bytes >> 24);
  payload[8] = static_cast<uint8_t>(bytes >> 16);
  payload[9] = static_cast<uint8_t>(bytes >> 8);
  payload[10] = static_cast<uint8_t>(bytes);
  writeU16(payload + 11, width);
  writeU16(payload + 13, height);
  writeU16(payload + 15, captureMs);
  if (ip != nullptr) {
    std::memcpy(payload + 17, ip, 4);
  }
  writeU16(payload + 21, port);
  Dat.add(DAT_PHOTO_RESULT, payload, DAT_PHOTO_RESULT_LEN);
}

bool CommandManager::requestRecording() {  // 板子不能发 CMD；要录音只能发 DAT_REQ（请求码 2），由 App 映射成 CMD_REQ_RECORD。
  if (!Cmd.isSessionReady() || !Wifi.hasTcpClient()) {
    JL_LOGW(LOG_MOD_DAT, DAT_LOG_REQ_REJECTED,
            LOG_SERIAL_TEXT("DAT_REQ requires an initialized connection."));
    return false;
  }
  uint8_t payload[DAT_REQ_LEN];
  payload[0] = DAT_REQ_RECORD;
  payload[1] = 0;
  if (!Dat.add(DAT_REQ, payload, DAT_REQ_LEN)) {
    return false;
  }
  JL_LOGD(LOG_MOD_DAT, DAT_LOG_REQ_SENT, LOG_SERIAL_TEXT("DAT_REQ sent."));
  return true;
}

CommandManager CommandMgr;
