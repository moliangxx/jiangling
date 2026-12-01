package com.example.jiangling.util

/**
 * 全局常量 + CRC8 工具。
 *
 * 协议版本：23（回执并入 DAT：`0x8E DAT_ACK` 收到与否 / `0x8F DAT_ACTION_STATE` 执行结果）
 * - 帧头 0xAA，帧结构 `AA | SEQ | TYPE | LEN | PAYLOAD | CRC8`，帧总长 = 5 + LEN
 * - LEN = PAYLOAD 字节数（不含 LEN 自身、不含 CRC），接收端按 5 + LEN 定界
 * - CRC-8/ATM 覆盖 `0xAA` 到最后一个 PAYLOAD 字节（**包含 LEN**），不含 CRC 自身
 * - TYPE = KIND(bit7-6) + KIND_TYPE(低 6 位)，每个 KIND 有 64 个类型；**KIND 只表示方向**：
 *   00=命令扩展 `CMD_EXT`（App→板）、01=日志 `LOG`（板→App）、
 *   10=数据 `DAT`（双向，`0x80~0xAF` 只下行、`0xB0~0xBF` 只上行）、11=命令 `CMD`（App→板）
 * - 低 6 位相同不代表同一条帧，方向由 KIND 决定；App 收到 CMD / CMD_EXT 一律按方向非法丢弃
 * - [payloadLenRange] 只校验"LEN 是否落在该 TYPE 允许范围"，实际长度一律取帧内 LEN
 * - LOG 帧：容器 TYPE 固定 `0x42`，PAYLOAD 是若干条 `[记录TYPE 1B][记录LEN 1B][数据]`，
 *   条数可变、最多 8 条、无空槽；当前记录数据恒为 1 B（记录 LEN = 1）
 * - 每次连接第一帧必须是 CMD_SESSION_INIT（SEQ=0，PAYLOAD 只有 protocolVersion=22）
 * - 运动参数统一为百分比：速度挡位 0~100（默认 100），原地转弯幅度 0~100
 * - DAT 定长定点数一律**大端**：电压 0.01V、轮转速 0.01 r/s
 * - **小车只交原始量**：DAT_BAT 只报电压，电量百分比由 App 按曲线换算（换硬件只改本文件）
 * - 未知 TYPE 或 LEN 与允许范围不符：整帧丢弃并逐字节重扫 0xAA
 */
object M {

    // ==================== WiFi 传输层 ====================

    /**
     * 兜底 AP 的预期网关：只有板子临时开 AP（换网 / 连不上默认网络）时手机才连这个地址。
     * 常态是手机热点 + 板子 STA，主板地址唯一来源是 `DAT_INIT_STATE(0x87)` 上报值。
     */
    const val BOARD_AP_IP = "192.168.4.1"

    /** 命令下行口：历史 UDP 8081（当前 App 实际走 TCP 8080，见 WifiManager.send） */
    const val CMD_PORT = 8081

    /** 回程/视频控制口（TCP） */
    const val CTRL_PORT = 8080

    /**
     * 板子地址广播口（UDP），**App 监听、板子只发不收**。
     *
     * 板子 STA 拿到 IP 后向 `255.255.255.255:8082` 与本网段广播地址各发一帧 V21
     * `0x87 DAT_INIT_STATE`（LEN=9，payload 与 TCP 完全一致）；App 取 `ipv4` 建 TCP 回程。
     * 详见《总览.md》§2.3「地址发现」。
     */
    const val DISCOVERY_PORT = 8082

    // ==================== 运动参数单位 ====================

    /** 速度挡位：0~100，含义是"最大速度的百分比"；0 = 停止。App 默认发 100 */
    const val SPEED_MAX = 100

    /** 原地转弯幅度：0~100，含义是"最大回转角速度的百分比"；0 = 不转 */
    const val TURN_MAX = 100

    /** 轮胎直径（米）：6.8 cm，用于轮转速 → 线速度换算 */
    const val WHEEL_DIAMETER_M = 0.068

    /** 命令发起对象（相对手机而言）：发送 = 手机发出，接收 = 手机收到 */
    const val ROLE_SEND = "发送"
    const val ROLE_ACCEPT = "接收"

    /*
     * 帧结构（协议 21，带 LEN）
     * [HEAD][SEQ][TYPE][LEN][PAYLOAD × LEN][CRC8]
     * 整帧长度 = 5 + LEN；CRC 覆盖 HEAD 到最后一个 PAYLOAD 字节（含 LEN）
     */
    const val FRAME_OVERHEAD = 5
    const val MAX_FRAME_BYTES = 5 + 255
    const val LEN_OFFSET = 3

    /** 帧同步头，固定 0xAA */
    val FRAME_HEAD: Byte = 0xAA.toByte()

    /**
     * 序列号规则：
     * - CMD：1~255（0 专用于 CMD_SESSION_INIT，不入 64 条去重维护列表）
     * - LOG / DAT：0~255（`0x8E` 回执的 seq 是被确认命令的 SEQ，DAT 帧用自己的计数器）
     */
    const val SEQ_INIT: Byte = 0
    val SEQ_MAX: Byte = 0xFF.toByte()

    // ==================== TYPE 布局（协议 21）====================

    /*
     * bit7-6  KIND      00=命令扩展 CMD_EXT  01=LOG  10=DAT  11=CMD
     * 低 6 位  KIND_TYPE  每个 KIND 下的 64 个类型（平铺，不是位域）
     * 每个 KIND 有 64 个 TYPE，全协议共 256 个；KIND 只表示方向，不表示"是不是回执"
     */

    /** 00：命令扩展段（`0x00~0x3F`），方向只允许 App → 板 */
    const val KIND_CMD_EXT = 0
    const val KIND_LOG = 1   // 01
    const val KIND_DAT = 2   // 10
    const val KIND_CMD = 3   // 11

    /** 分区号上限（0~3） */
    const val ZONE_MAX = 3

    /** 分区内类型号上限（0~15） */
    const val ITEM_MAX = 15

    /** TYPE 拼装：KIND + 分区 + 类型 */
    fun typeOf(kind: Int, zone: Int, item: Int): Byte =
        ((kind shl 6) or ((zone and ZONE_MAX) shl 4) or (item and ITEM_MAX)).toByte()

    /** TYPE 拼装：KIND + KIND_TYPE（低 6 bit = 分区 + 类型） */
    fun typeOf(kind: Int, kindType: Int): Byte =
        ((kind shl 6) or (kindType and 0x3F)).toByte()

    /** KIND_TYPE 拼装：分区 + 类型 → 低 6 bit */
    fun kindTypeOf(zone: Int, item: Int): Int =
        ((zone and ZONE_MAX) shl 4) or (item and ITEM_MAX)

    /** TYPE 拆包：高 2 bit = KIND（0=CMD_EXT 1=LOG 2=DAT 3=CMD），即方向 */
    fun kindOf(type: Byte): Int = (type.toInt() and 0xFF) ushr 6

    /** TYPE 拆包：低 6 bit = KIND_TYPE（分区 + 类型） */
    fun kindTypeOf(type: Byte): Int = type.toInt() and 0x3F

    /** KIND_TYPE 拆包：分区（bit5-4） */
    fun zoneOf(kindType: Int): Int = (kindType shr 4) and ZONE_MAX

    /** KIND_TYPE 拆包：类型（bit3-0） */
    fun itemOf(kindType: Int): Int = kindType and ITEM_MAX

    // ==================== CMD（分区 0=系统 / 1=音频 / 2=运动 / 3=预留）====================

    const val CMD_ZONE_SYSTEM = 0
    const val CMD_ZONE_AUDIO  = 1
    const val CMD_ZONE_MOTION = 2
    const val CMD_ZONE_RESERVED = 3

