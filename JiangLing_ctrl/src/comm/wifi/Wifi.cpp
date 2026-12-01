/*
 * ============================================================
 * main/wife/Wifi.cpp —— WiFi 三模式（STA / AP / APSTA）与局域网 TCP 8080 通道
 * ============================================================
 * 连接生命周期全部在本文件：WiFi.mode/begin/softAP/reconnect 只在这里调用，
 * AiLink 只读取 state()/hasInternet()，不碰 WiFi 栈。
 *
 * 模式选择（2026-11-28 起 WiFi 凭据写 NVS，推翻此前的「只认常量」决定）：
 *   上电读存储（首启写入出厂默认 jianglingApp / 31957172，槽 0 不可删）；
 *   扫一次后与存储匹配，槽 0 优先，其余按槽序逐条试；一条 20 s 超时就换下一条，
 *   全部试完才进 30 s 退避并重新扫描，连续 3 轮失败才起兜底 AP（192.168.4.1）；
 *   AP 期间后台继续重连，STA 一连上立即关 AP；
 *   配网已整组废弃（2026-11-28）：0xC4/0xC5/0xC6/0xC8/0xC9 不再执行（回 reason=4 +
 *   DAT_CMD_REPLY result=2）；凭据只由 App 的 0xCF（添加）/0xD5（删除）直接读写存储。
 *   原文「常量默认值只读、不写 NVS」已于 2026-11-28 作废（见《命令.md》WiFi 存储章节）。
 *
 * 蓝牙已于 2026-11-11 整体移除：本文件是命令的唯一入口，没有第二套解析器。
 *
 * 外网探测放在独立任务（probeTask）里做 DNS 解析，避免阻塞 loop()：
 * 每 60 s 探一次；连上路由器时把下次探测提前到立即执行，结果缓存到 _internetOk
 * （跨核访问一律经 internetProbeOk()/setInternetProbe() 的临界区）。
 *
 * 组帧与 CRC8 都在 Cmd/Dat/Log 内部完成；本文件只做三件事：
 *   收方向：拆包、校验、把 CMD / CMD_EXT 交给 Cmd::add()（唯一命令入口）；
 *   发方向：Dat::get()/Log::get() 取出完整帧后写 socket（DAT_ACK 也在 Dat 队列里）；
 *   断链即停：STA 掉线或 TCP 回程断开都调用 CommandManager::stopAll()。
 * ============================================================
 */
#include "Wifi.h"

#include <Preferences.h>

#include <cstdio>
#include <cstring>

#include "../../config/Pin.h"
#include "../../config/Protocol.h"
#include "../cmd/Cmd.h"
#include "../dat/Data.h"
#include "../dat/OneShotDataPublisher.h"
#include "../log/Log.h"
#include "../subBoard/PeerLink.h"
#include "../cmd/CommandManager.h"

using namespace JiangLingProtocol;

namespace {
// 日志码：模块仍用 LOG_MOD_SYSTEM，param 落在协议的「数值/码段」0x20~0x7F，
// 不新增 TYPE、不改协议表。
enum WifiLogCode : uint8_t {
  WIFI_LOG_NOT_CONFIGURED = LOG_PARAM_NUM_BASE + 0,
  WIFI_LOG_ROUTER_CONNECTED = LOG_PARAM_NUM_BASE + 1,
  WIFI_LOG_ROUTER_LOST = LOG_PARAM_NUM_BASE + 2,
  WIFI_LOG_SSID_NOT_FOUND = LOG_PARAM_NUM_BASE + 3,
  WIFI_LOG_AUTH_FAILED = LOG_PARAM_NUM_BASE + 4,
  WIFI_LOG_INTERNET_OK = LOG_PARAM_NUM_BASE + 6,
  WIFI_LOG_INTERNET_LOST = LOG_PARAM_NUM_BASE + 7,
  WIFI_LOG_TCP_CLIENT_CONNECTED = LOG_PARAM_NUM_BASE + 8,
  WIFI_LOG_TCP_CLIENT_DISCONNECTED = LOG_PARAM_NUM_BASE + 9,
  WIFI_LOG_RX_OVERFLOW = LOG_PARAM_NUM_BASE + 10,
  // 0x2B 原「为 BLE 让路」事件：蓝牙移除后不再产生，码值保留不复用。
  WIFI_LOG_LAN_PAUSED_FOR_BLE = LOG_PARAM_NUM_BASE + 11,
  WIFI_LOG_STA_START = LOG_PARAM_NUM_BASE + 12,
  WIFI_LOG_MODE_STA = LOG_PARAM_NUM_BASE + 13,
  WIFI_LOG_MODE_AP = LOG_PARAM_NUM_BASE + 14,
  WIFI_LOG_MODE_APSTA = LOG_PARAM_NUM_BASE + 15,
  WIFI_LOG_AP_FAILED = LOG_PARAM_NUM_BASE + 16,
  // 0x31：连续失败达阈值时会先起兜底 AP，码值不变。
  WIFI_LOG_STA_FAILED = LOG_PARAM_NUM_BASE + 17
};

// ==================== WiFi 存储（NVS，2026-11-28）====================
// 命名空间 "wifi"：n = 条数，s0~s9 = SSID，p0~p9 = 密码（NVS 键名 ≤15 字符）。
// 槽 0 固定是出厂默认，首启写入；App 只能增删槽 1~9（0xD5 删槽 0 回 result=2）。
constexpr const char* WIFI_NVS_NAMESPACE = "wifi";
constexpr const char* WIFI_NVS_COUNT_KEY = "n";

void storeKey(char prefix, uint8_t index, char out[3]) {
  out[0] = prefix;
  out[1] = static_cast<char>('0' + (index % 10));
  out[2] = '\0';
}

bool storeWriteSlot(uint8_t index, const String& ssid, const String& password) {
  Preferences prefs;
  if (!prefs.begin(WIFI_NVS_NAMESPACE, false)) {
    return false;
  }
  char ks[3];
  char kp[3];
  storeKey('s', index, ks);
  storeKey('p', index, kp);
  const size_t wroteSsid = prefs.putString(ks, ssid);
  const size_t wrotePassword = prefs.putString(kp, password);
  prefs.end();
  return wroteSsid > 0 && (wrotePassword > 0 || password.isEmpty());
}

}  // namespace

WifiCommunication::WifiCommunication()
    : _mode(WifiMode::Sta),
      _state(WifiState::Disconnected),
      _failure(WifiFailureReason::None),
      _started(false),
      _apActive(false),
      _apSsid(WIFI_AP_SSID),
      _apPassword(WIFI_AP_PASSWORD),
      _candidateCount(0),
      _candidatePos(0),
      _connectStartMs(0),
      _nextRetryMs(0),
      _staFailCount(0),
      _fallbackApActive(false),
      _attemptSettled(false),
      _internetOk(false),
      _nextProbeMs(0),
      _server(WIFI_TCP_PORT),
      _client(),
      _serverStarted(false),
      _cmdUdp(),
      _cmdUdpStarted(false),
      _cmdUdpBuffer{},
      _discoNextMs(0),
      _discoBurstLeft(0),
      _discoSeq(0),
      _discoStable(false),  // 修复： Historically uninitialized; a random true
                            // would put UDP discovery into the 30 s stable
                            // interval before any TCP session, so the App could
                            // not find the board. Default to the 5 s fast tier.
      _configured(false),
      _rxBuffer{},
      _rxLength(0),
      _lastRxAtMs(0),
      _lastLogSentAtMs(0),
      _rxDropLastType(0xFF),
      _rxDropLastAtMs(0),
      _rxDropTotal(0),
      _callback(nullptr),
      _callbackContext(nullptr) {
}

void WifiCommunication::applyDefaults(const char* defaultSsid,
                                      const char* defaultPassword) {
  // 2026-11-28：上电先读存储（首启写入出厂默认），RAM 凭据取槽 0（默认那条）；
  // 传入值只覆盖本次 RAM，不写存储。
  storeEnsureDefault();
  const bool hasSsid = defaultSsid != nullptr && defaultSsid[0] != '\0';
  if (hasSsid) {
    _ssid = defaultSsid;
    _password = defaultPassword != nullptr ? defaultPassword : "";
  } else {
    String storedSsid;
    String storedPassword;
    if (storedAt(0, storedSsid, storedPassword)) {
      _ssid = storedSsid;
      _password = storedPassword;
    } else {
      _ssid = WIFI_DEFAULT_STA_SSID;
      _password = WIFI_DEFAULT_STA_PASSWORD;
    }
  }
  _apSsid = WIFI_AP_SSID;
  _apPassword = WIFI_AP_PASSWORD;
  _mode = WifiMode::Sta;  // 模式不持久化：上电一律先作 STA 按存储顺序试连
  _candidateCount = 0;
  _candidatePos = 0;
}

