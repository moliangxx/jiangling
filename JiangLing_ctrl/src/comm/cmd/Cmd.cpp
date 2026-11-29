
#include "Cmd.h"

#include <Arduino.h>

#include "../dat/Data.h"
#include "../log/Log.h"

using namespace JiangLingProtocol;

Command::Command()
    : _recentSeqs{},
      _recentCount(0),
      _recentIndex(0),
      _isInit(true),
      _isSessionInitialized(false),
      _infoRoundPending(false),
      _applyPending(false),
      _handler(nullptr),
      _context(nullptr),
      _motionHandler(nullptr),
      _motionContext(nullptr),
      _extEntries{},
      _extCount(0),
      _extDropLogMs(0) {
}

void Command::setActionHandler(ActionHandler handler, void* context) {
  _handler = handler;
  _context = context;
}

void Command::setMotionHandler(ActionHandler handler, void* context) {
  _motionHandler = handler;
  _motionContext = context;
}

bool Command::registerExtHandler(uint8_t familyId, ExtHandler handler,
                                 void* context) {
  // 预留的 familyId 分派入口；当前没有登记任何,表满即拒绝（启动期调用）。
  if (handler == nullptr || _extCount >= CMD_EXT_FAMILY_CAPACITY) {
    return false;
  }
  _extEntries[_extCount].familyId = familyId;
  _extEntries[_extCount].handler = handler;
  _extEntries[_extCount].context = context;
  ++_extCount;
  return true;
}

bool Command::isActionType(uint8_t cmdType) {
  // 只有调速、方向、执行类走动作层；音频/录音/配网/信息仍在 CommandManager。
  switch (cmdType) {
    case CMD_STOP:
    // 2026-11-28：0xE1~0xE4 四条离散运动命令已废弃（移动统一走 0xEB CMD_MOVE），
    // 不再是动作类型；到 add() 里统一回 reason=4，不执行。
    case CMD_MOVE:
    case CMD_GIMBAL_VECTOR:
    case CMD_PITCH:
    case CMD_YAW:
      return true;
    default:
      return false;
  }
}

