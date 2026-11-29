package com.example.jiangling.main.video

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.os.Process
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import com.example.jiangling.data.log.WireLog
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.asCoroutineDispatcher
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.io.BufferedInputStream
import java.util.Locale
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.Executors

/*
 * ======================================================================
 *  副板 MJPEG 视频（首页摄像头区 / 详细操控页共用这一套）
 * ======================================================================
 *
 *  数据源：副板 HTTP `http://<副板IP>:81/stream`（multipart/x-mixed-replace）。
 *  实现：自写 SOI(FFD8) / EOI(FFD9) 扫描 + BitmapFactory 解码 + Compose Image。
 *
 *  为什么不用 WebView 套壳：
 *   1) 需要明确的「无地址 / 连接中 / 断了重连」状态，WebView 只能靠注入 JS 才能
 *      知道连接状态，而且失败时是一片白底，不能叠 Compose 状态层；
 *   2) 每个页面一个 WebView 的内存开销远大于一个解码协程；
 *   3) 本工程目前没有任何 WebView 用法，自带一套能精确控制超时 / 重连 / 日志。
 *
 *  不依赖 boundary 字符串解析：直接按 JPEG 起止标记切帧，任何 MJPEG 服务器都能播。
 * ======================================================================
 */

/** 连接超时：副板没开机 / IP 不通时最多等这么久 */
private const val CONNECT_TIMEOUT_MS = 4000

/**
 * 读超时：副板 10 fps，正常两帧间隔 100 ms。
 * 超过 10 s 一个字节都没来，判定链路已死，走重连。
 */
private const val READ_TIMEOUT_MS = 10_000

/** 读缓冲（VGA JPEG 单帧约 30~60 KB） */
private const val READ_BUFFER_SIZE = 64 * 1024

/** 单帧预估大小，只用于预分配，超出会自动扩容 */
private const val FRAME_GUESS_BYTES = 128 * 1024

/** 读流块大小：8 KB（VGA 单帧约 30~60 KB，一帧跨 4~8 块） */
private const val READ_CHUNK_SIZE = 8 * 1024

/** 单帧上限：超过即判定失步，丢帧重新找 FF D8（VGA q12 正常远小于此值） */
private const val FRAME_MAX_BYTES = 2 * 1024 * 1024

/** 出帧统计开关：true = 每 2 秒一行 VIDEO STAT 日志；false = 不统计、不输出 */
private const val VIDEO_STAT = true

/** 统计窗口 */
private const val STAT_PERIOD_MS = 2000L

/**
 * Bitmap 复用开关：false = 每帧新分配（最稳）。
 *
 * 2026-11-27 由 true 改为 false：复用会让解码线程把新帧写进 Compose 正在绘制的
 * 同一块 Bitmap，渲染线程与 native 解码并发读写同一内存，轻则撕裂、重则闪退
 * （SIGSEGV / "trying to use a recycled bitmap"）。稳定性优先，先关闭复用；
 * QVGA（320×240 RGB_565 ≈ 150 KB/帧）下每帧分配的 GC 压力可接受。
 */
private const val VIDEO_REUSE_BITMAP = false

/**
 * 解码线程：单线程 + DISPLAY 优先级。
 * 用独立线程而不是 Dispatchers.IO：IO 池是共享的，无法稳定设置优先级。
 */
private val decodeDispatcher: CoroutineDispatcher =
    Executors.newSingleThreadExecutor { runnable ->
        Thread({
            Process.setThreadPriority(Process.THREAD_PRIORITY_DISPLAY)
            runnable.run()
        }, "mjpeg-decode")
    }.asCoroutineDispatcher()

/** 首次重连等待 */
private const val RETRY_BASE_MS = 600L

/** 重连等待上限 */
private const val RETRY_MAX_MS = 4000L

/** 视频区底色（没有画面时的背景） */
private val VIDEO_BG = Color(0xFF1C1C1E)

/** 播放阶段：只影响提示文案，不参与取流逻辑 */
private enum class Phase { Idle, Connecting, Playing, Retrying }