    // ---- 分区 0：系统 / 信息 ----
    /** 会话初始化，SEQ=0，每次连接第一帧（PAYLOAD 1B = 协议版本） */
    const val CMD_SESSION_INIT = 0x00
    /** 查询序列号：参数 1B = 要查询的 SEQ；应答状态为「有」/「无」 */
    const val CMD_QUERY_SEQ    = 0x01
    /** 请求设备静态信息：PAYLOAD 0B；板子收到后重新发一轮 DAT_INFO */
    const val CMD_REQ_INFO     = 0x02
    /**
     * 选择 WiFi 模式：PAYLOAD 1B，0=STA（连路由器）/ 1=AP（起热点）/ 2=APSTA。
     * 模式持久化到 NVS；非法值回 `0x8E reason=2`（参数或长度非法）。
     *
     * **2026-11-28 已废弃**：固件不再执行，App 侧已删除发送路径；常量仅作协议记录保留。
     */
    const val CMD_WIFI_MODE        = 0x04
    /** WiFi 模式取值：STA = 板子连手机热点/路由器（常态工作模式） */
    const val WIFI_MODE_STA   = 0
    /** WiFi 模式取值：AP = 板子临时自己起热点 `jianglingApp`（换网/连不上默认网络时才用，不是常态） */
    const val WIFI_MODE_AP    = 1
    /** WiFi 模式取值：APSTA = 同时开热点并连路由器 */
    const val WIFI_MODE_APSTA = 2
    /**
     * 写入路由器凭据：PAYLOAD 变长 `[ssidLen 1B][SSID][密码]`，LEN 2~96。
     * `ssidLen` 1~32；密码 0 B 或 8~63 B（开放网络传 0 B）。
     *
     * **2026-11-28 已废弃**：固件不再执行，App 侧已删除发送路径；
     * 凭据现在只由「添加 WiFi」（`0xCF`，同布局）直接写板子存储。
     */
    const val CMD_WIFI_STA_CONFIG  = 0x05
    /**
     * 写入热点凭据：PAYLOAD 变长 `[ssidLen 1B][SSID][密码]`，LEN 2~96，规则同上。
     *
     * **2026-11-28 已废弃**：固件不再执行，App 侧已删除发送路径；常量仅作协议记录保留。
     */
    const val CMD_WIFI_AP_CONFIG   = 0x06
    /** 查询 WiFi 状态：PAYLOAD 0B；先回 `0x8E`（已收到），随后紧跟一帧 `DAT_WIFI_STATUS(0x86)` */
    const val CMD_WIFI_STATUS      = 0x07
    /**
     * 提交并执行初始化（配网提交点）：PAYLOAD 2B `[mode][保留=0]`。
     * mode 0=STA / 1=AP / 2=APSTA；凭据必须先由 `CMD_WIFI_STA_CONFIG` 下发，本命令不携带。
     * 成功回 `0x8E`（已收到）+ `0x8F(state=1)`，约 300ms 后主板切到新网络（旧链路断开）；失败回 `0x8F(state=2/4)` 并保持连接。
     *
     * **2026-11-28 已废弃**：固件不再执行，App 侧已删除发送路径；常量仅作协议记录保留。
     */
    const val CMD_INIT_COMMIT      = 0x08
    /**
     * 查询初始化状态：PAYLOAD 0B；`0x8F(state=1)` 表示查询已应答，结果仍看 `0x86`/`0x87`。
     *
     * **2026-11-28 已废弃**：固件不再执行，App 侧已删除发送路径；常量仅作协议记录保留。
     */
    const val CMD_INIT_STATUS      = 0x09
    /**
     * 清空本次运行的配网数据：PAYLOAD 1B `[magic]`，固定 `0x5A`，不符回状态 5。
     * 只清 RAM（无 NVS 可清）；回 `0x8F(state=1)` 后重启，重启先用默认凭据重连手机热点；
     * 连不上才会在约两分钟后临时开 AP（`jianglingApp`）等待重新配网。
     *
     * **2026-11-28 已废弃**：固件不再执行，App 侧已删除发送路径；常量仅作协议记录保留。
     */
    const val CMD_INIT_FACTORY_RESET = 0x0A

    // ---- 扩展命令信封 CMD_EXT（KIND=00，线上 TYPE 0x00）的 familyId 登记 ----
    /** familyId=1：稳定数据推送开关（`数据.md` §3.6 / `回复.md` §0.6） */
    const val EXT_FAMILY_STABLE_PUSH = 1
    /** op=0 认领：已收到稳定数据集，请设备进稳定期（幂等） */
    const val EXT_STABLE_OP_CONFIRM = 0
    /** op=1 请求重播一轮广播期（受设备 10 s 上限） */
    const val EXT_STABLE_OP_REANNOUNCE = 1
    // 类型 11 原 `CMD_BLE_CONTROL(0xCB)`，蓝牙通道取消后作废，不再分配
    // 类型 3 / 4 预留给语音方案（语音识别、语音播报），本协议不实现、不占用

    // ---- 分区 1：音频 ----
    /** 音频自检：参数 0=启动提示音、1=1 kHz 测试音、2=立即停止 */
    const val CMD_AUDIO_TEST   = 0x10
    /** 音量调节：参数 0~100 音量百分比（0=静音，100=满量程）；与固件 `CMD_VOLUME` 同名同值 */
    const val CMD_VOLUME       = 0x11
    /** 录音：参数 1~10 秒，录完由设备自动回放 */
    const val CMD_RECORD       = 0x12
    /**
     * 请求开始录音（`0xD3`）：由小车 `DAT_REQ`(请求码 2) 触发，App 发出。
     * 固件当前**未实现**，收到只回 `0x8E reason=4`（本机型不支持）。
     */
    const val CMD_REQ_RECORD   = 0x13
    /**
     * 语音控制（`0xD4`，LEN=1）：`0`=开始录音（AI 播报中先打断）、`1`=停止、`2`=只打断。
     * 设备端只置 AI 标志，WSS abort 与喇叭 flush 由 AI 任务执行。
     */
    const val CMD_VOICE_CONTROL = 0x14

    /**
     * 播放喇叭（`0xD6`，LEN=1，2026-11-29 新增）：`[0] 音型` u8，0=短鸣（200 ms）、1=长鸣（1 s）。
     * 固件**尚未登记**本命令，收到会按未知 TYPE 丢弃（无 ACK）；App 侧已按此下发，
     * 固件实现时建议复用 `Speaker::playTestTone()`（短鸣 880 Hz、长鸣 1 kHz）。
     */
    const val CMD_SPEAKER_PLAY   = 0x16

    /** [CMD_SPEAKER_PLAY] 参数：短鸣 200 ms */
    const val SPEAKER_PLAY_SHORT = 0

    /** [CMD_SPEAKER_PLAY] 参数：长鸣 1 s */
    const val SPEAKER_PLAY_LONG  = 1

    /** [CMD_VOICE_CONTROL] 参数：开始录音 */
    const val VOICE_CTL_START = 0
    /** [CMD_VOICE_CONTROL] 参数：停止 */
    const val VOICE_CTL_STOP = 1
    /** [CMD_VOICE_CONTROL] 参数：只打断播报 */
    const val VOICE_CTL_ABORT = 2

