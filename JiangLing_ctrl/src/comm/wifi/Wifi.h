/*
 * ============================================================
 * main/wife/Wifi.h —— WiFi 连接与局域网通道（仅近程，不做公网）
 * ============================================================
 * 【职责】
 *   1. WiFi 连接的唯一管理者：begin()、模式切换、状态查询、断线处理、事件回调；
 *   2. 三种接入模式：
 *        STA     —— 连路由器；连上后局域网易用，有外网时 AI 通道可用；
 *        AP      —— 板子自建热点（192.168.4.1），无路由器/无外网也能用 TCP 8080；
 *        APSTA   —— 同时开热点并连路由器；连不上路由器时手机仍可直连热点；
 *   3. 对外只暴露两种「可用性」+ 当前模式：
 *        - 连上路由器（LAN 可用，不需要外网）
 *        - 有外网（AI 云端 OTA/WSS 才需要）
 *      局域网通道门禁 = 已连路由器 **或** AP 已开启；
 *   4. 局域网通道：**TCP 8080 一条长连接收发 CMD / CMD_EXT 与 DAT_ACK / LOG / DAT**（运行期唯一通路；UDP 8081 为历史兼容入口，当前 App 不使用）；
 *      命令交给 Cmd::add()，由 CommandManager 执行（初始化命令也在这一条路径上）。
 *      发方向从 Cmd / Dat / Log 的 get() 取完整帧直接写 socket，本类不组帧、不算 CRC。
 *
 * 【为什么命令走 UDP】
 *   TCP 队头阻塞会让操控一顿一顿；UDP 丢帧不补，下一帧自然接上。
 *   UDP 数据报一包一帧，报文长度 ≠ 5 + LEN 即整包丢弃，不跨包拼接。
 *   回程仍是 TCP 8080，不与操控抢同一条队头。
 *
 * 【回落规则】
 *   2026-11-28 起（**推翻此前「WiFi 只认常量、不读写 NVS」的决定**）：
 *   上电读 NVS 里保存的 WiFi 列表（最多 10 条，槽 0 = 出厂默认 jianglingApp / 31957172，不可删除），
 *   扫描一次后与存储匹配，**优先连槽 0**，再按槽序依次尝试其余匹配项；
 *   单条尝试仍 20 s 超时，一条失败立刻换下一条，全部试完才进 30 s 退避并重新扫描；
 *   连续 3 轮全部失败才起兜底 AP（192.168.4.1）；AP 期间后台继续按同一节奏重试，
 *   STA 一连上就关 AP（总览 §2.2）。
 *   AP / APSTA 仅作兜底：App 已不能主动换网（0xC4/0xC8 已废弃），
 *   只有「候选网络连续多轮全失败」时才会自动起 AP。
 *
 * 【唯一通道】
 *   蓝牙已于 2026-11-11 整体移除：配网、运行期命令、DAT_ACK/LOG/DAT 全部走 WiFi，
 *   不存在第二条通道，也不存在通道让路或仲裁。
 *   任一条链路断开都立即停车（与动作层 120 ms 自停是两层保护）。
 *
 * 【与 AiLink 的关系】
 *   AiLink 不再自己调 WiFi.begin()，只向本类询问 hasInternet()；
 *   STA 连接、重连、外网探测全部由本类完成，AiLink 只做 OTA + WSS。
 *
 * 【不做的事】
 *   不做 WSS/443、不做公网穿透、不做鉴权令牌；
 *   不做配网界面。凭据存储口径见下方「WiFi 存储」：2026-11-28 起写 NVS（10 槽）；
 *   配网（0xC4~0xC9）整组废弃，换网不再由 App 触发，只靠扫描匹配自动重连。
 *
 * 【WiFi 存储（2026-11-28）】
 *   此前（2026-11-27 之前的一轮）明确要求「WiFi 只认编译期常量、不读写 NVS」，
 *   本轮按新需求推翻：板子要记住 App 添加的多个网络，掉线后自己换着试。
 *   NVS 命名空间 "wifi"：键 n = 条数，s0~s9 = SSID，p0~p9 = 密码；
 *   槽 0 固定为出厂默认（jianglingApp / 31957172），首启自动写入，App 不可删除。
 *   运行期连接用的仍是 RAM 里的 _ssid/_password，NVS 只在增删和上电读取时访问。
 * ============================================================
 */
