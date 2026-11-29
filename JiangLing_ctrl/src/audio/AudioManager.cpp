/*
 * audio/AudioManager.cpp —— 音频上电编排与主循环推进
 *
 * 日志文本与迁移前 main.cpp 中的 [BOOT] 4/5 段完全一致，
 * 保证串口上的启动轨迹不变（便于对照旧日志排查）。
 */
#include "AudioManager.h"

#include <Arduino.h>

#include "../comm/log/Log.h"
#include "Mic.h"
#include "MicPump.h"
#include "Record.h"
#include "Speaker.h"

using namespace JiangLingProtocol;

void AudioManager::begin() {
  // 喇叭与麦克风共用一个全双工 I2S 总线（AudioBus）：任何一路失败都退掉喇叭引用，
  // 不留半开总线。失败只降级，不重启，也不影响已点亮的 UI 与网络。
  const bool speakerReady = Speaker::begin();
  const bool micReady = speakerReady ? Mic::begin() : false;
  if (!micReady && speakerReady) {
    Speaker::end();
  }
  if (!speakerReady) {
    Serial.println("[BOOT] 4/5 AUDIO init FAIL: code=1 (I2S/功放)");
    JL_LOGE(LOG_MOD_AUDIO, AUDIO_LOG_I2S_FAIL,
            LOG_SERIAL_TEXT("AUDIO init failed: I2S/amplifier"));
  } else if (!micReady) {
    Serial.println("[BOOT] 4/5 AUDIO init FAIL: code=2 (麦克风)");
    JL_LOGE(LOG_MOD_AUDIO, AUDIO_LOG_MIC_FAIL,
            LOG_SERIAL_TEXT("AUDIO init failed: microphone"));
  } else {
    Serial.println("[BOOT] 4/5 AUDIO init OK");
    // 麦克风常开 + 单一读者：Audio 就绪后才启动采集泵。
    MicPump::begin();
  }

  // 录音缓冲：优先 PSRAM，失败退回内部 RAM 并收紧可录秒数；失败只影响录音。
  Serial.printf("[BOOT] 4/5 PSRAM: size=%u B, free=%u B\n",
                static_cast<unsigned int>(ESP.getPsramSize()),
                static_cast<unsigned int>(ESP.getFreePsram()));
  if (Record::begin()) {
    Serial.printf("[BOOT] 4/5 RECORD buffer OK, max=%u s\n",
                  static_cast<unsigned int>(Record::maxSeconds()));
  } else {
    Serial.println("[BOOT] 4/5 RECORD buffer FAIL (CMD_RECORD will answer CANNOT)");
    JL_LOGE(LOG_MOD_RECORD, REC_LOG_BUFFER_ALLOC_FAIL,
            LOG_SERIAL_TEXT("RECORD buffer allocation failed"));
  }
}

void AudioManager::update() {
  // 录音/回放状态机每轮只推进一小块，全程非阻塞。
  Record::update();
  // 采集泵：常开读麦并按帧分发（Voice 通话 > AI 上行 > 音量触发）。
  MicPump::update();
}

bool AudioManager::recordReady() const {
  return Record::isReady();
}

uint16_t AudioManager::recordMaxSeconds() const {
  return Record::maxSeconds();
}

AudioManager Audio;