    // ---- 分区 2：动作 / 运动（**与 ESP32 固件一致：STOP 占类型 0**）----
    /** 急停，最高优先级，PAYLOAD 0B。固件已落地 `CMD_STOP = 0xE0` */
    const val CMD_STOP         = 0x20
    // 2026-11-28：0xE1~0xE4（前进/后退/左转/右转）已废弃，移动只保留 0xEB CMD_MOVE。
    // 常量与发送路径一并删除；固件收到旧编号只回 0x8E reason=4，不执行。
    /** 云台俯仰：参数 0~255 线性映射 0°~180°（与固件一致：`0xE5`） */
    const val CMD_PITCH        = 0x25
    /** 云台水平：参数 0~255 线性映射 0°~180°（与固件一致：`0xE6`，不再 yaw/2 压缩） */
    const val CMD_YAW          = 0x26
    /**
     * 麦轮/全向轮横向左移：参数 0~100，横移速度百分比（`0xE7`）。
     * 固件当前**未实现**，收到只回 `0x8E reason=4`（本机型不支持）。
     */
    const val CMD_LEFT_SHIFT   = 0x27
    /**
     * 麦轮/全向轮横向右移：参数 0~100，横移速度百分比（`0xE8`）。
     * 固件当前**未实现**，收到只回 `0x8E reason=4`（本机型不支持）。
     */
    const val CMD_RIGHT_SHIFT  = 0x28
    /**
     * 差速轮盘运动矢量（`0xEB`，LEN=2）：`[0] drive` int8、`[1] turn` int8，各 `-100`~`+100`。
     * `drive` 正 = 前进；`turn` 正 = **左转**（俯视逆时针）。
     * 流式命令：按住每 40 ms 一帧，松手停发不补帧，车端 120 ms 无新帧自停。
     */
    /**
     * 移动命令（2026-11-28 定稿，唯一一条）：PAYLOAD 2B = [前后][转向]，
     * 均为偏置 128 的无符号：128 中位、27~127 后退/左、129~229 前进/右。
     * 0~26 与 230~255 非法（固件整帧丢弃，不夹取）。
     */
    const val CMD_MOVE_VECTOR   = 0x2B
    const val MOVE_PAYLOAD_BIAS = 128
    const val MOVE_PAYLOAD_MIN  = 27
    const val MOVE_PAYLOAD_MAX  = 229
    /** 有符号幅值（-100~+100）→ 线上偏置字节 */
    fun moveByte(value: Int): Byte =
        (MOVE_PAYLOAD_BIAS + value.coerceIn(-100, 100)).toByte()
    /**
     * 云台轮盘矢量（`0xEC`，LEN=2）：`[0] pan` int8、`[1] tilt` int8，**只取符号**。
     * `pan` 正 = 向右（俯视顺时针）；`tilt` 正 = 向上；每条命令该轴转 1°，数值大小不表示速度。
     * 与移动完全独立，超时只停转不回中。
     */
    const val CMD_GIMBAL_VECTOR = 0x2C
    /**
     * 拍照（`0xCC`，LEN=0）：主板经板间 0xF1 转给副板，副板按「满性能」（UXGA、q4）拍一张；
     * 结果走 `0x93 DAT_PHOTO_RESULT`，照片本体由 App 直连副板 `http://<ip>:<port>/photo/<id>` 拉取。
     */
    const val CMD_PHOTO = 0x0C
    /**
     * 拍照状态查询（`0xCD`，LEN=4）：`[0~3] photoId u32` 大端。
     * 主板用最近一次结果缓存比对，一致则重放 `0x9A`（成功含完整元数据），
     * 不一致/缓存空回 `status=5, err=6`（图 ID 已失效）。幂等只读，不重新拍照。
     */
    const val CMD_PHOTO_STATUS = 0x0D
    // 类型 13~15 预留

    // ---- WiFi 存储管理（2026-11-28，线上 TYPE 0xCE / 0xCF / 0xD5）----
    /**
     * 查看板子保存的 WiFi（`0xCE`，LEN=0）：逐条回 `0x96 DAT_WIFI_LIST`，
     * 全部发完再回一帧 `0x9F DAT_CMD_REPLY`（result=1）作为结束标志。不回密码。
     */
    const val CMD_WIFI_LIST = 0x0E
    /**
     * 给板子添加 WiFi（`0xCF`）：PAYLOAD 同 `0xC5`，`[ssidLen 1B][SSID][密码]`，LEN 2~96。
     * 只写板子存储、不立即换网；同 SSID 视为覆盖密码；满 10 条回 result=0。
     */
    const val CMD_WIFI_ADD = 0x0F
    /**
     * 删除板子保存的 WiFi（`0xD5`，LEN=1）：`[槽号 0~9]`。
     * 槽 0 是出厂默认（jianglingApp），不可删除，板子回 result=2（未执行）。
     */
    const val CMD_WIFI_DELETE = 0x15

    /**
     * 命令 KIND_TYPE → 中文含义（"命令表"对照）。
     * 数据库里的 content 字段存的就是这里返回的文字，而不是原始字节。
     */
    fun cmdName(kindType: Int): String = when (kindType) {
        CMD_STOP         -> "停止"
        CMD_PITCH        -> "俯仰"
        CMD_YAW          -> "偏航"
        CMD_REQ_RECORD   -> "请求录制"
        CMD_SESSION_INIT -> "会话初始化"
        CMD_LEFT_SHIFT   -> "左移"
        CMD_RIGHT_SHIFT  -> "右移"
        CMD_MOVE_VECTOR  -> "移动"
        CMD_GIMBAL_VECTOR -> "云台矢量"
        CMD_PHOTO        -> "拍照"
        CMD_PHOTO_STATUS -> "拍照状态"
        CMD_QUERY_SEQ    -> "查询序列号"
        CMD_REQ_INFO     -> "请求设备信息"
        CMD_WIFI_MODE    -> "WiFi 模式"
        CMD_WIFI_STA_CONFIG -> "WiFi 路由器凭据"
        CMD_WIFI_AP_CONFIG  -> "WiFi 热点凭据"
        CMD_WIFI_STATUS  -> "查询 WiFi 状态"
        CMD_INIT_COMMIT  -> "提交初始化"
        CMD_INIT_STATUS  -> "查询初始化状态"
        CMD_INIT_FACTORY_RESET -> "清空配网数据"
        CMD_AUDIO_TEST   -> "音频测试"
        CMD_VOLUME       -> "音量调节"
        CMD_RECORD       -> "录音"
        CMD_SPEAKER_PLAY -> "播放喇叭"
        CMD_VOICE_CONTROL -> "语音控制"
        CMD_WIFI_LIST   -> "查看已存 WiFi"
        CMD_WIFI_ADD    -> "添加 WiFi"
        CMD_WIFI_DELETE -> "删除 WiFi"
        else             -> "未知命令($kindType)"
    }

    /**
     * CMD 的**单值** PAYLOAD 长度（调试页输入校验用）。
     * 只有长度唯一的命令才返回具体值；`0xC5/0xC6`（已废弃）这类变长凭据命令返回 -1。
     */
    fun cmdLen(kindType: Int): Int {
        val range = payloadLenRange(0xC0 or (kindType and 0x3F)) ?: return -1
        return if (range.first == range.last) range.first else -1
    }

    /** CMD 允许的 LEN 范围；未登记返回 null */
    fun cmdLenRange(kindType: Int): IntRange? = payloadLenRange(0xC0 or (kindType and 0x3F))

    /**
     * 板子最多保存的 WiFi 条数（2026-11-28）：槽 0 = 出厂默认，App 只能增删 1~9，
     * 删除命令的槽号上限就是 [WIFI_STORE_SLOTS] - 1。
     */
    const val WIFI_STORE_SLOTS = 10

    /**
     * 凭据 PAYLOAD 组装：`[ssidLen 1B][SSID][密码]`，变长，不做 96 字节填充。
     *
     * @return 合法 PAYLOAD；SSID 长度不在 1~32、密码长度不在 0 或 8~63、或总长超过 96 时返回 null
     */
    fun wifiCredentialPayload(ssid: String, password: String): ByteArray? {
        val ssidBytes = ssid.toByteArray(Charsets.UTF_8)
        val pwdBytes = password.toByteArray(Charsets.UTF_8)
        if (ssidBytes.size !in 1..32) return null
        if (pwdBytes.isNotEmpty() && pwdBytes.size !in 8..63) return null
        val len = 1 + ssidBytes.size + pwdBytes.size
        if (len !in 2..96) return null
        return byteArrayOf(ssidBytes.size.toByte()) + ssidBytes + pwdBytes
    }