bool WifiCommunication::begin(const char* ssid, const char* password) {
  if (_started) {
    return true;
  }
  _started = true;
  applyDefaults(ssid, password);

  // 诊断：订阅底层 STA 断连事件，只记录 reason / RSSI / 对方 SSID + BSSID，
  // 由 diagPrintSta() 在 loop 里打印；不参与重连决策。
  WiFi.onEvent(
      [this](arduino_event_id_t, arduino_event_info_t info) {
        portENTER_CRITICAL(&_diagMux);
        _diagDiscPending = true;
        _diagDiscReason = info.wifi_sta_disconnected.reason;
        _diagDiscRssi = info.wifi_sta_disconnected.rssi;
        memcpy(_diagDiscSsid, info.wifi_sta_disconnected.ssid, 32);
        _diagDiscSsid[32] = 0;
        memcpy(_diagDiscBssid, info.wifi_sta_disconnected.bssid, 6);
        portEXIT_CRITICAL(&_diagMux);
      },
      ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  // 上电默认 STA：applyMode 会 WiFi.begin() 连候选网络，UDP 8081 / TCP 8080
  // 在拿到 IP 后开放；连不上不阻塞后续初始化——超时自停与断链停车都不依赖网络。
  // 诊断：上电首次扫描在 refreshCandidates() 里完成（tag "boot"），
  // 这里不再单独扫一次，避免上电连扫两遍各阻塞 2~3 s。
  applyMode(_mode);

  // 探测任务与模式无关：AP 下 WiFi.status() 非连，只把外网状态置否，不做探测。
  const BaseType_t ok = xTaskCreatePinnedToCore(
      probeTask, "wifi_probe", 4096, this, 1, nullptr, 1);
  if (ok != pdPASS) {
    // 探测任务创建失败只影响「有外网」判定，不影响局域网通道。
    // 0x27 在 日志.md 中是 I 级（外网状态未知也是状态，不是故障），故用 I。
    JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_INTERNET_LOST,
                LOG_SERIAL_TEXT("WiFi: probe task creation failed; internet state unknown."));
  }

  Serial.printf("[WIFI] 启动完成 模式=%s 已存 %u 条 WiFi，当前尝试 SSID=%s\n",
                modeName(_mode), static_cast<unsigned>(storedCount()),
                _ssid.c_str());
  return true;
}

bool WifiCommunication::splitCredentials(const uint8_t* payload, uint8_t length,
                                         String& ssid, String& password) {
  if (payload == nullptr || length < WIFI_CREDENTIAL_MIN_LEN) {
    return false;
  }
  const uint8_t ssidLen = payload[0];
  if (ssidLen == 0 || ssidLen > WIFI_SSID_MAX_BYTES ||
      static_cast<uint16_t>(1) + ssidLen > length) {
    return false;
  }
  const uint8_t passwordLen = static_cast<uint8_t>(length - 1 - ssidLen);
  if (passwordLen > WIFI_PASSWORD_MAX_BYTES) {
    return false;
  }
  if (passwordLen != 0 && passwordLen < WIFI_PASSWORD_MIN_BYTES) {
    // WPA2 密码要么为空（开放网络），要么 8~63 B；1~7 B 一定是填错了。
    return false;
  }
  ssid = String(reinterpret_cast<const char*>(payload + 1), ssidLen);
  password = passwordLen == 0
                 ? String()
                 : String(reinterpret_cast<const char*>(payload + 1 + ssidLen),
                          passwordLen);
  return !ssid.isEmpty();
}

void WifiCommunication::factoryReset() {
  // 2026-11-28：清空存储里的非默认网络，只保留出厂默认（槽 0）；调用方随后重启。
  Preferences prefs;
  if (prefs.begin(WIFI_NVS_NAMESPACE, false)) {
    for (uint8_t index = 1; index < WIFI_STORE_SLOTS; ++index) {
      char ks[3];
      char kp[3];
      storeKey('s', index, ks);
      storeKey('p', index, kp);
      prefs.remove(ks);
      prefs.remove(kp);
    }
    char ks[3];
    char kp[3];
    storeKey('s', 0, ks);
    storeKey('p', 0, kp);
    prefs.putString(ks, WIFI_DEFAULT_STA_SSID);
    prefs.putString(kp, WIFI_DEFAULT_STA_PASSWORD);
    prefs.putUChar(WIFI_NVS_COUNT_KEY, 1);
    prefs.end();
  }
  _ssid = WIFI_DEFAULT_STA_SSID;
  _password = WIFI_DEFAULT_STA_PASSWORD;
  _apSsid = WIFI_AP_SSID;
  _apPassword = WIFI_AP_PASSWORD;
  _mode = WifiMode::Sta;
  _candidateCount = 0;
  _candidatePos = 0;
  _configured = false;
  _failure = WifiFailureReason::None;
  _staFailCount = 0;
  _fallbackApActive = false;
  _attemptSettled = false;
  Serial.println("[WIFI] 恢复出厂：存储只保留出厂默认网络，重启后按默认重连");
}

// ==================== WiFi 存储（NVS，2026-11-28）====================

void WifiCommunication::storeEnsureDefault() {
  Preferences prefs;
  if (!prefs.begin(WIFI_NVS_NAMESPACE, false)) {
    // 存储打不开：本次运行仍按出厂默认跑，只是增删不生效（日志里能看出来）。
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
            LOG_SERIAL_TEXT("WiFi: NVS open failed; WiFi list runs without storage."));
    return;
  }
  const uint8_t count = prefs.getUChar(WIFI_NVS_COUNT_KEY, 0);
  if (count >= 1 && count <= WIFI_STORE_SLOTS) {
    prefs.end();
    return;
  }
  char ks[3];
  char kp[3];
  storeKey('s', 0, ks);
  storeKey('p', 0, kp);
  prefs.putString(ks, WIFI_DEFAULT_STA_SSID);
  prefs.putString(kp, WIFI_DEFAULT_STA_PASSWORD);
  prefs.putUChar(WIFI_NVS_COUNT_KEY, 1);
  prefs.end();
  Serial.printf("[WIFI] 首次启动：出厂默认 WiFi 已写入存储（SSID=%s）\n",
                WIFI_DEFAULT_STA_SSID);
}

uint8_t WifiCommunication::storedCount() const {
  Preferences prefs;
  if (!prefs.begin(WIFI_NVS_NAMESPACE, true)) {
    return 1;  // 读不到也至少报出厂默认，调用方不会拿到 0
  }
  uint8_t count = prefs.getUChar(WIFI_NVS_COUNT_KEY, 1);
  prefs.end();
  if (count == 0 || count > WIFI_STORE_SLOTS) {
    count = 1;
  }
  return count;
}

bool WifiCommunication::storedAt(uint8_t index, String& ssid,
                                 String& password) const {
  if (index >= storedCount()) {
    return false;
  }
  Preferences prefs;
  if (!prefs.begin(WIFI_NVS_NAMESPACE, true)) {
    return false;
  }
  char ks[3];
  char kp[3];
  storeKey('s', index, ks);
  storeKey('p', index, kp);
  ssid = prefs.getString(ks);
  password = prefs.getString(kp);
  prefs.end();
  return !ssid.isEmpty();
}

bool WifiCommunication::storeAddFromPayload(const uint8_t* payload,
                                            uint8_t length,
                                            uint8_t* outIndex) {
  String ssid;
  String password;
  if (!splitCredentials(payload, length, ssid, password)) {
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
            LOG_SERIAL_TEXT("WiFi: add rejected; malformed credentials."));
    return false;
  }

  const uint8_t count = storedCount();
  // 同 SSID 视为覆盖密码（不新增第二条），避免同名条目堆在同一份存储里。
  for (uint8_t index = 0; index < count; ++index) {
    String storedSsid;
    String storedPassword;
    if (!storedAt(index, storedSsid, storedPassword)) {
      continue;
    }
    if (storedSsid == ssid) {
      if (!storeWriteSlot(index, ssid, password)) {
        return false;
      }
      if (outIndex != nullptr) {
        *outIndex = index;
      }
      JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_APPLIED,
              LOG_SERIAL_TEXT("WiFi: stored credential updated (same SSID)."));
      return true;
    }
  }

  if (count >= WIFI_STORE_SLOTS) {
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
            LOG_SERIAL_TEXT("WiFi: add rejected; storage full (10 slots)."));
    return false;
  }
  if (!storeWriteSlot(count, ssid, password)) {
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
            LOG_SERIAL_TEXT("WiFi: add failed; NVS write error."));
    return false;
  }
  Preferences prefs;
  if (prefs.begin(WIFI_NVS_NAMESPACE, false)) {
    prefs.putUChar(WIFI_NVS_COUNT_KEY, static_cast<uint8_t>(count + 1));
    prefs.end();
  }
  if (outIndex != nullptr) {
    *outIndex = count;
  }
  Serial.printf("[WIFI] 已保存第 %u 条 WiFi：%s\n",
                static_cast<unsigned>(count), ssid.c_str());
  JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_APPLIED,
          LOG_SERIAL_TEXT("WiFi: credential saved to storage."));
  return true;
}

