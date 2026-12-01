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
#include "../dat/OneShotDataPublisher.h"
#include "../dat/TelemetryDataPublisher.h"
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

// main.cpp 的启动摘要（[BOOT] 里程碑文本），会话建立后作为 LOG 帧发 App。
extern const char* bootSummaryText();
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
  // DAT 推送两条入口：一次性 / 会话态 + 持续性遥测；本类不再持有任何 DAT 状态。
  OneShotData.begin();
  TelemetryData.begin();
  // 待办动作必须显式初始化：静态零初始化会让 _pendingAudioAction 等于 0，
  // 而 0 正是 AUDIO_TEST_STARTUP_CHIME，首条 DAT_ACK 之后会误播上电提示音。
  _pendingAudioAction = 0xFF;
  _pendingRecordSeconds = 0;
  _infoRoundPending = false;
  _pendingDisplayType = 0;
  _pendingDisplayValue = 0;
  _pendingDisplayValid = false;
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
  // 板间 0xF2 回执 → App 的 0x9A / 0x8F（拍照链路，2026-11-27）。
  pollPeerCmdResult();
  // 超时自停与链路无关：断链时更要保证车停下来（120ms 计时在 MotionManager 内）。
  Motion.update(nowMs);
  pollInitCommit(nowMs);
  // 两类 DAT 推送统一从这里驱动，入口收束到一处。
  OneShotData.update(nowMs);
  TelemetryData.update(nowMs);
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

  // 2026-12-01：启动阶段的 [BOOT] 里程碑发生在 TCP 连接之前，原会被上面的 clear() 抹掉。
  // 清完后立刻把启动摘要作为一条文本日志入队，握手成功后 App 即可在日志页看到
  // 「TFT/WiFi/AUDIO/VOICE 各阶段 OK/FAIL」，电池供电拔串口时也能确认启动是否正常。
  const char* bootSummary = bootSummaryText();
  if (bootSummary != nullptr && bootSummary[0] != '\0') {
    JL_LOGTI(bootSummary);
  }

  // 两类 DAT 的首帧基线 / 稳定数据集快照都按新会话重置。
  const uint32_t nowMs = millis();
  OneShotData.reset(nowMs);
  TelemetryData.reset(nowMs);

  // 新会话丢弃旧会话的在途拍照：副板回执回来时 App 已换会话，不再转给新连接。
  _photoActive = false;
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
    OneShotData.sendInfoRound();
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