    /**
     * CMD 参数 → `PAYLOAD`（发送与调试页共用的**唯一组装入口**）。
     *
     * - 0 字节：`CMD_STOP` / `CMD_REQ_RECORD` / `CMD_REQ_INFO` / `CMD_WIFI_STATUS`；
     * - 固定版本：`CMD_SESSION_INIT` 只放协议版本；
     * - 运动命令：0~100 挡位百分比；
     * - 音量调节：0~100，越界裁剪；录音：1~10 秒，越界裁剪；
     * - WiFi 模式：0~2，越界裁剪（该命令 2026-11-28 已废弃，仅作协议记录）；
     * - `0xC5/0xC6` 凭据命令（已废弃）是变长结构，不走本入口（见 [wifiCredentialPayload]）；
     * - 其余已登记命令（云台、查询 SEQ、音频自检）：0~255 原样发送。
     */
    fun cmdPayload(kindType: Int, param: Int): ByteArray = when (kindType) {
        CMD_STOP, CMD_REQ_RECORD, CMD_REQ_INFO, CMD_WIFI_STATUS, CMD_INIT_STATUS, CMD_PHOTO -> ByteArray(0)
        // 查看板子保存的 WiFi：无参数（结果走 0x96，结束标志走 0x9F）
        CMD_WIFI_LIST -> ByteArray(0)
        CMD_SESSION_INIT -> byteArrayOf(PROTOCOL_VERSION)
        CMD_WIFI_MODE -> byteArrayOf(param.coerceIn(0, 2).toByte())
        // 提交初始化（2026-11-28 已废弃，仅作协议记录）：[mode][保留 0]
        CMD_INIT_COMMIT -> byteArrayOf(param.coerceIn(0, 2).toByte(), 0)
        // 清空本次运行配网数据（2026-11-28 已废弃，仅作协议记录）：[magic]=0x5A，固定值
        CMD_INIT_FACTORY_RESET -> byteArrayOf(0x5A)
        CMD_WIFI_STA_CONFIG, CMD_WIFI_AP_CONFIG -> ByteArray(0)
        CMD_LEFT_SHIFT, CMD_RIGHT_SHIFT ->
            byteArrayOf(param.coerceIn(0, SPEED_MAX).toByte())
        CMD_VOLUME -> byteArrayOf(param.coerceIn(0, 100).toByte())
        CMD_RECORD -> byteArrayOf(param.coerceIn(1, 10).toByte())
        CMD_SPEAKER_PLAY -> byteArrayOf(param.coerceIn(SPEAKER_PLAY_SHORT, SPEAKER_PLAY_LONG).toByte())
        CMD_VOICE_CONTROL -> byteArrayOf(param.coerceIn(0, 2).toByte())
        // 删除板子保存的 WiFi：[槽号]，槽 0 不可删（板子回 result=2），这里不做拦截
        CMD_WIFI_DELETE -> byteArrayOf(param.coerceIn(0, WIFI_STORE_SLOTS - 1).toByte())
        // 添加 WiFi 是变长凭据，走 sendCommandRaw（见 wifiCredentialPayload），这里不做单值组装
        CMD_WIFI_ADD -> ByteArray(0)
        else -> byteArrayOf(param.coerceIn(0, 255).toByte())
    }

    /**
     * 调试页 TYPE 输入归一化：接受完整 CMD TYPE（`0xC0~0xFF`），返回 KIND_TYPE（0~63）。
     *
     * - `0xC0~0xFF`：完整 CMD TYPE，取低 6 bit；未登记在长度表内的类型返回 null；
     * - 其他值属于 DAT / LOG / CMD_EXT 或非法值，拒绝发送。
     */
    fun parseCmdKindType(value: Int): Int? = when {
        value < 0 || value > 0xFF -> null
        value in 0xC0..0xFF -> (value and 0x3F).takeIf { cmdLen(value) >= 0 }
        else -> null
    }

    // ==================== 长度范围（协议 21：LEN 在帧内，表只做合法性校验）====================

    /** LOG 帧容器 TYPE：PAYLOAD 里是若干条 `[记录TYPE 1B][记录LEN 1B][数据 LEN B]` */
    const val LOG_FRAME_TYPE = 0x42

    /** 一帧最多记录的条数（文档上限 8 条） */
    const val LOG_MAX_RECORDS = 8

    /** 一条记录的固定头部：记录 TYPE 1B + 记录 LEN 1B */
    const val LOG_RECORD_HEADER_BYTES = 2

    /**
     * 按 **完整 TYPE 字节** 返回允许的 LEN 范围；未登记 TYPE 返回 null。
     *
     * 只做"这个 LEN 对当前 TYPE 是否合法"的校验，**实际长度一律取帧内 LEN**。
     */
    fun payloadLenRange(type: Int): IntRange? {
        val t = type and 0xFF
        val kindType = t and 0x3F
        return when (t ushr 6) {
            KIND_CMD -> when (kindType) {
                CMD_STOP, CMD_REQ_INFO, CMD_REQ_RECORD, CMD_WIFI_STATUS, CMD_INIT_STATUS -> 0..0
                CMD_PHOTO -> 0..0
                CMD_PHOTO_STATUS -> 4..4
                CMD_WIFI_LIST -> 0..0
                CMD_WIFI_ADD -> 2..96
                CMD_WIFI_DELETE -> 1..1
                CMD_WIFI_STA_CONFIG, CMD_WIFI_AP_CONFIG -> 2..96
                CMD_INIT_COMMIT -> 2..2
                CMD_INIT_FACTORY_RESET -> 1..1
                CMD_MOVE_VECTOR, CMD_GIMBAL_VECTOR -> 2..2
                CMD_SESSION_INIT, CMD_QUERY_SEQ, CMD_WIFI_MODE,
                CMD_AUDIO_TEST, CMD_VOLUME, CMD_RECORD, CMD_VOICE_CONTROL, CMD_SPEAKER_PLAY,
                CMD_PITCH, CMD_YAW, CMD_LEFT_SHIFT, CMD_RIGHT_SHIFT -> 1..1
                else -> null
            }
            KIND_CMD_EXT -> when (kindType) {
                // 扩展信封：[familyId][flags][args...]，LEN 2~252
                CMD_EXT -> 2..252
                else -> null
            }
            KIND_DAT -> when (kindType) {
                DAT_BAT, DAT_US, DAT_REQ -> 2..2
                DAT_WHEEL -> 2..2
                DAT_GIMBAL -> 4..4
                DAT_SUB_INFO -> 16..16
                DAT_ACK, DAT_ACTION_STATE -> 4..4
                DAT_INFO_POWER -> 5..5
                DAT_INFO_STORAGE -> 6..6
                DAT_VIDEO_ENDPOINT -> 7..7
                DAT_WIFI_STATUS -> 8..8
                DAT_INIT_STATE -> 9..9
                DAT_PEER_INFO -> 6..6
                DAT_DEVICE_ID -> 6..6
                DAT_CLIENT_ID -> 36..36
                DAT_AI_ACTIVATION -> 6..6
                DAT_MEM -> 16..16
                DAT_VISION -> 16..16
                DAT_INFO_VERSION -> 20..20
                DAT_PHOTO_RESULT -> 23..23
                DAT_WIFI_LIST -> 4..36
                DAT_CMD_REPLY -> 2..2
                else -> null
            }
            KIND_LOG -> when (kindType) {
                // 2026-11-27：日志 PAYLOAD 不再固定 3 B/条。旧记录 3 B 起，
                // 文本记录最长 2 + 96 = 98 B，因此合法范围改为 3..98。
                (LOG_FRAME_TYPE and 0x3F) -> 3..98
                else -> null
            }
            else -> null
        }
    }

    /**
     * LEN 是否合法：必须命中 [payloadLenRange]。
     * LOG 帧 2026-11-27 起不再要求 `LEN = 3 × 条数`：文本记录长度任意（3~98），
     * 由 [com.example.jiangling.data.frame.FrameCodec] 按每条的记录 LEN 循环解析。
     */
    fun payloadLenValid(type: Int, len: Int): Boolean {
        if (len < 0 || len > 255) return false
        val range = payloadLenRange(type) ?: return false
        return len in range
    }

    /**
     * 整帧长度 = `5 + LEN`（含 HEAD / SEQ / TYPE / LEN / PAYLOAD / CRC8）。
     * @return 合法时返回整帧字节数；未知 TYPE 或 LEN 越界返回 -1
     */
    fun frameLen(type: Int, len: Int): Int =
        if (payloadLenValid(type, len)) FRAME_OVERHEAD + len else -1

    // ==================== 回执（协议 22：独立 ACK 已取消，回执并入 DAT）====================

