package com.example.jiangling.data

import android.app.Application
import android.content.Context
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import com.example.jiangling.data.command.Command
import com.example.jiangling.data.command.CommandRepository
import com.example.jiangling.data.log.Log
import com.example.jiangling.data.log.LogRepository
import com.example.jiangling.data.log.WireLog
import com.example.jiangling.data.photo.Photo
import com.example.jiangling.data.photo.PhotoStore
import com.example.jiangling.wifi.BoardDiscovery
import com.example.jiangling.wifi.LinkState
import com.example.jiangling.wifi.PeerDiscovery
import com.example.jiangling.wifi.WifiManager
import com.example.jiangling.util.M
import com.example.jiangling.util.U
import com.example.jiangling.voice.VoiceCallManager
import com.example.jiangling.voice.VoiceMode
import com.example.jiangling.voice.VoiceState
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.filterNotNull
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * ======================================================================
 *  MainViewModel —— UI 的薄入口（命令通道 + 只读查询）
 * ======================================================================
 *
 *  【职责】
 *    1) WiFi 通道状态（唯一 TCP 8080 长连接，收发同一条）；
 *    2) 命令、日志的只读查询（页面筛选、排序、删除）；
 *    3) 把 [DeviceDataCenter] 的遥测数据拼进唯一的 [status] 流，供页面直接展示。
 *
 *  【不负责】（已拆走）
 *    - 帧解析与分发 → WifiManager.onFrame + DeviceDataCenter
 *    - 实体组装、入库、回执匹配、去重、日志等级判定 → DeviceDataCenter
 *    - 字节 ⇄ 帧编解码 → FrameCodec
 *
 *  【通道】App 只有 WiFi 一条通道：WiFi READY（TCP 8080 已连，命令与回程同一条连接）
 *          才允许下发命令；断开即暂停，不回落任何其他链路。
 */
class MainViewModel(app: Application) : AndroidViewModel(app) {

    // ======================================================================
    //  只读查询用的仓库（写库全部在 DeviceDataCenter）
    // ======================================================================
    private val database = AppDatabase.getInstance(app)
    private val logRepository = LogRepository(database.logDao())
    private val commandRepository = CommandRepository(database.commandDao())

    /** 数据层 ViewModel：唯一处理帧、入库、回执匹配的地方 */
    private val data = DeviceDataCenter(app)

    // ----------------------------------------------------------------------
    //  日志查询（默认起点由本类初始化给定，WiFi 首次连上时可覆盖一次）
    // ----------------------------------------------------------------------

    /**
     * 日志默认查询的时间起点（本次 App 启动时刻）。
     *
     * 只有 WiFi 首次连上时会被覆盖一次（[firstConnectTimeSetByWifi] 保证只改一次）。
     */
    var firstConnectTime: Long = System.currentTimeMillis()
        private set

    /** WiFi 是否已经用它自己的时间覆盖过默认值（保证"只改一次"） */
    private var firstConnectTimeSetByWifi = false

    /** 默认查询范围在界面上的文案（首次进入 / 恢复默认都显示"当前"） */
    val defaultRangeLabel: String = "当前"

    // ----------------------------------------------------------------------
    //  命令列表（只保留"当前显示的列表"，筛选条件由页面自己拿着）
    // ----------------------------------------------------------------------

    /** "是否有回复"筛选（只是查询参数，不是状态） */
    enum class ReplyFilter(val label: String) {
        ALL("全部"),
        ANSWERED("有回复"),
        UNANSWERED("没有")
    }

    private val _commands = MutableStateFlow<List<Command>>(emptyList())
    val commands: StateFlow<List<Command>> = _commands.asStateFlow()

    /** 当前命令订阅任务：换条件时取消旧的，避免旧结果覆盖新结果 */
    private var commandsJob: Job? = null

    /**
     * 查询命令。参数全部由页面传进来——本类不保存筛选条件。
     *
     * @param time    基准时间点（一般是被选中那天的 0 点）
     * @param isAfter true = 查 time 之后；false = 查 time 之前
     * @param asc     true = 时间升序，false = 降序
     * @param filter  是否有回复
     */
    fun queryCommands(time: Long, isAfter: Boolean, asc: Boolean, filter: ReplyFilter) {
        commandsJob?.cancel()
        commandsJob = viewModelScope.launch {
            commandRepository.query(time, isAfter).collect { list ->
                val filtered = when (filter) {
                    ReplyFilter.ALL -> list
                    ReplyFilter.ANSWERED -> list.filter { it.reply.isNotBlank() }
                    ReplyFilter.UNANSWERED -> list.filter { it.reply.isBlank() }
                }
                _commands.value = if (asc) {
                    filtered.sortedWith(compareBy({ it.sendTime }, { it.id }))
                } else {
                    filtered.sortedWith(compareByDescending<Command> { it.sendTime }.thenByDescending { it.id })
                }
            }
        }
    }

    /** 有过命令记录的日期列表（yyyy-MM-dd，倒序），供"按时间查询"弹窗使用 */
    val commandDates: StateFlow<List<String>> = commandRepository.times
        .map { times -> times.map { U.formatDate(it) }.distinct() }
        .stateIn(viewModelScope, SharingStarted.WhileSubscribed(5_000), emptyList())

