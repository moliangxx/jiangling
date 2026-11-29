/*
 * ============================================================
 * ai/AiLink.cpp —— 小智云 AI 通道实现
 * ============================================================
 * 【数据流】
 *   Mic::read → 攒 60 ms(960 采样) → codec.encode → WSS 二进制
 *   WSS 二进制 → codec.decode → 重采样到 16 kHz → 环形缓冲 → Speaker::play
 *
 * 【半双工（无 AEC）】
 *   硬件没有回声消除，喇叭的声音会被 INMP441 收回去。因此服务端
 *   tts.state=start 时停止上行，tts.state=stop 后再恢复；不发送 abort，
 *   不做「边播边听」。这是规避方案，不是真正的全双工。
 *
 * 【空闲关闭（自定义，不是协议定义）】
 *   tts.state=stop 视为「这一轮播报结束」，从这一刻起算 30 s；
 *   期间收到 stt/llm/tts.start 会重置计时。超时发 listen stop 并回到 Ready。
 *
 * 【未验证部分】
 *   没有硬件、没有 WiFi 凭据、没有 libopus，以下只能静态编写：
 *   - 真实云端的 hello 字段与二进制帧版本；
 *   - PCM 直通是否被云端接受（大概率不接受）；
 *   - I2S 与 TFT 的并发表现。
 * ============================================================
 */
#include "AiLink.h"

#include "AiConfig.h"
#include "IAudioCodec.h"
#include "Subtitle.h"
#include "WakeWord.h"
#include "../audio/Mic.h"
#include "../audio/Speaker.h"
#include "../comm/wifi/Voice.h"
#include "../comm/wifi/Wifi.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WebSocketsClient.h>
#include <WiFiClientSecure.h>
#include <ctype.h>
#include <stdarg.h>
#include <cstring>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// 行为取舍开关：通话期间 AI 播报让路（0 = 关闭让路）。
#ifndef AI_PLAYBACK_YIELD_TO_VOICE
#define AI_PLAYBACK_YIELD_TO_VOICE 1
#endif