    /**
     * 命令扩展信封 `TYPE=0x00`（KIND=00）：`PAYLOAD=[familyId][flags][args...]`，LEN 2~252。
     * 方向**只允许 App → 板**；App 收到即方向非法，丢弃并留痕。
     */
    const val CMD_EXT = 0x00

    /**
     * 回执 `DAT_ACK(0x8E)`：`PAYLOAD=[cmdType][seq][reason][保留 0]`，LEN 固定 4。
     * 只表达"收到与否"，**不表达执行结果**；对账键是 `cmdType + seq`。
     */
    const val DAT_ACK = 0x0E

    /**
     * 执行状态 `DAT_ACTION_STATE(0x8F)`：`PAYLOAD=[cmdType][seq][state][reason]`，LEN 固定 4。
     * 只给需要结果的命令发，同一 `(cmdType, seq)` 只一帧。
     */
    const val DAT_ACTION_STATE = 0x0F

    /**
     * 拍照终态 `DAT_PHOTO_RESULT(0x9A)`：LEN=23，布局沿用 命令.md「ACK_PHOTO」。
     * `[0] cmdType=0xCC` `[1] status(3 成功 / 5 失败)` `[2] err`
     * `[3~6] photoId u32` `[6~9]` → `[7~10] bytes u32` `[11~12] width u16` `[13~14] height u16`
     * `[15~16] captureMs u16` `[17~20] ipv4` `[21~22] port u16`。
     * 照片本体不走主板：App 用 `ipv4:port` + `photoId` 直连副板 `/photo/<id>`。
     */
    const val DAT_PHOTO_RESULT = 0x1A

    /**
     * 板子保存的一条 WiFi（`0x96 DAT_WIFI_LIST`，2026-11-28）：每帧一条，LEN = 4 + SSID 字节数。
     * `[0] total 已存条数(1~10)` `[1] index 槽号(0~9)` `[2] flags` `[3] ssidLen` `[4..] SSID`。
     * flags：bit0 = 出厂默认那条（槽 0，不可删）；bit1 = 当前正在连的这条。
     * 一次「查看」会连发 total 条，最后再回一帧 `0x9F`（result=1）作为结束标志。
     */
    const val DAT_WIFI_LIST = 0x16

    /** DAT_WIFI_LIST 固定头部字节数：`[total][index][flags][ssidLen]`，之后是 SSID */
    const val DAT_WIFI_LIST_HEADER_LEN = 4

    /** DAT_WIFI_LIST.flags：出厂默认那条（槽 0），App 侧禁用删除 */
    const val WIFI_LIST_FLAG_DEFAULT = 1

    /** DAT_WIFI_LIST.flags：当前正在连的这条 */
    const val WIFI_LIST_FLAG_CONNECTED = 2

    /**
     * 命令的简单回复（`0x9F DAT_CMD_REPLY`，2026-11-28）：LEN 固定 2。
     * `[0] seq`（下发命令时的 SEQ 原样回显）`[1] result`。
     * 只回结果码，失败/未执行原因一律走日志，不在本帧里带文本。
     */
    const val DAT_CMD_REPLY = 0x1F

    /** DAT_CMD_REPLY.result：执行失败 */
    const val CMD_RESULT_FAILED = 0

    /** DAT_CMD_REPLY.result：执行成功 */
    const val CMD_RESULT_OK = 1

    /** DAT_CMD_REPLY.result：未执行（其它原因，如默认那条不可删） */
    const val CMD_RESULT_SKIPPED = 2

    /** DAT_CMD_REPLY.result → 中文 */
    fun cmdResultName(result: Int): String = when (result) {
        CMD_RESULT_FAILED -> "执行失败"
        CMD_RESULT_OK -> "执行成功"
        CMD_RESULT_SKIPPED -> "未执行"
        else -> "结果($result)"
    }

    /** `0x8E reason=0` 的文案：命令记录里它表示"非终态"，终态等 `0x8F` */
    const val REPLY_RECEIVED = "已收到"

    /** App 侧超时兜底文案（不在协议里）：时限内没收到 `0x8E` */
    const val REPLY_TIMEOUT = "超时无应答"

    /** `0x8E reason` → 中文：0 已收到；1~5 为拒收原因 */
    fun ackReasonName(reason: Int): String = when (reason) {
        0 -> REPLY_RECEIVED
        1 -> "未握手"
        2 -> "参数或长度非法"
        3 -> "未登记或已废弃"
        4 -> "本机型不支持"
        5 -> "忙"
        else -> "回执原因($reason)"
    }

    /** `0x8F state=1`：执行完成 */
    const val ACTION_ST_DONE = 1

    /** `0x8F state=2`：执行层拒绝（无硬件 / 未就绪 / 忙） */
    const val ACTION_ST_REJECTED = 2

    /** `0x8F state=3`：执行超时 */
    const val ACTION_ST_TIMEOUT = 3

    /** `0x8F state=4`：执行失败 */
    const val ACTION_ST_FAILED = 4

    /** `0x8F state` → 中文 */
    fun actionStateName(state: Int): String = when (state) {
        ACTION_ST_DONE -> "完成"
        ACTION_ST_REJECTED -> "拒绝"
        ACTION_ST_TIMEOUT -> "超时"
        ACTION_ST_FAILED -> "失败"
        else -> "未知状态($state)"
    }

    /** `0x8F reason` → 中文；0 = 无（`DONE` 固定 0） */
    fun actionReasonName(reason: Int): String = when (reason) {
        0 -> ""
        1 -> "无云台硬件"
        2 -> "副板离线"
        3 -> "设备忙"
        4 -> "参数越界"
        5 -> "执行超时"
        6 -> "硬件或写失败"
        7 -> "未实现或本机型不支持"
        else -> "原因($reason)"
    }

    /**
     * 回执语义等级，只用于 UI 上色，不改变任何协议行为：
     * `0` = 正常（已收到 / 完成，绿）；`1` = 还没回复（灰）；`2` = 异常（拒收 / 拒绝 / 超时 / 失败，红）。
     */
    fun replyLevel(reply: String): Int = when (reply) {
        REPLY_RECEIVED, actionStateName(ACTION_ST_DONE) -> 0
        "" -> 1
        else -> 2
    }

    // ==================== 超时口径（协议 22 §0.9）====================

    /** 动作类命令：300 ms 内没收到 `0x8E` 就判「无回复」（流式帧不进队列，不适用；动作类绝不重发） */
    const val TIMEOUT_ACTION_MS = 300L

    /** 默认：除三条覆写外，一律 300 ms 内没收到 `0x8E` 就判「超时无应答」 */
    const val TIMEOUT_COMMAND_MS = 300L

    /** 拍照（`0xCC` / `0xCD`）：8 s 等终态 `0x9A`（设计等待窗口，不是处理耗时） */
    const val TIMEOUT_PHOTO_MS = 8_000L

    /** `0xC8` 提交初始化：25 s 等 `0x8F(cmdType=0xC8)` 终态（命令 2026-11-28 已废弃，仅保留超时口径） */
    const val TIMEOUT_INIT_COMMIT_MS = 25_000L

    /** 握手：1 s 一次、最多 3 次（设计等待窗口，不套用 300 ms） */
    const val TIMEOUT_SESSION_INIT_MS = 1_000L
    const val RETRY_SESSION_INIT_MAX = 3

    /** 拍照命令 TYPE（`0xCC` / `0xCD`，App 当前不发，仅用于超时口径） */
    private const val CMD_PHOTO_KIND_TYPE = 0x0C
    private const val CMD_PHOTO_STATUS_KIND_TYPE = 0x0D

    /**
     * 按命令类型选超时上限：动作 300 ms、默认 300 ms、拍照 8 s、`0xC8` 25 s、握手 1 s（外部重试 3 次）。
     */
    fun timeoutFor(kindType: Int): Long = when (kindType) {
        CMD_STOP,
        CMD_PITCH, CMD_YAW, CMD_LEFT_SHIFT, CMD_RIGHT_SHIFT,
        CMD_MOVE_VECTOR, CMD_GIMBAL_VECTOR -> TIMEOUT_ACTION_MS
        CMD_PHOTO_KIND_TYPE, CMD_PHOTO_STATUS_KIND_TYPE -> TIMEOUT_PHOTO_MS
        CMD_INIT_COMMIT -> TIMEOUT_INIT_COMMIT_MS
        CMD_SESSION_INIT -> TIMEOUT_SESSION_INIT_MS
        else -> TIMEOUT_COMMAND_MS
    }

