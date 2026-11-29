/*
 * comm/subBoard/PeerLink.cpp —— 板间帧接收与副板状态维护，见 总览.md §3.6.3 / §3.6.3.1。
 */
#include "PeerLink.h"

#include "../../config/Protocol.h"
#include "../log/Log.h"

using namespace JiangLingProtocol;

namespace PeerLink {
namespace {

#if PEER_LINK_ENABLE
constexpr uint8_t HEAD = 0xAA;
constexpr uint8_t MAX_FRAME = 5 + PEER_MAX_PAYLOAD;

uint8_t s_buf[MAX_FRAME];
uint8_t s_bufLen = 0;

bool s_online = false;
bool s_hasEndpoint = false;
uint8_t s_ip[4] = {0, 0, 0, 0};
uint16_t s_port = 0;
uint8_t s_flags = 0;
uint8_t s_heartbeats = 0;
uint32_t s_lastSeenMs = 0;
uint8_t s_revision = 0;
uint16_t s_psramFreeKb = 0xFFFF;
uint16_t s_heapFreeKb = 0;
uint16_t s_heapTotalKb = 0;
// 0xF6 副板运行时硬件容量（MB）；0 = 尚未收到
uint16_t s_subFlashMb = 0;
uint16_t s_subPsramMb = 0;

// 诊断计数（2026-11-27）：实机无串口时通过 LOG 文本帧送 App，判断 UART 到底有没有收到帧。
uint32_t s_rxFrames = 0;
uint32_t s_crcErrors = 0;
uint8_t s_lastType = 0;
uint32_t s_lastDiagMs = 0;

// 板间命令下发（0xF1）与回执（0xF2）
constexpr uint8_t PEER_CMD = 0xF1;
constexpr uint8_t PEER_ACK = 0xF2;
constexpr uint8_t PEER_LOG = 0xF7;  // 副板文本日志转发（2026-11-27）
constexpr uint32_t PEER_CMD_RETRY_MS = 250;
constexpr uint8_t PEER_CMD_MAX_SENDS = 5;
constexpr uint32_t PEER_CMD_TIMEOUT_MS = 8000;  // 副板满性能拍照要 1~2 s，留足窗口

bool s_cmdActive = false;
uint8_t s_cmdSeq = 0;
uint8_t s_cmdCode = 0;
uint8_t s_cmdSends = 0;
uint32_t s_cmdFirstMs = 0;
uint32_t s_cmdLastMs = 0;
CmdResult s_cmdResult = {};

// CRC-8/ATM：多项式 0x07，初值 0x00，覆盖 SEQ~PAYLOAD（不含 HEAD 与 CRC 自身）。
uint8_t crc8(const uint8_t* data, uint8_t length) {
  uint8_t crc = 0x00;
  for (uint8_t i = 0; i < length; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x80) ? static_cast<uint8_t>((crc << 1) ^ 0x07)
                         : static_cast<uint8_t>(crc << 1);
    }
  }
  return crc;
}

