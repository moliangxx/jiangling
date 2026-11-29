/*
 * Protocol.h —— JiangLing V22 应用层帧协议常量、TYPE 布局、长度校验与 CRC8
 *
 * 职责：
 *   只集中定义协议术语（HEAD、SEQ、TYPE、LEN、PAYLOAD、CRC8、KIND、
 *   CMD_xxx、CMD_EXT、DAT_xxx、DAT_ACK / DAT_ACTION_STATE、DAT_REQ_xxx、
 *   LOG 模块/等级/事件码）、PAYLOAD 长度合法性校验、组帧助手、
 *   PAYLOAD 大端读写与 CRC-8/ATM。
 *
 * 协作：
 *   base/util/cmd、base/util/data、base/util/log 三个类在各自的 get() 出口里
 *   用本文件的 beginFrame/finishFrame 与 crc8() 直接组装完整帧；main/wife/Wifi.cpp
 *   只负责把字节搬运到 socket，不再重复组帧或算 CRC。
 *
 * V22 规则（与 Android 端一致，不可自创）：
 *   TYPE 是**整字节语义编号**：低 6 位是平铺的 64 个类型序号，高 2 位 KIND 只表示方向。
 *   「系统/音频/运动」这类分组只是给人看的注释与排列顺序，**不是位域**；
 *   App 与固件两端都按整字节查表，任何一方都不要做中间两位的位切分。
 *   唯一例外是 LOG：中间两位是日志等级 D/I/W/E，有实际语义，由 makeLogType 拼出。
 *   帧格式 = HEAD | SEQ | TYPE | LEN | PAYLOAD(LEN) | CRC8，**帧头含 LEN 字节**；
 *   LEN = PAYLOAD 字节数（不含 LEN 自身、不含 CRC），帧总长 = 5 + LEN；
 *   接收端按 LEN 定界；LEN 非法（超出 255 或与 TYPE 允许范围不符）整帧丢弃；
 *   LOG 帧是特例：每条记录 = TYPE | LEN(固定 1) | param，一帧最多 8 条；
 *   CRC8 覆盖 HEAD 起到最后一个 PAYLOAD 字节（含 LEN），不含 CRC 自身；
 *   方向强制：CMD / CMD_EXT 只 App→车，LOG / DAT 上报只 车→App；
 *   DAT 是双向通道，按子类型分方向：0x80~0xAF 只下行、0xB0~0xBF 只上行。
 *
 * V22 回执（2026-11-14 定稿，见《回复.md》§0）：
 *   回执不再是独立 TYPE，而是 DAT 上报 DAT_ACK(0x8E)：[cmdType][seq][reason][0]，
 *   reason 0 = 已收到、1~5 = 拒收原因；执行结果走 DAT_ACTION_STATE(0x8F)：
 *   [cmdType][seq][state][reason]。旧 ACK_RESULT / ACK_SESSION_INIT / ACK_PHOTO /
 *   ACK_ERROR 全部退役，0x00~0x3F 整段回收为命令扩展段（0x00 CMD_EXT 为唯一入口）。
 *
 * 改动同步点：新增/修改 TYPE 或 LEN 时，必须同时改本文件、
 *   payloadLengthValid()、`index/江灵通信协议/` 下的五份分册（总览/命令/回复/数据/日志），否则 App 侧会拒帧。
 */
#ifndef JIANGLING_PROTOCOL_H
#define JIANGLING_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