    /** 删除命令：只删当前列表（判断规则和查询完全一致，参数由页面传） */
    fun deleteCommands(time: Long, isAfter: Boolean) {
        viewModelScope.launch(Dispatchers.IO) { commandRepository.delete(time, isAfter) }
    }

    // ----------------------------------------------------------------------
    //  日志列表（只保留"当前显示的列表"，筛选条件由页面自己拿着）
    // ----------------------------------------------------------------------

    private val _logs = MutableStateFlow<List<Log>>(emptyList())
    val logs: StateFlow<List<Log>> = _logs.asStateFlow()

    private var logsJob: Job? = null

    /**
     * 查询日志。参数全部由页面传进来——本类不保存筛选条件。
     *
     * @param time    基准时间点（一般是被选中那天的 0 点）
     * @param isAfter true = 查 time 之后；false = 查 time 之前
     * @param asc     true = 时间升序，false = 降序
     */
    fun queryLogs(time: Long, isAfter: Boolean, asc: Boolean) {
        logsJob?.cancel()
        logsJob = viewModelScope.launch {
            logRepository.query(time, isAfter).collect { list ->
                _logs.value = if (asc) {
                    list.sortedWith(compareBy({ it.time }, { it.id }))
                } else {
                    list.sortedWith(compareByDescending<Log> { it.time }.thenByDescending { it.id })
                }
            }
        }
    }

    /** 删除日志：只删当前列表（判断规则和查询完全一致，参数由页面传） */
    fun deleteLogs(time: Long, isAfter: Boolean) {
        viewModelScope.launch(Dispatchers.IO) { logRepository.delete(time, isAfter) }
    }

    /** 数据库里出现过日志的日期列表（yyyy-MM-dd，倒序），供"按时间查询"弹窗选择 */
    val logDates: StateFlow<List<String>> = logRepository.times
        .map { times -> times.map { U.formatDate(it) }.distinct() }
        .stateIn(viewModelScope, SharingStarted.WhileSubscribed(5_000), emptyList())

    // ======================================================================
    //  小车状态（UI 唯一的状态源）
    // ======================================================================

    /** 命令通道状态源：READY 才允许下发（也是 UI「已连接」的唯一依据） */
    private val _wifiState = MutableStateFlow(LinkState.IDLE)

    /**
     * UI 看到的小车状态 = 通道字段（本类维护）+ 遥测字段（[DeviceDataCenter] 的 DAT 帧）。
     *
     * `connected` 只表示 WiFi 命令通道 READY。
     */
    val status: StateFlow<CarStatus> = combine(_wifiState, data.carStatus) { wifiState, telemetry ->
        val ready = wifiState == LinkState.READY
        telemetry.copy(
            connected = ready,
            runStatus = when (wifiState) {
                LinkState.READY -> "已连接"
                LinkState.CONNECTING -> "连接中"
                LinkState.DOWN -> "已断开"
                LinkState.IDLE -> "未连接"
            }
        )
    }.stateIn(viewModelScope, SharingStarted.Eagerly, CarStatus())

    /**
     * 设备静态信息（只读给 UI）：DAT_INFO 三个子帧合并后的缓存。
     * 未收到为 null；每次握手成功固件会重发一轮，App 不需要周期查询。
     */
    val deviceInfo: StateFlow<DeviceInfo?> get() = data.deviceInfo

    /** 拍照结果（0x93）：一次拍照一条；成功后 UI 直连副板拉原图。 */
    val photoResult: StateFlow<DeviceDataCenter.PhotoResult?> get() = data.photoResult

    fun consumePhotoResult() = data.consumePhotoResult()

    // ----------------------------------------------------------------------
    //  相册（2026-11-28）：照片落盘 filesDir/photos + Room 存元数据
    // ----------------------------------------------------------------------

    private val photoDao = database.photoDao()

    /** 相册列表（新拍的在最前）；首页角标与全屏相册共用 */
    val photos: StateFlow<List<Photo>> = photoDao.observeAll()
        .stateIn(viewModelScope, SharingStarted.WhileSubscribed(5_000), emptyList())

    /** 是否正在拍照（按钮防抖用） */
    private val _photoBusy = MutableStateFlow(false)
    val photoBusy: StateFlow<Boolean> = _photoBusy.asStateFlow()

