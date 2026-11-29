package com.example.jiangling.data

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import com.example.jiangling.data.command.CommandBuilder
import com.example.jiangling.data.frame.Frame
import com.example.jiangling.data.command.Command
import com.example.jiangling.data.command.CommandRepository
import com.example.jiangling.data.log.LogRepository
import com.example.jiangling.data.log.Log
import com.example.jiangling.data.log.WireLog
import com.example.jiangling.util.M
import com.example.jiangling.util.U
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull

/**
 * 设备静态信息（DAT_INFO 三个子帧合并后的结果，App 内存缓存）。
 * 只读；未收到的字段为默认值，容量类字段可能为 null（板子没有该硬件）。
 */
data class DeviceInfo(
    val fwMajor: Int = 0,
    val fwMinor: Int = 0,
    val fwPatch: Int = 0,
    val protocolVersion: Int = 0,
    val model: String = "",

    val batteryCells: Int = 0,
    val batteryChemistry: Int = 0,   // 0=锂离子 1=磷酸铁锂 2=镍氢 3=铅酸
    val wheelDiameterMm: Int = 0,
    val maxGear: Int = 0,            // 最高速度百分比 0~100（100 = 满速），不是挡位个数

    val flashMb: Int? = null,
    val psramKb: Int? = null,
    val capabilityBits: Int = 0,

    /** 副板型号（0x92 DAT_SUB_INFO，LEN=16；2026-11-26 起容量/剩余为副板运行时实测）；未收到为空串 */
    val subModel: String = "",
    /** 副板 Flash 实测容量（MB，来自副板 0xF6/0x92）；未收到为 null */
    val subFlashMb: Int? = null,
    /** 副板 PSRAM 实测容量（MB，来自副板 0xF6/0x92）；未收到为 null */
    val subPsramMb: Int? = null,
    /** 副板 PSRAM 剩余（KB，0xFFFF 表示无 PSRAM）；未收到为 null */
    val subPsramFreeKb: Int? = null,
    /** 副板内部堆剩余（KB）；未收到为 null */
    val subHeapFreeKb: Int? = null,

    /** 最近一次收到任一子帧的本机时间，UI 可据此显示"信息已过期" */
    val receivedAt: Long = 0
)

/**
 * ======================================================================
 *  DeviceDataCenter —— 协议数据的"唯一处理者"（数据层，仅 WiFi）
 * ======================================================================
 *
 *  【职责】
 *    1) 接收 WifiLink 解析出的帧（协议 22：只有 LOG / DAT，CMD / CMD_EXT 属方向非法，在 FrameCodec 就被丢弃）；
 *    2) 把帧翻译成业务对象并落库：
 *       - `DAT_ACK(0x8E)` → 按 `(cmdType, seq)` 判断"收到 / 拒收"，回填命令记录
 *       - `DAT_ACTION_STATE(0x8F)` → 按 `(cmdType, seq)` 回填执行结果（完成 / 拒绝 / 超时 / 失败）
 *       - LOG → 按 KIND_TYPE 判定等级后写日志表
 *       - 其余 DAT → 填充 [carStatus]（只在内存，不落库）
 *    3) 发送命令时负责 "发出去 + 建记录 + 入待确认队列"。
 *
 *  【不负责】
 *    - WiFi 连接生命周期（[com.example.jiangling.wifi.WifiManager] 负责）
 *    - 帧的字节解析与方向拦截（FrameCodec 负责）
 *    - 页面查询（MainViewModel 用仓库做只读查询）
 *
 *  【协作关系】
 *    WifiLink --frames--> 本类 --仓库--> Room
 *                         --carStatus--> MainViewModel 合并进 status 给 UI
 *    本类**不引用 MainViewModel**，所以不会形成循环依赖。
 *
 *  【行为约定】
 *    - 发出去的命令只发一次：不自动重发、不自动查序列号；
 *    - App 侧维护**有界待确认队列**（最多 64 条：seq / 命令类型 / 发送时间 / 状态），
 *      收到 `0x8E` 即出队；断连保留，重连后仍能看出哪些命令没回复；
 *    - **LOG / DAT 各自维护最近 64 条 SEQ 窗口**，重复 SEQ 直接丢弃；
 *    - 只有板子复位（`0x8F(cmdType=0xC0, state=1)`）或进程重启才清空窗口与待确认队列。
 */
class DeviceDataCenter(app: Application) : AndroidViewModel(app) {

    private val database = AppDatabase.getInstance(app)
    private val commandRepository = CommandRepository(database.commandDao())
    private val logRepository = LogRepository(database.logDao())

    /**
     * 实时日志落库队列（2026-11-26）。
     *
     * 链路原来断在这里：调试页读的是 [WireLog] 的内存环，而 Room 只有设备 `0x42` 帧
     * 这一条来源，`handleLogFrame()` 之外没有任何写入，所以“页面全是日志、库里一条没有”。
     * 现在把 WireLog 的同一条流接进来，300 ms 或 64 条批量写一次，避免 25 Hz 收发帧
     * 变成 50 次/秒的数据库事务；队列满了丢最旧，不阻塞收发线程。
     */
    private val wireLogQueue = Channel<Pair<String, String>>(
        capacity = 1_024,
        onBufferOverflow = BufferOverflow.DROP_OLDEST
    )

    init {
        WireLog.sink = { level, content -> wireLogQueue.trySend(level to content) }
        viewModelScope.launch(Dispatchers.IO) {
            val batch = ArrayList<Log>(64)
            while (isActive) {
                val first = wireLogQueue.receive()
                batch.clear()
                batch.add(U.makeLog(first.second, first.first))
                withTimeoutOrNull(300L) {
                    while (batch.size < 64) {
                        val next = wireLogQueue.receive()
                        batch.add(U.makeLog(next.second, next.first))
                    }
                }
                runCatching { logRepository.addAll(batch.toList()) }
                    .onFailure { WireLog.log("E LOG-DB 批量入库失败：${it.message}") }
            }
        }
    }

    // ======================================================================
    //  命令出口（只有 WiFi；本类只管组帧前的 PAYLOAD 与记账）
    // ======================================================================

    /** 第③层：结构化命令 → 字节 → 连接层（SEQ、矢量 PAYLOAD 都在这一层） */
    private val CommandBuilder = CommandBuilder()

    /**
     * 命令出口：由 MainViewModel 注入（`WifiManager.send` 的编码+入队）。
     * 返回 true = 已交给连接层。
     */
    var transport: ((kindType: Int, payload: ByteArray, seq: Byte) -> Boolean)? = null
        set(value) {
            field = value
            CommandBuilder.transport = value
        }

    /**
     * 已编好字节的原始出口：用于不走命令记录的原始帧。
     * MainViewModel 注入 `wifi.send`，和 [transport] 走同一条链路。
     */
    var rawTransport: ((bytes: ByteArray) -> Boolean)? = null
        set(value) {
            field = value
            CommandBuilder.rawTransport = value
        }

    private fun nextCmdSeq(): Byte = CommandBuilder.nextSeq()

    // ======================================================================
    //  小车实时运行状态（DAT 帧填充，只在内存）
    // ======================================================================

    /**
     * 小车遥测状态（只包含 DAT 帧能填的字段，连接字段由 MainViewModel 维护）。
     *
     * 数据来源：WifiLink 解析出的 DAT 帧。
     * WiFi 断开后不再收到 DAT，字段停在最后一次收到的值；
     * 进程重启则回到默认值。
     */
    private val _carStatus = MutableStateFlow(CarStatus())
    val carStatus: StateFlow<CarStatus> = _carStatus.asStateFlow()

    /**
     * 设备静态信息（DAT_INFO，**每次握手成功发一轮，之后不再周期发送**）。
     *
     * App 侧缓存责任：收到就存在内存里，UI 只读；未收到为 null。
     * 进程重启后重连会再走一次握手，所以即使小车没重启也能重新拿到（无需持久化）。
     * 若 App 重装/清缓存后仍拿不到（例如握手时帧丢失），用 `CMD_REQ_INFO` 主动补拉。
     */
    private val _deviceInfo = MutableStateFlow<DeviceInfo?>(null)
    val deviceInfo: StateFlow<DeviceInfo?> = _deviceInfo.asStateFlow()

    /** 非重复型 DAT_REQ 的上次触发时间（请求码 → 时间戳），用于防抖 */
    private val lastReqTime = mutableMapOf<Int, Long>()

    /** 需要 UI 提示的消息出口（由 MainViewModel 接到自己的 message 流） */
    var onNotice: ((String) -> Unit)? = null
    /** 握手版本不一致时通知上层断开链路（2026-11-28） */
    var onProtocolMismatch: (() -> Unit)? = null

    /**
     * 最近一条命令回执（`0x8E` 收到与否 / `0x8F` 执行结果），供「板子 WiFi 列表」这类
     * 需要明确反馈的流程使用。
     *
     * - [isAction] = false：`0x8E`，[code] 为 reason（0 已收到，1~5 拒收原因）；
     * - [isAction] = true：`0x8F`，[code] 为 state（1 完成 / 2 拒绝 / 3 超时 / 4 失败），[reason] 为原因码；
     * - 超时兜底也发一条，[code] = [REPLY_CODE_TIMEOUT]（-1），理由在 [statusText]；
     * - [level] 已按语义算好：0 正常 / 1 中性 / 2 失败，UI 直接上色。
     */
    data class ReplyEvent(
        val seq: Int,
        val kindType: Int,
        val isAction: Boolean,
        val code: Int,
        val reason: Int,
        val statusText: String,
        val level: Int
    )

