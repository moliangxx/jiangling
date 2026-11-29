package com.example.jiangling.data

/**
 * 小车实时状态——进程态，**不持久化**。
 *
 * 【数据从哪来】
 * WifiLink 收到板子发来的 DAT 帧后，由 DeviceDataCenter.handleDatFrame() 解析 PAYLOAD，
 * 把数值写进这里。每个字段对应一种 DAT KIND_TYPE（见 M.kt 的 DAT_* 常量）。
 * `connected` 由 MainViewModel 按 WiFi 通道是否 READY 写入，不是 DAT 字段。
 *
 * 【什么时候停止更新】
 * WiFi 断开后不会再收到 DAT 帧 → 这个对象的字段就不再变化，
 * 页面上显示的数值会停留在"最后一次收到的值"。
 *
 * 【什么时候清零】
 * App 被杀进程或重新启动 → 对象重新创建 → 全部回到默认值。
 *
 * 【为什么用不可变 data class】
 * Compose 的 StateFlow 推荐用不可变对象：每次要更新就 copy() 一份新的，
 * 这样 Compose 能精确知道"哪部分变了"，只重组受影响的 UI。
 * 如果你习惯用 var 字段直接改值，也可以改回 mutable，但那样页面不会自动刷新，
 * 需要手动 trigger StateFlow 的 value 变更。
 *
 * 【新增字段怎么做】
 * 1) 在 M.kt 里加对应的 DAT_* KIND_TYPE 常量（如果协议里有）；
 * 2) 在这个 data class 里加字段，给个合理的默认值；
 * 3) 在 DeviceDataCenter.handleDatFrame() 的 kindType when 分支里解析 PAYLOAD 并 copy()；
 * 4) 在对应的 Screen 里 collectAsState() 这个字段来显示。
 */
/**
 * `DAT_VISION(0x94)` 的结构化视觉结果——进程态，**不持久化**。
 *
 * 副板经板间 `0xF5` 上报、主板原样转推，App **只读展示**，不参与任何控制。
 * 未收到过 0x94 时 [CarStatus.vision] 为 null，界面显示「暂无识别结果」，
 * 不拿默认值 0 冒充"识别到 0 个目标"。
 */
data class VisionResult(
    /** 帧类型：0 运动 / 1 人脸检测 / 2 人脸识别 / 3 二维码 / 4 颜色 */
    val kind: Int,
    /** bit0 检出目标 / bit1 识别为主人 / bit2 多目标 / bit3 结果新鲜（≤1000 ms） */
    val flags: Int,
    /** 目标数 0~8（超过饱和为 8） */
    val count: Int,
    /** 主目标类别：0 未知 / 1 人 / 2 主人 / 3 人脸 / 4 二维码 / 5 颜色目标 */
    val cls: Int,
    /** 主目标中心横坐标，画面宽度百分比 0~100 */
    val x: Int,
    /** 主目标中心纵坐标，画面高度百分比 0~100 */
    val y: Int,
    /** 主目标宽度百分比 */
    val w: Int,
    /** 主目标高度百分比 */
    val h: Int,
    /** 置信度 0~100（无置信度的检测器填 0） */
    val conf: Int,
    /** 副板自增帧号（u16，回绕） */
    val frameId: Int,
    /** 副板 `millis()` 低 32 位（u32，回绕） */
    val tsMs: Long
) {
    /** `flags.bit0`：本帧是否检出目标 */
    val detected: Boolean
        get() = flags and 0x01 != 0
}

