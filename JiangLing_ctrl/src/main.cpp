/*
 * main.cpp —— JiangLing AI 程序入口（V1.10 帧协议）
 *
 * 只做编排：串口/日志 → 屏幕（主板，TFT_ENABLE 门控）→ 通信 → 运动 → 传感器
 * → 音频 → 语音通道 → AI 链路。各层内部细节由各自的 Manager 负责：
 *   comm/CommManager      远程通信（wifi / cmd / dat / log / peer / voice）
 *   motion/MotionManager  运动统筹（电机驱动 Motor + 舵机控制 ServoControl）
 *   audio/AudioManager    音频内务（麦克风 Mic + 音响 Speaker 底层）
 *   ai/AiManager          语音 / AI 总类：音频启停编排 + AI 会话
 *
 * 分工红线：命令的执行结果一律走 dat（comm/dat），异常状况一律走 log（comm/log）。
 */
#include <Arduino.h>
#include <cstring>
// 双引号通常用于项目自己的头文件；尖括号用于 Arduino/库提供的头文件。
#include "config/Pin.h"
#include "ai/AiConfig.h"
#include "ai/AiManager.h"
#include "comm/CommManager.h"
#include "comm/log/Log.h"
#include "comm/subBoard/PeerLink.h"
#include "motion/MotionManager.h"
#include "sensor/Sensor.h"
#include "sensor/Ultrasonic.h"
// 屏幕在主板（11/12/16/17/18/21）：TFT_ENABLE=0（见 config/Pin.h）时不包含 TFT 模块，也不调用它。
#if TFT_ENABLE
#include "screen/TFT.h"
#include "ai/AiLink.h"
#endif

using namespace JiangLingProtocol;

// setup 失败后 Arduino 仍会继续调用 loop；用此标志保持程序在安全空闲状态。
namespace {
bool appReady = false;

// 2026-12-01 启动摘要：setup 阶段的 [BOOT] 里程碑同时累积成一段文本，
// 供 WiFi 会话建立后以 LOG 帧发给 App（电池供电拔串口时也能看到启动过程）。
// 固定缓冲、只写一次，避免 String 在启动阶段反复分配。
char g_bootSummary[320] = {0};
size_t g_bootSummaryLen = 0;

void appendBoot(const char* line) {
  if (g_bootSummaryLen + 1 >= sizeof(g_bootSummary)) {
    return;  // 缓冲满，静默丢弃后续里程碑（不影响启动本身）
  }
  const size_t n = strlen(line);
  const size_t room = sizeof(g_bootSummary) - g_bootSummaryLen - 1;
  const size_t copy = n < room ? n : room;
  memcpy(g_bootSummary + g_bootSummaryLen, line, copy);
  g_bootSummaryLen += copy;
  g_bootSummary[g_bootSummaryLen] = 0;
}
}  // namespace

// 供 CommandManager::onClientAttached() 在清日志后把启动摘要入队。
const char* bootSummaryText() { return g_bootSummary; }

