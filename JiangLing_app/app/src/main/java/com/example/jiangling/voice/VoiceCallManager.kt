package com.example.jiangling.voice

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.MediaRecorder
import androidx.core.content.ContextCompat
import kotlin.concurrent.thread
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * 语音开关的界面状态。
 *
 * 只有「关」和「开」两态：启动失败不保留 Failure 态，直接复位成 [Off]，
 * 失败原因通过 [VoiceCallManager] 的 onNotice 回调弹一次提示。
 */
sealed interface VoiceState {
    object Off : VoiceState
    object On : VoiceState
}

/**
 * 语音按钮的两种工作方式。
 *
 * - [PHONE]（默认）：手机采音 → UDP 8888 → 主板喇叭，即「对讲」；开麦时先发
 *   `0xD4 [2]` 打断 AI 播报，保留打断能力。老版本就是这个行为，恢复为默认。
 * - [DEVICE]：只发 `0xD4 [0]/[1]` 让设备自己录音（设备直连小智云时用），
 *   App 不占麦克风。
 */
enum class VoiceMode {
    PHONE,
    DEVICE
}

/**
 * 语音采集链路（首页左上角「语音通话」圆形开关背后的实现）。
 *
 * 【通道】
 * 采集：16 kHz / 单声道 / PCM16（AudioRecord）；
 * 上行：独立的 UDP 8888 轻量帧，由 [VoiceUplink] 按 `index/江灵通信协议/语音.md` §10 组包
 * （[flags 1B][ts 低16位 小端 2B][PCM16LE 640B] = 643B / 20ms）。它不走 V21 五段帧、
 * 不算 CRC、不占 8081/8080，与命令通道互不影响。
 * 下行：同一个 socket 收板端回传的同格式轻量帧，由 [VoiceDownlink] 用 AudioTrack
 * （USAGE_VOICE_COMMUNICATION / 16 kHz / 单声道 / PCM16）播放，双向全双工。
 *
 * 【生命周期】
 * 开启 → 校验 RECORD_AUDIO → 创建 AudioRecord 并进入 RECORDING → 建 [VoiceUplink]（首包 START）
 *      → 建 [VoiceDownlink]（复用同一个 socket，AudioTrack 播板端回传的语音）
 *      → 后台持续读缓冲并逐包推给上行通道；
 * 关闭 / 出错 → 先停下行并释放 AudioTrack，再发 END 关上行通道，然后停止读线程、
 *      release AudioRecord，状态复位为 [VoiceState.Off]。
 *
 * @param targetProvider 主板地址（拿不到时为 null，直接判失败，不静默丢弃）
 * @param onNotice 失败/权限提示（接到 MainViewModel 的统一 Toast 通道）
 */
