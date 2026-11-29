/*
 * ============================================================
 * JiangLing_motor_test —— 电机 + 四路测速自检固件
 * ============================================================
 * 目的：把四只 TCRT5000 装到四个轮子上后，先确认每一只都对准了码盘 / 反光片。
 *       本固件让轮子自己转，串口每秒打一行四列表格：
 *       这一秒的脉冲数、累计脉冲数、以及 OK / -- 判定。
 *       哪一路是 0，一眼就能看出来，避免装完整车再返工。
 *
 * 【独立工程】
 *   不引用 JiangLing_ctrl / JiangLing_vedio_idf / App 的任何文件；
 *   测完把整车固件刷回去即可。
 *
 * 【接线表】
 *   四只 TCRT5000（每只 4 针：AO / DO / GND / VCC）：
 *     轮位       DO 接         VCC                GND    AO
 *     左后轮     GPIO15        3.3 V（严禁 5 V）   GND    不接
 *     左前轮     GPIO16        3.3 V（严禁 5 V）   GND    不接
 *     右前轮     GPIO17        3.3 V（严禁 5 V）   GND    不接
 *     右后轮     GPIO18        3.3 V（严禁 5 V）   GND    不接
 *   ⚠️ TCRT5000 的 VCC 必须接 3.3 V：接 5 V 时 DO 也变成 5 V，会打坏 ESP32-S3 的 GPIO。
 *   ⚠️ 四路 VCC 可从 DC93512 的 3.3 V 输出取，GND 与主控共地。
 *   ⚠️ AO 是模拟输出，本工程不用，悬空即可。
 *
 *   TB6612FNG 两片（每片只用 A 通道，B 通道控制端并接 A 通道，见 01 文档第二节）：
 *     #1 左侧：PWMA=GPIO1   AIN1=GPIO42  AIN2=GPIO2   STBY=GPIO41
 *     #2 右侧：PWMA=GPIO40  AIN1=GPIO38  AIN2=GPIO39  STBY=GPIO47
 *     VCC=3.3 V（主板 3V3），VM=电池正极（不经降压），GND 与主控共地；
 *     同侧两只电机并联接 AO1 / AO2。
 *
 * 【串口】
 *   UART0（GPIO43 TX / GPIO44 RX），115200 8N1；USB-CDC 口看不到日志。
 *   命令清单见 setup() 里打印的帮助，或发送 ?。
 *
 * 【计数实现】
 *   四路都用 PCNT 硬件计数（unit0~3 的 channel0），与整车 Sensor.cpp 的 SpeedPcnt 同源：
 *   上升沿自增、GPIO 内部上拉、1 µs 毛刺滤波；计数在硬件里完成，不受 loop 抖动影响。
 * ============================================================
 */
#include <Arduino.h>
#include <ctype.h>
#include <driver/ledc.h>
#include <driver/pulse_cnt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

// ============================================================
// 可调常量
// ============================================================
constexpr uint8_t DEFAULT_PWM = 80;      // 上电默认占空比（0~255），先给低速避免冲出去
constexpr uint32_t WINDOW_MS = 1000;     // 统计窗口：1 秒
constexpr size_t CMD_LINE_MAX = 40;      // 串口一行命令的最大长度

// ============================================================
// 四路测速引脚（与整车口径一致）
// ============================================================
constexpr uint8_t PIN_LR = 15;  // 左后
constexpr uint8_t PIN_LF = 16;  // 左前
constexpr uint8_t PIN_RF = 17;  // 右前
constexpr uint8_t PIN_RR = 18;  // 右后

constexpr uint8_t SPEED_COUNT = 4;
constexpr uint8_t SPEED_PINS[SPEED_COUNT] = {PIN_LR, PIN_LF, PIN_RF, PIN_RR};
constexpr const char *SPEED_NAMES[SPEED_COUNT] = {"LR", "LF", "RF", "RR"};
constexpr const char *SPEED_PIN_NAMES[SPEED_COUNT] = {"GPIO15", "GPIO16", "GPIO17", "GPIO18"};
constexpr uint32_t SPEED_GLITCH_FILTER_NS = 1000;  // 窄于 1 µs 的脉冲按毛刺丢弃