/**
 * 播放一路 MJPEG 连续流。
 *
 * - [url] 为 null / 空：显示「视频未连接·等待主板下发副板地址」；
 * - 有地址：连上后持续刷新画面，断线自动重连（600 ms 起，逐次退避，上限 4 s）；
 * - 断线期间保留最后一帧画面，右上角显示「重连中…」，不会黑屏；
 * - 离开界面（DisposableEffect）会立刻断开 socket，不残留后台连接。
 *
 * @param url 完整流地址，如 `http://192.168.4.2:81/stream`
 * @param contentScale 画面缩放：首页 200dp 高用 Crop，详细页全屏也用 Crop
 */
@Composable
fun MjpegVideo(
    url: String?,
    modifier: Modifier = Modifier,
    contentScale: ContentScale = ContentScale.Crop
) {
    var frame by remember { mutableStateOf<ImageBitmap?>(null) }
    var phase by remember { mutableStateOf(Phase.Idle) }

    // 每次地址变化换一个 holder：旧地址的 socket 在 onDispose 里被立刻掐断
    val holder = remember(url) { ConnectionHolder() }
    DisposableEffect(holder) {
        onDispose { holder.abort() }
    }

    LaunchedEffect(url) {
        val target = url?.trim()?.takeIf { it.isNotEmpty() }
        frame = null
        if (target == null) {
            phase = Phase.Idle
            // 分跳取证：连地址都没有，断在「主板没有下发 0x88 DAT_VIDEO_ENDPOINT」
            WireLog.log("VIDEO hop0 无地址：未收到 DAT_VIDEO_ENDPOINT(0x88)，先看调试页「副板视频」一行")
            return@LaunchedEffect
        }
        WireLog.log("VIDEO hop1 url=$target")

        var attempt = 0
        phase = Phase.Connecting

        // 统计跨重连累计（只读，不影响取流）；VIDEO_STAT=false 时完全不建对象
        val stat = if (VIDEO_STAT) VideoStat() else null
        // 解码器：VIDEO_REUSE_BITMAP=true 时用双缓冲复用 Bitmap，减少 GC
        val decoder = JpegDecoder(VIDEO_REUSE_BITMAP)

        while (isActive) {
            // 容量 1 + 丢弃旧帧：解码跟不上时只保留最新一帧，不排队、不积压
            val frames = Channel<ImageBitmap>(1, BufferOverflow.DROP_OLDEST)
            // 解码线程：单线程 + DISPLAY 优先级（避免和 IO/网络线程抢时间片）
            val producer = launch(decodeDispatcher) {
                var firstFrameLogged = false
                try {
                    // 背压就在这一层：回调里同步解码，decode 返回后才继续读下一帧，
                    // 不会出现"读得比解码快"导致的内存堆积。
                    streamJpeg(target, holder) { jpeg ->
                        val startedNs = System.nanoTime()
                        val bitmap = decoder.decode(jpeg)
                        stat?.onFrame(jpeg.size, (System.nanoTime() - startedNs) / 1_000_000)
                        if (bitmap == null) {
                            WireLog.log("VIDEO hop3 JPEG 解码失败 ${jpeg.size}B")
                        } else {
                            if (!firstFrameLogged) {
                                firstFrameLogged = true
                                WireLog.log("VIDEO hop3 首帧 JPEG ${jpeg.size}B 解码成功 ${bitmap.width}x${bitmap.height}")
                            }
                            frames.trySend(bitmap.asImageBitmap())
                        }
                    }
                    frames.close()
                } catch (t: Throwable) {
                    WireLog.log("VIDEO 失败：${t.message ?: t.javaClass.simpleName}（第 ${attempt + 1} 次）")
                    frames.close(t)
                }
            }

            // 消费在主线程，写 Compose 状态是安全的。
            // 2026-11-27：producer 在失败时用 frames.close(t) 关闭通道，`for` 会把该异常
            // 重新抛到主线程（LaunchedEffect 不捕获）→ 直接闪退。这里必须自己接住：
            // 视频连不上（副板没开/IP 错/HTTP 失败）是常态，只记录并走重连，不能崩 App。
            try {
                for (image in frames) {
                    frame = image
                    phase = Phase.Playing
                    attempt = 0
                }
            } catch (c: CancellationException) {
                throw c
            } catch (t: Throwable) {
                WireLog.log(
                    "VIDEO 取流异常：${t.message ?: t.javaClass.simpleName}（第 ${attempt + 1} 次）"
                )
            }

            producer.cancel()
            if (!isActive) break

            attempt++
            phase = if (frame == null) Phase.Connecting else Phase.Retrying
            delay(retryDelayMs(attempt))
        }
    }

    Box(
        modifier = modifier.background(VIDEO_BG),
        contentAlignment = Alignment.Center
    ) {
        val image = frame
        if (image != null) {
            Image(
                bitmap = image,
                contentDescription = "副板视频",
                modifier = Modifier.fillMaxSize(),
                contentScale = contentScale
            )
        } else {
            Column(horizontalAlignment = Alignment.CenterHorizontally) {
                if (phase == Phase.Idle) {
                    Text(
                        text = "视频未连接",
                        style = MaterialTheme.typography.bodyMedium,
                        color = Color.White.copy(alpha = 0.85f)
                    )
                    Spacer(Modifier.height(6.dp))
                    Text(
                        text = "等待副板地址（0x88 或 UDP 广播）",
                        style = MaterialTheme.typography.labelSmall,
                        color = Color.White.copy(alpha = 0.55f),
                        textAlign = TextAlign.Center
                    )
                } else {
                    CircularProgressIndicator(
                        modifier = Modifier.size(22.dp),
                        color = Color.White.copy(alpha = 0.8f),
                        strokeWidth = 2.dp
                    )
                    Spacer(Modifier.height(10.dp))
                    Text(
                        text = if (phase == Phase.Retrying) "视频已断开，重连中…" else "正在连接视频…",
                        style = MaterialTheme.typography.labelSmall,
                        color = Color.White.copy(alpha = 0.55f),
                        textAlign = TextAlign.Center
                    )
                }
            }
        }

        // 有画面但链路在重连：保留最后一帧 + 右上角角标，不打断观看
        if (image != null && phase != Phase.Playing) {
            Text(
                text = "重连中…",
                style = MaterialTheme.typography.labelSmall,
                color = Color.White,
                modifier = Modifier
                    .align(Alignment.TopEnd)
                    .padding(8.dp)
                    .clip(CircleShape)
                    .background(Color.Black.copy(alpha = 0.45f))
                    .padding(horizontal = 10.dp, vertical = 4.dp)
            )
        }
    }
}