    /**
     * 拍照按钮入口（2026-11-28 改为「副板直连优先」，修「视频通却说副板离线」）：
     *
     * 1) 已知副板视频端点时，直接 `GET http://<ip>:<port>/jpg` 取一张 JPEG ——
     *    与视频同一条 WiFi 直连链路，**不经过板间 UART**，所以不再受心跳/0xF1 影响；
     *    成功后落盘 + 入相册库。
     * 2) 没有端点（视频未连）才回退 0xCC 由主板转发，照片仍走 `/photo/<id>`。
     */
    fun capturePhoto(): Boolean {
        val url = status.value.videoStreamUrl?.replace("/stream", "/jpg")
        if (url == null) {
            val ok = sendCommand(M.CMD_PHOTO)
            if (ok) U.s("拍照指令已发送")
            return ok
        }
        if (_photoBusy.value) {
            U.s("正在拍照，请稍候")
            return false
        }
        viewModelScope.launch {
            _photoBusy.value = true
            val bytes = withContext(Dispatchers.IO) {
                runCatching {
                    val conn = java.net.URL(url).openConnection() as java.net.HttpURLConnection
                    conn.connectTimeout = 3_000
                    conn.readTimeout = 8_000
                    conn.requestMethod = "GET"
                    conn.inputStream.use { it.readBytes() }.also { conn.disconnect() }
                }.getOrNull()
            }
            val saved = bytes?.let { PhotoStore.save(getApplication<Application>(), it) }
            if (saved != null) {
                photoDao.insert(saved)
                _message.value = "照片已保存到相册"
                U.s("照片已保存到相册")
            } else {
                _message.value = "拍照失败：副板无响应"
                U.s("拍照失败：副板无响应")
            }
            _photoBusy.value = false
        }
        return true
    }

    /** 长按拍照按钮：0xCD 查询最近一次拍照结果（在途/成功元数据/失败原因）。 */
    fun queryPhotoStatus(): Boolean {
        if (!canSendCommand()) {
            _message.value = "WiFi 未连接，命令已暂停"
            U.s("WiFi 未连接，命令已暂停")
            return false
        }
        val seq = data.queryPhotoStatus()
        if (seq == null) {
            _message.value = "拍照状态查询发送失败"
            return false
        }
        U.s("已查询拍照状态")
        return true
    }

    /** 通用错误/提示消息（通过 U.s Snackbar + U.t Toast 弹出） */
    private val _message = MutableStateFlow<String?>(null)
    val message: StateFlow<String?> = _message.asStateFlow()

    // ======================================================================
    //  命令通道：只有 WiFi（唯一 TCP 8080 长连接，下行/回程同一条）
    //
    //  【判定规则】（界面上必须显示，不允许静默切换）
    //    WiFi READY（TCP 8080 已连，命令与回程同一条连接）→「WiFi 已连接」
    //    其余                                       →「未连接」，命令一律暂停
    // ======================================================================

    enum class CommandChannel(val label: String) {
        NONE("未连接"),
        WIFI("WiFi 已连接")
    }

    /** 当前命令通道（两态，UI 直接显示） */
    val commandChannel: StateFlow<CommandChannel> = _wifiState
        .map { if (it == LinkState.READY) CommandChannel.WIFI else CommandChannel.NONE }
        .stateIn(viewModelScope, SharingStarted.Eagerly, CommandChannel.NONE)

    /**
     * 主板地址（App 尝试建链的目标）：
     * ① 板子广播 `0x87`（UDP 8082，最快，推荐来源）；
     * ② TCP 上收到的 `0x87`（权威来源，与广播同值）；
     * ③ 用户手填（10 s 没广播时的兜底）。
     *
     * 常态下**不再无条件拿 `192.168.4.1` 试连**——那不是热点里的地址，只会一直连不上。
     * 2026-11-28 配网（`0xC4~0xC9`）废弃后，也不再有「临时 AP 期间用预期网关」这一路来源。
     */
    private val _boardIp = MutableStateFlow<String?>(null)
    val boardIp: StateFlow<String?> = _boardIp.asStateFlow()

    /** 上一次 WiFi 状态：只在上线/掉线翻转时提示，重试过程不刷屏 */
    private var lastWifiState = LinkState.IDLE

    private val wifi = WifiManager(
        scope = viewModelScope,
        onFrame = { frame -> data.onExternalFrame(frame) },
        onState = { state, reason -> onWifiStateChanged(state, reason) }
    )

    /**
     * 板子地址广播监听（UDP 8082）：随 ViewModel 常驻，切后台不停。
     *
     * 收到合法广播（已由 [BoardDiscovery] 做来源校验与同 IP 2 s 去重）就更新 [boardIp]，
     * 由下面的地址汇总任务重建唯一 TCP 长连接。
     */
    private val discovery = BoardDiscovery(viewModelScope) { ip -> _boardIp.value = ip }

    /**
     * 副板视频端点发现（UDP 8083）：副板自己广播 `ip:port`，App 常驻监听。
     *
     * 这是 0x88 恒 `state=0`（板间串口编译期关闭）时的全自动兜底，
     * 不需要手填地址；0x88 一旦给出 `state=1`，数据层优先采用 0x88。
     */
    private val peerDiscovery = PeerDiscovery(
        scope = viewModelScope,
        onEndpoint = { ip, port, mac, _ -> data.onPeerEndpoint(ip, port, mac) },
        onLost = { data.onPeerEndpointLost() }
    )

