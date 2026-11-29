package com.example.jiangling.wifi

import com.example.jiangling.data.frame.Frame
import com.example.jiangling.data.frame.FrameCodec
import com.example.jiangling.data.log.WireLog
import com.example.jiangling.util.M
import java.io.OutputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Socket
import java.net.SocketTimeoutException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * ======================================================================
 *  WifiManager —— 【管理者】WiFi 收发解析管理者
 * ======================================================================
 *
 *  【拓扑】手机与主板连同一个热点，双方同网段。命令下行、DAT/LOG 上行
 *  全部走**同一条 TCP 长连接**（`M.CTRL_PORT` = 8080）。
 *
 *  【为什么只留 TCP】
 *    - TCP 8080 没有应用层重传：会话握手 `0xC0` 丢一次，固件 `Cmd` 的会话门禁就会
 *      把之后所有非 STOP 命令整条丢弃（`Cmd.cpp:133`），而 `0xE0` 不受门禁
 *      限制照常执行——这正是"推什么都是停"的失效模式；
 *    - 固件 `serveLan → processRxData → parseRxBuffer` 本来就接受 TCP 上的 CMD，
 *      回程 ACK 也写回同一客户端，因此下行不需要另开通道。
 *
 *  【对外只暴露】
 *    - [sendCommand] / [sendRaw]：结构化命令 → 帧类编码 → 唯一 socket；
 *    - [attach] / [detach] / [currentState]：唯一连接的生命周期与状态；
 *    - 帧回调 + 日志（[WireLog]）。
 *  页面不碰 socket、不建第二条连接。
 *
 *  【收】字节流 → [FrameCodec]（帧类）→ 帧回调（数据类见 `DeviceDataCenter`）。
 *
 *  【日志】每次发送打 `TX TYPE/LEN/PAYLOAD`，每收到一帧打 `RX TYPE/LEN/PAYLOAD`，
 *  发不出去打 `DROP reason=...`，同时进 Logcat（TAG `JiangLingWire`）与调试页。
 *
 *  【线程】attach/detach/send 可在主线程调用；连接、读循环、写循环都在 IO。
 */
enum class LinkState {
    /** 还没有板子地址（未配网 / 未收到 0x87 广播） */
    IDLE,

    /** 正在连（含自动重连） */
    CONNECTING,

    /** 可用：唯一 TCP 长连接已建立 */
    READY,

    /** 不可用：等退避后自动重连 */
    DOWN
}

