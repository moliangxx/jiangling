/*
 * Log.cpp —— 日志码队列实现
 *
 * 入队与出队都在极短的临界区内完成；本文件不做任何网络输出，
 * 但 get() 出口直接产出完整的 LOG 帧（帧头、LEN、SEQ 与 CRC8 都在本类内完成），
 * WiFi 发送层只把字节写进链路。串口文本是可选本地排障出口，由 LOG_SERIAL_OUT 控制。
 */
#include "Log.h"

#include <cstring>

using namespace JiangLingProtocol;

namespace {

// 严重度排序：枚举数值按线路等级位排（D=0/E=1/W=2/I=3），
// 所以「低于最低等级」不能直接比数值，必须按 D<I<W<E<F 的严重度比较。
constexpr uint8_t severityOf(Logger::Level level) {
  switch (level) {
    case Logger::Level::Debug:
      return 0;
    case Logger::Level::Info:
      return 1;
    case Logger::Level::Warning:
      return 2;
    case Logger::Level::Error:
      return 3;
    case Logger::Level::Fatal:
      return 4;
  }
  return 0;
}

// 一条旧记录 = [TYPE][LEN=1][param]；记录自身的 LEN 恒为 1。
void writeRecord(uint8_t* records, uint8_t index, uint8_t type, uint8_t param) {
  uint8_t* record = records + index * LOG_RECORD_BYTES;
  record[0] = type;
  record[1] = LOG_RECORD_PARAM_BYTES;
  record[2] = param;
}

// UTF-8 首字节 → 字符字节数；非法首字节按 1 字节推进，保证不会死循环。
size_t utf8CharBytes(uint8_t first) {
  if ((first & 0x80) == 0x00) return 1;
  if ((first & 0xE0) == 0xC0) return 2;
  if ((first & 0xF0) == 0xE0) return 3;
  if ((first & 0xF8) == 0xF0) return 4;
  return 1;
}

}  // namespace

void Logger::text(Level level, const char* utf8) {
  text(level, LOG_MOD_TEXT, utf8);
}

void Logger::text(Level level, uint8_t module, const char* utf8) {
  if (utf8 == nullptr || utf8[0] == '\0') {
    return;
  }
  if (severityOf(level) < severityOf(_minLevel)) {
    return;
  }
  const uint8_t type = typeOf(level, module);
  const size_t total = strlen(utf8);
  // 单条日志最多 4 片（4 × 96 B），防止一条超长文本把队列和链路冲垮。
  size_t offset = 0;
  uint8_t chunks = 0;
  while (offset < total && chunks < 4) {
    // 按 UTF-8 字符边界切，片长不超过 LOG_TEXT_ENTRY_MAX。
    size_t end = offset;
    while (end < total) {
      const size_t charBytes = utf8CharBytes(static_cast<uint8_t>(utf8[end]));
      if (end + charBytes - offset > LOG_TEXT_ENTRY_MAX) {
        break;
      }
      end += charBytes;
    }
    if (end == offset) {
      break;  // 单字符就超过上限（非法 UTF-8），放弃剩余部分
    }
    enqueueText(type, utf8 + offset, static_cast<uint8_t>(end - offset));
    offset = end;
    ++chunks;
  }
}

void Logger::enqueueText(uint8_t type, const char* text, uint8_t len) {
  portENTER_CRITICAL(&_mux);
  if (_count == LOG_QUEUE_CAPACITY) {
    ++_dropped;
    portEXIT_CRITICAL(&_mux);
    return;
  }
  Entry& entry = _entries[_tail];
  entry.type = type;
  entry.len = len;
  std::memcpy(entry.data, text, len);
  _tail = static_cast<uint16_t>((_tail + 1) % LOG_QUEUE_CAPACITY);
  ++_count;
  if (_count == LOG_QUEUE_CAPACITY) {
    _fullPending = true;
  }
  portEXIT_CRITICAL(&_mux);
}

Logger::Logger()
    : _head(0),
      _tail(0),
      _count(0),
      _dropped(0),
      _fullPending(false),
      _dedup{},
      _dedupCursor(0),
      _offline{},
      _offlineHead(0),
      _offlineTail(0),
      _offlineCount(0),
      _frameSeq(0),
      _minLevel(static_cast<Level>(JL_LOG_MIN_LEVEL)),
      _channels(static_cast<uint8_t>(LOG_DEFAULT_CHANNELS)) {
}

void Logger::begin(uint32_t baudRate) {
#if LOG_SERIAL_OUT
  // 串口只是可选兜底出口；通道掩码里没有串口就完全不初始化，避免占用 UART0。
  if (channelEnabled(LOG_CHANNEL_SERIAL)) {
    Serial.begin(baudRate);
  }
#else
  (void)baudRate;
#endif
}