    private fun onWifiStateChanged(state: LinkState, reason: String) {
        _wifiState.value = state
        // 非 READY 即视为一段会话结束：清掉事件型 DAT（副板地址 / 设备码），
        // 等新会话握手后由主板重推，避免界面拿着上一条连接的旧地址。
        if (state != LinkState.READY) {
            data.resetLinkScoped()
        }
        when {
            state == LinkState.READY && lastWifiState != LinkState.READY -> {
                // 会话握手：只在手机首次连接该设备时发 `0xC0`，重连不重发（总览.md §2.6）。
                maybeHandshakeOnReady()
                _message.value = "命令通道：WiFi 已连接（${boardIp.value ?: "已连接"}），正在建立会话"
            }

            // 运行期只有 WiFi 一条通道：断开就暂停下发，不假装还有兜底
            state == LinkState.DOWN && lastWifiState == LinkState.READY -> {
                handshakeJob?.cancel()
                _sessionState.value = "会话握手：连接断开，等待重连"
                _message.value = "WiFi 断开（$reason），命令已暂停，正在自动重连"
            }
        }
        lastWifiState = state
    }

    /**
     * 会话握手状态（调试页可见）。成功 / 重试 / 失败都会写在这里，不允许静默。
     */
    private val _sessionState = MutableStateFlow("会话握手：未开始")
    val sessionState: StateFlow<String> = _sessionState.asStateFlow()

    private var handshakeJob: Job? = null

    /** 握手最多发 3 次 0xC0（每次等 1 s 回执） */
    private val handshakeMaxAttempts = 3
    private val handshakeAckTimeoutMs = 1_000L

    /**
     * 会话握手：发 `0xC0`（SEQ=0），1 s 内没收到 `DAT_ACK(cmdType=0xC0)` 就重发。
     *
     * 【为什么必须重发】固件对未握手会话只放行 `CMD_STOP`，其余命令整条丢弃；
     * 旧实现只在 READY 时发一次、且走无重传的 UDP，丢一帧就永久退化成"推什么都是停止"。
     *
     * 【协议 22 判定】不再有 `ACK_SESSION_INIT`：
     * `0x8E(cmdType=0xC0, reason=0)` 即握手成功；reason 非 0 为失败（1 未握手 / 2 参数非法 /
     * 3 未登记 / 4 本机型不支持 / 5 忙）。
     */
    /**
     * 是否首次连接该设备：本地是否已记录它的 deviceId（`0x8B` 的小写冒号 MAC）。
     *
     * 首次 → 发 `0xC0`（协议版本闸门，同时是一次性设备信息拉取的时机）；
     * 重连 → **不发**（`总览.md` §2.6：网络地址随重连变化，初始化命令不负责地址同步，
     * 设备侧广播期会主动推新地址）。板子重启过导致真的没握手时，收到 `0x8E reason=1` 补发一次。
     */
    private fun maybeHandshakeOnReady() {
        // 新链路 = 新会话：命令/DAT/LOG 队列与序号全部清零（2026-11-26 重连规则「直接丢弃」），
        // 缓存的业务数据（carStatus / deviceInfo）保留不动。
        data.resetForNewLink()
        // 2026-11-26 修正：原逻辑「已记录设备码就跳过 0xC0」只对“板子没重启、只是换 IP”成立。
        // 固件的会话标志只存在 RAM，板子一旦重启（刷机/断电）就回到未握手状态；
        // 此时 App 跳过 0xC0，固件会把 0xEB/0xEC 等动作命令**整条丢弃**，只剩 0xE0 急停能执行，
        // 现场表现就是“发什么都是停止”。会话状态 App 无法远程确认，因此每次新 TCP 连接都重发 0xC0
        // （旧描述见总览 §2.6；0xC0 是幂等的，重复发送只多一帧）。
        startSessionHandshake()
    }

    /** 记住本次连接的设备码；换板子（不同 MAC）时按「首次连接」重新握手 */
    private fun rememberDeviceId(id: String) {
        if (id.isBlank()) return
        if (deviceHistoryPrefs.getString(KEY_KNOWN_DEVICE_ID, null) == id) return
        deviceHistoryPrefs.edit().putString(KEY_KNOWN_DEVICE_ID, id).apply()
        WireLog.log("DEVICE 记录设备码=$id（下次重连不再发 0xC0）")
    }