class WifiManager(
    private val scope: CoroutineScope,
    private val onFrame: (Frame) -> Unit,
    private val onState: (LinkState, String) -> Unit
) {

    /** 当前状态（供内部/调试读取；UI 请用 MainViewModel.commandChannel） */
    @Volatile
    var currentState: LinkState = LinkState.IDLE
        private set

    /** 当前目标地址；null = 未配置 */
    @Volatile
    private var targetIp: String? = null

    /** 代次：attach/detach 时自增，旧循环的迟到回调不会覆盖新状态 */
    @Volatile
    private var generation = 0

    @Volatile
    private var socket: Socket? = null

    @Volatile
    private var output: OutputStream? = null

    private var loopJob: Job? = null

    /**
     * 发送队列：写 socket 不能在主线程做（Android 会抛 NetworkOnMainThreadException），
     * 触摸回调只入队，由 [senderJob] 在 IO 线程按顺序写出。
     */
    private val sendQueue = Channel<ByteArray>(SEND_QUEUE_CAPACITY)

    private val senderJob: Job = scope.launch(Dispatchers.IO) {
        for (frame in sendQueue) {
            if (currentState != LinkState.READY) {
                logFrame("DROP not-ready", frame)
                continue
            }
            val stream = output
            if (stream == null) {
                logFrame("DROP no-stream", frame)
                continue
            }
            try {
                stream.write(frame)
                stream.flush()
                logFrame("TX", frame)
            } catch (e: Exception) {
                logFrame("TX-FAIL ${e.message ?: e.javaClass.simpleName}", frame)
                publish(LinkState.DOWN, "命令写入失败：${e.message ?: e.javaClass.simpleName}")
                synchronized(this@WifiManager) { closeSockets() }
            }
        }
    }

    /** 回程是字节流，需要自己定界；复用协议层同一个解析器 */
    private val codec = FrameCodec(
        onFrame = { frame ->
            logReceived(frame)
            onFrame(frame)
        },
        onError = { reason -> WireLog.log("RX-DROP $reason") }
    )

    // ==================== 对外入口 ====================

    /**
     * 指定主板地址并（重新）建立唯一长连接。地址没变且链路未判死时不重建。
     * 地址来自 `0x87 DAT_INIT_STATE`，这里不猜、不写死。
     */
    fun attach(ip: String) {
        synchronized(this) {
            if (ip == targetIp && currentState != LinkState.DOWN) return
            targetIp = ip
            generation++
            closeSockets()
            loopJob?.cancel()
            val gen = generation
            loopJob = scope.launch(Dispatchers.IO) { runLoop(ip, gen) }
        }
    }

    /** 断开并回到 IDLE（例如板子地址变成 0.0.0.0） */
    fun detach() {
        synchronized(this) {
            targetIp = null
            generation++
            closeSockets()
            loopJob?.cancel()
            loopJob = null
            publish(LinkState.IDLE, "未配置板子地址")
        }
    }

    /**
     * 发一条命令：结构化参数在这里编成帧（帧类），再入发送队列。
     * 调用方（命令类/ViewModel）不需要碰字节。
     */
    fun sendCommand(kindType: Int, payload: ByteArray, seq: Byte): Boolean {
        val frame = FrameCodec.encodeFrame(M.KIND_CMD, kindType, seq, payload)
        if (frame == null) {
            WireLog.log(
                "DROP encode-null TYPE=0x%02X LEN=%d PAYLOAD=%s"
                    .format(M.typeOf(M.KIND_CMD, kindType).toInt() and 0xFF, payload.size, WireLog.hex(payload))
            )
            return false
        }
        return send(frame)
    }

    /** 已编好字节的原始帧：入发送队列 */
    fun sendRaw(bytes: ByteArray): Boolean = send(bytes)

    /**
     * 发一条扩展命令（`CMD_EXT`，线上 TYPE `0x00`）：`[familyId][flags][args...]`。
     *
     * 目前只有 `familyId=1` 稳定数据推送开关（`数据.md` §3.6）：
     * `flags` 默认 0（不要回执），`args=[op]`。
     */
    fun sendExtCommand(familyId: Int, flags: Int, args: ByteArray, seq: Byte): Boolean {
        val payload = ByteArray(2 + args.size)
        payload[0] = familyId.toByte()
        payload[1] = flags.toByte()
        args.copyInto(payload, destinationOffset = 2)
        val frame = FrameCodec.encodeFrame(M.KIND_CMD_EXT, M.CMD_EXT, seq, payload)
        if (frame == null) {
            WireLog.log(
                "DROP encode-null CMD_EXT family=%d LEN=%d".format(familyId, payload.size)
            )
            return false
        }
        return send(frame)
    }

    /**
     * 发一帧命令（TCP 8080，同一条长连接）。
     *
     * @return true = 已排队；false = 通道不可用或队列已满（调用方应放弃本帧并提示）
     */
    private fun send(frame: ByteArray): Boolean {
        if (currentState != LinkState.READY) {
            logFrame("DROP not-ready", frame)
            return false
        }
        val queued = sendQueue.trySend(frame)
        if (!queued.isSuccess) {
            logFrame("DROP queue-full", frame)
            return false
        }
        return true
    }

    // ==================== 连接 / 重连循环 ====================

    private suspend fun runLoop(ip: String, gen: Int) {
        var attempt = 0
        while (scope.isActive) {
            if (gen != generation) return
            attempt++
            publish(LinkState.CONNECTING, "正在连接 $ip", gen)

            val address = runCatching { InetAddress.getByName(ip) }.getOrNull()
            if (address == null) {
                publish(LinkState.DOWN, "板子地址无效：$ip", gen)
                delay(retryDelay(attempt))
                continue
            }

            val newSocket = runCatching {
                Socket().apply {
                    tcpNoDelay = true
                    connect(InetSocketAddress(address, M.CTRL_PORT), CONNECT_TIMEOUT_MS)
                    soTimeout = READ_TIMEOUT_MS
                }
            }.getOrNull()
            if (newSocket == null) {
                publish(LinkState.DOWN, "TCP ${M.CTRL_PORT} 未建立", gen)
                delay(retryDelay(attempt))
                continue
            }
            val newOutput = runCatching { newSocket.getOutputStream() }.getOrNull()
            if (newOutput == null) {
                runCatching { newSocket.close() }
                publish(LinkState.DOWN, "TCP 输出流不可用", gen)
                delay(retryDelay(attempt))
                continue
            }

            synchronized(this) {
                socket = newSocket
                output = newOutput
            }
            codec.reset()
            attempt = 0
            WireLog.log("LINK READY ${ip}:${M.CTRL_PORT}（单 TCP 长连接，TX/RX 同一条）")
            publish(LinkState.READY, "WiFi 直连 $ip", gen)

            readStream(newSocket)
            if (gen != generation) return
            closeSockets()
            WireLog.log("LINK DOWN ${ip}:${M.CTRL_PORT}（回程断开或长时间无数据）")
            publish(LinkState.DOWN, "TCP 连接断开或长时间无数据", gen)
            attempt++
            delay(retryDelay(attempt))
        }
    }

    /**
     * 读 TCP 字节流。
     *
     * 读超时不算立刻失败（DAT/LOG 有合批空档），连续 [STALE_LIMIT] 次都没有任何字节
     * 才判「长时间收不到数据」并返回，交给外层重连。
     */
    private suspend fun readStream(streamSocket: Socket) = withContext(Dispatchers.IO) {
        val input = try {
            streamSocket.getInputStream()
        } catch (_: Exception) {
            return@withContext
        }
        val buffer = ByteArray(READ_BUFFER_BYTES)
        var stale = 0
        while (!streamSocket.isClosed) {
            val count = try {
                input.read(buffer)
            } catch (_: SocketTimeoutException) {
                stale++
                if (stale >= STALE_LIMIT) return@withContext
                continue
            } catch (_: Exception) {
                return@withContext
            }
            if (count < 0) return@withContext
            stale = 0
            codec.receive(buffer.copyOf(count))
        }
    }

    // ==================== 内部工具 ====================

    private fun publish(next: LinkState, reason: String, gen: Int = generation) {
        if (gen != generation && next != LinkState.IDLE) return
        if (currentState == next && next != LinkState.DOWN) return
        currentState = next
        onState(next, reason)
    }

    private fun closeSockets() {
        output = null
        runCatching { socket?.close() }
        socket = null
    }

    /** 退避：1 s / 2 s / 4 s / 8 s 封顶，一直重试不放弃 */
    private fun retryDelay(attempt: Int): Long {
        val shift = (attempt - 1).coerceIn(0, 3)
        return (BASE_RETRY_MS shl shift).coerceAtMost(MAX_RETRY_MS)
    }

    /** 发送侧日志：帧头 / TYPE / LEN / 全 PAYLOAD / 完整字节，一次打全 */
    private fun logFrame(tag: String, frame: ByteArray) {
        if (frame.size < M.FRAME_OVERHEAD) {
            WireLog.log("$tag RAW=${WireLog.hex(frame)}")
            return
        }
        val type = frame[2].toInt() and 0xFF
        val len = frame[M.LEN_OFFSET].toInt() and 0xFF
        val payloadSize = minOf(len, frame.size - M.FRAME_OVERHEAD)
        val payload = WireLog.hex(frame, M.FRAME_OVERHEAD - 1, payloadSize)
        WireLog.log(
            "$tag TYPE=0x%02X SEQ=%d LEN=%d PAYLOAD=%s FRAME=%s"
                .format(type, frame[1].toInt() and 0xFF, len, payload, WireLog.hex(frame))
        )
    }

    /** 接收侧日志：只解析出来的完整帧才打，半帧/坏帧由 codec 的 onError 记录 */
    private fun logReceived(frame: Frame) {
        val type: Int
        val payload: ByteArray
        when (frame) {
            is Frame.Dat -> {
                type = M.typeOf(M.KIND_DAT, frame.kindType).toInt() and 0xFF
                payload = frame.payload
            }
            is Frame.Log -> {
                type = M.LOG_FRAME_TYPE
                payload = frame.raw
            }
        }
        WireLog.log(
            "RX TYPE=0x%02X SEQ=%d LEN=%d PAYLOAD=%s"
                .format(type, frame.seq.toInt() and 0xFF, payload.size, WireLog.hex(payload))
        )
    }

    companion object {
        /** TCP 建链超时：热点内一次握手通常 <100 ms，3 s 足够 */
        private const val CONNECT_TIMEOUT_MS = 3_000

        /** 单次读超时；连续 [STALE_LIMIT] 次无数据 → 判链路已死（合计约 9 s） */
        private const val READ_TIMEOUT_MS = 3_000

        /** 回程有周期 DAT，正常最长静默约 5 s；连续 3 次读超时判死 */
        private const val STALE_LIMIT = 3
        private const val READ_BUFFER_BYTES = 1_024

        private const val BASE_RETRY_MS = 1_000L
        private const val MAX_RETRY_MS = 8_000L

        /** 待发队列：25 Hz 流式帧下足够吸收 12 s 抖动；满了说明链路已死，本帧丢弃 */
        private const val SEND_QUEUE_CAPACITY = 64
    }
}
