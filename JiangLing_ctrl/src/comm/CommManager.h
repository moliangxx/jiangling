/*
 * comm/CommManager.h —— 远程通信管理类（comm 层统筹）
 *
 * 职责：
 *   1. 统一通信子模块的启动顺序与主循环轮询：
 *      wifi（TCP 8080 / UDP 8081 / UDP 8888 通道）、cmd（接收与解析命令）、
 *      dat（命令执行结果回传）、log（异常与日志推送）、peer（副板链路）；
 *   2. 对外只暴露 begin / update：main 不直接依赖 Wifi / Voice / Cmd 的细节。
 *
 * 分工红线（comm 内部）：
 *   cmd 只收命令与分发；执行结果一律走 dat；异常状况一律走 log，两者不混。
 *
 * 边界：
 *   不做协议解析、不执行命令；本类只负责编排与生命周期。
 */
#ifndef JIANGLING_COMM_MANAGER_H
#define JIANGLING_COMM_MANAGER_H

class CommManager {
  public:
    // WiFi 连接：STA 优先（失败退避重连），连续失败后兜底 AP。
    bool begin();

    // 命令执行链（Cmd → CommandManager）在此就绪；需在 Motion.begin() 之后调用。
    void beginPipeline();

    // 语音轻量帧通道（UDP 8888）；需在音频就绪后调用。
    void beginVoice();

    // 主循环调用：命令执行/DAT 调度 → WiFi 收发 → 语音通道，全程非阻塞。
    void update();
};

extern CommManager Comm;

#endif  // JIANGLING_COMM_MANAGER_H
