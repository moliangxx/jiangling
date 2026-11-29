/*
 * motion/ServoControl.h —— 舵机两轴控制（0xEC 向量步进 + 0xE5/0xE6 绝对角度）
 *
 * 职责：
 *   1. 0xEC 按「向量命令」处理：每条命令让对应轴转动 STEP_DEG（1°），
 *      只取 PAYLOAD 的符号作方向，接收频率与移动命令 0xEB 一致（25 Hz）；
 *   2. 软件不再做角度/行程 clamp，也不拒绝超范围请求：收到多少就走多少，
 *      物理极限由舵机自身决定；脉宽仍按已标定的 500~2500 µs 输出；
 *   3. 超过 GIMBAL_STREAM_TIMEOUT_MS（与移动命令同一窗口）没有新帧即置停，
 *      角度保持、不回中；0xE5 / 0xE6 位置型命令保留，可显式设定角度。
 *   4. 2026-11-26：上电不再输出脉宽。begin() 只把 GPIO13/14 钉在低电平，
 *      LEDC 与第一条脉宽推迟到**第一条云台命令**（0xEC / 0xE5 / 0xE6）才启用，
 *      避免上电自动顶到行程端点；急停/断链的 stop() 不会重新启用输出。
 *
 * 边界：
 *   不含协议解析、不组回执。硬件驱动（LEDC 50 Hz 双通道 PWM）在本类内，
 *   引脚与接线见《05-接线文档》§2.11；GIMBAL_ENABLE=0 时不配置 PWM，
 *   isReady() 恒为 false，命令仍然接收（不拒绝、不拦截），只是没有 PWM 输出。
 *   2026-11-21：屏幕移到副板后，舵机改接 GPIO13（A）/ GPIO14（B）；默认启用。
 */
#ifndef JIANGLING_SERVO_CONTROL_H
#define JIANGLING_SERVO_CONTROL_H

#include <stdint.h>

// ==================== 编译期总开关 ====================
// 0 = 不接舵机：begin() 不配置 LEDC、不写 GPIO13/14，只维护逻辑角度，
//     isReady() 恒为 false；命令照收不误，只是没有 PWM 输出（不再回 0x8F 拒绝）。
// 1 = 接舵机：按下面的引脚与脉宽真实输出 PWM。
// 2026-11-21 起默认 1（全量飞线上机测试，两只舵机已装到机构上）。
// 也可在 platformio.ini 的 build_flags 里用 -DGIMBAL_ENABLE=0 覆盖。
#ifndef GIMBAL_ENABLE
#define GIMBAL_ENABLE 1
#endif

// ==================== 两轴互换（2026-11-28）====================
// 实机反馈「水平/上下两个命令像是反的」，逐层核对结果：
//   App 四向键 ▲▼→0xE5(pitch) / ◀▶→0xE6(yaw) 正确；
//   固件 0xE5→setPitchRaw→_pitchDeg→TILT、0xE6→setYawRaw→_yawDeg→PAN 正确；
//   0x91 回传 [pan][tilt] 与 App 解析一致。
// 三层都对，说明是**两只舵机的信号线在机构端插反了**（3P 插头同型，不易发现）。
// 这里在输出层把两路 PWM 的归属互换，等价于把两根信号线对调，不用拆装机构：
//   1 = 交换（默认，修当前实机现象）；
//   0 = 不交换（接线与图纸完全一致时用）。
#ifndef GIMBAL_SWAP_AXES
#define GIMBAL_SWAP_AXES 1
#endif

class ServoControl {
  public:
    // 引脚：GPIO13 = 舵机 A（原水平 pan）、GPIO14 = 舵机 B（原俯仰 tilt）。
    // 2026-11-21 前分别是 GPIO16/17；那两个脚已归彩屏（16/17/18）。
    // 改动时同步《05-接线文档》§2.11 与 index/diagrams/主控-ESP32-S3.svg。
    static constexpr uint8_t PIN_PAN_SERVO = 48;
    static constexpr uint8_t PIN_TILT_SERVO = 47;