void Logger::setMinLevel(Level level) {
  _minLevel = level;
}

Logger::Level Logger::minLevel() const {
  return _minLevel;
}

void Logger::setChannelMask(uint8_t mask) {
  _channels = mask;
}

uint8_t Logger::channelMask() const {
  return _channels;
}

bool Logger::channelEnabled(uint8_t channel) const {
  return (_channels & channel) != 0;
}

uint8_t Logger::typeOf(Level level, uint8_t module) {
  // 枚举前四级与线路等级位一一对应（D=0/E=1/W=2/I=3），只有 Fatal 并入 E。
  const uint8_t zone = level == Level::Fatal
                           ? LOG_ZONE_ERROR
                           : static_cast<uint8_t>(level);
  return makeLogType(zone, module);
}

void Logger::log(Level level, uint8_t module, uint8_t code, const char* text,
                 uint8_t param) {
  // 运行时等级过滤：按严重度比较（枚举数值是线路等级位，不能直接比大小）。
  if (severityOf(level) < severityOf(_minLevel)) {
    return;
  }
  const uint8_t type = typeOf(level, module);
  const uint8_t wireParam = param != 0 ? param : code;

  // 键去重：param==0 时帧里存的是 code，所以键必须用真正发出去的那两个字节。
  // 窗口内重复的状态日志（如电机超时自停）既不入队也不打印，只累计省略条数。
  uint16_t repeats = 0;
  if (!dedupAllow(type, wireParam, millis(), repeats)) {
    return;
  }

#if LOG_SERIAL_OUT
  // 串口只给人看：等级、模块、事件码 + 调用点提供的文本。
  // 这是阻塞写（115200 下每字符约 87 µs），调用方必须保证自己在主循环上下文；
  // 音频任务 / ISR 请改用 enqueueOnly()。
  if (!channelEnabled(LOG_CHANNEL_SERIAL)) {
    enqueue(type, wireParam);
    return;
  }
  const char* tag = "D";
  switch (level) {
    case Level::Info:
      tag = "I";
      break;
    case Level::Warning:
      tag = "W";
      break;
    case Level::Error:
    case Level::Fatal:
      tag = "E";
      break;
    default:
      break;
  }
  Serial.print('[');
  Serial.print(tag);
  Serial.print("] mod=");
  Serial.print(module);
  Serial.print(" code=0x");
  if (code < 0x10) {
    Serial.print('0');
  }
  Serial.print(code, HEX);
  if (param != 0) {
    Serial.print(" param=");
    Serial.print(param);
  }
  if (text != nullptr) {
    Serial.print(' ');
    Serial.print(text);
  }
  if (repeats > 0) {
    // 只影响串口文本：告诉人这段时间还压掉了多少条同样的事件。
    Serial.print(" (重复 ");
    Serial.print(repeats);
    Serial.print(" 次已省略)");
  }
  Serial.println();
#else
  (void)text;
#endif

  enqueue(type, wireParam);
}

void Logger::enqueueOnly(Level level, uint8_t module, uint8_t code,
                         uint8_t param) {
  if (severityOf(level) < severityOf(_minLevel)) {
    return;
  }
  // 与串口通道无关：只写队列，供音频任务等不能阻塞的上下文使用。
  // 仍有临界区，不可在 ISR 调用。
  const uint8_t type = typeOf(level, module);
  const uint8_t wireParam = param != 0 ? param : code;
  // 与 log() 共用同一张去重表，避免「有串口」和「无串口」两条出口各自刷屏。
  uint16_t repeats = 0;
  if (!dedupAllow(type, wireParam, millis(), repeats)) {
    return;
  }
  enqueue(type, wireParam);
}

bool Logger::dedupAllow(uint8_t type, uint8_t param, uint32_t nowMs,
                        uint16_t& repeats) {
  repeats = 0;
  // E 档窗口短一些：错误不能完全压掉，但也要挡掉每秒一条的刷屏。
  const uint32_t windowMs = zoneOf(type) == LOG_ZONE_ERROR
                                ? LOG_DEDUP_ERROR_WINDOW_MS
                                : LOG_DEDUP_WINDOW_MS;
  for (uint8_t i = 0; i < LOG_DEDUP_SLOTS; ++i) {
    DedupSlot& slot = _dedup[i];
    if (slot.type != type || slot.param != param) {
      continue;
    }
    if (static_cast<uint32_t>(nowMs - slot.lastMs) < windowMs) {
      // 窗口内重复：不占队列、不打印，只累计被省略的条数（饱和即可）。
      if (slot.suppressed != 0xFFFF) {
        ++slot.suppressed;
      }
      return false;
    }
    // 窗口过期：放行一条，并把上一窗口省略的条数交给串口说明。
    repeats = slot.suppressed;
    slot.suppressed = 0;
    slot.lastMs = nowMs;
    return true;
  }

  // 新键：占用环里最旧的槽位（空槽的 type 为 0，永远匹配不到真实 TYPE）。
  DedupSlot& slot = _dedup[_dedupCursor];
  _dedupCursor = static_cast<uint8_t>((_dedupCursor + 1) % LOG_DEDUP_SLOTS);
  slot.type = type;
  slot.param = param;
  slot.lastMs = nowMs;
  slot.suppressed = 0;
  return true;
}