    private val _replyEvents = MutableStateFlow<ReplyEvent?>(null)
    val replyEvents: StateFlow<ReplyEvent?> = _replyEvents.asStateFlow()

    /**
     * 拍照结果（`0x9A DAT_PHOTO_RESULT`，LEN=23）。事件型：一次拍照一帧。
     *
     * 成功后用 [ip]:[port] + [photoId] 访问副板 `http://<ip>:<port>/photo/<photoId>`；
     * 照片本体不经主板/串口，由 App 直连副板拉取。
     * [err]：见 命令.md 错误码（0 正常 / 7 串口超时 / 8 副板离线 / 9 地址未知 …）。
     */
    data class PhotoResult(
        val status: Int,
        val ok: Boolean,
        val err: Int,
        val photoId: Long,
        val bytes: Long,
        val width: Int,
        val height: Int,
        val captureMs: Int,
        val ip: String,
        val port: Int,
        val atMs: Long = System.currentTimeMillis()
    ) {
        /** 0xCD 查询命中在途拍照：主板回 status=4。 */
        val inFlight: Boolean get() = status == 4
    }

    private val _photoResult = MutableStateFlow<PhotoResult?>(null)
    val photoResult: StateFlow<PhotoResult?> = _photoResult.asStateFlow()

    /**
     * 板子保存的一条 WiFi（`0x96 DAT_WIFI_LIST`，2026-11-28）。
     *
     * 板子最多存 10 条，槽 0 是出厂默认（`jianglingApp`）且不可删除。
     * App 只拿到 SSID / 槽号 / 标志位，**密码不回传、不在 App 缓存**。
     */
    data class SavedWifi(
        val index: Int,
        val ssid: String,
        val isDefault: Boolean,
        val connected: Boolean
    )

    private val _wifiList = MutableStateFlow<List<SavedWifi>>(emptyList())
    val wifiList: StateFlow<List<SavedWifi>> = _wifiList.asStateFlow()

    /**
     * 命令的简单回复（`0x9F DAT_CMD_REPLY`）：`[seq][result]`。
     * result：0 执行失败 / 1 执行成功 / 2 未执行；详细原因只在日志里。
     */
    data class CmdReply(val seq: Int, val result: Int) {
        val ok: Boolean get() = result == M.CMD_RESULT_OK
    }

    private val _cmdReply = MutableStateFlow<CmdReply?>(null)
    val cmdReply: StateFlow<CmdReply?> = _cmdReply.asStateFlow()

    /** 最近一次成功拍照的 photoId；0xCD 查询默认查它。 */
    @Volatile
    private var lastPhotoId: Long = 0L

    /**
     * 0xCD 查询拍照状态（幂等只读）：主板用缓存回答，不重新拍照。
     * 结果仍走 0x9A，由 [photoResult] 发布：一致 → 成功元数据；不一致/缓存空 → err=6。
     */
    fun queryPhotoStatus(photoId: Long = lastPhotoId): Byte? {
        val payload = ByteArray(4)
        payload[0] = ((photoId ushr 24) and 0xFF).toByte()
        payload[1] = ((photoId ushr 16) and 0xFF).toByte()
        payload[2] = ((photoId ushr 8) and 0xFF).toByte()
        payload[3] = (photoId and 0xFF).toByte()
        return sendCommandRaw(
            M.CMD_PHOTO_STATUS,
            payload,
            "查询拍照状态 id=$photoId"
        )
    }

    /** UI 处理完（展示/保存/提示）后清空，避免旋转屏幕重复弹窗。 */
    fun consumePhotoResult() {
        _photoResult.value = null
    }

    companion object {
        /** App 侧超时兜底码（不在协议里）：时限内没收到 `0x8E` */
        const val REPLY_CODE_TIMEOUT = -1

        /** 超时计数汇总周期（诊断日志，不改变任何超时判定） */
        private const val TIMEOUT_SUMMARY_MS = 10_000L

        /**
         * 同一 (cmdType, SEQ) 的回执判重窗口（2026-11-27）。
         * SEQ 是 u8，50 ms 节拍下最快 12.8 s 回绕一圈，2 s 窗口不会误伤正常命令。
         */
        private const val ACK_REUSE_WINDOW_MS = 2_000L

        /**
         * 流式命令（`0xEB` / `0xEC`）入库采样间隔（2026-11-28）。
         *
         * 按住轮盘时约 20 帧/秒，全量落库会把记录列表冲掉；同 TYPE 至少隔 300 ms 记一条，
         * 停车帧不受限。记录的 TYPE 与载荷仍是真实发出的字节。
         */
        private const val STREAM_RECORD_MIN_INTERVAL_MS = 300L

        /** 0xC0 会话初始化的完整 CMD TYPE（KIND_CMD + KIND_TYPE 0x00） */
        val SESSION_INIT_TYPE = M.typeOf(M.KIND_CMD, M.CMD_SESSION_INIT).toInt() and 0xFF
    }

    /** 流式命令上次入库时间（按 KIND_TYPE 记），用于 [recordStreamingCommand] 采样 */
    private val _streamRecordAt = HashMap<Int, Long>()

    /**
     * 会话握手（`0xC0`）的回执 reason：null = 还没收到。
     *
     * 协议 22 取消了独立的 `ACK_SESSION_INIT`，握手成功判定改为
     * `DAT_ACK(0x8E, cmdType=0xC0, reason=0)`；不匹配时 reason 为 1。
     * 这里不进命令回填队列，MainViewModel 只用它判断"这次连接握手成功没有"。
     */
    private val _sessionAck = MutableStateFlow<Int?>(null)
    val sessionAck: StateFlow<Int?> = _sessionAck.asStateFlow()

    /** 每次新连接发送 0xC0 之前清空，避免把上一次连接的成功应答当成这一次的 */
    fun resetSessionAck() {
        _sessionAck.value = null
        // 新链路 = 新会话：设备会重新进入广播期，认领标志必须复位（数据.md §3.6）
        stablePushConfirmed = false
    }

    /**
     * 新链路整体重置（2026-11-26，重连规则改为「直接丢弃」）。
     *
     * 清空：待确认命令、请求节流表、DAT/LOG 的 SEQ 去重窗口、命令序号（归零）。
     * 不清：`carStatus` / `deviceInfo` 这类已缓存的业务数据，页面上的最后值保持不变。
     * 不补发、不续传：上一条连接里没收到回执的命令直接作废。
     */
    fun resetForNewLink() {
        pendingCmds.clear()
        lastReqTime.clear()
        logSeqWindow.clear()
        datSeqWindow.clear()
        // 新会话 SEQ 从 0 重新开始：ACK 去重窗口必须一起清，否则同号回执会被误判成重发。
        ackWindow.clear()
        CommandBuilder.resetSeq()
        resetSessionAck()
        publishPending()
        WireLog.log("LINK RESET 新连接：命令/DAT/LOG 队列与序号已清零，缓存数据保留")
    }

    // ---- 稳定数据推送开关（数据.md §3.6）：收到稳定帧后回一次 CMD_EXT(familyId=1, op=0) ----

    /**
     * 扩展命令出口：由 MainViewModel 注入 `wifi.sendExtCommand`。
     * 参数顺序：familyId / flags / args / seq。
     */
    var extTransport: ((familyId: Int, flags: Int, args: ByteArray, seq: Byte) -> Boolean)? = null

    /** 本会话是否已经认领过：每个 TCP 会话最多回一条，避免自己占流量 */
    private var stablePushConfirmed = false

    /** 稳定数据集（0x87/0x88/0x8B/0x8C/0x8D）最后一次更新的时刻（elapsedRealtime） */
    private val _stableDataUpdatedAt = MutableStateFlow(0L)
    val stableDataUpdatedAt: StateFlow<Long> = _stableDataUpdatedAt.asStateFlow()

    /**
     * 收到稳定帧：记时间戳，并按会话回一次认领命令。
     * 设备收不到确认也只会推 10 s，所以发送失败不重试（下一次广播期还会再来）。
     */
    private fun onStableDataReceived() {
        _stableDataUpdatedAt.value = android.os.SystemClock.elapsedRealtime()
        if (stablePushConfirmed) return
        val out = extTransport ?: return
        val ok = out(
            M.EXT_FAMILY_STABLE_PUSH,
            0,
            byteArrayOf(M.EXT_STABLE_OP_CONFIRM.toByte()),
            nextCmdSeq()
        )
        if (ok) {
            stablePushConfirmed = true
            WireLog.log("PUSH 已认领稳定数据（CMD_EXT familyId=1 op=CONFIRM）")
        }
    }

