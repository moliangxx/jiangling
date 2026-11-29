/*
 * Voice.cpp —— 语音轻量帧的 UDP 收发、读麦泵与抖动缓冲。
 *
 * 设计依据：index/江灵通信协议/语音.md §10（帧定义）、§1.5（会话边界）、
 * §5.3.1（半双工）、§7（状态机）。
 */
#include "Voice.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <stdio.h>
#include <string.h>

#include "../../ai/AiLink.h"
#include "../../ai/WakeWord.h"
#include "../log/Log.h"
#include "../../audio/Mic.h"
#include "../../audio/Speaker.h"
#include "Wifi.h"

namespace {

using namespace JiangLingProtocol;

enum class State : uint8_t {
  Idle = 0,     // 无会话
  Active = 1,   // 双向流（全双工：采集与播放同时进行）
  Closing = 2,  // 收尾（≤ 500 ms）
  Fault = 3,    // 音频未就绪，拒收
};

// 抖动缓冲的一槽：时间戳 + 一帧 PCM16。
struct Slot {
  uint16_t ts;
  int16_t pcm[Voice::SAMPLES_PER_PACKET];
};

State s_state = State::Idle;

WiFiUDP s_udp;
bool s_socketStarted = false;
uint32_t s_nextSocketRetryMs = 0;

// 对端地址：会话首包学习，会话结束遗忘。
IPAddress s_peerIp;
uint16_t s_peerPort = 0;
bool s_peerValid = false;

uint32_t s_lastRxMs = 0;
uint32_t s_lastNonSilentRxMs = 0;  // 0 = 本会话还没收到过非静音包
uint32_t s_lastTxMs = 0;
uint32_t s_nextPlayMs = 0;
uint32_t s_closingUntilMs = 0;
uint32_t s_faultUntilMs = 0;
bool s_playbackMode = false;

// ---- 诊断计数：上行/下行包数与丢包，每秒汇总一次（logStats）----
uint32_t s_upPackets = 0;       // 上行（板 → App）麦克风包成功发出数
uint32_t s_upFailures = 0;      // 上行发送失败数（无对端端点 / beginPacket 失败）
uint32_t s_downPackets = 0;     // 下行（App → 板）音频包收下数
uint32_t s_downLateDrops = 0;   // 下行丢弃：时间戳重复或早于已播帧
uint32_t s_downOverflows = 0;   // 下行丢弃：抖动缓冲满，挤掉最旧
uint32_t s_statsAtMs = 0;       // 上次统计日志时刻
uint32_t s_statsUpPrev = 0;     // 上一窗口结束时的计数快照
uint32_t s_statsUpFailPrev = 0;
uint32_t s_statsDownPrev = 0;
uint32_t s_statsDownDropPrev = 0;

// 抖动缓冲。
Slot s_slots[Voice::JITTER_SLOTS];
uint8_t s_slotCount = 0;
bool s_primed = false;
bool s_hasPlayed = false;
uint16_t s_lastPlayedTs = 0;
int16_t s_lastFrame[Voice::SAMPLES_PER_PACKET];
uint8_t s_plcCount = 0;

// 帧缓冲：MicPump 直接推送整帧，这里只需要记录是否处于采集方向。
size_t s_micFilled = 0;

uint8_t s_txPacket[Voice::PACKET_BYTES];
uint8_t s_rxPacket[Voice::PACKET_BYTES];

bool audioReady() {
  return Mic::isReady() && Speaker::isReady();
}

// 16 bit 时间戳差值（约 65.5 s 回绕）；只用于排序，不是法定序号。
int16_t tsDiff(uint16_t a, uint16_t b) {
  return static_cast<int16_t>(a - b);
}

void resetJitter() {
  s_slotCount = 0;
  s_primed = false;
  s_hasPlayed = false;
  s_plcCount = 0;
  s_lastPlayedTs = 0;
}

void resetMic() {
  s_micFilled = 0;
}

void buildPacket(uint8_t flags, const int16_t* samples, uint16_t ts) {
  s_txPacket[0] = static_cast<uint8_t>(flags | Voice::FLAG_BOARD_TO_APP);
  s_txPacket[1] = static_cast<uint8_t>(ts & 0xFF);
  s_txPacket[2] = static_cast<uint8_t>((ts >> 8) & 0xFF);

  uint8_t* dst = s_txPacket + Voice::HEADER_BYTES;
  if (samples == nullptr) {
    memset(dst, 0, Voice::PCM_BYTES);
    return;
  }
  // PCM16 小端：低字节在前。
  for (size_t i = 0; i < Voice::SAMPLES_PER_PACKET; ++i) {
    const uint16_t raw = static_cast<uint16_t>(samples[i]);
    dst[2 * i] = static_cast<uint8_t>(raw & 0xFF);
    dst[2 * i + 1] = static_cast<uint8_t>((raw >> 8) & 0xFF);
  }
}

bool sendPacket(const int16_t* samples, uint8_t flags) {
  if (!s_peerValid || !s_socketStarted) {
    return false;
  }
  buildPacket(flags, samples, static_cast<uint16_t>(millis() & 0xFFFF));
  if (!s_udp.beginPacket(s_peerIp, s_peerPort)) {
    return false;
  }
  s_udp.write(s_txPacket, Voice::PACKET_BYTES);
  s_udp.endPacket();
  s_lastTxMs = millis();
  return true;
}

// 按时间戳插入：重复/回退（早于已播放帧）的包直接丢。
void pushDownlink(uint16_t ts, const uint8_t* payload) {
  if (s_hasPlayed && tsDiff(ts, s_lastPlayedTs) <= 0) {
    ++s_downLateDrops;
    return;
  }
  for (uint8_t i = 0; i < s_slotCount; ++i) {
    if (s_slots[i].ts == ts) {
      ++s_downLateDrops;
      return;
    }
  }
  // 超水位丢最旧，宁可断一拍也不让延迟无限增长。
  if (s_slotCount >= Voice::JITTER_SLOTS) {
    memmove(&s_slots[0], &s_slots[1],
            sizeof(Slot) * (Voice::JITTER_SLOTS - 1));
    --s_slotCount;
    ++s_downOverflows;
  }

  uint8_t pos = s_slotCount;
  while (pos > 0 && tsDiff(ts, s_slots[pos - 1].ts) < 0) {
    s_slots[pos] = s_slots[pos - 1];
    --pos;
  }
  s_slots[pos].ts = ts;
  for (size_t i = 0; i < Voice::SAMPLES_PER_PACKET; ++i) {
    s_slots[pos].pcm[i] =
        static_cast<int16_t>(payload[2 * i] |
                             (static_cast<uint16_t>(payload[2 * i + 1]) << 8));
  }
  ++s_slotCount;
  ++s_downPackets;
}

void popFront() {
  if (s_slotCount == 0) {
    return;
  }
  memmove(&s_slots[0], &s_slots[1],
          sizeof(Slot) * (Voice::JITTER_SLOTS - 1));
  --s_slotCount;
}

// 播放侧：攒够 3 包起播，之后每 20 ms 一帧；缺包时最多补 2 帧上一帧。
void playNext(uint32_t now) {
  if (!s_primed) {
    if (s_slotCount < Voice::JITTER_PREROLL) {
      return;
    }
    s_primed = true;
    s_nextPlayMs = now;
  }
  if (static_cast<int32_t>(now - s_nextPlayMs) < 0) {
    return;
  }

  if (s_slotCount == 0) {
    if (s_hasPlayed && s_plcCount < 2) {
      Speaker::play(s_lastFrame, Voice::SAMPLES_PER_PACKET);
      ++s_plcCount;
    }
    s_nextPlayMs = now + Voice::FRAME_INTERVAL_MS;
    return;
  }

  const size_t queued =
      Speaker::play(s_slots[0].pcm, Voice::SAMPLES_PER_PACKET);
  if (queued == 0) {
    // DMA 满：保留这一帧，稍后重试（不推进 20 ms 节拍）。
    s_nextPlayMs = now + 5;
    return;
  }

  s_lastPlayedTs = s_slots[0].ts;
  s_hasPlayed = true;
  s_plcCount = 0;
  memcpy(s_lastFrame, s_slots[0].pcm, sizeof(s_lastFrame));
  popFront();

  s_nextPlayMs += Voice::FRAME_INTERVAL_MS;
  if (static_cast<int32_t>(now - s_nextPlayMs) > static_cast<int32_t>(Voice::FRAME_INTERVAL_MS)) {
    // 落后超过一帧就丢掉欠账，避免越播越慢。
    s_nextPlayMs = now + Voice::FRAME_INTERVAL_MS;
  }
}

// 读麦泵已移除：麦克风由 MicPump 统一读取并按帧推送（见 MicPump.h）。
// 这里只保留 MicPump → Voice::feedMic 的组包入口。

// 统计窗口起点：把「上一窗口快照」对齐到当前计数，避免跨会话的差值。
void resetStats(uint32_t now) {
  s_statsAtMs = now;
  s_statsUpPrev = s_upPackets;
  s_statsUpFailPrev = s_upFailures;
  s_statsDownPrev = s_downPackets;
  s_statsDownDropPrev = s_downLateDrops + s_downOverflows;
}

// 诊断：每秒最多一条，打印本窗口的上行/下行包数与丢包。
// 用 JL_LOGTI（文本日志）而不是 JL_LOGD/JL_LOGI：后两者按 (TYPE, param) 做 30 s
// 去重，同一事件码的秒级统计会被整条吞掉；文本日志不去重，同样进 LOG 队列 + 串口。
// 只在 loop() 上下文的 update() 里调用，不违反串口阻塞写的时序红线。
void logStats(uint32_t now) {
  if (static_cast<uint32_t>(now - s_statsAtMs) < Voice::STATS_LOG_MS) {
    return;
  }
  s_statsAtMs = now;

  const uint32_t up = s_upPackets - s_statsUpPrev;
  const uint32_t upFail = s_upFailures - s_statsUpFailPrev;
  const uint32_t down = s_downPackets - s_statsDownPrev;
  const uint32_t downDrop =
      (s_downLateDrops + s_downOverflows) - s_statsDownDropPrev;
  s_statsUpPrev = s_upPackets;
  s_statsUpFailPrev = s_upFailures;
  s_statsDownPrev = s_downPackets;
  s_statsDownDropPrev = s_downLateDrops + s_downOverflows;

  char line[96];
  snprintf(line, sizeof(line), "voice 1s up=%u dn=%u upfail=%u dndrop=%u peer=%s",
           static_cast<unsigned>(up), static_cast<unsigned>(down),
           static_cast<unsigned>(upFail), static_cast<unsigned>(downDrop),
           s_playbackMode ? "talk" : "idle");
  JL_LOGTI(line);
}

void beginSession(const IPAddress& ip, uint16_t port, uint32_t now) {
  s_peerIp = ip;
  s_peerPort = port;
  s_peerValid = true;
  s_state = State::Active;

  resetJitter();
  resetMic();
  s_playbackMode = false;
  s_lastNonSilentRxMs = 0;
  s_lastRxMs = now;
  s_nextPlayMs = now;
  s_lastTxMs = now - Voice::HEARTBEAT_MS;
  resetStats(now);

  // 硬互斥：语音一开，AI 立即让位（语音.md §1.7、§1.9）。
  AiLink::requestAbort();
  // 置麦克风占用标志：App 通话期间 AI / 唤醒词都不得读麦。
  Mic::setBusy(true);
  WakeWord::pause();

  // 回一帧 START（静音负载），App 收到即确认板子已进入会话。
  sendPacket(nullptr, Voice::FLAG_START | Voice::FLAG_SILENCE);

  JL_LOGI(LOG_MOD_AUDIO, Voice::VOICE_LOG_SESSION_OPEN,
          LOG_SERIAL_TEXT("Voice session open"));
}

void enterFault(uint32_t now) {
  s_state = State::Fault;
  s_faultUntilMs = now + Voice::RX_TIMEOUT_MS;
  s_peerValid = false;
  resetJitter();
  resetMic();
  s_playbackMode = false;
  JL_LOGE(LOG_MOD_AUDIO, Voice::VOICE_LOG_AUDIO_FAULT,
          LOG_SERIAL_TEXT("Voice refused: audio not ready"));
}

void enterClosing(bool sendEnd, uint32_t now) {
  if (s_state == State::Closing) {
    return;
  }
  s_state = State::Closing;
  s_closingUntilMs = now + Voice::CLOSE_MS;
  resetJitter();
  resetMic();
  s_playbackMode = false;
  // 收尾阶段不再读麦、不再播放；回一帧 END（若对端还在）。
  if (sendEnd) {
    sendPacket(nullptr, Voice::FLAG_END | Voice::FLAG_SILENCE);
  }
  JL_LOGI(LOG_MOD_AUDIO, Voice::VOICE_LOG_SESSION_CLOSE,
          LOG_SERIAL_TEXT("Voice session closing"));
}

void finishSession() {
  s_state = State::Idle;
  s_peerValid = false;
  resetJitter();
  resetMic();
  s_playbackMode = false;
  s_lastNonSilentRxMs = 0;
  s_lastRxMs = 0;
  // 通话结束才清占用位；AI 在下一轮采集前重新检查 Mic::isBusy()。
  Mic::setBusy(false);
  WakeWord::resume();
}

void handleIncoming(const IPAddress& srcIp, uint16_t srcPort, int length,
                    uint32_t now) {
  const uint8_t flags = s_rxPacket[0];
  if ((flags & Voice::FLAG_BOARD_TO_APP) != 0) {
    return;  // 只处理 App → 板
  }

  if (s_state == State::Idle) {
    if (!audioReady()) {
      enterFault(now);
      return;
    }
    // 首包即会话开始：对端地址由源 IP:port 学习。
    beginSession(srcIp, srcPort, now);
  }
  if (s_state != State::Active) {
    return;
  }
  if (!(srcIp == s_peerIp) || srcPort != s_peerPort) {
    return;
  }

  s_lastRxMs = now;

  if ((flags & Voice::FLAG_END) != 0) {
    enterClosing(true, now);
    return;
  }
  if ((flags & Voice::FLAG_SILENCE) != 0) {
    return;  // 静音心跳只用于保活与方向判断
  }
  if (length < static_cast<int>(Voice::PACKET_BYTES)) {
    return;
  }

  const uint16_t ts =
      static_cast<uint16_t>(s_rxPacket[1] |
                            (static_cast<uint16_t>(s_rxPacket[2]) << 8));
  pushDownlink(ts, s_rxPacket + Voice::HEADER_BYTES);
  s_lastNonSilentRxMs = now;
}

void readIncoming(uint32_t now) {
  int size = s_udp.parsePacket();
  uint8_t bursts = 0;
  while (size > 0 && bursts < 16) {
    const IPAddress srcIp = s_udp.remoteIP();
    const uint16_t srcPort = s_udp.remotePort();
    const int packetSize = size;
    const int readLength = s_udp.read(s_rxPacket, Voice::PACKET_BYTES);
    size = s_udp.parsePacket();
    ++bursts;
    // 长度必须与数据报完全一致：超长包会被 read 截断，余量再被 parsePacket()
    // 当成新包解析，必须整包丢弃。
    if (packetSize > static_cast<int>(Voice::PACKET_BYTES) ||
        readLength != packetSize ||
        readLength < static_cast<int>(Voice::HEADER_BYTES)) {
      continue;
    }
    handleIncoming(srcIp, srcPort, readLength, now);
  }
}

void ensureSocket(uint32_t now) {
  if (s_socketStarted) {
    return;
  }
  if (static_cast<int32_t>(now - s_nextSocketRetryMs) < 0) {
    return;
  }
  if (s_udp.begin(Voice::UDP_PORT) != 0) {
    s_socketStarted = true;
    Serial.printf("[VOICE] UDP %u bound\n",
                  static_cast<unsigned int>(Voice::UDP_PORT));
  } else {
    s_nextSocketRetryMs = now + 500;
  }
}

void serviceActive(uint32_t now) {
  if (!audioReady()) {
    enterClosing(false, now);
    return;
  }
  // 2 s 无任何包 = 断链判定，不是空闲超时；空闲多久都不结束会话。
  if (static_cast<uint32_t>(now - s_lastRxMs) >= Voice::RX_TIMEOUT_MS) {
    JL_LOGW(LOG_MOD_AUDIO, Voice::VOICE_LOG_LINK_LOST,
            LOG_SERIAL_TEXT("Voice link lost (2 s no packet)"));
    enterClosing(true, now);
    return;
  }
  if (!Wifi.isLanReady()) {
    enterClosing(false, now);
    return;
  }

  // 全双工：采集与播放同时在一条会话里跑，两个方向不再互斥。
  // s_playbackMode 只保留为「对端正在说话」的诊断标志（统计日志/AEC 决策用），
  // 不再参与门控，所以方向变化时也不再清抖动缓冲——清了会直接听到断音。
  const bool playback =
      (s_lastNonSilentRxMs != 0) &&
      (static_cast<uint32_t>(now - s_lastNonSilentRxMs) < Voice::PLAY_HOLD_MS);
  s_playbackMode = playback;

  // 下行：每 20 ms 从抖动缓冲取一帧播放（攒够 JITTER_PREROLL 才起播）。
  playNext(now);

  // 上行：麦克风帧由 MicPump 推送（feedMic）；这里只在长时间没有上行包时补静音心跳保活。
  if (static_cast<uint32_t>(now - s_lastTxMs) >= Voice::HEARTBEAT_MS) {
    sendPacket(nullptr, Voice::FLAG_SILENCE);
  }

#if VOICE_AEC_ENABLE
  // AEC 占位：VOICE_AEC_ENABLE=1 时进入，但当前工程没有引入回声消除依赖，
  // 这里不调用任何库。后续接入时应在 feedMic() 送包前处理 samples。
#endif
}

}  // namespace