#ifndef WIFI_LINK_H
#define WIFI_LINK_H

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>

#include "../../config/Protocol.h"

// 局域网命令通道端口（TCP，收 DAT_ACK/LOG/DAT 回程 + 历史 CMD 入口）。
constexpr uint16_t WIFI_TCP_PORT = 8080;
// 命令主通道端口（UDP，一包一帧收 CMD）；语音占 8888，互不冲突。
constexpr uint16_t WIFI_UDP_CMD_PORT = 8081;
// 局域网 IP 广播发现端口（UDP 广播，复用 0x87 原帧）；App 监听同一端口，见《数据.md》§5。
constexpr uint16_t WIFI_DISCOVERY_PORT = 8082;
// 连上后连发 3 帧（间隔 200 ms），之后每 5 s 一帧；间隔只是实现常量，协议不约束。
// 稳定期（数据.md §3.6）降为 30 s：TCP 在连时 App 不再依赖广播找地址。
constexpr uint8_t WIFI_DISCOVERY_BURST_FRAMES = 3;
constexpr uint32_t WIFI_DISCOVERY_BURST_INTERVAL_MS = 200;
constexpr uint32_t WIFI_DISCOVERY_INTERVAL_MS = 5000;
constexpr uint32_t WIFI_DISCOVERY_STABLE_INTERVAL_MS = 30000;
// UDP 单包上限 = 最长 V21 帧（5 + 255）。
constexpr size_t WIFI_UDP_MAX_FRAME_BYTES = 260;
// 每次 STA 连接尝试的最长等待（毫秒）；超时进 30 s 退避重连。
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 20000;
// STA 失败后的固定重试间隔：每 30 s 一次，不做指数退避。
constexpr uint32_t WIFI_STA_RETRY_INTERVAL_MS = 30000;
// 连续失败多少次才起兜底 AP（≈2 min：20 s 尝试 + 30 s 退避 ×3）；不要一失败就跳 AP。
constexpr uint8_t WIFI_FALLBACK_AP_AFTER_FAILS = 3;
// 外网探测间隔（毫秒）。探测在独立任务里做，绝不阻塞 loop()。
constexpr uint32_t WIFI_PROBE_INTERVAL_MS = 60000;

// 配置类事件码：模块仍用 LOG_MOD_SYSTEM，param 接在 0x20 码段之后，不新增 TYPE。
// 本方案不做网络凭据持久化：0x32 只表示「配置已应用到 RAM」，0x34 保留不用。
constexpr uint8_t WIFI_LOG_CONFIG_APPLIED =
    JiangLingProtocol::LOG_PARAM_NUM_BASE + 18;
constexpr uint8_t WIFI_LOG_STORAGE_UNUSED =
    JiangLingProtocol::LOG_PARAM_NUM_BASE + 20;
// WIFI_LOG_CONFIG_INVALID(0x33) / WIFI_LOG_LEN_INVALID(0x35) 定义在 Protocol.h，供 Cmd.cpp 共用。
// 0x25：一次 STA 连接尝试超时（配网提交后 20 s 未拿到 IP 也用它）。
constexpr uint8_t WIFI_LOG_CONNECT_TIMEOUT =
    JiangLingProtocol::LOG_PARAM_NUM_BASE + 5;

// 接入模式：STA 连路由器 / AP 自建热点 / APSTA 两者并存。
enum class WifiMode : uint8_t {
  Sta = 0,
  Ap = 1,
  ApSta = 2
};

// 三态（与模式正交）：未连路由器 / 已连路由器但无外网 / 已连路由器且有外网。
// AP 模式下没有路由器，state 恒为 Disconnected，但 isLanReady() 仍为 true。
enum class WifiState : uint8_t {
  Disconnected = 0,
  LanOnly = 1,
  Internet = 2
};