namespace {

// ---------------- 运行状态 ----------------
WebSocketsClient g_ws;
String g_extraHeaders;  // setExtraHeaders 只存指针，必须活到连接结束

volatile bool g_taskStarted = false;
volatile bool g_wsOpened = false;
volatile bool g_wsClosed = false;
volatile bool g_wsError = false;
volatile bool g_serverHello = false;
volatile bool g_wakePending = false;
// closeSession() 可能从命令执行路径调用，只置标志，真正的 listen stop 在 AI 任务里执行，
// 避免跨任务调用 WebSocketsClient（它没有做线程安全保证）。
volatile bool g_closePending = false;
// 打断只置标志：WSS abort 与喇叭 flush 都在 AI 任务里执行。
volatile bool g_abortPending = false;

uint32_t g_openedAtMs = 0;
uint32_t g_serverRate = 24000;  // 服务端下行采样率；hello 会覆盖
// 上行开关：编解码不可用时只关闭上行，不中断 WSS（否则控制台会看不到设备）
bool g_uplinkEnabled = true;

AiLink::SessionState g_state = AiLink::SessionState::Offline;
bool g_sessionActive = false;
bool g_speaking = false;
uint32_t g_idleStartMs = 0;
bool g_idleCounting = false;

// 音频
int16_t g_uplink[AI_UPLINK_SAMPLES];
size_t g_uplinkFill = 0;
uint8_t g_encodeBuf[2048];
// MicPump（主循环任务）写、AI 任务读，用临界区保护整帧搬运。
portMUX_TYPE g_uplinkMux = portMUX_INITIALIZER_UNLOCKED;

int16_t g_downRing[AI_DOWNLINK_SAMPLES];
size_t g_downHead = 0;   // 下一个写入位置
size_t g_downTail = 0;   // 下一个读取位置
size_t g_downCount = 0;

// OTA 缓存
String g_wsUrl;
String g_token;
String g_activationCode;  // OTA 下发的 6 位激活码；已绑定设备时为空
uint32_t g_lastOtaMs = 0;
uint32_t g_reconnectDelayMs = AI_RECONNECT_MIN_MS;

// 任务句柄仅用于防止重复创建
TaskHandle_t g_task = nullptr;

// ---------------- 小工具 ----------------
void logLine(const char* fmt, ...) {
  char buf[256];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  Serial.printf("[AI] %s\n", buf);
}

// 小智要求的 Device-Id 是**小写冒号** MAC（官方固件用 %02x 生成）；
// WiFi.macAddress() 返回大写，统一在这里转一次，OTA 头、WS 头、Client-Id 派生都用它。
String deviceIdText() {
  String mac = Wifi.macAddress();
  mac.toLowerCase();
  return mac;
}

String makeClientId(const String& mac) {
  String hex;
  for (size_t i = 0; i < mac.length(); ++i) {
    const char c = mac.charAt(i);
    if (isxdigit(static_cast<int>(c))) {
      hex += c;
    }
  }
  while (hex.length() < 12) {
    hex += "0";
  }
  return hex.substring(0, 8) + "-" + hex.substring(8, 12) + "-4" +
         hex.substring(0, 3) + "-a" + hex.substring(3, 6) + "-" +
         hex.substring(0, 12);
}

// ---------------- 连接诊断（逐段可判读） ----------------
// 小智云连不上时，「一句 WSS 错误」无法区分是 DNS / TCP / TLS / 鉴权 / 101 升级哪一段，
// 这里按段打点，每段都有耗时或响应码。
bool tcpReachable(const String& host, uint16_t port) {
  WiFiClient probe;
  const uint32_t t0 = millis();
  const bool ok = probe.connect(host.c_str(), port, 5000);
  const uint32_t cost = millis() - t0;
  logLine("[链路] TCP %s:%u %s（%u ms）", host.c_str(), static_cast<unsigned>(port),
          ok ? "建连成功" : "建连失败", static_cast<unsigned>(cost));
  probe.stop();
  return ok;
}

// 手动做一次 WebSocket upgrade，把状态行/响应头/响应体原样打出来。
// 只在「握手失败」时调用，正常连接不会多开一条 TLS。
void probeUpgrade(const String& host, uint16_t port, const String& path,
                  const String& mac, const String& clientId) {
  WiFiClientSecure tls;
  tls.setInsecure();  // 与主通道一致：不校验证书（PoC 口径）

  const uint32_t tlsAt = millis();
  if (!tls.connect(host.c_str(), port, 5000)) {
    logLine("[链路] TLS 握手失败（%u ms），无法发起 upgrade 探测",
            static_cast<unsigned>(millis() - tlsAt));
    return;
  }
  logLine("[链路] TLS 握手成功（%u ms，证书未校验）",
          static_cast<unsigned>(millis() - tlsAt));

  String req = String("GET ") + path + " HTTP/1.1\r\n" + "Host: " + host + "\r\n" +
               "Upgrade: websocket\r\n" + "Connection: Upgrade\r\n" +
               "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" +
               "Sec-WebSocket-Version: 13\r\n" + "Protocol-Version: 1\r\n" +
               "Device-Id: " + mac + "\r\n" + "Client-Id: " + clientId + "\r\n";
  if (g_token.length() > 0) {
    req += "Authorization: Bearer " + g_token + "\r\n";
  }
  req += "\r\n";
  tls.print(req);

  const uint32_t waitAt = millis();
  String head;
  while (tls.connected() && millis() - waitAt < 3000) {
    while (tls.available() > 0) {
      const int c = tls.read();
      if (c < 0) {
        break;
      }
      head += static_cast<char>(c);
      if (head.endsWith("\r\n\r\n") || head.length() > 900) {
        break;
      }
    }
    if (head.endsWith("\r\n\r\n")) {
      break;
    }
    delay(10);
  }

  if (head.length() == 0) {
    logLine("[链路] upgrade 探测无响应（3 s 超时），对端可能在 TLS 之后直接断开");
    tls.stop();
    return;
  }

  const int lineEnd = head.indexOf("\r\n");
  const String statusLine = (lineEnd > 0) ? head.substring(0, lineEnd) : head;
  logLine("[链路] upgrade 响应：%s", statusLine.c_str());
  logLine("[链路] 响应头/体前 600 字：%s", head.substring(0, 600).c_str());
  if (head.startsWith("HTTP/1.1 101") || head.startsWith("HTTP/1.0 101")) {
    logLine("[链路] 结论：服务端接受 101，失败点不在鉴权/路径，而在库侧建连或 hello");
  } else if (statusLine.indexOf(" 401") >= 0) {
    logLine("[链路] 结论：401，token 无效或过期（检查 OTA 是否下发 token、控制台是否绑定）");
  } else if (statusLine.indexOf(" 403") >= 0 || statusLine.indexOf(" 404") >= 0) {
    logLine("[链路] 结论：%s，检查 device-id/路径/激活状态",
            statusLine.c_str());
  } else {
    logLine("[链路] 结论：非 101，按上方响应码与 body 排查");
  }
  tls.stop();
}

bool parseWssUrl(const String& url, String& host, uint16_t& port, String& path) {
  String s = url;
  s.trim();
  if (!s.startsWith("wss://") && !s.startsWith("ws://")) {
    return false;
  }
  const int schemeEnd = s.indexOf("://");
  String rest = s.substring(schemeEnd + 3);
  const int slash = rest.indexOf('/');
  String hostPort = (slash < 0) ? rest : rest.substring(0, slash);
  path = (slash < 0) ? String("/") : rest.substring(slash);

  const int colon = hostPort.indexOf(':');
  if (colon >= 0) {
    host = hostPort.substring(0, colon);
    port = static_cast<uint16_t>(hostPort.substring(colon + 1).toInt());
  } else {
    host = hostPort;
    port = 443;
  }
  if (port == 0) {
    port = 443;
  }
  return host.length() > 0;
}

// 握手失败后重跑一遍 DNS/TCP/TLS/upgrade，把失败段落定位清楚
void probeCurrentLink(const String& mac, const String& clientId) {
  String host;
  String path;
  uint16_t port = 443;
  if (!parseWssUrl(g_wsUrl, host, port, path)) {
    return;
  }
  probeUpgrade(host, port, path, mac, clientId);
}

// 下行重采样：服务端可能是 24 kHz，I2S 输出固定 16 kHz。
// 线性插值，够语音用；音乐场景会略有失真，后续可换 polyphase。
size_t resampleTo16k(const int16_t* in, size_t inSamples, uint32_t inRate,
                     int16_t* out, size_t outCapacity) {
  if (in == nullptr || out == nullptr || inSamples == 0 || inRate == 0) {
    return 0;
  }
  if (inRate == AI_SAMPLE_RATE) {
    const size_t n = (inSamples < outCapacity) ? inSamples : outCapacity;
    memcpy(out, in, n * sizeof(int16_t));
    return n;
  }

  size_t outCount = static_cast<size_t>(
      (static_cast<uint64_t>(inSamples) * AI_SAMPLE_RATE) / inRate);
  if (outCount > outCapacity) {
    outCount = outCapacity;
  }
  if (outCount == 0) {
    return 0;
  }

  for (size_t i = 0; i < outCount; ++i) {
    // 源位置 = i * (inRate / 16000)，用 64 位避免溢出。
    const uint64_t posNum = static_cast<uint64_t>(i) * inRate;
    const uint32_t pos = static_cast<uint32_t>(posNum / AI_SAMPLE_RATE);
    const uint32_t frac = static_cast<uint32_t>(posNum % AI_SAMPLE_RATE);
    const int16_t a = in[pos];
    const int16_t b = (pos + 1 < inSamples) ? in[pos + 1] : a;
    const int32_t mixed = static_cast<int32_t>(a) +
                          (static_cast<int32_t>(b - a) *
                           static_cast<int32_t>(frac)) /
                              AI_SAMPLE_RATE;
    out[i] = static_cast<int16_t>(mixed);
  }
  return outCount;
}

void ringPush(const int16_t* samples, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (g_downCount == AI_DOWNLINK_SAMPLES) {
      // 缓冲满：丢最旧的一小段，保证播报不被新数据顶掉。
      g_downTail = (g_downTail + 1) % AI_DOWNLINK_SAMPLES;
      --g_downCount;
    }
    g_downRing[g_downHead] = samples[i];
    g_downHead = (g_downHead + 1) % AI_DOWNLINK_SAMPLES;
    ++g_downCount;
  }
}