    private fun startSessionHandshake() {
        handshakeJob?.cancel()
        handshakeJob = viewModelScope.launch {
            data.resetSessionAck()
            for (attempt in 1..handshakeMaxAttempts) {
                if (_wifiState.value != LinkState.READY) {
                    _sessionState.value = "会话握手：连接已断开，等待重连"
                    WireLog.log("HANDSHAKE ABORT 连接已断开")
                    return@launch
                }
                // 走 DeviceDataCenter 的出口，保证 0xC0 也进命令记录（TYPE 0xC0 + 版本载荷）
                val sent = data.sendSessionInit()
                if (!sent) {
                    _sessionState.value = "会话握手：0xC0 发送失败"
                    WireLog.log("HANDSHAKE FAIL 0xC0 未发出")
                    _message.value = "会话握手失败：0xC0 没发出去，运动命令会被固件丢弃"
                    return@launch
                }
                WireLog.log("HANDSHAKE TX 0xC0 第 $attempt 次，等待 0x8E ${handshakeAckTimeoutMs}ms")
                _sessionState.value = "会话握手：第 $attempt 次已发，等待回执"

                val deadline = System.currentTimeMillis() + handshakeAckTimeoutMs
                while (System.currentTimeMillis() < deadline) {
                    val reason = data.sessionAck.value
                    if (reason != null) {
                        val reasonText = M.ackReasonName(reason)
                        if (reason == 0) {
                            WireLog.log("HANDSHAKE OK 0x8E reason=0")
                            _sessionState.value = "会话握手：成功（已收到）"
                        } else {
                            WireLog.log("HANDSHAKE FAIL 0x8E reason=$reason")
                            _sessionState.value =
                                "会话握手失败：$reasonText，运动命令会被丢弃"
                            _message.value = "会话握手失败：$reasonText（协议版本不匹配时请同步固件）"
                        }
                        return@launch
                    }
                    delay(50)
                }
                WireLog.log("HANDSHAKE TIMEOUT 第 $attempt 次无 0x8E")
            }
            _sessionState.value = "会话握手失败：$handshakeMaxAttempts 次无回执，推轮盘只会发停止"
            _message.value = "会话握手失败：0xC0 无回执（0x8E）。固件会丢弃所有运动命令，只放行停止"
            WireLog.log("HANDSHAKE FAIL $handshakeMaxAttempts 次无 0x8E")
        }
    }

    /**
     * 是否有可用命令通道。
     *
     * **只认 WiFi**（READY = 唯一 TCP 8080 长连接已建立）。
     */
    fun canSendCommand(): Boolean = _wifiState.value == LinkState.READY

    /**
     * 最近一条命令回执（`0x8E` 收到与否 / `0x8F` 执行结果），调试页就地展示。
     *
     * 只是转发 [DeviceDataCenter.replyEvents]，不额外维护第二份状态。
     */
    val lastAck = data.replyEvents

    // ======================================================================
    //  命令发送（薄封装：真正的发送 + 入库 + 等回执都在 DeviceDataCenter）
    // ======================================================================

    /**
     * 发送命令。
     *
     * 本类只做"有没有连接"的判断和界面提示；
     * 发帧、建命令记录、记录当前等回执的 SEQ 都由 [DeviceDataCenter] 完成。
     *
     * @param kindType CMD 的 KIND_TYPE（见 M.kt 的 CMD_* 常量）
     * @param param 命令参数（V1.8 分三类）：
     *              运动命令 = 0~100 挡位/转弯幅度百分比；`CMD_PITCH`/`CMD_YAW` = 0~255 角度映射；
     *              `CMD_QUERY_SEQ` = 0~255 目标 SEQ；`CMD_AUDIO_TEST` = 0/1/2；`CMD_STOP` 无参数
     */
    fun sendCommand(kindType: Int, param: Int = 0): Boolean {
        if (!canSendCommand()) {
            _message.value = "WiFi 未连接，命令已暂停"
            U.s("WiFi 未连接，命令已暂停")
            return false
        }
        if (data.sendCommand(kindType, param) == null) {
            _message.value = "命令发送失败（需要 WiFi 已连接）"
            U.s("命令发送失败")
            return false
        }
        return true
    }

    /**
     * 命令路由：只有 WiFi 一条出口。
     *
     * 所有命令（含 `0xC0` 会话握手、`0xCE/0xCF/0xD5` 板子 WiFi 列表读写）都走唯一的 TCP 8080 长连接；
     * 未 READY 时直接返回 false，由上层提示暂停。
     * （`0xC4~0xCA` 配网命令 2026-11-28 已废弃，App 不再发送。）
     */
    private fun routeCommand(kindType: Int, payload: ByteArray, seq: Byte): Boolean =
        sendViaWifi(kindType, payload, seq)

    /** WiFi 出口：帧由管理者（[WifiManager]）内部用帧类编码，调用方只交结构化参数 */
    private fun sendViaWifi(kindType: Int, payload: ByteArray, seq: Byte): Boolean {
        if (_wifiState.value != LinkState.READY) return false
        return wifi.sendCommand(kindType, payload, seq)
    }

    /**
     * 运动矢量（`0xEB`）流式帧：`drive`/`turn` 各 `-100`~`+100`，**`turn` 正 = 左转**。
     *
     * 40 ms 节拍调用，失败不弹提示（避免断连时每 40 ms 刷一次 Toast）。
     */
    /** 移动（0xEB CMD_MOVE）：`forward` 正=前进，`turn` 正=左转；线上由 CommandBuilder 转偏置 128。 */
    fun sendMove(forward: Int, turn: Int): Boolean =
        canSendCommand() && data.sendMove(forward, turn)

    /** 云台矢量（`0xEC`）流式帧：`pan` 正 = 右、`tilt` 正 = 上；与移动独立 */
    fun sendGimbalVector(pan: Int, tilt: Int): Boolean =
        canSendCommand() && data.sendGimbalVector(pan, tilt)

