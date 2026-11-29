/*
 * main/sensor/Ultrasonic.cpp —— HC-SR04 非阻塞测距实现，见《数据.md》0x81。
 */
#include "Ultrasonic.h"

#if ULTRASONIC_ENABLE
#include <driver/gpio.h>
#endif

namespace Ultrasonic {
namespace {

#if ULTRASONIC_ENABLE
volatile uint32_t s_riseUs = 0;
volatile uint32_t s_pulseUs = 0;
volatile bool s_rising = false;
volatile bool s_pulseReady = false;

bool s_ready = false;
bool s_waiting = false;     // 已发 TRIG，等回响
bool s_hasResult = false;
uint16_t s_distanceCm = 0xFFFF;
uint32_t s_lastTriggerMs = 0;

constexpr uint16_t INVALID_CM = 0xFFFF;

void IRAM_ATTR onEchoChange() {
  const uint32_t nowUs = micros();
  if (gpio_get_level(static_cast<gpio_num_t>(PIN_ECHO)) != 0) {
    s_riseUs = nowUs;
    s_rising = true;
  } else if (s_rising) {
    s_pulseUs = nowUs - s_riseUs;
    s_rising = false;
    s_pulseReady = true;
  }
}
#endif  // ULTRASONIC_ENABLE

}  // namespace

bool begin() {
#if ULTRASONIC_ENABLE
  pinMode(PIN_TRIG, OUTPUT);
  digitalWrite(PIN_TRIG, LOW);
  pinMode(PIN_ECHO, INPUT);
  attachInterrupt(digitalPinToInterrupt(PIN_ECHO), onEchoChange, CHANGE);
  s_ready = true;
  Serial.printf("[US] HC-SR04 ready: TRIG=GPIO%u ECHO=GPIO%u, %lu ms period, "
                "%lu us timeout\n",
                static_cast<unsigned int>(PIN_TRIG),
                static_cast<unsigned int>(PIN_ECHO),
                static_cast<unsigned long>(MEASURE_PERIOD_MS),
                static_cast<unsigned long>(ECHO_TIMEOUT_US));
  return true;
#else
  Serial.println("[US] disabled (ULTRASONIC_ENABLE=0): no HC-SR04");
  return false;
#endif
}

void update(uint32_t nowMs) {
#if ULTRASONIC_ENABLE
  if (!s_ready) {
    return;
  }
  // 1) 收尾：本轮已经拿到回响，换算成 cm。
  if (s_pulseReady) {
    s_pulseReady = false;
    s_waiting = false;
    const uint32_t pulseUs = s_pulseUs;
    if (pulseUs > 0 && pulseUs <= ECHO_TIMEOUT_US) {
      uint32_t cm = static_cast<uint32_t>(pulseUs * CM_PER_US + 0.5f);
      if (cm < RANGE_MIN_CM) {
        cm = RANGE_MIN_CM;
      }
      s_distanceCm = static_cast<uint16_t>(cm);
      s_hasResult = cm <= RANGE_MAX_CM;
      if (!s_hasResult) {
        s_distanceCm = INVALID_CM;
      }
    } else {
      s_distanceCm = INVALID_CM;
      s_hasResult = false;
    }
  }

  // 2) 超时：发了 TRIG 却一直没等到下降沿，作废本次结果，避免旧值冒充新值。
  if (s_waiting &&
      static_cast<uint32_t>(nowMs - s_lastTriggerMs) >= ECHO_TIMEOUT_MS) {
    s_waiting = false;
    s_rising = false;
    s_distanceCm = INVALID_CM;
    s_hasResult = false;
  }

  // 3) 触发下一次测距。
  if (!s_waiting &&
      static_cast<uint32_t>(nowMs - s_lastTriggerMs) >= MEASURE_PERIOD_MS) {
    s_lastTriggerMs = nowMs;
    s_waiting = true;
    digitalWrite(PIN_TRIG, HIGH);
    delayMicroseconds(TRIGGER_PULSE_US);
    digitalWrite(PIN_TRIG, LOW);
  }
#endif
}

uint16_t distanceCm() {
#if ULTRASONIC_ENABLE
  return s_hasResult ? s_distanceCm : 0xFFFF;
#else
  return 0xFFFF;
#endif
}

bool valid() {
#if ULTRASONIC_ENABLE
  return s_hasResult;
#else
  return false;
#endif
}

bool ready() {
#if ULTRASONIC_ENABLE
  return s_ready;
#else
  return false;
#endif
}

}  // namespace Ultrasonic
