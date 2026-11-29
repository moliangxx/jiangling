/*
 * comm/subBoard/PeerLink.h —— 主板 ↔ 副板板间链路（UART1）
 *
 * 职责：
 *   收副板的 0xF3 心跳与 0xF4 视频端点，维护「副板在线 / IP / 端口 / 推流标志 / 内存」，
 *   并给出一个单调递增的 revision，供 CommandManager 决定是否补发 DAT_VIDEO_ENDPOINT(0x88)。
 *
 * 边界：
 *   接收 0xF2/0xF3/0xF4/0xF6 维护状态；**2026-11-27 起**支持下发 0xF1（拍照）并匹配 0xF2 回执。
 *   （原文：只做接收与状态维护；0xF0/0xF1 下发与 0xCC 拍照转发当前未实现——该描述已随拍照链路补齐而更新。）
 *   帧格式与 CRC 口径见 总览.md §3.6.3，与 V21 相同：AA | SEQ | TYPE | LEN | PAYLOAD | CRC8。
 *
 * 引脚：
 *   GPIO19 = TX（原 USB D-）、GPIO20 = RX（原 USB D+）。启用后内置 USB-JTAG 不可用，
 *   下载与日志仍走 CH340（UART0，43/44）。见《05-接线文档》§2.14。
 */
#ifndef JIANGLING_PEER_LINK_H
#define JIANGLING_PEER_LINK_H

#include <Arduino.h>

// ==================== 编译期总开关 ====================
// 0 = 不接副板：不初始化 UART1，GPIO19/20 保持复位态，DAT_VIDEO_ENDPOINT 恒报不可用，
//     「初始化完成」不做副板门控（按主板单板就绪）。
// 1 = 接副板：921600 8N1 收板间帧。
// 也可在 platformio.ini 的 build_flags 里用 -DPEER_LINK_ENABLE=1 覆盖。
#ifndef PEER_LINK_ENABLE
#define PEER_LINK_ENABLE 0
#endif

namespace PeerLink {

constexpr uint8_t PIN_TX = 19;
constexpr uint8_t PIN_RX = 20;
constexpr uint32_t BAUD = 921600;

// 单帧 PAYLOAD 上限：0xF1 是 1 + 96 B。
constexpr uint8_t PEER_MAX_PAYLOAD = 97;

bool begin();

// 本编译单元是否启用了板间链路（PEER_LINK_ENABLE=1）。
bool enabled();

// 主循环调用：把串口字节喂进解析器，并做心跳超时判定。
void update(uint32_t nowMs);

// 副板是否在线（连续 2 帧有效 0xF3；600 ms 无心跳即离线）。
bool online();

// 副板就绪：在线 + 已收到端点 + 0xF3.flags.bit2（总览 §3.6.3.1）。
bool ready();

// 副板阶段：0=离线、1=在线、2=在线且视频端点可用（对应 0x87.peerStage）。
uint8_t peerStage();

// 视频端点是否可用（在线且收到过有效 0xF4）。
bool endpointAvailable();

// 端点信息；不可用时 ip 全 0、port 0。
void endpoint(uint8_t ip[4], uint16_t* port);

// 副板心跳里的 flags（PEER_FLAG_*），离线时为 0。
uint8_t flags();

// 副板内存（0xF3 心跳 [4~9]）：KB；无 PSRAM 时 psramFreeKb() 为 0xFFFF。
uint16_t psramFreeKb();
uint16_t heapFreeKb();
uint16_t heapTotalKb();

// 副板运行时硬件容量（0xF6 [0~3]，MB）；未收到为 0（App 显示「—」）。
uint16_t subFlashMb();
uint16_t subPsramMb();

// 诊断计数（2026-11-27）：实机无串口时经 LOG 文本帧送到 App，判断 UART 是否真的收到帧。
uint32_t rxFrames();
uint32_t crcErrors();
uint8_t lastFrameType();

// ==================== 板间命令下发（0xF1 → 0xF2，2026-11-27）====================
// 单条在途命令：发出后每 PEER_CMD_RETRY_MS 重发一次，最多 PEER_CMD_MAX_SENDS 次；
// 收到同 SEQ + 同 cmd 的 0xF2 即完成；超过 PEER_CMD_TIMEOUT_MS 未回执记超时。
// 只保留 1 条在途命令（当前只有拍照，足够）。
struct CmdResult {
  bool valid;                 // true = 有一条结果待取（取走后清 false）
  uint8_t seq;                // 下发时用的板间 SEQ（原样回显）
  uint8_t cmd;                // 命令字（0xCC 拍照）
  uint8_t status;             // 0xF2 status：3=完成、5=忙、6=不支持；0xFE=本机超时
  uint8_t len;                // 0xF2 整段 PAYLOAD 长度（拍照为 18）
  uint8_t payload[PEER_MAX_PAYLOAD];
};

// 下发一条命令；返回 false = 未启用 / 未就绪 / 已有在途命令。
bool sendCmd(uint8_t cmd, uint8_t seq);

// 取走一条结果；没有则返回 false。
bool takeCmdResult(CmdResult* out);

// 是否有在途命令（未回执、未超时）。
bool cmdPending();

// 状态变化计数：在线 / 离线 / 就绪 / IP / 端口任一变一次 +1，供事件型上报比对。
uint8_t revision();

}  // namespace PeerLink

#endif  // JIANGLING_PEER_LINK_H