class VoiceCallManager(
    private val context: Context,
    private val targetProvider: () -> String?,
    private val onNotice: (String) -> Unit
) {
    companion object {
        /** 与协议规划的上行音频格式一致：PCM16 / 16 kHz / 单声道 */
        const val SAMPLE_RATE = 16_000
    }

    private val _state = MutableStateFlow<VoiceState>(VoiceState.Off)
    val state: StateFlow<VoiceState> = _state.asStateFlow()

    private var recorder: AudioRecord? = null
    private var worker: Thread? = null
    private var uplink: VoiceUplink? = null
    private var downlink: VoiceDownlink? = null

    @Volatile
    private var running = false

    /** 运行时是否已授予录音权限（权限声明在 AndroidManifest.xml） */
    fun hasPermission(): Boolean = ContextCompat.checkSelfPermission(
        context,
        Manifest.permission.RECORD_AUDIO
    ) == PackageManager.PERMISSION_GRANTED

    /**
     * 打开采集链路。
     *
     * @return true = 已进入录音状态；false = 权限/设备/启动失败（状态已复位并提示原因）
     */
    fun start(): Boolean {
        if (running) return true
        if (!hasPermission()) {
            fail("缺少录音权限，无法开启语音")
            return false
        }

        val minBuffer = AudioRecord.getMinBufferSize(
            SAMPLE_RATE,
            AudioFormat.CHANNEL_IN_MONO,
            AudioFormat.ENCODING_PCM_16BIT
        )
        if (minBuffer <= 0) {
            fail("麦克风采样参数不受支持（minBuffer=$minBuffer）")
            return false
        }

        val record = try {
            AudioRecord(
                MediaRecorder.AudioSource.VOICE_COMMUNICATION,
                SAMPLE_RATE,
                AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT,
                minBuffer * 2
            )
        } catch (t: Throwable) {
            fail("麦克风初始化失败：${t.message ?: t.javaClass.simpleName}")
            return false
        }

        if (record.state != AudioRecord.STATE_INITIALIZED) {
            record.release()
            fail("麦克风初始化失败（STATE_UNINITIALIZED）")
            return false
        }

        try {
            record.startRecording()
        } catch (t: Throwable) {
            record.release()
            fail("麦克风启动失败：${t.message ?: t.javaClass.simpleName}")
            return false
        }

        if (record.recordingState != AudioRecord.RECORDSTATE_RECORDING) {
            record.release()
            fail("麦克风未进入录音状态")
            return false
        }

        // 采集就绪后再建上行通道：建不起来就整条链路判失败，不留「有反馈但不发包」的假开启。
        val target = targetProvider()
        if (target == null) {
            record.release()
            fail("语音通道未建立：还没有拿到主板地址")
            return false
        }
        val up = VoiceUplink(target) { reason -> fail(reason) }
        // 先挂到字段上：发送线程可能在 start() 返回前就报错，fail() 要能关掉这条通道
        uplink = up
        if (!up.start()) {
            // 原因已由 VoiceUplink 的 onFailure → fail() 给出，这里只负责释放麦克风
            uplink = null
            record.release()
            return false
        }

        recorder = record
        running = true
        _state.value = VoiceState.On

        // 下行随会话一起起：与上行共用同一个 socket（板端按首包源端口回包）。
        // 播放建不起来只是降级成单向对讲，不拆掉上行链路。
        val down = VoiceDownlink(
            context = context,
            socketProvider = { up.sharedSocket() },
            captureSessionId = record.audioSessionId,
            onNotice = onNotice
        )
        downlink = down
        if (!down.start()) {
            downlink = null
        }

        // 持续读缓冲：只有真的在 read，链路才算"活着"；read 返回负值即判定链路中断
        worker = thread(name = "VoiceCapture", isDaemon = true) {
            val buffer = ShortArray(minBuffer)
            try {
                while (running) {
                    val read = record.read(buffer, 0, buffer.size)
                    if (read < 0) {
                        if (running) fail("麦克风采集异常（code=$read），已自动关闭")
                        break
                    }
                    // 直接交给上行通道：内部有界缓冲 + 50 包每秒节拍，不在这里做任何 IO
                    uplink?.push(buffer, read)
                }
            } catch (t: Throwable) {
                if (running) fail("麦克风采集中断：${t.message ?: t.javaClass.simpleName}，已自动关闭")
            }
        }
        return true
    }

    /** 关闭采集链路并复位；重复调用安全 */
    fun stop() {
        running = false
        // 先停下行（释放 AudioTrack、AEC 并恢复音频模式），再发 END 关上行
        downlink?.stop()
        downlink = null
        // 先发 END 结束对端会话，再停本地采集
        uplink?.stop()
        uplink = null
        recorder?.let { record ->
            try {
                record.stop()
            } catch (_: Throwable) {
                // 已经停止/未启动，忽略
            }
            record.release()
        }
        recorder = null
        worker = null
        _state.value = VoiceState.Off
    }

    /** 权限被拒：明确提示并保持关闭 */
    fun reportPermissionDenied() {
        fail("缺少录音权限，请在系统设置里允许录音")
    }

    /** Activity 销毁时释放 */
    fun release() = stop()

    /** 失败统一出口：复位 UI + 释放设备 + 提示原因（失败自动复位，不留下"假开启"） */
    private fun fail(reason: String) {
        running = false
        downlink?.stop()
        downlink = null
        uplink?.stop()
        uplink = null
        recorder?.let { record ->
            try {
                record.stop()
            } catch (_: Throwable) {
                // 未进入录音状态时 stop 会抛异常，忽略
            }
            record.release()
        }
        recorder = null
        worker = null
        _state.value = VoiceState.Off
        onNotice(reason)
    }
}