// 表格每格宽度：容纳 "%4lu/s %8lu OK"（4+3+8+1+2 = 18 字符）。
// 原来按 3 位脉冲 + 6 位累计（15 字符）设计，某一路因噪声报到 4 位以上时整行后面会错位，
// 看上去像"四列全乱"，所以留足余量。
constexpr int SPEED_CELL_WIDTH = 18;

pcnt_unit_handle_t g_units[SPEED_COUNT] = {};
pcnt_channel_handle_t g_channels[SPEED_COUNT] = {};
uint32_t g_windowPulses[SPEED_COUNT] = {};  // 最近一个完整窗口的脉冲数
uint32_t g_totalPulses[SPEED_COUNT] = {};   // 上电以来累计脉冲数
bool g_speedReady = false;

// ============================================================
// TB6612 引脚与 LEDC（与整车 Motor.cpp 一致：20 kHz / 10 bit）
// ============================================================
constexpr uint8_t PIN_L_PWM = 1;
constexpr uint8_t PIN_L_IN1 = 42;
constexpr uint8_t PIN_L_IN2 = 2;
constexpr uint8_t PIN_L_STBY = 41;

constexpr uint8_t PIN_R_PWM = 40;
constexpr uint8_t PIN_R_IN1 = 38;
constexpr uint8_t PIN_R_IN2 = 39;
constexpr uint8_t PIN_R_STBY = 47;

constexpr ledc_mode_t LEDC_MODE = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t LEDC_TIMER = LEDC_TIMER_0;
constexpr ledc_channel_t CH_LEFT = LEDC_CHANNEL_0;
constexpr ledc_channel_t CH_RIGHT = LEDC_CHANNEL_1;
constexpr uint32_t PWM_FREQ_HZ = 20000;
constexpr ledc_timer_bit_t PWM_RESOLUTION = LEDC_TIMER_10_BIT;
constexpr int PWM_DUTY_MAX = 1023;  // 10 bit

// 一侧电机的状态：dir = +1 正转、-1 反转、0 停止。
struct Side {
  const char *name;
  uint8_t pwmPin;
  uint8_t in1Pin;
  uint8_t in2Pin;
  uint8_t stbyPin;
  ledc_channel_t channel;
  int8_t dir;
  uint8_t pwm;  // 0~255，用户口径
};

Side g_left = {"L", PIN_L_PWM, PIN_L_IN1, PIN_L_IN2, PIN_L_STBY, CH_LEFT, 0, DEFAULT_PWM};
Side g_right = {"R", PIN_R_PWM, PIN_R_IN1, PIN_R_IN2, PIN_R_STBY, CH_RIGHT, 0, DEFAULT_PWM};

// ============================================================
// 电机控制
// ============================================================
void writePwm(const Side &side, uint8_t pwm) {
  // 用户口径 0~255 线性映射到 10 bit（0~1023）。
  const uint32_t duty = static_cast<uint32_t>(pwm) * PWM_DUTY_MAX / 255;
  ledc_set_duty(LEDC_MODE, side.channel, duty);
  ledc_update_duty(LEDC_MODE, side.channel);
}

// 把一侧的 dir / pwm 真正写到引脚：dir=0 时 PWM=0、IN1=IN2=0、STBY 拉低。
void applySide(Side &side) {
  if (side.dir > 0) {
    digitalWrite(side.in1Pin, HIGH);
    digitalWrite(side.in2Pin, LOW);
  } else if (side.dir < 0) {
    digitalWrite(side.in1Pin, LOW);
    digitalWrite(side.in2Pin, HIGH);
  } else {
    digitalWrite(side.in1Pin, LOW);
    digitalWrite(side.in2Pin, LOW);
  }
  writePwm(side, side.dir == 0 ? 0 : side.pwm);
  digitalWrite(side.stbyPin, side.dir == 0 ? LOW : HIGH);
}

