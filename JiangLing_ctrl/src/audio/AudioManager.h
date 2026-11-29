/*
 * audio/AudioManager.h —— 音频上层统筹（麦克风 + 音响两路底层）
 *
 * 职责：
 *   1. 上电顺序由本类统一编排：Speaker（功放/I2S 发送）→ Mic（I2S 接收）
 *      → MicPump（常开采集泵）→ Record（录音缓冲）；
 *   2. 任何一路失败只降级、不重启：喇叭失败退掉麦克风引用，不留半开总线；
 *   3. 主循环推进一步：Record 状态机 + MicPump 采集分发。
 *
 * 边界：
 *   不做协议解析、不组回执；命令层只通过 Speaker/Mic/Record 的既有接口取状态。
 */
#ifndef JIANGLING_AUDIO_MANAGER_H
#define JIANGLING_AUDIO_MANAGER_H

#include <stdint.h>

class AudioManager {
  public:
    // 全双工音频总线上电：Speaker → Mic → MicPump，随后分配录音缓冲。
    void begin();

    // 主循环调用：录音/回放状态机 + 常开采集泵，全程非阻塞。
    void update();

    // 录音缓冲是否可用，以及当前缓冲允许的最长秒数（命令层拒绝超长录音时用）。
    bool recordReady() const;
    uint16_t recordMaxSeconds() const;
};

extern AudioManager Audio;

#endif  // JIANGLING_AUDIO_MANAGER_H