// 连接失败原因；由本类统一识别，AiLink 不重复打印。
enum class WifiFailureReason : uint8_t {
  None = 0,
  NotConfigured,
  SsidNotFound,
  AuthFailed,
  ConnectTimeout,
  ConnectionLost
};

class WifiCommunication {
  public:
    // 状态变化回调：连接、断线、外网有无变化都会回调一次（同一状态不重复回调）。
    using StateCallback = void (*)(WifiState state, void* context);

    WifiCommunication();

    // 启动：上电默认 STA。先读 NVS 里的 WiFi 存储（首启写入出厂默认），
    // 之后按「扫描匹配 + 槽 0 优先」的顺序连；传入的 ssid/password 只覆盖本次 RAM（调用方传 nullptr）。
    bool begin(const char* ssid, const char* password);

    // ---- 配网已废弃（2026-11-28）----
    // 0xC4/0xC5/0xC6/0xC8/0xC9（暂存模式 + RAM 写凭据 + 提交换网 + 查询初始化）整组废弃：
    // 凭据只由 0xCF（添加）/0xD5（删除）直接读写 NVS，板子自己按扫描匹配顺序重连；
    // 因此这里不再有 stageXxx()/commitInit()，本类只保留 factoryReset()（0xCA）。
    // 0xCA：清空存储里的非默认网络（只保留出厂默认槽 0），随后由调用方重启。
    void factoryReset();

    // ---- WiFi 存储（NVS，2026-11-28）：App 三个命令的落地接口 ----
    // 已保存条数（1~WIFI_STORE_SLOTS）；槽 0 恒为出厂默认，读失败也至少报 1 条。
    uint8_t storedCount() const;
    // 读某槽；返回 false = 槽号越界或该槽没有效凭据（ssid 为空）。
    bool storedAt(uint8_t index, String& ssid, String& password) const;
    // 0xCF：按凭据 PAYLOAD 写入存储，同 SSID 覆盖密码。返回 false = 凭据非法或存储已满。
    bool storeAddFromPayload(const uint8_t* payload, uint8_t length, uint8_t* outIndex);
    // 0xD5：删除某槽；槽 0 拒绝（返回 false 且不动存储）。删除后后面的槽前移，保持连续。
    bool storeRemove(uint8_t index);
    // 当前 RAM 里正在用的 SSID 是否就是这条（DAT_WIFI_LIST.flags.bit1）。
    bool isCurrentSsid(const String& ssid) const;

    // 主循环调用：推进 STA 重连/回落、维护三态、收发 TCP 8080 帧；全程非阻塞。
    void update();

    WifiMode mode() const;
    WifiState state() const;
    WifiFailureReason failureReason() const;

    // 局域网通道门禁：已连路由器（LanOnly/Internet）或 AP 热点已开启。
    bool isLanReady() const;
    // AI 云端门禁：必须同时满足「连上路由器」与「外网探测成功」。
    bool hasInternet() const;

    // 给日志/诊断用的只读信息（AP 模式下 localIp 返回 192.168.4.1）。
    String localIp() const;
    String macAddress() const;
    // STA MAC 拆成 6 字节（DAT_DEVICE_ID 设备码用）；读取失败返回 false 并填 0。
    bool macBytes(uint8_t out[6]) const;
    int32_t rssi() const;
    // 当前出口 IPv4 拆成 4 字节（DAT_WIFI_STATUS 用）；无地址时返回 false 并填 0。
    bool localIpBytes(uint8_t out[4]) const;

    // 当前是否有局域网 TCP 客户端；运行期 DAT/LOG 只在回程在线时排队。
    bool hasTcpClient() const;

    // 0x87 DAT_INIT_STATE 的 9 B payload（TCP 上报与 UDP 广播共用同一份，数据.md §1/§5）。
    // 返回 false 表示当前既没连路由器也没开热点，没有可上报的地址。
    bool buildInitStatePayload(uint8_t out[JiangLingProtocol::DAT_INIT_STATE_LEN]) const;

    // 稳定数据推送开关（数据.md §3.6）：进入稳定期后 UDP 8082 广播由 5 s 降为 30 s。
    void setDiscoveryStable(bool stable);