bool WifiCommunication::storeRemove(uint8_t index) {
  if (index == 0) {
    // 出厂默认那条不参与删除：由调用方回 result=2（未执行）。
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
            LOG_SERIAL_TEXT("WiFi: delete rejected; slot 0 is the default."));
    return false;
  }
  const uint8_t count = storedCount();
  if (index >= count) {
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_INVALID,
            LOG_SERIAL_TEXT("WiFi: delete rejected; slot out of range."));
    return false;
  }
  Preferences prefs;
  if (!prefs.begin(WIFI_NVS_NAMESPACE, false)) {
    return false;
  }
  // 后面的槽前移，保持 0..count-2 连续（槽 0 永远是默认那条）。
  for (uint8_t slot = index; slot + 1 < count; ++slot) {
    char ks[3];
    char kp[3];
    char ksNext[3];
    char kpNext[3];
    storeKey('s', slot, ks);
    storeKey('p', slot, kp);
    storeKey('s', static_cast<uint8_t>(slot + 1), ksNext);
    storeKey('p', static_cast<uint8_t>(slot + 1), kpNext);
    prefs.putString(ks, prefs.getString(ksNext));
    prefs.putString(kp, prefs.getString(kpNext));
  }
  char ksLast[3];
  char kpLast[3];
  storeKey('s', static_cast<uint8_t>(count - 1), ksLast);
  storeKey('p', static_cast<uint8_t>(count - 1), kpLast);
  prefs.remove(ksLast);
  prefs.remove(kpLast);
  prefs.putUChar(WIFI_NVS_COUNT_KEY, static_cast<uint8_t>(count - 1));
  prefs.end();
  Serial.printf("[WIFI] 已删除存储槽 %u，剩余 %u 条\n", static_cast<unsigned>(index),
                static_cast<unsigned>(count - 1));
  JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_CONFIG_APPLIED,
          LOG_SERIAL_TEXT("WiFi: stored credential deleted."));
  return true;
}

bool WifiCommunication::isCurrentSsid(const String& ssid) const {
  // 与 RAM 里正在用的 _ssid 比较（换候选时 _ssid 会跟着变）。
  return ssid == _ssid;
}

// ==================== 多候选连接（2026-11-28）====================

void WifiCommunication::refreshCandidates() {
  _candidateCount = 0;
  _candidatePos = 0;
  const uint8_t count = storedCount();

  // 只在断网时调用：此时没有操控在跑，同步扫描的 2~3 s 不会打断动作。
  // 上电第一次扫描顺带把诊断报告打出来（原 diagScanBlockingOnce("boot") 并入这里，
  // 避免上电连扫两遍）。
  const bool firstScan = !_diagBootScanDone;
  _diagBootScanDone = true;
  WiFi.scanDelete();
  const int16_t found = WiFi.scanNetworks(false, true);
  if (firstScan && found >= 0) {
    diagPrintScanReport(found, "boot");
  }
  bool matched[WIFI_STORE_SLOTS] = {false};
  if (found > 0) {
    for (uint8_t slot = 0; slot < count; ++slot) {
      String ssid;
      String password;
      if (!storedAt(slot, ssid, password)) {
        continue;
      }
      for (int16_t i = 0; i < found; ++i) {
        if (WiFi.SSID(static_cast<uint8_t>(i)) == ssid) {
          matched[slot] = true;
          break;
        }
      }
    }
  }
  if (found >= 0) {
    WiFi.scanDelete();
  }

  // 槽 0 优先：先在命中项里放槽 0，再按槽序放其余命中项；
  // 一条都没命中（扫描失败 / 全是隐藏 SSID）就按存储顺序全试。
  if (matched[0]) {
    _candidateSlots[_candidateCount++] = 0;
  }
  for (uint8_t slot = 1; slot < count; ++slot) {
    if (matched[slot]) {
      _candidateSlots[_candidateCount++] = slot;
    }
  }
  if (_candidateCount == 0) {
    for (uint8_t slot = 0; slot < count && _candidateCount < WIFI_STORE_SLOTS;
         ++slot) {
      _candidateSlots[_candidateCount++] = slot;
    }
  }

  Serial.printf("[WIFI] 扫描匹配：存储 %u 条，候选 %u 条（槽序：",
                static_cast<unsigned>(count), static_cast<unsigned>(_candidateCount));
  for (uint8_t i = 0; i < _candidateCount; ++i) {
    Serial.printf("%s%u", i == 0 ? "" : ",",
                  static_cast<unsigned>(_candidateSlots[i]));
  }
  Serial.println("）");
}

bool WifiCommunication::beginCandidate() {
  if (_candidateCount == 0 || _candidatePos >= _candidateCount) {
    refreshCandidates();
  }
  while (_candidatePos < _candidateCount) {
    String ssid;
    String password;
    const uint8_t slot = _candidateSlots[_candidatePos];
    if (storedAt(slot, ssid, password)) {
      _ssid = ssid;
      _password = password;
      WiFi.begin(_ssid.c_str(), _password.c_str());
      Serial.printf("[WIFI] 尝试第 %u/%u 条候选（槽 %u SSID=%s）\n",
                    static_cast<unsigned>(_candidatePos + 1),
                    static_cast<unsigned>(_candidateCount),
                    static_cast<unsigned>(slot), _ssid.c_str());
      return true;
    }
    ++_candidatePos;
  }
  return false;
}

bool WifiCommunication::advanceCandidate() {
  if (_candidateCount == 0 || _candidatePos + 1 >= _candidateCount) {
    return false;
  }
  ++_candidatePos;
  return beginCandidate();
}

void WifiCommunication::applyMode(WifiMode next) {
  stopNetwork();
  _mode = next;
  _failure = WifiFailureReason::None;
  setInternetProbe(false, 0);
  _staFailCount = 0;
  _fallbackApActive = false;
  _attemptSettled = false;
  _discoBurstLeft = 0;
  _discoNextMs = 0;
  _connectStartMs = millis();
  _nextRetryMs = 0;
  setState(WifiState::Disconnected);

  if (_mode == WifiMode::Sta) {
    startSta();
    JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_MODE_STA,
             LOG_SERIAL_TEXT("WiFi: mode STA."));
    return;
  }

  if (_mode == WifiMode::Ap) {
    startAp();
    JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_MODE_AP,
             LOG_SERIAL_TEXT("WiFi: mode AP."));
    return;
  }

  // APSTA：先开热点，再并行尝试路由器；热点始终可用。
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);
  if (!startAp()) {
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_AP_FAILED,
                LOG_SERIAL_TEXT("WiFi: APSTA hotpot failed to start."));
  }
  if (_ssid.length() > 0) {
    // APSTA：热点已起，STA 侧同样按「槽 0 优先 + 扫描匹配」的顺序试。
    _candidateCount = 0;
    _candidatePos = 0;
    beginCandidate();
  }
  JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_MODE_APSTA,
           LOG_SERIAL_TEXT("WiFi: mode APSTA."));
}

void WifiCommunication::startSta() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(false);
  _candidateCount = 0;
  _candidatePos = 0;
  if (!beginCandidate()) {
    // 存储读不出来（NVS 异常）：退回出厂默认常量，至少还有一条可试。
    _ssid = WIFI_DEFAULT_STA_SSID;
    _password = WIFI_DEFAULT_STA_PASSWORD;
    WiFi.begin(_ssid.c_str(), _password.c_str());
  }
}

bool WifiCommunication::startAp() {
  if (_mode == WifiMode::Ap) {
    WiFi.persistent(false);
    WiFi.mode(WIFI_AP);
    WiFi.setSleep(false);
  }

  const bool ok = WiFi.softAP(_apSsid.c_str(), _apPassword.c_str(),
                              WIFI_AP_CHANNEL, false, WIFI_AP_MAX_CLIENTS);
  if (!ok) {
    _apActive = false;
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_AP_FAILED,
                LOG_SERIAL_TEXT("WiFi: softAP failed to start."));
    Serial.println("[WIFI] AP 启动失败");
    return false;
  }

  _apActive = true;
  // 热点一起来就连发 3 帧（AP / 兜底 AP 也要能被自动发现），之后转 5 s 周期。
  _discoBurstLeft = WIFI_DISCOVERY_BURST_FRAMES;
  _discoNextMs = millis();
  if (!_serverStarted) {
    _server.begin(WIFI_TCP_PORT);
    _serverStarted = true;
  }
  Serial.printf("[WIFI] AP 已启动 SSID=%s IP=%s TCP=%u\n",
                _apSsid.c_str(),
                WiFi.softAPIP().toString().c_str(),
                static_cast<unsigned>(WIFI_TCP_PORT));
  return true;
}

void WifiCommunication::startFallbackAp() {
  if (_fallbackApActive) {
    return;
  }
  // APSTA：热点起来的同时保留 STA，后台继续按 30 s 重连；
  // 连上后由 handleRouterUp() 关掉热点，回到纯 STA。
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);
  if (!startAp()) {
    // 热点起不来只记日志：退避重连照旧，不影响本地停止逻辑。
    Serial.println("[WIFI] 兜底 AP 启动失败，继续重连 STA");
    return;
  }
  _fallbackApActive = true;
  Serial.printf("[WIFI] 连续 %u 次连不上默认网络，已起兜底 AP SSID=%s IP=%s\n",
                static_cast<unsigned>(_staFailCount), _apSsid.c_str(),
                WiFi.softAPIP().toString().c_str());
  JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_MODE_AP,
              LOG_SERIAL_TEXT("WiFi: fallback AP started; STA retry continues."));
}