namespace Voice {

void begin() {
  s_state = State::Idle;
  s_peerValid = false;
  s_socketStarted = false;
  s_nextSocketRetryMs = 0;
  resetJitter();
  resetMic();

  ensureSocket(millis());
  Serial.printf("[VOICE] light frame UDP %u: %u B = %u B header + %u B PCM16LE\n",
                static_cast<unsigned int>(UDP_PORT),
                static_cast<unsigned int>(PACKET_BYTES),
                static_cast<unsigned int>(HEADER_BYTES),
                static_cast<unsigned int>(PCM_BYTES));
  if (!audioReady()) {
    Serial.println("[VOICE] audio not ready: session start will be refused");
  }
}

void update() {
  const uint32_t now = millis();
  ensureSocket(now);
  if (!s_socketStarted) {
    return;
  }

  readIncoming(now);

  switch (s_state) {
    case State::Active:
      serviceActive(now);
      logStats(now);
      break;
    case State::Closing:
      if (static_cast<int32_t>(now - s_closingUntilMs) >= 0) {
        finishSession();
      }
      break;
    case State::Fault:
      if (static_cast<int32_t>(now - s_faultUntilMs) >= 0) {
        s_state = State::Idle;
      }
      break;
    case State::Idle:
    default:
      break;
  }
}

bool isActive() {
  return s_state == State::Active || s_state == State::Closing;
}

void feedMic(const int16_t* samples, size_t count) {
  // 全双工：只要在会话里就上行，不再因为「正在播放对端语音」而丢弃板端麦克风数据。
  if (s_state != State::Active) {
    return;
  }
  if (samples == nullptr || count < Voice::SAMPLES_PER_PACKET) {
    return;
  }
#if VOICE_AEC_ENABLE
  // AEC 占位：接入回声消除后应在这里先就地处理 samples，再交给 sendPacket() 组包。
  // 当前工程未引入相关依赖，开关打开也只是保持编译通路，不做任何处理。
#endif
  // 目标 IP:port 取当前已连的 App 端点；没有端点时 sendPacket() 返回 false，计入失败。
  if (sendPacket(samples, 0)) {  // 只带方向位（bit7）
    ++s_upPackets;
  } else {
    ++s_upFailures;
  }
}

}  // namespace Voice
