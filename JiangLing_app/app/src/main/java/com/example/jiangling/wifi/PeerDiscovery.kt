package com.example.jiangling.wifi

import com.example.jiangling.data.log.WireLog
import com.example.jiangling.util.M
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetSocketAddress
import java.net.SocketTimeoutException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch

/**
 * ======================================================================
 *  PeerDiscovery —— 副板视频端点发现（UDP 8083）
 * ======================================================================
 *
 *  【要解决的问题】主板 0x88(DAT_VIDEO_ENDPOINT) 依赖板间 UART，而板间串口当前
 *  编译期关闭（PEER_LINK_ENABLE=0），所以 0x88 恒为 state=0、地址全 0，
 *  App 拿不到副板地址。副板本来就在同一 WiFi 上跑 HTTP :81，让它自己广播即可，
 *  不需要开 GPIO19/20、不需要改主板固件、不影响 USB 烧录与日志。
 *
 *  【报文】固定 19 B，与 `JiangLing_vedio_idf/src/wifi_sta.c` 的 discovery_tick() 一致：
 *    offset 0  3B  magic "JLV"
 *    offset 3  1B  version = 1
 *    offset 4  1B  flags（bit0 摄像头就绪，bit1 HTTP 已监听）
 *    offset 5  2B  port（u16 大端）
 *    offset 7  4B  ipv4（网络序）
 *    offset 11 6B  STA MAC（多设备去重键）
 *    offset 17 1B  seq（仅用于观察丢包）
 *    offset 18 1B  crc8（覆盖 0..17，poly 0x07、init 0）
 *
 *  【选路】以 MAC 为键缓存所有候选；同网段内取**最新一包**的那台。
 *  0x88 一旦给出 state=1，[com.example.jiangling.data.DeviceDataCenter] 会优先采用 0x88，
 *  本类写入的端点只做兜底。6 s 没再收到即过期（3 个广播周期）。
 *
 *  【线程】接收循环跑在 [Dispatchers.IO]，回调也在该线程；调用方只写 StateFlow，无需切主线程。
 */
class PeerDiscovery(
    private val scope: CoroutineScope,
    private val onEndpoint: (ip: String, port: Int, mac: String, count: Int) -> Unit,
    private val onLost: () -> Unit
) {

    private data class Entry(val ip: String, val port: Int, val seenAt: Long)

    private var job: Job? = null

    /** MAC → 最近一次广播内容 */
    private val entries = HashMap<String, Entry>()

    /** 当前已上报给数据层的 MAC */
    private var selectedMac: String? = null
    private var lastEmitAt = 0L

    /** 开始监听（重复调用无副作用） */
    fun start() {
        if (job?.isActive == true) return
        job = scope.launch(Dispatchers.IO) { runLoop() }
    }

    fun stop() {
        job?.cancel()
        job = null
        entries.clear()
        selectedMac = null
    }

    private suspend fun runLoop() {
        var sourceIp: String? = null

        while (scope.isActive) {
            val socket = try {
                DatagramSocket(null).apply {
                    // 绑通配地址才能收到广播；端口复用避免上一轮 socket 未释放导致绑不上
                    reuseAddress = true
                    bind(InetSocketAddress(PORT))
                    soTimeout = SOCKET_TIMEOUT_MS
                }
            } catch (_: Exception) {
                delay(REBIND_DELAY_MS)
                continue
            }

            val buffer = ByteArray(MAX_DATAGRAM_BYTES)
            socket.use { s ->
                while (scope.isActive) {
                    val packet = DatagramPacket(buffer, buffer.size)
                    try {
                        s.receive(packet)
                    } catch (_: SocketTimeoutException) {
                        // 超时只为定期做一次过期清理，不是链路判定
                        sweep()
                        continue
                    } catch (_: Exception) {
                        break
                    }
                    if (packet.length > 0) {
                        sourceIp = packet.address?.hostAddress
                        handle(buffer, packet.length, sourceIp)
                    }
                    sweep()
                }
            }
            delay(REBIND_DELAY_MS)
        }
    }

    /** 校验并缓存一包；校验不过直接丢（广播是周期重发的，不需要重传逻辑） */
    private fun handle(buf: ByteArray, length: Int, sourceIp: String?) {
        if (length < PACKET_LEN) return
        if (buf[0] != MAGIC_0 || buf[1] != MAGIC_1 || buf[2] != MAGIC_2) return
        if ((buf[3].toInt() and 0xFF) != VERSION) return
        if (M.crc8(buf, CRC_COVER) != buf[CRC_INDEX]) return

        val ip = "${buf[7].toInt() and 0xFF}.${buf[8].toInt() and 0xFF}." +
            "${buf[9].toInt() and 0xFF}.${buf[10].toInt() and 0xFF}"
        if (ip == "0.0.0.0") return
        // 来源校验：自称的地址必须就是发包方地址，防止串网/伪造把 App 指到别处
        if (sourceIp != null && ip != sourceIp) return

        val port = ((buf[5].toInt() and 0xFF) shl 8) or (buf[6].toInt() and 0xFF)
        if (port <= 0) return

        val mac = (11..16).joinToString(":") { "%02x".format(buf[it].toInt() and 0xFF) }
        entries[mac] = Entry(ip, port, System.currentTimeMillis())
        chooseAndEmit()
    }

    /** 选出最近一包并上报；同一 MAC 2 s 内不重复上报，避免每 2 s 重建一次连接 */
    private fun chooseAndEmit() {
        val newest = entries.maxByOrNull { it.value.seenAt } ?: return
        val mac = newest.key
        val entry = newest.value
        val now = System.currentTimeMillis()
        if (mac == selectedMac && now - lastEmitAt < DEDUPE_MS) return

        selectedMac = mac
        lastEmitAt = now
        WireLog.log(
            "PEER DISC 收到 ${entry.ip}:${entry.port} mac=$mac 候选=${entries.size}"
        )
        onEndpoint(entry.ip, entry.port, mac, entries.size)
    }

    /** 6 s 没再收到该 MAC 即过期；过期的是当前选中的那台才通知数据层清空 */
    private fun sweep() {
        val now = System.currentTimeMillis()
        val before = entries.size
        entries.entries.removeAll { now - it.value.seenAt >= EXPIRE_MS }
        if (entries.size == before) return

        val selected = selectedMac
        if (selected != null && !entries.containsKey(selected)) {
            selectedMac = null
            lastEmitAt = 0
            WireLog.log("PEER DISC 过期：副板广播已停止 ${EXPIRE_MS}ms，清空 UDP 端点")
            onLost()
        }
        if (entries.isNotEmpty()) chooseAndEmit()
    }

    private companion object {
        /** 与副板 sendDiscovery() 完全一致 */
        private const val PACKET_LEN = 19
        private const val VERSION = 1
        private const val CRC_COVER = 18   // 覆盖 offset 0..17
        private const val CRC_INDEX = 18

        private val MAGIC_0 = 'J'.code.toByte()
        private val MAGIC_1 = 'L'.code.toByte()
        private val MAGIC_2 = 'V'.code.toByte()

        private const val MAX_DATAGRAM_BYTES = 512
        private const val SOCKET_TIMEOUT_MS = 2_000
        private const val DEDUPE_MS = 2_000L
        private const val EXPIRE_MS = 6_000L
        private const val REBIND_DELAY_MS = 3_000L

        private const val PORT = 8083
    }
}
