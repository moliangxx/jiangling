package com.example.jiangling.data.frame

/**
 * ======================================================================
 *  报文对象（协议 22：App 接收方向只有 LOG / DAT 两类）
 * ======================================================================
 *
 * 一条报文 = SEQ + TYPE + PAYLOAD；KIND（大类）由 TYPE 的高 2 bit 决定，**KIND 只表示方向**：
 *  - `KIND_CMD`（0xC0~0xEF）与 `KIND_CMD_EXT`（0x00~0x3F）只允许 App → 板，接收方向出现即非法；
 *  - `KIND_LOG`（0x40~0x7F）只允许板 → App；
 *  - `KIND_DAT` 双向，`0x80~0xAF` 只下行、`0xB0~0xBF` 只上行。
 *
 * 低 6 位相同不代表同一条帧（例如 `0x00 CMD_EXT` 与旧 `0x00 ACK_RESULT` 同号不同义），
 * 所以方向必须先看 KIND，禁止按 `TYPE & 0x3F` 直接分派。
 *
 * 协议 22：`AA | SEQ | TYPE | LEN | PAYLOAD(LEN) | CRC8`，帧总长 = 5 + LEN。
 */
sealed class Frame {
    abstract val seq: Byte

    /** TYPE 的低 6 bit（KIND_TYPE）；LOG 帧没有单一 TYPE，固定返回 -1 */
    abstract val kindType: Int

    /**
     * 日志（只有小车会推，App 端不产生）。
     * PAYLOAD 里是若干条 `[记录TYPE 1B][记录LEN 1B][数据]`，条数可变（最多 8 条、无空槽）。
     */
    data class Log(
        override val seq: Byte,
        val records: List<LogRecord>,
        /** 原始记录区（整段 PAYLOAD），用于保留原始字节、排查码表不同步 */
        val raw: ByteArray
    ) : Frame() {
        override val kindType: Int get() = -1
    }

    /** 数据上报（板 → App，`0x80~0xAF`）；回执 `0x8E` / 执行状态 `0x8F` 也走这一类 */
    data class Dat(
        override val seq: Byte,
        override val kindType: Int,
        val payload: ByteArray
    ) : Frame()
}

/**
 * 一条 LOG 记录：记录 TYPE（等级 + 模块）+ 数据。
 *
 * - [text] != null：2026-11-27 起的自由文本记录，记录 LEN >= 2，数据按 UTF-8 解码；
 * - [text] == null：旧的「码」记录，记录 LEN == 1，[param] 是唯一的数据字节。
 */
data class LogRecord(val type: Byte, val param: Byte, val text: String? = null)
