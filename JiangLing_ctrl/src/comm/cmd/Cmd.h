/*
 * Cmd.h —— 上行 CMD / CMD_EXT 解析 / 去重 / 分发 / DAT_ACK 回执（JiangLing AI，V22 帧协议）
 *
 * 职责：
 *   1. 接收已通过 CRC 校验的 CMD 帧：校验 SEQ=0 约定、会话状态、参数范围；
 *   2. 按 App 侧 CMD 的 SEQ 做 64 条去重窗口判定，重复帧仍回 DAT_ACK reason=0，不重复执行；
 *   3. 每条合法 CMD 在校验通过后、调用 handler 之前立即把 DAT_ACK(0x8E) 入 Dat 队列，
 *      保证「收到即回、不等执行」；校验失败按 reason 1~5 回执；
 *   4. 命令主体通过 ActionHandler 回调交给调用方，本类不碰音频/屏幕/电机；
 *      执行结果不再用回执状态码表达，确有异步终态时由调用方补 DAT_ACTION_STATE(0x8F)；
 *   5. CMD_EXT(0x00) 走独立分派表：payload = [familyId][flags][args...]，
 *      当前没有登记任何 familyId，未登记一律回 DAT_ACK reason=3。
 *
 * 设计约束：
 *   1. 回执走 Dat 队列，SEQ 用 DAT 自己的计数器，与其它 DAT 帧共用出口；
 *   2. 本类只维护去重表、会话状态与「待补发信息/待执行动作」两个标志；
 *   3. 去重表与会话状态只在本类维护，调用方不保留副本；
 *   4. add() 在事件出队后的主循环里调用，**不可在 ISR 调用**。
 */
#ifndef COMMAND_H
#define COMMAND_H

#include <Arduino.h>

#include "../../config/Protocol.h"

// CMD 去重窗口（条），覆盖最近 64 条已执行命令的 SEQ。
constexpr uint8_t CMD_DEDUPLICATION_SIZE = 64;

class Command {
  public:
    // 命令主体回调：只负责执行，不再返回状态码。
    // seq 是这一帧 CMD 的 SEQ，原样回传（0xC8 的延后完成回执要用它）；
    // context 为 setActionHandler 注入的上下文，原样回传；
    // payload/payloadLength 已通过 CRC 与 payloadLengthValid() 校验，
    // 长度可能为 0，实现方不得在 payloadLength==0 时读 payload[0]。
    // 该回调在 add() 的调用线程（主循环任务）里同步执行，**不得阻塞**。
    using ActionHandler = void (*)(void* context,
                                   uint8_t seq,
                                   uint8_t cmdType,
                                   const uint8_t* payload,
                                   uint8_t payloadLength);

    // CMD_EXT 分派回调：familyId 已登记时才会被调用。
    // args/argsLength 是 payload[2..]（familyId/flags 之后的参数），可能为 0 长度。
    using ExtHandler = void (*)(void* context,
                                uint8_t seq,
                                uint8_t familyId,
                                const uint8_t* args,
                                uint8_t argsLength);

    Command();

    // 注入命令主体执行函数（CommandManager 在 begin() 里注册一次）。
    // 不阻塞，非线程安全，只能在开始收帧之前调用。
    void setActionHandler(ActionHandler handler, void* context);

    // 注入动作命令回调（MotionManager 在 begin() 里注册一次）。
    // 动作类命令（见 isActionType）走这里，其余仍走 setActionHandler；
    // 两个回调都在 add() 的同一调用栈同步执行，不排队、不等待。
    void setMotionHandler(ActionHandler handler, void* context);

    // 登记一个 CMD_EXT familyId 处理函数（当前没有登记任何 familyId）。
    // 表满或默认占位时返回 false；非线程安全，只能在开始收帧之前调用。
    bool registerExtHandler(uint8_t familyId, ExtHandler handler, void* context);