uint16_t u16be(const uint8_t* p) {
  return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

// 组一帧并发到 UART1：AA | SEQ | TYPE | LEN | PAYLOAD | CRC8（CRC 覆盖 SEQ~PAYLOAD）。
void sendFrame(uint8_t type, uint8_t seq, const uint8_t* payload, uint8_t len) {
  if (len > PEER_MAX_PAYLOAD) {
    return;
  }
  uint8_t frame[5 + PEER_MAX_PAYLOAD];
  frame[0] = HEAD;
  frame[1] = seq;
  frame[2] = type;
  frame[3] = len;
  if (len > 0 && payload != nullptr) {
    memcpy(frame + 4, payload, len);
  }
  frame[4 + len] = crc8(frame + 1, static_cast<uint8_t>(3 + len));
  Serial1.write(frame, static_cast<size_t>(5 + len));
}

// 副板阶段：0 离线 / 1 在线 / 2 在线且端点可用（0xF3.flags.bit2）。
uint8_t stage() {
  if (!s_online) {
    return 0;
  }
  if (s_hasEndpoint && s_port != 0 && (s_flags & PEER_FLAG_READY) != 0) {
    return 2;
  }
  return 1;
}

void bumpRevision() { ++s_revision; }

void handleFrame(uint8_t type, uint8_t seq, const uint8_t* payload, uint8_t length) {
  switch (type) {
    case PEER_STATE:
      if (length == PEER_STATE_LEN) {
        const uint8_t before = stage();
        s_flags = payload[2];
        s_psramFreeKb = u16be(payload + 4);
        s_heapFreeKb = u16be(payload + 6);
        s_heapTotalKb = u16be(payload + 8);
        s_lastSeenMs = millis();
        if (!s_online) {
          if (s_heartbeats < 0xFF) {
            ++s_heartbeats;
          }
          if (s_heartbeats >= PEER_ONLINE_HEARTBEATS) {
            s_online = true;
            Serial.println("[PEER] sub-board online");
          }
        }
        if (stage() != before) {
          bumpRevision();
        }
      }
      break;
    case PEER_HW:
      if (length == PEER_HW_LEN) {
        // 副板运行时实测容量（MB），仅缓存，随 0x92 转发给 App
        s_subFlashMb = u16be(payload);
        s_subPsramMb = u16be(payload + 2);
      }
      break;
    case PEER_IP:
      if (length == PEER_IP_LEN) {
        const uint8_t before = stage();
        const uint16_t port = u16be(payload + 4);
        bool changed = !s_hasEndpoint || port != s_port;
        for (uint8_t i = 0; i < 4 && !changed; ++i) {
          changed = payload[i] != s_ip[i];
        }
        for (uint8_t i = 0; i < 4; ++i) {
          s_ip[i] = payload[i];
        }
        s_port = port;
        s_hasEndpoint = true;
        // 0xF4 不作为在线依据：在线只由连续心跳确认（总览 §3.6.3.1）。
        if (changed || stage() != before) {
          bumpRevision();
        }
      }
      break;
    case PEER_ACK:
      // 0xF2 回执：只有与在途命令同 SEQ 且同 cmd 才认，避免迟到的旧回执污染新命令。
      if (length >= 2 && s_cmdActive && seq == s_cmdSeq && payload[0] == s_cmdCode) {
        s_cmdActive = false;
        s_cmdResult.valid = true;
        s_cmdResult.seq = seq;
        s_cmdResult.cmd = payload[0];
        s_cmdResult.status = payload[1];
        s_cmdResult.len = length;
        const uint8_t copyLen = length > PEER_MAX_PAYLOAD ? PEER_MAX_PAYLOAD : length;
        memcpy(s_cmdResult.payload, payload, copyLen);
      }
      break;
    case PEER_LOG: {
      // 副板文本日志： [0] 等级位(D=0/E=1/W=2/I=3) [1] 模块 [2..] UTF-8 文本。
      // 主板不解释内容，只把它转成一条 LOG 文本帧发给 App（外接电源、无串口场景）。
      if (length < 3) {
        break;
      }
      char text[JiangLingProtocol::LOG_TEXT_ENTRY_MAX + 1];
      uint8_t n = static_cast<uint8_t>(length - 2);
      if (n > JiangLingProtocol::LOG_TEXT_ENTRY_MAX) {
        n = JiangLingProtocol::LOG_TEXT_ENTRY_MAX;
      }
      memcpy(text, payload + 2, n);      text[n] = '\0';
      Logger::Level level = Logger::Level::Info;
      switch (payload[0] & 0x03) {
        case JiangLingProtocol::LOG_ZONE_DEBUG:
          level = Logger::Level::Debug;
          break;
        case JiangLingProtocol::LOG_ZONE_ERROR:
          level = Logger::Level::Error;
          break;
        case JiangLingProtocol::LOG_ZONE_WARN:
          level = Logger::Level::Warning;
          break;
        default:
          level = Logger::Level::Info;
          break;
      }
      Log.text(level, static_cast<uint8_t>(payload[1] & 0x0F), text);
      break;
    }
    default:
      break;
  }
}

// 从缓冲区头部切帧；校验失败时丢掉一个字节重扫 HEAD。
void parseBuffer() {
  while (s_bufLen >= 5) {
    if (s_buf[0] != HEAD) {
      uint8_t drop = 1;
      while (drop < s_bufLen && s_buf[drop] != HEAD) {
        ++drop;
      }
      memmove(s_buf, s_buf + drop, s_bufLen - drop);
      s_bufLen -= drop;
      continue;
    }
    const uint8_t length = s_buf[3];
    const uint8_t total = static_cast<uint8_t>(5 + length);
    if (length > PEER_MAX_PAYLOAD) {
      memmove(s_buf, s_buf + 1, s_bufLen - 1);
      --s_bufLen;
      continue;
    }
    if (s_bufLen < total) {
      return;  // 等更多字节
    }
    // CRC 覆盖 SEQ、TYPE、LEN、PAYLOAD，即从下标 1 起的 3 + length 字节。
    const uint8_t expect = crc8(s_buf + 1, static_cast<uint8_t>(3 + length));
    if (expect == s_buf[4 + length]) {
      ++s_rxFrames;
      s_lastType = s_buf[2];
      handleFrame(s_buf[2], s_buf[1], s_buf + 4, length);
      memmove(s_buf, s_buf + total, s_bufLen - total);
      s_bufLen -= total;
    } else {
      ++s_crcErrors;
      memmove(s_buf, s_buf + 1, s_bufLen - 1);
      --s_bufLen;
    }
  }
}
#endif  // PEER_LINK_ENABLE
}  // namespace

