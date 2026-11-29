/*
 * comm/CommManager.cpp —— 通信层启动与轮询编排
 *
 * 顺序与迁移前 main.cpp 完全一致：
 *   setup：Wifi.begin() →（其余硬件）→ CommandMgr.begin() → …→ Voice.begin()
 *   loop ：CommandMgr.update() → Wifi.update() → Voice.update()
 */
#include "CommManager.h"

#include "cmd/CommandManager.h"
#include "wifi/Voice.h"
#include "wifi/Wifi.h"

bool CommManager::begin() {
  // WiFi 是唯一通道：上电默认作 STA 连手机热点（jianglingApp，常量凭据、不持久化）；
  // AP 只在连续 3 次退避重连失败后兜底（jianglingApp / 192.168.4.1）。
  return Wifi.begin(nullptr, nullptr);
}

void CommManager::beginPipeline() {
  CommandMgr.begin();
}

void CommManager::beginVoice() {
  // WiFi 尚未就绪时 bind 失败也无妨，Voice::update() 会按 500 ms 重试。
  Voice::begin();
}

void CommManager::update() {
  // 命令执行器：运动超时自停 + 0xC8 换网推进 + DAT 调度。
  CommandMgr.update();
  // WiFi 主通道：TCP 8080 一条连接收发命令与 DAT_ACK/LOG/DAT（UDP 8081 为历史兼容入口）。
  Wifi.update();
  // 语音通道：UDP 8888 收包、抖动缓冲播放与会话状态机。
  Voice::update();
}

CommManager Comm;