void WifiCommunication::stopNetwork() {
  // 模式切换前先把已建立的 TCP 连接清干净，避免留下半开连接。
  closeClient("模式切换");
  _rxLength = 0;
  // UDP 命令口随网络一起关闭，模式切换后由 serveCmdUdp() 重新绑定。
  if (_cmdUdpStarted) {
    _cmdUdp.stop();
    _cmdUdpStarted = false;
  }

  if (_apActive) {
    WiFi.softAPdisconnect(true);
    _apActive = false;
  }
  if (_mode != WifiMode::Ap) {
    WiFi.disconnect(true);
  }
}

void WifiCommunication::update() {
  if (!_started) {
    return;
  }
  const uint32_t nowMs = millis();

  if (_mode == WifiMode::Ap) {
    // AP 模式没有路由器可等：state 恒为 Disconnected，LAN 由热点提供。
    setInternetProbe(false, 0);
    serveCmdUdp();          // 命令主通道先于回程处理
    serveDiscovery(nowMs);  // AP 档同样广播 0x87，App 不必手填 192.168.4.1
    serveLan(nowMs);
    return;
  }

  // STA 或 APSTA：先推进路由器连接状态，再服务 LAN。
  if (WiFi.status() == WL_CONNECTED) {
    handleRouterUp(nowMs);
  } else {
    handleRouterDown(nowMs);
  }
  // 诊断：推进失败后的异步补扫，并在有新的底层断连事件时打印一次（限速 1 s）。
  diagPollAsyncScan(nowMs);
  if (_diagDiscPending &&
      static_cast<uint32_t>(nowMs - _diagLastPrintMs) >= 1000) {
    diagPrintSta("disconnect-event");
  }
  // 命令优先：先收 UDP 8081（历史兼容入口，当前 App 走 TCP 8080），再处理 TCP 回程，避免命令被回程写阻塞。
  serveCmdUdp();
  serveDiscovery(nowMs);
  serveLan(nowMs);
}

void WifiCommunication::handleRouterUp(uint32_t nowMs) {
  // 兜底 AP 只是配网/等待窗口：STA 一连上就关热点，回到纯 STA。
  if (_fallbackApActive) {
    _fallbackApActive = false;
    closeClient("关闭兜底 AP");
    if (_apActive) {
      WiFi.softAPdisconnect(true);
      _apActive = false;
    }
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    // 模式切换会让原来的监听套接字失效：下面按 _serverStarted=false 重新 begin。
    _server.stop();
    _serverStarted = false;
    Serial.println("[WIFI] STA 已连上，关闭兜底 AP");
    JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_MODE_STA,
             LOG_SERIAL_TEXT("WiFi: STA recovered; fallback AP closed."));
  }
  _staFailCount = 0;
  // 连上后清空候选表：再次掉线时按「重新扫描 → 槽 0 优先」从头来，而不是接着失败项往下试。
  _candidateCount = 0;
  _candidatePos = 0;

  if (_state == WifiState::Disconnected) {
    _failure = WifiFailureReason::None;
    _connectStartMs = nowMs;
    setInternetProbe(internetProbeOk(), nowMs);  // 连上后立即探测一次外网
    if (!_serverStarted) {
      _server.begin(WIFI_TCP_PORT);
      _serverStarted = true;
    }
    Serial.printf("[WIFI] 已连路由器 IP=%s RSSI=%d 模式=%s\n",
                  WiFi.localIP().toString().c_str(),
                  static_cast<int>(WiFi.RSSI()),
                  modeName(_mode));
    // 拿到 IP 后连发 3 帧地址广播，之后转 5 s 周期（数据.md §5）。
    _discoBurstLeft = WIFI_DISCOVERY_BURST_FRAMES;
    _discoNextMs = nowMs;
    JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_ROUTER_CONNECTED,
             LOG_SERIAL_TEXT("WiFi: router connected; LAN channel ready."));
  }

  const WifiState next =
      internetProbeOk() ? WifiState::Internet : WifiState::LanOnly;
  setState(next);
  _attemptSettled = false;
}

void WifiCommunication::handleRouterDown(uint32_t nowMs) {
  if (_state != WifiState::Disconnected) {
    closeClient("路由器断开");
    // 断链即停：与动作层 120 ms 自停是两层保护，这里立即清目标。
    CommandMgr.stopAll();
    setState(WifiState::Disconnected);
    setInternetProbe(false, 0);
    _connectStartMs = nowMs;
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_ROUTER_LOST,
                LOG_SERIAL_TEXT("WiFi: router connection lost; LAN channel down."));
  }

  // 失败原因只在变化时记录一次，避免每次重试都刷屏。
  WifiFailureReason reason = _failure;
  switch (WiFi.status()) {
    case WL_NO_SSID_AVAIL:
      reason = WifiFailureReason::SsidNotFound;
      break;
    case WL_CONNECT_FAILED:
      reason = WifiFailureReason::AuthFailed;
      break;
    case WL_CONNECTION_LOST:
      reason = WifiFailureReason::ConnectionLost;
      break;
    default:
      break;
  }
  if (reason != WifiFailureReason::ConnectTimeout &&
      static_cast<uint32_t>(nowMs - _connectStartMs) > WIFI_CONNECT_TIMEOUT_MS) {
    reason = WifiFailureReason::ConnectTimeout;
  }

  if (reason != _failure) {
    _failure = reason;
    switch (reason) {
      case WifiFailureReason::SsidNotFound:
        JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_SSID_NOT_FOUND,
                    LOG_SERIAL_TEXT("WiFi: SSID not found; check 2.4 GHz router and signal."));
        break;
      case WifiFailureReason::AuthFailed:
        JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_AUTH_FAILED,
                    LOG_SERIAL_TEXT("WiFi: authentication failed; check SSID/password."));
        break;
      case WifiFailureReason::ConnectTimeout:
        JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_CONNECT_TIMEOUT,
                    LOG_SERIAL_TEXT("WiFi: connect timeout."));
        break;
      case WifiFailureReason::ConnectionLost:
        JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_ROUTER_LOST,
                    LOG_SERIAL_TEXT("WiFi: connection lost; retrying with backoff."));
        break;
      default:
        break;
    }
    // 诊断：原因码变化时补打一份现场快照（status / RSSI / 最近一次断连 reason / 目标 AP）。
    diagPrintSta("reason-change");
  }

  // 一次连接尝试结算一次：超时才计失败，避免刚 begin 就被判失败。
  if (static_cast<uint32_t>(nowMs - _connectStartMs) > WIFI_CONNECT_TIMEOUT_MS &&
      !_attemptSettled) {
    _attemptSettled = true;
    diagPrintSta("attempt-failed");

    // 2026-11-28：还有候选就立刻换下一条（不再等 30 s）；全部试完才进退避 + 重新扫描。
    if (advanceCandidate()) {
      _attemptSettled = false;
      _connectStartMs = nowMs;
      return;
    }

    if (_staFailCount < 0xFF) {
      ++_staFailCount;
    }
    Serial.printf("[WIFI] 本轮 %u 条候选全部失败（第 %u 轮），%u s 后重新扫描重试\n",
                  static_cast<unsigned>(_candidateCount),
                  static_cast<unsigned>(_staFailCount),
                  static_cast<unsigned>(WIFI_STA_RETRY_INTERVAL_MS / 1000));
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_STA_FAILED,
                LOG_SERIAL_TEXT("WiFi: all saved networks failed; rescan in 30 s."));
    // 诊断：本轮失败定案，另在退避窗口内补扫一次。
    diagRequestAsyncScan(nowMs);
    // 连续失败到阈值才起兜底 AP；AP 期后台仍按同一节奏重连。
    if (_mode == WifiMode::Sta && !_fallbackApActive &&
        _staFailCount >= WIFI_FALLBACK_AP_AFTER_FAILS) {
      startFallbackAp();
    }
    _nextRetryMs = nowMs + WIFI_STA_RETRY_INTERVAL_MS;
  }

  // 退避到点才重试：重新读存储 + 扫描匹配，再从槽 0 开始试。
  if (_attemptSettled && static_cast<int32_t>(nowMs - _nextRetryMs) >= 0) {
    _attemptSettled = false;
    _connectStartMs = nowMs;
    _candidateCount = 0;
    _candidatePos = 0;
    beginCandidate();
  }
}

// ==================== 现场诊断（只读观测，不改连接策略/超时） ====================

const char* WifiCommunication::wifiStatusName(wl_status_t status) {
  switch (status) {
    case WL_IDLE_STATUS:     return "WL_IDLE_STATUS(0)";
    case WL_NO_SSID_AVAIL:   return "WL_NO_SSID_AVAIL(1)";
    case WL_SCAN_COMPLETED:  return "WL_SCAN_COMPLETED(2)";
    case WL_CONNECTED:       return "WL_CONNECTED(3)";
    case WL_CONNECT_FAILED:  return "WL_CONNECT_FAILED(4)";
    case WL_CONNECTION_LOST: return "WL_CONNECTION_LOST(5)";
    case WL_DISCONNECTED:    return "WL_DISCONNECTED(6)";
    case WL_NO_SHIELD:       return "WL_NO_SHIELD(255)";
    default:                 return "WL_UNKNOWN";
  }
}

