/*
 * sensor/SpeedPcnt.h —— 单路红外测速（PCNT 硬件计数）
 *
 * 设计要点：
 *   1. 左后轮独占 PCNT unit0，只用 channel0；
 *      同 unit 的两个通道共用计数器，混用会导致计数互相污染。
 *   2. 引脚固定为 GPIO38（左后轮，2026-11-27 结构改版由 15 迁来），与 Sensor::PIN_SPEED_LEFT_REAR 保持一致。
 *      2026-11 定版：四路收敛为一路，GPIO16/17/18 已让给彩屏（CS/DC/RST）。
 *   3. 上升沿计数、1 秒窗口结算，换算公式与旧中断方案相同，
 *      因此 DAT_WHEEL(0x82) 的左轮数值语义不变。
 *   4. 按通道接口保留：channel 0 = 左后轮；其它通道返回无效（-1 / 0）。
 */
#ifndef SPEED_PCNT_H
#define SPEED_PCNT_H

#include <Arduino.h>

namespace SpeedPcnt {

// 创建并启动 1 个 PCNT unit；失败返回 false。
bool begin();

// 周期调用：每 SPEED_WINDOW_MS 结算一次计数。
void update(uint32_t nowMs);

// 计数单元是否就绪（用于决定是否上报速度）。
bool ready();

// 指定通道最近一个窗口的转速，单位 0.01 r/s；0 有效，其它通道恒为 -1。
int16_t raw(uint8_t channel);

// 指定通道最近一个完整窗口内的脉冲数（诊断用）；0 有效，其它通道恒为 0。
uint32_t windowPulses(uint8_t channel);

}  // namespace SpeedPcnt

#endif  // SPEED_PCNT_H