    /** 设置页面手动「重新拉一轮」：请求设备重播广播期（受设备 10 s 上限） */
    fun requestStablePushReplay() {
        val out = extTransport ?: return
        stablePushConfirmed = false
        out(
            M.EXT_FAMILY_STABLE_PUSH,
            0,
            byteArrayOf(M.EXT_STABLE_OP_REANNOUNCE.toByte()),
            nextCmdSeq()
        )
        WireLog.log("PUSH 请求重播一轮（CMD_EXT familyId=1 op=REANNOUNCE）")
    }

    /**
     * 链路生命周期复位：命令通道不再是 READY 时调用。
     *
     * `0x88` 是事件型，主板只在「端点变化 / 新客户端接入」时推；App 这边必须跟着清空，
     * 否则断线期间界面会一直显示上一条连接的副板地址，重启后也分不清"没收到"和"旧地址"。
     * 设备码（`0x8B`）同理，等新会话重推。
     */
    fun resetLinkScoped() {
        val current = _carStatus.value
        if (current.videoEndpointAvailable == null && current.videoIp == null &&
            current.videoPort == null && current.deviceId == null &&
            current.clientId == null && current.aiActivationCode == null
        ) {
            return
        }
        _carStatus.value = current.copy(
            videoEndpointAvailable = null,
            videoIp = null,
            videoPort = null,
            videoEndpointSource = null,
            deviceId = null,
            clientId = null,
            aiActivationCode = null
        )
        WireLog.log("LINK RESET 已清空副板地址/小智身份，等待新会话重推")
    }

    /**
     * 副板 UDP 8083 广播发现的端点（全自动兜底，不需要手填地址）。
     *
     * 0x88 已经给出可用端点时以 0x88 为准，UDP 结果不覆盖；
     * 板间串口关闭（0x88 恒 state=0）时才由这里填地址。
     */
    fun onPeerEndpoint(ip: String, port: Int, mac: String) {
        val current = _carStatus.value
        if (current.videoEndpointSource == "0x88" && current.videoEndpointAvailable == true) {
            return
        }
        _carStatus.value = current.copy(
            videoEndpointAvailable = true,
            videoIp = ip,
            videoPort = port,
            videoEndpointSource = "UDP"
        )
        WireLog.log("PEER DISC 采用 $ip:$port mac=$mac")
    }

    /**
     * UDP 广播过期（6 s 没再收到）：只清 UDP 来源的端点。
     * 回到"未知"（null）而不是"不可用"，避免把广播丢失误报成副板离线。
     */
    fun onPeerEndpointLost() {
        val current = _carStatus.value
        if (current.videoEndpointSource != "UDP") return
        _carStatus.value = current.copy(
            videoEndpointAvailable = null,
            videoIp = null,
            videoPort = null,
            videoEndpointSource = null
        )
        WireLog.log("PEER DISC 清空 UDP 端点，等待下一次广播")
    }

    /**
     * 是否允许解析 DAT。
     *
     * 握手回执 `0x8E(cmdType=0xC0)` 的 reason != 0（常见 1 = 未握手 / 版本不匹配）时关闭，
     * 双方都**不得再按当前格式解析 DAT**。默认放行（回执可能丢包而 DAT 已经到达），
     * 只有握手明确失败时才关闭，下一次握手成功再打开。
     */
    private var datParseEnabled = true

    init {
        // 帧统一由 WifiLink 解析后经 onExternalFrame 送进来，本类不直接连任何链路
    }

    // ======================================================================
    //  命令发送（只发一次，不做任何自动补发 / 自动重查）
    // ======================================================================

    /**
     * 发送命令并建本地记录（int 参数入口）。
     *
     * @return 本次实际使用的 SEQ；发送失败返回 null（由 MainViewModel 提示）
     */
    fun sendCommand(kindType: Int, param: Int): Byte? {
        val payload = payloadOf(kindType, param)
        return sendCommandRaw(
            kindType,
            payload,
            cmdContent(kindType, if (payload.isEmpty()) 0 else U.u8(payload, 0))
        )
    }

    /**
     * 直接按 PAYLOAD 发送（变长命令走这里，例如 WiFi 凭据）。
     *
     * @return 本次实际使用的 SEQ；发送失败返回 null
     */
    fun sendCommandRaw(kindType: Int, payload: ByteArray, content: String): Byte? {
        val seq = nextCmdSeq()
        if (!send(kindType, payload, seq)) return null

        // 先入待确认队列（内存，最多 64 条），再落库建记录
        enqueuePending(seq.toU8(), kindType)
        recordSentCommand(seq.toU8(), kindType, payload, content)
        return seq
    }

    /**
     * 落库一条**已发出**的命令：`kindType` + 16 进制载荷都存。
     *
     * `code` = `[TYPE][LEN][PAYLOAD...]` 的十六进制（见 [frameCode]），
     * 记录列表直接拆这段显示，不依赖 `content` 的中文名。
     * 0xC0 会话握手也走这里（见 [sendSessionInit]），保证「App 发出的每条命令都有记录」。
     */
    fun recordSentCommand(seq: Int, kindType: Int, payload: ByteArray, content: String) {
        viewModelScope.launch {
            withContext(Dispatchers.IO) {
                commandRepository.add(
                    Command(
                        seq = seq and 0xFF,
                        role = M.ROLE_SEND,
                        kindType = kindType,
                        content = content,
                        code = frameCode(M.KIND_CMD, kindType, payload),
                        sendTime = System.currentTimeMillis()
                    )
                )
            }
        }
    }

    /**
     * 会话握手（`0xC0`）：SEQ 固定 [M.SEQ_INIT]=0，发送后同样入库。
     *
     * 之前握手直接走 [CommandBuilder]，是「记录里只剩停止」的另一处漏记点。
     */
    fun sendSessionInit(): Boolean {
        val payload = M.cmdPayload(M.CMD_SESSION_INIT, 0)
        if (!send(M.CMD_SESSION_INIT, payload, M.SEQ_INIT)) return false
        recordSentCommand(
            M.SEQ_INIT.toInt(),
            M.CMD_SESSION_INIT,
            payload,
            "会话初始化（协议版本 ${M.PROTOCOL_VERSION}）"
        )
        return true
    }

    /**
     * 真正的发送出口：交给第③层 [CommandBuilder]（内部走唯一 TCP 长连接）。
     */
    private fun send(kindType: Int, payload: ByteArray, seq: Byte): Boolean =
        CommandBuilder.send(kindType, payload, seq)

    // ---- 板子 WiFi（2026-11-28）：只保留查看 / 添加 / 删除三个命令 ----
    // 配网命令 `0xC4`（WiFi 模式）/ `0xC5`（STA 凭据）/ `0xC6`（AP 凭据）/
    // `0xC8`（提交初始化）/ `0xC9`（查询初始化状态）在固件侧已整组废弃（不再执行），
    // 对应发送方法已从 App 侧删除；`0xCA`（清数据重启）固件保留，但 App 已无入口。

    /** 查看板子保存的 WiFi（`0xCE`）：逐条走 `0x96`，结束标志是 `0x9F(result=1)`。 */
    fun requestWifiList(): Byte? {
        // 每次查看都重新累积，避免上一次的条目混进新结果。
        _wifiList.value = emptyList()
        return sendCommandRaw(M.CMD_WIFI_LIST, ByteArray(0), "查看板子保存的 WiFi")
    }

    /** 给板子添加一条 WiFi（`0xCF`）：只写存储、不立即换网；密码不写进数据库 content。 */
    fun addWifi(ssid: String, password: String): Byte? {
        val payload = M.wifiCredentialPayload(ssid, password)
        if (payload == null) {
            onNotice?.invoke("WiFi 凭据不合法：SSID 需 1~32 字节，密码留空或 8~63 字节，总长不超过 96 字节")
            return null
        }
        return sendCommandRaw(M.CMD_WIFI_ADD, payload, "添加 WiFi（SSID=$ssid）")
    }

    /** 删除板子保存的第 [index] 条（`0xD5`）：槽 0 不可删，板子会回 result=2（未执行）。 */
    fun deleteWifi(index: Int): Byte? =
        sendCommandRaw(
            M.CMD_WIFI_DELETE,
            M.cmdPayload(M.CMD_WIFI_DELETE, index),
            "删除 WiFi 槽 $index"
        )

    /**
     * 移动（`0xEB CMD_MOVE_VECTOR`）：`[前后][转向]`，偏置 128 的无符号。
     *
     * `forward` 正 = 前进；`turn` 正 = **左转**（对外保持旧语义，线上编码时统一取反一次，
     * 协议里 >128 才是右转）。两字节都必须在 27~229，非法码由 App 侧先夹到 -100~100。
     *
     * **每条都入库**（2026-11-28 修正）：以前这里直接走 [CommandBuilder]、完全不落库，
     * 记录里只剩松手补发的 `0xE0 停止`，看起来像「所有命令都是停止」。
     * 流式帧按 [STREAM_RECORD_MIN_INTERVAL_MS] 采样入库，避免 20 帧/秒刷库；
     * 停车帧（载荷 `80 80`）不受节流限制，保证每次松手都有记录。
     */
    fun sendMove(forward: Int, turnLeftPositive: Int): Boolean {
        val payload = byteArrayOf(M.moveByte(forward), M.moveByte(-turnLeftPositive))
        val seq = nextCmdSeq()
        if (!send(M.CMD_MOVE_VECTOR, payload, seq)) return false
        recordStreamingCommand(
            seq.toU8(),
            M.CMD_MOVE_VECTOR,
            payload,
            "移动（前后 $forward，转向 $turnLeftPositive）"
        )
        return true
    }