void Command::add(uint8_t seq, uint8_t cmdType, const uint8_t* payload,
                  uint8_t payloadLength) {
  // 0x00 CMD_EXT 与 CMD 共用同一个入口（LEN 合法性已由 payloadLengthValid 校验）。
  if (cmdType == CMD_EXT) {
    handleExt(seq, payload, payloadLength);
    return;
  }

  if (cmdType == CMD_SESSION_INIT) {
    handleSessionInit(seq, payload);
    return;
  }

  if (seq == SEQ_INIT) {
    // SEQ=0 只属于 CMD_SESSION_INIT；B 类日志已随蓝牙移除停用，这里只回执。
    pushDatAck(seq, cmdType, DAT_ACK_INVALID);
    return;
  }

  if (cmdType == CMD_QUERY_SEQ) {
    handleQuerySeq(seq, payload);
    return;
  }

  switch (cmdType) {
    case CMD_STOP:
      break;
    // 2026-11-28：0xE1~0xE4 已废弃（移动只保留 0xEB）。旧 App 仍可能发，
    // 一律回 reason=4（参数/命令非法），不执行、不写运动日志。
    case CMD_FORWARD:
    case CMD_BACK:
    case CMD_LEFT:
    case CMD_RIGHT:
      pushDatAck(seq, cmdType, DAT_ACK_INVALID);
      JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
              LOG_SERIAL_TEXT("CMD: 0xE1~0xE4 deprecated; use CMD_MOVE 0xEB."));
      return;
    // 0xEB / 0xEC 是流式两分量命令（轮盘 drive+turn、云台 pan+tilt）。
    // 长度校验已由 Protocol.payloadLengthValid 完成，这里必须放行，
    // 否则会落到 default 被当成「未登记 TYPE」整帧丢弃。
    case CMD_MOVE:
    case CMD_GIMBAL_VECTOR:
    case CMD_PITCH:
    case CMD_YAW:
    case CMD_REQ_INFO:
    case CMD_AUDIO_TEST:
    case CMD_VOLUME:
    case CMD_RECORD:
    // 0xD4 语音控制：LEN 已由 Protocol 校验，参数范围在下面单独判断。
    case CMD_VOICE_CONTROL:
    // 运行期命令走同一条 WiFi 链路，统一交给 CommandManager 执行。
    case CMD_WIFI_STATUS:
    // 2026-11-28 WiFi 存储管理三命令（查看 / 添加 / 删除）：只读写 NVS，不换网。
    // 回复用 DAT_CMD_REPLY(0x9F)：[seq][result]。
    case CMD_WIFI_LIST:
    case CMD_WIFI_ADD:
    case CMD_WIFI_DELETE:
    case CMD_INIT_FACTORY_RESET:
    // 0xCC 拍照：LEN=0 已由 Protocol 校验；执行体在 CommandManager::execute()。
    case CMD_PHOTO:
    // 0xCD 拍照状态查询：LEN=4（photoId），幂等只读。
    case CMD_PHOTO_STATUS:
      break;
    // 2026-11-28：配网整组废弃（只保留 0xCF 添加网络直接写存储）。
    //   0xC4 暂存模式 / 0xC5·0xC6 写 RAM 凭据 / 0xC8 提交换网 / 0xC9 查询初始化，
    //   这四条是「手填 SSID+密码再提交」的旧路径，与新存储模型冲突（旧路径不改 NVS、
    //   断电即忘，且换网会拆回程 TCP）。旧 App 仍可能发，一律回 reason=4，
    //   并回一帧 DAT_CMD_REPLY result=2（未执行），不换网、不写任何凭据。
    case CMD_WIFI_MODE:
    case CMD_WIFI_STA_CONFIG:
    case CMD_WIFI_AP_CONFIG:
    case CMD_INIT_COMMIT:
    case CMD_INIT_STATUS: {
      pushDatAck(seq, cmdType, DAT_ACK_INVALID);
      const uint8_t reply[DAT_CMD_REPLY_LEN] = {seq, CMD_REPLY_SKIPPED};
      Dat.add(DAT_CMD_REPLY, reply, DAT_CMD_REPLY_LEN);
      JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
              LOG_SERIAL_TEXT("Provisioning CMD deprecated; use CMD_WIFI_ADD 0xCF."));
      return;
    }
    case CMD_BLE_CONTROL:
      // 0xCB 已废弃（2026-11-11 蓝牙整体移除）：编号保留不复用，
      // 任意 LEN/PAYLOAD 一律回 reason=3，不执行、不写日志。
      pushDatAck(seq, cmdType, DAT_ACK_UNREGISTERED);
      return;
    case CMD_LEFT_SHIFT:
    case CMD_RIGHT_SHIFT:
      // 本固件按差速轮实现，麦轮横移命令不在支持列表内。
      pushDatAck(seq, cmdType, DAT_ACK_UNSUPPORTED);
      JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_LEN_INVALID,
                  LOG_SERIAL_TEXT("CMD: mecanum shift CMD is not implemented."));
      return;
    case CMD_REQ_RECORD:
      // 录音改由 CMD_RECORD 触发；本命令只保留编号，不执行。
      pushDatAck(seq, cmdType, DAT_ACK_UNREGISTERED);
      JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_LEN_INVALID,
                  LOG_SERIAL_TEXT("CMD: CMD_REQ_RECORD is not implemented."));
      return;
    default:
      // 未登记 TYPE 在解析阶段就整帧丢弃，这里只是防御性兜底。
      Serial.printf("[CMD][DROP] CMD=0x%02X SEQ=%u reason=unknown-type\n", cmdType, seq);
      pushDatAck(seq, cmdType, DAT_ACK_UNREGISTERED);
      JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_LEN_INVALID,
                  LOG_SERIAL_TEXT("CMD: unknown CMD item."));
      return;
  }

  // 音频自检的参数只允许 0/1/2；其他值明确回 reason=2，不能静默丢弃。
  if (cmdType == CMD_AUDIO_TEST && payload[0] > AUDIO_TEST_PARAM_MAX) {
    pushDatAck(seq, cmdType, DAT_ACK_INVALID);
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
                LOG_SERIAL_TEXT("CMD: CMD_AUDIO_TEST param is invalid (0/1/2)."));
    return;
  }

  // 音量只允许 0~100，录音只允许 1~10 秒；越界回 reason=2 并写日志。
  if (cmdType == CMD_VOLUME && payload[0] > VOLUME_PARAM_MAX) {
    pushDatAck(seq, cmdType, DAT_ACK_INVALID);
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
                LOG_SERIAL_TEXT("CMD: CMD_VOLUME param exceeds 100."));
    return;
  }
  if (cmdType == CMD_RECORD &&
      (payload[0] < RECORD_SECONDS_MIN || payload[0] > RECORD_SECONDS_MAX)) {
    pushDatAck(seq, cmdType, DAT_ACK_INVALID);
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
                LOG_SERIAL_TEXT("CMD: CMD_RECORD seconds out of range (1~10)."));
    return;
  }
  // 语音控制只允许 0=开始 / 1=停止 / 2=只打断。
  if (cmdType == CMD_VOICE_CONTROL && payload[0] > VOICE_CONTROL_PARAM_MAX) {
    pushDatAck(seq, cmdType, DAT_ACK_INVALID);
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
                LOG_SERIAL_TEXT("CMD: CMD_VOICE_CONTROL param is invalid (0/1/2)."));
    return;
  }

  // 2026-11-28：CMD_MOVE 两字节都必须是合法码（128 中位；27~127 / 129~229 有效）。
  // 0~26 与 230~255 是非法码：整帧丢弃、**不夹取**，回 reason=4。
  if (cmdType == CMD_MOVE &&
      (!moveByteValid(payload[0]) || !moveByteValid(payload[1]))) {
    pushDatAck(seq, cmdType, DAT_ACK_INVALID);
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
            LOG_SERIAL_TEXT("CMD: CMD_MOVE payload byte out of 27~229 (bias 128)."));
    return;
  }

  if (!_isSessionInitialized && cmdType != CMD_STOP) {
    // 取证日志：未握手时除 STOP 外整条丢弃。App 侧若看到这条，说明 0xC0 没握上，
    // 轮盘 0xEB 全部被吞，只剩松手的 0xE0 能执行。
    Serial.printf("[CMD][DROP] CMD=0x%02X SEQ=%u reason=session-not-initialized\n",
                  cmdType, seq);
    pushDatAck(seq, cmdType, DAT_ACK_NOT_HANDSHAKEN);
    return;
  }

  // 0xCA 是唯一剩下的初始化类命令（清存储到出厂默认并重启），不参与去重。
  // 其余配网命令（0xC4/0xC5/0xC6/0xC8/0xC9）已在上面整组废弃。
  const bool provisioning = cmdType == CMD_INIT_FACTORY_RESET;
  if (!provisioning && isRecent(seq)) {
    // 重复 SEQ 不重放，但回执照回「已收到」。
    Serial.printf("[CMD][DROP] CMD=0x%02X SEQ=%u reason=duplicate-seq\n", cmdType, seq);
    pushDatAck(seq, cmdType, DAT_ACK_OK);
    return;
  }

  if (!provisioning) {
    remember(seq);
  }
  _isInit = false;

  // 「收到即回」：DAT_ACK 必须先入队，再执行 handler，不能等执行结果。
  pushDatAck(seq, cmdType, DAT_ACK_OK);
  // 回执写出后由 Wifi 取走标志，再执行「先回复再动作」的待办。
  _applyPending = true;

  // 命令主体由两层分担：动作类投递给 MotionManager，其余由 CommandManager 提供。
  // 两个回调都是在同一调用栈同步执行，不排队、不等待。
  if (isActionType(cmdType)) {
    if (_motionHandler != nullptr) {
      _motionHandler(_motionContext, seq, cmdType, payload, payloadLength);
    }
  } else if (_handler != nullptr) {
    _handler(_context, seq, cmdType, payload, payloadLength);
  }
}

