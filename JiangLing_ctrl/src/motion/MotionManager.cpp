/*
 * motion/MotionManager.cpp —— 运动统筹实现
 *
 * 只有一套执行路径：Cmd 校验通过后同步回调 execute()，这里直接写电机；
 * 0xEB 的新帧覆盖旧帧，120ms 内没有新帧由 update() 停车。
 */
#include "MotionManager.h"

#include <Arduino.h>

#include "../comm/cmd/Cmd.h"
#include "../comm/log/Log.h"
#include "../config/Pin.h"
#include "../config/Protocol.h"
#include "../screen/TFT.h"
#include "Motor.h"

using namespace JiangLingProtocol;

void MotionManager::begin(uint32_t nowMs) {
  // 电机输出层：先把 STBY 拉低、PWM 归零，完成前不会有任何输出。
  Motor::begin();
  _motion.begin(nowMs);
  // 舵机默认启用（GIMBAL_ENABLE=1）：配置 PWM 并输出；=0 时只维护角度、不碰引脚。
  _servo.begin(nowMs);
  _vectorActive = false;
  _lastVectorMs = nowMs;
  _movePending = false;
  _pendingDrive = 0;
  _pendingTurn = 0;
  _lastMoveApplyMs = nowMs;
  _gimbalPending = false;
  _pendingPanDir = 0;
  _pendingTiltDir = 0;
  _lastGimbalApplyMs = nowMs;
  _lastMoveSeq = 0;
  _lastMoveRaw[0] = MOVE_PAYLOAD_BIAS;
  _lastMoveRaw[1] = MOVE_PAYLOAD_BIAS;
#if MOTOR_SELFTEST_ENABLE
  _selfTestStep = -1;
  _selfTestStepMs = nowMs;
  _selfTestMidDumped = false;
  Serial.println("[MOTOR][SELFTEST] enabled: L-FWD, L-REV, R-FWD, R-REV, BOTH-FWD, BOTH-REV, STOP @1500ms");
#endif
  // 动作类命令从 Cmd 直接投递到本类，不经过 CommandManager。
  Cmd.setMotionHandler(&MotionManager::ActionThunk, this);
}

namespace {
// 2026-11-28 台架自检表：每步同时给出左右轮目标百分比（0 = 该侧不出力）。
// 顺序刻意先「单侧」后「双侧」：单侧能直接看出是哪一路线/驱动有问题。
#if MOTOR_SELFTEST_ENABLE
struct SelfTestStep {
  const char* name;
  int left;
  int right;
};
constexpr SelfTestStep SELFTEST_STEPS[] = {
    {"L-FWD", 60, 0},      {"L-REV", -60, 0},    {"R-FWD", 0, 60},
    {"R-REV", 0, -60},     {"BOTH-FWD", 60, 60}, {"BOTH-REV", -60, -60},
    {"STOP", 0, 0},
};
constexpr uint8_t SELFTEST_COUNT =
    static_cast<uint8_t>(sizeof(SELFTEST_STEPS) / sizeof(SELFTEST_STEPS[0]));
constexpr uint32_t SELFTEST_STEP_MS = 1500;
#endif

// 2026-11-28 新差速规范（按用户五个算例）：
//   d=|前后|、t=|转向|（0~100），dir=前进方向符号；
//   d>0：外轮 = d，内轮 = d×(100−t)/100（四舍五入）——转向侧减速；
//   d=0 且 t>0：外轮 = t，内轮 = 0 —— 原地只让外轮走；
//   转向侧：trn>0（载荷>128）= 右转 → 内轮是右轮；trn<0 = 左转 → 内轮是左轮。
void composeWheels(int fwd, int trn, int* leftPercent, int* rightPercent) {
  const int d = fwd >= 0 ? fwd : -fwd;
  const int t = trn >= 0 ? trn : -trn;
  if (d == 0 && t == 0) {
    *leftPercent = 0;
    *rightPercent = 0;
    return;
  }
  const int dir = fwd < 0 ? -1 : 1;
  int outer = d;
  int inner = 0;
  if (d > 0) {
    outer = d;
    inner = (d * (100 - t) + 50) / 100;
  } else {
    outer = t;
    inner = 0;
  }
  if (t == 0) {
    *leftPercent = dir * outer;
    *rightPercent = dir * outer;
    return;
  }
  bool turnRight = trn > 0;
#if MOTION_TURN_INVERT_ON_REVERSE
  if (fwd < 0) {
    turnRight = !turnRight;  // 倒车镜像转向（默认关闭，待实车确认）
  }
#endif
  if (turnRight) {
    *leftPercent = dir * outer;
    *rightPercent = dir * inner;
  } else {
    *leftPercent = dir * inner;
    *rightPercent = dir * outer;
  }
}
}  // namespace

