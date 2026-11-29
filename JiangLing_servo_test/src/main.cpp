/*
 * ============================================================
 * JiangLing_servo_test —— 舵机受限行程自检 / 标定固件
 * ============================================================
 * 与上一版的关键区别：**上电不再做 0→180 满行程扫描**。
 * 机构已装好、行程被机械限位卡住，满行程会直接顶死堵转。
 *
 * 现在的行为：
 *   1) 上电只回到各自允许范围的中心，然后静止等串口命令；
 *   2) 任何角度先 clamp 到 [MIN_DEG, MAX_DEG]，越界打印提示；
 *   3) 所有动作按 MOVE_INTERVAL_MS / 1° 斜率平滑移动，不瞬跳；
 *   4) 串口可标定上下限并 SAVE 到 NVS，掉电保留。
 *
 * 【独立工程】
 *   不引用 JiangLing_ctrl 的任何文件；测完把整车固件刷回去即可。
 *
 * 【引脚】
 *   16/17 已被四路红外测速（PCNT unit1/unit2）占用（Sensor.h L74-L75），
 *   本固件不使用。当前：
 *     舵机 A 信号 -> GPIO21
 *     舵机 B 信号 -> GPIO14（整车固件里是 TFT_RST，自检时拔掉屏幕 RST 线）
 *
 * 【电源】
 *   舵机 VCC 走 5 V，GND 与主控共地；不要从主控 5V 针取电，
 *   堵转峰值会拉低 5 V 轨导致主控复位。
 *
 * 【串口】
 *   UART0（GPIO43 TX / GPIO44 RX），115200 8N1。
 *   USB-CDC 口看不到日志。
 * ============================================================
 */
#include <Arduino.h>
#include <Preferences.h>
#include <ctype.h>
#include <driver/ledc.h>
#include <esp_system.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

