/*
 * motion/Motor.cpp —— TB6612FNG 输出层实现，引脚见 Motor.h 顶部。
 *
 * PWM：LEDC 低频模式、20 kHz、10 bit（0~1023）。
 *   20 kHz 高于人耳可听上限，避免电机啸叫；10 bit 对 0~100% 的分辨率足够
 *   （每档约 0.1%）。两路共用 LEDC_TIMER_0（同频同分辨率，各自一个通道）。
 *
 * 用 ESP-IDF 的 driver/ledc.h 而不是 Arduino 的 ledcSetup/ledcAttach，
 * 是为了在 core 2.x / 3.x 两套 API 下都能编译。
 */
#include "Motor.h"

#if MOTOR_OUTPUT_ENABLE

#include <driver/ledc.h>

namespace {

// 接线文档 §2.4/§2.5：两块 TB6612，各驱动一侧；8 条信号线全在右侧排针。
//
// 2026-11-28：8 条信号脚全部改成「编译期可覆盖」，用于怀疑某个引脚/走线坏掉时**只改一处**定死原因。
// 用法（不改代码，加一行 build flag 即可热替换单个脚）：
//   -DMOTOR_RIGHT_IN1_PIN=21        // 把右轮 IN1 从 GPIO2 临时换到空闲脚 GPIO21
// 未定义时一律用下面的默认值，正式固件行为完全不变。
#ifndef MOTOR_LEFT_PWM_PIN
#define MOTOR_LEFT_PWM_PIN 4
#endif
#ifndef MOTOR_LEFT_IN1_PIN
#define MOTOR_LEFT_IN1_PIN 5
#endif
#ifndef MOTOR_LEFT_IN2_PIN
#define MOTOR_LEFT_IN2_PIN 6
#endif
#ifndef MOTOR_LEFT_STBY_PIN
#define MOTOR_LEFT_STBY_PIN 7
#endif
#ifndef MOTOR_RIGHT_PWM_PIN
#define MOTOR_RIGHT_PWM_PIN 1
#endif
#ifndef MOTOR_RIGHT_IN1_PIN
#define MOTOR_RIGHT_IN1_PIN 2
#endif
#ifndef MOTOR_RIGHT_IN2_PIN
#define MOTOR_RIGHT_IN2_PIN 42
#endif
#ifndef MOTOR_RIGHT_STBY_PIN
#define MOTOR_RIGHT_STBY_PIN 41
#endif

constexpr uint8_t PIN_LEFT_PWM = MOTOR_LEFT_PWM_PIN;
constexpr uint8_t PIN_LEFT_IN1 = MOTOR_LEFT_IN1_PIN;
constexpr uint8_t PIN_LEFT_IN2 = MOTOR_LEFT_IN2_PIN;
constexpr uint8_t PIN_LEFT_STBY = MOTOR_LEFT_STBY_PIN;

constexpr uint8_t PIN_RIGHT_PWM = MOTOR_RIGHT_PWM_PIN;
constexpr uint8_t PIN_RIGHT_IN1 = MOTOR_RIGHT_IN1_PIN;
constexpr uint8_t PIN_RIGHT_IN2 = MOTOR_RIGHT_IN2_PIN;
constexpr uint8_t PIN_RIGHT_STBY = MOTOR_RIGHT_STBY_PIN;

// 换脚保护：同一侧的 4 个脚不能撞在一起，撞了编译就失败（比上电烧模块便宜）。
static_assert(PIN_LEFT_PWM != PIN_LEFT_IN1 && PIN_LEFT_PWM != PIN_LEFT_IN2 &&
                  PIN_LEFT_PWM != PIN_LEFT_STBY && PIN_LEFT_IN1 != PIN_LEFT_IN2 &&
                  PIN_LEFT_IN1 != PIN_LEFT_STBY && PIN_LEFT_IN2 != PIN_LEFT_STBY,
              "左轮 4 个信号脚重复，检查 MOTOR_LEFT_*_PIN");
static_assert(PIN_RIGHT_PWM != PIN_RIGHT_IN1 && PIN_RIGHT_PWM != PIN_RIGHT_IN2 &&
                  PIN_RIGHT_PWM != PIN_RIGHT_STBY && PIN_RIGHT_IN1 != PIN_RIGHT_IN2 &&
                  PIN_RIGHT_IN1 != PIN_RIGHT_STBY && PIN_RIGHT_IN2 != PIN_RIGHT_STBY,
              "右轮 4 个信号脚重复，检查 MOTOR_RIGHT_*_PIN");

constexpr ledc_mode_t LEDC_MODE = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t LEDC_TIMER = LEDC_TIMER_0;
constexpr ledc_channel_t LEFT_CHANNEL = LEDC_CHANNEL_0;
constexpr ledc_channel_t RIGHT_CHANNEL = LEDC_CHANNEL_1;
constexpr uint32_t PWM_FREQ_HZ = 20000;
constexpr ledc_timer_bit_t PWM_RESOLUTION = LEDC_TIMER_10_BIT;
constexpr uint32_t PWM_MAX_DUTY = (1u << 10) - 1;  // 1023

bool s_ready = false;

void writeDuty(ledc_channel_t channel, int percentAbs) {
  const uint32_t duty =
      static_cast<uint32_t>(percentAbs) * PWM_MAX_DUTY / 100u;
  ledc_set_duty(LEDC_MODE, channel, duty);
  ledc_update_duty(LEDC_MODE, channel);
}

bool setupChannel(ledc_channel_t channel, uint8_t pwmPin) {
  ledc_channel_config_t cfg = {};
  cfg.gpio_num = pwmPin;
  cfg.speed_mode = LEDC_MODE;
  cfg.channel = channel;
  cfg.intr_type = LEDC_INTR_DISABLE;
  cfg.timer_sel = LEDC_TIMER;
  cfg.duty = 0;
  cfg.hpoint = 0;
  return ledc_channel_config(&cfg) == ESP_OK;
}

}  // namespace

