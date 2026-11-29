/*
 * ============================================================
 * main/audio/MicPump.h —— 常开采集泵（麦克风的唯一读者）
 * ============================================================
 * 【职责】
 *   本模块是固件里**唯一**调用 Mic::read() 的地方（Record 录音除外，见下）。
 *   麦克风常开，按 20 ms 一帧（320 采样）累积，凑满一帧后按固定优先级分发：
 *
 *     Record 前台录音 > Voice 语音通话 > AI 上行 > 空闲音量触发
 *
 *   状态只在帧边界切换，任一时刻只有一方拿到这一帧，不会再出现两方
 *   同时从同一个 I2S RX DMA 抢数据。
 *
 * 【为什么 Record 例外】
 *   Record（CMD_RECORD 录音）是一次性的前台操作，自有完整状态机与回放，
 *   本轮不改它。MicPump 在 Record::isBusy() 期间**不读麦**，把 DMA 完整
 *   让给 Record 现有直读路径，避免改动录音功能。
 *
 * 【音量触发（VAD）】
 *   空闲态用每帧的 RMS / 峰值 / 波峰因子判断用户是否开口，命中后只调
 *   AiLink::wake()。全部阈值集中在本文件下方常量区，调参只改那里。
 * ============================================================
 */
#ifndef AUDIO_MIC_PUMP_H
#define AUDIO_MIC_PUMP_H

#include <Arduino.h>

// ==================== 音量触发常量（集中一处，调参只改这里）====================
#define VT_FRAME_MS 20              // 一帧音频时长
#define VT_FRAME_SAMPLES 320        // 20 ms @ 16 kHz
#define VT_RMS_THRESHOLD 1200       // 一帧 RMS 超过此值才算「有声」
#define VT_CONSEC_FRAMES 5          // 连续多少帧有声才进入候选
#define VT_MIN_VOICED_MS 300        // 累计有声时长下限
#define VT_HANGOVER_MS 600          // 低于阈值后多久才把累计时长清零
#define VT_PEAK_MIN 4000            // 单帧绝对峰值下限，挡掉平稳底噪
#define VT_CREST_X100 250           // 波峰因子下限 ×100（250 = 2.5）
#define VT_REARM_SILENCE_MS 800     // 触发后需要多少毫秒安静才重新武装
#define VT_COOLDOWN_MS 2000         // 两次触发之间的最小间隔
#define VT_DISABLE_WHILE_TTS 1      // 1 = AI 播报期间禁用触发
#define VT_LOG 0                    // 0 = 静音（默认）；1 = 每 100 ms 打一行 [VAD] rms/peak/crest，并打印触发日志，供真机校准

namespace MicPump {

// 启动采集泵：必须在 Mic::begin() 成功之后调用。
bool begin();

// 主循环调用：累积到一帧后分发；全程非阻塞。
void update();

bool isRunning();

}  // namespace MicPump

#endif  // AUDIO_MIC_PUMP_H