void Logger::debug(uint8_t module, uint8_t code, const char* text,
                   uint8_t param) {
  log(Level::Debug, module, code, text, param);
}

void Logger::info(uint8_t module, uint8_t code, const char* text,
                  uint8_t param) {
  log(Level::Info, module, code, text, param);
}

void Logger::warning(uint8_t module, uint8_t code, const char* text,
                     uint8_t param) {
  log(Level::Warning, module, code, text, param);
}

void Logger::error(uint8_t module, uint8_t code, const char* text,
                   uint8_t param) {
  log(Level::Error, module, code, text, param);
}

void Logger::fatal(uint8_t module, uint8_t code, const char* text,
                   uint8_t param) {
  log(Level::Fatal, module, code, text, param);
}

void Logger::enqueue(uint8_t type, uint8_t param) {
  portENTER_CRITICAL(&_mux);
  if (_count == LOG_QUEUE_CAPACITY) {
    // 满队列丢弃新到的一条：不腾位置、不覆盖已有条目，直接拒绝本次入队。
    ++_dropped;
    portEXIT_CRITICAL(&_mux);
    return;
  }

  Entry& entry = _entries[_tail];
  entry.type = type;
  // 旧「码」记录：LEN=1，data[0] 即 param（与历史帧格式完全一致）。
  entry.len = LOG_RECORD_PARAM_BYTES;
  entry.data[0] = param;

  _tail = static_cast<uint16_t>((_tail + 1) % LOG_QUEUE_CAPACITY);
  ++_count;
  if (_count == LOG_QUEUE_CAPACITY) {
    // 只在「不满 → 满」这一刻置一次性提示；持续满着时入队被拒，不会重复置位。
    _fullPending = true;
  }
  portEXIT_CRITICAL(&_mux);
}

bool Logger::get(uint8_t frame[LOG_FRAME_MAX_BYTES], uint8_t& length) {
  uint8_t payload[LOG_MAX_PAYLOAD_BYTES];
  uint8_t payloadLen = 0;
  uint8_t seq = 0;
  bool hasContent = false;

  portENTER_CRITICAL(&_mux);
  if (_fullPending) {
    // 「已满」提示不占队列：先吐提示、队列原地不动；吐过一次后清标志，
    // 之后队列仍满也走正常出队，避免队列永远无法被消费。
    _fullPending = false;
    writeRecord(payload, 0, LOG_FULL_TYPE, LOG_FULL_PARAM);
    payloadLen = LOG_RECORD_BYTES;
    hasContent = true;
  } else if (_count > 0) {
    const Entry& first = _entries[_head];
    if (first.len > LOG_RECORD_PARAM_BYTES) {
      // 文本记录：一条记录独占一帧，格式 [TYPE][LEN][UTF-8...]。
      payload[0] = first.type;
      payload[1] = first.len;
      std::memcpy(payload + 2, first.data, first.len);
      payloadLen = static_cast<uint8_t>(2 + first.len);
      _head = static_cast<uint16_t>((_head + 1) % LOG_QUEUE_CAPACITY);
      --_count;
      hasContent = true;
    } else {
      // 旧「码」记录：一帧最多 8 条；遇到文本记录就停，避免两种格式混在同一帧。
      uint8_t recordCount = 0;
      while (recordCount < LOG_MAX_RECORDS && _count > 0 &&
             _entries[_head].len <= LOG_RECORD_PARAM_BYTES) {
        const Entry& entry = _entries[_head];
        writeRecord(payload, recordCount, entry.type, entry.data[0]);
        _head = static_cast<uint16_t>((_head + 1) % LOG_QUEUE_CAPACITY);
        --_count;
        ++recordCount;
      }
      payloadLen = static_cast<uint8_t>(recordCount * LOG_RECORD_BYTES);
      hasContent = recordCount > 0;
    }
  }
  // 帧序号与记录出队在同一临界区内取，保证多出口取帧时 SEQ 不重号。
  if (hasContent) {
    seq = _frameSeq;
    _frameSeq = static_cast<uint8_t>(_frameSeq + 1);
  }
  portEXIT_CRITICAL(&_mux);

  if (!hasContent) {
    return false;
  }

  beginFrame(frame, seq, LOG_FRAME_TYPE, payloadLen);
  std::memcpy(frame + FRAME_HEADER_BYTES, payload, payloadLen);
  finishFrame(frame, payloadLen);
  length = static_cast<uint8_t>(frameBytesOf(payloadLen));
  return true;
}