    /**
     * 云台矢量（`0xEC`）流式帧：`[pan][tilt]`，各 int8 只取符号（+1 / -1 / 0）。
     *
     * `pan` 正 = 向右；`tilt` 正 = 向上；每条命令该轴转 1°。与移动帧相互独立、独立计时。
     * 同样入库（节流规则同 [sendMove]）。
     */
    fun sendGimbalVector(pan: Int, tilt: Int): Boolean {
        val payload = CommandBuilder.vectorPayload(pan, tilt)
        val seq = nextCmdSeq()
        if (!send(M.CMD_GIMBAL_VECTOR, payload, seq)) return false
        recordStreamingCommand(
            seq.toU8(),
            M.CMD_GIMBAL_VECTOR,
            payload,
            "云台矢量（pan $pan，tilt $tilt）"
        )
        return true
    }

    /**
     * 流式命令入库节流（2026-11-28）。
     *
     * 轮盘/云台按住期间约每 50 ms 一帧，全量落库会在几秒内写出上千行、把记录列表冲掉。
     * 规则：
     *  - 停车 / 回中帧（两字节都是 `0x00` 或 `0x80`）**必记**，每次松手都有一条；
     *  - 其余帧同一 TYPE 至少间隔 [STREAM_RECORD_MIN_INTERVAL_MS] 记一条（约 3 帧/秒）。
     * 记录的 `code` 仍是**真实发出**的 TYPE+LEN+PAYLOAD，只是采样密度受控。
     */
    private fun recordStreamingCommand(
        seq: Int,
        kindType: Int,
        payload: ByteArray,
        content: String
    ) {
        val now = System.currentTimeMillis()
        val neutral = payload.all { it == 0.toByte() || it.toInt() == 0x80 }
        val lastAt = _streamRecordAt.getOrDefault(kindType, 0L)
        if (!neutral && now - lastAt < STREAM_RECORD_MIN_INTERVAL_MS) return
        _streamRecordAt[kindType] = now
        logTxPayload(seq, kindType, payload)
        recordSentCommand(seq, kindType, payload, content)
    }

    /**
     * 2026-11-28 0xEB 换位排查取证：把**真正上线**的两个载荷字节按线上顺序打成一行日志，
     * 与主板 `MotionManager.cpp` 的 `MOTOR seq=.. rx=b0,b1 fwd=.. turn=..` 逐字节对照。
     *
     * 线上语义固定 `[0]=前后`、`[1]=转向`（见 [M.CMD_MOVE_VECTOR]），这里原样打印，不做任何换位；
     * 0xEB 打印偏置解码后的前后/转向，0xEC 打印 pan/tilt 符号。
     */
    private fun logTxPayload(seq: Int, kindType: Int, payload: ByteArray) {
        if (payload.size != 2) return
        val b0 = payload[0].toInt() and 0xFF
        val b1 = payload[1].toInt() and 0xFF
        when (kindType) {
            M.CMD_MOVE_VECTOR -> WireLog.log(
                "TX 0xEB seq=%d payload=%02X %02X 前后=%d 转向=%d".format(
                    seq, b0, b1, b0 - M.MOVE_PAYLOAD_BIAS, b1 - M.MOVE_PAYLOAD_BIAS
                )
            )
            M.CMD_GIMBAL_VECTOR -> WireLog.log(
                "TX 0xEC seq=%d payload=%02X %02X pan=%d tilt=%d".format(
                    seq, b0, b1, payload[0].toInt(), payload[1].toInt()
                )
            )
            else -> Unit
        }
    }

    /**
     * 按 KIND_TYPE 组装 PAYLOAD：**唯一组装入口在 [M.cmdPayload]**，
     * 调试页的长度校验也调 [M.cmdLenRange]，保证"校验的 LEN"和实际发出的 PAYLOAD 长度一致。
     *
     * - 无参数：`CMD_STOP` / `CMD_REQ_RECORD` / `CMD_REQ_INFO` / `CMD_WIFI_STATUS` → 0 字节；
     * - 运动命令（0~100 挡位）与云台/查询/音频（0~255）由 M.cmdPayload 按类型分组；
     * - 添加 WiFi（`0xCF`）是变长凭据，走 [sendCommandRaw] + [M.wifiCredentialPayload]；
     * - 未知 TYPE 在 [M.payloadLenRange] 里没有，[FrameCodec.encode] 会拒绝；
     * - `CMD_SESSION_INIT` 固定发当前协议版本（正常流程由 MainViewModel 在 WiFi READY 时自动发送，这里只是兜底）。
     */
    private fun payloadOf(kindType: Int, param: Int): ByteArray = M.cmdPayload(kindType, param)

    /** 命令的中文含义（数据库 content 字段用它，不存原始字节） */
    private fun cmdContent(kindType: Int, param: Int): String {
        val name = M.cmdName(kindType)
        return when (kindType) {
            // 查询序列号：参数是被查询的 SEQ，不是百分比
            M.CMD_QUERY_SEQ -> "$name（SEQ $param）"
            // 云台：0~255 线性映射到角度
            M.CMD_PITCH, M.CMD_YAW -> "$name（$param/255）"
            // 音频自检：0/1/2 三个固定动作
            M.CMD_AUDIO_TEST -> when (param) {
                0 -> "$name（启动提示音）"
                1 -> "$name（1 kHz 测试音）"
                2 -> "$name（停止）"
                else -> "$name（参数 $param）"
            }
            // 音量调节：0~100 百分比，0 = 静音、100 = 满量程
            M.CMD_VOLUME -> "$name（$param%）"
            // 录音：时长（秒），录完设备自动回放
            M.CMD_RECORD -> "$name（${param} 秒）"
            // 横移命令：参数是 0~100 的百分比（0xE1~0xE4 已废弃，不再有对应分支）
            M.CMD_LEFT_SHIFT, M.CMD_RIGHT_SHIFT -> "$name（$param%）"
            // WiFi 模式：0=STA / 1=AP / 2=APSTA
            M.CMD_WIFI_MODE -> when (param) {
                0 -> "$name（STA 连路由器）"
                1 -> "$name（AP 自建热点）"
                2 -> "$name（APSTA）"
                else -> "$name（参数 $param）"
            }
            else -> name
        }
    }

    /**
     * 二进制码源码：TYPE + LEN + PAYLOAD 的十六进制（协议 22 带 LEN）。
     * KIND 已经编码在 TYPE 的高 2 位里，LEN 是 PAYLOAD 的字节数，一串码就能还原整条命令。
     */
    private fun frameCode(kind: Int, kindType: Int, payload: ByteArray): String {
        val body = byteArrayOf(M.typeOf(kind, kindType), payload.size.toByte()) + payload
        return U.hex(body)
    }

    // ======================================================================
    //  帧分发
    // ======================================================================

    /**
     * 帧分发（协议 22）。
     *
     * 方向拦截已在 [FrameCodec] 完成：接收方向只会有 LOG 与 DAT，
     * CMD / CMD_EXT 到不了这里，所以这里只有两条分支。
     */
    private fun handleFrame(frame: Frame) {
        when (frame) {
            is Frame.Log -> handleLogFrame(frame)
            is Frame.Dat -> handleDatFrame(frame)
        }
    }