namespace {

// ============================================================
// 可调常量（现场只改这一块）
// ============================================================

// ---- 每路舵机的标定范围默认值（度）：中心 90 ± 10 ----
// 只在 LIM ON 时生效；上电默认 LIM OFF（无保护，仅 0~180 硬件边界）。
// 保留 ±10 作为首次启用保护时的保守兜底，标定后由 NVS 覆盖。
constexpr int16_t SERVO_A_MIN_DEG = 80;
constexpr int16_t SERVO_A_MAX_DEG = 100;
constexpr int16_t SERVO_B_MIN_DEG = 80;
constexpr int16_t SERVO_B_MAX_DEG = 100;

// ---- 运动参数 ----
constexpr int16_t STEP_DEG = 2;              // A+ / A- 每次微调的角度
constexpr uint16_t MOVE_INTERVAL_MS = 15;    // 每 15 ms 走 1°（斜率限制）
constexpr uint16_t SWEEP_DWELL_MS = 400;     // T 扫描到端点后的停顿

// ---- 脉宽（机械限制的本质是脉宽限制，度数只是给人看的）----
constexpr uint16_t SERVO_MIN_US = 500;   // 0°
constexpr uint16_t SERVO_MAX_US = 2500;  // 180°
constexpr uint16_t TRAVEL_DEG = 180;

// ============================================================
// 引脚
// ============================================================
constexpr uint8_t SERVO_A_PIN = 21;
constexpr uint8_t SERVO_B_PIN = 14;
constexpr uint8_t PIN_RGB = 48;  // 板载 WS2812，仅作“活着”指示

// ============================================================
// LEDC（与整车固件 GimbalControl 一致：50 Hz / 14 bit）
// ============================================================
constexpr ledc_mode_t LEDC_MODE = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t SERVO_TIMER = LEDC_TIMER_0;
constexpr ledc_channel_t CH_A = LEDC_CHANNEL_0;
constexpr ledc_channel_t CH_B = LEDC_CHANNEL_1;
constexpr ledc_timer_bit_t SERVO_RESOLUTION = LEDC_TIMER_14_BIT;
constexpr uint32_t SERVO_DUTY_MAX = (1u << 14) - 1;  // 16383
constexpr uint32_t SERVO_FREQ_HZ = 50;
constexpr uint32_t SERVO_PERIOD_US = 1000000u / SERVO_FREQ_HZ;  // 20000

// ============================================================
// 运行状态
// ============================================================
struct Axis {
  char name;
  uint8_t pin;
  ledc_channel_t channel;
  int16_t minDeg;
  int16_t maxDeg;
  int16_t deg;       // 当前实际输出角度
  int16_t target;    // 目标角度（已 clamp）
  bool sweep;        // 是否在 T 扫描中
  int8_t sweepDir;   // +1 向上限走，-1 向下限走
  uint32_t lastMoveMs;
  uint32_t lastFlipMs;
};

Axis axisA = {'A', SERVO_A_PIN, CH_A, SERVO_A_MIN_DEG, SERVO_A_MAX_DEG, 90, 90, false, 1, 0, 0};
Axis axisB = {'B', SERVO_B_PIN, CH_B, SERVO_B_MIN_DEG, SERVO_B_MAX_DEG, 90, 90, false, 1, 0, 0};

char lineBuf[24];
uint8_t lineLen = 0;

// 保护开关：LIM ON 才用 NVS 里标定的 [minDeg, maxDeg]；
// 默认 OFF = 无保护，只保留 0~180 硬件边界。
bool limOn = false;

// 标定模式：与“无保护”区分开的显式状态，进入时强制 LIM OFF 并打印警告。
bool calMode = false;

// 当前步长（A+ / A- 用），可由 STEP 命令修改并持久化。
int16_t stepDeg = STEP_DEG;

int16_t clampPulseDeg(int16_t deg) {
  if (deg < 0) return 0;
  if (deg > static_cast<int16_t>(TRAVEL_DEG)) return static_cast<int16_t>(TRAVEL_DEG);
  return deg;
}

uint16_t usOfDeg(int16_t deg) {
  const int32_t us = SERVO_MIN_US + static_cast<int32_t>(clampPulseDeg(deg)) *
                                          (SERVO_MAX_US - SERVO_MIN_US) / TRAVEL_DEG;
  return static_cast<uint16_t>(us);
}

uint32_t dutyOfUs(uint16_t us) {
  return static_cast<uint32_t>(us) * (SERVO_DUTY_MAX + 1u) / SERVO_PERIOD_US;
}

int16_t rangeLow(const Axis &s) {
  return limOn ? s.minDeg : 0;
}

int16_t rangeHigh(const Axis &s) {
  return limOn ? s.maxDeg : static_cast<int16_t>(TRAVEL_DEG);
}

int16_t clampToRange(const Axis &s, int16_t deg) {
  const int16_t lo = rangeLow(s);
  const int16_t hi = rangeHigh(s);
  if (deg < lo) return lo;
  if (deg > hi) return hi;
  return deg;
}

int16_t centerOf(const Axis &s) {
  return static_cast<int16_t>((s.minDeg + s.maxDeg) / 2);
}

void applyDeg(const Axis &s) {
  ledc_set_duty(LEDC_MODE, s.channel, dutyOfUs(usOfDeg(s.deg)));
  ledc_update_duty(LEDC_MODE, s.channel);
}

void printAxis(const Axis &s, const char *tag) {
  const uint16_t us = usOfDeg(s.deg);
  Serial.printf(
      "[%s] %c GPIO%u deg=%d us=%u duty=%lu target=%d eff=%d..%d lim=%s cal=%s sweep=%s\n", tag,
      s.name, static_cast<unsigned int>(s.pin), static_cast<int>(s.deg),
      static_cast<unsigned int>(us), static_cast<unsigned long>(dutyOfUs(us)),
      static_cast<int>(s.target), static_cast<int>(rangeLow(s)), static_cast<int>(rangeHigh(s)),
      limOn ? "on" : "off", calMode ? "on" : "off", s.sweep ? "on" : "off");
}

void printTable() {
  Serial.println("===== APP 定值表（可直接抄进协议文档）=====");
  Serial.println("| 舵机 | GPIO | minDeg | maxDeg | centerDeg | minUs | maxUs | 分辨率 |");
  Serial.println("|---|---|---|---|---|---|---|---|");
  const Axis *axes[2] = {&axisA, &axisB};
  for (const Axis *s : axes) {
    Serial.printf("| %c | %u | %d | %d | %d | %u | %u | 1 deg |\n", s->name,
                  static_cast<unsigned int>(s->pin), static_cast<int>(s->minDeg),
                  static_cast<int>(s->maxDeg), static_cast<int>(centerOf(*s)),
                  static_cast<unsigned int>(usOfDeg(s->minDeg)),
                  static_cast<unsigned int>(usOfDeg(s->maxDeg)));
  }
}

void printCalibrationSteps() {
  Serial.println("----- 标定流程（默认无保护，照着敲）-----");
  Serial.println("  1. 输入 R 确认两路位置、步长与 lim 状态");
  Serial.println("  2. 输入 A90 / B90 回中心（或 A+ / A- 微调）");
  Serial.println("  3. 默认就是无保护（lim=off）；若显示 lim=on，先 LIM OFF");
  Serial.println("  4. 反复 A+ 往外走，顶到机械限位立刻 S，然后 AU 记 A 上限");
  Serial.println("  5. 反向反复 A- 走到另一侧限位，S 后 AL 记 A 下限；B 用 BU/BL");
  Serial.println("  6. 输入 LIM ON 检查新范围是否可用（T 只能在 LIM ON 下扫）");
  Serial.println("  7. 输入 SAVE 写 NVS，再输入 P 打印 APP 定值表");
  Serial.println("  任何时候输入 S 立即停止并保持当前位置（不归零）");
}

void printHelp() {
  Serial.println("----- 命令 -----");
  Serial.println("  ?         帮助");
  Serial.println("  A90       A 走绝对 90 度（B90 同理，注意 B10 是绝对 10 度不是步进）");
  Serial.println("  A+ / A-   按当前步长微调（B+ / B- 同理）");
  Serial.println("  A+10     单次走 10 度，不改全局步长（B-5 同理）");
  Serial.println("  STEP 10   把全局步长改成 10 度并写 NVS（范围 1..90）");
  Serial.println("  AR 60 120 临时把 A 范围改成 60..120（BR 同理，SAVE 才写 NVS）");
  Serial.println("  LIM ON    启用 NVS 标定范围保护；LIM OFF 关闭（上电默认 OFF）");
  Serial.println("  CAL       进入标定模式（强制 LIM OFF，仅保留 0~180）");
  Serial.println("  CAL OFF   退出标定模式");
  Serial.println("  S         停止并保持当前位置，不归零");
  Serial.println("  T         在标定范围内来回扫（仅 LIM ON 时可用）");
  Serial.println("  U / L     把当前角度记为上限 / 下限（两路同时）");
  Serial.println("  AU/AL     只标定 A；BU/BL 只标定 B");
  Serial.println("  SAVE      两路范围写入 NVS");
  Serial.println("  R         打印范围、位置、脉宽、步长与保护状态");
  Serial.println("  P         打印 APP 定值表");
  printCalibrationSteps();
}

void loadRanges() {
  Preferences prefs;
  if (!prefs.begin("servo", true)) {
    Serial.println("[NVS] 打开失败，使用默认范围");
    return;
  }
  const int16_t aMin = prefs.getShort("a_min", SERVO_A_MIN_DEG);
  const int16_t aMax = prefs.getShort("a_max", SERVO_A_MAX_DEG);
  const int16_t bMin = prefs.getShort("b_min", SERVO_B_MIN_DEG);
  const int16_t bMax = prefs.getShort("b_max", SERVO_B_MAX_DEG);
  const int16_t step = prefs.getShort("step", STEP_DEG);
  prefs.end();

  const bool aOk = (aMin >= 0 && aMax <= 180 && aMin < aMax);
  const bool bOk = (bMin >= 0 && bMax <= 180 && bMin < bMax);
  if (aOk) {
    axisA.minDeg = aMin;
    axisA.maxDeg = aMax;
  }
  if (bOk) {
    axisB.minDeg = bMin;
    axisB.maxDeg = bMax;
  }
  if (step >= 1 && step <= 90) {
    stepDeg = step;
  }
  Serial.printf("[NVS] 范围 A=%d..%d(%s) B=%d..%d(%s) step=%d\n", static_cast<int>(axisA.minDeg),
                static_cast<int>(axisA.maxDeg), aOk ? "NVS" : "默认",
                static_cast<int>(axisB.minDeg), static_cast<int>(axisB.maxDeg),
                bOk ? "NVS" : "默认", static_cast<int>(stepDeg));
}

void saveRanges() {
  Preferences prefs;
  if (!prefs.begin("servo", false)) {
    Serial.println("[SAVE] 打开 NVS 失败");
    return;
  }
  prefs.putShort("a_min", axisA.minDeg);
  prefs.putShort("a_max", axisA.maxDeg);
  prefs.putShort("b_min", axisB.minDeg);
  prefs.putShort("b_max", axisB.maxDeg);
  prefs.end();
  Serial.printf("[SAVE] 已写入 NVS：A=%d..%d B=%d..%d\n", static_cast<int>(axisA.minDeg),
                static_cast<int>(axisA.maxDeg), static_cast<int>(axisB.minDeg),
                static_cast<int>(axisB.maxDeg));
  printTable();
}

void setRange(Axis &s, int16_t lo, int16_t hi) {
  s.minDeg = lo;
  s.maxDeg = hi;
  s.target = clampToRange(s, s.target);
  Serial.printf("[AR] %c 临时范围改为 %d..%d（未写 NVS，SAVE 才保存）\n", s.name,
                static_cast<int>(lo), static_cast<int>(hi));
  printAxis(s, "AR");
}

void enterCal() {
  calMode = true;
  limOn = false;
  Serial.println("[CAL] !!! 警告：标定模式已进入，行程保护已关闭（LIM OFF，仅保留 0~180）!!!");
  Serial.println("[CAL] !!! 顶到机械限位或听到异响，立刻输入 S !!!");
  Serial.printf("[CAL] 当前已标范围 A=%d..%d B=%d..%d；标完用 AU/AL/BU/BL 记限位\n",
                static_cast<int>(axisA.minDeg), static_cast<int>(axisA.maxDeg),
                static_cast<int>(axisB.minDeg), static_cast<int>(axisB.maxDeg));
}

void exitCal() {
  calMode = false;
  Serial.println("[CAL] 已退出标定模式；保护仍为 LIM OFF，输入 LIM ON 才会启用新范围");
  Serial.printf("[CAL] 新范围 A=%d..%d B=%d..%d，记得 SAVE\n",
                static_cast<int>(axisA.minDeg), static_cast<int>(axisA.maxDeg),
                static_cast<int>(axisB.minDeg), static_cast<int>(axisB.maxDeg));
}

void setLimit(bool on) {
  if (on && calMode) {
    Serial.println("[LIM] 标定模式下不能开保护，先 CAL OFF");
    return;
  }
  limOn = on;
  axisA.target = clampToRange(axisA, axisA.target);
  axisB.target = clampToRange(axisB, axisB.target);
  Serial.printf("[LIM] 行程保护 %s，生效范围 A=%d..%d B=%d..%d\n", on ? "ON" : "OFF",
                static_cast<int>(rangeLow(axisA)), static_cast<int>(rangeHigh(axisA)),
                static_cast<int>(rangeLow(axisB)), static_cast<int>(rangeHigh(axisB)));
  printAxis(axisA, "LIM");
  printAxis(axisB, "LIM");
}

void saveStep(int16_t value) {
  stepDeg = value;
  Preferences prefs;
  if (!prefs.begin("servo", false)) {
    Serial.println("[STEP] NVS 打开失败，步长只在本次运行有效");
    return;
  }
  prefs.putShort("step", value);
  prefs.end();
  Serial.printf("[STEP] 步长=%d 度（已写 NVS）\n", static_cast<int>(value));
}

void setTarget(Axis &s, int16_t deg, const char *tag) {
  const int16_t clamped = clampToRange(s, deg);
  if (clamped != deg) {
    Serial.printf("[CLAMP] %c 请求 %d 度 -> 夹到 %d 度（范围 %d..%d）\n", s.name,
                  static_cast<int>(deg), static_cast<int>(clamped),
                  static_cast<int>(rangeLow(s)), static_cast<int>(rangeHigh(s)));
  }
  s.target = clamped;
  s.sweep = false;
  printAxis(s, tag);
}

void stepBy(Axis &s, int16_t delta) {
  setTarget(s, static_cast<int16_t>(s.target + delta), "STEP");
}

void stopAll() {
  axisA.target = axisA.deg;
  axisB.target = axisB.deg;
  axisA.sweep = false;
  axisB.sweep = false;
  Serial.println("[S] 已停止，保持当前位置（不归零）");
  printAxis(axisA, "S");
  printAxis(axisB, "S");
}

void startSweep() {
  if (!limOn) {
    Serial.println("[T] 已拒绝：当前无保护，扫描会直接顶到 0/180 限位硬顶");
    Serial.println("[T] 先 LIM ON 用标定范围扫描，或手动 A+ / A- 逐步探限位");
    return;
  }
  Serial.println("[T] 开始在标定范围内来回扫，输入 S 停止");
  Axis *axes[2] = {&axisA, &axisB};
  for (Axis *s : axes) {
    s->sweep = true;
    s->sweepDir = 1;
    s->target = s->maxDeg;
    s->lastFlipMs = millis();
    printAxis(*s, "T");
  }
}

void setUpper(Axis &s) {
  s.maxDeg = s.deg;
  if (s.minDeg > s.maxDeg) s.minDeg = s.maxDeg;
  if (s.target > s.maxDeg) s.target = s.maxDeg;
  printAxis(s, "U");
}

void setLower(Axis &s) {
  s.minDeg = s.deg;
  if (s.maxDeg < s.minDeg) s.maxDeg = s.minDeg;
  if (s.target < s.minDeg) s.target = s.minDeg;
  printAxis(s, "L");
}

void updateAxis(Axis &s, uint32_t now) {
  if (s.deg == s.target) {
    if (s.sweep && now - s.lastFlipMs >= SWEEP_DWELL_MS) {
      s.sweepDir = static_cast<int8_t>(-s.sweepDir);
      s.target = (s.sweepDir > 0) ? s.maxDeg : s.minDeg;
      s.lastFlipMs = now;
      printAxis(s, "SWEEP");
    }
    return;
  }
  if (now - s.lastMoveMs >= MOVE_INTERVAL_MS) {
    s.lastMoveMs = now;
    s.deg = static_cast<int16_t>(s.deg + (s.target > s.deg ? 1 : -1));
    applyDeg(s);
  }
}

void handleCommand(char *cmd) {
  char up[24];
  const size_t n = strlen(cmd);
  for (size_t i = 0; i < n && i < sizeof(up) - 1; ++i) {
    up[i] = static_cast<char>(toupper(static_cast<unsigned char>(cmd[i])));
  }
  up[n < sizeof(up) ? n : sizeof(up) - 1] = '\0';

  // 拆出第一个空格后的参数（用于 AR 60 120 / CAL OFF）。
  char *arg = strchr(up, ' ');
  if (arg != nullptr) {
    *arg++ = '\0';
    while (*arg == ' ') ++arg;
  }

  if (strcmp(up, "?") == 0) {
    printHelp();
    return;
  }
  if (strcmp(up, "CAL") == 0) {
    if (arg != nullptr && strcasecmp(arg, "OFF") == 0) {
      exitCal();
    } else {
      enterCal();
    }
    return;
  }
  if (strcmp(up, "AR") == 0 || strcmp(up, "BR") == 0) {
    Axis &s = (up[0] == 'A') ? axisA : axisB;
    int lo = -1;
    int hi = -1;
    if (arg == nullptr || sscanf(arg, "%d %d", &lo, &hi) != 2) {
      Serial.println("[ERR] 用法：AR 60 120 / BR 30 150（单位：度）");
      return;
    }
    if (lo < 0 || hi > 180 || lo >= hi) {
      Serial.printf("[ERR] 范围非法：%d..%d（要求 0<=min<max<=180）\n", lo, hi);
      return;
    }
    setRange(s, static_cast<int16_t>(lo), static_cast<int16_t>(hi));
    return;
  }
  if (strcmp(up, "STEP") == 0) {
    const int v = (arg != nullptr) ? atoi(arg) : 0;
    if (arg == nullptr || v <= 0 || v > 90) {
      Serial.println("[ERR] 用法：STEP 1..90（单位：度）");
      return;
    }
    saveStep(static_cast<int16_t>(v));
    return;
  }
  if (strcmp(up, "LIM") == 0) {
    if (arg == nullptr) {
      Serial.println("[ERR] 用法：LIM ON / LIM OFF");
      return;
    }
    if (strcasecmp(arg, "ON") == 0) {
      setLimit(true);
    } else if (strcasecmp(arg, "OFF") == 0) {
      setLimit(false);
    } else {
      Serial.println("[ERR] 用法：LIM ON / LIM OFF");
    }
    return;
  }
  if (strcmp(up, "R") == 0) {
    printAxis(axisA, "R");
    printAxis(axisB, "R");
    Serial.printf("[R] step=%d deg lim=%s cal=%s\n", static_cast<int>(stepDeg),
                  limOn ? "on" : "off", calMode ? "on" : "off");
    return;
  }
  if (strcmp(up, "P") == 0) {
    printTable();
    return;
  }
  if (strcmp(up, "SAVE") == 0) {
    saveRanges();
    return;
  }
  if (strcmp(up, "S") == 0) {
    stopAll();
    return;
  }
  if (strcmp(up, "T") == 0) {
    startSweep();
    return;
  }
  if (strcmp(up, "U") == 0) {
    setUpper(axisA);
    setUpper(axisB);
    return;
  }
  if (strcmp(up, "L") == 0) {
    setLower(axisA);
    setLower(axisB);
    return;
  }
  if (strcmp(up, "AU") == 0) {
    setUpper(axisA);
    return;
  }
  if (strcmp(up, "AL") == 0) {
    setLower(axisA);
    return;
  }
  if (strcmp(up, "BU") == 0) {
    setUpper(axisB);
    return;
  }
  if (strcmp(up, "BL") == 0) {
    setLower(axisB);
    return;
  }

  if (up[0] == 'A' || up[0] == 'B') {
    Axis &s = (up[0] == 'A') ? axisA : axisB;
    const char *rest = up + 1;
    if (rest[0] == '+' || rest[0] == '-') {
      int16_t delta = (rest[0] == '+') ? stepDeg : static_cast<int16_t>(-stepDeg);
      if (rest[1] >= '0' && rest[1] <= '9') {
        const int v = atoi(rest + 1);
        if (v <= 0 || v > 90) {
          Serial.println("[ERR] 单次步长需 1..90（例：A+10 / B-5）");
          return;
        }
        delta = (rest[0] == '+') ? static_cast<int16_t>(v) : static_cast<int16_t>(-v);
      }
      stepBy(s, delta);
      return;
    }
    if (rest[0] >= '0' && rest[0] <= '9') {
      setTarget(s, static_cast<int16_t>(atoi(rest)), "CMD");
      return;
    }
  }

  Serial.printf("[ERR] 未知命令：%s（输入 ? 看帮助）\n", cmd);
}

void pollSerial() {
  while (Serial.available() > 0) {
    const char c = static_cast<char>(Serial.read());
    if (c == '\r' || c == '\n') {
      if (lineLen > 0) {
        lineBuf[lineLen] = '\0';
        handleCommand(lineBuf);
        lineLen = 0;
      }
    } else if (lineLen < sizeof(lineBuf) - 1) {
      lineBuf[lineLen++] = c;
    }
  }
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

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println("[SERVO] ===== 受限行程自检 / 标定固件启动 =====");
  Serial.printf("[SERVO] reset_reason=%d build=%s %s\n", static_cast<int>(esp_reset_reason()),
                __DATE__, __TIME__);
  Serial.printf("[SERVO] A=GPIO%u B=GPIO%u，步长 %d 度，斜率 1 度/%u ms\n",
                static_cast<unsigned int>(SERVO_A_PIN),
                static_cast<unsigned int>(SERVO_B_PIN), static_cast<int>(STEP_DEG),
                static_cast<unsigned int>(MOVE_INTERVAL_MS));

  loadRanges();

  ledc_timer_config_t timer = {};
  timer.speed_mode = LEDC_MODE;
  timer.duty_resolution = SERVO_RESOLUTION;
  timer.timer_num = SERVO_TIMER;
  timer.freq_hz = SERVO_FREQ_HZ;
  timer.clk_cfg = LEDC_AUTO_CLK;
  if (ledc_timer_config(&timer) != ESP_OK) {
    Serial.println("[SERVO] LEDC timer 配置失败，停止");
    while (true) {
      delay(1000);
    }
  }
  if (!setupChannel(CH_A, SERVO_A_PIN) || !setupChannel(CH_B, SERVO_B_PIN)) {
    Serial.println("[SERVO] LEDC channel 配置失败，停止");
    while (true) {
      delay(1000);
    }
  }

  // 上电只回各自范围的中心，然后静止等命令（不再满行程扫描）。
  axisA.deg = axisA.target = centerOf(axisA);
  axisB.deg = axisB.target = centerOf(axisB);
  applyDeg(axisA);
  applyDeg(axisB);
  rgbLedWrite(PIN_RGB, 0, 16, 0);

  printAxis(axisA, "HOME");
  printAxis(axisB, "HOME");
  Serial.printf("[SERVO] LEDC freq=%lu Hz，已回中心，等待命令\n",
                static_cast<unsigned long>(ledc_get_freq(LEDC_MODE, SERVO_TIMER)));
  Serial.println(
      "[SERVO] 当前状态：无保护（LIM OFF），仅 0~180 硬件边界；输入 LIM ON 启用 NVS 标定范围");
  Serial.printf("[SERVO] 当前步长 %d 度，可用 STEP n 修改\n", static_cast<int>(stepDeg));
  printHelp();
}

void loop() {
  pollSerial();
  const uint32_t now = millis();
  updateAxis(axisA, now);
  updateAxis(axisB, now);
}