data class CarStatus(

    // ======= 连接相关（不是 DAT 帧，来自 WiFi 通道状态）=======
    /** WiFi 命令通道是否 READY（TCP 8080 长连接已建立） */
    val connected: Boolean = false,

    // ======= 运动数据（对应 M.DAT_WHEEL = 2）=======
    /** 轮转速（r/s，单路真实读数；0xFFFF 无效时不改本值） */
    val wheelLeftRps: Double = 0.0,

    /** 线速度（m/s）：由轮转速按 v = r/s × π × 0.068 换算，只用于显示 */
    val speed: Double = 0.0,

    // ======= 云台角度（对应 M.DAT_GIMBAL = 0x91）=======
    /** 水平舵机当前命令角度（°，1° 分辨率）；未收到为 null */
    val gimbalPanDeg: Int? = null,

    /** 俯仰舵机当前命令角度（°，1° 分辨率）；未收到为 null */
    val gimbalTiltDeg: Int? = null,

    /** 运行状态描述，比如 "正常" / "急停触发" / "低电量" */
    val runStatus: String = "未连接",

    // ======= 电池数据（对应 M.DAT_BAT = 0）=======
    /** 电量百分比 0.0~100.0（**App 计算**）：小车只上报 [batteryVoltage]，本值由 `M.batteryPercentFromVoltage()` 换算；未收到 DAT 前为 0.0（界面显示 "—"） */
    val battery: Double = 0.0,

    /** 电池电压（V），分辨率 0.01V，来自 DAT_BAT 原始值；未收到 DAT 前为 0.0 */
    val batteryVoltage: Double = 0.0,

    // ======= 内存与运行状态（对应 M.DAT_MEM = 11，低频上报）=======
    /** ESP32 内部 RAM 空闲（KB）；未收到为 null */
    val ramFreeKb: Int? = null,

    /** PSRAM 空闲（KB）；无 PSRAM 或未收到为 null（不混用内部 RAM 的值） */
    val psramFreeKb: Int? = null,

    /** 内部 RAM 历史最低空闲（KB） */
    val ramMinKb: Int? = null,

    /** PSRAM 历史最低空闲（KB） */
    val psramMinKb: Int? = null,

    /** 运行时长（秒） */
    val uptimeSeconds: Long? = null,

    /** 日志队列水位（条） */
    val logQueue: Int? = null,

    /** DAT 队列水位（条） */
    val datQueue: Int? = null,

    /** 日志丢弃累计条数 */
    val logDropped: Int? = null,

    // ======= WiFi 状态（对应 M.DAT_WIFI_STATUS = 0x86）=======
    /**
     * 只在 `CMD_WIFI_STATUS(0xC7)` 的回执之后补发一帧，**不做周期上报**：
     * 字段停在最后一次收到的值，未收到时为 null。
     *
     * mode：0=STA（连路由器）/ 1=AP（自建热点）/ 2=APSTA
     */
    val wifiMode: Int? = null,

    /** 连接状态：0=未连路由器 / 1=已连但无外网 / 2=有外网 */
    val wifiState: Int? = null,

    /** 当前 IPv4 出口地址（AP 为 192.168.4.1）；未收到或全 0 时为 null */
    val wifiIp: String? = null,

    /** 路由器 RSSI（dBm）；未连路由器（0xFFFF）时为 null */
    val wifiRssi: Int? = null,

    // ======= 初始化阶段（对应 M.DAT_INIT_STATE = 0x87）=======
    /**
     * 主板阶段：0=未初始化 / 1=配置中 / 2=连接中 / 3=已连网络并拿到 IP / 4=热点已起（降级）/ 5=失败。
     * 事件触发（`0xC8` 完成、`0xC9` 查询、网络三态跳变），未收到为 null。
     */
    val initStage: Int? = null,

    /** 主板出口地址（来自 `0x87[5~8]`，WiFi 命令通道的目标地址）；无地址时为 null */
    val boardIp: String? = null,

    // ======= 预留：以后板子加了对应的 DAT 帧再启用 =======
    /** 超声波测距（单位 cm，对应 M.DAT_US = 1） */
    val obstacleDistance: Int? = null,

    /**
     * `0x89 DAT_IR` 已废弃：红外改为左后轮转速传感器，转速看 `leftRps`（`DAT_WHEEL`）。
     */

    // ======= 副板视频（对应 M.DAT_VIDEO_ENDPOINT = 8）=======
    /** 副板视频端点是否可用；未收到为 null */
    val videoEndpointAvailable: Boolean? = null,

    /** 副板视频地址（App 直连 `http://ip:port/stream`）；不可用时为 null */
    val videoIp: String? = null,

    /** 副板视频端口；不可用时为 null */
    val videoPort: Int? = null,

    /**
     * 端点来源：`"0x88"`（主板 DAT）/ `"UDP"`（副板 8083 广播兜底）/ null（没拿到）。
     * 只用于界面区分"是不是从主板拿到的"，不影响取流。
     */
    val videoEndpointSource: String? = null,

    // ======= 小智身份（0x8B/0x8C 每会话一次，0x8D 事件型）=======
    /** 小智 Device-Id：主板 WiFi STA MAC，小写冒号 `aa:bb:cc:dd:ee:ff`；未收到为 null */
    val deviceId: String? = null,

    /** 小智 Client-Id：UUID v4 文本（小写 8-4-4-4-12）；未收到为 null */
    val clientId: String? = null,

    /** 小智激活码：6 位数字，需联网 OTA 才有；未拿到为 null */
    val aiActivationCode: String? = null,

    // ======= 副板内存（对应 M.DAT_PEER_INFO = 10，副板就绪后 5 s 一帧）=======
    /** 副板 PSRAM 剩余（KB）；无 PSRAM 或未收到为 null */
    val peerPsramFreeKb: Int? = null,

    /** 副板剩余堆（KB）；未收到为 null */
    val peerHeapFreeKb: Int? = null,

    /** 副板堆总量（KB）；未收到为 null */
    val peerHeapTotalKb: Int? = null,

    // ======= 视觉结果（对应 M.DAT_VISION = 0x94，事件型，最快 5 Hz）=======
    /** 最近一帧结构化视觉结果；**未收到过 0x94 时为 null**（界面显示「暂无识别结果」） */
    val vision: VisionResult? = null,

    /** IMU 姿态角（对应预留的 DAT_IMU = 3，板子没发之前为 null） */
    val imuPitch: Double? = null,
    val imuRoll: Double? = null,
    val imuYaw: Double? = null
) {

    /**
     * 副板视频流地址（App 直连副板，不经主板转发）。
     *
     * 只读计算属性，不是构造参数，不影响 copy()。
     * 端点不可用 / IP 或端口缺失 / 端口为 0 时为 null，UI 据此显示「视频未连接」。
     */
    val videoStreamUrl: String?
        get() {
            val ip = videoIp ?: return null
            val port = videoPort ?: return null
            if (ip.isEmpty() || port <= 0) return null
            return "http://$ip:$port/stream"
        }
}
