package com.example.jiangling.voice

import android.content.Context
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack
import android.media.audiofx.AcousticEchoCanceler
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.SocketTimeoutException
import kotlin.concurrent.thread

/**
 * 语音下行通道：主板 → App，与 [VoiceUplink] **共用同一个 UDP socket**。
 *
 * 帧格式与上行完全对称（`index/江灵通信协议/语音.md` §10，复用 [VoiceUplink] 的常量）：
 * ```
 * [flags 1B][ts 低16位 小端 2B][PCM16LE 640B] = 643B / 20ms（50 包每秒）
 * flags: bit7 DIR(1=板→App) / bit6 START / bit5 END / bit4 SILENCE / bit3~0 = 0
 * ```
 *
 * 【端口分配】不另开端口：复用 [VoiceUplink] 建好的 socket（本地随机端口）。
 * 板端按会话首包的源 IP:port 学习对端（见主板 `Voice.cpp`），回包自然回到这个端口；
 * 若下行另绑 8888 本地端口，既会和上行发送抢端口，也收不到板端回包。
 *
 * 【播放】[AudioTrack] 为 USAGE_VOICE_COMMUNICATION / 16 kHz / 单声道 / PCM16，
 * 缓冲取系统最小可用值（至少一帧 640 B），收到一包写一包，不额外排队，避免累积延迟。
 *
 * 【生命周期】随语音会话一起起停：[VoiceCallManager] 在建立上行后 [start]，
 * 关闭/出错时先 [stop]（释放 AudioTrack、关闭 AEC、恢复音频模式），再停上行。
 *
 * @param context 取 AudioManager（音频模式与 AEC）
 * @param socketProvider 取上行 socket；返回 null 表示上行还没建好
 * @param captureSessionId 采集端的 audioSessionId，用来挂 [AcousticEchoCanceler]；<=0 则跳过
 * @param onNotice 降级/失败的一次性提示（不中断会话）
 */