const char* WifiCommunication::disconnectReasonText(uint8_t reason) {
  switch (reason) {
    case 1:   return "UNSPECIFIED(未指定)";
    case 2:   return "AUTH_EXPIRE(认证过期/需重新认证，常见于AP重启或密码被改)";
    case 3:   return "AUTH_LEAVE(本机主动退出认证)";
    case 4:   return "ASSOC_EXPIRE(关联过期)";
    case 5:   return "ASSOC_TOOMANY(AP关联数已满)";
    case 6:   return "NOT_AUTHED(收到未认证的帧)";
    case 7:   return "NOT_ASSOCED(收到未关联的帧)";
    case 8:   return "ASSOC_LEAVE(本机主动退出关联)";
    case 9:   return "ASSOC_NOT_AUTHED(关联但未认证)";
    case 10:  return "DISASSOC_PWRCAP_BAD(省电能力不匹配)";
    case 11:  return "DISASSOC_SUPCHAN_BAD(信道能力不匹配)";
    case 13:  return "IE_INVALID(管理帧信息元素非法)";
    case 14:  return "MIC_FAILURE(MIC校验失败，通常是密码/加密方式不一致)";
    case 15:  return "4WAY_HANDSHAKE_TIMEOUT(四次握手超时：密码错、加密方式不匹配或信号差)";
    case 16:  return "GROUP_KEY_UPDATE_TIMEOUT(组密钥更新超时)";
    case 17:  return "IE_IN_4WAY_DIFFERS(四次握手中的IE不一致)";
    case 18:  return "GROUP_CIPHER_INVALID(组加密算法非法)";
    case 19:  return "PAIRWISE_CIPHER_INVALID(单播加密算法非法)";
    case 20:  return "AKMP_INVALID(密钥管理算法非法)";
    case 21:  return "UNSUPP_RSN_IE_VERSION(不支持RSN版本)";
    case 22:  return "INVALID_RSN_IE_CAP(RSN能力非法)";
    case 23:  return "802_1X_AUTH_FAILED(802.1X认证失败，企业级WiFi)";
    case 24:  return "CIPHER_SUITE_REJECTED(加密套件被AP拒绝)";
    case 200: return "BEACON_TIMEOUT(收不到信标：信号差/离得远/AP休眠)";
    case 201: return "NO_AP_FOUND(扫描不到该AP：频段/信道/SSID名/隐藏)";
    case 202: return "AUTH_FAIL(认证失败：密码错或加密方式不兼容)";
    case 203: return "ASSOC_FAIL(关联被AP拒绝)";
    case 204: return "HANDSHAKE_TIMEOUT(握手超时：密码错或AP侧超时)";
    case 205: return "CONNECTION_FAIL(连接失败)";
    case 210: return "NO_AP_FOUND_W_COMPATIBLE_SECURITY(只有加密方式不兼容的同名AP)";
    case 211: return "NO_AP_FOUND_IN_AUTHMODE_THRESHOLD(AP加密低于本机最低等级)";
    case 212: return "NO_AP_FOUND_IN_RSSI_THRESHOLD(AP信号低于本机门限)";
    default:  return "UNKNOWN(未收录的reason码)";
  }
}

const char* WifiCommunication::authModeText(uint8_t mode) {
  switch (mode) {
    case WIFI_AUTH_OPEN:            return "OPEN(开放)";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA_PSK";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2_PSK";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2_PSK";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2_ENTERPRISE(企业级)";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3_PSK(仅WPA3)";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3_PSK(混合)";
    case WIFI_AUTH_WAPI_PSK:        return "WAPI_PSK";
    default:                        return "AUTH_UNKNOWN";
  }
}

void WifiCommunication::diagPrintScanReport(int16_t count, const char* tag) {
  const int16_t shown = count > 12 ? 12 : count;
  Serial.printf("[WIFI-DIAG] scan(%s): %d AP(s), show %d\n", tag,
                static_cast<int>(count), static_cast<int>(shown));
  bool found = false;
  for (int16_t i = 0; i < shown; ++i) {
    String ssid;
    uint8_t enc = WIFI_AUTH_OPEN;
    int32_t rssi = 0;
    int32_t channel = 0;
    uint8_t* bssid = nullptr;
    if (!WiFi.getNetworkInfo(static_cast<uint8_t>(i), ssid, enc, rssi, bssid,
                             channel)) {
      continue;
    }
    const bool isTarget = (ssid == _ssid);
    Serial.printf("[WIFI-DIAG]   #%d ssid=\"%s\"%s ch=%d rssi=%d auth=%s",
                  static_cast<int>(i), ssid.c_str(), isTarget ? " (target)" : "",
                  static_cast<int>(channel), static_cast<int>(rssi),
                  authModeText(enc));
    if (bssid != nullptr) {
      Serial.printf(" bssid=%02X:%02X:%02X:%02X:%02X:%02X", bssid[0], bssid[1],
                    bssid[2], bssid[3], bssid[4], bssid[5]);
    }
    Serial.println();
    if (isTarget) {
      found = true;
      _diagTargetSeen = true;
      _diagTargetChannel = static_cast<uint8_t>(channel);
      _diagTargetAuth = enc;
      _diagTargetRssi = static_cast<int8_t>(rssi);
      if (bssid != nullptr) {
        memcpy(_diagTargetBssid, bssid, 6);
      }
    }
  }
  if (!found) {
    _diagTargetSeen = false;
    Serial.printf(
        "[WIFI-DIAG]   target \"%s\" NOT found in 2.4 GHz scan; "
        "check band/channel(12/13)/SSID case/hidden.\n",
        _ssid.c_str());
  }
}

void WifiCommunication::diagRequestAsyncScan(uint32_t nowMs) {
  if (_diagScanWanted) {
    return;
  }
  if (WiFi.scanComplete() == WIFI_SCAN_RUNNING) {
    return;
  }
  WiFi.scanDelete();
  // 异步扫描：放在 30 s 退避窗口里跑，不阻塞 loop、不打断重连。
  const int16_t r = WiFi.scanNetworks(true, true);
  if (r == WIFI_SCAN_RUNNING || r >= 0) {
    _diagScanWanted = true;
    _diagScanStartMs = nowMs;
  } else {
    Serial.printf("[WIFI-DIAG] async scan start failed, code=%d\n",
                  static_cast<int>(r));
  }
}

void WifiCommunication::diagPollAsyncScan(uint32_t nowMs) {
  if (!_diagScanWanted) {
    return;
  }
  const int16_t n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) {
    if (static_cast<uint32_t>(nowMs - _diagScanStartMs) > 8000) {
      _diagScanWanted = false;
      WiFi.scanDelete();
      Serial.println("[WIFI-DIAG] async scan timeout; skipped this attempt.");
    }
    return;
  }
  _diagScanWanted = false;
  if (n < 0) {
    Serial.printf("[WIFI-DIAG] async scan failed, code=%d\n", static_cast<int>(n));
    WiFi.scanDelete();
    return;
  }
  diagPrintScanReport(n, "after-failure");
  WiFi.scanDelete();
}

void WifiCommunication::diagPrintSta(const char* phase) {
  const wl_status_t status = WiFi.status();
  Serial.printf("[WIFI-DIAG] %s: status=%s rssi=%d ip=%s\n", phase,
                wifiStatusName(status), static_cast<int>(WiFi.RSSI()),
                WiFi.localIP().toString().c_str());

  bool pending = false;
  uint8_t reason = 0;
  int8_t eventRssi = 0;
  uint8_t eventSsid[33] = {0};
  uint8_t eventBssid[6] = {0};
  portENTER_CRITICAL(&_diagMux);
  if (_diagDiscPending) {
    pending = true;
    _diagDiscPending = false;
    reason = _diagDiscReason;
    eventRssi = _diagDiscRssi;
    memcpy(eventSsid, _diagDiscSsid, sizeof(eventSsid));
    memcpy(eventBssid, _diagDiscBssid, sizeof(eventBssid));
  }
  portEXIT_CRITICAL(&_diagMux);

  if (pending) {
    Serial.printf(
        "[WIFI-DIAG]   last disconnect event: reason=%u %s, rssi=%d, "
        "ssid=\"%s\", bssid=%02X:%02X:%02X:%02X:%02X:%02X\n",
        static_cast<unsigned>(reason), disconnectReasonText(reason),
        static_cast<int>(eventRssi), reinterpret_cast<const char*>(eventSsid),
        eventBssid[0], eventBssid[1], eventBssid[2], eventBssid[3],
        eventBssid[4], eventBssid[5]);
  }

  if (_diagTargetSeen) {
    Serial.printf(
        "[WIFI-DIAG]   target \"%s\" in last scan: ch=%u auth=%s rssi=%d "
        "bssid=%02X:%02X:%02X:%02X:%02X:%02X\n",
        _ssid.c_str(), static_cast<unsigned>(_diagTargetChannel),
        authModeText(_diagTargetAuth), static_cast<int>(_diagTargetRssi),
        _diagTargetBssid[0], _diagTargetBssid[1], _diagTargetBssid[2],
        _diagTargetBssid[3], _diagTargetBssid[4], _diagTargetBssid[5]);
  } else {
    Serial.printf(
        "[WIFI-DIAG]   target \"%s\" not seen in last scan (or scan not run)\n",
        _ssid.c_str());
  }
  _diagLastPrintMs = millis();
}