size_t ringPop(int16_t* out, size_t maxCount) {
  size_t n = (g_downCount < maxCount) ? g_downCount : maxCount;
  for (size_t i = 0; i < n; ++i) {
    out[i] = g_downRing[g_downTail];
    g_downTail = (g_downTail + 1) % AI_DOWNLINK_SAMPLES;
  }
  g_downCount -= n;
  return n;
}

void setState(AiLink::SessionState next) {
  if (g_state == next) {
    return;
  }
  g_state = next;
  Serial.printf("[AI] 状态 → %s\n", AiLink::stateName(next));
}

// ---------------- OTA ----------------
String buildOtaBody(const String& mac, const String& clientId) {
  JsonDocument doc;
  doc["version"] = 2;
  doc["mac_address"] = mac;
  doc["uuid"] = clientId;

  JsonObject app = doc["application"].to<JsonObject>();
  app["name"] = AI_BOARD_NAME;
  app["version"] = AI_FIRMWARE_VERSION;

  JsonObject board = doc["board"].to<JsonObject>();
  board["type"] = AI_BOARD_NAME;
  board["name"] = "JiangLing";

  JsonObject chip = doc["chip"].to<JsonObject>();
  chip["model"] = "esp32s3";
  chip["cores"] = 2;

  JsonObject flash = doc["flash"].to<JsonObject>();
  flash["size"] = ESP.getFlashChipSize();

  JsonObject ram = doc["ram"].to<JsonObject>();
  ram["total"] = ESP.getHeapSize();
  ram["free"] = ESP.getFreeHeap();

  String body;
  serializeJson(doc, body);
  return body;
}