    /**
     * DAT 帧 → 回执/执行状态/填充 [carStatus]（不落库）。
     *
     * 协议 22：帧内 LEN 定界，PAYLOAD 长度已由 [FrameCodec] 按 TYPE 允许范围校验。
     * 定长定点数一律大端，`0xFFFF` = 无效；**只收原始量，换算全在 App**：
     * - DAT_ACK(0x8E)   → `[cmdType][seq][reason][保留]`，回执见 [handleDatAck]
     * - DAT_ACTION_STATE(0x8F) → `[cmdType][seq][state][reason]`，见 [handleActionState]
     * - DAT_BAT(0x80)   → PAYLOAD=[电压 u16 0.01V]（2 Byte）；电量由 [M.batteryPercentFromVoltage] 换算
     * - DAT_US(0x81)    → PAYLOAD=[距离 u16 cm]（2 Byte）
     * - DAT_WHEEL(0x82) → PAYLOAD=[rps int16]（2 Byte，单位 0.01 r/s，`0xFFFF` 无效）
     *                  单路真实读数按 v = r/s × π × 0.068 换成 m/s
     * - DAT_INFO_VERSION/POWER/STORAGE(0x83/0x84/0x85) → 静态信息，三个独立 TYPE（与固件一致）
     * - DAT_WIFI_STATUS(0x86) → WiFi 模式/状态/IP/RSSI（8 Byte，仅查询后补发一帧）
     * - DAT_MEM(0x90)  → 内存与运行状态（16 Byte，低频）
     * - DAT_REQ(0xA0)  → 小车请求 App 发命令（请求码 + 参数），App 映射成正常 CMD 发出
     * - DAT_VISION(0x94) → 视觉结果：类别 / 数量 / 位置 / 置信度 / `frameId` / `tsMs`（16 Byte）
     *
     * SEQ 去重：DAT 维护最近 64 条 SEQ 窗口，重复 SEQ（断连重发/重传）直接丢弃。
     */
    private fun handleDatFrame(frame: Frame.Dat) {
        val payload = frame.payload

        // ---- 回执 / 执行状态 / 命令简单回复必须最先处理：握手成败、命令对账都靠它们，且不受 DAT 解析开关影响 ----
        if (frame.kindType == M.DAT_ACK || frame.kindType == M.DAT_ACTION_STATE ||
            frame.kindType == M.DAT_CMD_REPLY
        ) {
            if (!datSeqWindow.accept(frame.seq.toU8())) return
            when (frame.kindType) {
                M.DAT_ACK -> handleDatAck(payload)
                M.DAT_ACTION_STATE -> handleActionState(payload)
                else -> handleCmdReply(payload)
            }
            return
        }

        // 握手 version 不匹配时不再解析 DAT，避免把旧格式当新格式用
        if (!datParseEnabled) return

        // ---- 静态信息 / 内存状态 / 小车请求 / WiFi 状态，不改变 carStatus 的公共分支 ----
        when (frame.kindType) {
            M.DAT_INFO_VERSION, M.DAT_INFO_POWER, M.DAT_INFO_STORAGE -> {
                if (!datSeqWindow.accept(frame.seq.toU8())) return
                parseDeviceInfo(frame.kindType, payload)
                return
            }
            M.DAT_WIFI_STATUS -> {
                if (!datSeqWindow.accept(frame.seq.toU8())) return
                _carStatus.value = parseWifiStatus(payload, _carStatus.value)
                return
            }
            M.DAT_INIT_STATE -> {
                if (!datSeqWindow.accept(frame.seq.toU8())) return
                _carStatus.value = parseInitState(payload, _carStatus.value)
                onStableDataReceived()
                return
            }
            M.DAT_MEM -> {
                if (!datSeqWindow.accept(frame.seq.toU8())) return
                _carStatus.value = parseMem(payload, _carStatus.value)
                return
            }
            M.DAT_REQ -> {
                if (!datSeqWindow.accept(frame.seq.toU8())) return
                handleDatReq(payload)
                return
            }
            // 视觉结果（0x94）：字段越界整帧丢弃，**不占 SEQ 窗口、不改任何状态**
            M.DAT_VISION -> {
                val vision = parseVision(payload) ?: return
                if (!datSeqWindow.accept(frame.seq.toU8())) return
                if (!isVisionNewer(vision, _carStatus.value.vision)) return
                _carStatus.value = _carStatus.value.copy(vision = vision)
                return
            }
            // 板子保存的 WiFi 列表（0x96）：每帧一条，按槽号累积；结束标志是 0x9F(result=1)
            M.DAT_WIFI_LIST -> {
                if (payload.size < M.DAT_WIFI_LIST_HEADER_LEN + 1) return
                if (!datSeqWindow.accept(frame.seq.toU8())) return
                val index = U.u8(payload, 1)
                val flags = U.u8(payload, 2)
                val ssidLen = U.u8(payload, 3)
                if (ssidLen == 0 || payload.size < M.DAT_WIFI_LIST_HEADER_LEN + ssidLen) return
                val ssid = String(payload, M.DAT_WIFI_LIST_HEADER_LEN, ssidLen, Charsets.UTF_8)
                val entry = SavedWifi(
                    index = index,
                    ssid = ssid,
                    isDefault = (flags and M.WIFI_LIST_FLAG_DEFAULT) != 0,
                    connected = (flags and M.WIFI_LIST_FLAG_CONNECTED) != 0
                )
                _wifiList.value = (_wifiList.value.filterNot { it.index == index } + entry)
                    .sortedBy { it.index }
                return
            }
            // 拍照结果（0x9A）：事件型，不进 carStatus、不改任何状态，只单独发布
            M.DAT_PHOTO_RESULT -> {
                if (payload.size < 23) return
                if (!datSeqWindow.accept(frame.seq.toU8())) return
                val status = U.u8(payload, 1)
                val err = U.u8(payload, 2)
                val ip = "${U.u8(payload, 17)}.${U.u8(payload, 18)}." +
                        "${U.u8(payload, 19)}.${U.u8(payload, 20)}"
                _photoResult.value = PhotoResult(
                    status = status,
                    ok = status == 3 && err == 0,
                    err = err,
                    photoId = U.u32be(payload, 3),
                    bytes = U.u32be(payload, 7),
                    width = U.u16be(payload, 11),
                    height = U.u16be(payload, 13),
                    captureMs = U.u16be(payload, 15),
                    ip = ip,
                    port = U.u16be(payload, 21)
                )
                if (status == 3 && err == 0) {
                    lastPhotoId = U.u32be(payload, 3)
                }
                return
            }
        }

        // 帧合法后才占 SEQ 窗口：长度不符的帧不算"已处理"，否则会把同 SEQ 的补发也挡掉
        if (!datSeqWindow.accept(frame.seq.toU8())) return

        val current = _carStatus.value
        val updated = when (frame.kindType) {

            // ---- 电池：小车只报电压，电量百分比由 App 按曲线算 ----
            M.DAT_BAT -> {
                val voltageRaw = U.u16be(frame.payload, 0)
                if (voltageRaw == M.DAT_INVALID_U16) {
                    current
                } else {
                    val voltage = voltageRaw / M.DAT_BAT_VOLTAGE_SCALE
                    current.copy(
                        batteryVoltage = voltage,
                        battery = M.batteryPercentFromVoltage(voltage)
                    )
                }
            }

            // ---- 超声波（cm；0xFFFF = 无效，保持上一次的值）----
            M.DAT_US -> {
                val dist = U.u16be(frame.payload, 0)
                current.copy(obstacleDistance = if (dist != M.DAT_INVALID_U16) dist else current.obstacleDistance)
            }

            // ---- 0x89 DAT_IR 已废弃：红外改作左后轮转速传感器，转速走 DAT_WHEEL ----

            // ---- 副板内存（0x8A，主板转推副板 0xF3 心跳）----
            M.DAT_PEER_INFO -> {
                val psram = U.u16be(payload, 0)
                current.copy(
                    peerPsramFreeKb = if (psram == M.DAT_INVALID_U16) null else psram,
                    peerHeapFreeKb = U.u16be(payload, 2),
                    peerHeapTotalKb = U.u16be(payload, 4)
                )
            }

            // ---- 副板视频端点（事件型；state=0 时 ip/port 归零，App 不再尝试取流）----
            M.DAT_VIDEO_ENDPOINT -> {
                onStableDataReceived()
                val available = (payload[0].toInt() and 0xFF) == 1
                if (!available) {
                    if (current.videoEndpointSource == "UDP" && current.videoEndpointAvailable == true) {
                        // 板间串口未启用时 0x88 恒 state=0，别把 UDP 已经发现的地址清掉
                        WireLog.log(
                            "VIDEO RX 0x88 state=0：保留 UDP 端点 ${current.videoIp}:${current.videoPort}"
                        )
                        current
                    } else {
                        WireLog.log("VIDEO RX 0x88 state=0 不可用（副板离线或端点未上报）")
                        current.copy(
                            videoEndpointAvailable = false,
                            videoIp = null,
                            videoPort = null,
                            videoEndpointSource = null
                        )
                    }
                } else {
                    val ip = "${payload[1].toInt() and 0xFF}.${payload[2].toInt() and 0xFF}." +
                        "${payload[3].toInt() and 0xFF}.${payload[4].toInt() and 0xFF}"
                    val port = U.u16be(payload, 5)
                    WireLog.log("VIDEO RX 0x88 state=1 url=http://$ip:$port/stream")
                    if (port != 0) {
                        current.copy(
                            videoEndpointAvailable = true,
                            videoIp = ip,
                            videoPort = port,
                            videoEndpointSource = "0x88"
                        )
                    } else if (current.videoEndpointSource == "UDP") {
                        current
                    } else {
                        current.copy(
                            videoEndpointAvailable = false,
                            videoIp = null,
                            videoPort = null,
                            videoEndpointSource = null
                        )
                    }
                }
            }

            // ---- 小智 Device-Id（0x8B，每个 TCP 会话一次）：小写冒号 MAC，显示与复制同格式 ----
            M.DAT_DEVICE_ID -> {
                val mac = payload.joinToString(":") { "%02x".format(it.toInt() and 0xFF) }
                WireLog.log("DEVICE RX 0x8B 设备码=$mac")
                onStableDataReceived()
                current.copy(deviceId = mac)
            }

            // ---- 小智 Client-Id（0x8C，每个 TCP 会话一次）：UUID v4 文本 ----
            M.DAT_CLIENT_ID -> {
                val cid = payload.toString(Charsets.US_ASCII)
                WireLog.log("DEVICE RX 0x8C Client-Id=$cid")
                onStableDataReceived()
                current.copy(clientId = cid)
            }

            // ---- 小智激活码（0x8D，事件型）：拿到后显示，用户去控制台输入 ----
            M.DAT_AI_ACTIVATION -> {
                val code = payload.toString(Charsets.US_ASCII)
                WireLog.log("DEVICE RX 0x8D 激活码=$code")
                onStableDataReceived()
                current.copy(aiActivationCode = code)
            }

            // ---- 轮转速（0x82，LEN=2 单值 int16 0.01 r/s；0xFFFF = 无效，保持上一次的值）----
            M.DAT_WHEEL -> {
                if (U.u16be(payload, 0) == M.DAT_INVALID_U16) {
                    current
                } else {
                    val rps = U.i16be(payload, 0) / M.DAT_WHEEL_RPS_SCALE
                    // 轮胎直径以 DAT_INFO 上报值为准（mm → m），未收到或无效才回退到 App 常量
                    val diameterM = _deviceInfo.value?.wheelDiameterMm
                        ?.takeIf { it > 0 }
                        ?.div(1000.0)
                        ?: M.WHEEL_DIAMETER_M
                    current.copy(
                        wheelLeftRps = rps,
                        speed = M.wheelRpsToMps(rps, diameterM)
                    )
                }
            }

            // ---- 舵机角度（0x91，LEN=4：[pan int16][tilt int16]，单位 1°，大端）----
            M.DAT_GIMBAL -> current.copy(
                gimbalPanDeg = U.i16be(payload, 0),
                gimbalTiltDeg = U.i16be(payload, 2)
            )

            else -> current
        }
        _carStatus.value = updated
    }