bool begin() {
#if PEER_LINK_ENABLE
  Serial1.begin(BAUD, SERIAL_8N1, PIN_RX, PIN_TX);
  s_bufLen = 0;
  s_online = false;
  s_hasEndpoint = false;
  s_port = 0;
  s_flags = 0;
  s_heartbeats = 0;
  s_revision = 0;
  s_psramFreeKb = 0xFFFF;
  s_heapFreeKb = 0;
  s_heapTotalKb = 0;
  s_subFlashMb = 0;
  s_subPsramMb = 0;
  s_rxFrames = 0;
  s_crcErrors = 0;
  s_lastType = 0;
  s_lastDiagMs = 0;
  s_cmdActive = false;
  s_cmdSeq = 0;
  s_cmdCode = 0;
  s_cmdSends = 0;
  s_cmdFirstMs = 0;
  s_cmdLastMs = 0;
  s_cmdResult = CmdResult();
  Serial.printf("[PEER] UART1 ready: TX=GPIO%u RX=GPIO%u @ %lu 8N1\n",
                static_cast<unsigned int>(PIN_TX),
                static_cast<unsigned int>(PIN_RX),
                static_cast<unsigned long>(BAUD));
  return true;
#else
  Serial.println("[PEER] disabled (PEER_LINK_ENABLE=0): no sub-board link");
  return false;
#endif
}

bool enabled() {
#if PEER_LINK_ENABLE
  return true;
#else
  return false;
#endif
}

void update(uint32_t nowMs) {
#if PEER_LINK_ENABLE
  while (Serial1.available() > 0) {
    const int byteIn = Serial1.read();
    if (byteIn < 0) {
      break;
    }
    if (s_bufLen >= MAX_FRAME) {
      // 溢出：丢一个字节再继续，宁可丢帧也不卡死解析器。
      memmove(s_buf, s_buf + 1, MAX_FRAME - 1);
      --s_bufLen;
    }
    s_buf[s_bufLen++] = static_cast<uint8_t>(byteIn);
  }
  parseBuffer();

  // 在途命令：每 PEER_CMD_RETRY_MS 重发，最多 PEER_CMD_MAX_SENDS 次；
  // 超过 PEER_CMD_TIMEOUT_MS 仍未回执则生成「本机超时」结果（status=0xFE）。
  if (s_cmdActive) {
    if (static_cast<uint32_t>(nowMs - s_cmdFirstMs) >= PEER_CMD_TIMEOUT_MS) {
      s_cmdActive = false;
      s_cmdResult.valid = true;
      s_cmdResult.seq = s_cmdSeq;
      s_cmdResult.cmd = s_cmdCode;
      s_cmdResult.status = 0xFE;
      s_cmdResult.len = 0;
    } else if (s_cmdSends < PEER_CMD_MAX_SENDS &&
               static_cast<uint32_t>(nowMs - s_cmdLastMs) >= PEER_CMD_RETRY_MS) {
      const uint8_t cmd = s_cmdCode;
      sendFrame(PEER_CMD, s_cmdSeq, &cmd, 1);
      s_cmdLastMs = nowMs;
      ++s_cmdSends;
    }
  }

  if (static_cast<uint32_t>(nowMs - s_lastSeenMs) >= PEER_OFFLINE_TIMEOUT_MS) {
    // 超时后心跳计数清零：恢复时必须重新累计 2 帧，避免单帧毛刺就判在线。
    s_heartbeats = 0;
    if (s_online) {
      s_online = false;
      s_hasEndpoint = false;
      s_port = 0;
      s_flags = 0;
      bumpRevision();
      Serial.println("[PEER] sub-board offline (heartbeat timeout)");
    }
  }

  // 诊断（2026-11-27）：实机外接电源、看不到主板串口时，把板间链路的收发计数
  // 通过 LOG 文本帧推到 App。每 10 s 一条，用于区分三种情况：
  //   rx=0 且 crc=0 → UART1 一个字节都没收到（接线/波特率/副板没在发）；
  //   rx=0 且 crc>0 → 收到字节但 CRC 全错（波特率或共地问题）；
  //   rx>0         → 链路是通的，问题在 0x92 补发或 App 解析。
  if (static_cast<uint32_t>(nowMs - s_lastDiagMs) >= 10000) {
    s_lastDiagMs = nowMs;
    char diag[JiangLingProtocol::LOG_TEXT_ENTRY_MAX + 1];
    snprintf(diag, sizeof(diag),
             "PEER rx=%lu crc=%lu last=0x%02X stage=%u flash=%uMB psram=%uMB heap=%uKB",
             static_cast<unsigned long>(s_rxFrames),
             static_cast<unsigned long>(s_crcErrors),
             static_cast<unsigned>(s_lastType), static_cast<unsigned>(stage()),
             static_cast<unsigned>(s_subFlashMb),
             static_cast<unsigned>(s_subPsramMb),
             static_cast<unsigned>(s_heapFreeKb));
    Log.text(Logger::Level::Info, JiangLingProtocol::LOG_MOD_TEXT, diag);
  }
#endif
}

