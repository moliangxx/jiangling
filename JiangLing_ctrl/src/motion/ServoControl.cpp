/*
 * motion/ServoControl.cpp —— 舵机两轴控制实现，见 操控.md §6。
 *
 * PWM：LEDC 低频模式、50 Hz、14 bit，舵机专用 timer 2 / channel 2~3，
 *   与电机的 timer 0 / channel 0~1 互不影响（ESP32-S3 低频模式有 4 个定时器、8 个通道）。
 *   50 Hz 即 20 ms 周期，14 bit 下 1 个 count ≈ 1.22 µs，足够分辨 1°。
 *
 * 2026-11-24：命令语义改为向量步进——每条 0xEC 转 1°，只取符号定方向；
 *   去掉角度 clamp 与超范围拒绝，用户发多少就执行多少（物理极限由舵机自身决定）。
 */
#include "ServoControl.h"

#include <Arduino.h>

#include "../comm/log/Log.h"

#if GIMBAL_ENABLE
#include <driver/ledc.h>
#endif

namespace {
int clampInt(int value, int minValue, int maxValue) {
  if (value < minValue) {
    return minValue;
  }
  if (value > maxValue) {
    return maxValue;
  }
  return value;
}

// 只保留方向，不保留速度大小。
int signOf(int value) {
  if (value > 0) {
    return 1;
  }
  if (value < 0) {
    return -1;
  }
  return 0;
}

#if GIMBAL_ENABLE
constexpr ledc_mode_t LEDC_MODE = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t SERVO_TIMER = LEDC_TIMER_2;  // 电机占用 timer 0
constexpr ledc_channel_t PAN_CHANNEL = LEDC_CHANNEL_2;
constexpr ledc_channel_t TILT_CHANNEL = LEDC_CHANNEL_3;
constexpr uint32_t SERVO_FREQ_HZ = 50;
// ESP32-S3 的 LEDC 分辨率上限是 14 bit（SOC_LEDC_TIMER_BIT_WIDTH = 14），
// 50 Hz 下 1 个 count ≈ 1.22 µs，对应角度步进约 0.11°，足够。
constexpr ledc_timer_bit_t SERVO_RESOLUTION = LEDC_TIMER_14_BIT;
constexpr uint32_t SERVO_PERIOD_US = 1000000u / SERVO_FREQ_HZ;  // 20000
constexpr uint32_t SERVO_DUTY_MAX = (1u << 14) - 1;              // 16383

bool s_pwmReady = false;
// 2026-11-28 诊断用：swap 生效后两路通道实际挂到哪两个 GPIO（ensureOutput 里填）。
uint8_t s_panPin = 0;
uint8_t s_tiltPin = 0;

uint32_t dutyOfUs(uint16_t pulseUs) {
  return static_cast<uint32_t>(pulseUs) * (SERVO_DUTY_MAX + 1u) / SERVO_PERIOD_US;
}

// 物理角度 → 脉宽。角度不再夹取；脉宽按已标定的 500~2500 µs 输出，
// 超出部分自然停在标定端点上——这是硬件标定边界，不是软件拒绝。
uint16_t pulseUsOfDeg(float deg) {
  const float span = static_cast<float>(ServoControl::SERVO_MAX_US -
                                       ServoControl::SERVO_MIN_US);
  float us = static_cast<float>(ServoControl::SERVO_MIN_US) +
             deg / ServoControl::SERVO_MAX_DEG * span;
  if (us < ServoControl::SERVO_MIN_US) {
    us = ServoControl::SERVO_MIN_US;
  } else if (us > ServoControl::SERVO_MAX_US) {
    us = ServoControl::SERVO_MAX_US;
  }
  return static_cast<uint16_t>(us + 0.5f);
}

bool setupChannel(ledc_channel_t channel, uint8_t pin) {
  ledc_channel_config_t cfg = {};
  cfg.gpio_num = pin;
  cfg.speed_mode = LEDC_MODE;
  cfg.channel = channel;
  cfg.intr_type = LEDC_INTR_DISABLE;
  cfg.timer_sel = SERVO_TIMER;
  cfg.duty = 0;
  cfg.hpoint = 0;
  return ledc_channel_config(&cfg) == ESP_OK;
}
#endif  // GIMBAL_ENABLE
}  // namespace

void ServoControl::parkPins() {
#if GIMBAL_ENABLE
  // 无脉宽 = 信号脚保持低电平；此时舵机不主动出力，不会被随机脉宽抽到端点。
  pinMode(PIN_PAN_SERVO, OUTPUT);
  digitalWrite(PIN_PAN_SERVO, LOW);
  pinMode(PIN_TILT_SERVO, OUTPUT);
  digitalWrite(PIN_TILT_SERVO, LOW);
#endif
}