void Logger::clear() {
  portENTER_CRITICAL(&_mux);
  _head = 0;
  _tail = 0;
  _count = 0;
  _dropped = 0;
  _fullPending = false;
  _offlineHead = 0;
  _offlineTail = 0;
  _offlineCount = 0;
  portEXIT_CRITICAL(&_mux);
}

void Logger::parkOffline(const uint8_t frame[LOG_FRAME_MAX_BYTES],
                         uint8_t length) {
  // 整帧按字节原样保存，重连后不再重新组帧；只有帧内至少含一条 WARN/ERROR
  // 记录才值得补发，纯 INFO/DEBUG 的帧断连即丢，不占内存。
  if (length < FRAME_OVERHEAD_BYTES) {
    return;
  }
  const uint8_t payloadLen = frame[3];
  if (frameBytesOf(payloadLen) != length || payloadLen > LOG_MAX_PAYLOAD_BYTES) {
    return;
  }
  bool worthBackfill = false;
  // 2026-11-27：记录可能是旧 3 B 格式，也可能是 [TYPE][LEN][UTF-8] 文本记录，
  // 因此按记录头里的 LEN 步进，两种格式都能正确找到 W/E。
  for (uint8_t offset = 0; offset + 2 <= payloadLen;) {
    const uint8_t recordType = frame[FRAME_HEADER_BYTES + offset];
    const uint8_t recordLen = frame[FRAME_HEADER_BYTES + offset + 1];
    const uint8_t levelZone = zoneOf(recordType);
    if (levelZone == LOG_ZONE_WARN || levelZone == LOG_ZONE_ERROR) {
      worthBackfill = true;
      break;
    }
    offset = static_cast<uint8_t>(offset + 2 + recordLen);
  }
  if (!worthBackfill) {
    return;
  }

  portENTER_CRITICAL(&_mux);
  if (_offlineCount == LOG_BACKFILL_CAPACITY) {
    // 只补最近 32 帧：满时丢最旧，给新故障让位。
    dropOfflineHead();
  }
  OfflineEntry& entry = _offline[_offlineTail];
  // 入环时记录本地 tick，出环时用它判断 30 s 时效。
  entry.createdAtMs = millis();
  entry.length = length;
  std::memcpy(entry.frame, frame, length);

  _offlineTail = static_cast<uint16_t>(
      (_offlineTail + 1) % LOG_BACKFILL_CAPACITY);
  ++_offlineCount;
  portEXIT_CRITICAL(&_mux);
}

bool Logger::takeOffline(uint8_t frame[LOG_FRAME_MAX_BYTES], uint8_t& length,
                         uint32_t nowMs) {
  bool available = false;
  portENTER_CRITICAL(&_mux);
  // 超期直接丢弃，避免重连后堆积旧日志。
  while (_offlineCount > 0 &&
         static_cast<uint32_t>(nowMs - _offline[_offlineHead].createdAtMs) >
             LOG_BACKFILL_WINDOW_MS) {
    dropOfflineHead();
  }
  if (_offlineCount > 0) {
    length = _offline[_offlineHead].length;
    std::memcpy(frame, _offline[_offlineHead].frame, length);
    dropOfflineHead();
    available = true;
  }
  portEXIT_CRITICAL(&_mux);
  return available;
}

uint16_t Logger::offlineCount() const {
  uint16_t pending = 0;
  portENTER_CRITICAL(&_mux);
  pending = _offlineCount;
  portEXIT_CRITICAL(&_mux);
  return pending;
}

void Logger::dropOfflineHead() {
  if (_offlineCount == 0) {
    return;
  }
  _offlineHead = static_cast<uint16_t>(
      (_offlineHead + 1) % LOG_BACKFILL_CAPACITY);
  --_offlineCount;
}

uint16_t Logger::pendingCount() const {
  uint16_t pending = 0;
  portENTER_CRITICAL(&_mux);
  pending = _count;
  portEXIT_CRITICAL(&_mux);
  return pending;
}

uint32_t Logger::droppedCount() const {
  uint32_t dropped = 0;
  portENTER_CRITICAL(&_mux);
  dropped = _dropped;
  portEXIT_CRITICAL(&_mux);
  return dropped;
}

Logger Log;