void WifiCommunication::serveCmdUdp() {
  if (!isLanReady()) {
    return;
  }
  if (!_cmdUdpStarted) {
    // INADDR_ANY：STA 换 IP、AP 切换都不需要重新绑定。
    if (!_cmdUdp.begin(WIFI_UDP_CMD_PORT)) {
      return;  // 绑定失败下轮再试，不影响 TCP 回程
    }
    _cmdUdpStarted = true;
    Serial.printf("[WIFI] UDP 命令通道就绪 端口=%u\n",
                  static_cast<unsigned>(WIFI_UDP_CMD_PORT));
  }

  // 非阻塞：一次把排队的数据报全部取完，命令优先于回程。
  while (true) {
    const int size = _cmdUdp.parsePacket();
    if (size <= 0) {
      break;
    }
    // 必须先 read 再判长：WiFiUDP 未读走时 parsePacket() 可能反复报告同一包，
    // 直接 continue 会让本循环无法退出（表现为主循环卡死）。
    const int readBytes = _cmdUdp.read(_cmdUdpBuffer, sizeof(_cmdUdpBuffer));
    if (readBytes <= 0) {
      continue;
    }
    if (size > static_cast<int>(WIFI_UDP_MAX_FRAME_BYTES)) {
      continue;  // 超长包一定不是合法 V21 帧，已读走并丢弃
    }
    handleCmdDatagram(_cmdUdpBuffer, static_cast<size_t>(readBytes));
  }

  // DAT_ACK 走回程 TCP 8080，在 serveLan() 的 Dat 队列里统一发出；
  // 待办动作也等回执写出后再执行，见 drainFrames()。
}

void WifiCommunication::serveDiscovery(uint32_t nowMs) {
  // 两种档位都广播：STA 已连发 STA 地址；只有热点（AP / 兜底 AP）时发 192.168.4.1。
  // App 在 AP 档也能自动发现，不必手填 IP（数据.md §5）。
  if (!_cmdUdpStarted) {
    return;  // 与命令通道复用同一个已绑定套接字，不额外占端口
  }
  if (static_cast<int32_t>(nowMs - _discoNextMs) < 0) {
    return;
  }

  // 复用 0x87 DAT_INIT_STATE 原帧：TCP 上报与 UDP 广播同一份 payload（数据.md §1/§5）。
  uint8_t frame[frameBytesOf(DAT_INIT_STATE_LEN)] = {};
  beginFrame(frame, _discoSeq++, DAT_INIT_STATE, DAT_INIT_STATE_LEN);
  if (!buildInitStatePayload(frame + FRAME_HEADER_BYTES)) {
    return;  // 既没连路由器也没开热点，没有可广播的本机地址
  }
  finishFrame(frame, DAT_INIT_STATE_LEN);

  const bool staReady = WiFi.status() == WL_CONNECTED;
  const IPAddress selfIp = staReady ? WiFi.localIP() : WiFi.softAPIP();
  const IPAddress selfMask =
      staReady ? WiFi.subnetMask() : WiFi.softAPSubnetMask();

  // 受限广播与子网广播各发一份：手机热点上单发 255.255.255.255 有时到不了 App。
  // AP 档子网广播即 192.168.4.255。
  const uint32_t ipRaw = static_cast<uint32_t>(selfIp);
  const uint32_t maskRaw = static_cast<uint32_t>(selfMask);
  const uint32_t subnetBcast = ipRaw | ~maskRaw;
  sendDiscoveryFrame(IPAddress(255, 255, 255, 255), frame, sizeof(frame));
  if (maskRaw != 0 && subnetBcast != 0xFFFFFFFFu && subnetBcast != ipRaw) {
    const IPAddress bcast(static_cast<uint8_t>((subnetBcast >> 24) & 0xFF),
                          static_cast<uint8_t>((subnetBcast >> 16) & 0xFF),
                          static_cast<uint8_t>((subnetBcast >> 8) & 0xFF),
                          static_cast<uint8_t>(subnetBcast & 0xFF));
    sendDiscoveryFrame(bcast, frame, sizeof(frame));
  }

  if (_discoBurstLeft > 0) {
    --_discoBurstLeft;
    _discoNextMs = nowMs + WIFI_DISCOVERY_BURST_INTERVAL_MS;
  } else {
    _discoNextMs = nowMs + (_discoStable ? WIFI_DISCOVERY_STABLE_INTERVAL_MS
                                        : WIFI_DISCOVERY_INTERVAL_MS);
  }
}

bool WifiCommunication::buildInitStatePayload(uint8_t* out) const {
  if (out == nullptr) {
    return false;
  }
  const bool staReady = WiFi.status() == WL_CONNECTED;
  if (!staReady && !_apActive) {
    for (uint8_t index = 0; index < DAT_INIT_STATE_LEN; ++index) {
      out[index] = 0;
    }
    return false;
  }
  const bool apIdentity = !staReady;
  const IPAddress selfIp = apIdentity ? WiFi.softAPIP() : WiFi.localIP();
  const uint8_t wifiState = _state == WifiState::Internet
                                ? 2
                                : (_state == WifiState::LanOnly ? 1 : 0);
  out[0] = apIdentity ? 4 : 3;  // stage：3=STA 已拿到 IP；4=热点已起（降级）
  out[1] = apIdentity ? 1 : 0;  // wifiMode：0=STA、1=AP（兜底 AP 也说 1）
  out[2] = wifiState;
  out[3] = PeerLink::peerStage();  // 0=离线、1=在线、2=在线且端点就绪
  uint8_t flags = 0;
  if (_configured) {
    flags |= 0x01;        // bit0 configured
  }
  if (out[3] >= 1) {
    flags |= 0x02;        // bit1 peerOnline
  }
  if (out[3] == 2) {
    flags |= 0x04;        // bit2 videoReady
  }
  if (wifiState == 2) {
    flags |= 0x08;        // bit3 internetOk
  }
  out[4] = flags;
  // payload 的 IPv4 必须是数据包源地址（App 会比对），所以按当前出口填。
  for (uint8_t index = 0; index < 4; ++index) {
    out[5 + index] = selfIp[index];
  }
  return true;
}

void WifiCommunication::setDiscoveryStable(bool stable) {
  if (_discoStable == stable) {
    return;
  }
  _discoStable = stable;
  // 档位切换后立刻重排下一帧，避免在旧档位的长间隔里再等一整个周期。
  _discoNextMs = millis();
  _discoBurstLeft = stable ? 0 : WIFI_DISCOVERY_BURST_FRAMES;
}

void WifiCommunication::sendDiscoveryFrame(const IPAddress& target,
                                           const uint8_t* frame,
                                           size_t length) {
  _cmdUdp.beginPacket(target, WIFI_DISCOVERY_PORT);
  _cmdUdp.write(frame, length);
  _cmdUdp.endPacket();
}