void MotionManager::update(uint32_t nowMs) {
#if MOTOR_SELFTEST_ENABLE
  // 台架自检独占输出：期间不接受 0xEB/0xE0，也不走 120 ms 自停逻辑。
  selfTestTick(nowMs);
  return;
#endif
  // 2026-11-27「最新覆盖」：0xEB / 0xEC 只在缓存里留最后一帧，按 VECTOR_APPLY_MS 落地。
  // 网络侧一次读到多帧时，中间帧被覆盖丢弃，不会出现「执行完队列里 10 帧才轮到最新指令」。
  if (_movePending &&
      static_cast<uint32_t>(nowMs - _lastMoveApplyMs) >= VECTOR_APPLY_MS) {
    _movePending = false;
    _lastMoveApplyMs = nowMs;
    int leftPercent = 0;
    int rightPercent = 0;
    composeWheels(_pendingDrive, _pendingTurn, &leftPercent, &rightPercent);
    _motion.wheels(leftPercent, rightPercent, nowMs);
    // 2026-11-28 取证：把「载荷 → 合成后的左右轮百分比」打出来（走文本日志推到 App）。
    // 只在两轴变化且距上次 ≥200ms 时打一行，避免 20ms 节拍刷屏。
    static int s_loggedDrive = 0x7FFF;
    static int s_loggedTurn = 0x7FFF;
    static uint32_t s_vecLogMs = 0;
    if ((_pendingDrive != s_loggedDrive || _pendingTurn != s_loggedTurn) &&
        static_cast<uint32_t>(nowMs - s_vecLogMs) >= 200) {
      s_loggedDrive = _pendingDrive;
      s_loggedTurn = _pendingTurn;
      s_vecLogMs = nowMs;
      // 2026-11-28 四层取证（一行看全，专门查负值在哪一步被吃掉）：
      //   rx   = 线上两个原始载荷字节（28,128 就是 d=-100,T=0）
      //   fwd/turn = moveDelta() 的返回值（带符号）
      //   L/R  = composeWheels() 合成后的有符号百分比
      //   pwm  = MotionControl 换算出的 0~255 幅值（方向由 L/R 的符号决定，这里只剩幅值）
      char vecText[160];
      snprintf(vecText, sizeof(vecText),
               "MOTOR seq=%u rx=%u,%u fwd=%d turn=%d -> L=%d R=%d pwm=%u/%u",
               static_cast<unsigned>(_lastMoveSeq),
               static_cast<unsigned>(_lastMoveRaw[0]),
               static_cast<unsigned>(_lastMoveRaw[1]),
               _pendingDrive, _pendingTurn, leftPercent, rightPercent,
               static_cast<unsigned>(_motion.leftPwm()),
               static_cast<unsigned>(_motion.rightPwm()));
      JL_LOGTI(vecText);
      // 第四层：引脚真实电平（含取反之后的结果）。与上一行同一节拍，
      // 读回是 IN1=1/IN2=0/STBY=1/PWM=1023 才说明代码这一层已经写对。
      char pinText[96];
      Motor::formatPins(pinText, sizeof(pinText));
      JL_LOGTI(pinText);
    }
    if (_pendingDrive == 0 && _pendingTurn == 0) {
      _vectorActive = false;
    } else {
      _vectorActive = true;
      _lastVectorMs = nowMs;
    }
  }
  if (_gimbalPending &&
      static_cast<uint32_t>(nowMs - _lastGimbalApplyMs) >= VECTOR_APPLY_MS) {
    _gimbalPending = false;
    _lastGimbalApplyMs = nowMs;
    _servo.move(_pendingPanDir, _pendingTiltDir, nowMs);
  }
  // 离散命令仍是 MotionControl 内的 1000ms 兜底（本轮未改）。
  if (_motion.update(nowMs)) {
    JL_LOGD(LOG_MOD_MOTOR, MOTOR_LOG_TIMEOUT_AUTO_STOP,
            LOG_SERIAL_TEXT("Motion: no discrete frame in 1000 ms; auto stop."));
  }
  // 连续动作 120ms 覆盖模型：期间没有新帧就停车。
  if (_vectorActive &&
      static_cast<uint32_t>(nowMs - _lastVectorMs) >= VECTOR_HOLD_MS) {
    _vectorActive = false;
    _motion.stop(nowMs);
    JL_LOGD(LOG_MOD_MOTOR, MOTOR_LOG_TIMEOUT_AUTO_STOP,
            LOG_SERIAL_TEXT("Motion: no vector frame in 120 ms; auto stop."));
  }
  // 云台流式命令同样按 120ms 无新帧置停（角度保持、不回中）。
  if (_servo.update(nowMs)) {
    JL_LOGD(LOG_MOD_MOTOR, MOTOR_LOG_TIMEOUT_AUTO_STOP,
            LOG_SERIAL_TEXT("Gimbal: no vector frame in 120 ms; auto stop."));
  }
}