bool otaFetch(const String& mac, const String& clientId) {
  logLine("OTA 请求：%s", AI_OTA_URL);

  WiFiClientSecure tls;
  tls.setInsecure();  // PoC：不校验证书；正式版应换 CA bundle + SNTP

  HTTPClient http;
  http.setConnectTimeout(AI_OTA_TIMEOUT_MS);
  http.setTimeout(AI_OTA_TIMEOUT_MS);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(tls, AI_OTA_URL)) {
    logLine("OTA 失败：URL 初始化失败");
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Device-Id", mac);
  http.addHeader("Client-Id", clientId);
  http.addHeader("User-Agent", String(AI_BOARD_NAME) + "/" + AI_FIRMWARE_VERSION);

  const String body = buildOtaBody(mac, clientId);
  const int code = http.POST(body);
  if (code <= 0) {
    logLine("OTA 请求失败：%s（code=%d）", http.errorToString(code).c_str(), code);
    http.end();
    return false;
  }

  String resp = http.getString();
  http.end();
  logLine("OTA HTTP=%d，响应 %u 字节", code, static_cast<unsigned>(resp.length()));

  if (code < 200 || code >= 300) {
    logLine("OTA 非 2xx，响应前 200 字：%s", resp.substring(0, 200).c_str());
    return false;
  }

  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, resp);
  if (err) {
    logLine("OTA JSON 解析失败：%s；前 200 字：%s", err.c_str(),
            resp.substring(0, 200).c_str());
    return false;
  }

  const char* url = doc["websocket"]["url"] | "";
  const char* tok = doc["websocket"]["token"] | "";
  const int wsVersion = doc["websocket"]["version"] | 0;

  // OTA 响应顶层键：字段缺失（例如 websocket 段没下发）时，靠这一行判断服务端意图
  String keys;
  for (JsonPair kv : doc.as<JsonObject>()) {
    if (keys.length() > 0) {
      keys += ",";
    }
    keys += kv.key().c_str();
  }
  logLine("OTA 响应键：%s", keys.c_str());

  g_wsUrl = (url[0] != '\0') ? String(url) : String(AI_WS_URL);
  g_token = String(tok);

  if (url[0] == '\0') {
    logLine("OTA 未下发 websocket.url：回落到内置地址 %s（若服务端要求先升级固件，"
            "控制台不会出现本设备）",
            g_wsUrl.c_str());
  }
  logLine("websocket.url=%s（version=%d）", g_wsUrl.c_str(), wsVersion);
  if (g_token.length() > 0) {
#if AI_LOG_FULL_TOKEN
    logLine("MAC=%s", mac.c_str());
    logLine("token=%s（长度=%u）", g_token.c_str(),
            static_cast<unsigned>(g_token.length()));
#else
    logLine("token=%s…（长度=%u）",
            g_token.substring(0, g_token.length() > 8 ? 8 : g_token.length()).c_str(),
            static_cast<unsigned>(g_token.length()));
#endif
  } else {
    logLine("OTA 未下发 token");
  }

  const char* actCode = doc["activation"]["code"] | "";
  const char* actMsg = doc["activation"]["message"] | "";
  g_activationCode = String(actCode);
  if (actCode[0] != '\0') {
    Serial.println();
    Serial.println("============================================================");
    Serial.printf("[AI] >>> 设备需要激活，6 位验证码：%s\n", actCode);
    if (actMsg[0] != '\0') {
      Serial.printf("[AI] >>> 服务端提示：%s\n", actMsg);
    }
    Serial.println("[AI] >>> 打开 https://xiaozhi.me 控制台 → 添加设备 → 输入验证码");
    Serial.println("============================================================");
    Serial.println();
  } else {
    logLine("未要求激活（设备可能已绑定）；若控制台仍看不到设备，核对绑定 MAC 是否为本机 "
            "device-id=%s",
            mac.c_str());
  }

  g_lastOtaMs = millis();
  return true;
}

// ---------------- 会话消息 ----------------
void sendText(const String& text) {
  if (!g_ws.isConnected()) {
    return;
  }
  logLine("WSS 发送：%s", text.c_str());
  String copy = text;  // sendTXT 需要非 const 引用
  g_ws.sendTXT(copy);
}

// 只打断播报：发 abort、清下行环形缓冲、丢弃喇叭 DMA 残留。
// 只在 AI 任务里调用（WSS 与 Speaker 都从该任务操作）。
void abortPlayback(const char* reason) {
  if (g_ws.isConnected()) {
    sendText(String("{\"type\":\"abort\",\"reason\":\"") + reason + "\"}");
  }
  g_speaking = false;
  g_downHead = 0;
  g_downTail = 0;
  g_downCount = 0;
  const bool flushed = Speaker::flush();
  logLine("已打断播报：清下行环 + flush=%s", flushed ? "ok" : "failed");
  if (g_state == AiLink::SessionState::Speaking) {
    setState(g_sessionActive ? AiLink::SessionState::Listening
                             : AiLink::SessionState::Ready);
  }
}

void startListening() {
  if (!g_ws.isConnected()) {
    g_wakePending = true;
    logLine("wake 挂起：WSS 未连接，连上后自动开始");
    return;
  }
  if (g_sessionActive && g_speaking) {
    // 播报中不再丢弃：先真打断，再进入录音。
    logLine("wake：播报中，先打断再进入");
    abortPlayback("wake_word_detected");
  }

  taskENTER_CRITICAL(&g_uplinkMux);
  g_uplinkFill = 0;
  taskEXIT_CRITICAL(&g_uplinkMux);
  g_downHead = 0;
  g_downTail = 0;
  g_downCount = 0;
  g_sessionActive = true;
  g_speaking = false;
  g_idleCounting = false;
  g_idleStartMs = 0;

  WakeWord::pause();  // 会话期间把 I2S RX 让给上行

  sendText("{\"type\":\"listen\",\"state\":\"start\",\"mode\":\"auto\"}");
  setState(AiLink::SessionState::Listening);
}