bool online() {
#if PEER_LINK_ENABLE
  return s_online;
#else
  return false;
#endif
}

bool ready() {
#if PEER_LINK_ENABLE
  return stage() == 2;
#else
  return false;
#endif
}

uint8_t peerStage() {
#if PEER_LINK_ENABLE
  return stage();
#else
  return 0;
#endif
}

bool endpointAvailable() {
#if PEER_LINK_ENABLE
  return s_online && s_hasEndpoint && s_port != 0;
#else
  return false;
#endif
}

void endpoint(uint8_t ip[4], uint16_t* port) {
#if PEER_LINK_ENABLE
  for (uint8_t i = 0; i < 4; ++i) {
    ip[i] = endpointAvailable() ? s_ip[i] : 0;
  }
  *port = endpointAvailable() ? s_port : 0;
#else
  for (uint8_t i = 0; i < 4; ++i) {
    ip[i] = 0;
  }
  *port = 0;
#endif
}

uint8_t flags() {
#if PEER_LINK_ENABLE
  return s_online ? s_flags : 0;
#else
  return 0;
#endif
}

uint16_t psramFreeKb() {
#if PEER_LINK_ENABLE
  return s_psramFreeKb;
#else
  return 0xFFFF;
#endif
}

uint16_t heapFreeKb() {
#if PEER_LINK_ENABLE
  return s_heapFreeKb;
#else
  return 0;
#endif
}

uint16_t heapTotalKb() {
#if PEER_LINK_ENABLE
  return s_heapTotalKb;
#else
  return 0;
#endif
}

uint16_t subFlashMb() {
#if PEER_LINK_ENABLE
  return s_subFlashMb;
#else
  return 0;
#endif
}

uint16_t subPsramMb() {
#if PEER_LINK_ENABLE
  return s_subPsramMb;
#else
  return 0;
#endif
}

bool sendCmd(uint8_t cmd, uint8_t seq) {
#if PEER_LINK_ENABLE
  // 2026-11-27：不再用 ready() 门控（它要求心跳+端点+flags 全齐，和实际串口可达性解耦）。
  // 串口在跑就直接发；真失败由 0xF2 缺失 → 8 s 超时兜底。
  if (s_cmdActive) {
    return false;
  }
  s_cmdActive = true;
  s_cmdSeq = seq;
  s_cmdCode = cmd;
  s_cmdSends = 1;
  s_cmdFirstMs = millis();
  s_cmdLastMs = s_cmdFirstMs;
  s_cmdResult.valid = false;
  sendFrame(PEER_CMD, seq, &cmd, 1);
  return true;
#else
  (void)cmd;
  (void)seq;
  return false;
#endif
}

bool takeCmdResult(CmdResult* out) {
#if PEER_LINK_ENABLE
  if (out == nullptr || !s_cmdResult.valid) {
    return false;
  }
  *out = s_cmdResult;
  s_cmdResult.valid = false;
  return true;
#else
  (void)out;
  return false;
#endif
}

bool cmdPending() {
#if PEER_LINK_ENABLE
  return s_cmdActive;
#else
  return false;
#endif
}

uint32_t rxFrames() {
  return s_rxFrames;
}

uint32_t crcErrors() {
  return s_crcErrors;
}

uint8_t lastFrameType() {
  return s_lastType;
}

uint8_t revision() {
#if PEER_LINK_ENABLE
  return s_revision;
#else
  return 0;
#endif
}

}  // namespace PeerLink