    // ==================== LOG（分区 = 等级，类型 = 模块）====================

    /**
     * LOG 分区（等级）：00=D、01=E、10=W、11=I，已与固件、文档定稿一致。
     *
     * 取值来源：`index/江灵通信协议/日志.md`（定稿）。
     * 记录 TYPE = `0x40 | (等级位 << 4) | 模块号`，即 `0x4x=D`、`0x5x=E`、`0x6x=W`、`0x7x=I`。
     * I 占用原 `11` 预留位，D/E/W 的字节值未改动。
     */
    const val LOG_ZONE_D = 0
    const val LOG_ZONE_E = 1
    const val LOG_ZONE_W = 2
    const val LOG_ZONE_I = 3

    /** LOG 模块编号（类型 0~15，**与 ESP32 固件一致**） */
    const val LOG_MOD_SYS     = 0
    // 模块 1 原为蓝牙：蓝牙已于 2026-11-11 整体移除，固件不再产生该模块的事件，
    // 编号保留不复用（下面 0x0x~0x3F 的文案同属历史编号，仅用于解析旧日志）。
    const val LOG_MOD_BLE     = 1
    const val LOG_MOD_LOG     = 2   // 日志模块自身（已定义，固件暂不发）
    const val LOG_MOD_DAT     = 3
    const val LOG_MOD_TFT     = 4
    const val LOG_MOD_AUDIO   = 5
    const val LOG_MOD_MIC     = 6   // 已定义，固件暂不发
    const val LOG_MOD_SPEAKER = 7
    const val LOG_MOD_RECORD  = 8
    const val LOG_MOD_MOTOR   = 9
    // 10~15 预留

    /** LOG 分区 → 数据库等级（D / I / W / E 四级） */
    fun logLevelOfZone(zone: Int): String = when (zone) {
        LOG_ZONE_I -> LOG_LEVEL_INFO
        LOG_ZONE_E -> LOG_LEVEL_ERROR
        LOG_ZONE_W -> LOG_LEVEL_WARNING
        else -> LOG_LEVEL_DEBUG
    }

    /**
     * 记录 TYPE（高 2 bit = 等级、低 4 bit = 模块）→ 数据库等级。
     * 例：`0x40`=D/SYSTEM、`0x51`=E/模块1、`0x60`=W/SYSTEM、`0x71`=I/模块1。
     */
    fun logLevelOfType(type: Int): String =
        logLevelOfZone((type ushr 4) and 0x03)

    /** 记录 TYPE 的低 4 bit = 模块编号 */
    fun logModuleOfType(type: Int): Int = type and 0x0F

    /** LOG 模块编号 → 中文模块名（码表不同步时也用它，保证可读） */
    fun logModuleName(module: Int): String = when (module) {
        LOG_MOD_SYS     -> "系统"
        LOG_MOD_BLE     -> "蓝牙"
        LOG_MOD_LOG     -> "日志"
        LOG_MOD_DAT     -> "数据"
        LOG_MOD_TFT     -> "屏幕"
        LOG_MOD_AUDIO   -> "音频"
        LOG_MOD_MIC     -> "麦克风"
        LOG_MOD_SPEAKER -> "喇叭"
        LOG_MOD_RECORD  -> "录音"
        LOG_MOD_MOTOR   -> "电机"
        else            -> "预留模块$module"
    }

    /**
     * 一条 LOG 记录（记录 TYPE 1B + 参数 1B）→ 中文文案。
     *
     * 记录 TYPE：bit5-4 = 等级（`0x4x=D` / `0x5x=E` / `0x6x=W` / `0x7x=I`），低 4 bit = 模块编号。
     * **码表里没有的码返回 `UNKNOWN(模块/参数)` 并保留原始字节**，不崩溃、不静默丢弃。
     * WiFi 事件集中在 SYSTEM 模块的 `0x20~0x35` 段。
     */
    fun logRecordText(type: Byte, param: Byte): String {
        val typeInt = type.toInt() and 0xFF
        val module = logModuleOfType(typeInt)
        val p = param.toInt() and 0xFF

        val text = when (module) {
            LOG_MOD_SYS -> when (p) {
                0x01 -> "启动横幅"
                0x02 -> "系统就绪"
                0x03 -> "启动阶段停止屏幕失败"
                0x04 -> "启动阶段停止蓝牙失败"
                0x05 -> "会话初始化成功"
                0x06 -> "会话协议版本不匹配"
                0x07 -> "查询 SEQ：命中"
                0x08 -> "查询 SEQ：未命中"
                0x20 -> "WiFi 无路由器凭据，起热点"
                0x21 -> "WiFi 已连路由器"
                0x22 -> "WiFi 路由器连接丢失"
                0x23 -> "WiFi 找不到 SSID"
                0x24 -> "WiFi 密码错误/鉴权失败"
                0x25 -> "WiFi 连接超时"
                0x26 -> "外网连通成功"
                0x27 -> "外网连通失败"
                0x28 -> "TCP 客户端接入"
                0x29 -> "TCP 客户端断开"
                0x2A -> "TCP 接收溢出"
                0x2B -> "蓝牙已连接，局域网让路"
                0x2C -> "开始连接路由器"
                0x2D -> "已切换到 STA"
                0x2E -> "已切换到 AP"
                0x2F -> "已切换到 APSTA"
                0x30 -> "热点启动失败"
                0x31 -> "STA 超时回落 AP"
                0x32 -> "配置已写入 NVS"
                0x33 -> "配置格式非法"
                0x34 -> "NVS 读写失败"
                0x35 -> "帧 LEN/TYPE 非法，已丢弃"
                0x3C -> "副板未就绪超时"
                else -> null
            }
            LOG_MOD_BLE -> when (p) {
                0x01 -> "蓝牙初始化失败"
                0x02 -> "蓝牙服务注册失败"
                0x03 -> "蓝牙广播启动失败"
                0x04 -> "蓝牙 TX 特征初始化失败"
                0x05 -> "蓝牙回调注册失败"
                0x06 -> "蓝牙设备名设置失败"
                0x07 -> "蓝牙 MTU 配置失败"
                0x08 -> "蓝牙服务器启动失败"
                0x09 -> "蓝牙接收缓冲溢出"
                0x0A -> "蓝牙单包超过 MTU"
                0x0B -> "蓝牙发送队列已满"
                0x0C -> "蓝牙客户端已连接"
                0x0D -> "蓝牙客户端已断开"
                0x0E -> "蓝牙收到 SEQ=0"
                0x0F -> "蓝牙会话未初始化"
                0x10 -> "蓝牙重复 SEQ，已去重"
                0x11 -> "0xD3 请求录音未实现"
                0x12 -> "横移命令未实现"
                0x13 -> "蓝牙收到命令"
                0x14 -> "蓝牙未知 TYPE 或 LEN 不符，已丢弃"
                in 0x20..0x2F -> "蓝牙未登记 CMD 0xC${(p and 0x0F).toString(16).uppercase()}"
                in 0x30..0x3F -> "蓝牙 CMD 0xC${(p and 0x0F).toString(16).uppercase()} 参数非法"
                else -> null
            }
            LOG_MOD_LOG -> when (p) {
                0x01 -> "日志队列已满"
                else -> null
            }
            LOG_MOD_DAT -> when (p) {
                0x01 -> "已发出 DAT_REQ"
                0x02 -> "DAT_REQ 被拒绝"
                0x03 -> "DAT_REQ 请求码未知"
                else -> null
            }
            LOG_MOD_TFT -> when (p) {
                0x01 -> "SPIFFS 挂载失败"
                0x02 -> "字体文件缺失"
                0x03 -> "字体加载失败"
                else -> null
            }
            LOG_MOD_AUDIO -> when (p) {
                0x01 -> "I2S 初始化失败"
                0x02 -> "麦克风异常"
                0x03 -> "音频未就绪"
                0x04 -> "录音忙"
                0x05 -> "提示音忙"
                else -> null
            }
            LOG_MOD_SPEAKER -> when (p) {
                0x01 -> "喇叭未就绪"
                else -> null
            }
            LOG_MOD_RECORD -> when (p) {
                0x01 -> "录音缓冲分配失败"
                0x02 -> "录音未就绪"
                0x03 -> "麦克风未就绪"
                0x04 -> "录音忙"
                0x05 -> "提示音忙"
                0x06 -> "录音超时长"
                0x07 -> "启动录音忙"
                0x08 -> "启动录音无麦克风"
                0x09 -> "启动录音超时长"
                0x0A -> "启动录音无缓冲"
                else -> null
            }
            LOG_MOD_MOTOR -> when (p) {
                0x01 -> "1 秒无新命令，自动停止"
                else -> null
            }
            else -> null
        }
        return text ?: "UNKNOWN(${logModuleName(module)}/$p) [TYPE 0x%02X P 0x%02X]"
            .format(typeInt, p)
    }