void stopListening() {
  if (g_sessionActive) {
    sendText("{\"type\":\"listen\",\"state\":\"stop\"}");
  }
  g_sessionActive = false;
  g_speaking = false;
  g_idleCounting = false;
  taskENTER_CRITICAL(&g_uplinkMux);
  g_uplinkFill = 0;
  taskEXIT_CRITICAL(&g_uplinkMux);
  setState(AiLink::SessionState::Ready);
  WakeWord::resume();
}

// ---------------- 服务端文本 ----------------
void handleServerText(const uint8_t* payload, size_t length) {
  String raw(reinterpret_cast<const char*>(payload), length);
  String shown = raw.length() > 300 ? (raw.substring(0, 300) + "…") : raw;
  logLine("WSS 文本（%u B）：%s", static_cast<unsigned>(length), shown.c_str());

  JsonDocument doc;
  if (deserializeJson(doc, payload, length)) {
    logLine("文本帧不是 JSON，按原文保留");
    return;
  }

  const char* type = doc["type"] | "";

  if (strcmp(type, "hello") == 0) {
    const char* sessionId = doc["session_id"] | "";
    const char* transport = doc["transport"] | "";
    g_serverRate = doc["audio_params"]["sample_rate"] | 24000;
    // 原文整段打出来：字段名随服务端版本变化，解析不到时靠原文兜底
    logLine("服务端 hello 原文（%u B）：%s", static_cast<unsigned>(length),
            raw.substring(0, 500).c_str());
    logLine("服务端 hello：session_id=%s transport=%s", sessionId, transport);
    logLine("服务端音频：rate=%u channels=%d frame=%d ms",
            static_cast<unsigned>(g_serverRate),
            static_cast<int>(doc["audio_params"]["channels"] | 0),
            static_cast<int>(doc["audio_params"]["frame_duration"] | 0));
    if (strcmp(transport, "websocket") == 0) {
      g_serverHello = true;
    } else {
      logLine("transport=%s 与本地 websocket 不一致，握手判失败", transport);
      g_wsError = true;
    }
    return;
  }

  if (strcmp(type, "stt") == 0) {
    const char* text = doc["text"] | "";
    Subtitle::push("stt", text);
    logLine("识别结果：%s", text);
    if (g_sessionActive) {
      g_idleCounting = false;
      g_idleStartMs = millis();  // 有新交互，重新计时
    }
    return;
  }

  if (strcmp(type, "llm") == 0) {
    const char* text = doc["text"] | "";
    const char* emotion = doc["emotion"] | "";
    if (text[0] != '\0') {
      Subtitle::push("llm", text);
      logLine("LLM 文本：%s", text);
    } else if (emotion[0] != '\0') {
      logLine("LLM 情绪：%s", emotion);
    }
    g_idleCounting = false;
    g_idleStartMs = millis();
    return;
  }

  if (strcmp(type, "tts") == 0) {
    const char* ttsState = doc["state"] | "";
    if (strcmp(ttsState, "start") == 0) {
      // 半双工：播报开始就停上行，避免喇叭声音被麦克风收回去。
      g_speaking = true;
      g_idleCounting = false;
      setState(AiLink::SessionState::Speaking);
      logLine("TTS 开始，上行暂停（无 AEC 半双工）");
    } else if (strcmp(ttsState, "sentence_start") == 0) {
      const char* text = doc["text"] | "";
      Subtitle::push("tts", text);
      logLine("字幕：%s", text);
      g_idleCounting = false;
    } else if (strcmp(ttsState, "stop") == 0) {
      g_speaking = false;
      g_idleCounting = true;
      g_idleStartMs = millis();  // 30 s 从「播报结束」起算
      setState(AiLink::SessionState::Listening);
      logLine("TTS 结束，开始 30 s 空闲计时");
    } else {
      logLine("TTS 未知状态：%s", ttsState);
    }
    return;
  }

  if (strcmp(type, "alert") == 0 || strcmp(type, "system") == 0) {
    const char* message = doc["message"] | "";
    logLine("服务端 %s：%s", type, message);
    return;
  }

  logLine("未处理的消息类型：%s（已忽略内容）", type);
}

// ---------------- 音频下行 ----------------
void handleServerBinary(const uint8_t* payload, size_t length) {
  // 解码输出与重采样输出都放静态区：回调运行在 AI 任务里，
  // 单线程访问，避免在 10 KB 任务栈上再放两块 4 KB 的临时数组。
  static int16_t decoded[2048];
  static int16_t resampled[2048];
  const size_t decodedCount =
      audioCodec().decode(payload, length, decoded, 2048);
  if (decodedCount == 0) {
    logLine("下行音频解码失败（%u B），跳过", static_cast<unsigned>(length));
    return;
  }

  const size_t outCount = resampleTo16k(decoded, decodedCount, g_serverRate,
                                        resampled, 2048);
  if (outCount == 0) {
    return;
  }
  ringPush(resampled, outCount);
}