    /**
     * DAT_INFO 静态信息：三个独立 TYPE 各自到达，App 按类型**合并缓存**到 [deviceInfo]。
     *
     * 固件只在"握手成功回完 0x8E 之后"发一轮；App 负责缓存，不要求周期重发。
     * 三个 TYPE（与固件一致，**没有子类型字节**，TYPE 本身已区分）：
     * - `0x83` VERSION（20 B）：固件 major/minor/patch + 协议版本 + 型号 16 B
     * - `0x84` POWER（5 B）：电池串数 + 化学类型 + 轮径 u16(mm，大端) + 最高速度百分比
     * - `0x85` STORAGE（6 B）：Flash u16(MB) + PSRAM u16(KB) + 能力位图 u16
     */
    private fun parseDeviceInfo(kindType: Int, p: ByteArray) {
        val old = _deviceInfo.value ?: DeviceInfo()
        val now = System.currentTimeMillis()
        val updated = when (kindType) {
            M.DAT_INFO_VERSION -> old.copy(
                fwMajor = U.u8(p, 0),
                fwMinor = U.u8(p, 1),
                fwPatch = U.u8(p, 2),
                protocolVersion = U.u8(p, 3),
                model = U.ascii(p, 4, M.DAT_INFO_MODEL_BYTES),
                receivedAt = now
            )
            M.DAT_INFO_POWER -> old.copy(
                batteryCells = U.u8(p, 0),
                batteryChemistry = U.u8(p, 1),
                wheelDiameterMm = U.u16be(p, 2).takeUnless { it == M.DAT_INVALID_U16 } ?: 0,
                maxGear = U.u8(p, 4),
                receivedAt = now
            )
            M.DAT_INFO_STORAGE -> old.copy(
                flashMb = U.u16be(p, 0).takeUnless { it == M.DAT_INVALID_U16 },
                psramKb = U.u16be(p, 2).takeUnless { it == M.DAT_INVALID_U16 },
                capabilityBits = U.u16be(p, 4),
                receivedAt = now
            )
            // 0x92：副板信息（型号 8B + Flash MB + PSRAM MB + PSRAM 剩余 KB + 堆剩余 KB）
            // 2026-11-26 起全部为副板运行时实测值（0xF6 容量 + 0xF3 心跳），不再是工程配置镜像
            M.DAT_SUB_INFO -> old.copy(
                subModel = U.ascii(p, 0, 8),
                subFlashMb = U.u16be(p, 8).takeUnless { it == 0 || it == M.DAT_INVALID_U16 },
                subPsramMb = U.u16be(p, 10).takeUnless { it == 0 || it == M.DAT_INVALID_U16 },
                subPsramFreeKb = U.u16be(p, 12).takeUnless { it == M.DAT_INVALID_U16 },
                subHeapFreeKb = U.u16be(p, 14).takeUnless { it == M.DAT_INVALID_U16 },
                receivedAt = now
            )
            else -> old
        }
        _deviceInfo.value = updated
    }

    /**
     * DAT_MEM 内存与运行状态（16 Byte）。
     *
     * `0xFFFF`（u16）/ `0xFFFFFFFF`（u32）/ 队列水位 `0xFF` = 无效：保留上一次的值，
     * 不用 0 冒充"没有内存"。内部 RAM 与 PSRAM **分开存**，不合并成一个 free。
     */
    private fun parseMem(p: ByteArray, current: CarStatus): CarStatus {
        fun keepU16(old: Int?, index: Int): Int? =
            U.u16be(p, index).takeUnless { it == M.DAT_INVALID_U16 } ?: old

        fun keepQueue(b: Byte, old: Int?): Int? =
            U.u8(b).takeUnless { it == 0xFF } ?: old

        val uptimeRaw = U.u32be(p, 8)
        return current.copy(
            ramFreeKb = keepU16(current.ramFreeKb, 0),
            psramFreeKb = keepU16(current.psramFreeKb, 2),
            ramMinKb = keepU16(current.ramMinKb, 4),
            psramMinKb = keepU16(current.psramMinKb, 6),
            uptimeSeconds = if (uptimeRaw == M.DAT_INVALID_U32) current.uptimeSeconds else uptimeRaw,
            logQueue = keepQueue(p[12], current.logQueue),
            datQueue = keepQueue(p[13], current.datQueue),
            logDropped = keepU16(current.logDropped, 14)
        )
    }

    /**
     * DAT_WIFI_STATUS（8 Byte）：`[mode 1B][state 1B][ipv4 4B][rssi 2B 大端]`。
     *
     * - mode：0=STA / 1=AP / 2=APSTA；
     * - state：0=未连路由器 / 1=已连无外网 / 2=有外网；
     * - ipv4：当前出口地址（AP 为 192.168.4.1），全 0 视为未分配；
     * - rssi：int16 大端 dBm，`0xFFFF` = 未连路由器（无效）。
     */
    private fun parseWifiStatus(p: ByteArray, current: CarStatus): CarStatus {
        val ipBytes = U.slice(p, 2, 4)
        val ip = if (ipBytes.size == 4 && ipBytes.any { it.toInt() != 0 }) {
            ipBytes.joinToString(".") { (it.toInt() and 0xFF).toString() }
        } else {
            null
        }
        val rssiRaw = U.u16be(p, 6)
        return current.copy(
            wifiMode = U.u8(p, 0),
            wifiState = U.u8(p, 1),
            wifiIp = ip,
            wifiRssi = if (rssiRaw == M.DAT_INVALID_U16) null else U.i16be(p, 6)
        )
    }

    /**
     * DAT_INIT_STATE（9 Byte）：`[stage][wifiMode][wifiState][peerStage][flags][ipv4 4B]`。
     *
     * 只有 `ipv4` 是 App 直接要用的：它是**主板**出口地址，WiFi 命令通道往这里发。
     * `wifiState` 与 0x86 同口径，顺手一起更新，避免两帧不同步时提示抖动。
     */
    private fun parseInitState(p: ByteArray, current: CarStatus): CarStatus {
        val ipBytes = U.slice(p, 5, 4)
        val ip = if (ipBytes.size == 4 && ipBytes.any { it.toInt() != 0 }) {
            ipBytes.joinToString(".") { (it.toInt() and 0xFF).toString() }
        } else {
            null
        }
        return current.copy(
            initStage = U.u8(p, 0),
            wifiMode = U.u8(p, 1),
            wifiState = U.u8(p, 2),
            boardIp = ip
        )
    }

    /** 把外部通道（WiFi/UDP）收到的字节交给同一套解析器，保证两条通道解析一致 */
    fun onExternalFrame(frame: Frame) {
        handleFrame(frame)
    }

    /**
     * `DAT_VISION(0x94)`：16 B 结构化视觉结果（多字节大端）。
     *
     * `[0]kind [1]flags [2]count [3]cls [4]x100 [5]y100 [6]w100 [7]h100 [8]conf [9]保留`
     * `[10~11]frameId u16 [12~15]tsMs u32`
     *
     * 任一约束不满足（LEN≠16 / `kind>4` / `count>8` / `flags` bit4~7 非 0）返回 null，
     * 调用方**整帧丢弃**：不更新任何状态、不抛异常。视觉是附加观测，坏帧不能影响遥测与命令。
     */
    private fun parseVision(p: ByteArray): VisionResult? {
        if (p.size != 16) return null
        val kind = U.u8(p, 0)
        val flags = U.u8(p, 1)
        val count = U.u8(p, 2)
        if (kind > 4) return null
        if (count > 8) return null
        if (flags and 0xF0 != 0) return null
        return VisionResult(
            kind = kind,
            flags = flags,
            count = count,
            cls = U.u8(p, 3),
            x = U.u8(p, 4),
            y = U.u8(p, 5),
            w = U.u8(p, 6),
            h = U.u8(p, 7),
            conf = U.u8(p, 8),
            frameId = U.u16be(p, 10),
            tsMs = U.u32be(p, 12)
        )
    }