namespace {
/**
 * 取证：收到一帧合法 CMD（CRC 已过）把「TYPE/LEN/PAYLOAD」打到串口，
 * 与 App 侧 `TX TYPE=... PAYLOAD=...` 逐字节对照，用来证明 App 到底发了什么。
 *
 * 2026-11-30 性能优化：操控帧（0xEB/0xEC，20~25 Hz 持续下发）原先每帧都做
 * 完整 hex 拼串 + 两行串口打印。115200 波特下每帧约 10 个字符时间 × 百余字节，
 * 打印本身是阻塞的，20 Hz 下会显著拖慢主循环、把「收帧即执行」的收益吃掉。
 * 现在：
 *   - 流式高频帧：每 500 ms 最多打一行，且只打短格式（TYPE/SEQ/两个载荷字节）；
 *   - 低频命令（握手/查询/配网等）：保持完整取证，不受影响。
 * 逐帧精确取证改由 MotionManager 的 `MOTOR seq=.. rx=..` 文本日志承担
 * （同样 200 ms 变化节流，且走 TCP 无线通道，不占串口）。
 */
void logRxFrame(const char* path, const uint8_t* frame, size_t length) {
  const uint8_t type = frame[2];
  const uint8_t len = frame[3];
  const bool isStreamCmd = (type == JiangLingProtocol::CMD_MOVE ||
                            type == JiangLingProtocol::CMD_GIMBAL_VECTOR);
  static uint32_t s_lastStreamLogMs = 0;
  if (isStreamCmd) {
    const uint32_t nowMs = millis();
    if (static_cast<uint32_t>(nowMs - s_lastStreamLogMs) < 500) {
      return;
    }
    s_lastStreamLogMs = nowMs;
    const uint8_t b0 = len > 0 ? frame[FRAME_HEADER_BYTES] : 0;
    const uint8_t b1 = len > 1 ? frame[FRAME_HEADER_BYTES + 1] : 0;
    Serial.printf("[WIFI][RX-%s] TYPE=0x%02X SEQ=%u PAYLOAD=%02X %02X (stream, throttled)\n",
                  path, type, frame[1], b0, b1);
    return;
  }

  char payloadHex[3 * 80 + 1] = {0};
  char frameHex[3 * 96 + 1] = {0};
  size_t pn = 0;
  const size_t payloadCount = (len < 80) ? len : 80;
  for (size_t i = 0; i < payloadCount && pn + 4 < sizeof(payloadHex); ++i) {
    pn += snprintf(payloadHex + pn, sizeof(payloadHex) - pn, "%02X ",
                   frame[FRAME_HEADER_BYTES + i]);
  }
  size_t fn = 0;
  const size_t frameCount = (length < 96) ? length : 96;
  for (size_t i = 0; i < frameCount && fn + 4 < sizeof(frameHex); ++i) {
    fn += snprintf(frameHex + fn, sizeof(frameHex) - fn, "%02X ", frame[i]);
  }
  Serial.printf("[WIFI][RX-%s] TYPE=0x%02X SEQ=%u LEN=%u PAYLOAD=%sFRAME=%s\n",
                path, type, frame[1], len,
                payloadCount > 0 ? payloadHex : "- ",
                frameHex);
}

/**
 * 上行门槛（V22）：App → 板 只允许三类帧。
 *   CMD    0xC0~0xEF（0xF0~0xFF 是板间私有帧，App 不可见）；
 *   CMD_EXT 0x00（KIND=00 的命令扩展段唯一入口）；
 *   DAT 上行请求 0xB0~0xBF（按子类型分派）。
 * 其余（LOG 段、DAT 下行段、其它 0x01~0x3F）一律丢弃并限速留痕。
 */
bool isInboundAppType(uint8_t type) {
  const Kind kind = kindOf(type);
  if (kind == KIND_CMD) {
    return type <= 0xEF;
  }
  if (type == CMD_EXT) {
    return true;
  }
  return kind == KIND_DAT && type >= 0xB0 && type <= 0xBF;
}

bool isInboundDatRequest(uint8_t type) {
  return kindOf(type) == KIND_DAT && type >= 0xB0 && type <= 0xBF;
}
}  // namespace

void WifiCommunication::handleCmdDatagram(const uint8_t* data, size_t length) {
  // 一包一帧：长度必须等于 5 + LEN，短包/粘包都整包丢弃，不跨包拼接。
  if (data == nullptr || length < FRAME_HEADER_BYTES + 1) {
    return;
  }
  if (data[0] != FRAME_HEAD) {
    return;
  }
  const uint8_t type = data[2];
  const uint8_t payloadLength = data[3];
  if (!payloadLengthValid(type, payloadLength)) {
    return;
  }
  if (length != frameBytesOf(payloadLength)) {
    return;
  }
  if (crc8(data, length - 1) != data[length - 1]) {
    return;
  }
  if (!isInboundAppType(type)) {
    // 方向非法（LOG 段、DAT 下行段、板间私有帧）：整帧丢弃，限速留痕不静默吞。
    if (rxDropLogAllowed(type)) {
      JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_RX_DROPPED,
              LOG_SERIAL_TEXT("WiFi: frame dropped; direction not allowed for App."));
    }
    return;
  }
  if (isInboundDatRequest(type)) {
    // 上行 DAT 请求（0xB0~0xBF）：按子类型分派，当前没有登记任何子类型。
    if (rxDropLogAllowed(type)) {
      JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_RX_DROPPED,
              LOG_SERIAL_TEXT("WiFi: DAT request subtype not registered."));
    }
    return;
  }
  // 唯一解析入口：会话门禁、去重、参数范围、DAT_ACK 回执都在 Cmd 内。
  logRxFrame("UDP", data, length);
  Cmd.add(data[1], type, data + FRAME_HEADER_BYTES, payloadLength);}

void WifiCommunication::serveLan(uint32_t nowMs) {
  if (!isLanReady()) {
    return;
  }

  // 运行期只有 WiFi 一条链路：命令/ACK/日志/遥测同进同出，不需要通道让路。
  acceptClient();
  if (!_client.connected()) {
    return;
  }

  // 读 socket：一次最多 64 B，循环到 available() 为空，不等待。
  uint8_t chunk[RX_CHUNK_BYTES];
  while (_client.available()) {
    const size_t readBytes = _client.read(chunk, sizeof(chunk));
    if (readBytes == 0) {
      break;
    }
    processRxData(chunk, readBytes);
  }

  if (!_client.connected() && !_client.available()) {
    closeClient("TCP 客户端断开");
    return;
  }

  drainFrames(nowMs);
}

void WifiCommunication::acceptClient() {
  if (_client.connected()) {
    return;
  }
  WiFiClient incoming = _server.accept();
  if (!incoming) {
    return;
  }
  _client = incoming;
  _client.setNoDelay(true);
  _rxLength = 0;
  _lastRxAtMs = millis();
  // 会话（是否已握手）在本次上电内持久，不再随 TCP 重连清零：
  // 初始化命令只在手机首次连接时发一次，重连不重发（总览.md §2.6）。
  // 仍清掉上一条链路残留的待发回执与去重表，避免新客户端收到旧 SEQ 的 DAT_ACK，
  // 也避免 App 重启后 SEQ 从 1 开始撞上旧去重记录。
  Cmd.clear();
  // 新 App 会话：稳定数据推送进入广播期（数据.md §3.6），
  // 事件型 DAT（0x88 副板地址 / 0x8B 设备码）在本会话内重推一次。
  CommandMgr.onClientAttached();
  setDiscoveryStable(false);
  Serial.printf("[WIFI] TCP 客户端接入：%s\n",
                _client.remoteIP().toString().c_str());
  JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_TCP_CLIENT_CONNECTED,
           LOG_SERIAL_TEXT("WiFi: LAN TCP client connected."));
}

void WifiCommunication::closeClient(const char* reason) {
  if (!_client.connected() && _rxLength == 0) {
    return;
  }
  _client.stop();
  _rxLength = 0;
  // 运行期只有 WiFi 一条会话：断开清待发数据，但保留「已握手」状态（会话在本次上电内持久）。
  Cmd.clear();
  // DAT 现在不受握手门禁限制，必须清残留，避免旧连接排队的帧发到新客户端。
  Dat.clear();
  // 断链即停：回程一断立即清目标，不等 120 ms 动作自停。
  CommandMgr.stopAll();
  // 回放广播回到 5 s 档：App 可能重启，需要尽快重新发现地址（数据.md §3.6）。
  setDiscoveryStable(false);
  Serial.printf("[WIFI] TCP 客户端关闭：%s\n", reason != nullptr ? reason : "");
  JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_TCP_CLIENT_DISCONNECTED,
           LOG_SERIAL_TEXT("WiFi: LAN TCP client disconnected."));
}

void WifiCommunication::processRxData(const uint8_t* data, size_t length) {
  if (length == 0) {
    return;
  }
  if (length > RX_BUFFER_BYTES || _rxLength + length > RX_BUFFER_BYTES) {
    // 超长写入多半是链路错位：直接断开，让下一次连接从干净状态开始。
    JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_RX_OVERFLOW,
                LOG_SERIAL_TEXT("WiFi: RX buffer overflow; closing TCP client."));
    closeClient("RX 缓冲溢出");
    return;
  }
  std::memcpy(_rxBuffer + _rxLength, data, length);
  _rxLength = static_cast<uint16_t>(_rxLength + length);
  _lastRxAtMs = millis();
  parseRxBuffer();
}