    /**
     * 云台俯仰绝对角（`0xE5 CMD_PITCH`）：四向键每次 ±1°。
     * 调试阶段不用 0xEC 连续矢量，改用绝对角，便于逐度确认俯仰舵机行程。
     *
     * 载荷是 0~255 的原始值，固件按 `raw × 180 / 255` 换算成角度（ServoControl::setPitchRaw），
     * 所以这里必须把「度」换算成 raw，否则按 180 发会被固件当成 127°。
     */
    fun sendGimbalTilt(deg: Int): Boolean =
        canSendCommand() && sendCommand(M.CMD_PITCH, degToServoRaw(deg))

    /** 云台水平绝对角（`0xE6 CMD_YAW`）：四向键每次 ±1°，同样是 0~180° → raw 换算。 */
    fun sendGimbalPan(deg: Int): Boolean =
        canSendCommand() && sendCommand(M.CMD_YAW, degToServoRaw(deg))

    /** 角度(0~180) → 舵机 raw(0~255)，四舍五入，与固件 pitchRaw()/yawRaw() 同口径。 */
    private fun degToServoRaw(deg: Int): Int {
        val clamped = deg.coerceIn(0, 180)
        return (clamped * 255 + 90) / 180
    }

    /**
     * 流式命令（轮盘/云台）发不出去时的可见反馈。
     *
     * 25 Hz 下不能每帧都弹，3 秒内只提示一次；上机时看到这条就说明链路没通或队列满了，
     * 不是「拖了没反应」。
     */
    fun notifyCommandDropped() {
        val now = System.currentTimeMillis()
        if (now - lastDropNoticeAt < DROP_NOTICE_INTERVAL_MS) return
        lastDropNoticeAt = now
        _message.value = if (canSendCommand()) {
            "命令未发出：发送队列已满，正在重连通道"
        } else {
            "命令未发出：WiFi 通道未就绪"
        }
    }

    /** 最近一次「命令未发出」提示时刻，用于节流 */
    private var lastDropNoticeAt = 0L

    // ---- 板子保存的 WiFi（2026-11-28）：查看 / 添加 / 删除 ----
    // 只读写板子的存储，不做任何「配网下发」；结果看 wifiList / cmdReply。
    // 2026-11-28 起 `0xC4/0xC5/0xC6/0xC8/0xC9` 配网命令在固件侧已整组废弃，App 不再发送；
    // `0xCA` 固件仍保留（清存储到出厂默认并重启），但 App 已无入口。

    /** 板子保存的 WiFi 列表（`0x96`，每帧一条，按槽号累积） */
    val wifiList: StateFlow<List<DeviceDataCenter.SavedWifi>> get() = data.wifiList

    /** 命令简单回复（`0x9F`，[seq][result]）；只回结果码，原因看日志 */
    val cmdReply: StateFlow<DeviceDataCenter.CmdReply?> get() = data.cmdReply

    /** 查看板子保存的 WiFi（`0xCE`） */
    fun requestWifiList(): Boolean = sendWifi { data.requestWifiList() }

    /** 给板子添加一条 WiFi（`0xCF`）：只写存储，不立即换网 */
    fun addSavedWifi(ssid: String, password: String): Boolean =
        sendWifi { data.addWifi(ssid, password) }

    /** 删除板子保存的第 [index] 条（`0xD5`）：槽 0 不可删，板子回 result=2 */
    fun deleteSavedWifi(index: Int): Boolean = sendWifi { data.deleteWifi(index) }

    private inline fun sendWifi(block: () -> Byte?): Boolean {
        if (!canSendCommand()) {
            _message.value = "WiFi 未连接"
            U.s("WiFi 未连接")
            return false
        }
        if (block() == null) {
            _message.value = "命令发送失败"
            U.s("命令发送失败")
            return false
        }
        return true
    }

    // ======================================================================
    //  板子 WiFi（2026-11-28）：配网已整组废弃
    //
    //  固件侧不再执行 `0xC4`（WiFi 模式）/ `0xC5`（STA 凭据）/ `0xC6`（AP 凭据）/
    //  `0xC8`（提交初始化）/ `0xC9`（查询初始化状态）；`0xCA`（清数据重启）固件保留但 App 无入口。
    //  App 侧的配网状态机、凭据记忆与下发入口已全部删除。
    //
    //  现在只保留：查看（`0xCE`）/ 添加（`0xCF`）/ 删除（`0xD5`）三个命令，
    //  凭据由「添加」直接写进板子存储；**板子槽 0 是出厂默认网络 `jianglingApp`，不可删除**。
    //  默认拓扑不变：手机开热点 `jianglingApp`，板子上电直接用槽 0 连入，App 也连在同一热点。
    // ======================================================================

    private val provisionPrefs =
        app.getSharedPreferences("wifi_provision", Application.MODE_PRIVATE)

    /**
     * 用户手填的主板地址（持久化）。
     *
     * 只在**没有广播、也没有 `0x87` 上报**时才拿来兜底：典型是热点没转发广播，
     * 或者板子跑的是还没实现广播的旧固件。有广播后自动让位（广播值优先级更高）。
     */
    private val _manualIp = MutableStateFlow(loadManualBoardIp())

    /** 手填地址是否设置过（UI 用来显示「手动」标记） */
    val manualBoardIp: StateFlow<String?> = _manualIp.asStateFlow()