    /**
     * 新旧判定（§1.11：不补发、不重传，App 自己按 `frameId + tsMs` 判新旧）。
     *
     * `tsMs` 是 u32 设备毫秒，**回绕按无符号差值**处理：`(int)(new - old) > 0` 视为更新；
     * 同一毫秒内再比 `frameId`（u16），同样按有符号差值处理回绕。等于当前缓存的一律丢弃。
     */
    private fun isVisionNewer(new: VisionResult, old: VisionResult?): Boolean {
        if (old == null) return true
        val tsDiff = (new.tsMs - old.tsMs).toInt()
        if (tsDiff != 0) return tsDiff > 0
        val frameDiff = (new.frameId - old.frameId) and 0xFFFF
        return frameDiff in 1..0x7FFF
    }

    /**
     * DAT_REQ：小车请求 App 发一条命令。
     *
     * 命令始终由 App 单点发出：请求码 → CMD KIND_TYPE（[M.requestCmdKind]）→ 正常 [sendCommand]
     * （照常入待确认队列、落库、等板子 `0x8E` 回执）。**DAT_REQ 本身不回帧**（DAT 通道没有回执语义）。
     * 未知请求码丢弃；非重复型请求码在 [M.DAT_REQ_REPEAT_GUARD_MS] 内只执行一次。
     */
    private fun handleDatReq(p: ByteArray) {
        val code = U.u8(p, 0)
        val param = U.u8(p, 1)
        val kindType = M.requestCmdKind(code)
        if (kindType == null) {
            onNotice?.invoke("未知的 DAT_REQ 请求码：$code")
            return
        }
        val now = System.currentTimeMillis()
        if (!M.requestAllowsRepeat(code)) {
            val last = lastReqTime[code]
            if (last != null && now - last < M.DAT_REQ_REPEAT_GUARD_MS) return
        }
        lastReqTime[code] = now

        val range = M.requestParamRange(code)
        sendCommand(kindType, param.coerceIn(range.first, range.last))
    }

    /**
     * `DAT_ACK(0x8E)`：`PAYLOAD=[cmdType][seq][reason][保留 0]`。
     *
     * 只表达"收到与否"，**不表达执行结果**：
     *  - reason = 0：已收到 → 待确认队列按 `(cmdType, seq)` 出队，命令记录写「已收到」，终态等 `0x8F`；
     *  - reason 1~5：拒收（1 未握手 / 2 参数或长度非法 / 3 未登记或已废弃 / 4 本机型不支持 / 5 忙）
     *    → 同样出队，命令记录写原因，并记一条 W 日志。
     *
     * `cmdType` 是完整 TYPE（含 KIND）：对账键是 `(cmdType, seq)`，低 6 位相同不代表同一条命令。
     */
    // 2026-11-27：ACK 用 (kindType, seq) + 时间窗去重。SEQ 是 u8，回绕后同一个数值会再次出现；
    // 只有落在 ACK_REUSE_WINDOW_MS 内的重复回执才算「同一帧的重发」，窗口外的视为新命令的回执。
    // 窗口取 2 s：按 50 ms 节拍最快也要 12.8 s 才回绕一圈，不会误伤正常命令。
    private val ackWindow = LinkedHashMap<Int, Long>()

    private fun acceptAck(kindType: Int, seq: Int): Boolean {
        val now = System.currentTimeMillis()
        val key = (kindType shl 8) or (seq and 0xFF)
        val last = ackWindow[key]
        if (last != null && now - last < ACK_REUSE_WINDOW_MS) return false
        ackWindow[key] = now
        if (ackWindow.size > 128) {
            val iterator = ackWindow.entries.iterator()
            var drop = ackWindow.size - 96
            while (drop-- > 0 && iterator.hasNext()) {
                iterator.next()
                iterator.remove()
            }
        }
        return true
    }

    /**
     * `DAT_CMD_REPLY(0x9F)`：`PAYLOAD=[seq][result]`（2026-11-28）。
     *
     * 只回结果码：0 执行失败 / 1 执行成功 / 2 未执行（例如默认那条 WiFi 不可删）。
     * 失败与未执行的具体原因**不在这帧里**，由日志推送；App 只据此更新按钮态与提示。
     */
    private fun handleCmdReply(p: ByteArray) {
        if (p.size < 2) return
        val seq = U.u8(p, 0)
        val result = U.u8(p, 1)
        WireLog.log("CMD REPLY RX 0x9F seq=%d result=%d".format(seq, result))
        _cmdReply.value = CmdReply(seq = seq, result = result)
    }

    private fun handleDatAck(p: ByteArray) {
        val cmdType = U.u8(p, 0)
        val seq = U.u8(p, 1)
        val reason = U.u8(p, 2)
        WireLog.log("ACK RX 0x8E cmd=0x%02X seq=%d reason=%d".format(cmdType, seq, reason))

        // 防御：cmdType 必须是命令方向（CMD / CMD_EXT），否则不是回执
        val kind = M.kindOf(cmdType.toByte())
        if (kind != M.KIND_CMD && kind != M.KIND_CMD_EXT) return
        val kindType = M.kindTypeOf(cmdType.toByte())
        val reasonText = M.ackReasonName(reason)

        // ---- 握手：`0xC0` 的回执即握手结果（协议 22 取消 ACK_SESSION_INIT）----
        if (cmdType == SESSION_INIT_TYPE) {
            _sessionAck.value = reason
            if (reason == 0) {
                datParseEnabled = true
            } else {
                datParseEnabled = false
                onNotice?.invoke("初始化失败：$reasonText（App/固件协议版本不一致，版本：App ${M.PROTOCOL_VERSION}）")
                // 2026-11-28：握手版本不一致直接断开链路，不再用旧格式继续发/收。
                onProtocolMismatch?.invoke()
            }
            return
        }

        removePending(seq, kindType)
        // 同一 (cmdType, SEQ) 的重复/迟到回执不再触发第二次提示与记录回填。
        if (!acceptAck(kindType, seq)) return
        if (reason != 0) {
            writeLocalWarning("命令 0x%02X SEQ=%d 被拒收：%s".format(cmdType, seq, reasonText))
        }
        _replyEvents.value = ReplyEvent(
            seq = seq,
            kindType = kindType,
            isAction = false,
            code = reason,
            reason = 0,
            statusText = reasonText,
            level = M.replyLevel(reasonText)
        )

        viewModelScope.launch(Dispatchers.IO) {
            // 「未终结（待回复或只回了已收到）+ 同 (cmdType, SEQ)」才回填：
            // `0x8E` 之后 `0x8F` 的终态还能落在同一条记录上
            val id = commandRepository.findOpenBySeq(seq, kindType)?.id ?: return@launch
            commandRepository.updateReply(id, reasonText, System.currentTimeMillis())
        }
    }

    /**
     * `DAT_ACTION_STATE(0x8F)`：`PAYLOAD=[cmdType][seq][state][reason]`。
     *
     * state：1 完成 / 2 拒绝 / 3 超时 / 4 失败；同一 `(cmdType, seq)` 只一帧。
     * 完成不写本地日志，2/3/4 记一条 W 日志。
     * `0xC0` 的 state=1 表示板子已完成会话初始化（旧 ACK 的 `resetDone=1`），此时清空 SEQ 窗口。
     */
    private fun handleActionState(p: ByteArray) {
        val cmdType = U.u8(p, 0)
        val seq = U.u8(p, 1)
        val state = U.u8(p, 2)
        val reason = U.u8(p, 3)
        WireLog.log(
            "ACTION RX 0x8F cmd=0x%02X seq=%d state=%d reason=%d"
                .format(cmdType, seq, state, reason)
        )

        val kind = M.kindOf(cmdType.toByte())
        if (kind != M.KIND_CMD && kind != M.KIND_CMD_EXT) return
        val kindType = M.kindTypeOf(cmdType.toByte())

        // ---- 板子复位/会话初始化完成：清空窗口与待确认队列 ----
        if (cmdType == SESSION_INIT_TYPE && state == M.ACTION_ST_DONE) {
            resetSeqTracking()
            return
        }

        val stateText = M.actionStateName(state)
        val reasonText = M.actionReasonName(reason)
        val text = if (reasonText.isEmpty()) stateText else "$stateText（$reasonText）"

        removePending(seq, kindType)
        if (state != M.ACTION_ST_DONE) {
            writeLocalWarning(
                "命令 0x%02X SEQ=%d 执行$stateText：%s"
                    .format(cmdType, seq, reasonText.ifEmpty { "未给原因" })
            )
        }
        _replyEvents.value = ReplyEvent(
            seq = seq,
            kindType = kindType,
            isAction = true,
            code = state,
            reason = reason,
            statusText = text,
            level = M.replyLevel(stateText)
        )

        viewModelScope.launch(Dispatchers.IO) {
            val id = commandRepository.findOpenBySeq(seq, kindType)?.id ?: return@launch
            commandRepository.updateReply(id, text, System.currentTimeMillis())
        }
    }