    // ==================== DAT（分区 0=状态 / 1=内存统计 / 2=请求 / 3=预留）====================

    const val DAT_ZONE_STATUS  = 0
    const val DAT_ZONE_MEMORY  = 1
    const val DAT_ZONE_REQUEST = 2
    const val DAT_ZONE_RESERVED = 3

    // ---- 分区 0：状态上报（**静态信息也在这里，与固件一致：0x83~0x85**）----
    /** 电池电压：u16 0.01 V；**没有电量百分比**，电量由 App 按电压曲线估算 */
    const val DAT_BAT   = 0x00
    const val DAT_US    = 0x01
    /**
     * 单路轮速（`LEN=2`）：`[0~1] rps` int16 大端，单位 0.01 r/s；`0xFFFF` 无效。
     * 只有一路（GPIO15 PCNT 真实读数），原右轮 `0xFFFF` 占位已删除。
     */
    const val DAT_WHEEL = 0x02
    /**
     * 舵机当前角度（`LEN=4`，100 ms 实时）：`[pan int16][tilt int16]`，单位 1°，大端。
     * 只在固件已启用舵机输出（首条 `0xEC`/`0xE5`/`0xE6` 之后）时推送；
     * 舵机无位置反馈，这是固件掌握的命令角度，用于摆好姿态后读取初始位置。
     */
    const val DAT_GIMBAL = 0x11
    /**
     * 副板静态信息（`LEN=16`，每会话一次）：
     * `[型号 8B ASCII][Flash u16 MB][PSRAM u16 MB][PSRAM 剩余 u16 KB][内部堆剩余 u16 KB]`。
     *
     * 容量与剩余全部是副板运行时实测（副板 0xF6 上报，主板转发），不是工程配置常量；
     * 副板未上报时容量为 0，App 必须显示「—」。
     */
    const val DAT_SUB_INFO = 0x12
    /** 设备静态信息：版本 + 型号（20 B） */
    const val DAT_INFO_VERSION  = 0x03
    /** 设备静态信息：电池配置 + 轮径 + 最高速度百分比（5 B） */
    const val DAT_INFO_POWER    = 0x04
    /** 设备静态信息：Flash + PSRAM + 能力位图（6 B） */
    const val DAT_INFO_STORAGE  = 0x05
    /**
     * WiFi 状态（8 B）：`[mode 1B][state 1B][ipv4 4B][rssi 2B 大端]`。
     * `mode` 0=STA / 1=AP / 2=APSTA；`rssi` 无效为 `0xFFFF`。
     */
    const val DAT_WIFI_STATUS   = 0x06
    /**
     * 初始化阶段与就绪回报（9 B）：`[stage][wifiMode][wifiState][peerStage][flags][ipv4 4B]`。
     * `ipv4` 是**主板**出口地址（无地址填 `0.0.0.0`），WiFi 命令通道就是往这个地址发；
     * 副板视频地址走 `DAT_VIDEO_ENDPOINT(0x88)`，不要从这里取。
     */
    const val DAT_INIT_STATE    = 0x07
    /**
     * 副板视频端点（7 B，事件型，不周期）：`[state][ipv4 4B][port u16 大端]`。
     * `state` 0=不可用（副板离线或还没上报端点）/ 1=可用；不可用时 ip 全 0、port 0。
     * 视频由 App **直连副板** `http://ip:port/stream`（MJPEG），不经主板转发。
     */
    const val DAT_VIDEO_ENDPOINT = 0x08
    /**
     * `0x89 DAT_IR` 已废弃（2026-11-13）：红外 TCRT5000 改作左后轮转速传感器，
     * DO 走 GPIO15，转速由 `DAT_WHEEL` 表达。编号保留、不复用，App 不再定义该常量。
     */
    /**
     * 副板内存（6 B，周期 5 s）：`[psramFreeKb u16][heapFreeKb u16][heapTotalKb u16]`，均大端 KB。
     * 数据源是副板 `0xF3` 心跳，主板在副板就绪（`0x87.peerStage == 2`）后原样转推；
     * `psramFreeKb == 0xFFFF` 表示副板无 PSRAM。
     */
    const val DAT_PEER_INFO     = 0x0A
    /**
     * 设备码（6 B，每个 TCP 会话一次）：`[mac 6 B]`，WiFi STA MAC。
     *
     * 小智云的 `Device-Id` 就是 MAC，显示与复制统一用**小写冒号** `aa:bb:cc:dd:ee:ff`：
     * 官方固件用 `%02x:` 生成；自托管服务端正则要求带分隔符，纯 12 位会被拒。
     */
    const val DAT_DEVICE_ID     = 0x0B

    /** 小智 Client-Id（36 B）：UUID v4 文本，小写 `8-4-4-4-12`，每个 TCP 会话一次 */
    const val DAT_CLIENT_ID     = 0x0C

    /** 小智激活码（6 B）：OTA 下发的 6 位 ASCII 数字；事件型，未联网时收不到 */
    const val DAT_AI_ACTIVATION = 0x0D
    // 0x0E DAT_ACK / 0x0F DAT_ACTION_STATE / 0x1A DAT_PHOTO_RESULT 见上方「回执」段

    /**
     * 结构化视觉结果（16 B，事件型）：`[kind][flags][count][cls][x100][y100][w100][h100][conf][保留]
     * [frameId u16][tsMs u32]`，多字节大端。
     *
     * 副板经板间 `0xF5` 上报、主板原样转推；**不补发、不重传**，App 用 `frameId + tsMs` 判新旧
     * （`tsMs` 回绕按无符号差值：`(int)(new - old) > 0` 视为更新）。
     */
    const val DAT_VISION = 0x14

    /** `DAT_VISION.cls` → 中文：0 未知 / 1 人 / 2 主人 / 3 人脸 / 4 二维码 / 5 颜色目标 */
    fun visionClsName(cls: Int): String = when (cls) {
        0 -> "未知"
        1 -> "人"
        2 -> "主人"
        3 -> "人脸"
        4 -> "二维码"
        5 -> "颜色目标"
        else -> "未知($cls)"
    }

    // ---- 分区 1：内存 / 统计 ----
    /** 内存与运行状态（低频，默认 1 s） */
    const val DAT_MEM           = 0x10

    // ---- 分区 2：请求与应答 ----
    /**
     * 小车请求 App 发命令：`PAYLOAD=[请求码 u8, 参数 u8]`。
     * 小车**不得**直接发 CMD；所有命令都由 App 单点发出（见协议文档方向规则）。
     */
    const val DAT_REQ   = 0x20

    // ---- DAT_REQ 请求码（→ 映射成一条正常 CMD，由 App 发出）----
    const val REQ_STOP        = 1    // → CMD_STOP（无参数，允许重复）
    const val REQ_RECORD      = 2    // → CMD_RECORD（秒数由 App 策略决定）
    const val REQ_SHIFT_LEFT  = 3    // → CMD_LEFT_SHIFT（0~100）
    const val REQ_SHIFT_RIGHT = 4    // → CMD_RIGHT_SHIFT（0~100）
    const val REQ_PITCH       = 5    // → CMD_PITCH（0~255）
    const val REQ_YAW         = 6    // → CMD_YAW（0~255）
    // 2026-11-28：REQ_FORWARD/BACK/LEFT/RIGHT（7~10）随 0xE1~0xE4 一并废弃；
    // 车端请求这些编号时 requestCmdKind 返回 null，App 不发命令。

