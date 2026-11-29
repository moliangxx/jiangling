/*
 * MicPump.cpp —— 常开采集与三态分发 + 音量触发。
 *
 * 设计见 MicPump.h 文件头。要点：
 *   - 只有本文件调用 Mic::read()（Record 忙时让路）；
 *   - Voice / AiLink 都改成「被推送」，不再自己读麦；
 *   - VAD 阈值来自 MicPump.h 的 VT_* 常量。
 */
#include "MicPump.h"

#include <Arduino.h>
#include <math.h>

#include "../ai/AiLink.h"
#include "../ai/WakeWord.h"
#include "Mic.h"
#include "Record.h"
#include "../comm/wifi/Voice.h"

namespace {

bool s_started = false;

// 帧累积缓冲：Mic::read 单次最多 512，这里 320 一帧。
int16_t s_frame[VT_FRAME_SAMPLES];
size_t s_fill = 0;

// VAD 状态。
uint16_t s_consecVoiced = 0;
uint32_t s_voicedMs = 0;
uint32_t s_lastLoudMs = 0;
uint32_t s_lastTriggerMs = 0;
bool s_armed = true;
uint32_t s_lastLogMs = 0;

struct FrameStat {
  uint32_t rms;
  uint32_t peak;
  uint32_t crestX100;
};

FrameStat measure(const int16_t* samples, size_t count) {
  uint64_t sumSquares = 0;
  uint32_t peak = 0;
  for (size_t i = 0; i < count; ++i) {
    const int32_t v = samples[i];
    const uint32_t absV = static_cast<uint32_t>(v < 0 ? -v : v);
    if (absV > peak) {
      peak = absV;
    }
    sumSquares += static_cast<uint64_t>(static_cast<int64_t>(v) * v);
  }
  FrameStat st;
  st.rms = count > 0
               ? static_cast<uint32_t>(sqrtf(static_cast<float>(sumSquares) / count))
               : 0;
  st.peak = peak;
  st.crestX100 = st.rms > 0 ? (peak * 100 / st.rms) : 0;
  return st;
}

void feedTrigger(const FrameStat& st, uint32_t now) {
#if VT_LOG
  if (static_cast<uint32_t>(now - s_lastLogMs) >= 100) {
    s_lastLogMs = now;
    Serial.printf("[VAD] rms=%u peak=%u crest=%u\n",
                  static_cast<unsigned>(st.rms),
                  static_cast<unsigned>(st.peak),
                  static_cast<unsigned>(st.crestX100));
  }
#endif

#if VT_DISABLE_WHILE_TTS
  if (AiLink::state() == AiLink::SessionState::Speaking) {
    s_consecVoiced = 0;
    s_voicedMs = 0;
    s_armed = false;  // 播报结束后必须先安静一段时间才允许再触发
    return;
  }
#endif

  const bool loud = st.rms >= VT_RMS_THRESHOLD && st.peak >= VT_PEAK_MIN &&
                    st.crestX100 >= VT_CREST_X100;

  if (loud) {
    s_lastLoudMs = now;
    if (s_consecVoiced < 0xFFFF) {
      ++s_consecVoiced;
    }
    s_voicedMs += VT_FRAME_MS;
  } else {
    s_consecVoiced = 0;
    if (s_lastLoudMs != 0 &&
        static_cast<uint32_t>(now - s_lastLoudMs) >= VT_HANGOVER_MS) {
      s_voicedMs = 0;
    }
    if (s_lastLoudMs != 0 &&
        static_cast<uint32_t>(now - s_lastLoudMs) >= VT_REARM_SILENCE_MS) {
      s_armed = true;
    }
  }

  if (!s_armed) {
    return;
  }
  if (s_consecVoiced < VT_CONSEC_FRAMES || s_voicedMs < VT_MIN_VOICED_MS) {
    return;
  }
  if (s_lastTriggerMs != 0 &&
      static_cast<uint32_t>(now - s_lastTriggerMs) < VT_COOLDOWN_MS) {
    return;
  }

  s_lastTriggerMs = now;
  s_armed = false;
  s_consecVoiced = 0;
  s_voicedMs = 0;
#if VT_LOG
  Serial.printf("[VAD] 触发：rms=%u peak=%u crest=%u\n",
                static_cast<unsigned>(st.rms),
                static_cast<unsigned>(st.peak),
                static_cast<unsigned>(st.crestX100));
#endif
  AiLink::wake();
}

void dispatch(uint32_t now) {
  if (Mic::isBusy()) {
    Voice::feedMic(s_frame, VT_FRAME_SAMPLES);
    return;
  }
  if (AiLink::isListening()) {
    AiLink::feedUplink(s_frame, VT_FRAME_SAMPLES);
    return;
  }
  feedTrigger(measure(s_frame, VT_FRAME_SAMPLES), now);
}

}  // namespace

namespace MicPump {

bool begin() {
  if (s_started) {
    return true;
  }
  if (!Mic::isReady()) {
    Serial.println("[MicPump] begin failed: mic not ready");
    return false;
  }
  s_fill = 0;
  s_consecVoiced = 0;
  s_voicedMs = 0;
  s_lastLoudMs = 0;
  s_lastTriggerMs = 0;
  s_armed = true;
  s_started = true;
  Serial.printf("[MicPump] 常开采集就绪：%d ms / %d 采样一帧\n", VT_FRAME_MS,
                VT_FRAME_SAMPLES);
  return true;
}

void update() {
  if (!s_started || !Mic::isReady()) {
    return;
  }
  // Record 前台录音期间让路：让 Record 自己的直读路径继续工作。
  if (Record::isBusy()) {
    s_fill = 0;
    return;
  }
  // 唤醒词引擎（默认关闭）开启时同样让路，避免两方抢 I2S RX。
  if (WakeWord::isActive()) {
    s_fill = 0;
    return;
  }

  while (s_fill < VT_FRAME_SAMPLES) {
    const size_t n =
        Mic::read(s_frame + s_fill, VT_FRAME_SAMPLES - s_fill);
    if (n == 0) {
      return;  // 暂无新数据，下一轮继续凑
    }
    s_fill += n;
  }

  s_fill = 0;  // 只在帧边界切态
  dispatch(millis());
}

bool isRunning() {
  return s_started;
}

}  // namespace MicPump