    // 外网探测结果：probeTask 在另一个核写，这里统一走临界区读写。
    bool internetProbeOk() const;
    uint32_t probeNextMs() const;
    void setInternetProbe(bool ok, uint32_t nextMs);

    void setStateCallback(StateCallback callback, void* context);

    static const char* modeName(WifiMode mode);
    static const char* stateName(WifiState state);
    static const char* failureName(WifiFailureReason reason);

  private:
    static constexpr size_t RX_BUFFER_BYTES = 320;  // ≥ 最长帧 260 B
    static constexpr size_t RX_CHUNK_BYTES = 64;
    static constexpr uint32_t PARTIAL_FRAME_TIMEOUT_MS = 100;
    static constexpr uint32_t FRAME_SEND_INTERVAL_MS = 20;
    static constexpr char PROBE_HOST[] = "api.tenclass.net";

    static void probeTask(void* arg);
    void applyMode(WifiMode next);
    void startSta();

    // ---- WiFi 存储与多候选连接（2026-11-28）----
    // 首启（或存储被清）时把出厂默认写进槽 0，保证「默认那条」永远存在、永远可连。
    void storeEnsureDefault();
    // 读存储 + 扫一次（仅断网时调用）→ 生成候选槽序：槽 0 优先，其余按槽序；
    // 扫描失败或一条都没匹配上时，退回按存储顺序全试（隐藏 SSID 也能连）。
    void refreshCandidates();
    // 按 _candidatePos 起一次连接尝试；候选用完会先 refreshCandidates()。
    bool beginCandidate();
    // 换下一个候选：还有就立刻试，没有就让调用方进退避并重新扫描。
    bool advanceCandidate();

    bool startAp();
    // 连续失败达阈值后起兜底 AP（APSTA：保留 STA 后台重连），STA 连上后由 update 关闭。
    void startFallbackAp();
    void stopNetwork();
    void setState(WifiState next);
    void handleRouterUp(uint32_t nowMs);
    void handleRouterDown(uint32_t nowMs);

    // ---- 现场诊断（2026-11-26）：只读观测，不改连接策略、不改任何超时值 ----
    // 上电首次扫描 + 匹配在 refreshCandidates() 里做（首次会打印附近热点名/信道/RSSI/加密）。
    // 一次连接尝试失败后，在 30 s 退避窗口内异步补扫（不阻塞 loop，不干扰正在进行的连接）。
    void diagRequestAsyncScan(uint32_t nowMs);
    void diagPollAsyncScan(uint32_t nowMs);
    void diagPrintScanReport(int16_t count, const char* tag);
    // 打印 WiFi.status()、底层断连 reason 码（翻成人话）、RSSI、目标 SSID 的 BSSID/信道/加密。
    void diagPrintSta(const char* phase);
    static const char* wifiStatusName(wl_status_t status);
    static const char* disconnectReasonText(uint8_t reason);
    static const char* authModeText(uint8_t mode);

    void serveLan(uint32_t nowMs);
    // UDP 8081 历史兼容入口：非阻塞轮询，收到完整单帧就交给 Cmd::add()。
    void serveCmdUdp();
    // UDP 8082 广播：STA 拿到 IP 后播报本机地址（复用 0x87 帧），解决 App 首连拿不到 IP 的死锁。
    void serveDiscovery(uint32_t nowMs);
    void sendDiscoveryFrame(const IPAddress& target, const uint8_t* frame,
                            size_t length);
    void handleCmdDatagram(const uint8_t* data, size_t length);
    void acceptClient();
    void closeClient(const char* reason);
    void processRxData(const uint8_t* data, size_t length);
    void parseRxBuffer();
    void drainFrames(uint32_t nowMs);
    void dropRx(uint16_t count);
    // 接收帧被丢弃时的限速判定：同一 TYPE 1 秒最多一条 W 日志，总数另计。
    bool rxDropLogAllowed(uint8_t type);

    // 运行期配置：只存 RAM，不写任何持久化存储；上电用编译期默认凭据。
    void applyDefaults(const char* defaultSsid, const char* defaultPassword);
    static bool splitCredentials(const uint8_t* payload, uint8_t length,
                                 String& ssid, String& password);