// ---------------- 音频上行 / 播放 ----------------
// MicPump 已经按帧推送，这里只负责把完整帧取出来编码并发送。
void pumpUplink() {
  // 编码器不可用时只关闭上行（降级），WSS 与心跳继续，控制台仍能看到设备在线
  if (!g_uplinkEnabled) {
    return;
  }
  if (!g_sessionActive || g_speaking || !g_ws.isConnected()) {
    return;
  }

  int16_t frame[AI_FRAME_SAMPLES];
  while (true) {
    taskENTER_CRITICAL(&g_uplinkMux);
    if (g_uplinkFill < AI_FRAME_SAMPLES) {
      taskEXIT_CRITICAL(&g_uplinkMux);
      break;
    }
    memcpy(frame, g_uplink, AI_FRAME_SAMPLES * sizeof(int16_t));
    const size_t remain = g_uplinkFill - AI_FRAME_SAMPLES;
    if (remain > 0) {
      memmove(g_uplink, g_uplink + AI_FRAME_SAMPLES,
              remain * sizeof(int16_t));
    }
    g_uplinkFill = remain;
    taskEXIT_CRITICAL(&g_uplinkMux);

    const size_t bytes = audioCodec().encode(
        frame, AI_FRAME_SAMPLES, g_encodeBuf, sizeof(g_encodeBuf));
    if (bytes > 0) {
      g_ws.sendBIN(g_encodeBuf, bytes, false);
    }
  }
}

void pumpPlayback() {
  if (g_downCount == 0 || !Speaker::isReady()) {
    return;
  }
#if AI_PLAYBACK_YIELD_TO_VOICE
  // 通话优先：手机对讲占用喇叭时 AI 播报直接让路（不写 I2S DMA，样本留在环里）。
  if (Voice::isActive()) {
    return;
  }
#endif
  int16_t chunk[AI_PLAY_CHUNK_SAMPLES];
  const size_t n = ringPop(chunk, AI_PLAY_CHUNK_SAMPLES);
  const size_t queued = Speaker::play(chunk, n);
  if (queued < n) {
    // DMA 满：把没排进去的样本退回缓冲区尾部，下一轮再喂。
    const size_t back = n - queued;
    for (size_t i = back; i > 0; --i) {
      g_downTail = (g_downTail + AI_DOWNLINK_SAMPLES - 1) % AI_DOWNLINK_SAMPLES;
      g_downRing[g_downTail] = chunk[queued + i - 1];
      ++g_downCount;
    }
  }
}

void checkIdle() {
  if (!g_sessionActive || g_speaking || !g_idleCounting) {
    return;
  }
  if (millis() - g_idleStartMs >= AI_IDLE_CLOSE_MS) {
    logLine("30 s 无新交互，关闭本轮会话");
    stopListening();
  }
}

// ---------------- WSS ----------------
void onWsEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:
      g_wsOpened = true;
      g_openedAtMs = millis();
      g_wsClosed = false;
      g_wsError = false;
      logLine("WSS 已连接（TLS 完成 + HTTP 101 升级成功）");
      break;
    case WStype_DISCONNECTED:
      g_wsClosed = true;
      g_wsOpened = false;
      logLine("WSS 已断开");
      break;
    case WStype_ERROR:
      g_wsError = true;
      logLine("WSS 错误：%s",
              length > 0 ? reinterpret_cast<const char*>(payload)
                         : "库未给出原因（DNS/TLS/鉴权失败常见）");
      break;
    case WStype_TEXT:
      handleServerText(payload, length);
      break;
    case WStype_BIN:
      handleServerBinary(payload, length);
      break;
    default:
      break;
  }
}