bool ServoControl::ensureOutput() {
#if GIMBAL_ENABLE
  if (_outputOn) {
    return true;
  }
  if (!s_pwmReady) {
    ledc_timer_config_t timer = {};
    timer.speed_mode = LEDC_MODE;
    timer.duty_resolution = SERVO_RESOLUTION;
    timer.timer_num = SERVO_TIMER;
    timer.freq_hz = SERVO_FREQ_HZ;
    timer.clk_cfg = LEDC_AUTO_CLK;
    if (ledc_timer_config(&timer) != ESP_OK) {
      Serial.println("[GIMBAL] LEDC timer config FAIL; servo output disabled");
      return false;
    }
    // 2026-11-28：GIMBAL_SWAP_AXES=1 时把两路 PWM 通道接到对侧引脚，
    // 等价于对调两只舵机的信号线（软件修，不改机构）。
#if GIMBAL_SWAP_AXES
    const uint8_t panPin = PIN_TILT_SERVO;
    const uint8_t tiltPin = PIN_PAN_SERVO;
#else
    const uint8_t panPin = PIN_PAN_SERVO;
    const uint8_t tiltPin = PIN_TILT_SERVO;
#endif
    if (!setupChannel(PAN_CHANNEL, panPin) ||
        !setupChannel(TILT_CHANNEL, tiltPin)) {
      Serial.println("[GIMBAL] LEDC channel config FAIL; servo output disabled");
      return false;
    }
    s_pwmReady = true;
    _ready = true;
    s_panPin = panPin;
    s_tiltPin = tiltPin;
    Serial.printf("[GIMBAL] servos ready: pan=GPIO%u tilt=GPIO%u %lu Hz / 14 bit, "
                  "pulse %u~%u us, step=%.0f deg/frame, swap=%d\n",
                  static_cast<unsigned int>(panPin),
                  static_cast<unsigned int>(tiltPin),
                  static_cast<unsigned long>(SERVO_FREQ_HZ),
                  static_cast<unsigned int>(SERVO_MIN_US),
                  static_cast<unsigned int>(SERVO_MAX_US),
                  static_cast<double>(STEP_DEG),
                  static_cast<int>(GIMBAL_SWAP_AXES));
    // 同步推给 App 实时日志（2026-11-28：板上串口看不到时也能确认通道/引脚归属）。
    {
      char text[80];
      snprintf(text, sizeof(text),
               "GIMBAL ready swap=%d pan=ch%u/GPIO%u tilt=ch%u/GPIO%u %u~%uus",
               static_cast<int>(GIMBAL_SWAP_AXES),
               static_cast<unsigned int>(PAN_CHANNEL),
               static_cast<unsigned int>(panPin),
               static_cast<unsigned int>(TILT_CHANNEL),
               static_cast<unsigned int>(tiltPin),
               static_cast<unsigned int>(SERVO_MIN_US),
               static_cast<unsigned int>(SERVO_MAX_US));
      JL_LOGTI(text);
    }
  }
  _outputOn = true;
  return true;
#else
  return false;
#endif
}

void ServoControl::begin(uint32_t nowMs) {
  // 中位 90° 作为逻辑起点：上电不输出，首条命令也不会从 0° 端点开始甩。
  _pitchDeg = 90.0f;
  _yawDeg = 90.0f;
  _panPercent = 0;
  _tiltPercent = 0;
  _lastUpdateMs = nowMs;
  _lastCmdAtMs = nowMs;
  _moving = false;
  _ready = false;
  _outputOn = false;

#if GIMBAL_ENABLE
  // 只把信号脚钉在低电平，不配置 LEDC、不写第一帧脉宽：
  // 上电自动动作的根因是这里原先立即 writeServos()，0° 对应 500 µs，舵机一路顶到端点。
  parkPins();
  Serial.println("[GIMBAL] output parked LOW until the first gimbal command (no pulse at boot)");
#else
  Serial.println("[GIMBAL] disabled (GIMBAL_ENABLE=0): no servo PWM");
#endif
}