bool Motor::begin() {
  // 顺序：先把所有输出钉在「不转」的状态，再配置 PWM，最后仍保持 STBY 低。
  // 任何一步失败都不置 s_ready，setPercent() 就不会写电平。
  pinMode(PIN_LEFT_STBY, OUTPUT);
  digitalWrite(PIN_LEFT_STBY, LOW);
  pinMode(PIN_LEFT_IN1, OUTPUT);
  pinMode(PIN_LEFT_IN2, OUTPUT);
  digitalWrite(PIN_LEFT_IN1, LOW);
  digitalWrite(PIN_LEFT_IN2, LOW);
#if !MOTOR_SINGLE_LEFT
  pinMode(PIN_RIGHT_STBY, OUTPUT);
  digitalWrite(PIN_RIGHT_STBY, LOW);
  pinMode(PIN_RIGHT_IN1, OUTPUT);
  pinMode(PIN_RIGHT_IN2, OUTPUT);
  digitalWrite(PIN_RIGHT_IN1, LOW);
  digitalWrite(PIN_RIGHT_IN2, LOW);
#endif

  ledc_timer_config_t timer = {};
  timer.speed_mode = LEDC_MODE;
  timer.duty_resolution = PWM_RESOLUTION;
  timer.timer_num = LEDC_TIMER;
  timer.freq_hz = PWM_FREQ_HZ;
  timer.clk_cfg = LEDC_AUTO_CLK;
  if (ledc_timer_config(&timer) != ESP_OK) {
    Serial.println("[MOTOR] LEDC timer config FAIL; output stays disabled");
    return false;
  }
  // 左右通道分别配置，不做短路：单驱动模式下右侧不配置，
  // 就绪与否只由左侧决定，右侧缺失不会把整条输出链拖死。
  const bool leftOk = setupChannel(LEFT_CHANNEL, PIN_LEFT_PWM);
#if MOTOR_SINGLE_LEFT
  const bool rightOk = true;
#else
  const bool rightOk = setupChannel(RIGHT_CHANNEL, PIN_RIGHT_PWM);
#endif
  if (!leftOk || !rightOk) {
    Serial.println("[MOTOR] LEDC channel config FAIL; output stays disabled");
    return false;
  }
  writeDuty(LEFT_CHANNEL, 0);
#if !MOTOR_SINGLE_LEFT
  writeDuty(RIGHT_CHANNEL, 0);
#endif

  s_ready = true;
#if MOTOR_SINGLE_LEFT
  Serial.printf("[MOTOR] TB6612 ready (SINGLE LEFT): L(PWM=%u IN=%u/%u STBY=%u) "
                "%lu Hz / 10 bit, all low; right side skipped\n",
                PIN_LEFT_PWM, PIN_LEFT_IN1, PIN_LEFT_IN2, PIN_LEFT_STBY,
                static_cast<unsigned long>(PWM_FREQ_HZ));
#else
  Serial.printf("[MOTOR] TB6612 ready: L(PWM=%u IN=%u/%u STBY=%u) "
                "R(PWM=%u IN=%u/%u STBY=%u) %lu Hz / 10 bit, all low\n",
                PIN_LEFT_PWM, PIN_LEFT_IN1, PIN_LEFT_IN2, PIN_LEFT_STBY,
                PIN_RIGHT_PWM, PIN_RIGHT_IN1, PIN_RIGHT_IN2, PIN_RIGHT_STBY,
                static_cast<unsigned long>(PWM_FREQ_HZ));
#endif
  return true;
}