bool openWss(const String& mac, const String& clientId) {
  String host;
  String path;
  uint16_t port = 443;
  if (!parseWssUrl(g_wsUrl, host, port, path)) {
    logLine("websocket 地址无法解析：%s", g_wsUrl.c_str());
    return false;
  }

  // 第 1 段：DNS。用与连接同一个 host 解析，结果可直接判读。
  IPAddress resolved;
  const uint32_t dnsAt = millis();
  const bool dnsOk = WiFi.hostByName(host.c_str(), resolved);
  logLine("[链路] DNS %s → %s（%u ms）", host.c_str(),
          dnsOk ? resolved.toString().c_str() : "解析失败",
          static_cast<unsigned>(millis() - dnsAt));
  if (!dnsOk) {
    logLine("[链路] 结论：DNS 解析失败，先确认 WiFi 能否出外网（网关/DNS/热点是否有互联网）");
    return false;
  }

  // 第 2 段：TCP 443。失败点若在这里，后面的 TLS/101 都不用看。
  if (!tcpReachable(host, port)) {
    logLine("[链路] 结论：TCP 不通，可能是热点无外网、端口被封或服务端不可达");
    return false;
  }

  logLine("连接 WSS host=%s port=%u path=%s（TLS 不校验证书，与官方固件一致）",
          host.c_str(), static_cast<unsigned>(port), path.c_str());

  g_extraHeaders = String("Protocol-Version: 1\r\n") +
                   "Device-Id: " + mac + "\r\n" +
                   "Client-Id: " + clientId + "\r\n";
  if (g_token.length() > 0) {
    g_extraHeaders = "Authorization: Bearer " + g_token + "\r\n" + g_extraHeaders;
  }
  // 握手头逐项打出来：控制台绑定时核对的 device-id 就是这里的 mac
  logLine("握手头：Device-Id=%s Client-Id=%s token=%s Protocol-Version=1",
          mac.c_str(), clientId.c_str(),
          g_token.length() > 0 ? "有" : "无（OTA 未下发）");

  g_wsOpened = false;
  g_wsClosed = false;
  g_wsError = false;
  g_serverHello = false;

  // 第 3、4 段（TLS 与 101）由库内部完成，成功时在 WStype_CONNECTED 打印；
  // 失败时由 aiTask 调 probeUpgrade() 取状态码与 body。
  // 5th 参数是 Sec-WebSocket-Protocol；小智不校验子协议，传空以贴合官方固件。
  g_ws.beginSSL(host.c_str(), port, path.c_str(), "", "");
  g_ws.setExtraHeaders(g_extraHeaders.c_str());
  g_ws.onEvent(onWsEvent);
  g_ws.setReconnectInterval(0);
  g_ws.enableHeartbeat(15000, 3000, 2);
  return true;
}

String buildHello() {
  JsonDocument doc;
  doc["type"] = "hello";
  doc["version"] = 1;
  doc["transport"] = "websocket";

  JsonObject ap = doc["audio_params"].to<JsonObject>();
  // PCM 直通时写 pcm16；换成 Opus 后自动变成 opus。
  ap["format"] = audioCodec().name();
  ap["sample_rate"] = AI_SAMPLE_RATE;
  ap["channels"] = AI_CHANNELS;
  ap["frame_duration"] = AI_FRAME_MS;

  JsonObject features = doc["features"].to<JsonObject>();
  features["mcp"] = false;

  String out;
  serializeJson(doc, out);
  return out;
}

void onWakeWordDetected() {
  // App 语音通话占用麦克风时忽略唤醒：唤醒词检测期间已 pause，这里是二道保险。
  if (Mic::isBusy()) {
    return;
  }
  g_wakePending = true;
}