class VoiceDownlink(
    private val context: Context,
    private val socketProvider: () -> DatagramSocket?,
    private val captureSessionId: Int,
    private val onNotice: (String) -> Unit = {}
) {
    companion object {
        /** 与上行同一格式：PCM16 / 16 kHz / 单声道 */
        const val SAMPLE_RATE = 16_000

        // 与上行共用同一套包长定义，保证收发完全对称
        const val HEADER_BYTES = VoiceUplink.HEADER_BYTES
        const val PAYLOAD_BYTES = VoiceUplink.PAYLOAD_BYTES
        const val PACKET_BYTES = VoiceUplink.PACKET_BYTES

        /** bit7 方向位：1 = 板 → App */
        private const val FLAG_BOARD_TO_APP = 0x80
        private const val FLAG_START = 0x40
        private const val FLAG_END = 0x20

        /** 收包超时：只为周期性检查 running，避免线程卡死在 receive 上 */
        private const val RECEIVE_TIMEOUT_MS = 500
    }

    private var track: AudioTrack? = null
    private var aec: AcousticEchoCanceler? = null
    private var worker: Thread? = null
    private var originalAudioMode: Int? = null

    @Volatile
    private var running = false

    /** 开始收包并播放；失败返回 false（已降级为单向对讲，原因经 [onNotice] 提示一次） */
    fun start(): Boolean {
        if (running) return true

        val sock = socketProvider()
        if (sock == null) {
            onNotice("语音下行未启动：上行通道尚未建立")
            return false
        }

        val audioManager =
            context.getSystemService(Context.AUDIO_SERVICE) as? AudioManager
        // 通话音频模式：让通话音量通路与 AEC 生效；失败不阻断播放
        try {
            if (audioManager != null) {
                originalAudioMode = audioManager.mode
                audioManager.mode = AudioManager.MODE_IN_COMMUNICATION
            }
        } catch (_: Throwable) {
            originalAudioMode = null
        }

        val player = createTrack()
        if (player == null) {
            restoreAudioMode(audioManager)
            return false
        }
        try {
            player.play()
        } catch (t: Throwable) {
            try {
                player.release()
            } catch (_: Throwable) {
                // 已释放
            }
            restoreAudioMode(audioManager)
            onNotice("语音下行播放失败：${t.message ?: t.javaClass.simpleName}")
            return false
        }
        track = player

        // 回声消除挂在采集会话上：不可用就静默降级（不做半双工回退）
        aec = enableAec(captureSessionId)

        // 共用的 socket 不归本类关闭，只用超时保证线程能按时退出
        try {
            sock.soTimeout = RECEIVE_TIMEOUT_MS
        } catch (_: Throwable) {
            // socket 已关闭：交给收包线程的异常分支退出
        }

        running = true
        worker = thread(name = "VoiceDownlink", isDaemon = true) {
            receiveLoop(sock)
        }
        return true
    }

    /** 停止播放并释放 AudioTrack / AEC；重复调用安全 */
    fun stop() {
        if (!running && track == null && aec == null) return
        running = false
        worker = null

        aec?.let { effect ->
            try {
                effect.enabled = false
            } catch (_: Throwable) {
                // 已失效
            }
            try {
                effect.release()
            } catch (_: Throwable) {
                // 已释放
            }
        }
        aec = null

        track?.let { player ->
            try {
                player.pause()
            } catch (_: Throwable) {
                // 未进入播放态
            }
            try {
                player.flush()
            } catch (_: Throwable) {
                // 无待播数据
            }
            try {
                player.stop()
            } catch (_: Throwable) {
                // 已停止
            }
            try {
                player.release()
            } catch (_: Throwable) {
                // 已释放
            }
        }
        track = null

        restoreAudioMode(context.getSystemService(Context.AUDIO_SERVICE) as? AudioManager)
    }

    /** 收包线程：校验长度/方向后直接写 AudioTrack；只认板 → App 的音频包 */
    private fun receiveLoop(sock: DatagramSocket) {
        // 多留 64 B：超长包能被识别出来整包丢弃，不会被静默截断后当成正常帧
        val buffer = ByteArray(PACKET_BYTES + 64)
        val packet = DatagramPacket(buffer, buffer.size)
        while (running) {
            try {
                sock.receive(packet)
            } catch (_: SocketTimeoutException) {
                continue
            } catch (_: Throwable) {
                break  // socket 已被上行通道或会话结束关闭
            }
            if (!running) break
            if (packet.length != PACKET_BYTES) continue
            if (packet.port != VoiceUplink.PORT) continue
            val flags = buffer[0].toInt() and 0xFF
            if ((flags and FLAG_BOARD_TO_APP) == 0) continue          // 只认板 → App
            if ((flags and (FLAG_START or FLAG_END)) != 0) continue   // 控制帧没有音频
            val player = track ?: break
            try {
                // 阻塞写：AudioTrack 满时自然形成背压，延迟不会在 App 侧累积
                player.write(buffer, HEADER_BYTES, PAYLOAD_BYTES)
            } catch (_: Throwable) {
                break
            }
        }
    }

    /** 建 AudioTrack：通话用途 + 最小缓冲；失败返回 null（原因已提示） */
    private fun createTrack(): AudioTrack? {
        val minBuffer = AudioTrack.getMinBufferSize(
            SAMPLE_RATE,
            AudioFormat.CHANNEL_OUT_MONO,
            AudioFormat.ENCODING_PCM_16BIT
        )
        if (minBuffer <= 0) {
            onNotice("语音下行不可用：播放参数不受支持（minBuffer=$minBuffer）")
            return null
        }
        val attributes = AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_VOICE_COMMUNICATION)
            .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
            .build()
        val format = AudioFormat.Builder()
            .setSampleRate(SAMPLE_RATE)
            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
            .setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
            .build()
        // 缓冲取系统最小值（不足一帧时按一帧补齐），避免明显累积延迟
        val bufferBytes = if (minBuffer > PAYLOAD_BYTES) minBuffer else PAYLOAD_BYTES
        return try {
            val player = AudioTrack(
                attributes,
                format,
                bufferBytes,
                AudioTrack.MODE_STREAM,
                AudioManager.AUDIO_SESSION_ID_GENERATE
            )
            if (player.state != AudioTrack.STATE_INITIALIZED) {
                player.release()
                onNotice("语音下行初始化失败（STATE_UNINITIALIZED）")
                null
            } else {
                player
            }
        } catch (t: Throwable) {
            onNotice("语音下行初始化失败：${t.message ?: t.javaClass.simpleName}")
            null
        }
    }

    /**
     * 尝试启用回声消除。
     *
     * 设备不支持（isAvailable=false）、会话无效或创建抛异常时一律返回 null，
     * 静默降级为「有回声但能通话」，绝不让下行链路因此失败。
     */
    private fun enableAec(sessionId: Int): AcousticEchoCanceler? {
        if (sessionId <= 0) return null
        return try {
            if (!AcousticEchoCanceler.isAvailable()) {
                null
            } else {
                AcousticEchoCanceler.create(sessionId)?.also { effect ->
                    runCatching { effect.enabled = true }
                }
            }
        } catch (_: Throwable) {
            null
        }
    }

    /** 恢复进入前的音频模式；只在当前仍是 MODE_IN_COMMUNICATION 时改回，避免踩别人设的模式 */
    private fun restoreAudioMode(audioManager: AudioManager?) {
        val mode = originalAudioMode ?: return
        originalAudioMode = null
        try {
            if (audioManager != null &&
                audioManager.mode == AudioManager.MODE_IN_COMMUNICATION
            ) {
                audioManager.mode = mode
            }
        } catch (_: Throwable) {
            // 无权限/已销毁：保留现状即可
        }
    }
}