void MotionManager::stopAll(uint32_t nowMs) {
  // 清向量计时，避免 120ms 到点再停一次、再打一条日志。
  _vectorActive = false;
  // 停止优先：缓存里还没落地的旧帧一并作废，防止停完又被 20ms 节拍重启。
  _movePending = false;
  _gimbalPending = false;
  _motion.stop(nowMs);
  _servo.stop(nowMs);
}

#if MOTOR_SELFTEST_ENABLE
void MotionManager::selfTestTick(uint32_t nowMs) {
  if (_selfTestStep >= SELFTEST_COUNT) {
    return;
  }
  if (_selfTestStep < 0) {
    _selfTestStep = 0;
    _selfTestStepMs = nowMs;
    _selfTestMidDumped = false;
    Motor::setPercent(SELFTEST_STEPS[0].left, SELFTEST_STEPS[0].right);
    Motor::dumpPins(SELFTEST_STEPS[0].name);
    return;
  }
  const uint32_t elapsed = static_cast<uint32_t>(nowMs - _selfTestStepMs);
  // 中段补打一次：如果某个脚在启动后被别的模块抢回去，这一行会与起始行不一致。
  if (!_selfTestMidDumped && elapsed >= SELFTEST_STEP_MS / 2) {
    _selfTestMidDumped = true;
    Motor::dumpPins(SELFTEST_STEPS[_selfTestStep].name);
  }
  if (elapsed < SELFTEST_STEP_MS) {
    return;
  }
  ++_selfTestStep;
  _selfTestStepMs = nowMs;
  _selfTestMidDumped = false;
  if (_selfTestStep >= SELFTEST_COUNT) {
    return;  // 最后一步就是 STOP，已落地，之后不再写任何输出
  }
  Motor::setPercent(SELFTEST_STEPS[_selfTestStep].left,
                    SELFTEST_STEPS[_selfTestStep].right);
  Motor::dumpPins(SELFTEST_STEPS[_selfTestStep].name);
}
#endif