    // 处理一帧 CMD（调用方已完成 CRC 校验与 LEN 合法性判定）。
    // seq: App 的帧序号，0 只允许 CMD_SESSION_INIT；
    // cmdType: 整字节 TYPE，未登记类型回 DAT_ACK reason=3；
    // payload/payloadLength: 已校验的负载，不得为 nullptr（除长度为 0）。
    // 失败路径：只回对应 DAT_ACK（reason != 0）并写 W 日志，不抛错。
    // 非阻塞，但会同步调用 ActionHandler；**不可在 ISR 调用**。
    void add(uint8_t seq, uint8_t cmdType, const uint8_t* payload,
             uint8_t payloadLength);

    // 补发一条 DAT_ACTION_STATE(0x8F)（异步执行结果，不属于 add() 的同步回执）。
    // 当前用于：0xC8 换网完成、云台命令被拒。队列满返回 false，由调用方下一轮重试。
    // 非阻塞，不可在 ISR 调用。
    bool pushActionState(uint8_t seq, uint8_t cmdType, uint8_t state,
                         uint8_t reason);

    // 取走「握手成功后补一轮 DAT_INFO」标志（一次性）。
    // Wifi 在 DAT_ACK 写完后调用，随后由 CommandMgr.sendDeviceInfoRound() 补齐。
    bool consumeInfoRound();

    // 取走「命令已回执、需要执行待办动作」标志（一次性）。
    // Wifi 在 DAT_ACK 写完后调用，再交给 CommandMgr.applyPendingActions()。
    bool consumeApplyPending();

    // 复位去重窗口与待补发标志（不改会话状态，也不重置 SEQ）。
    // 用于连接建立/断开；非阻塞，不可在 ISR 调用。
    void clear();

    // 连接建立/断开时调用：会话回到「未握手」状态。
    // 只置会话标志与清去重窗口；非阻塞，不可在 ISR 调用。
    void resetSession();

    // 会话是否已通过 CMD_SESSION_INIT 握手。只读，可在任意任务调用（单字节读）。
    bool isSessionReady() const;

  private:
    struct ExtEntry {
      uint8_t familyId;
      ExtHandler handler;
      void* context;
    };

    // 动作类命令判定：调速、方向、执行类统一走 ActionHandler（动作层）。
    static bool isActionType(uint8_t cmdType);
    void handleSessionInit(uint8_t seq, const uint8_t* payload);
    void handleQuerySeq(uint8_t seq, const uint8_t* payload);
    void handleExt(uint8_t seq, const uint8_t* payload, uint8_t payloadLength);
    bool isRecent(uint8_t seq) const;
    void remember(uint8_t seq);
    void clearDedup();
    bool pushDatAck(uint8_t seq, uint8_t cmdType, uint8_t reason);

    // 最近 64 条已成功处理的 CMD SEQ（只对 CMD 判重）。
    uint8_t _recentSeqs[CMD_DEDUPLICATION_SIZE];
    uint8_t _recentCount;
    uint8_t _recentIndex;

    // 会话状态：isInit 在 setup()/复位后为 true，收到第一条普通 CMD 后置 false。
    bool _isInit;
    bool _isSessionInitialized;

    // 一次性待办标志（由 Wifi 在回执写出后取走）。
    bool _infoRoundPending;
    bool _applyPending;

    ActionHandler _handler;
    void* _context;

    // 动作类命令回调（MotionManager）；与 _handler 同签名，按 TYPE 分流。
    ActionHandler _motionHandler;
    void* _motionContext;

    // CMD_EXT familyId 分派表；当前为空，收到未登记 familyId 全部回 reason=3。
    ExtEntry _extEntries[JiangLingProtocol::CMD_EXT_FAMILY_CAPACITY];
    uint8_t _extCount;
    uint32_t _extDropLogMs;
};

// 全局命令处理器：在 Cmd.cpp 中创建一次，供 WiFi 解析循环调用。
extern Command Cmd;

#endif  // COMMAND_H