bool Command::pushActionState(uint8_t seq, uint8_t cmdType, uint8_t state,
                              uint8_t reason) {
  // DAT_ACTION_STATE：PAYLOAD = [cmdType][seq][state][reason]。
  // 队列满就返回 false，交给调用方下一轮重试；不做阻塞等待。
  const uint8_t payload[DAT_ACTION_STATE_LEN] = {cmdType, seq, state, reason};
  return Dat.add(DAT_ACTION_STATE, payload, DAT_ACTION_STATE_LEN);
}

bool Command::consumeInfoRound() {
  const bool pending = _infoRoundPending;
  _infoRoundPending = false;
  return pending;
}

bool Command::consumeApplyPending() {
  const bool pending = _applyPending;
  _applyPending = false;
  return pending;
}

void Command::clear() {
  _infoRoundPending = false;
  _applyPending = false;
  clearDedup();
}

void Command::resetSession() {
  _isSessionInitialized = false;
}

bool Command::isSessionReady() const {
  return _isSessionInitialized;
}

void Command::handleSessionInit(uint8_t seq, const uint8_t* payload) {
  if (seq != SEQ_INIT) {
    pushDatAck(seq, CMD_SESSION_INIT, DAT_ACK_INVALID);
    return;
  }

  if (payload[0] != PROTOCOL_VERSION) {
    _isSessionInitialized = false;
    pushDatAck(SEQ_INIT, CMD_SESSION_INIT, DAT_ACK_INVALID);
    JL_LOGW(LOG_MOD_SYSTEM, SYS_LOG_SESSION_VERSION_MISMATCH,
                LOG_SERIAL_TEXT("CMD: protocol version mismatch."));
    return;
  }

  const bool resetDone = _isInit;
  if (resetDone) {
    // 只清 CMD 去重表；LOG/DAT 的 SEQ 计数器不归零，避免撞上 App 端去重窗口。
    clearDedup();
  }
  _isSessionInitialized = true;
  _infoRoundPending = true;

  // 0xC0 的 DAT_ACK 固定 seq=0；旧 ACK 的 resetDone 改由 0x8F 的 state 表达：
  // 只有真正清过去重窗口才补一帧 DONE（App 收不到即表示未复位）。
  pushDatAck(SEQ_INIT, CMD_SESSION_INIT, DAT_ACK_OK);
  if (resetDone) {
    pushActionState(SEQ_INIT, CMD_SESSION_INIT, DAT_ACTION_DONE,
                    DAT_ACTION_REASON_NONE);
  }
  // 握手 DAT_ACK 之后紧接一轮 DAT_INFO（版本→电源→存储），由发送层在发完回执后触发。
  JL_LOGI(LOG_MOD_SYSTEM, SYS_LOG_SESSION_INIT_OK,
           LOG_SERIAL_TEXT("CMD_SESSION_INIT ok."));
}

