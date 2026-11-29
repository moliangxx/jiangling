package com.example.jiangling.data.command

import com.example.jiangling.data.log.WireLog
import com.example.jiangling.util.M

/**
 * ======================================================================
 *  CommandBuilder —— 第③层：命令发送（结构化命令 → 字节帧 → 连接层）
 * ======================================================================
 *
 *  【职责】
 *    - 维护全 App 唯一的 CMD SEQ（协议要求 App 侧 SEQ 唯一）；
 *    - 把结构化参数组装成 PAYLOAD，再交给连接层唯一的发送出口；
 *    - 流式帧（`0xEB` 运动 / `0xEC` 云台）固定 `[a][b]` 两字节 int8，越界直接夹取。
 *
 *  【不负责】
 *    - socket / 连接生命周期（[com.example.jiangling.wifi.WifiManager]）；
 *    - 字节 ⇄ 帧（[com.example.jiangling.data.frame.FrameCodec]）；
 *    - 命令记录、待确认队列、ACK 超时（数据层 `DeviceDataCenter`）。
 *
 *  【日志】没注入出口、或出口拒绝时打 `DROP ...`，与连接层的 `TX/DROP` 同一口径。
 */
class CommandBuilder {

    /** 发送出口：由 MainViewModel 注入唯一连接层的编码+入队（`wifi.send`） */
    var transport: ((kindType: Int, payload: ByteArray, seq: Byte) -> Boolean)? = null

    /** 原始字节出口：ACK 等不走命令记录的帧 */
    var rawTransport: ((bytes: ByteArray) -> Boolean)? = null

    private var seqCounter: Byte = 0

    /**
     * 新链路重置（2026-11-26）：命令序号归零，下一条 `nextSeq()` 从 1 开始。
     * 重连规则改为「直接丢弃」后，端点不再跨连接保留旧 SEQ 去重窗口。
     */
    fun resetSeq() {
        seqCounter = 0
    }

    /** 下一个 CMD SEQ：1~255 循环（0 留给会话握手 `0xC0`） */
    fun nextSeq(): Byte {
        seqCounter = if (seqCounter >= 255) 1 else (seqCounter + 1).toByte()
        return seqCounter
    }

    /** 发一条命令帧。返回 true = 已交给连接层。 */
    fun send(kindType: Int, payload: ByteArray, seq: Byte = nextSeq()): Boolean {
        val out = transport
        if (out == null) {
            WireLog.log(
                "DROP no-transport TYPE=0x%02X SEQ=%d LEN=%d PAYLOAD=%s"
                    .format(typeOf(kindType), seq.toInt() and 0xFF, payload.size, WireLog.hex(payload))
            )
            return false
        }
        val accepted = out(kindType, payload, seq)
        if (!accepted) {
            WireLog.log(
                "DROP rejected TYPE=0x%02X SEQ=%d LEN=%d PAYLOAD=%s"
                    .format(typeOf(kindType), seq.toInt() and 0xFF, payload.size, WireLog.hex(payload))
            )
        }
        return accepted
    }

    /** 已编好字节的帧（ACK 等）：交给同一条连接 */
    fun sendRaw(bytes: ByteArray): Boolean {
        val out = rawTransport
        if (out == null) {
            WireLog.log("DROP no-raw-transport FRAME=${WireLog.hex(bytes)}")
            return false
        }
        return out(bytes)
    }

    /**
     * 两轴矢量 PAYLOAD：越界直接夹取，不报错（流式命令的约定）。
     *
     * 2026-11-28：`0xEB`/`0xEC` 的组装统一收口到 [com.example.jiangling.data.DeviceDataCenter]，
     * 因为它要**先拿到真实载荷才能入库**（记录里 TYPE + 16 进制载荷都要有）。
     * 原来这里的 `sendMove` / `sendGimbalVector` 会绕过命令记录，正是「记录里只剩停止」的根因，
     * 已删除，避免再出现第二条组装路径。
     */
    fun vectorPayload(a: Int, b: Int): ByteArray = byteArrayOf(
        a.coerceIn(-100, 100).toByte(),
        b.coerceIn(-100, 100).toByte()
    )

    private fun typeOf(kindType: Int): Int = M.typeOf(M.KIND_CMD, kindType).toInt() and 0xFF
}