    WifiMode _mode;
    WifiState _state;
    WifiFailureReason _failure;
    bool _started;
    bool _apActive;
    String _ssid;
    String _password;
    String _apSsid;
    String _apPassword;

    // WiFi 存储候选（2026-11-28）：_candidateSlots 里是按优先级排好的槽号。
    uint8_t _candidateSlots[JiangLingProtocol::WIFI_STORE_SLOTS];
    uint8_t _candidateCount;
    uint8_t _candidatePos;

    // 连接与重连节奏
    uint32_t _connectStartMs;
    uint32_t _nextRetryMs;
    uint8_t _staFailCount;      // 连续失败次数；≥ WIFI_FALLBACK_AP_AFTER_FAILS 起兜底 AP
    bool _fallbackApActive;     // 兜底 AP 是否由失败路径拉起（成功后自动关）
    bool _attemptSettled;  // 本次连接尝试是否已结算（超时记一次 0x31）

    // 外网探测：probeTask 写，update() 读；读写都走 _probeMux。
    volatile bool _internetOk;
    volatile uint32_t _nextProbeMs;
    mutable portMUX_TYPE _probeMux = portMUX_INITIALIZER_UNLOCKED;

    // 局域网 TCP 通道
    WiFiServer _server;
    // mutable：hasTcpClient() 是 const 查询，但 WiFiClient::connected() 不是 const。
    mutable WiFiClient _client;
    bool _serverStarted;
    // 局域网 UDP 命令通道（8081）：只收 App→板 的 CMD / CMD_EXT，一包一帧。
    WiFiUDP _cmdUdp;
    bool _cmdUdpStarted;
    uint8_t _cmdUdpBuffer[WIFI_UDP_MAX_FRAME_BYTES];

    // 局域网 IP 广播发现（8082，复用 0x87）：连上先连发 3 帧，之后 5 s 一帧；
    // 稳定期（数据.md §3.6）降为 30 s，TCP 断开立即回 5 s。
    uint32_t _discoNextMs;
    uint8_t _discoBurstLeft;
    uint8_t _discoSeq;      // 广播独立 SEQ 计数器，与 Data::_nextSeq 不共用
    bool _discoStable;      // true = 稳定期，广播降到 30 s
    bool _configured;       // 0x87.flags.bit0：2026-11-28 配网废弃后恒为 false（App 不再下发凭据）
    uint8_t _rxBuffer[RX_BUFFER_BYTES];
    uint16_t _rxLength;
    uint32_t _lastRxAtMs;
    uint32_t _lastLogSentAtMs;
    // 接收丢弃限速：同一 TYPE 1 秒最多一条 W，_rxDropTotal 记录累计丢弃数。
    uint8_t _rxDropLastType;
    uint32_t _rxDropLastAtMs;
    uint32_t _rxDropTotal;

    // ---- 现场诊断状态（与连接策略无关） ----
    mutable portMUX_TYPE _diagMux = portMUX_INITIALIZER_UNLOCKED;
    bool _diagBootScanDone = false;
    bool _diagScanWanted = false;
    uint32_t _diagScanStartMs = 0;
    uint32_t _diagLastPrintMs = 0;
    // 底层 STA_DISCONNECTED 事件快照（事件在 NetworkEvents 任务里写，loop 里读）
    bool _diagDiscPending = false;
    uint8_t _diagDiscReason = 0;
    int8_t _diagDiscRssi = 0;
    uint8_t _diagDiscSsid[33] = {0};
    uint8_t _diagDiscBssid[6] = {0};
    // 最近一次扫描里目标 SSID 的缓存（断连时直接打印，不必再阻塞扫描）
    bool _diagTargetSeen = false;
    uint8_t _diagTargetChannel = 0;
    uint8_t _diagTargetAuth = 0;
    int8_t _diagTargetRssi = 0;
    uint8_t _diagTargetBssid[6] = {0};


    StateCallback _callback;
    void* _callbackContext;
};

extern WifiCommunication Wifi;

#endif  // WIFI_LINK_H