namespace JiangLingProtocol {

// ==================== 帧字段 ====================
constexpr uint8_t FRAME_HEAD = 0xAA;       // 帧同步头
constexpr uint8_t FRAME_HEADER_BYTES = 4;  // HEAD + SEQ + TYPE + LEN
constexpr uint8_t FRAME_LEN_BYTES = 1;     // LEN = PAYLOAD 字节数
constexpr uint8_t FRAME_CRC_BYTES = 1;
// 帧总长 = 5 + LEN（HEAD/SEQ/TYPE/LEN/CRC 共 5 B）。
constexpr uint8_t FRAME_OVERHEAD_BYTES = FRAME_HEADER_BYTES + FRAME_CRC_BYTES;
constexpr uint8_t MAX_PAYLOAD_BYTES = 255;  // LEN 为 1 B
constexpr uint16_t MAX_FRAME_BYTES =
    FRAME_OVERHEAD_BYTES + MAX_PAYLOAD_BYTES;  // 260 B
// V22：0x00 同号不同义（旧 ACK_RESULT LEN=2 vs 新 CMD_EXT LEN≥2），
// 旧 ACK_SESSION_INIT / ACK_PHOTO / ACK_ERROR 不再有帧，必须靠版本号拦。
constexpr uint8_t PROTOCOL_VERSION = 23;
constexpr uint8_t SEQ_INIT = 0;            // SEQ=0 专用于 CMD_SESSION_INIT

// ==================== LOG 帧特例 ====================
// 2026-11-27：记录不再只允许「固定码 + 固定文案」。
// 记录格式 = TYPE | LEN | PAYLOAD：
//   - LEN == 1：沿用旧口径，PAYLOAD 是 1 B 事件码/数值（固定表）；
//   - LEN >= 2：PAYLOAD 是 LEN 字节的 UTF-8 文本（无 '\0'），可直接传中文，内容自由。
// 文本记录由模块号 LOG_MOD_TEXT 标记，与旧事件码记录可共存于同一帧。
constexpr uint8_t LOG_MAX_RECORDS = 8;       // 旧口径单帧最多 8 条，实际条数可变
constexpr uint8_t LOG_RECORD_LEN_BYTES = 1;
constexpr uint8_t LOG_RECORD_PARAM_BYTES = 1;
constexpr uint8_t LOG_RECORD_BYTES =
    1 + LOG_RECORD_LEN_BYTES + LOG_RECORD_PARAM_BYTES;  // 3 B（旧记录）
// 单条文本记录的文本上限：给帧 LEN（u8）与分片留足余量。
constexpr uint8_t LOG_TEXT_ENTRY_MAX = 96;
constexpr uint8_t LOG_TEXT_MIN_BYTES = 2;
// LOG 帧 PAYLOAD 上限：文本记录最大 2 + 96 = 98；旧 8 条记录 24 也在此范围内。
constexpr uint8_t LOG_MAX_PAYLOAD_BYTES = LOG_TEXT_ENTRY_MAX + 2;  // 98 B
constexpr uint16_t LOG_FRAME_MAX_BYTES =
    FRAME_OVERHEAD_BYTES + LOG_MAX_PAYLOAD_BYTES;  // 103 B
static_assert(LOG_MAX_PAYLOAD_BYTES <= 255, "LEN is one byte");

// ==================== TYPE 布局与 KIND ====================
// KIND 只取 TYPE 的高 2 位，用于方向校验（type >> 6）。低 6 位是平铺序号，
// 不做任何位域解析；因此 CMD / DAT / ACK 常量一律直接写十六进制字面量。
enum Kind : uint8_t {
  KIND_ACK = 0,
  KIND_LOG = 1,
  KIND_DAT = 2,
  KIND_CMD = 3
};

inline constexpr Kind kindOf(uint8_t type) {
  return static_cast<Kind>(type >> 6);
}

// 仅 LOG 用：中间两位是日志等级（D/E/W/R），不是阅读分组。
inline constexpr uint8_t zoneOf(uint8_t type) {
  return static_cast<uint8_t>((type >> 4) & 0x03);
}

// 取低 4 位，只用于把「未登记/非法 CMD」编码进日志 param（0x20+n / 0x30+n）。
inline constexpr uint8_t itemOf(uint8_t type) {
  return static_cast<uint8_t>(type & 0x0F);
}

// LOG 等级：中间两位有实际语义，只有这一类 TYPE 允许按位拼装。
// 线路字节值：D=0（0x40 基址）、E=1（0x50）、W=2（0x60）、I=3（0x70）。
// Info 已从 D 拆出，占用原 RSV 位；既有 D/E/W 的字节值保持不变（见 日志.md §1）。
enum LogLevelZone : uint8_t {
  LOG_ZONE_DEBUG = 0,  // D（仅 Debug）
  LOG_ZONE_ERROR = 1,  // E（固件的 Fatal 并入 E）
  LOG_ZONE_WARN = 2,   // W
  LOG_ZONE_INFO = 3    // I（Info 独立等级，原 LOG_ZONE_RSV）
};

// ==================== 命令扩展段（0x00~0x3F，原 ACK 段）====================
// V22 起旧 ACK_RESULT(0x00) / ACK_SESSION_INIT(0x01) / ACK_PHOTO / ACK_ERROR(0x10)
// 全部退役，0x00~0x3F 整段回收为「命令扩展段」；其中 0x00 CMD_EXT 是唯一入口，
// 0x01~0x3F 保留不复用。回执改为 DAT_ACK(0x8E)，执行结果改为 DAT_ACTION_STATE(0x8F)。
constexpr uint8_t CMD_EXT = 0x00;  // [familyId][flags][args...]
constexpr uint8_t CMD_EXT_MIN_LEN = 2;
constexpr uint8_t CMD_EXT_MAX_LEN = 252;  // 与通用 MAX_PAYLOAD_BYTES 上限一致
constexpr uint8_t CMD_EXT_FAMILY_CAPACITY = 4;  // 注册表容量（当前未登记任何 familyId）

// CMD_EXT.flags 位定义：bit0 = wantAck，其余位必须为 0。
constexpr uint8_t CMD_EXT_FLAG_WANT_ACK = 1 << 0;

// ---- CMD_EXT familyId 登记表（镜像《回复.md》§0.6）----
// familyId=1：稳定数据推送开关。args = [op]，默认不要回执（flags.bit0=0）。
// 见《数据.md》§3.6：广播期 → 稳定期 / 请求重播一轮。
constexpr uint8_t EXT_FAMILY_STABLE_PUSH = 1;
constexpr uint8_t EXT_STABLE_PAYLOAD_LEN = 3;  // [familyId][flags][op]
constexpr uint8_t EXT_STABLE_OP_CONFIRM = 0;   // 已收到稳定数据集，请进稳定期（幂等）
constexpr uint8_t EXT_STABLE_OP_REANNOUNCE = 1;  // 重发一轮广播期（受 10 s 上限）

// ==================== DAT 类型与定长 PAYLOAD ====================
// ---- 状态上报（0x80~0x86）----
constexpr uint8_t DAT_BAT = 0x80;
constexpr uint8_t DAT_US = 0x81;
constexpr uint8_t DAT_WHEEL = 0x82;
constexpr uint8_t DAT_INFO_VERSION = 0x83;
constexpr uint8_t DAT_INFO_POWER = 0x84;
constexpr uint8_t DAT_INFO_STORAGE = 0x85;
constexpr uint8_t DAT_WIFI_STATUS = 0x86;
// 0x87 DAT_INIT_STATE：TCP 事件上报 + UDP 8082 广播发现共用同一帧（见《数据.md》§5）。
constexpr uint8_t DAT_INIT_STATE = 0x87;
// 0x88 DAT_VIDEO_ENDPOINT 属副板链路（见《数据.md》）：LEN=7
//   [0] state（0=不可用 1=可用）、[1~4] ipv4、[5~6] port。
constexpr uint8_t DAT_VIDEO_ENDPOINT = 0x88;
constexpr uint8_t DAT_VIDEO_ENDPOINT_LEN = 7;
// 0x89 DAT_IR：**已废弃（2026-11-13）**。红外 TCRT5000 改作左后轮转速传感器，
// DO 走 GPIO15 复用测速通路，转速由 0x82 DAT_WHEEL 上报。编号保留、不复用、永不发送。
// 常量与 LEN 校验保留仅作历史对照，固件不再构造该帧。
constexpr uint8_t DAT_IR = 0x89;
// 0x8A DAT_PEER_INFO：副板内存（PSRAM/堆），6 B，数据源是副板 0xF3 心跳 [4~9]。
constexpr uint8_t DAT_PEER_INFO = 0x8A;
constexpr uint8_t DAT_PEER_INFO_LEN = 6;
// 0x8B DAT_DEVICE_ID：设备码（WiFi STA MAC，6 B），为接入小智 AI 预留；
// 小智协议里 Device-Id 即 MAC，App 负责格式化成 AA:BB:CC:DD:EE:FF。
constexpr uint8_t DAT_DEVICE_ID = 0x8B;
constexpr uint8_t DAT_DEVICE_ID_LEN = 6;

// 0x8C DAT_CLIENT_ID：小智 Client-Id（UUID v4 文本，36 B），由 MAC 派生且跨重启不变。
constexpr uint8_t DAT_CLIENT_ID = 0x8C;
constexpr uint8_t DAT_CLIENT_ID_LEN = 36;

// 0x8D DAT_AI_ACTIVATION：小智 OTA 下发的 6 位激活码（ASCII）。
// 只在拿到激活码时发一次；App 用它去控制台绑定设备。
constexpr uint8_t DAT_AI_ACTIVATION = 0x8D;
constexpr uint8_t DAT_AI_ACTIVATION_LEN = 6;

// 0x8E DAT_ACK：命令回执（取代旧 ACK 通道）。
//   [0] cmdType（完整 CMD TYPE，含 KIND）[1] seq [2] reason [3] 0
// 每条合法 CMD 在接收层校验通过后立即回一条 reason=0；校验失败按原因回。
// CRC 错 / 帧不完整不回。
constexpr uint8_t DAT_ACK = 0x8E;
constexpr uint8_t DAT_ACK_LEN = 4;

// 0x8F DAT_ACTION_STATE：执行状态（取代「用 ACK 返回码表达执行结果」）。
//   [0] cmdType [1] seq [2] state [3] reason
// 只有确有异步终态（换网、云台拒绝）才发；纯同步命令只回 DAT_ACK。
constexpr uint8_t DAT_ACTION_STATE = 0x8F;
constexpr uint8_t DAT_ACTION_STATE_LEN = 4;

// 0x91 DAT_GIMBAL：舵机当前角度（主控 → App），LEN=4：
//   [0~1] pan  int16 大端，单位 1°
//   [2~3] tilt int16 大端，单位 1°
// 只在舵机**已启用输出**（首条 0xEC/0xE5/0xE6 之后）时推送；上电静默期不发。
// 这是固件掌握的命令角度（舵机无位置反馈），用于用户摆好姿态后读取数值。
constexpr uint8_t DAT_GIMBAL = 0x91;
constexpr uint8_t DAT_GIMBAL_LEN = 4;

// 0x92 DAT_SUB_INFO：副板静态信息（主控 → App，每会话一次），LEN=16：
//   [0~7]  副板型号 ASCII 8 B（不足补 0x00，不得含中文）
//   [8~9]  副板 Flash  **实测**容量 MB（u16 大端，来自 0xF6）
//   [10~11] 副板 PSRAM **实测**容量 MB（u16 大端，来自 0xF6）
//   [12~13] 副板 PSRAM 剩余  KB（u16 大端，0xFFFF = 无 PSRAM）
//   [14~15] 副板内部堆剩余 KB（u16 大端）
// 2026-11-26 修正：8/9/10/11 不再用工程配置常量，改为副板 0xF6 运行时实测值；
// 副板未上报时填 0，App 显示「—」。12~15 与 0xF3 心跳的内存口径一致。
constexpr uint8_t DAT_SUB_INFO = 0x92;
constexpr uint8_t DAT_SUB_INFO_LEN = 16;
// 拍照结果（0x9A）：主板把副板 0xF2 的结果转给 App；事件型，一次拍照一帧。
// 布局沿用 命令.md「ACK_PHOTO」23 B：
// [0] cmdType=0xCC [1] status(3 成功 / 5 失败) [2] err
// [3~6] photoId u32 [7~10] bytes u32 [11~12] width u16 [13~14] height u16
// [15~16] captureMs u16 [17~20] ipv4（副板取图地址）[21~22] port u16
constexpr uint8_t DAT_PHOTO_RESULT = 0x9A;
constexpr uint8_t DAT_PHOTO_RESULT_LEN = 23;

// 0x96 DAT_WIFI_LIST：板子保存的一条 WiFi（2026-11-28 新增）。
// 编号取 0x96：0x9B~0x9E 已按《命令.md》初始化命令 2 的计划预留给主板内存/连接/AI 信息，
// 本帧不占它们。
// 每帧一条，LEN = 4 + SSID 字节数（4~36），一次「查看」会连发 N 条：
//   [0] total 已保存条数（1~10）
//   [1] index 槽号（0~9，槽 0 = 出厂默认，不可删除）
//   [2] flags bit0=默认那条 bit1=当前正在连的这条
//   [3] ssidLen
//   [4..] SSID（UTF-8，不含密码；密码不回传给 App）
constexpr uint8_t DAT_WIFI_LIST = 0x96;
constexpr uint8_t DAT_WIFI_LIST_HEADER_LEN = 4;
// 0x9F DAT_CMD_REPLY：App 命令的**简单回复**（2026-11-28 新增），LEN 固定 2：
//   [0] seq    App 下发命令时的 SEQ（原样回显）
//   [1] result 0=执行失败 1=执行成功 2=未执行（其它原因导致没做）
// 只回结果码；失败原因 / 未执行原因一律走 LOG 推送，不在本帧里带文本。
constexpr uint8_t DAT_CMD_REPLY = 0x9F;
constexpr uint8_t DAT_CMD_REPLY_LEN = 2;

enum CmdReplyResult : uint8_t {
  CMD_REPLY_FAILED = 0,   // 执行失败
  CMD_REPLY_OK = 1,       // 执行成功
  CMD_REPLY_SKIPPED = 2   // 未执行（参数不合法以外的原因，如默认项不可删）
};

// DAT_ACK.reason：0 = 已收到；非 0 表示拒收原因。
enum DatAckReason : uint8_t {
  DAT_ACK_OK = 0,             // 已收到（不代表执行成功）
  DAT_ACK_NOT_HANDSHAKEN = 1,  // 未握手
  DAT_ACK_INVALID = 2,         // 参数/长度非法
  DAT_ACK_UNREGISTERED = 3,    // 未登记 / 已废弃
  DAT_ACK_UNSUPPORTED = 4,     // 本机型不支持
  DAT_ACK_BUSY = 5             // 忙
};

// DAT_ACTION_STATE.state：执行终态。
enum DatActionState : uint8_t {
  DAT_ACTION_DONE = 1,      // 完成
  DAT_ACTION_REJECTED = 2,  // 拒绝
  DAT_ACTION_TIMEOUT = 3,   // 超时
  DAT_ACTION_FAILED = 4     // 失败
};

// DAT_ACTION_STATE.reason：state 的补充原因（0 表示无补充）。
enum DatActionReason : uint8_t {
  DAT_ACTION_REASON_NONE = 0,
  DAT_ACTION_REASON_NO_GIMBAL = 1,   // 本机型无云台硬件
  DAT_ACTION_REASON_PEER_OFFLINE = 2,
  DAT_ACTION_REASON_BUSY = 3,
  DAT_ACTION_REASON_PARAM_RANGE = 4,
  DAT_ACTION_REASON_TIMEOUT = 5,
  DAT_ACTION_REASON_HW_FAIL = 6,
  DAT_ACTION_REASON_UNIMPLEMENTED = 7  // 未实现 / 本机型不支持
};

// ---- 内存/统计（0x90）----
constexpr uint8_t DAT_MEM = 0x90;

// ---- 请求与应答（0xA0）----
constexpr uint8_t DAT_REQ = 0xA0;

constexpr uint8_t DAT_BAT_LEN = 2;    // [电压 u16] 0.01 V，0xFFFF 无效
constexpr uint8_t DAT_US_LEN = 2;     // [距离 u16] 厘米，0xFFFF 无效
constexpr uint8_t DAT_WHEEL_LEN = 2;  // [单路转速 int16] 0.01 r/s，0xFFFF 无效
constexpr uint8_t DAT_IR_LEN = 1;     // 已废弃：原 [level u8]，仅保留长度校验
constexpr uint8_t DAT_MEM_LEN = 16;   // 见 index/江灵通信协议/数据.md
constexpr uint8_t DAT_REQ_LEN = 2;    // [请求码 u8][参数 u8]
// [模式 u8][连接状态 u8][IPv4 4 B][RSSI int16]；RSSI 0xFFFF 表示不可用。
constexpr uint8_t DAT_WIFI_STATUS_LEN = 8;
// [stage][wifiMode][wifiState][peerStage][flags][IPv4 4 B]
constexpr uint8_t DAT_INIT_STATE_LEN = 9;
constexpr uint16_t DAT_INVALID_U16 = 0xFFFF;
constexpr int16_t DAT_INVALID_I16 = -1;  // 以 0xFFFF 表示该通道无有效读数

// DAT_INFO 拆成三个独立 TYPE，各自定长。
constexpr uint8_t DAT_INFO_VERSION_LEN = 20;  // [主][次][补丁][协议][型号 16 B]
constexpr uint8_t DAT_INFO_POWER_LEN = 5;     // [电芯][化学][轮径 u16][最大挡位]
constexpr uint8_t DAT_INFO_STORAGE_LEN = 6;   // [Flash MB u16][PSRAM KB u16][能力 u16]
constexpr uint8_t DAT_INFO_MODEL_BYTES = 16;

// DAT_REQ 请求码（App 按代码表映射成正常 CMD 后再发回小车）。
enum DataRequestCode : uint8_t {
  DAT_REQ_STOP = 1,
  DAT_REQ_RECORD = 2,
  DAT_REQ_SHIFT_LEFT = 3,
  DAT_REQ_SHIFT_RIGHT = 4,
  DAT_REQ_PITCH = 5,
  DAT_REQ_YAW = 6,
  DAT_REQ_FORWARD = 7,
  DAT_REQ_BACK = 8,
  DAT_REQ_LEFT = 9,
  DAT_REQ_RIGHT = 10
};

// DAT_INFO_STORAGE 能力位图。
enum CapabilityBit : uint16_t {
  CAP_VOICE = 1 << 0,
  CAP_GIMBAL = 1 << 1,
  CAP_DISPLAY = 1 << 2,
  CAP_US = 1 << 3,
  CAP_CAMERA = 1 << 4,
  CAP_IMU = 1 << 5,
  CAP_MECANUM = 1 << 6,
  CAP_IR = 1 << 7  // 已废弃：红外改作轮速来源，本位置保留、恒 0
};

// ==================== CMD 类型与定长 PAYLOAD ====================
// ---- 系统/信息（0xC0~0xC7）----
// 0xC3 为旧设计 CMD_SELECT_MODE 保留，本固件不实现，收到按未登记 TYPE 丢弃。
constexpr uint8_t CMD_SESSION_INIT = 0xC0;  // LEN=1，payload[0]=协议版本
constexpr uint8_t CMD_QUERY_SEQ = 0xC1;     // LEN=1，payload[0]=目标 SEQ
constexpr uint8_t CMD_REQ_INFO = 0xC2;      // LEN=0，回 DAT_ACK 后补一轮 DAT_INFO
// 2026-11-28：配网整组废弃（只保留「添加网络」0xCF 直接写 NVS）。
// 0xC4/0xC5/0xC6/0xC8/0xC9 收到一律回 DAT_ACK reason=4 + DAT_CMD_REPLY result=2，
// 不暂存、不写 RAM 凭据、不换网；编号保留不复用（旧 App 仍能识别成「已废弃」）。
constexpr uint8_t CMD_WIFI_MODE = 0xC4;     // 【废弃】原：暂存模式 WIFI_CFG_MODE_*
// LEN = 1 B ssidLen + SSID + 密码实际长度，不填充。
constexpr uint8_t CMD_WIFI_STA_CONFIG = 0xC5;  // 【废弃】原：暂存 STA 凭据（只写 RAM）
constexpr uint8_t CMD_WIFI_AP_CONFIG = 0xC6;   // 【废弃】原：暂存 AP 凭据（只写 RAM）
constexpr uint8_t CMD_WIFI_STATUS = 0xC7;   // LEN=0，只回 DAT_ACK，状态看 DAT_WIFI_STATUS

// ---- 初始化命令（0xC8~0xCA）：与运行期命令同走 TCP 8080 长连接（UDP 8081 为历史兼容入口）----
constexpr uint8_t CMD_INIT_COMMIT = 0xC8;         // 【废弃】原：提交换网
constexpr uint8_t CMD_INIT_STATUS = 0xC9;         // 【废弃】原：查询初始化状态
constexpr uint8_t CMD_INIT_FACTORY_RESET = 0xCA;  // LEN=1，[magic]=0x5A；保留
// 0xCB 原语义是「断链 + 停广播 / 恢复广播」。2026-11-11 蓝牙整体移除后已废弃：
// 编号保留、不复用；收到一律回 DAT_ACK reason=3（未登记/已废弃），不执行。
constexpr uint8_t CMD_BLE_CONTROL = 0xCB;

// 拍照（0xCC）：LEN=0。主板收到后经板间 0xF1 转发给副板，副板按「满性能」（UXGA、质量优先）
// 拍一张；结果由副板 0xF2 回主板，主板再用 DAT_PHOTO_RESULT(0x9A) 转给 App。
// 照片本体不经主板/串口：副板 WiFi 直连 HTTP `/photo/<id>`，App 自己拉取。
constexpr uint8_t CMD_PHOTO = 0xCC;
// 拍照状态查询（0xCD，LEN=4）：[0~3] photoId u32 大端。主板用缓存比对后重放 0x9A，
// 一致 → status=3 + 完整元数据；不一致/缓存空 → status=5、err=6（图 ID 已失效）。
constexpr uint8_t CMD_PHOTO_STATUS = 0xCD;
constexpr uint8_t CMD_PHOTO_STATUS_LEN = 4;

// ---- WiFi 存储管理（2026-11-28 新增）：App 侧三个命令 ----
// 只读写板子的 WiFi 存储，**不换网**；换网仍走 0xC5 + 0xC8，掉线后由固件的扫描匹配流程自己试连。
// 回复统一用 DAT_CMD_REPLY(0x9F)：[seq][result]；详细原因走日志，不进回复帧。
// 0xCE 查看：LEN=0。逐条回 DAT_WIFI_LIST(0x96)（几条发几帧），全部发完再回一条 0x9F(result=1)。
constexpr uint8_t CMD_WIFI_LIST = 0xCE;
// 0xCF 添加：LEN = 凭据（布局同 0xC5：[ssidLen][SSID][密码]），写入存储；同 SSID 视为覆盖密码。
constexpr uint8_t CMD_WIFI_ADD = 0xCF;
// 0xD5 删除：LEN=1，[槽号 0~9]。槽 0（出厂默认）拒绝，回 result=2（未执行）。
// 取 0xD5 而不占 0xE9/0xEA：那两个编号是「万向轮原地自转」预留，本轮不动。
constexpr uint8_t CMD_WIFI_DELETE = 0xD5;
constexpr uint8_t INIT_COMMIT_RESERVED = 0x00;  // 0xC8[1] 保留字节，必须为 0
constexpr uint8_t INIT_FACTORY_MAGIC = 0x5A;    // 0xCA[0] 防误触 magic

// WiFi 模式取值（与 Wifi.h 的 WifiMode 一一对应）。
enum WifiConfigMode : uint8_t {
  WIFI_CFG_MODE_STA = 0,
  WIFI_CFG_MODE_AP = 1,
  WIFI_CFG_MODE_APSTA = 2
};
constexpr uint8_t WIFI_CFG_MODE_MAX = WIFI_CFG_MODE_APSTA;

// DAT_WIFI_STATUS 的连接状态取值（与 Wifi.h 的 WifiState 一一对应）。
enum WifiStateValue : uint8_t {
  WIFI_STATE_DISCONNECTED = 0,
  WIFI_STATE_LAN_ONLY = 1,
  WIFI_STATE_INTERNET = 2
};

// 凭据 PAYLOAD = [ssidLen u8][SSID(ssidLen)][密码(剩余字节)]，不再定长填充。
// SSID 1~32 B，密码 0（开放网络）或 8~63 B；LEN 最小 2、最大 96。
constexpr uint8_t WIFI_SSID_MAX_BYTES = 32;
constexpr uint8_t WIFI_PASSWORD_MAX_BYTES = 63;
constexpr uint8_t WIFI_PASSWORD_MIN_BYTES = 8;
constexpr uint8_t WIFI_CREDENTIAL_MAX_LEN =
    1 + WIFI_SSID_MAX_BYTES + WIFI_PASSWORD_MAX_BYTES;  // 96
constexpr uint8_t WIFI_CREDENTIAL_MIN_LEN = 2;          // 1 B ssidLen + 1 B SSID

// ==================== WiFi 存储（2026-11-28：推翻「只认常量、不写 NVS」）====================
// 板子最多保存 10 条 WiFi，槽 0 是出厂默认（jianglingApp / 31957172），App 不可删除。
// 上电读存储 → 扫描 → 按「槽 0 优先、其余按槽序」匹配出的顺序依次尝试连接。
constexpr uint8_t WIFI_STORE_SLOTS = 10;
// DAT_WIFI_LIST.flags
constexpr uint8_t WIFI_LIST_FLAG_DEFAULT = 1 << 0;    // 出厂默认那条（槽 0）
constexpr uint8_t WIFI_LIST_FLAG_CONNECTED = 1 << 1;  // 当前正在连的这条
constexpr uint8_t DAT_WIFI_LIST_MAX_LEN =
    DAT_WIFI_LIST_HEADER_LEN + WIFI_SSID_MAX_BYTES;  // 36

// ---- 音频（0xD0~0xD3）----
constexpr uint8_t CMD_AUDIO_TEST = 0xD0;  // LEN=1，payload[0]=AUDIO_TEST_*
constexpr uint8_t CMD_VOLUME = 0xD1;      // LEN=1，0~100
constexpr uint8_t CMD_RECORD = 0xD2;      // LEN=1，录音秒数 1~10
constexpr uint8_t CMD_REQ_RECORD = 0xD3;  // LEN=0，仅保留编号，不执行
// 0xD4：App 语音按钮 → 设备语音控制，LEN=1，payload[0] = VOICE_CONTROL_*。
constexpr uint8_t CMD_VOICE_CONTROL = 0xD4;

// CMD_VOICE_CONTROL 的 LEN=1 参数值。
constexpr uint8_t VOICE_CONTROL_START = 0;  // 开始录音（播报中先打断）
constexpr uint8_t VOICE_CONTROL_STOP = 1;   // 停止录音
constexpr uint8_t VOICE_CONTROL_ABORT = 2;  // 只打断播报
constexpr uint8_t VOICE_CONTROL_PARAM_MAX = VOICE_CONTROL_ABORT;

// ---- 动作/运动（0xE0~0xE8）----
constexpr uint8_t CMD_STOP = 0xE0;        // LEN=0
constexpr uint8_t CMD_FORWARD = 0xE1;     // LEN=1，速度百分比
constexpr uint8_t CMD_BACK = 0xE2;        // LEN=1，速度百分比
constexpr uint8_t CMD_LEFT = 0xE3;        // LEN=1，角速度百分比
constexpr uint8_t CMD_RIGHT = 0xE4;       // LEN=1，角速度百分比
constexpr uint8_t CMD_PITCH = 0xE5;       // LEN=1，云台俯仰绝对角度 0~255 → 0~180°
constexpr uint8_t CMD_YAW = 0xE6;         // LEN=1，云台水平绝对角度 0~255 → 0~360°
constexpr uint8_t CMD_LEFT_SHIFT = 0xE7;  // LEN=1，麦轮横移，本固件不支持
constexpr uint8_t CMD_RIGHT_SHIFT = 0xE8; // LEN=1，麦轮横移，本固件不支持
// 0xE9/0xEA 为万向轮原地自转预留。
// 0xEB：差速轮盘两分量 [drive int8][turn int8]，drive 正=前进、turn 正=左转。
// 移动命令（2026-11-28 起**唯一**一条；原 0xE1~0xE4 四条已废弃）。
// LEN=2：PAYLOAD[0]=前后、PAYLOAD[1]=转向，均为「偏置 128 的无符号」：
//   128 = 中位；27~127 = 后退 / 左转；129~229 = 前进 / 右转。
//   0~26 与 230~255 是非法码：整帧丢弃（回 reason=4），**不做夹取**。
// 幅值 = 与 128 的差（-101~+101），实际使用 -100~+100。
constexpr uint8_t CMD_MOVE = 0xEB;
constexpr uint8_t MOVE_PAYLOAD_BIAS = 128;
constexpr uint8_t MOVE_PAYLOAD_MIN = 27;
constexpr uint8_t MOVE_PAYLOAD_MAX = 229;
constexpr int MOVE_LEVEL_MAX = 100;

constexpr bool moveByteValid(uint8_t value) {
  return value == MOVE_PAYLOAD_BIAS ||
         (value >= MOVE_PAYLOAD_MIN && value <= MOVE_PAYLOAD_MAX);
}
constexpr int moveDelta(uint8_t value) {
  return static_cast<int>(value) - static_cast<int>(MOVE_PAYLOAD_BIAS);
}
// 0xEC：云台轮盘两分量 [pan int8][tilt int8]，pan 正=向右、tilt 正=向上。
constexpr uint8_t CMD_GIMBAL_VECTOR = 0xEC;
// 0xED~0xEF 仍预留。

// 流式两分量命令的 PAYLOAD 长度：两个 int8。
constexpr uint8_t MOTION_VECTOR_LEN = 2;
constexpr uint8_t GIMBAL_VECTOR_LEN = 2;

// CMD_AUDIO_TEST 的 LEN=1 参数值。
constexpr uint8_t AUDIO_TEST_STARTUP_CHIME = 0;  // 播放上电提示音
constexpr uint8_t AUDIO_TEST_1KHZ = 1;           // 播放 1 kHz / 200 ms 测试音
constexpr uint8_t AUDIO_TEST_STOP = 2;           // 立即停止播放
constexpr uint8_t AUDIO_TEST_PARAM_MAX = AUDIO_TEST_STOP;

// CMD_VOLUME 的 LEN=1 参数范围：0 = 静音，100 = 满量程。
constexpr uint8_t VOLUME_PARAM_MIN = 0;
constexpr uint8_t VOLUME_PARAM_MAX = 100;

// CMD_RECORD 的 LEN=1 参数范围：录音秒数，1~10。
constexpr uint8_t RECORD_SECONDS_MIN = 1;
constexpr uint8_t RECORD_SECONDS_MAX = 10;

// 运动命令（前进/后退/原地转弯）参数为最大速度或最大回转角速度的百分比。
constexpr uint8_t MOTION_LEVEL_MAX = 100;

// ==================== 板间帧（UART1，独立 TYPE 空间 0xF0~0xF6）====================
// 骨架与 V21 相同（AA | SEQ | TYPE | LEN | PAYLOAD | CRC8），但 SEQ 是板间独立计数器，
// 不进入 App 侧 TYPE 表。定义见 index/江灵通信协议/总览.md §3.6.3。
constexpr uint8_t PEER_WIFI_CFG = 0xF0;  // 主板 → 副板，布局同 0xC5，需应答
constexpr uint8_t PEER_CMD = 0xF1;       // 主板 → 副板，[cmdType][原 PAYLOAD]，需应答
constexpr uint8_t PEER_ACK = 0xF2;       // 副板 → 主板，[cmdType][status]
constexpr uint8_t PEER_STATE = 0xF3;     // 副板 → 主板，[stage][wifiState][flags][rssi]
constexpr uint8_t PEER_IP = 0xF4;        // 副板 → 主板，[ipv4 4B][port u16]
constexpr uint8_t PEER_TIME = 0xF5;      // 主板 → 副板，[uptimeMs u32]，可选
// 0xF6：副板运行时硬件容量（2026-11-26 新增，副板 → 主板，每 5 s 幂等重发）
//   [0~1] Flash 实际容量 MB（u16 大端，esp_flash_get_size 运行时读）
//   [2~3] PSRAM 实际容量 MB（u16 大端，heap_caps_get_total_size(SPIRAM) 运行时读）
constexpr uint8_t PEER_HW = 0xF6;
constexpr uint8_t PEER_HW_LEN = 4;
constexpr uint8_t PEER_ACK_LEN = 2;
// 0xF3：stage/wifiState/flags/rssi + psramFreeKb/heapFreeKb/heapTotalKb（均 u16 大端）
constexpr uint8_t PEER_STATE_LEN = 10;
constexpr uint8_t PEER_IP_LEN = 6;

// PEER_STATE.flags 位定义。
constexpr uint8_t PEER_FLAG_CAMERA_READY = 1 << 0;
constexpr uint8_t PEER_FLAG_STREAMING = 1 << 1;
// bit2 = 副板就绪：摄像头就绪 + WiFi 已连 + 已发过一帧 0xF4（见总览 §3.6.3.1）。
constexpr uint8_t PEER_FLAG_READY = 1 << 2;

// 副板心跳（0xF3）超时：超过即判离线，DAT_VIDEO_ENDPOINT 回到不可用。
constexpr uint32_t PEER_OFFLINE_TIMEOUT_MS = 600;
// 连续多少帧有效心跳才判在线（总览 §3.6.3.1：2 帧，≤400 ms）。
constexpr uint8_t PEER_ONLINE_HEARTBEATS = 2;
// 主板网络就绪后等待副板就绪的上限；超时补 DAT_ACTION_STATE state=4 reason=6 并记 0x60/0x3C。
constexpr uint32_t PEER_READY_TIMEOUT_MS = 10000;

// ==================== LOG 模块编号（TYPE 低 4 bit，0~15）====================
enum LogModule : uint8_t {
  LOG_MOD_SYSTEM = 0,
  // 模块号 1：原 BLE 模块。2026-11-11 蓝牙移除后编号与事件码保留、不复用；
  // 仍在使用的是 CMD 协议诊断事件（去重/会话/收到命令），见日志.md。
  LOG_MOD_BLE = 1,
  LOG_MOD_LOG = 2,
  LOG_MOD_DAT = 3,
  LOG_MOD_TFT = 4,
  LOG_MOD_AUDIO = 5,
  LOG_MOD_MIC = 6,
  LOG_MOD_SPEAKER = 7,
  LOG_MOD_RECORD = 8,
  LOG_MOD_MOTOR = 9,
  // 自由文本模块（2026-11-27）：记录 TYPE 的模块位取 10，LEN>=2 时 PAYLOAD 即 UTF-8 文本。
  LOG_MOD_TEXT = 10
  // 10~15 预留
};

// param 字节语义：0x01~0x1F = 模块内事件码；0x20~0x7F = 数值/码段；0x80~0xFF 预留。
constexpr uint8_t LOG_PARAM_EVENT_MAX = 0x1F;
constexpr uint8_t LOG_PARAM_NUM_BASE = 0x20;

// 模块号 1 的两段数值编码：0x20~0x2F = 未知 CMD 的 item；0x30~0x3F = 参数非法 CMD 的 item。
constexpr uint8_t LOG_BLE_CMD_UNKNOWN_BASE = 0x20;
constexpr uint8_t LOG_BLE_CMD_INVALID_BASE = 0x30;

inline constexpr uint8_t logBleCmdUnknownParam(uint8_t item) {
  return static_cast<uint8_t>(LOG_BLE_CMD_UNKNOWN_BASE + (item & 0x0F));
}

inline constexpr uint8_t logBleCmdInvalidParam(uint8_t item) {
  return static_cast<uint8_t>(LOG_BLE_CMD_INVALID_BASE + (item & 0x0F));
}

// WiFi 模块（LOG_MOD_SYSTEM）跨文件共用的两条事件码，与《日志.md》0x33 / 0x35 对应。
constexpr uint8_t WIFI_LOG_CONFIG_INVALID = LOG_PARAM_NUM_BASE + 19;
constexpr uint8_t WIFI_LOG_LEN_INVALID = LOG_PARAM_NUM_BASE + 21;

// 接收帧被丢弃（方向非法 / 未登记的 DAT 上行请求）与 CMD_EXT 未登记 familyId，
// 均按「同一类型 1 条/秒」限速打 W；与《日志.md》0x3E / 0x3F 对应。
constexpr uint8_t WIFI_LOG_RX_DROPPED = 0x3E;
constexpr uint8_t WIFI_LOG_EXT_UNKNOWN_FAMILY = 0x3F;

// 双板事件码（LOG_MOD_SYSTEM），与《日志.md》0x3C 对应。
constexpr uint8_t PEER_LOG_PEER_NOT_READY = 0x3C;

// 0x00 表示“只有事件码、无附加数值”。
enum SystemLogEvent : uint8_t {
  SYS_LOG_BANNER = 0x01,
  SYS_LOG_READY = 0x02,
  SYS_LOG_BOOT_STOP_TFT = 0x03,
  SYS_LOG_BOOT_STOP_BLE = 0x04,  // 历史事件：蓝牙已移除、不再产生，编号保留不复用
  SYS_LOG_SESSION_INIT_OK = 0x05,
  SYS_LOG_SESSION_VERSION_MISMATCH = 0x06,
  SYS_LOG_QUERY_SEQ_HIT = 0x07,
  SYS_LOG_QUERY_SEQ_MISS = 0x08
};

// 模块号 1 的事件码。2026-11-11 蓝牙整体移除后，0x01~0x0D 与 0x14 不再产生、
// 编号保留不复用；0x0E~0x13 仍在 CMD 协议诊断中使用（见 日志.md）。
enum BleLogEvent : uint8_t {
  BLE_LOG_INIT_QUEUE_FAIL = 0x01,
  BLE_LOG_INIT_SERVER_FAIL = 0x02,
  BLE_LOG_INIT_SERVER_CALLBACK_FAIL = 0x03,
  BLE_LOG_INIT_SERVICE_FAIL = 0x04,
  BLE_LOG_INIT_CHARACTERISTIC_FAIL = 0x05,
  BLE_LOG_INIT_RX_CALLBACK_FAIL = 0x06,
  BLE_LOG_INIT_ADVERTISING_UNAVAILABLE = 0x07,
  BLE_LOG_INIT_ADVERTISING_FAIL = 0x08,
  BLE_LOG_RX_BUFFER_OVERFLOW = 0x09,
  BLE_LOG_RX_WRITE_TOO_LARGE = 0x0A,
  BLE_LOG_EVENT_QUEUE_FULL = 0x0B,
  BLE_LOG_CLIENT_CONNECTED = 0x0C,
  BLE_LOG_CLIENT_DISCONNECTED = 0x0D,
  BLE_LOG_CMD_SEQ_ZERO = 0x0E,
  BLE_LOG_CMD_SESSION_PENDING = 0x0F,
  BLE_LOG_CMD_DUPLICATE = 0x10,
  BLE_LOG_CMD_REQ_RECORD_UNSUPPORTED = 0x11,
  BLE_LOG_CMD_MECANUM_UNSUPPORTED = 0x12,
  BLE_LOG_CMD_RX = 0x13,
  BLE_LOG_RX_LEN_INVALID = 0x14,  // TYPE 未知或 LEN 与 TYPE 允许范围不符，整帧丢弃
  BLE_LOG_PENDING_RSV = 0x15
};

enum TftLogEvent : uint8_t {
  TFT_LOG_SPIFFS_FAIL = 0x01,
  TFT_LOG_FONT_MISSING = 0x02,
  TFT_LOG_FONT_LOAD_FAIL = 0x03
};

enum DatLogEvent : uint8_t {
  DAT_LOG_REQ_SENT = 0x01,
  DAT_LOG_REQ_REJECTED = 0x02,
  DAT_LOG_REQ_BAD_CODE = 0x03
};

enum AudioLogEvent : uint8_t {
  AUDIO_LOG_I2S_FAIL = 0x01,
  AUDIO_LOG_MIC_FAIL = 0x02,
  AUDIO_LOG_TEST_AUDIO_NOT_READY = 0x03,
  AUDIO_LOG_TEST_RECORD_BUSY = 0x04,
  AUDIO_LOG_TEST_CUE_BUSY = 0x05
};

enum SpeakerLogEvent : uint8_t {
  SPK_LOG_NOT_READY = 0x01
};

enum RecordLogEvent : uint8_t {
  REC_LOG_BUFFER_ALLOC_FAIL = 0x01,
  REC_LOG_NOT_READY = 0x02,
  REC_LOG_MIC_NOT_READY = 0x03,
  REC_LOG_BUSY = 0x04,
  REC_LOG_CUE_BUSY = 0x05,
  REC_LOG_TOO_LONG = 0x06,
  REC_LOG_START_BUSY = 0x07,
  REC_LOG_START_NO_MIC = 0x08,
  REC_LOG_START_TOO_LONG = 0x09,
  REC_LOG_START_NO_BUFFER = 0x0A
};

enum MotorLogEvent : uint8_t {
  MOTOR_LOG_TIMEOUT_AUTO_STOP = 0x01,
  MOTOR_LOG_GIMBAL_ABSENT = 0x02  // 云台命令被拒：本机型无云台硬件
};

// 由等级与模块拼出日志记录 TYPE：高 2 位 KIND_LOG、中间 2 位等级、低 4 位模块。
// 全文件唯一按位拼 TYPE 的地方；levelZone 取 LOG_ZONE_*，module 取 LOG_MOD_*（0~15）。
inline constexpr uint8_t makeLogType(uint8_t levelZone, uint8_t module) {
  return static_cast<uint8_t>((static_cast<uint8_t>(KIND_LOG) << 6) |
                              (static_cast<uint8_t>((levelZone & 0x03) << 4)) |
                              static_cast<uint8_t>(module & 0x0F));
}

// LOG 帧容器 TYPE：所有 LOG 帧第 3 字节固定 0x42（KIND=LOG、D 分区、模块 LOG_MOD_LOG），
// 记录的真实 TYPE 在 PAYLOAD 内，每条记录自带 TYPE。
constexpr uint8_t LOG_FRAME_TYPE = makeLogType(LOG_ZONE_DEBUG, LOG_MOD_LOG);
static_assert(LOG_FRAME_TYPE == 0x42, "LOG frame container TYPE must be 0x42");

// ==================== LEN 合法性校验表 ====================
// 帧长完全由 LEN 决定；本表只校验「TYPE 允许的 PAYLOAD 长度」，不参与定界。
// 未登记的 TYPE 一律非法，解析器遇到即整帧丢弃并重扫 0xAA。
// 参数：type 为整字节 TYPE；len 为 PAYLOAD 字节数（不含 LEN/CRC）。
// 返回：true = 该 TYPE 允许这个长度；false = 未知 TYPE 或长度不符。
// 编译期可用于 static_assert；运行期无锁、无副作用，可在 ISR 里调用。
// 这是唯一的长度真源，三个帧类与 WiFi 解析器都只查这一张表。
inline constexpr bool payloadLengthValid(uint8_t type, uint8_t len) {
  return kindOf(type) == KIND_LOG
      // 旧记录 3 B 起；文本记录最长 2 + 96 = 98；不再要求 len % 3 == 0。
      ? (len >= LOG_RECORD_BYTES && len <= LOG_MAX_PAYLOAD_BYTES)
      : type == CMD_EXT
          ? (len >= CMD_EXT_MIN_LEN && len <= CMD_EXT_MAX_LEN)
      : type == DAT_ACK ? len == DAT_ACK_LEN
      : type == DAT_ACTION_STATE ? len == DAT_ACTION_STATE_LEN
      : type == DAT_VIDEO_ENDPOINT ? len == DAT_VIDEO_ENDPOINT_LEN
      : type == DAT_DEVICE_ID ? len == DAT_DEVICE_ID_LEN
      : type == DAT_CLIENT_ID ? len == DAT_CLIENT_ID_LEN
      : type == DAT_AI_ACTIVATION ? len == DAT_AI_ACTIVATION_LEN
      : type == DAT_BAT ? len == DAT_BAT_LEN
      : type == DAT_US ? len == DAT_US_LEN
      : type == DAT_WHEEL ? len == DAT_WHEEL_LEN
      : type == DAT_GIMBAL ? len == DAT_GIMBAL_LEN
      : type == DAT_SUB_INFO ? len == DAT_SUB_INFO_LEN
      : type == DAT_PHOTO_RESULT ? len == DAT_PHOTO_RESULT_LEN
      : type == DAT_WIFI_LIST
          ? (len >= DAT_WIFI_LIST_HEADER_LEN + 1 && len <= DAT_WIFI_LIST_MAX_LEN)
      : type == DAT_CMD_REPLY ? len == DAT_CMD_REPLY_LEN
      : type == DAT_IR ? len == DAT_IR_LEN
      : type == DAT_PEER_INFO ? len == DAT_PEER_INFO_LEN
      : type == DAT_INFO_VERSION ? len == DAT_INFO_VERSION_LEN
      : type == DAT_INFO_POWER ? len == DAT_INFO_POWER_LEN
      : type == DAT_INFO_STORAGE ? len == DAT_INFO_STORAGE_LEN
      : type == DAT_MEM ? len == DAT_MEM_LEN
      : type == DAT_REQ ? len == DAT_REQ_LEN
      // DAT 上行请求段（0xB0~0xBF）：按子类型分派，当前未登记任何子类型；
      // 这里先按通用 LEN 放行，具体子类型的长度校验由分派表负责。
      : (type >= 0xB0 && type <= 0xBF) ? true
      : type == DAT_WIFI_STATUS ? len == DAT_WIFI_STATUS_LEN
      : type == DAT_INIT_STATE ? len == DAT_INIT_STATE_LEN
      : type == CMD_SESSION_INIT ? len == 1
      : type == CMD_QUERY_SEQ ? len == 1
      : type == CMD_REQ_INFO ? len == 0
      : type == CMD_WIFI_MODE ? len == 1
      : type == CMD_WIFI_STA_CONFIG
          ? (len >= WIFI_CREDENTIAL_MIN_LEN && len <= WIFI_CREDENTIAL_MAX_LEN)
      : type == CMD_WIFI_AP_CONFIG
          ? (len >= WIFI_CREDENTIAL_MIN_LEN && len <= WIFI_CREDENTIAL_MAX_LEN)
      : type == CMD_WIFI_STATUS ? len == 0
      : type == CMD_INIT_COMMIT ? len == 2
      : type == CMD_INIT_STATUS ? len == 0
      : type == CMD_INIT_FACTORY_RESET ? len == 1
      // 0xCB 已废弃：任意 LEN 都接住并回 DAT_ACK reason=3，交给 Cmd 统一处理。
      : type == CMD_BLE_CONTROL ? true
      : type == CMD_PHOTO ? len == 0
      : type == CMD_PHOTO_STATUS ? len == CMD_PHOTO_STATUS_LEN
      : type == CMD_WIFI_LIST ? len == 0
      : type == CMD_WIFI_ADD
          ? (len >= WIFI_CREDENTIAL_MIN_LEN && len <= WIFI_CREDENTIAL_MAX_LEN)
      : type == CMD_WIFI_DELETE ? len == 1
      : type == CMD_AUDIO_TEST ? len == 1
      : type == CMD_VOLUME ? len == 1
      : type == CMD_RECORD ? len == 1
      : type == CMD_REQ_RECORD ? len == 0
      : type == CMD_VOICE_CONTROL ? len == 1
      : type == CMD_STOP ? len == 0
      : type == CMD_FORWARD ? len == 1
      : type == CMD_BACK ? len == 1
      : type == CMD_LEFT ? len == 1
      : type == CMD_RIGHT ? len == 1
      : type == CMD_PITCH ? len == 1
      : type == CMD_YAW ? len == 1
      : type == CMD_LEFT_SHIFT ? len == 1
      : type == CMD_RIGHT_SHIFT ? len == 1
      : type == CMD_MOVE ? len == MOTION_VECTOR_LEN
      : type == CMD_GIMBAL_VECTOR ? len == GIMBAL_VECTOR_LEN
      : false;
}

// 编译期校验：关键 TYPE 编码与允许长度必须与协议文档一致。
static_assert(CMD_SESSION_INIT == 0xC0, "CMD_SESSION_INIT must map to TYPE 0xC0");
static_assert(CMD_QUERY_SEQ == 0xC1, "CMD_QUERY_SEQ must map to TYPE 0xC1");
static_assert(CMD_REQ_INFO == 0xC2, "CMD_REQ_INFO must map to TYPE 0xC2");
static_assert(CMD_WIFI_MODE == 0xC4, "CMD_WIFI_MODE must map to TYPE 0xC4");
static_assert(CMD_WIFI_STA_CONFIG == 0xC5,
              "CMD_WIFI_STA_CONFIG must map to TYPE 0xC5");
static_assert(CMD_WIFI_AP_CONFIG == 0xC6,
              "CMD_WIFI_AP_CONFIG must map to TYPE 0xC6");
static_assert(CMD_WIFI_STATUS == 0xC7, "CMD_WIFI_STATUS must map to TYPE 0xC7");
static_assert(CMD_INIT_COMMIT == 0xC8, "CMD_INIT_COMMIT must map to TYPE 0xC8");
static_assert(CMD_INIT_STATUS == 0xC9, "CMD_INIT_STATUS must map to TYPE 0xC9");
static_assert(CMD_INIT_FACTORY_RESET == 0xCA,
              "CMD_INIT_FACTORY_RESET must map to TYPE 0xCA");
static_assert(CMD_BLE_CONTROL == 0xCB, "CMD_BLE_CONTROL must map to TYPE 0xCB");
static_assert(CMD_AUDIO_TEST == 0xD0, "CMD_AUDIO_TEST must map to TYPE 0xD0");
static_assert(CMD_VOLUME == 0xD1, "CMD_VOLUME must map to TYPE 0xD1");
static_assert(CMD_RECORD == 0xD2, "CMD_RECORD must map to TYPE 0xD2");
static_assert(CMD_VOICE_CONTROL == 0xD4,
              "CMD_VOICE_CONTROL must map to TYPE 0xD4");
static_assert(CMD_STOP == 0xE0, "CMD_STOP must map to TYPE 0xE0");
static_assert(CMD_FORWARD == 0xE1, "CMD_FORWARD must map to TYPE 0xE1");
static_assert(CMD_MOVE == 0xEB, "CMD_MOVE must map to TYPE 0xEB");
static_assert(CMD_GIMBAL_VECTOR == 0xEC,
              "CMD_GIMBAL_VECTOR must map to TYPE 0xEC");
static_assert(DAT_BAT == 0x80, "DAT_BAT must map to TYPE 0x80");
static_assert(DAT_WIFI_STATUS == 0x86, "DAT_WIFI_STATUS must map to TYPE 0x86");
static_assert(DAT_IR == 0x89, "DAT_IR must map to TYPE 0x89");
static_assert(DAT_PEER_INFO == 0x8A, "DAT_PEER_INFO must map to TYPE 0x8A");
static_assert(DAT_DEVICE_ID == 0x8B, "DAT_DEVICE_ID must map to TYPE 0x8B");
static_assert(DAT_CLIENT_ID == 0x8C, "DAT_CLIENT_ID must map to TYPE 0x8C");
static_assert(DAT_AI_ACTIVATION == 0x8D, "DAT_AI_ACTIVATION must map to TYPE 0x8D");
static_assert(payloadLengthValid(DAT_PEER_INFO, DAT_PEER_INFO_LEN),
              "DAT_PEER_INFO LEN mismatch");
static_assert(!payloadLengthValid(DAT_PEER_INFO, 5),
              "DAT_PEER_INFO LEN mismatch");
static_assert(payloadLengthValid(DAT_IR, DAT_IR_LEN), "DAT_IR LEN mismatch");
static_assert(!payloadLengthValid(DAT_IR, 2), "DAT_IR LEN mismatch");
static_assert(DAT_INIT_STATE == 0x87, "DAT_INIT_STATE must map to TYPE 0x87");
static_assert(payloadLengthValid(DAT_INIT_STATE, DAT_INIT_STATE_LEN),
              "DAT_INIT_STATE LEN mismatch");
static_assert(DAT_MEM == 0x90, "DAT_MEM must map to TYPE 0x90");
static_assert(CMD_PHOTO == 0xCC, "CMD_PHOTO must map to TYPE 0xCC");
static_assert(CMD_PHOTO_STATUS == 0xCD, "CMD_PHOTO_STATUS must map to TYPE 0xCD");
static_assert(DAT_PHOTO_RESULT == 0x9A, "DAT_PHOTO_RESULT must map to TYPE 0x9A");
static_assert(DAT_WIFI_LIST == 0x96, "DAT_WIFI_LIST must map to TYPE 0x96");
static_assert(DAT_CMD_REPLY == 0x9F, "DAT_CMD_REPLY must map to TYPE 0x9F");
static_assert(CMD_WIFI_LIST == 0xCE, "CMD_WIFI_LIST must map to TYPE 0xCE");
static_assert(CMD_WIFI_ADD == 0xCF, "CMD_WIFI_ADD must map to TYPE 0xCF");
static_assert(CMD_WIFI_DELETE == 0xD5, "CMD_WIFI_DELETE must map to TYPE 0xD5");
static_assert(payloadLengthValid(DAT_CMD_REPLY, DAT_CMD_REPLY_LEN),
              "DAT_CMD_REPLY LEN mismatch");
static_assert(!payloadLengthValid(DAT_CMD_REPLY, 3),
              "DAT_CMD_REPLY LEN mismatch");
static_assert(payloadLengthValid(DAT_WIFI_LIST, DAT_WIFI_LIST_HEADER_LEN + 1),
              "DAT_WIFI_LIST LEN mismatch");
static_assert(!payloadLengthValid(DAT_WIFI_LIST, DAT_WIFI_LIST_MAX_LEN + 1),
              "DAT_WIFI_LIST LEN mismatch");
static_assert(DAT_REQ == 0xA0, "DAT_REQ must map to TYPE 0xA0");
static_assert(CMD_EXT == 0x00, "CMD_EXT must map to TYPE 0x00");
static_assert(DAT_ACK == 0x8E, "DAT_ACK must map to TYPE 0x8E");
static_assert(DAT_ACTION_STATE == 0x8F,
              "DAT_ACTION_STATE must map to TYPE 0x8F");
static_assert(payloadLengthValid(CMD_EXT, 2), "CMD_EXT LEN mismatch");
static_assert(payloadLengthValid(CMD_EXT, 252), "CMD_EXT LEN mismatch");
static_assert(!payloadLengthValid(CMD_EXT, 1), "CMD_EXT LEN mismatch");
static_assert(payloadLengthValid(DAT_ACK, DAT_ACK_LEN), "DAT_ACK LEN mismatch");
static_assert(!payloadLengthValid(DAT_ACK, 3), "DAT_ACK LEN mismatch");
static_assert(payloadLengthValid(DAT_ACTION_STATE, DAT_ACTION_STATE_LEN),
              "DAT_ACTION_STATE LEN mismatch");
static_assert(payloadLengthValid(DAT_VIDEO_ENDPOINT, DAT_VIDEO_ENDPOINT_LEN),
              "DAT_VIDEO_ENDPOINT LEN mismatch");
static_assert(payloadLengthValid(DAT_DEVICE_ID, DAT_DEVICE_ID_LEN),
              "DAT_DEVICE_ID LEN mismatch");
static_assert(payloadLengthValid(DAT_CLIENT_ID, DAT_CLIENT_ID_LEN),
              "DAT_CLIENT_ID LEN mismatch");
static_assert(payloadLengthValid(DAT_AI_ACTIVATION, DAT_AI_ACTIVATION_LEN),
              "DAT_AI_ACTIVATION LEN mismatch");
static_assert(LOG_RECORD_BYTES == 3, "LOG record must be TYPE+LEN+param");
static_assert(LOG_MAX_PAYLOAD_BYTES == 98, "LOG payload must fit one 96 B text record");
static_assert(payloadLengthValid(CMD_SESSION_INIT, 1), "LEN mismatch");
static_assert(payloadLengthValid(CMD_STOP, 0), "LEN mismatch");
static_assert(payloadLengthValid(CMD_MOVE, 2), "LEN mismatch");
static_assert(payloadLengthValid(CMD_GIMBAL_VECTOR, 2), "LEN mismatch");
static_assert(!payloadLengthValid(CMD_MOVE, 1), "LEN mismatch");
static_assert(payloadLengthValid(CMD_REQ_INFO, 0), "LEN mismatch");
static_assert(payloadLengthValid(CMD_WIFI_MODE, 1), "LEN mismatch");
static_assert(payloadLengthValid(CMD_WIFI_STA_CONFIG, 96), "LEN mismatch");
static_assert(!payloadLengthValid(CMD_WIFI_STA_CONFIG, 97), "LEN mismatch");
static_assert(!payloadLengthValid(CMD_WIFI_STA_CONFIG, 1), "LEN mismatch");
static_assert(payloadLengthValid(DAT_BAT, 2), "LEN mismatch");
static_assert(payloadLengthValid(DAT_WHEEL, 2), "LEN mismatch");
static_assert(payloadLengthValid(DAT_GIMBAL, DAT_GIMBAL_LEN), "LEN mismatch");
static_assert(payloadLengthValid(DAT_SUB_INFO, DAT_SUB_INFO_LEN), "LEN mismatch");
static_assert(payloadLengthValid(DAT_MEM, DAT_MEM_LEN), "LEN mismatch");
static_assert(payloadLengthValid(DAT_WIFI_STATUS, DAT_WIFI_STATUS_LEN), "LEN mismatch");
static_assert(payloadLengthValid(makeLogType(LOG_ZONE_WARN, LOG_MOD_BLE), 3),
              "LOG frame must carry whole records");
static_assert(payloadLengthValid(makeLogType(LOG_ZONE_WARN, LOG_MOD_TEXT), 4),
              "LOG text record LEN must be valid");

// ==================== PAYLOAD 大端读写 ====================
// 多字节数值一律高字节在前；定点数由调用方先放大再取整。
// 调用方必须保证 payload 至少 2 B；本组函数不做越界检查，可在 ISR 里调用。
inline uint16_t readU16(const uint8_t* payload) {
  return static_cast<uint16_t>(
      (static_cast<uint16_t>(payload[0]) << 8) | payload[1]);
}

inline int16_t readI16(const uint8_t* payload) {
  return static_cast<int16_t>(readU16(payload));
}

inline void writeU16(uint8_t* payload, uint16_t value) {
  payload[0] = static_cast<uint8_t>((value >> 8) & 0xFF);
  payload[1] = static_cast<uint8_t>(value & 0xFF);
}

inline void writeI16(uint8_t* payload, int16_t value) {
  writeU16(payload, static_cast<uint16_t>(value));
}

// CRC-8/ATM：覆盖 HEAD + SEQ + TYPE + LEN + PAYLOAD（到最后一个负载字节）。
// 全工程唯一实现：Cmd / Dat / Log 的出口都调用它，各模块不再重算。
// 参数：data 起点必须是帧首 0xAA；length = 4 + LEN（不含 CRC 自身）。
// 返回：1 B 校验值。纯计算、无锁、不阻塞，可在 ISR 里调用；
// 与接收方向共用同一份实现，避免两处算法漂移导致「自测通过、对端拒帧」。
inline uint8_t crc8(const uint8_t* data, size_t length) {
  uint8_t crc = 0x00;
  for (size_t index = 0; index < length; ++index) {
    crc ^= data[index];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x80) != 0 ? static_cast<uint8_t>((crc << 1) ^ 0x07)
                              : static_cast<uint8_t>(crc << 1);
    }
  }
  return crc;
}