/** 首次 600 ms，之后 1.2 s / 2.4 s，封顶 4 s */
private fun retryDelayMs(attempt: Int): Long {
    val shift = (attempt - 1).coerceIn(0, 3)
    return (RETRY_BASE_MS shl shift).coerceAtMost(RETRY_MAX_MS)
}

/**
 * 阻塞读一路 MJPEG，每凑齐一帧 JPEG 就回调一次。
 *
 * 解析方式：扫 `FF D8` 作为帧头、`FF D9` 作为帧尾，中间的字节原样累积。
 * 这样不管服务端 boundary 叫什么、有没有 Content-Length，都能正确切帧。
 *
 * 读流按 8 KB 成块读、成段写（不再逐字节 read/write）：
 * - 跨块：[prev] 记住上一块最后一个字节，`FF|D8`、`FF|D9` 被切在两块之间也能认出来；
 * - 脏数据：帧外的字节（multipart 头、boundary、残留）直接丢弃，只等 `FF D8`；
 * - 帧超长：超过 [FRAME_MAX_BYTES] 判定失步，丢弃当前帧并重新找帧头。
 */
private fun streamJpeg(url: String, holder: ConnectionHolder, onJpeg: (ByteArray) -> Unit) {
    val connection = URL(url).openConnection() as HttpURLConnection
    holder.attach(connection)
    try {
        connection.connectTimeout = CONNECT_TIMEOUT_MS
        connection.readTimeout = READ_TIMEOUT_MS
        connection.useCaches = false
        connection.setRequestProperty("Cache-Control", "no-store")
        connection.connect()

        val code = connection.responseCode
        WireLog.log("VIDEO hop2 HTTP $code $url")
        if (code != HttpURLConnection.HTTP_OK) throw IOException("HTTP $code")

        val input = BufferedInputStream(connection.inputStream, READ_BUFFER_SIZE)
        val buf = ByteArray(READ_CHUNK_SIZE)
        val frame = ByteArrayOutputStream(FRAME_GUESS_BYTES)
        var inFrame = false
        var prev = -1            // 上一块最后一个字节（-1 = 还没有）
        var overflowLogged = false

        while (!holder.isAborted) {
            val n = input.read(buf, 0, buf.size)
            if (n <= 0) break
            var i = 0

            while (i < n) {
                if (!inFrame) {
                    // ① 帧头被切在块边界：上一块以 FF 结尾、本块以 D8 开头
                    if (prev == 0xFF && buf[i] == 0xD8.toByte()) {
                        inFrame = true
                        frame.reset()
                        frame.write(0xFF)
                        frame.write(0xD8)
                        i += 1
                        prev = 0xD8
                        continue
                    }
                    // ② 本块内找 FF D8；找不到就整块丢弃（multipart 头 / boundary / 脏数据）
                    val soi = findMarker(buf, i, n, 0xD8.toByte())
                    if (soi < 0) {
                        prev = buf[n - 1].toInt() and 0xFF
                        i = n
                        continue
                    }
                    inFrame = true
                    frame.reset()
                    frame.write(0xFF)
                    frame.write(0xD8)
                    i = soi + 2
                    prev = 0xD8
                    continue
                }

                // 帧内：先处理「上一块以 FF 结尾、本块以 D9 开头」的跨块帧尾
                if (prev == 0xFF && buf[i] == 0xD9.toByte()) {
                    frame.write(0xD9)
                    i += 1
                    prev = 0xD9
                    inFrame = false
                    emitFrame(frame, onJpeg)
                    continue
                }

                val eoi = findMarker(buf, i, n, 0xD9.toByte())
                if (eoi >= 0) {
                    frame.write(buf, i, eoi + 2 - i)   // 含 FF D9
                    i = eoi + 2
                    prev = 0xD9
                    inFrame = false
                    emitFrame(frame, onJpeg)
                } else {
                    // 剩余全是帧数据；块尾若是 FF 也写进帧，D9 由下一块补
                    frame.write(buf, i, n - i)
                    prev = buf[n - 1].toInt() and 0xFF
                    i = n
                }

                if (frame.size() > FRAME_MAX_BYTES) {
                    inFrame = false
                    frame.reset()
                    if (!overflowLogged) {
                        overflowLogged = true
                        WireLog.log("VIDEO 帧超长 >${FRAME_MAX_BYTES}B，丢弃该帧并重新找 FF D8")
                    }
                }
            }
        }
    } finally {
        holder.detach(connection)
        runCatching { connection.disconnect() }
    }
}