void Motor::writeSide(uint8_t pwmPin, uint8_t in1Pin, uint8_t in2Pin,
                      int percent) {
  if (percent > 100) {
    percent = 100;
  } else if (percent < -100) {
    percent = -100;
  }
  const uint8_t stbyPin = (pwmPin == PIN_LEFT_PWM) ? PIN_LEFT_STBY
                                                   : PIN_RIGHT_STBY;
  const ledc_channel_t channel =
      (pwmPin == PIN_LEFT_PWM) ? LEFT_CHANNEL : RIGHT_CHANNEL;

  if (percent == 0) {
    writeDuty(channel, 0);
    digitalWrite(in1Pin, LOW);
    digitalWrite(in2Pin, LOW);
    digitalWrite(stbyPin, LOW);  // 休眠 = 输出高阻，和「停」语义一致
    return;
  }

  // 2026-11-27 按侧取反：等价于交换 IN1/IN2，PWM 幅值不变（见 Motor.h 顶部说明）。
  const bool invert = (pwmPin == PIN_LEFT_PWM) ? (MOTOR_LEFT_INVERT != 0)
                                               : (MOTOR_RIGHT_INVERT != 0);
  if (invert) {
    percent = -percent;
  }

  // 方向：正 = IN1 高 / IN2 低，负 = IN1 低 / IN2 高。
  digitalWrite(in1Pin, percent > 0 ? HIGH : LOW);
  digitalWrite(in2Pin, percent > 0 ? LOW : HIGH);
  digitalWrite(stbyPin, HIGH);  // 先使能再调速，顺序不能反
  writeDuty(channel, percent > 0 ? percent : -percent);
}

void Motor::setPercent(int leftPercent, int rightPercent) {
  if (!s_ready) {
    return;  // begin() 未完成：绝不写任何电平
  }
  writeSide(PIN_LEFT_PWM, PIN_LEFT_IN1, PIN_LEFT_IN2, leftPercent);
#if MOTOR_SINGLE_LEFT
  (void)rightPercent;  // 单驱动：右侧未接，不写任何电平
#else
  writeSide(PIN_RIGHT_PWM, PIN_RIGHT_IN1, PIN_RIGHT_IN2, rightPercent);
#endif
}