// ==================== 组帧助手（三个帧类共用） ====================
// 帧总长 = 5 + payloadLen；调用方按此长度准备缓冲。
inline constexpr uint16_t frameBytesOf(uint8_t payloadLen) {
  return FRAME_OVERHEAD_BYTES + payloadLen;
}

// 写 HEAD | SEQ | TYPE | LEN，返回帧总长，便于后续填 PAYLOAD。
// 调用方须先自行确认 payloadLen 通过 payloadLengthValid()；
// 本函数不校验长度，也不清 PAYLOAD，PAYLOAD 由调用方按需写入。
// 无锁、无分配、不阻塞，可在 ISR 里调用（缓冲由调用方提供）。
inline uint16_t beginFrame(uint8_t* frame, uint8_t seq, uint8_t type,
                           uint8_t payloadLen) {
  frame[0] = FRAME_HEAD;
  frame[1] = seq;
  frame[2] = type;
  frame[3] = payloadLen;
  return frameBytesOf(payloadLen);
}

// 在帧尾写入 CRC8（覆盖到最后一个 PAYLOAD 字节）。
// 必须在 PAYLOAD 全部写完后调用一次；重复调用会算进半成品字节，帧被对端丢弃。
// 无锁、不阻塞，可在 ISR 里调用。
inline void finishFrame(uint8_t* frame, uint8_t payloadLen) {
  const uint16_t total = frameBytesOf(payloadLen);
  frame[total - 1] = crc8(frame, total - 1);
}

// ==================== 解析定界 ====================
// 从帧头起累计 4 B 后才能读出 LEN；收满 5 + LEN 即为一帧。
// 调用方必须已确认前 4 B 是 HEAD|SEQ|TYPE|LEN；不做 TYPE 合法性检查，
// 解析器应在调用本函数前先用 payloadLengthValid() 拒绝非法 LEN。
inline constexpr uint16_t frameBytesFromHeader(const uint8_t* frame) {
  return frameBytesOf(frame[3]);
}

}  // namespace JiangLingProtocol

#endif  // JIANGLING_PROTOCOL_H
