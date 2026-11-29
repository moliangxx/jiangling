package com.example.jiangling.data.log

import android.util.Log
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * ======================================================================
 *  WireLog —— App 侧唯一日志总线（收发取证用）
 * ======================================================================
 *
 *  为什么要它：真机上"推轮盘没反应"必须能直接看到**实际发出的字节**，
 *  而不是去命令记录里猜（轮盘的 0xEB 流式帧刻意不落库，那里只有松手补的 0xE0）。
 *
 *  【去向】两条同时走：
 *    1) Logcat，TAG = `JiangLingWire`（`adb logcat -s JiangLingWire`）；
 *    2) 进程内环形缓冲（最近 [MAX_LINES] 行），调试页「收发日志（实时）」直接显示。
 *
 *  【写入方】连接层（TX/RX 帧）、视频层（分段 hop）、手势层（方位采样）。
 *  本类只负责记录，不做任何业务判断。
 */
object WireLog {

    private const val TAG = "JiangLingWire"

    /** 调试页最多展示的行数（多了会拖慢 Compose，够定位即可） */
    private const val MAX_LINES = 300

    private val timeFormat = SimpleDateFormat("HH:mm:ss.SSS", Locale.US)

    private val buffer = ArrayDeque<String>(MAX_LINES)

    private val _lines = MutableStateFlow<List<String>>(emptyList())

    /** 最新在末尾；调试页自己决定怎么排序 */
    val lines: StateFlow<List<String>> = _lines.asStateFlow()

    /**
     * 落库回调（2026-11-26）。
     *
     * 原来 [log] 只写 Logcat + 内存环，调试页能看到、数据库里一条都没有，进程一退就没了。
     * 由 `DeviceDataCenter` 在 init 时注入：同一条流按 level 批量写进 Room，
     * 做到「调试页看到什么，日志页/重启后就能查到什么」。
     */
    @Volatile
    var sink: ((level: String, content: String) -> Unit)? = null

    @Synchronized
    fun log(line: String) {
        val stamped = "${timeFormat.format(Date())} $line"
        Log.d(TAG, stamped)
        while (buffer.size >= MAX_LINES) buffer.removeFirst()
        buffer.addLast(stamped)
        _lines.value = buffer.toList()
        val level = when {
            line.startsWith("E ") -> com.example.jiangling.util.M.LOG_LEVEL_ERROR
            line.startsWith("W ") -> com.example.jiangling.util.M.LOG_LEVEL_WARNING
            line.startsWith("I ") -> com.example.jiangling.util.M.LOG_LEVEL_INFO
            else -> com.example.jiangling.util.M.LOG_LEVEL_DEBUG
        }
        sink?.invoke(level, line)
    }

    @Synchronized
    fun clear() {
        buffer.clear()
        _lines.value = emptyList()
    }

    /** 无符号十六进制，空格分隔；空数组返回 "-" */
    fun hex(bytes: ByteArray, offset: Int = 0, size: Int = bytes.size - offset): String {
        if (size <= 0) return "-"
        val end = (offset + size).coerceAtMost(bytes.size)
        val sb = StringBuilder((end - offset) * 3)
        for (i in offset until end) {
            val v = bytes[i].toInt() and 0xFF
            if (sb.isNotEmpty()) sb.append(' ')
            sb.append(HEX[v ushr 4]).append(HEX[v and 0x0F])
        }
        return sb.toString()
    }

    private val HEX = "0123456789ABCDEF".toCharArray()
}