void MotionManager::ActionThunk(void* context, uint8_t seq, uint8_t cmdType,
                                const uint8_t* payload, uint8_t payloadLength) {
  static_cast<MotionManager*>(context)->execute(seq, cmdType, payload,
                                                payloadLength);
}

void MotionManager::execute(uint8_t seq, uint8_t cmdType,
                            const uint8_t* payload, uint8_t payloadLength) {
  // 协议层校验（SEQ、会话、参数范围、去重）已在 Command::add() 完成，
  // DAT_ACK 也已先入队；这里只执行动作主体，执行结果走 0x8F（本类只在舵机拒绝时补）。
  (void)seq;
  (void)payloadLength;
  const uint32_t nowMs = millis();

  switch (cmdType) {
    case CMD_STOP:
      // 停止最高优先：立即停，清目标与计时，不等超时。
      stopAll(nowMs);
      return;
    case CMD_FORWARD:
    case CMD_BACK:
    case CMD_LEFT:
    case CMD_RIGHT: {
      const uint8_t level = payload[0];
      // 离散命令接管输出，之前的向量计时与缓存作废。
      _vectorActive = false;
      _movePending = false;
      _motion.discrete(cmdType, level, nowMs);
      return;
    }
    case CMD_MOVE: {
      // 2026-11-28 新载荷：两字节均为「偏置 128 的无符号」。
      // payload[0]：前后（27~127 后退，129~229 前进）；payload[1]：转向（27~127 左，129~229 右）。
      // 合法性已在 Cmd::add() 校验（0~26 / 230~255 整帧丢弃），这里只解码。
      const int fwd = moveDelta(payload[0]);
      const int trn = moveDelta(payload[1]);
      // 2026-11-28 取证：收到什么就显示什么（TYPE + 两个原始载荷字节），
      // 屏幕 `CMD EB 228 128` 与 App 记录里的 `TYPE 0xEB · 载荷 E4 80` 一一对应。
      _lastMoveSeq = seq;
      _lastMoveRaw[0] = payload[0];
      _lastMoveRaw[1] = payload[1];
#if TFT_ENABLE
      char screenText[24];
      snprintf(screenText, sizeof(screenText), "CMD EB %u %u",
               static_cast<unsigned>(payload[0]),
               static_cast<unsigned>(payload[1]));
      TFT.showCommand(String(screenText));
#endif
      _pendingDrive = fwd;
      _pendingTurn = trn;
      _movePending = true;
      if (fwd == 0 && trn == 0) {
        // (128,128) 等价停车：清计时（仍走节拍执行一次 0/0）。
        _vectorActive = false;
      } else {
        _vectorActive = true;
        _lastVectorMs = nowMs;
      }
      return;
    }
    case CMD_GIMBAL_VECTOR: {
      // 向量步进：只取符号，每帧各轴 1°；与 0xEB 同频，120 ms 无新帧即停。
      // 2026-11-27：与 0xEB 一样只留最新一帧，20ms 节拍执行，不逐帧排队。
      _pendingPanDir = static_cast<int8_t>(payload[0]);
      _pendingTiltDir = static_cast<int8_t>(payload[1]);
      _gimbalPending = true;
#if TFT_ENABLE
      char screenText[24];
      snprintf(screenText, sizeof(screenText), "CMD EC %d %d",
               static_cast<int>(_pendingPanDir), static_cast<int>(_pendingTiltDir));
      TFT.showCommand(String(screenText));
#endif
      return;
    }
    case CMD_PITCH:
      // 位置型命令保留：0~255 → 0~180°，显式设置，不参与流式控制。
      _gimbalPending = false;  // 位置命令优先，丢掉还没落地的向量帧
      _servo.setPitchRaw(payload[0]);
      return;
    case CMD_YAW:
      _gimbalPending = false;
      _servo.setYawRaw(payload[0]);
      return;
    default:
      return;
  }
}

MotionManager Motion;
