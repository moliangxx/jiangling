/*
 * sensor/Sensor.h —— 电池电压检测 + 单侧轮速采样
 *
 * 职责：
 *   1. 电压：Voltage Sensor（R1=3kΩ / R2=750Ω，5:1）输出接 GPIO8（ADC1_CH7），
 *      采样后按分压比还原成电池电压，并做滑动平均滤波；
 *   2. 测速：TCRT5000 红外对管（**用于测轮子转速，不是循迹**）的 DO 接 GPIO15，
 *      上升沿中断计数，按固定窗口换算成 r/s（只测左后轮，无方向）。
 *
 * 协作：
 *   main.cpp 调 begin()；CommandManager::update() 每轮调 update() 推进采样与窗口；
 *   CommandManager 用 batteryRaw() 组 DAT_BAT(0x80)、用 wheelRaw() 组 DAT_WHEEL(0x82)。
 *
 * 引脚核对（05-接线文档 §三）：
 *   GPIO8  = ADC1_CH7，WiFi 工作时 ADC2 不可用，所以必须选 ADC1；
 *            它位于左侧排针，与显示/音频线束同侧，远离右侧 8 条电机 PWM；
 *   GPIO15 = 普通 IO，支持边沿中断，非 strapping / USB / JTAG / Flash / PSRAM，
 *            同样在左侧排针，紧邻音频线束。
 */
#ifndef SENSOR_H
#define SENSOR_H

#include <Arduino.h>

// ==================== 编译期总开关 ====================
// 0 = 不接传感器（只跑移动）：begin() 不配置 ADC、不挂中断，update() 空转，
//     GPIO8 / GPIO15 保持复位后的输入态，不读也不中断，浮空不会产生事件。
//     DAT_BAT 上报模拟值 7.40 V（SIM_BATTERY_CENTIVOLT，非实测）、
//     DAT_WHEEL 左轮固定 0.00 r/s。
// 1 = 接传感器：按下面的引脚与参数真实采样。
// 也可在 platformio.ini 的 build_flags 里用 -DSENSOR_ENABLE=1 覆盖。
#ifndef SENSOR_ENABLE
#define SENSOR_ENABLE 0
#endif

namespace Sensor {

// 关闭采样时上报的模拟电压，单位 0.01 V：740 = 7.40 V（2S 锂电标称电压）。
// 注意：这是**人为模拟值，不是实测值**——分压模块未接、GPIO8 不采样，
// DAT_BAT 直接上报本常量。以后要改模拟电压只改这一个数。
constexpr uint16_t SIM_BATTERY_CENTIVOLT = 740;  // 7.40 V（模拟）
constexpr int16_t FALLBACK_WHEEL_RAW = 0;   // 0.00 r/s

// 引脚号改动时同步 05-接线文档与接线图。
constexpr uint8_t PIN_VOLTAGE_ADC = 8;   // Voltage Sensor S → GPIO8（ADC1_CH7）
constexpr uint8_t PIN_SPEED_PULSE = 38;  // TCRT5000 红外 DO → GPIO38（左后轮测速）

// 电压检测模块分压比：(R1 + R2) / R2 = (3k + 750) / 750 = 5。
// 换算：Vbat(mV) = ADC(mV) × VOLTAGE_DIVIDER_RATIO × VOLTAGE_CAL_GAIN。
constexpr float VOLTAGE_DIVIDER_RATIO = 5.0f;
// 实测校准系数 = 万用表读数 / 本模块读数；未标定前保持 1.0（待实测）。
constexpr float VOLTAGE_CAL_GAIN = 1.0f;
constexpr uint8_t VOLTAGE_FILTER_SAMPLES = 8;       // 滑动平均窗口
constexpr uint32_t VOLTAGE_SAMPLE_PERIOD_MS = 100;  // 采样节拍

// 单侧测速：每转脉冲数 = 左后轮内侧黑白标记段数，当前 20 为默认值（改标记数需同步改这里）。
constexpr uint16_t SPEED_PULSES_PER_REV = 20;
constexpr uint32_t SPEED_WINDOW_MS = 1000;  // 固定计数窗口

// ==================== 测速（PCNT）编译开关 ====================
// 1 = 单路红外测速走 PCNT 硬件计数：GPIO15 → unit0 的 channel0；
//     Sensor.cpp 里原来的 GPIO15 上升沿中断路径保留原样，但不再参与编译/执行，
//     避免与硬件计数重复统计。
// 0 = 回到旧行为：仅 SENSOR_ENABLE=1 时使用 GPIO15 单路中断计数。
// 2026-11 定版：四路测速收敛为一路（普通轮、不做闭环，测速只观测）；
//   GPIO16/17/18 已让给彩屏（CS/DC/RST），不再是备用脚，见 05-接线文档。
//   Sensor.cpp 保留 static_assert 重叠检查：改回冲突引脚会直接编译失败。
#ifndef SPEED_PCNT_ENABLE
#define SPEED_PCNT_ENABLE 1
#endif

constexpr uint8_t SPEED_CHANNEL_COUNT = 1;
// 唯一一路测速：左后轮（保持 PIN_SPEED_PULSE 指向 15，兼容旧的单路接口）。
constexpr uint8_t PIN_SPEED_LEFT_REAR = PIN_SPEED_PULSE;  // GPIO38
// PCNT 毛刺滤波阈值：窄于该值的脉冲按毛刺丢弃。
constexpr uint32_t SPEED_GLITCH_FILTER_NS = 1000;

// 通道编号：单路定版后只有 0；保留枚举是为了不改既有调用点。
enum SpeedChannel : uint8_t {
  SPEED_LEFT_REAR = 0,
};

// 初始化 ADC 与脉冲中断；启动时先采一个电压样本，避免首帧无效。
// SENSOR_ENABLE=0 时只打一行日志并立即返回 false，不碰 ADC / 中断。
bool begin();

// 周期调用：按 VOLTAGE_SAMPLE_PERIOD_MS 采电压，按 SPEED_WINDOW_MS 结算转速。
// SENSOR_ENABLE=0 时为空操作。
void update(uint32_t nowMs);

// 滤波后的电池电压，单位 0.01 V；尚无样本时返回 0xFFFF。
// SENSOR_ENABLE=0 时固定返回 SIM_BATTERY_CENTIVOLT（740 → 7.40 V 模拟值）。
uint16_t batteryRaw();

// 最近一个窗口的转速，单位 0.01 r/s（绝对值，无方向）；
// 首个窗口完成前或脉冲模块未接入时返回 -1（即 DAT_INVALID_I16）。
// SENSOR_ENABLE=0 时固定返回 FALLBACK_WHEEL_RAW（0 → 0.00 r/s）。
int16_t wheelRaw();

// 脉冲中断是否已挂上（用于决定是否上报 DAT_WHEEL）。
// SENSOR_ENABLE=0 时返回 true，仍按固定值上报，保持 App 的帧节奏不变。
bool speedReady();

// 最近一个完整窗口内的脉冲数（诊断用）。
uint32_t windowPulses();

// ==================== 单路测速的按通道接口（SPEED_PCNT_ENABLE=1 时有效） ====================
// 指定通道最近一个窗口的转速，单位 0.01 r/s；通道号见 SpeedChannel：
//   0（左后轮）= 实际值；其它值一律返回 -1（无数据）。
int16_t wheelRaw(uint8_t channel);

// 指定通道最近一个完整窗口内的脉冲数；0 有效，其它通道恒为 0。
uint32_t windowPulses(uint8_t channel);

}  // namespace Sensor

#endif  // SENSOR_H