/** 交付一帧并清空累积缓冲（帧太短视为坏帧，丢弃） */
private fun emitFrame(frame: ByteArrayOutputStream, onJpeg: (ByteArray) -> Unit) {
    if (frame.size() > 4) onJpeg(frame.toByteArray())
    frame.reset()
}

/** 在 buf[from, to) 中找 `FF marker` 的 0xFF 下标；找不到返回 -1 */
private fun findMarker(buf: ByteArray, from: Int, to: Int, marker: Byte): Int {
    var i = from
    while (i + 1 < to) {
        if (buf[i] == 0xFF.toByte() && buf[i + 1] == marker) return i
        i++
    }
    return -1
}

/**
 * 出帧统计（只读，不参与取流与显示）：每 [STAT_PERIOD_MS] 输出一行
 * `VIDEO STAT fps=.. avgKB=.. decodeMs=.. frames=..`。
 */
private class VideoStat {
    private var windowStart = System.currentTimeMillis()
    private var frames = 0
    private var bytes = 0L
    private var decodeMs = 0L

    fun onFrame(size: Int, costMs: Long) {
        frames += 1
        bytes += size
        decodeMs += costMs
        val now = System.currentTimeMillis()
        val dt = now - windowStart
        if (dt < STAT_PERIOD_MS) return
        val fps = frames * 1000.0 / dt
        val avgKb = if (frames == 0) 0.0 else bytes.toDouble() / frames / 1024.0
        val avgDecodeMs = if (frames == 0) 0.0 else decodeMs.toDouble() / frames
        WireLog.log(
            String.format(
                Locale.US,
                "VIDEO STAT fps=%.1f avgKB=%.1f decodeMs=%.1f frames=%d",
                fps, avgKb, avgDecodeMs, frames
            )
        )
        windowStart = now
        frames = 0
        bytes = 0
        decodeMs = 0
    }
}

