/*
 * main/sensor/Ultrasonic.h —— HC-SR04 超声波测距
 *
 * 职责：
 *   TRIG(9) 发 10 µs 高电平，ECHO(10) 上升/下降沿中断计时，回响宽度 / 58 = 距离（cm）。
 *   全程非阻塞：不打 pulseIn，不占 loop。
 *
 * 协作：
 *   main.cpp 调 begin()；CommandManager::update() 每轮调 update()；
 *   CommandManager 用 distanceCm() / valid() 组 DAT_US(0x81)。
 *
 * 引脚：
 *   GPIO9  = TRIG（输出，普通 IO，非 strapping / USB / JTAG / Flash / PSRAM）
 *   GPIO10 = ECHO（输入，支持中断；默认无内部上下拉，模块 ECHO 为推挽输出）
 *   2026-11-21 前是 GPIO18/21；18 现归彩屏 RST、21 归彩屏背光（BLK）。
 *   两者都不在 ADC2 上，WiFi 开启无影响。
 *
 * 电平：HC-SR04 ECHO 是 5 V 推挽，进 3.3 V 的 ESP32-S3 前必须分压
 *   （1 kΩ 串 + 2 kΩ 下拉，或直接换 3.3 V 供电的 AJ-SR04M）。见《05-接线文档》§2.12。
 */
#ifndef JIANGLING_ULTRASONIC_H
#define JIANGLING_ULTRASONIC_H

#include <Arduino.h>

// ==================== 编译期总开关 ====================
// 0 = 不接超声波：begin() 不配置 GPIO、不挂中断，update() 空转，不发 DAT_US。
// 1 = 接超声波：按下面的引脚与参数真实测距。
// 2026-11-26 起默认 0（本轮超声波未接线）：不配置 GPIO9/10、不挂中断、不触发、
// 不产生 DAT_US(0x81)、能力位 CAP_US 不置位，也不会出现测距超时。
// 接线完成后在 platformio.ini 的 build_flags 里改成 -DULTRASONIC_ENABLE=1。
#ifndef ULTRASONIC_ENABLE
#define ULTRASONIC_ENABLE 0
#endif

namespace Ultrasonic {

// 引脚号改动时同步 05-接线文档 §2.12 与接线图。
// 2026-11-21：TRIG=GPIO9、ECHO=GPIO10（原 18/21）。
constexpr uint8_t PIN_TRIG = 40;
constexpr uint8_t PIN_ECHO = 39;

// ⚠️ 电平：5 V 版 HC-SR04 的 ECHO 必须在外部分压后再进 GPIO10 —— 1 kΩ 串 + 2 kΩ 下拉（1:2 分压，
//    5 V → 约 3.33 V），或直接换 3.3 V 供电的 AJ-SR04M；固件不做软件补偿，也不容忍 5 V 直连。

constexpr uint16_t TRIGGER_PULSE_US = 10;   // HC-SR04 要求 ≥10 µs
constexpr uint32_t MEASURE_PERIOD_MS = 60;  // 相邻两次测距间隔（模块建议 ≥60 ms）
constexpr uint32_t ECHO_TIMEOUT_US = 30000; // 30 ms ≈ 5 m，超出即判无回响
constexpr uint32_t ECHO_TIMEOUT_MS = 32;    // 上式的毫秒版，供状态机判超时
constexpr float CM_PER_US = 1.0f / 58.0f;   // 声速换算：脉宽 µs / 58 = cm
constexpr uint16_t RANGE_MIN_CM = 2;
constexpr uint16_t RANGE_MAX_CM = 400;

// 初始化引脚与 ECHO 中断。ULTRASONIC_ENABLE=0 时只打一行日志并返回 false。
bool begin();

// 周期调用：按 MEASURE_PERIOD_MS 触发下一次测距，并在超时后作废本次结果。
void update(uint32_t nowMs);

// 最近一次有效距离（cm，2~400）；从未测到或本次超时返回 0xFFFF。
uint16_t distanceCm();

// 最近一次测距是否得到有效回响（决定 DAT_US 是否上报真实值）。
bool valid();

// 是否已挂上 ECHO 中断（ULTRASONIC_ENABLE=0 时为 false）。
bool ready();

}  // namespace Ultrasonic

#endif  // JIANGLING_ULTRASONIC_H
