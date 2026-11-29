/*
 * ai/AiManager.cpp —— 语音 / AI 总管理类
 *
 * 音频底层（Speaker / Mic）与 AI 链路的启动顺序、失败回滚都在这里收口；
 * 对 main 只暴露 begin() / update() 两个入口。
 */
#include "AiManager.h"

#include "AiLink.h"

void AiManager::begin() {
  // 先起音频底层（音响 → 麦克风 → 采集泵），失败只记日志，不阻断 AI 任务。
  Audio.begin();
  // 再拉起 AI 握手链路（独立任务：WiFi → OTA → WSS），不阻塞主循环。
  AiLink::begin();
}

void AiManager::update() {
  Audio.update();
}

bool AiManager::isStarted() const {
  return AiLink::isStarted();
}

void AiManager::wake() {
  AiLink::wake();
}

void AiManager::closeSession() {
  AiLink::closeSession();
}

void AiManager::requestAbort() {
  AiLink::requestAbort();
}

String AiManager::clientId() const {
  return AiLink::clientId();
}

String AiManager::activationCode() const {
  return AiLink::activationCode();
}

AiManager Ai;