/**
 * JPEG → RGB_565 解码器。
 *
 * - [reuse] = true：两个 Bitmap 轮流做 `inBitmap`，解码不再每帧新建 150 KB（320×240）对象；
 *   双缓冲是为了让 Compose 画上一帧时，下一帧写的是另一块内存。
 * - [reuse] = false：每帧新分配，最稳，行为与优化前完全一致。
 *
 * 尺寸变化（副板切档）时 `inBitmap` 不匹配会抛 IllegalArgumentException，
 * 这里会退回一次不带 inBitmap 的解码，不会黑屏。
 */
private class JpegDecoder(private val reuse: Boolean) {
    private val buffers = arrayOfNulls<Bitmap>(2)
    private var next = 0

    fun decode(jpeg: ByteArray): Bitmap? {
        val options = BitmapFactory.Options().apply {
            inPreferredConfig = Bitmap.Config.RGB_565
        }
        if (reuse) {
            val candidate = buffers[next and 1]
            if (candidate != null && !candidate.isRecycled) {
                options.inBitmap = candidate
                options.inMutable = true
            }
        }
        var bitmap = try {
            BitmapFactory.decodeByteArray(jpeg, 0, jpeg.size, options)
        } catch (_: OutOfMemoryError) {
            null
        } catch (_: IllegalArgumentException) {
            null
        }
        // inBitmap 尺寸/格式不匹配时上面的调用会失败：去掉复用再解一次
        if (bitmap == null && options.inBitmap != null) {
            options.inBitmap = null
            options.inMutable = false
            bitmap = try {
                BitmapFactory.decodeByteArray(jpeg, 0, jpeg.size, options)
            } catch (_: OutOfMemoryError) {
                null
            }
        }
        if (bitmap != null && reuse) {
            buffers[next and 1] = bitmap
            next++
        }
        return bitmap
    }
}

/**
 * 持有当前 socket，供 DisposableEffect 在离开界面时立刻掐断阻塞中的 read。
 *
 * `HttpURLConnection.disconnect()` 是唯一能唤醒另一个线程里阻塞 `read()` 的手段；
 * 只靠协程 cancel 的话，要等 readTimeout（10 s）才能退出。
 */
private class ConnectionHolder {
    @Volatile
    private var aborted = false

    @Volatile
    private var connection: HttpURLConnection? = null

    val isAborted: Boolean get() = aborted

    fun attach(connection: HttpURLConnection) {
        this.connection = connection
        if (aborted) runCatching { connection.disconnect() }
    }

    fun detach(connection: HttpURLConnection) {
        if (this.connection === connection) this.connection = null
    }

    fun abort() {
        aborted = true
        val connection = this.connection ?: return
        this.connection = null
        runCatching { connection.disconnect() }
    }
}
