/*
 * motion/MotionManager.h —— 运动统筹（电机驱动 + 舵机控制）
 * 链路：Wifi → Command → CommandManager → MotionManager → MotionControl → Motor
 *                                                            └→ ServoControl
 *
 * 职责：
 *   1. 上层统筹：初始化电机输出（Motor）与舵机（ServoControl），
 *      作为 Cmd 的动作回调执行动作类命令（0xE0 / 0xEB / 0xEC）；
 *   2. 连续动作 0xEB「收帧即执行」：Cmd::add() 在同一调用栈同步回调本类，
 *      这里直接合成左右轮并写电机，不再等 20 ms 落地节拍（2026-11-30 优化）。
 *      多次回调的最终状态天然等于最后一帧，与「最新覆盖」语义等价、延迟为零；
 *      120 ms 内没有新帧就自动停车（VECTOR_HOLD_MS 只在本类定义一处）；
 *   3. 离散命令由 MotionControl 的 1000 ms 兜底；
 *   4. 舵机归本类所有：0xEC 同帧直接步进（每条命令 1°，只取符号定方向），
 *      0xE5/0xE6 位置型命令保留；不做软件限位、不拒绝请求。
 *
 * 边界：
 *   不解析协议、不组回执、不碰 WiFi、不排队等待；只做整数换算与 PWM 写。
 */
#ifndef JIANGLING_MOTION_MANAGER_H
#define JIANGLING_MOTION_MANAGER_H

#include <stdint.h>

#include "MotionControl.h"
#include "ServoControl.h"

class MotionManager {
  public:
    // 连续动作有效期：120ms 内没有新帧即停车（覆盖模型，不做排队/补间）。
    static constexpr uint32_t VECTOR_HOLD_MS = 120;
    // 2026-11-30：删除原 VECTOR_APPLY_MS=20 的「落地节拍」。
    // Cmd::add() 本就在收帧的同一调用栈同步回调 execute()，逐帧直接写电机即可；
    // 一次 TCP 读里来了 N 帧就写 N 次，最后一帧胜出，与旧「只落地最新 1 帧」等价，
    // 但端到端延迟从最多 20 ms 降到 0。操控属于低延迟命令，不再经过任何缓冲。

    // 2026-11-28 待实车确认：倒车时转向是否需要镜像（像汽车倒车打方向）。
    // 0 = 不镜像（默认，左右转向与前进一致）；1 = 倒车时左右转向取反。
    // 只影响合成后的左右轮分配，不改载荷定义。
#ifndef MOTION_TURN_INVERT_ON_REVERSE
#define MOTION_TURN_INVERT_ON_REVERSE 0
#endif

    // ==================== 2026-11-28 台架自检开关 ====================
    // 1 = 上电不做正常运动控制，改成自动按顺序点动：
    //     L正转 → L反转 → R正转 → R反转 → 两侧正转 → 两侧反转 → 停，每步 1.5 s。
    //     每步都用 Motor::dumpPins() 打 8 条信号脚的真实电平，用来区分
    //     「代码没写」「被别的模块抢脚」「线/驱动坏」三种情况。
    // 0 = 正式固件行为，本开关不产生任何影响（默认）。
    // 台架测试时也可在 platformio.ini 加 -DMOTOR_SELFTEST_ENABLE=1，不必改代码。
#ifndef MOTOR_SELFTEST_ENABLE
#define MOTOR_SELFTEST_ENABLE 0
#endif

    // 电机输出与舵机一并就绪，并注册 Cmd 的动作回调。
    void begin(uint32_t nowMs);
    // 主循环调用：离散超时兜底 + 120ms 覆盖计时，全程非阻塞。
    // 注意：0xEB/0xEC 已在 execute() 里同步落地，这里只负责超时停车，不写电机。
    void update(uint32_t nowMs);
    // 立即停轮；舵机同步停转（角度保持）。
    void stopAll(uint32_t nowMs);

    // 舵机输出状态与当前命令角度（0x91 DAT_GIMBAL 用）；首条云台命令前 active=false。
    bool servoOutputActive() const {
      return _servo.outputActive();
    }
    int16_t servoPanDeg() const {
      return _servo.panDeg();
    }
    int16_t servoTiltDeg() const {
      return _servo.tiltDeg();
    }

    // Cmd 的动作回调：同步执行，不阻塞。
    static void ActionThunk(void* context, uint8_t seq, uint8_t cmdType,
                            const uint8_t* payload, uint8_t payloadLength);

  private:
    void execute(uint8_t seq, uint8_t cmdType, const uint8_t* payload,
                 uint8_t payloadLength);

#if MOTOR_SELFTEST_ENABLE
    // 台架自检：按固定顺序单侧/双侧点动，期间完全接管输出，不响应 0xEB/0xE0。
    void selfTestTick(uint32_t nowMs);
    int _selfTestStep;         // -1 = 还没开始；>= 步数 = 已结束
    uint32_t _selfTestStepMs;  // 本步开始的时刻
    bool _selfTestMidDumped;   // 本步中段是否已补打一次电平（抓「后来被抢脚」）
#endif

    MotionControl _motion;
    ServoControl _servo;

    // 120ms 覆盖计时：只在最近一帧 0xEB 非全 0 时有效。
    bool _vectorActive;
    uint32_t _lastVectorMs;

    // 2026-11-30：原 _movePending / _gimbalPending 及其节拍计时已删除。
    // 0xEB/0xEC 在 execute() 里同步合成并写输出，无需缓存；120ms 自停只看 _lastVectorMs。

    // 2026-11-28 屏幕/日志取证：最近一条 0xEB 的 SEQ 与两个**原始载荷字节**。
    // 屏幕直接显示 `CMD EB <第0字节> <第1字节>`，和 App 侧 TX 日志逐字节对得上。
    uint8_t _lastMoveSeq;
    uint8_t _lastMoveRaw[2];
};

extern MotionManager Motion;

#endif  // JIANGLING_MOTION_MANAGER_H