    /** 请求码 → 对应的 CMD KIND_TYPE；未知请求码返回 null（App 丢弃，不发命令） */
    fun requestCmdKind(code: Int): Int? = when (code) {
        REQ_STOP        -> CMD_STOP
        REQ_RECORD      -> CMD_RECORD
        REQ_SHIFT_LEFT  -> CMD_LEFT_SHIFT
        REQ_SHIFT_RIGHT -> CMD_RIGHT_SHIFT
        REQ_PITCH       -> CMD_PITCH
        REQ_YAW         -> CMD_YAW
        else            -> null
    }

    /** 该请求码是否允许重复触发（否则 App 在 [DAT_REQ_REPEAT_GUARD_MS] 内只执行第一次） */
    fun requestAllowsRepeat(code: Int): Boolean = code == REQ_STOP

    /** 非重复型请求码的防抖窗口 */
    const val DAT_REQ_REPEAT_GUARD_MS = 1000L

    /** 请求码 → 允许的参数范围（仅文档/调试提示用；真正裁剪在 cmdPayload 里） */
    fun requestParamRange(code: Int): IntRange = when (code) {
        REQ_PITCH, REQ_YAW -> 0..255
        REQ_STOP, REQ_RECORD -> 0..0
        else -> 0..100
    }

    /** 型号字符串固定占用的字节数（ASCII，不足补 0） */
    const val DAT_INFO_MODEL_BYTES = 16

    // ---- 能力位图（DAT_INFO_STORAGE 的 DAT_INFO_CAPABILITY）----
    const val CAP_VOICE   = 1 shl 0   // 支持语音识别/播报
    const val CAP_GIMBAL  = 1 shl 1   // 支持云台
    const val CAP_DISPLAY = 1 shl 2   // 板载屏幕
    const val CAP_US      = 1 shl 3   // 超声波
    const val CAP_CAMERA  = 1 shl 4   // 摄像头
    const val CAP_IMU     = 1 shl 5   // IMU
    const val CAP_MECANUM = 1 shl 6   // 麦轮横移
    const val CAP_IR      = 1 shl 7   // 已废弃：原红外循迹，现保留恒 0（红外改作轮速来源）

    /** DAT_MEM 默认上报周期（固件可配；App 侧只做文档常量，方便对齐） */
    const val DAT_MEM_INTERVAL_MS = 1000

    // ---- DAT 定长定点数（大端；0xFFFF 表示无效）----

    /** DAT_BAT 电压刻度：raw / 100 = 伏特（分辨率 0.01V） */
    const val DAT_BAT_VOLTAGE_SCALE = 100.0

    /** DAT_WHEEL 轮转速刻度：raw / 100 = r/s（分辨率 0.01 r/s） */
    const val DAT_WHEEL_RPS_SCALE = 100.0

    /** DAT 里 u16 无效值：该字段未采样，App 保留上一次的值/显示 — */
    const val DAT_INVALID_U16 = 0xFFFF

    /** int16 的 `0xFFFF` 按有符号读出的值（DAT_WHEEL 用 u16 比较判定无效） */
    const val DAT_INVALID_I16 = -1

    /** DAT 里 u32 无效值（DAT_MEM_UPTIME 等未采样时使用） */
    const val DAT_INVALID_U32 = 0xFFFFFFFFL

    /**
     * 电量换算曲线（**只在 App 侧**）：电压（V）→ 电量百分比（%）。
     *
     * 默认按 2S 锂离子电池组标定（单节 3.00 V 空 ~ 4.20 V 满，整组 6.00~8.40 V），
     * 用单调递增的分段线性插值。**换电池/换电芯/换串数只改这两张表**，固件始终只报电压。
     *
     * - 两端外按 0% / 100% 截断；
     * - 数组必须等长、电压严格递增。
     */
    private val BAT_CURVE_VOLTAGE = doubleArrayOf(
        6.00, 6.40, 6.60, 6.80, 7.00, 7.20, 7.40, 7.60, 7.80, 8.00, 8.20, 8.40
    )

    private val BAT_CURVE_PERCENT = doubleArrayOf(
        0.0, 3.0, 6.0, 12.0, 22.0, 35.0, 50.0, 65.0, 78.0, 88.0, 95.0, 100.0
    )

    /** 电压 → 电量百分比（0~100），分段线性插值；越界截断 */
    fun batteryPercentFromVoltage(volts: Double): Double {
        if (volts <= BAT_CURVE_VOLTAGE.first()) return BAT_CURVE_PERCENT.first()
        if (volts >= BAT_CURVE_VOLTAGE.last()) return BAT_CURVE_PERCENT.last()
        for (i in 1 until BAT_CURVE_VOLTAGE.size) {
            if (volts <= BAT_CURVE_VOLTAGE[i]) {
                val v0 = BAT_CURVE_VOLTAGE[i - 1]
                val v1 = BAT_CURVE_VOLTAGE[i]
                val p0 = BAT_CURVE_PERCENT[i - 1]
                val p1 = BAT_CURVE_PERCENT[i]
                val ratio = (volts - v0) / (v1 - v0)
                return p0 + ratio * (p1 - p0)
            }
        }
        return BAT_CURVE_PERCENT.last()
    }

    /** 轮转速 r/s → 线速度 m/s：v = rps × π × 轮胎直径（直径默认用 App 常量，可用 DAT_INFO 覆盖） */
    fun wheelRpsToMps(rps: Double, diameterM: Double = WHEEL_DIAMETER_M): Double =
        rps * Math.PI * diameterM

    /** 当前 App 协议版本（用于 CMD_SESSION_INIT）：协议 23 用 u8 表示为 23（固件 Protocol.h 同值） */
    const val PROTOCOL_VERSION: Byte = 23

    // ==================== 序列号窗口 ====================

    /** CMD / LOG / DAT 接收方的去重窗口长度（各自独立维护最近 64 条） */
    const val SEQ_WINDOW_MAX = 64

    /** App 侧待确认命令队列上限（仅内存，断连保留） */
    const val PENDING_MAX = 64

    /** 待确认命令的状态：等待 `0x8E` 回执（出队时该状态写入 Command 表，队列只留等待中的条目） */
    const val PENDING_WAITING = 0

    // ==================== 日志等级（数据库用）====================

    const val LOG_LEVEL_DEBUG   = "D"
    const val LOG_LEVEL_ERROR   = "E"
    const val LOG_LEVEL_WARNING = "W"
    const val LOG_LEVEL_INFO    = "I"

    fun logLevelText(level: String): String = when (level.uppercase()) {
        LOG_LEVEL_DEBUG   -> "调试"
        LOG_LEVEL_ERROR   -> "错误"
        LOG_LEVEL_WARNING -> "警告"
        LOG_LEVEL_INFO    -> "信息"
        else              -> "记录"
    }

    // ==================== 数据库 ====================

    const val DB_NAME = "JiangLing.db"

    // ==================== CRC-8/ATM ====================
    // 多项式 0x07，初始值 0x00，无反射，无结果异或
    // 测试向量 "123456789" → 0xF4
    // 协议 21 覆盖范围：HEAD(0xAA) → 最后一个 PAYLOAD 字节（**包含 LEN**），不含 CRC 自身
    // 覆盖长度 = 4 + LEN（HEAD/SEQ/TYPE/LEN + PAYLOAD）

    fun crc8(data: ByteArray, len: Int = data.size): Byte {
        var crc = 0
        for (i in 0 until len) {
            crc = crc xor (data[i].toInt() and 0xFF)
            repeat(8) {
                crc = if (crc and 0x80 != 0) (crc shl 1) xor 0x07 else (crc shl 1)
            }
        }
        return crc.toByte()
    }
}