void setDir(Side &side, int8_t dir) {
  side.dir = dir;
  applySide(side);
}

void setPwm(Side &side, uint8_t pwm) {
  side.pwm = pwm;
  // 停止状态下只记值，等下次转动时生效，避免误动作。
  if (side.dir != 0) {
    applySide(side);
  }
}

// 急停：两轮立即停止并把 STBY 拉低（输出高阻）。
void allStop() {
  setDir(g_left, 0);
  setDir(g_right, 0);
}

const char *dirText(int8_t dir) {
  return dir > 0 ? "FWD" : (dir < 0 ? "REV" : "STOP");
}

bool setupLedcChannel(ledc_channel_t channel, uint8_t pwmPin) {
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

bool motorBegin() {
  pinMode(PIN_L_IN1, OUTPUT);
  pinMode(PIN_L_IN2, OUTPUT);
  pinMode(PIN_L_STBY, OUTPUT);
  pinMode(PIN_R_IN1, OUTPUT);
  pinMode(PIN_R_IN2, OUTPUT);
  pinMode(PIN_R_STBY, OUTPUT);

  // 上电先确保全部停：STBY 拉低、方向脚拉低，再配置 PWM。
  digitalWrite(PIN_L_STBY, LOW);
  digitalWrite(PIN_R_STBY, LOW);
  digitalWrite(PIN_L_IN1, LOW);
  digitalWrite(PIN_L_IN2, LOW);
  digitalWrite(PIN_R_IN1, LOW);
  digitalWrite(PIN_R_IN2, LOW);

  ledc_timer_config_t timer = {};
  timer.speed_mode = LEDC_MODE;
  timer.duty_resolution = PWM_RESOLUTION;
  timer.timer_num = LEDC_TIMER;
  timer.freq_hz = PWM_FREQ_HZ;
  timer.clk_cfg = LEDC_AUTO_CLK;
  if (ledc_timer_config(&timer) != ESP_OK) {
    Serial.println("[MOTOR] LEDC timer config FAIL");
    return false;
  }

  const bool okL = setupLedcChannel(CH_LEFT, PIN_L_PWM);
  const bool okR = setupLedcChannel(CH_RIGHT, PIN_R_PWM);
  if (!okL || !okR) {
    Serial.println("[MOTOR] LEDC channel config FAIL");
    return false;
  }

  applySide(g_left);
  applySide(g_right);
  Serial.printf("[MOTOR] TB6612 L: PWM=%u IN1=%u IN2=%u STBY=%u | R: PWM=%u IN1=%u IN2=%u STBY=%u\n",
                PIN_L_PWM, PIN_L_IN1, PIN_L_IN2, PIN_L_STBY,
                PIN_R_PWM, PIN_R_IN1, PIN_R_IN2, PIN_R_STBY);
  return true;
}

// ============================================================
// 四路 PCNT（逻辑同整车 Sensor.cpp 的 SpeedPcnt）
// ============================================================
bool speedBegin() {
  bool ok = true;
  for (uint8_t i = 0; i < SPEED_COUNT; ++i) {
    // 模块 DO 为推挽时内部上拉无影响；开漏模块必须有上拉。
    pinMode(SPEED_PINS[i], INPUT_PULLUP);

    pcnt_unit_config_t unitCfg = {};
    unitCfg.low_limit = -32768;
    unitCfg.high_limit = 32767;
    unitCfg.intr_priority = 0;
    unitCfg.flags.accum_count = 0;
    esp_err_t err = pcnt_new_unit(&unitCfg, &g_units[i]);
    if (err != ESP_OK) {
      Serial.printf("[SPEED] unit%u create failed: %d\n", i, static_cast<int>(err));
      ok = false;
      continue;
    }

    // 毛刺滤波：窄于 1 µs 的脉冲按毛刺丢弃（TCRT5000 + LM393 输出干净）。
    pcnt_glitch_filter_config_t filterCfg = {};
    filterCfg.max_glitch_ns = SPEED_GLITCH_FILTER_NS;
    pcnt_unit_set_glitch_filter(g_units[i], &filterCfg);

    pcnt_chan_config_t chanCfg = {};
    chanCfg.edge_gpio_num = SPEED_PINS[i];
    chanCfg.level_gpio_num = -1;  // 不用方向 / 电平控制，只数边沿
    err = pcnt_new_channel(g_units[i], &chanCfg, &g_channels[i]);
    if (err != ESP_OK) {
      Serial.printf("[SPEED] unit%u channel create failed: %d\n", i, static_cast<int>(err));
      ok = false;
      continue;
    }

    // 上升沿自增、下降沿保持；电平不改变计数方向。
    pcnt_channel_set_edge_action(g_channels[i],
                                 PCNT_CHANNEL_EDGE_ACTION_HOLD,
                                 PCNT_CHANNEL_EDGE_ACTION_INCREASE);
    pcnt_channel_set_level_action(g_channels[i],
                                  PCNT_CHANNEL_LEVEL_ACTION_KEEP,
                                  PCNT_CHANNEL_LEVEL_ACTION_KEEP);

    pcnt_unit_enable(g_units[i]);
    pcnt_unit_clear_count(g_units[i]);
    pcnt_unit_start(g_units[i]);

    // 上拉必须在建通道之后再补一次：pcnt_new_channel() 会按输入模式重配该脚，
    // 有可能把上面的 pinMode(INPUT_PULLUP) 覆盖掉。上拉一旦丢失，模块 DO 为开漏、
    // 或排线接触不良时该脚就浮空，会数出一堆噪声脉冲（表现为静止也有读数、四路乱跳）。
    gpio_set_pull_mode(static_cast<gpio_num_t>(SPEED_PINS[i]), GPIO_PULLUP_ONLY);
  }
  g_speedReady = ok;
  return ok;
}

// 读走这一秒的计数并清零；负数（理论上不该出现）按 0 处理。
void speedCaptureWindow() {
  if (!g_speedReady) {
    return;
  }
  for (uint8_t i = 0; i < SPEED_COUNT; ++i) {
    int count = 0;
    pcnt_unit_get_count(g_units[i], &count);
    pcnt_unit_clear_count(g_units[i]);
    const uint32_t pulses = count > 0 ? static_cast<uint32_t>(count) : 0;
    g_windowPulses[i] = pulses;
    g_totalPulses[i] += pulses;
  }
}

void speedZeroTotals() {
  for (uint8_t i = 0; i < SPEED_COUNT; ++i) {
    g_windowPulses[i] = 0;
    g_totalPulses[i] = 0;
    if (g_speedReady) {
      pcnt_unit_clear_count(g_units[i]);
    }
  }
}

// ============================================================
// 串口表格（固定宽度，方便眼睛扫）
// ============================================================
void printTableHeader() {
  Serial.println();
  Serial.printf("%5s |", "t(s)");
  for (uint8_t i = 0; i < SPEED_COUNT; ++i) {
    char head[24];
    snprintf(head, sizeof(head), "%s %s", SPEED_NAMES[i], SPEED_PIN_NAMES[i]);
    Serial.printf(" %-*s |", SPEED_CELL_WIDTH, head);
  }
  Serial.println();
  Serial.print("------+");
  for (uint8_t i = 0; i < SPEED_COUNT; ++i) {
    for (int k = 0; k < SPEED_CELL_WIDTH + 2; ++k) {
      Serial.print('-');
    }
    Serial.print('+');
  }
  Serial.println();
}

void printTableRow(uint32_t seconds) {
  Serial.printf("%5lu |", static_cast<unsigned long>(seconds));
  for (uint8_t i = 0; i < SPEED_COUNT; ++i) {
    char cell[24];
    // 4 位脉冲 + "/s " + 8 位累计 + 判定，与表头同宽（18 字符）。
    snprintf(cell, sizeof(cell), "%4lu/s %8lu %s",
             static_cast<unsigned long>(g_windowPulses[i]),
             static_cast<unsigned long>(g_totalPulses[i]),
             g_windowPulses[i] > 0 ? "OK" : "--");
    Serial.printf(" %-*s |", SPEED_CELL_WIDTH, cell);
  }
  Serial.println();
}

void printReport() {
  Serial.printf("[STATE] PWM  L=%u R=%u (0~255)\n", g_left.pwm, g_right.pwm);
  Serial.printf("[STATE] DIR  L=%s R=%s\n", dirText(g_left.dir), dirText(g_right.dir));
  Serial.printf("[STATE] STBY L=%d R=%d\n",
                digitalRead(PIN_L_STBY), digitalRead(PIN_R_STBY));
  Serial.printf("[TOTAL] LR=%lu LF=%lu RF=%lu RR=%lu\n",
                static_cast<unsigned long>(g_totalPulses[0]),
                static_cast<unsigned long>(g_totalPulses[1]),
                static_cast<unsigned long>(g_totalPulses[2]),
                static_cast<unsigned long>(g_totalPulses[3]));
  Serial.println("[HINT] Z 清零累计；? 看命令；S 全部停");
}

void printHelp() {
  Serial.println();
  Serial.println("========== 电机 + 四路测速自检 ==========");
  Serial.println("  F            两轮正转（前进）");
  Serial.println("  B            两轮反转（后退）");
  Serial.println("  S / X        全部停止（急停，STBY 拉低）");
  Serial.println("  LF / LB / LS 左轮 正转 / 反转 / 停");
  Serial.println("  RF / RB / RS 右轮 正转 / 反转 / 停");
  Serial.println("  P <0-255>    两轮 PWM（默认 80）");
  Serial.println("  PL <0-255>   左轮 PWM");
  Serial.println("  PR <0-255>   右轮 PWM");
  Serial.println("  R            打印当前 PWM / 方向 / 四路累计脉冲");
  Serial.println("  Z            四路累计脉冲清零");
  Serial.println("  ?            本帮助");
  Serial.println("-----------------------------------------");
  Serial.println("  判定：这一秒有脉冲 = OK，0 脉冲 = --；");
  Serial.println("       某一路长期 -- 说明该只 TCRT5000 没对准码盘。");
  Serial.println("=========================================");
  Serial.println();
}

// ============================================================
// 命令解析
// ============================================================
bool parsePwm(const char *text, uint8_t &out) {
  if (text == nullptr) {
    return false;
  }
  char *end = nullptr;
  const long value = strtol(text, &end, 10);
  if (end == text || *end != '\0' || value < 0 || value > 255) {
    return false;
  }
  out = static_cast<uint8_t>(value);
  return true;
}

void handleCommand(char *line) {
  // 统一转大写，允许用户小写输入。
  for (char *p = line; *p != '\0'; ++p) {
    *p = static_cast<char>(toupper(static_cast<unsigned char>(*p)));
  }

  char *cmd = strtok(line, " \t");
  if (cmd == nullptr) {
    return;
  }
  char *arg = strtok(nullptr, " \t");

  if (strcmp(cmd, "?") == 0) {
    printHelp();
  } else if (strcmp(cmd, "F") == 0) {
    setDir(g_left, 1);
    setDir(g_right, 1);
    Serial.println("[CMD] 两轮正转");
  } else if (strcmp(cmd, "B") == 0) {
    setDir(g_left, -1);
    setDir(g_right, -1);
    Serial.println("[CMD] 两轮反转");
  } else if (strcmp(cmd, "S") == 0 || strcmp(cmd, "X") == 0) {
    allStop();
    Serial.println("[CMD] 全部停止（STBY 拉低）");
  } else if (strcmp(cmd, "LF") == 0) {
    setDir(g_left, 1);
    Serial.println("[CMD] 左轮正转");
  } else if (strcmp(cmd, "LB") == 0) {
    setDir(g_left, -1);
    Serial.println("[CMD] 左轮反转");
  } else if (strcmp(cmd, "LS") == 0) {
    setDir(g_left, 0);
    Serial.println("[CMD] 左轮停止");
  } else if (strcmp(cmd, "RF") == 0) {
    setDir(g_right, 1);
    Serial.println("[CMD] 右轮正转");
  } else if (strcmp(cmd, "RB") == 0) {
    setDir(g_right, -1);
    Serial.println("[CMD] 右轮反转");
  } else if (strcmp(cmd, "RS") == 0) {
    setDir(g_right, 0);
    Serial.println("[CMD] 右轮停止");
  } else if (strcmp(cmd, "P") == 0) {
    uint8_t pwm = 0;
    if (parsePwm(arg, pwm)) {
      setPwm(g_left, pwm);
      setPwm(g_right, pwm);
      Serial.printf("[CMD] 两轮 PWM=%u\n", pwm);
    } else {
      Serial.println("[ERR] 用法：P <0-255>");
    }
  } else if (strcmp(cmd, "PL") == 0) {
    uint8_t pwm = 0;
    if (parsePwm(arg, pwm)) {
      setPwm(g_left, pwm);
      Serial.printf("[CMD] 左轮 PWM=%u\n", pwm);
    } else {
      Serial.println("[ERR] 用法：PL <0-255>");
    }
  } else if (strcmp(cmd, "PR") == 0) {
    uint8_t pwm = 0;
    if (parsePwm(arg, pwm)) {
      setPwm(g_right, pwm);
      Serial.printf("[CMD] 右轮 PWM=%u\n", pwm);
    } else {
      Serial.println("[ERR] 用法：PR <0-255>");
    }
  } else if (strcmp(cmd, "R") == 0) {
    printReport();
  } else if (strcmp(cmd, "Z") == 0) {
    speedZeroTotals();
    Serial.println("[CMD] 四路累计脉冲已清零");
    printTableHeader();
  } else {
    Serial.printf("[ERR] 未知命令 \"%s\"，发送 ? 看帮助\n", cmd);
  }
}

void pollSerial() {
  static char line[CMD_LINE_MAX];
  static size_t len = 0;

  while (Serial.available() > 0) {
    const int ch = Serial.read();
    if (ch < 0) {
      break;
    }
    if (ch == '\r' || ch == '\n') {
      if (len > 0) {
        line[len] = '\0';
        handleCommand(line);
        len = 0;
      }
      continue;
    }
    if (len < CMD_LINE_MAX - 1) {
      line[len++] = static_cast<char>(ch);
    }
  }
}

}  // namespace

// ============================================================
// Arduino 入口
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println("========== JiangLing_motor_test ==========");
  Serial.println("电机 + 四路测速自检（TCRT5000 VCC 必须 3.3V）");

  motorBegin();
  const bool speedOk = speedBegin();
  Serial.printf("[BOOT] 四路 PCNT %s；默认全部停止，PWM=%u\n",
                speedOk ? "就绪" : "初始化失败", DEFAULT_PWM);

  printHelp();
  printTableHeader();
}

void loop() {
  pollSerial();

  static uint32_t lastWindowMs = millis();
  static uint32_t seconds = 0;
  const uint32_t now = millis();
  if (static_cast<uint32_t>(now - lastWindowMs) >= WINDOW_MS) {
    lastWindowMs += WINDOW_MS;
    speedCaptureWindow();
    ++seconds;
    printTableRow(seconds);
  }
}