    /**
     * App 侧本地 W 日志：协议异常 / 拒收 / 执行失败留痕（App 自己产生，不进板子日志通道）。
     */
    private fun writeLocalWarning(content: String) {
        WireLog.log("W $content")
        viewModelScope.launch(Dispatchers.IO) {
            logRepository.addAll(listOf(U.makeLog(content, M.LOG_LEVEL_WARNING)))
        }
    }

    /**
     * LOG 帧：小车推来的日志 → 逐条翻译后入库。
     *
     * - 容器 TYPE 固定 `0x42`，记录区为若干条 `[记录TYPE 1B][记录LEN 1B][数据]`；
     *   条数可变（最多 8 条），**没有空槽**，[FrameCodec] 已循环解析到底；
     * - 记录 TYPE bit5-4 是等级（`0x4x=D` / `0x5x=E` / `0x6x=W` / `0x7x=I`），低 4 bit 是模块编号；
     * - 码表在 [M.logRecordText]：码表里没有的码显示 `UNKNOWN(模块/参数)` 并保留原始字节，不丢、不崩。
     *
     * SEQ 去重：LOG 维护最近 64 条 SEQ 窗口，重复 SEQ（断连补推/重传）直接丢弃，避免重复记录。
     *
     * ⚠ 全 App 唯一写日志的地方。App 自己绝不生成日志。
     */
    private fun handleLogFrame(frame: Frame.Log) {
        if (!logSeqWindow.accept(frame.seq.toU8())) return

        // 先在内存里拼好本帧所有记录，再一次性入库，避免一帧触发多次数据库事务
        val entries = frame.records.mapNotNull { record ->
            // 2026-11-27：文本记录（LEN>=2）直接是 UTF-8 文本，不再查固定码表。
            // 走 WireLog：实时日志页立即可见，同时经 sink 入库，不重复 addAll。
            val text = record.text
            if (text != null) {
                if (text.isBlank()) return@mapNotNull null
                val prefix = when ((record.type.toInt() shr 4) and 0x03) {
                    0 -> "D"
                    1 -> "E"
                    2 -> "W"
                    else -> "I"
                }
                WireLog.log("$prefix [设备] $text")
                return@mapNotNull null
            }
            val content = M.logRecordText(record.type, record.param)
            if (content.isBlank()) return@mapNotNull null
            val level = M.logLevelOfType(record.type.toInt() and 0xFF)
            U.makeLog(content, level)
        }
        if (entries.isEmpty()) return
        viewModelScope.launch(Dispatchers.IO) {
            logRepository.addAll(entries)
        }
    }

    // ======================================================================
    //  待确认队列 + 序列号窗口（全部只在内存，断连保留）
    // ======================================================================

    /**
     * App 侧的待确认命令（最多 [M.PENDING_MAX] 条）。
     *
     * @param seq      本次发送用的 CMD SEQ
     * @param kindType CMD 的 KIND_TYPE
     * @param sendTime 发送时刻（毫秒）
     * @param status   状态（[M.PENDING_WAITING] = 等待回执；收到 `0x8E` 即出队，最终状态落在 Command 表）
     */
    data class PendingCmd(
        val seq: Int,
        val kindType: Int,
        val sendTime: Long,
        val status: Int = M.PENDING_WAITING
    )

    private val pendingCmds = ArrayDeque<PendingCmd>()

    private val _pendingCommands = MutableStateFlow<List<PendingCmd>>(emptyList())

    /** 待确认命令快照：断连保留，重连后仍能看出哪些命令没有回复 */
    val pendingCommands: StateFlow<List<PendingCmd>> = _pendingCommands.asStateFlow()

    /** 入队：同 SEQ 的手动重发覆盖旧条目；超过 64 条丢最旧的；同时启动回执超时兜底 */
    private fun enqueuePending(seq: Int, kindType: Int) {
        val entry = PendingCmd(seq, kindType, System.currentTimeMillis())
        pendingCmds.removeAll { it.seq == seq && it.kindType == kindType }
        if (pendingCmds.size >= M.PENDING_MAX) pendingCmds.removeFirst()
        pendingCmds.addLast(entry)
        publishPending()
        startReplyTimeout(entry)
    }

    /**
     * 回执超时兜底（协议 22：`0x8E` 是唯一"已收到"信号，未登记 TYPE 的 CMD 会被静默丢弃）。
     *
     * 时限按命令类型选（[M.timeoutFor]）：动作类与默认均为 300 ms、拍照 8 s、`0xC8` 25 s。
     * 超时就判失败：待确认队列出队、命令记录回填「超时无应答」。
     * **只标记失败，不重发、不自动查询**，避免与固件的静默丢弃策略打架。
     */
    /**
     * 回执超时计数（只诊断，不参与任何判定）：
     * 真机上一眼看出"大量超时"是多少条、集中在哪个命令，避免靠猜。
     */
    private var replyTimeoutTotal = 0
    private var replyTimeoutWindow = 0
    private var replyTimeoutWindowStart = 0L

    private fun startReplyTimeout(entry: PendingCmd) {
        viewModelScope.launch {
            delay(M.timeoutFor(entry.kindType))
            val stillWaiting = pendingCmds.any {
                it.seq == entry.seq && it.kindType == entry.kindType && it.sendTime == entry.sendTime
            }
            if (!stillWaiting) return@launch
            pendingCmds.removeAll {
                it.seq == entry.seq && it.kindType == entry.kindType && it.sendTime == entry.sendTime
            }
            publishPending()
            _replyEvents.value = ReplyEvent(
                seq = entry.seq,
                kindType = entry.kindType,
                isAction = false,
                code = REPLY_CODE_TIMEOUT,
                reason = 0,
                statusText = M.REPLY_TIMEOUT,
                level = 2
            )
            withContext(Dispatchers.IO) {
                val id = commandRepository.findOpenBySeq(entry.seq, entry.kindType)?.id
                    ?: return@withContext
                commandRepository.updateReply(id, M.REPLY_TIMEOUT, System.currentTimeMillis())
            }
            onNotice?.invoke("SEQ=${entry.seq} 超时未收到回执（0x8E）")

            // 每 10 s 汇总一次，给真机取证用；不聚合、不丢弃任何命令记录。
            replyTimeoutTotal += 1
            replyTimeoutWindow += 1
            val now = System.currentTimeMillis()
            if (replyTimeoutWindowStart == 0L) {
                replyTimeoutWindowStart = now
            }
            if (now - replyTimeoutWindowStart >= TIMEOUT_SUMMARY_MS) {
                WireLog.log(
                    "CMD TIMEOUT 累计=$replyTimeoutTotal 本窗口=$replyTimeoutWindow " +
                        "最近 seq=${entry.seq} kindType=0x${"%02X".format(entry.kindType)}"
                )
                replyTimeoutWindow = 0
                replyTimeoutWindowStart = now
            }
        }
    }

    /** 收到 `0x8E` / `0x8F`：按 `(SEQ, KIND_TYPE)` 出队 */
    private fun removePending(seq: Int, kindType: Int) {
        if (pendingCmds.removeAll { it.seq == seq && it.kindType == kindType }) publishPending()
    }

    private fun publishPending() {
        _pendingCommands.value = pendingCmds.toList()
    }

    /**
     * 最近收到的 SEQ 窗口（最多 64 条，FIFO 淘汰）。
     *
     * App 侧只需要 LOG / DAT 两份（这两类方向合法）；CMD 只由 App 发出，
     * App 不再接收 CMD，所以 CMD 的 64 条接收去重表由**固件侧**维护。
     * `0x8E` / `0x8F` 的 `seq` 是被确认命令的 SEQ，这里按 DAT 帧自身的 SEQ 去重。
     */
    private class SeqWindow(private val limit: Int = M.SEQ_WINDOW_MAX) {
        private val seqs = ArrayDeque<Int>()

        /** @return true = 首次收到（已记入窗口）；false = 重复 SEQ，调用方应丢弃 */
        fun accept(seq: Int): Boolean {
            if (seqs.contains(seq)) return false
            if (seqs.size >= limit) seqs.removeFirst()
            seqs.addLast(seq)
            return true
        }

        fun clear() = seqs.clear()
    }

    private val logSeqWindow = SeqWindow()
    private val datSeqWindow = SeqWindow()

    /** 板子复位（`0x8F(cmdType=0xC0, state=1)`）时清空窗口与待确认队列；断连**不清**，保留未回复记录 */
    private fun resetSeqTracking() {
        logSeqWindow.clear()
        datSeqWindow.clear()
        pendingCmds.clear()
        lastReqTime.clear()
        publishPending()
    }

    /** MainViewModel 销毁时调：停止收帧 */
    fun dispose() {
        viewModelScope.cancel()
    }
}

/**
 * 线上 SEQ 是 u8，但 Kotlin `Byte` 有符号：直接 `toInt()` 会得到 -128~127。
 * 2026-11-27 统一口径：所有「转成 Int 用」的地方都必须走这里，得到 0~255；
 * 比较一律按模 256（u8 相等即相等，回绕后天然成立），绝不按有符号解释。
 */
internal fun Byte.toU8(): Int = this.toInt() and 0xFF