// Arduino 框架在上电或复位后自动调用 setup() 一次。
void setup() {
  // 启动阶段直接用 UART0 打里程碑日志，烧入后接 COM3 就能看出卡在哪一步。
  // 与 Log 模块的可选串口开关无关，确保黑屏时也有输出。
  Serial.begin(SERIAL_BAUD_RATE);
  Log.begin(SERIAL_BAUD_RATE);

  // 舵机上电保护：setup 第一件事就把 GPIO13/14 钉在低电平（无脉宽）。
  // 上电到 setup 之间引脚是高阻，越早拉低，舵机被干扰抽动的窗口越短。
  ServoControl::parkPins();

  delay(300);
  Serial.println();
  Serial.println("[BOOT] 1/5 setup begin");
  appendBoot("[BOOT] 1/5 setup begin; ");
  JL_LOGI(LOG_MOD_SYSTEM, SYS_LOG_BANNER,
           LOG_SERIAL_TEXT("=== JiangLing AI display demo ==="));

  // 屏幕：6 线全部接主控（SCLK=12 / MOSI=11 / CS=16 / DC=17 / RST=18 / BL=21），
  // 2026-11-27 方案 A：屏幕六线为 11/12/13/14/9/10（左侧 L15~L20），
  // 与音频 15~18、左电机 4~7、右电机 1/2/42/41、超声 40/39、测速 38、舵机 48/47 不重叠。
  // 2026-11-24 定版：屏幕回装主板，TFT_ENABLE=1；副板只做裸板 TX/RX 桥接。
#if TFT_ENABLE
  Serial.printf("[BOOT] 1/5 TFT pins: SCLK=%d SDA=%d DC=%d RST=%d CS=%d BL=%d\n",
                PIN_12_TFT_SCLK, PIN_11_TFT_MOSI, PIN_13_TFT_DC,
                PIN_9_TFT_RST, PIN_14_TFT_CS, PIN_10_TFT_BL);
  Serial.println("[BOOT] 2/5 TFT init start");
  // 屏幕模块内部会初始化硬件、挂载 SPIFFS 并加载专用中文字库。
  // 行为取舍：屏幕失败只降级为「无显示」，网络照常启动，保证还能连上去看日志。
  if (!TFT.init()) {
    Serial.println("[BOOT] 2/5 TFT init FAIL (SPIFFS/font/pins); continue without screen");
    appendBoot("2/5 TFT=FAIL; ");
    JL_LOGE(LOG_MOD_SYSTEM, SYS_LOG_BOOT_STOP_TFT,
              LOG_SERIAL_TEXT("TFT init failed; continue without screen, network still starts"));
  } else {
    TFT.showAiHome();
    Serial.println("[BOOT] 2/5 TFT init OK, UI drawn");
    appendBoot("2/5 TFT=OK; ");
  }
#else
  // TFT_ENABLE=0 只是临时降级：屏幕仍接在主板 11/12/16/17/18/21，只是本固件不驱动它。
  Serial.println("[BOOT] 2/5 TFT disabled (TFT_ENABLE=0, screen wired but not driven)");
#endif

  // WiFi 是唯一通道：上电默认作 STA 连手机热点；AP 只在连续 3 次退避重连失败后兜底。
  // 凭据不持久化：App 经 TCP 8080 下发的凭据只存 RAM，0xC8 提交后才换网。
  Serial.println("[BOOT] 3/5 WiFi STA start");
  appendBoot("3/5 WIFI=");
  if (!Comm.begin()) {
    Serial.println("[BOOT] 3/5 WiFi STA start FAIL; local stop logic still runs");
    appendBoot("FAIL; ");
  } else {
    appendBoot("OK; ");
  }

  // 运动层：Motor 先把 STBY 拉低、PWM 归零，舵机（GPIO13/14）一并就绪；
  // 放在 WiFi 之后、命令执行器之前：网络没就绪之前不可能有运动命令。
  Serial.println("[BOOT] 3/5 MOTOR init");
  Motion.begin(millis());

  // 传感器：电压检测（GPIO8 / ADC1_CH7）与单路测速（GPIO15，只观测）。
  // 只做采样与上报（观测），不参与运动控制；初始化失败也不阻塞其余功能。
  Serial.println("[BOOT] SENSOR init");
  Sensor::begin();
  // 扩展外设：超声波（9/10）/ 副板链路，各自受编译开关门控（默认 0 = 未接线）。
  Ultrasonic::begin();
  PeerLink::begin();

  // 命令执行链：注册 Cmd 的 ActionHandler（运动回调由 Motion.begin() 注册）。
  Comm.beginPipeline();
  appReady = true;

  // 音频 + AI 统一由 AiManager 拉起：先音频底层（音响 → 麦克风 → 采集泵），再 AI 链路。
  // 音频失败只记录日志并继续运行，不重启、不回退前面的初始化。
  Serial.println("[BOOT] 4/5 AUDIO init start");
  appendBoot("4/5 AUDIO=");
  Ai.begin();
  appendBoot(Ai.audioReady() ? "OK; " : "FAIL; ");

  // 语音轻量帧通道：独立 UDP 8888，与 ctrl 的 TCP 8080 互不相干。
  Serial.println("[BOOT] 5/5 VOICE udp start");
  Comm.beginVoice();
  appendBoot("5/5 VOICE=OK; ");

  // 上电刻意不出声：不排队任何提示音/测试音，需要试听由 App 发 CMD_AUDIO_TEST。
  Serial.println("[BOOT] 5/5 ready");
  appendBoot("ready");
  JL_LOGI(LOG_MOD_SYSTEM, SYS_LOG_READY,
           LOG_SERIAL_TEXT("Display ready. Waiting for WiFi commands."));
}

void loop() {
  // 初始化失败后只保持串口可用：
  // 此时 UDP socket、I2S 可能都还没建好，任何 update() 都可能拿到空句柄。
  if (!appReady) {
    delay(50);
    return;
  }

  // 语音 / AI：音频状态机（录音 / 回放 / 采集泵）由 AiManager 每轮推进，全程非阻塞。
  Ai.update();

  // 通信：命令执行与 DAT 调度 → WiFi 收发 → 语音通道。
  Comm.update();

  // 屏幕：按 250 ms 节流把最新命令刷到命令区，避免每条命令都整块重绘。
#if TFT_ENABLE
  // 底部 AI 回复行（2026-11-26）：固件目前只有语音通道、没有 AI 文本通道，
  // 因此这一行显示会话状态词（待机 / 聆听 / 播报 / 离线），状态变化才重绘。
  {
    static AiLink::SessionState lastAiState = AiLink::SessionState::Offline;
    const AiLink::SessionState aiState = AiLink::state();
    if (aiState != lastAiState) {
      lastAiState = aiState;
      TFT.showAiReply(String("AI：") + AiLink::stateName(aiState));
    }
  }
  TFT.update();
#endif

  // 稍作等待，避免循环无间隔运行而占满 CPU。
  delay(10);
}