    // 舵机脉宽：常见 180° 舵机（SG90 / MG90S）标称 500~2500 µs 对应 0~180°。
    // 实测有偏差时只改这两个常量，不改映射公式；这是脉宽标定，不是命令限制。
    //
    // 2026-11-28：两端也可用 build flag 覆盖，不改代码即可缩窄行程（专治「一上电就顶到端点堵转」）：
    //   -DSERVO_PULSE_MIN_US=600 -DSERVO_PULSE_MAX_US=2400
    // 判据：0xE5 从 0 逐度加到 255 时，若某个角度开始只听到「嗡嗡」不转，就是该端点超出机械行程，
    // 把对应端点的 µs 往中间收（先收 100 µs 一档试），直到全程不堵。
#ifndef SERVO_PULSE_MIN_US
#define SERVO_PULSE_MIN_US 500
#endif
#ifndef SERVO_PULSE_MAX_US
#define SERVO_PULSE_MAX_US 2500
#endif
    static constexpr uint16_t SERVO_MIN_US = SERVO_PULSE_MIN_US;
    static constexpr uint16_t SERVO_MAX_US = SERVO_PULSE_MAX_US;
    // 物理行程：两只舵机都按 180° 标定，逻辑角 1° 对应物理 1°（不再做 yaw/2 压缩）。
    static constexpr float SERVO_MAX_DEG = 180.0f;

    // 0xEC 向量命令：每条命令固定转 1°，与移动命令 0xEB 同频（25 Hz / 40 ms）。
    static constexpr float STEP_DEG = 1.0f;
    static constexpr uint32_t GIMBAL_STREAM_TIMEOUT_MS = 120;

    static constexpr int PERCENT_MAX = 100;
    static constexpr float PAN_ANGLE_MAX_DEG = 180.0f;
    static constexpr float TILT_ANGLE_MAX_DEG = 180.0f;

    void begin(uint32_t nowMs);

    // 上电保护：把两路信号脚立即钉成输出低电平（无脉宽），越早调用越好。
    // setup() 一进来就调，缩短「上电 → setup()」之间引脚高阻的窗口。
    static void parkPins();

    // 返回 true 表示本轮因超时停转，调用方据此记日志。
    bool update(uint32_t nowMs);

    // 0xEC：pan 正 = 向右、tilt 正 = 向上；只取符号，各转 STEP_DEG（1°）。
    void move(int panDir, int tiltDir, uint32_t nowMs);

    // 0xE5 / 0xE6：0~255 线性映射到 0~180°。位置型命令保留，可显式设定。
    void setPitchRaw(uint8_t pitchRaw);
    void setYawRaw(uint8_t yawRaw);

    // 0xE0：立即停转，角度保持。
    void stop(uint32_t nowMs);

    bool isMoving() const {
      return _moving;
    }
    bool isReady() const {
      return _ready;
    }
    // 当前角度按 0xE5/0xE6 的 0~255 量纲回读（仅表示用，不影响执行）。
    uint8_t pitchRaw() const;
    uint8_t yawRaw() const;
    // 当前逻辑角度，单位 1°（0x91 DAT_GIMBAL 用）。舵机无位置反馈，这是命令角度。
    int16_t panDeg() const;
    int16_t tiltDeg() const;
    // 是否已经真正输出过 PWM：首条云台命令之后才为 true，上电静默期为 false。
    bool outputActive() const {
      return _outputOn;
    }
    int panPercent() const {
      return _panPercent;
    }
    int tiltPercent() const {
      return _tiltPercent;
    }

  private:
    // 把当前逻辑角度写进两路舵机；输出未启用或 GIMBAL_ENABLE=0 时为空操作。
    void writeServos();
    // 第一条云台命令时才配置 LEDC 并打开输出；返回是否可用。
    bool ensureOutput();

    // 上电初值取 90°（中位）：既不是行程端点，也让首条向量命令不会甩向 0°。
    float _pitchDeg;
    float _yawDeg;
    // 只保存方向（-1 / 0 / +1），不再表示速度百分比。
    int _panPercent;
    int _tiltPercent;
    uint32_t _lastUpdateMs;
    uint32_t _lastCmdAtMs;
    bool _moving;
    bool _ready;
    // false = 上电后还没收到云台命令，信号脚保持低电平、不输出脉宽。
    bool _outputOn;
};

#endif  // JIANGLING_SERVO_CONTROL_H