void Command::handleQuerySeq(uint8_t seq, const uint8_t* payload) {
  if (!_isSessionInitialized) {
    pushDatAck(seq, CMD_QUERY_SEQ, DAT_ACK_NOT_HANDSHAKEN);
    return;
  }

  const uint8_t targetSeq = payload[0];
  const bool hit = isRecent(targetSeq);
  // 查询结果（命中/未命中）不再占用回执状态，只回「已收到」并保留诊断日志。
  pushDatAck(seq, CMD_QUERY_SEQ, DAT_ACK_OK);

  if (!isRecent(seq)) {
    remember(seq);
    _isInit = false;
  }
  JL_LOGD(LOG_MOD_SYSTEM,
            hit ? SYS_LOG_QUERY_SEQ_HIT : SYS_LOG_QUERY_SEQ_MISS,
            LOG_SERIAL_TEXT("CMD_QUERY_SEQ handled."));
}

void Command::handleExt(uint8_t seq, const uint8_t* payload,
                        uint8_t payloadLength) {
  // payloadLengthValid() 已保证 2~252；这里只做防御。
  if (payloadLength < CMD_EXT_MIN_LEN) {
    pushDatAck(seq, CMD_EXT, DAT_ACK_INVALID);
    return;
  }

  const uint8_t familyId = payload[0];
  const uint8_t flags = payload[1];
  const bool wantAck = (flags & CMD_EXT_FLAG_WANT_ACK) != 0;

  for (uint8_t index = 0; index < _extCount; ++index) {
    if (_extEntries[index].familyId == familyId &&
        _extEntries[index].handler != nullptr) {
      if (wantAck) {
        pushDatAck(seq, CMD_EXT, DAT_ACK_OK);
      }
      _extEntries[index].handler(_extEntries[index].context, seq, familyId,
                                 payload + 2,
                                 static_cast<uint8_t>(payloadLength - 2));
      return;
    }
  }

  // 当前没有登记任何 familyId：wantAck 时回 reason=3，并限速留痕（1 条/秒）。
  if (wantAck) {
    pushDatAck(seq, CMD_EXT, DAT_ACK_UNREGISTERED);
  }
  const uint32_t nowMs = millis();
  if (_extDropLogMs == 0 || nowMs - _extDropLogMs >= 1000) {
    _extDropLogMs = nowMs;
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_EXT_UNKNOWN_FAMILY,
            LOG_SERIAL_TEXT("CMD_EXT: unregistered familyId; rejected."));
  }
}

void Command::remember(uint8_t seq) {
  _recentSeqs[_recentIndex] = seq;
  _recentIndex = static_cast<uint8_t>(
      (_recentIndex + 1) % CMD_DEDUPLICATION_SIZE);
  if (_recentCount < CMD_DEDUPLICATION_SIZE) {
    ++_recentCount;
  }
}

void Command::clearDedup() {
  _recentCount = 0;
  _recentIndex = 0;
}

bool Command::pushDatAck(uint8_t seq, uint8_t cmdType, uint8_t reason) {
  // DAT_ACK：PAYLOAD = [cmdType][seq][reason][0]，LEN 固定 4。
  // 帧由 Dat 统一按 DAT 自己的 SEQ 组包，与其它 DAT 上报共用出口。
  const uint8_t payload[DAT_ACK_LEN] = {cmdType, seq, reason, 0};
  return Dat.add(DAT_ACK, payload, DAT_ACK_LEN);
}

bool Command::isRecent(uint8_t seq) const {
  for (uint8_t index = 0; index < _recentCount; ++index) {
    if (_recentSeqs[index] == seq) {
      return true;
    }
  }
  return false;
}

Command Cmd;