    /**
     * 保存/清除手填的主板地址。
     *
     * @param text 空串 = 清除；否则必须是合法的 `A.B.C.D`
     * @return false 表示格式不合法，未保存（原因已进 [message]）
     */
    fun setManualBoardIp(text: String): Boolean {
        val ip = text.trim()
        if (ip.isEmpty()) {
            _manualIp.value = null
            provisionPrefs.edit().remove(KEY_MANUAL_IP).apply()
            _message.value = "已清除手填地址，等待板子广播"
            return true
        }
        if (!isValidIpv4(ip)) {
            _message.value = "IP 格式不对：请填 A.B.C.D，每段 0~255"
            return false
        }
        _manualIp.value = ip
        provisionPrefs.edit().putString(KEY_MANUAL_IP, ip).apply()
        _message.value = "已改为手动地址 $ip，正在重连"
        return true
    }

    private fun loadManualBoardIp(): String? =
        provisionPrefs.getString(KEY_MANUAL_IP, null)?.takeIf { isValidIpv4(it) }

    private fun isValidIpv4(ip: String): Boolean {
        val parts = ip.split(".")
        if (parts.size != 4) return false
        return parts.all { p -> p.isNotEmpty() && p.length <= 3 && p.all { it.isDigit() } && p.toInt() in 0..255 }
    }

    init {
        // 唯一命令出口：WiFi（唯一 TCP 8080 长连接）
        data.transport = { kindType, payload, seq -> routeCommand(kindType, payload, seq) }
        data.rawTransport = { bytes -> wifi.sendRaw(bytes) }
        data.extTransport = { familyId, flags, args, seq ->
            wifi.sendExtCommand(familyId, flags, args, seq)
        }
        data.onNotice = { text -> _message.value = text }
        // 2026-11-28：握手版本不一致 → 直接断开链路（wifi.detach() 关 socket 并进入 IDLE）
        data.onProtocolMismatch = { wifi.detach() }

        // 记住设备码：用于「首次连接才发 0xC0」的判定（总览.md §2.6）
        viewModelScope.launch {
            data.carStatus.map { it.deviceId }
                .filterNotNull()
                .distinctUntilChanged()
                .collect { id -> rememberDeviceId(id) }
        }
        // 兜底：板子重启过（会话已失效）时，任何命令都会收到 reason=1，此时补发一次 0xC0
        viewModelScope.launch {
            data.replyEvents.filterNotNull().collect { event ->
                if (event.reason == 1 && handshakeJob?.isActive != true) {
                    WireLog.log("HANDSHAKE RETRY 收到 reason=1（未握手），补发 0xC0")
                    startSessionHandshake()
                }
            }
        }

        // 地址来源三选一（见 [boardIp]）：广播 > TCP 上的 0x87 > 手填。
        // TCP 上的 0x87 只用来「抢先知道」——它本身需要地址，通路建好后才有。
        viewModelScope.launch {
            data.carStatus.map { it.boardIp }
                .filterNotNull()
                .distinctUntilChanged()
                .collect { ip -> _boardIp.value = ip }
        }
        viewModelScope.launch {
            combine(_boardIp, _manualIp) { ip, manual -> ip ?: manual }
                .distinctUntilChanged()
                .collect { target ->
                    if (target == null) wifi.detach() else wifi.attach(target)
                }
        }
        discovery.start()
        peerDiscovery.start()

        // WiFi 首次连上时，用该时刻覆盖日志默认查询起点（只改一次）
        viewModelScope.launch {
            commandChannel.collect { channel ->
                if (channel == CommandChannel.WIFI && !firstConnectTimeSetByWifi) {
                    firstConnectTimeSetByWifi = true
                    firstConnectTime = System.currentTimeMillis()
                }
            }
        }
    }

    // ======================================================================
    //  语音链路（首页左上角圆形开关）
    //  采集实现和失败复位都在 VoiceCallManager，本类只做转发
    // ======================================================================

    private val voiceCall = VoiceCallManager(
        context = app,
        // 语音上行是独立 UDP 8888，目标就是当前建链的主板地址；
        // 只有临时 AP 期间 boardIp 可能还没到，此时用板子的 AP 网关地址。
        targetProvider = { boardIp.value ?: M.BOARD_AP_IP },
        onNotice = { text ->
            _message.value = text
            U.s(text)
        }
    )

    /** 语音开关状态：Off / On（失败会直接复位成 Off 并弹一次提示） */
    val voiceState: StateFlow<VoiceState> = voiceCall.state

    /**
     * 麦克风是否被语音通话占用。
     *
     * 语音与 AI 对话由主板判定互斥（语音首包一到，主板自己把 AI 让出），
     * App 侧不提供 AI 开关，只把占用状态如实显示，避免出现两边同时「可用」的假象。
     */
    val micOccupied: StateFlow<Boolean> = voiceCall.state
        .map { it is VoiceState.On }
        .stateIn(viewModelScope, SharingStarted.Eagerly, false)

    fun hasVoicePermission(): Boolean = voiceCall.hasPermission()