// ---------------- 任务主体 ----------------
void aiTask(void*) {
  logLine("===== AI 通道启动 =====");

  if (!audioCodec().begin(AI_SAMPLE_RATE, AI_CHANNELS, AI_FRAME_MS)) {
    // 降级而不是退出：编解码不可用时仍然连小智云，只是不发上行音频。
    // 这样控制台能看到设备在线，日志也能拿到服务端 hello，便于定位真正卡点。
    g_uplinkEnabled = false;
    logLine("编解码不可用：已降级为「只连接、不上行」，继续建连（控制台应能看到设备）");
  }

  if (AI_ENABLE_WAKEWORD) {
    WakeWord::setDetectedCallback(onWakeWordDetected);
    WakeWord::begin();
  } else {
    Serial.println("[AI] 唤醒词关闭：需要 model 分区 + 仅英文 Hi ESP，详见 ai/WakeWord.h");
  }

  bool loggedNoInternet = false;

  while (true) {
    if (!Wifi.hasInternet()) {
      if (!loggedNoInternet) {
        logLine("等待外网：当前 WiFi 状态=%s（凭据只存在 RAM，不落盘）",
                WifiCommunication::stateName(Wifi.state()));
        loggedNoInternet = true;
        setState(AiLink::SessionState::Offline);
      }
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    loggedNoInternet = false;

    const String mac = deviceIdText();
    const String clientId = makeClientId(mac);

    // OTA 只在首次或超过 10 分钟时刷新，避免长连接期间反复打注册接口。
    const bool needOta = (g_wsUrl.length() == 0) ||
                         (millis() - g_lastOtaMs > 600000UL);
    if (needOta && !otaFetch(mac, clientId)) {
      logLine("OTA 失败，30 s 后重试");
      vTaskDelay(pdMS_TO_TICKS(30000));
      continue;
    }

    if (!openWss(mac, clientId)) {
      vTaskDelay(pdMS_TO_TICKS(AI_RECONNECT_MAX_MS));
      continue;
    }

    const uint32_t connectAt = millis();
    bool helloSent = false;
    bool helloTimeoutLogged = false;

    while (true) {
      g_ws.loop();

      if (g_wsError) {
        logLine("WSS 错误，准备重连");
        if (!helloSent) {
          probeCurrentLink(mac, clientId);
        }
        break;
      }
      if (g_wsClosed) {
        logLine("WSS 断开，准备重连");
        if (!helloSent) {
          probeCurrentLink(mac, clientId);
        }
        break;
      }

      if (!g_wsOpened && (millis() - connectAt > AI_WS_CONNECT_TIMEOUT_MS)) {
        logLine("WSS 建连超时（%d ms）", AI_WS_CONNECT_TIMEOUT_MS);
        if (!helloSent) {
          probeCurrentLink(mac, clientId);
        }
        break;
      }

      if (g_wsOpened && !helloSent) {
        String hello = buildHello();
        // hello 的关键字段单独打一行：控制台看不到设备时，先核对 device-id 与服务端 hello
        logLine("hello 字段：device-id=%s client-id=%s token=%s format=%s "
                "rate=%d channels=%d frame=%dms uplink=%s",
                mac.c_str(), clientId.c_str(), g_token.length() > 0 ? "有" : "无",
                audioCodec().name(), AI_SAMPLE_RATE, AI_CHANNELS, AI_FRAME_MS,
                g_uplinkEnabled ? "on" : "off(降级)");
        logLine("发送 hello：%s", hello.c_str());
        g_ws.sendTXT(hello);
        helloSent = true;
      }

      if (g_wsOpened && !g_serverHello && !helloTimeoutLogged &&
          (millis() - g_openedAtMs > AI_HELLO_TIMEOUT_MS)) {
        helloTimeoutLogged = true;
        logLine("服务端 hello 超时（%d ms）", AI_HELLO_TIMEOUT_MS);
        break;
      }

      if (g_serverHello) {
        if (g_state == AiLink::SessionState::Offline) {
          setState(AiLink::SessionState::Ready);
          g_reconnectDelayMs = AI_RECONNECT_MIN_MS;
          Serial.println("[AI] ===== 握手成功：OTA + WSS + hello =====");
        }
        if (g_wakePending) {
          g_wakePending = false;
          startListening();
        }
      }

      // 远程操控等场景可能在任何时刻要求关闭会话，放在握手块外更稳妥。
      if (g_closePending) {
        g_closePending = false;
        stopListening();
      }

      // 打断请求只做播报中断，不改变会话处于录音/等待的状态。
      if (g_abortPending) {
        g_abortPending = false;
        abortPlayback("wake_word_detected");
      }

      pumpUplink();
      pumpPlayback();
      checkIdle();

      vTaskDelay(pdMS_TO_TICKS(10));
    }

    // 断开清理：先停会话，再按退避等待重连。
    if (g_sessionActive) {
      g_sessionActive = false;
      g_speaking = false;
      g_idleCounting = false;
      WakeWord::resume();
    }
    g_ws.disconnect();
    setState(AiLink::SessionState::Offline);
    logLine("重连退避 %u ms", static_cast<unsigned>(g_reconnectDelayMs));
    vTaskDelay(pdMS_TO_TICKS(g_reconnectDelayMs));
    g_reconnectDelayMs *= 2;
    if (g_reconnectDelayMs > AI_RECONNECT_MAX_MS) {
      g_reconnectDelayMs = AI_RECONNECT_MAX_MS;
    }
  }
}

}  // namespace

// ---------------- 对外接口 ----------------
namespace AiLink {

bool begin() {
  if (g_taskStarted) {
    return true;
  }
  const BaseType_t ok = xTaskCreatePinnedToCore(
      aiTask, "ai_link", 10200, nullptr, 2, &g_task, 0);
  if (ok != pdPASS) {
    Serial.println("[AI] 任务创建失败（内存不足）");
    return false;
  }
  g_taskStarted = true;
  return true;
}

bool isStarted() {
  return g_taskStarted;
}

void wake() {
  g_wakePending = true;
}

void closeSession() {
  // 可能在命令执行路径里调用：只置标志，由 AI 任务发 listen stop。
  g_closePending = true;
}

void requestAbort() {
  // 只置标志：abort 文本、清环、flush 都由 AI 任务执行。
  g_abortPending = true;
}

bool isListening() {
  return g_sessionActive && !g_speaking;
}

void feedUplink(const int16_t* samples, size_t count) {
  if (samples == nullptr || count == 0) {
    return;
  }
  taskENTER_CRITICAL(&g_uplinkMux);
  size_t space = AI_UPLINK_SAMPLES - g_uplinkFill;
  if (count > space) {
    count = space;  // 缓冲满就丢新帧，等 AI 任务先排空
  }
  if (count > 0) {
    memcpy(g_uplink + g_uplinkFill, samples, count * sizeof(int16_t));
    g_uplinkFill += count;
  }
  taskEXIT_CRITICAL(&g_uplinkMux);
}

SessionState state() {
  return g_state;
}

String clientId() {
  return makeClientId(deviceIdText());
}

String activationCode() {
  return g_activationCode;
}

const char* stateName(SessionState value) {
  switch (value) {
    case SessionState::Offline: return "Offline";
    case SessionState::Ready: return "Ready";
    case SessionState::Listening: return "Listening";
    case SessionState::Speaking: return "Speaking";
    default: return "Unknown";
  }
}

}  // namespace AiLink