void Motor::stop() {
  if (!s_ready) {
    return;
  }
  writeDuty(LEFT_CHANNEL, 0);
  digitalWrite(PIN_LEFT_IN1, LOW);
  digitalWrite(PIN_LEFT_IN2, LOW);
  digitalWrite(PIN_LEFT_STBY, LOW);
#if !MOTOR_SINGLE_LEFT
  writeDuty(RIGHT_CHANNEL, 0);
  digitalWrite(PIN_RIGHT_IN1, LOW);
  digitalWrite(PIN_RIGHT_IN2, LOW);
  digitalWrite(PIN_RIGHT_STBY, LOW);
#endif
}

bool Motor::ready() {
  return s_ready;
}

size_t Motor::formatPins(char* buf, size_t len) {
  // 2026-11-28 四层取证的第 4 层：引脚真实电平（取反之后的结果）。
  // 紧凑格式，能塞进一条 LOG 帧（DAT/LOG 的 PAYLOAD 只有 103 字节）：
  //   PINS L4=1023/5:0/6:1/7:1 R1=1023/2:1/42:0/41:1
  //   读法：L< PWM 占空比 >/< IN1 脚号 >:< 电平 >/< IN2 ... >/< STBY ... >
  if (buf == nullptr || len == 0) {
    return 0;
  }
#if MOTOR_SINGLE_LEFT
  const int written =
      snprintf(buf, len, "PINS L%u=%lu/%u:%d/%u:%d/%u:%d R=skip",
               static_cast<unsigned>(PIN_LEFT_PWM),
               static_cast<unsigned long>(ledc_get_duty(LEDC_MODE, LEFT_CHANNEL)),
               static_cast<unsigned>(PIN_LEFT_IN1), digitalRead(PIN_LEFT_IN1),
               static_cast<unsigned>(PIN_LEFT_IN2), digitalRead(PIN_LEFT_IN2),
               static_cast<unsigned>(PIN_LEFT_STBY), digitalRead(PIN_LEFT_STBY));
#else
  const int written = snprintf(
      buf, len, "PINS L%u=%lu/%u:%d/%u:%d/%u:%d R%u=%lu/%u:%d/%u:%d/%u:%d",
      static_cast<unsigned>(PIN_LEFT_PWM),
      static_cast<unsigned long>(ledc_get_duty(LEDC_MODE, LEFT_CHANNEL)),
      static_cast<unsigned>(PIN_LEFT_IN1), digitalRead(PIN_LEFT_IN1),
      static_cast<unsigned>(PIN_LEFT_IN2), digitalRead(PIN_LEFT_IN2),
      static_cast<unsigned>(PIN_LEFT_STBY), digitalRead(PIN_LEFT_STBY),
      static_cast<unsigned>(PIN_RIGHT_PWM),
      static_cast<unsigned long>(ledc_get_duty(LEDC_MODE, RIGHT_CHANNEL)),
      static_cast<unsigned>(PIN_RIGHT_IN1), digitalRead(PIN_RIGHT_IN1),
      static_cast<unsigned>(PIN_RIGHT_IN2), digitalRead(PIN_RIGHT_IN2),
      static_cast<unsigned>(PIN_RIGHT_STBY), digitalRead(PIN_RIGHT_STBY));
#endif
  if (written < 0) {
    return 0;
  }
  const size_t used = static_cast<size_t>(written);
  return used < len ? used : len - 1;
}

void Motor::dumpPins(const char* tag) {
  char text[96];
  formatPins(text, sizeof(text));
  Serial.printf("[MOTOR] %s %s\n", tag, text);
}

#else  // MOTOR_OUTPUT_ENABLE == 0

bool Motor::begin() {
  Serial.println("[MOTOR] output disabled by MOTOR_OUTPUT_ENABLE=0");
  return true;
}

void Motor::setPercent(int, int) {}

void Motor::stop() {}

bool Motor::ready() {
  return false;
}

void Motor::dumpPins(const char*) {}

size_t Motor::formatPins(char* buf, size_t len) {
  if (buf != nullptr && len > 0) {
    buf[0] = '\0';
  }
  return 0;
}

#endif  // MOTOR_OUTPUT_ENABLE
