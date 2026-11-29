package com.example.jiangling.voice

import android.os.SystemClock
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import kotlin.concurrent.thread

/**
 * 语音上行通道：App → 主板，独立 UDP 8888。
 *
 * 帧格式按 `index/江灵通信协议/语音.md` §10，**不是** V21 五段帧、不算 CRC、不占 8081/8080：
 * ```
 * [flags 1B][ts 低 16 位 小端 2B][PCM16LE 640B] = 643B / 20ms（50 包每秒）
 * flags: bit7 DIR(0=App→板) / bit6 START / bit5 END / bit4 SILENCE / bit3~0 = 0
 * ```
 *
 * 生命周期：开关打开 → 首包置 [FLAG_START]；期间每 20 ms 一包，凑不满 640 B 时补零并置
 * [FLAG_SILENCE]（同时满足「最迟 500 ms 一包」的保活要求）；关闭时补一包 [FLAG_END] 再关 socket。
 *
 * @param targetIp 主板地址（MainViewModel 的 boardIp）
 * @param onFailure 运行期发送失败回调（由 [VoiceCallManager] 复位 UI 并提示）
 */
class VoiceUplink(
    private val targetIp: String,
    private val onFailure: (String) -> Unit
) {
    companion object {
        const val PORT = 8888
        /** 20 ms 的 PCM16 采样数：16 kHz × 0.02 s */
        const val SAMPLES_PER_PACKET = 320
        const val PAYLOAD_BYTES = SAMPLES_PER_PACKET * 2
        const val HEADER_BYTES = 3
        const val PACKET_BYTES = HEADER_BYTES + PAYLOAD_BYTES
        const val PERIOD_MS = 20L

        /** 累积缓冲上限约 400 ms：网络抖动时丢最旧数据，绝不阻塞录音线程 */
        private const val MAX_BUFFERED_BYTES = PAYLOAD_BYTES * 20

        private const val FLAG_START = 0x40
        private const val FLAG_END = 0x20
        private const val FLAG_SILENCE = 0x10
        // bit7 DIR = 0（App→板），bits3~0 必须为 0
    }

    private val lock = Any()
    private val pending = ByteArray(MAX_BUFFERED_BYTES)
    private var pendingHead = 0
    private var pendingSize = 0

    private val sendLock = Any()
    private var socket: DatagramSocket? = null
    private var remote: InetAddress? = null
    private var worker: Thread? = null

    @Volatile
    private var running = false

    /** 建 socket 并启动 50 包每秒的发送线程；失败返回 false（原因已通过 [onFailure] 抛出） */
    fun start(): Boolean {
        if (running) return true

        val address = try {
            InetAddress.getByName(targetIp)
        } catch (t: Throwable) {
            onFailure("语音通道失败：主板地址无效（$targetIp）")
            return false
        }
        val sock = try {
            DatagramSocket()
        } catch (t: Throwable) {
            onFailure("语音通道失败：${t.message ?: t.javaClass.simpleName}")
            return false
        }

        synchronized(lock) {
            pendingHead = 0
            pendingSize = 0
        }
        socket = sock
        remote = address
        running = true

        worker = thread(name = "VoiceUplink", isDaemon = true) {
            val payload = ByteArray(PAYLOAD_BYTES)
            val packet = ByteArray(PACKET_BYTES)
            var first = true
            var failure: String? = null
            var nextAt = SystemClock.elapsedRealtime()

            while (running) {
                val copied = takeInto(payload)
                val ts = SystemClock.elapsedRealtime().toInt() and 0xFFFF
                var flags = 0
                if (first) {
                    flags = flags or FLAG_START
                    first = false
                }
                if (copied < PAYLOAD_BYTES) flags = flags or FLAG_SILENCE

                packet[0] = flags.toByte()
                packet[1] = (ts and 0xFF).toByte()
                packet[2] = ((ts shr 8) and 0xFF).toByte()
                System.arraycopy(payload, 0, packet, HEADER_BYTES, PAYLOAD_BYTES)

                synchronized(sendLock) {
                    if (running) {
                        try {
                            sock.send(
                                DatagramPacket(packet, PACKET_BYTES, address, PORT)
                            )
                        } catch (t: Throwable) {
                            failure = "语音发送失败：${t.message ?: t.javaClass.simpleName}"
                            running = false
                        }
                    }
                }
                if (!running) break

                nextAt += PERIOD_MS
                val sleep = nextAt - SystemClock.elapsedRealtime()
                if (sleep > 0) {
                    try {
                        Thread.sleep(sleep)
                    } catch (_: InterruptedException) {
                        break
                    }
                } else {
                    nextAt = SystemClock.elapsedRealtime()
                }
            }

            failure?.let(onFailure)
        }
        return true
    }

    /**
     * 供 [VoiceDownlink] 复用的 socket：双向共用一个本地端口。
     *
     * 板端按会话首包的源 IP:port 学习对端，回包会回到这个端口；若下行另开端口
     * 就会收不到。通道停止后返回 null（socket 由本类负责关闭）。
     */
    fun sharedSocket(): DatagramSocket? = socket

    /** 录音线程调用：把 PCM16 追加进有界缓冲（不阻塞、不做 IO） */
    fun push(pcm: ShortArray, length: Int) {
        if (!running) return
        val count = minOf(length, pcm.size)
        if (count <= 0) return
        val need = count * 2

        synchronized(lock) {
            val overflow = pendingSize + need - pending.size
            if (overflow > 0) {
                pendingHead = (pendingHead + overflow) % pending.size
                pendingSize -= overflow
            }
            var tail = (pendingHead + pendingSize) % pending.size
            for (i in 0 until count) {
                val v = pcm[i].toInt()
                pending[tail] = (v and 0xFF).toByte()
                tail = (tail + 1) % pending.size
                pending[tail] = ((v shr 8) and 0xFF).toByte()
                tail = (tail + 1) % pending.size
            }
            pendingSize += need
        }
    }

    /** 发一包 END 后关闭通道；重复调用安全 */
    fun stop() {
        if (socket == null && !running) return
        running = false
        worker = null

        val sock = socket
        val address = remote
        socket = null
        remote = null

        if (sock == null || address == null) {
            try {
                sock?.close()
            } catch (_: Throwable) {
                // 已关闭
            }
            return
        }

        // 与发送线程互斥：END 必须是本通道最后一包
        synchronized(sendLock) {
            val packet = ByteArray(PACKET_BYTES)
            val ts = SystemClock.elapsedRealtime().toInt() and 0xFFFF
            packet[0] = FLAG_END.toByte()
            packet[1] = (ts and 0xFF).toByte()
            packet[2] = ((ts shr 8) and 0xFF).toByte()
            try {
                sock.send(DatagramPacket(packet, PACKET_BYTES, address, PORT))
            } catch (_: Throwable) {
                // 对端已不可达：结束包发不出去也不影响本地复位
            }
        }
        try {
            sock.close()
        } catch (_: Throwable) {
            // 已关闭
        }
    }

    /** 取出最多一包 PCM，剩余补零；返回真实拷贝的字节数 */
    private fun takeInto(dst: ByteArray): Int {
        synchronized(lock) {
            val n = minOf(pendingSize, dst.size)
            for (i in 0 until n) {
                dst[i] = pending[pendingHead]
                pendingHead = (pendingHead + 1) % pending.size
            }
            pendingSize -= n
            for (i in n until dst.size) dst[i] = 0
            return n
        }
    }
}
