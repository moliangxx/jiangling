/*
 * main/sensor/SpeedPcnt.cpp —— 单路红外测速（PCNT 硬件计数）实现
 *
 * 左后轮独占 unit0、只用 channel0；上升沿自增，1 秒窗口读一次并清零。
 * 计数在硬件里完成，不需要 GPIO 中断，也不受 loop 抖动影响。
 */
#include "SpeedPcnt.h"

#include "Sensor.h"

#if SPEED_PCNT_ENABLE

#include <driver/pulse_cnt.h>

namespace {

constexpr uint8_t CH_NUM = Sensor::SPEED_CHANNEL_COUNT;
constexpr uint8_t PINS[CH_NUM] = {
    Sensor::PIN_SPEED_LEFT_REAR,
};

pcnt_unit_handle_t s_units[CH_NUM] = {};
pcnt_channel_handle_t s_channels[CH_NUM] = {};
uint32_t s_windowPulses[CH_NUM] = {};
int16_t s_lastRaw[CH_NUM] = {-1};
uint32_t s_windowStartMs = 0;
bool s_started = false;
bool s_ready = false;

int16_t convertWheelRaw(uint32_t pulses, uint32_t windowMs) {
  if (windowMs == 0 || Sensor::SPEED_PULSES_PER_REV == 0) {
    return -1;
  }
  // pulses × 100（0.01 r/s）× 1000 ms ÷（每转脉冲数 × 窗口 ms），与旧中断方案一致。
  const uint32_t raw = pulses * 100UL * 1000UL /
                       (static_cast<uint32_t>(Sensor::SPEED_PULSES_PER_REV) * windowMs);
  return raw > 32767UL ? 32767 : static_cast<int16_t>(raw);
}

}  // namespace

bool SpeedPcnt::begin() {
  if (s_started) {
    return s_ready;
  }
  s_started = true;
  s_ready = true;

  for (uint8_t i = 0; i < CH_NUM; ++i) {
    // 模块 DO 为推挽时内部上拉无影响；开漏模块必须有上拉。
    pinMode(PINS[i], INPUT_PULLUP);

    pcnt_unit_config_t unitCfg = {};
    unitCfg.low_limit = -32768;
    unitCfg.high_limit = 32767;
    unitCfg.intr_priority = 0;
    unitCfg.flags.accum_count = 0;

    esp_err_t err = pcnt_new_unit(&unitCfg, &s_units[i]);
    if (err != ESP_OK) {
      Serial.printf("[SENSOR] PCNT unit%u create failed: %d\n",
                    static_cast<unsigned int>(i), static_cast<int>(err));
      s_ready = false;
      continue;
    }

    // 毛刺滤波：窄于 1 µs 的脉冲按毛刺丢弃（TCRT5000 + LM393 输出干净，1 µs 足够）。
    pcnt_glitch_filter_config_t filterCfg = {};
    filterCfg.max_glitch_ns = Sensor::SPEED_GLITCH_FILTER_NS;
    pcnt_unit_set_glitch_filter(s_units[i], &filterCfg);

    pcnt_chan_config_t chanCfg = {};
    chanCfg.edge_gpio_num = PINS[i];
    chanCfg.level_gpio_num = -1;  // 不用方向/电平控制，只数边沿
    err = pcnt_new_channel(s_units[i], &chanCfg, &s_channels[i]);
    if (err != ESP_OK) {
      Serial.printf("[SENSOR] PCNT unit%u channel create failed: %d\n",
                    static_cast<unsigned int>(i), static_cast<int>(err));
      s_ready = false;
      continue;
    }

    pcnt_channel_set_edge_action(s_channels[i],
                                 PCNT_CHANNEL_EDGE_ACTION_HOLD,
                                 PCNT_CHANNEL_EDGE_ACTION_INCREASE);
    pcnt_channel_set_level_action(s_channels[i],
                                  PCNT_CHANNEL_LEVEL_ACTION_KEEP,
                                  PCNT_CHANNEL_LEVEL_ACTION_KEEP);

    pcnt_unit_enable(s_units[i]);
    pcnt_unit_clear_count(s_units[i]);
    pcnt_unit_start(s_units[i]);
  }

  s_windowStartMs = millis();
  Serial.printf("[SENSOR] PCNT speed: GPIO%u ppr=%u window=%lu ms filter=%lu ns\n",
                static_cast<unsigned int>(PINS[0]),
                static_cast<unsigned int>(Sensor::SPEED_PULSES_PER_REV),
                static_cast<unsigned long>(Sensor::SPEED_WINDOW_MS),
                static_cast<unsigned long>(Sensor::SPEED_GLITCH_FILTER_NS));
  return s_ready;
}

void SpeedPcnt::update(uint32_t nowMs) {
  if (!s_ready) {
    return;
  }

  const uint32_t elapsed = static_cast<uint32_t>(nowMs - s_windowStartMs);
  if (elapsed < Sensor::SPEED_WINDOW_MS) {
    return;
  }

  for (uint8_t i = 0; i < CH_NUM; ++i) {
    int count = 0;
    pcnt_unit_get_count(s_units[i], &count);
    pcnt_unit_clear_count(s_units[i]);
    const uint32_t pulses = count > 0 ? static_cast<uint32_t>(count) : 0;
    s_windowPulses[i] = pulses;
    s_lastRaw[i] = convertWheelRaw(pulses, elapsed);
  }
  s_windowStartMs = nowMs;
}

bool SpeedPcnt::ready() {
  return s_ready;
}

int16_t SpeedPcnt::raw(uint8_t channel) {
  if (channel >= CH_NUM || !s_ready) {
    return -1;
  }
  return s_lastRaw[channel];
}

uint32_t SpeedPcnt::windowPulses(uint8_t channel) {
  if (channel >= CH_NUM) {
    return 0;
  }
  return s_windowPulses[channel];
}

#endif  // SPEED_PCNT_ENABLE