    /**
     * 语音按钮工作方式：默认手机对讲（[VoiceMode.PHONE]）。
     * 偏好持久化，切换后首页与详细操控页同时生效。
     */
    private val voiceModePrefs = app.getSharedPreferences("voice_mode", Context.MODE_PRIVATE)

    // ---- 稳定数据推送开关（数据.md §3.6）----
    /** 稳定数据集最后一次更新时刻（elapsedRealtime），详细数据页显示「更新于…」并判陈旧 */
    val stableDataUpdatedAt = data.stableDataUpdatedAt

    /** 手动请求设备重播一轮广播期（受设备 10 s 上限） */
    fun requestStablePushReplay() = data.requestStablePushReplay()

    /**
     * 调试页「连接」板块点击主板 / 副板：把当前内存快照写进日志库（运行日志里可见）。
     *
     * 数据全部来自已收到的 DAT（主板 `0x90`、副板 `0x92` + `0x8A`），不额外发命令；
     * 缺项显示「—」，不拿 0 冒充真实读数。
     */
    fun recordMemorySnapshot(target: String) {
        val s = status.value
        val info = deviceInfo.value
        val text = if (target == "主板") {
            "内存快照[主板] RAM=${s.ramFreeKb?.let { "$it KB" } ?: "—"}" +
                " RAM最低=${s.ramMinKb?.let { "$it KB" } ?: "—"}" +
                " PSRAM=${s.psramFreeKb?.let { "$it KB" } ?: "—"}" +
                " PSRAM最低=${s.psramMinKb?.let { "$it KB" } ?: "—"}" +
                " 运行时长=${s.uptimeSeconds?.let { "${it}s" } ?: "—"}" +
                " 日志队列=${s.logQueue ?: "—"} DAT队列=${s.datQueue ?: "—"}" +
                " 日志丢弃=${s.logDropped ?: "—"}"
        } else {
            "内存快照[副板] 型号=${info?.subModel?.takeIf { it.isNotBlank() } ?: "—"}" +
                " Flash=${info?.subFlashMb?.let { "${it} MB" } ?: "—"}" +
                " PSRAM=${info?.subPsramMb?.let { "${it} MB" } ?: "—"}" +
                " 堆=" + (
                if (s.peerHeapFreeKb != null && s.peerHeapTotalKb != null) {
                    "${s.peerHeapFreeKb}/${s.peerHeapTotalKb} KB"
                } else {
                    "—"
                }
                ) +
                " PSRAM剩余=${s.peerPsramFreeKb?.let { "$it KB" } ?: "—"}"
        }
        viewModelScope.launch(Dispatchers.IO) {
            logRepository.add(
                Log(time = System.currentTimeMillis(), content = text, level = M.LOG_LEVEL_INFO)
            )
        }
        _message.value = "$target 内存快照已入库"
    }

    /** 已连接过的设备码（小写冒号 MAC）：用来区分「首次连接」与「重连」 */
    private val deviceHistoryPrefs =
        app.getSharedPreferences("device_history", Context.MODE_PRIVATE)
    private val KEY_KNOWN_DEVICE_ID = "known_device_id"
    private val _voiceMode = MutableStateFlow(
        runCatching {
            VoiceMode.valueOf(voiceModePrefs.getString(KEY_VOICE_MODE, null) ?: "")
        }.getOrDefault(VoiceMode.PHONE)
    )
    val voiceMode: StateFlow<VoiceMode> = _voiceMode

    fun setVoiceMode(mode: VoiceMode) {
        if (_voiceMode.value == mode) return
        // 切到设备录音前先把手机采音停掉，避免两路同时开麦
        if (mode == VoiceMode.DEVICE) stopVoice() else sendCommand(M.CMD_VOICE_CONTROL, M.VOICE_CTL_STOP)
        _voiceMode.value = mode
        voiceModePrefs.edit().putString(KEY_VOICE_MODE, mode.name).apply()
    }

    /** 开启采集；false 表示权限/设备/启动失败，原因已进 message */
    fun startVoice(): Boolean = voiceCall.start()

    fun stopVoice() = voiceCall.stop()

    /** 录音权限被拒：明确提示，开关保持关闭 */
    fun reportVoicePermissionDenied() = voiceCall.reportPermissionDenied()

    /** 消费掉 message（弹完 Toast 后调） */
    fun consumeMessage() { _message.value = null }

    /** Activity 销毁（ViewModel 被系统杀死）时调 */
    override fun onCleared() {
        discovery.stop()
        peerDiscovery.stop()
        wifi.detach()
        data.dispose()
        voiceCall.release()
        super.onCleared()
    }

    companion object {
        /** 手填主板地址（只在没广播时兜底，见 [setManualBoardIp]） */
        private const val KEY_MANUAL_IP = "manual_board_ip"

        /** 语音按钮工作方式（PHONE / DEVICE），默认 PHONE = 手机对讲 */
        private const val KEY_VOICE_MODE = "voice_mode"

        /** 「命令未发出」提示的最小间隔（25 Hz 流式帧下防止刷屏） */
        private const val DROP_NOTICE_INTERVAL_MS = 3_000L
    }
}