void WifiCommunication::parseRxBuffer() {
  while (_rxLength > 0) {
    // 只处理方向合法的上行帧；LOG / DAT 下行 / 板间私有帧收到一律丢弃并限速留痕。
    if (_rxBuffer[0] != FRAME_HEAD) {
      dropRx(1);
      continue;
    }
    if (_rxLength < FRAME_HEADER_BYTES) {
      break;  // 还没收到 LEN，无法定界
    }
    const uint8_t type = _rxBuffer[2];
    const uint8_t payloadLength = _rxBuffer[3];
    if (!payloadLengthValid(type, payloadLength)) {
      // TYPE 未知或 LEN 与 TYPE 允许范围不符：丢头重扫，并记一次错误日志。
      JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_LEN_INVALID,
                  LOG_SERIAL_TEXT("WiFi: frame dropped; TYPE/LEN mismatch."));
      dropRx(1);
      continue;
    }
    const size_t frameLength = frameBytesOf(payloadLength);
    if (_rxLength < frameLength) {
      break;  // 等剩余字节，超时由末尾兜底清缓冲
    }
    if (crc8(_rxBuffer, frameLength - 1) != _rxBuffer[frameLength - 1]) {
      dropRx(1);
      continue;
    }

    if (!isInboundAppType(type)) {
      if (rxDropLogAllowed(type)) {
        JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_RX_DROPPED,
                LOG_SERIAL_TEXT("WiFi: frame dropped; direction not allowed for App."));
      }
      dropRx(static_cast<uint16_t>(frameLength));
      continue;
    }
    if (isInboundDatRequest(type)) {
      // 上行 DAT 请求（0xB0~0xBF）：按子类型分派，当前没有登记任何子类型。
      if (rxDropLogAllowed(type)) {
        JL_LOGW(LOG_MOD_SYSTEM, WIFI_LOG_RX_DROPPED,
                LOG_SERIAL_TEXT("WiFi: DAT request subtype not registered."));
      }
      dropRx(static_cast<uint16_t>(frameLength));
      continue;
    }

    logRxFrame("TCP", _rxBuffer, frameLength);
    // 协议层校验（SEQ=0、会话门禁、去重、参数范围）都在 Cmd 内完成。
    Cmd.add(_rxBuffer[1], type, _rxBuffer + FRAME_HEADER_BYTES, payloadLength);
    dropRx(static_cast<uint16_t>(frameLength));
  }

  if (_rxLength > 0 &&
      static_cast<uint32_t>(millis() - _lastRxAtMs) > PARTIAL_FRAME_TIMEOUT_MS) {
    // 半截帧超时：丢弃缓冲重新同步，防止一次错位把后续帧全带偏。
    _rxLength = 0;
  }
}

bool WifiCommunication::rxDropLogAllowed(uint8_t type) {
  // 同一 TYPE 1 秒最多一条 W 日志；丢弃总数另计，保证不静默吞帧也不刷屏。
  ++_rxDropTotal;
  const uint32_t nowMs = millis();
  if (_rxDropLastType == type &&
      static_cast<uint32_t>(nowMs - _rxDropLastAtMs) < 1000) {
    return false;
  }
  _rxDropLastType = type;
  _rxDropLastAtMs = nowMs;
  return true;
}

void WifiCommunication::drainFrames(uint32_t nowMs) {
  // DAT 不再依赖握手：0x86 兼作回程心跳，客户端一连上就要发（App 9 s 断链判定）。
  // LOG 仍只在会话就绪后推送，避免未握手时刷屏。

  // DAT 先于 LOG：两者同走 TCP 8080，遥测优先占发送缓冲；DAT_ACK 也在这条队列里。
  uint8_t frame[DAT_FRAME_MAX_BYTES];
  uint8_t length = 0;
  while (Dat.get(frame, length)) {
    _client.write(frame, length);
  }

  // 握手成功后补一轮 DAT_INFO；必须等上面的 DAT_ACK 写出后再补，保证先后顺序。
  if (Cmd.consumeInfoRound()) {
    OneShotData.sendInfoRound();
    while (Dat.get(frame, length)) {
      _client.write(frame, length);
    }
  }

  // 回执已写出，再执行「先回复再动作」的待办（测试音 / 录音 / 换网）。
  if (Cmd.consumeApplyPending()) {
    CommandMgr.applyPendingActions();
  }

  if (!Cmd.isSessionReady()) {
    return;
  }

  // LOG 限速：一帧 20 ms，避免把 TCP 写缓冲瞬间灌满；通道开关只在 Log.h 定义。
  if (Log.channelEnabled(LOG_CHANNEL_FRAME) &&
      static_cast<uint32_t>(nowMs - _lastLogSentAtMs) >=
          FRAME_SEND_INTERVAL_MS) {
    uint8_t logFrame[LOG_FRAME_MAX_BYTES];
    uint8_t logLength = 0;
    if (Log.get(logFrame, logLength)) {
      _client.write(logFrame, logLength);
      _lastLogSentAtMs = nowMs;
    }
  }
}

void WifiCommunication::dropRx(uint16_t count) {
  if (count >= _rxLength) {
    _rxLength = 0;
    return;
  }
  std::memmove(_rxBuffer, _rxBuffer + count, _rxLength - count);
  _rxLength = static_cast<uint16_t>(_rxLength - count);
}

void WifiCommunication::probeTask(void* arg) {
  WifiCommunication* self = static_cast<WifiCommunication*>(arg);
  while (true) {
    if (WiFi.status() == WL_CONNECTED) {
      const uint32_t nowMs = millis();
      if (static_cast<int32_t>(nowMs - self->probeNextMs()) >= 0) {
        IPAddress resolved;
        const bool ok = WiFi.hostByName(PROBE_HOST, resolved) == 1;
        // 结果与下次探测时间一起写，读写都在临界区内，避免跨核看到半更新状态。
        self->setInternetProbe(ok, millis() + WIFI_PROBE_INTERVAL_MS);
      }
    } else {
      self->setInternetProbe(false, 0);
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

bool WifiCommunication::internetProbeOk() const {
  portENTER_CRITICAL(&_probeMux);
  const bool ok = _internetOk;
  portEXIT_CRITICAL(&_probeMux);
  return ok;
}

uint32_t WifiCommunication::probeNextMs() const {
  portENTER_CRITICAL(&_probeMux);
  const uint32_t nextMs = _nextProbeMs;
  portEXIT_CRITICAL(&_probeMux);
  return nextMs;
}

void WifiCommunication::setInternetProbe(bool ok, uint32_t nextMs) {
  portENTER_CRITICAL(&_probeMux);
  _internetOk = ok;
  _nextProbeMs = nextMs;
  portEXIT_CRITICAL(&_probeMux);
}

void WifiCommunication::setState(WifiState next) {
  if (next == _state) {
    return;
  }
  _state = next;

  if (next == WifiState::Internet) {
    Serial.printf("[WIFI] 外网探测成功 IP=%s\n", WiFi.localIP().toString().c_str());
    JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_INTERNET_OK,
             LOG_SERIAL_TEXT("WiFi: internet probe OK."));
  } else if (next == WifiState::LanOnly) {
    // 只在从「有外网」降级时记录一次，避免每次探测失败都打日志。
    JL_LOGI(LOG_MOD_SYSTEM, WIFI_LOG_INTERNET_LOST,
             LOG_SERIAL_TEXT("WiFi: router connected but internet unavailable."));
  }

  if (_callback != nullptr) {
    _callback(_state, _callbackContext);
  }
}

WifiMode WifiCommunication::mode() const {
  return _mode;
}

WifiState WifiCommunication::state() const {
  return _state;
}

WifiFailureReason WifiCommunication::failureReason() const {
  return _failure;
}

bool WifiCommunication::isLanReady() const {
  return _apActive || _state == WifiState::LanOnly ||
         _state == WifiState::Internet;
}

bool WifiCommunication::hasInternet() const {
  return _state == WifiState::Internet;
}

String WifiCommunication::localIp() const {
  if (_mode == WifiMode::Ap || (_apActive && _state == WifiState::Disconnected)) {
    return WiFi.softAPIP().toString();
  }
  return WiFi.localIP().toString();
}

String WifiCommunication::macAddress() const {
  return WiFi.macAddress();
}

bool WifiCommunication::macBytes(uint8_t out[6]) const {
  if (out == nullptr) {
    return false;
  }
  return WiFi.macAddress(out) != nullptr;
}

bool WifiCommunication::localIpBytes(uint8_t out[4]) const {
  if (out == nullptr) {
    return false;
  }
  const IPAddress ip =
      (_mode == WifiMode::Ap || (_apActive && _state == WifiState::Disconnected))
          ? WiFi.softAPIP()
          : WiFi.localIP();
  const bool valid = static_cast<uint32_t>(ip) != 0;
  for (uint8_t index = 0; index < 4; ++index) {
    out[index] = valid ? ip[index] : 0;
  }
  return valid;
}

int32_t WifiCommunication::rssi() const {
  return WiFi.RSSI();
}

bool WifiCommunication::hasTcpClient() const {
  return _client.connected();
}

void WifiCommunication::setStateCallback(StateCallback callback,
                                         void* context) {
  _callback = callback;
  _callbackContext = context;
}

const char* WifiCommunication::modeName(WifiMode mode) {
  switch (mode) {
    case WifiMode::Sta: return "STA";
    case WifiMode::Ap: return "AP";
    case WifiMode::ApSta: return "APSTA";
    default: return "未知";
  }
}

const char* WifiCommunication::stateName(WifiState state) {
  switch (state) {
    case WifiState::Disconnected: return "未连路由器";
    case WifiState::LanOnly: return "已连路由器（无外网）";
    case WifiState::Internet: return "已连路由器（有外网）";
    default: return "未知";
  }
}

const char* WifiCommunication::failureName(WifiFailureReason reason) {
  switch (reason) {
    case WifiFailureReason::None: return "无";
    case WifiFailureReason::NotConfigured: return "未配置 SSID/密码";
    case WifiFailureReason::SsidNotFound: return "找不到 SSID";
    case WifiFailureReason::AuthFailed: return "密码或加密方式不对";
    case WifiFailureReason::ConnectTimeout: return "连接超时";
    case WifiFailureReason::ConnectionLost: return "连接中断";
    default: return "未知";
  }
}

WifiCommunication Wifi;
