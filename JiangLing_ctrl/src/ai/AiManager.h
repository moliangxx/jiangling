/*
 * ai/AiManager.h —— 语音 / AI 总管理类（上层统筹）
 *
 * 管什么：
 *   1. 音频链路生命周期：调用 AudioManager 依次起 Speaker（音响）→ Mic（麦克风）
 *      → MicPump/Record，失败按原顺序回滚；
 *   2. AI 会话：begin() 启动握手链路（WiFi → OTA → WSS，独立任务，不阻塞）；
 *   3. 语音语义入口：wake / closeSession / requestAbort，以及稳定数据要用的
 *      Client-Id 与激活码；
 *   4. 每轮调度：update() 把音频状态机（录音 / 回放 / 常开采集泵）推进一格。
 *
 * 不管什么：
 *   - 不碰 WiFi 连接、不解析命令、不组装回执（comm/ 负责）；
 *   - 不控电机 / 舵机（motion/ 负责）；
 *   - 不直接读写 I2S 寄存器：音响由 audio/Speaker、麦克风由 audio/Mic 各自驱动。
 *
 * 分层：Speaker / Mic（底层硬件）→ AudioManager（音频内务）→ AiManager（总控）。
 */
#ifndef JIANGLING_AI_MANAGER_H
#define JIANGLING_AI_MANAGER_H

#include <Arduino.h>

#include "../audio/AudioManager.h"

class AiManager {
  public:
    // 一次拉起音频底层与 AI 握手链路；音频失败只记日志，不阻断 AI 任务。
    void begin();

    // 每轮推进音频状态机（录音 / 回放 / 采集泵），非阻塞。
    void update();

    bool isStarted() const;

    // 语音按钮三态：开始收音 / 结束会话 / 只打断当前播报。
    void wake();
    void closeSession();
    void requestAbort();

    // 稳定数据推送用：运行期恒定的 Client-Id 与激活码。
    String clientId() const;
    String activationCode() const;

    // 音频底层是否就绪（喇叭 + 麦克风都初始化成功）。
    bool audioReady() const {
      return Audio.recordReady();
    }
};

extern AiManager Ai;

#endif  // JIANGLING_AI_MANAGER_H