void ServoControl::writeServos() {
#if GIMBAL_ENABLE
  if (!s_pwmReady || !_outputOn) {
    return;
  }
  // 逻辑角 1° 对应物理 1°：不再把 360° 压缩到 180°。
  const uint16_t panUs = pulseUsOfDeg(_yawDeg);
  const uint16_t tiltUs = pulseUsOfDeg(_pitchDeg);
  ledc_set_duty(LEDC_MODE, PAN_CHANNEL, dutyOfUs(panUs));
  ledc_update_duty(LEDC_MODE, PAN_CHANNEL);
  ledc_set_duty(LEDC_MODE, TILT_CHANNEL, dutyOfUs(tiltUs));
  ledc_update_duty(LEDC_MODE, TILT_CHANNEL);

  // 2026-11-28 舵机诊断（关键判断依据，推给 App 实时日志）：
  // 每条真正改变脉宽的命令打一行，写清「哪条通道、哪个 GPIO、目标角度、实际脉宽」。
  //   tilt 是 0xE5（俯仰/上下），pan 是 0xE6（水平/左右）；
  //   swap=1 时 0xE5 走 TILT_CHANNEL(LEDC ch3) → GPIO48，0xE6 走 PAN_CHANNEL(ch2) → GPIO47。
  // 看到角度在变、脉宽在变，而某个舵机不动 → 该舵机没收到信号（接线/机构卡死/供电），
  // 与代码无关；看到角度变而脉宽不变 → 才是代码问题。
  static uint16_t s_lastPanUs = 0xFFFF;
  static uint16_t s_lastTiltUs = 0xFFFF;
  static uint32_t s_lastLogMs = 0;
  const uint32_t nowMs = millis();
  // 0xEC 向量命令是 25 Hz，逐帧必变；节流到 100 ms 一行，避免把日志通道刷满。
  if ((panUs != s_lastPanUs || tiltUs != s_lastTiltUs) &&
      static_cast<uint32_t>(nowMs - s_lastLogMs) >= 100) {
    s_lastPanUs = panUs;
    s_lastTiltUs = tiltUs;
    s_lastLogMs = nowMs;
    char text[112];
    snprintf(text, sizeof(text),
             "SERVO pan=ch%u/GPIO%u %.0fdeg/%uus tilt=ch%u/GPIO%u %.0fdeg/%uus",
             static_cast<unsigned int>(PAN_CHANNEL),
             static_cast<unsigned int>(s_panPin),
             static_cast<double>(_yawDeg), static_cast<unsigned int>(panUs),
             static_cast<unsigned int>(TILT_CHANNEL),
             static_cast<unsigned int>(s_tiltPin),
             static_cast<double>(_pitchDeg),
             static_cast<unsigned int>(tiltUs));
    JL_LOGTI(text);
  }
#endif
}

bool ServoControl::update(uint32_t nowMs) {
  _lastUpdateMs = nowMs;
  if (!_moving) {
    return false;
  }
  // 与移动命令同一窗口：120 ms 没有新帧即停，角度保持、不回中。
  if (static_cast<uint32_t>(nowMs - _lastCmdAtMs) >= GIMBAL_STREAM_TIMEOUT_MS) {
    _moving = false;
    _panPercent = 0;
    _tiltPercent = 0;
    return true;
  }
  return false;
}

void ServoControl::move(int panDir, int tiltDir, uint32_t nowMs) {
  const int panStep = signOf(panDir);
  const int tiltStep = signOf(tiltDir);
  if (panStep == 0 && tiltStep == 0) {
    stop(nowMs);
    return;
  }
  // 每条命令固定走 STEP_DEG，不按速度积分、不夹取角度。
  _yawDeg += static_cast<float>(panStep) * STEP_DEG;
  _pitchDeg += static_cast<float>(tiltStep) * STEP_DEG;
  _panPercent = panStep;
  _tiltPercent = tiltStep;
  _moving = true;
  _lastCmdAtMs = nowMs;
  _lastUpdateMs = nowMs;
  ensureOutput();  // 第一条云台命令才真正启用 PWM
  writeServos();
}

void ServoControl::setPitchRaw(uint8_t pitchRaw) {
  _pitchDeg = static_cast<float>(pitchRaw) * TILT_ANGLE_MAX_DEG / 255.0f;
  _tiltPercent = 0;
  _moving = _panPercent != 0;
  ensureOutput();
  writeServos();
}

void ServoControl::setYawRaw(uint8_t yawRaw) {
  _yawDeg = static_cast<float>(yawRaw) * PAN_ANGLE_MAX_DEG / 255.0f;
  _panPercent = 0;
  _moving = _tiltPercent != 0;
  ensureOutput();
  writeServos();
}

void ServoControl::stop(uint32_t nowMs) {
  _panPercent = 0;
  _tiltPercent = 0;
  _moving = false;
  _lastCmdAtMs = nowMs;
  _lastUpdateMs = nowMs;
  writeServos();  // 停转 = 保持当前角度，不回中
}

uint8_t ServoControl::pitchRaw() const {
  const float scaled = _pitchDeg * 255.0f / TILT_ANGLE_MAX_DEG;
  return static_cast<uint8_t>(clampInt(static_cast<int>(scaled + 0.5f), 0, 255));
}

uint8_t ServoControl::yawRaw() const {
  const float scaled = _yawDeg * 255.0f / PAN_ANGLE_MAX_DEG;
  return static_cast<uint8_t>(clampInt(static_cast<int>(scaled + 0.5f), 0, 255));
}

int16_t ServoControl::panDeg() const {
  const float rounded = _yawDeg >= 0.0f ? _yawDeg + 0.5f : _yawDeg - 0.5f;
  return static_cast<int16_t>(rounded);
}

int16_t ServoControl::tiltDeg() const {
  const float rounded = _pitchDeg >= 0.0f ? _pitchDeg + 0.5f : _pitchDeg - 0.5f;
  return static_cast<int16_t>(rounded);
}
