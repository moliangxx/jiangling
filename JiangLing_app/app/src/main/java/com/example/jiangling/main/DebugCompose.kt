package com.example.jiangling.main

import androidx.compose.foundation.clickable
import android.os.SystemClock
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowForward
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Card
import androidx.compose.material3.FilledIconButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedCard
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.example.jiangling.data.CarStatus
import com.example.jiangling.data.DeviceInfo
import com.example.jiangling.data.MainViewModel
import androidx.compose.ui.graphics.Color
import com.example.jiangling.data.log.WireLog
import com.example.jiangling.util.M
import com.example.jiangling.util.U

/*
 * ======================================================================
 *  调试页（DebugScreen）——功能聚合页
 * ======================================================================
 *
 *  布局结构（从上到下，整页可滚动）：
 *  ┌─────────────────────────────────────────────┐
 *  │  WiFi 卡片（板子 WiFi 列表 + 主板地址）        │
 *  ├─────────────────────────────────────────────┤
 *  │  发送命令卡片：TYPE(HEX) + 参数(DEC) + 发送按钮   │
 *  ├─────────────────────────────────────────────┤
 *  │  命令查看入口卡片                             │
 *  ├─────────────────────────────────────────────┤
 *  │  收发日志（实时，固定最新 12 条）               │
 *  ├─────────────────────────────────────────────┤
 *  │  入口卡片组：                                │
 *  │    ▶ 详细数据     ▶ 命令记录     ▶ 运行日志  │
 *  └─────────────────────────────────────────────┘
 *
 *  【Compose 这里用到的进阶技巧】
 *
 *  1) verticalScroll(rememberScrollState())
 *     让整页内容可滚动，适合内容可能超过屏幕高度的页面。
 *
 *  2) OutlinedTextField 输入过滤
 *     onValueChange = { typeInput = it.take(6) }
 *     输入框只截断长度，合法性交给 validateTypeInput / validateParamInput，
 *     不合法时 isError=true 标红并且不发出去。
 * ======================================================================
 */

/**
 * 调试页根 Composable。
 *
 * @param viewModel 全局 ViewModel
 * @param onOpenLogs 点"运行日志"入口 → 切到 LOGS
 * @param onOpenCommands 点"命令记录"入口 → 切到 COMMANDS
 * @param onOpenCmdView 点"命令查看"入口 → 切到 CMD_VIEW
 */
@Composable
fun DebugScreen(
    viewModel: MainViewModel,
    onOpenLogs: () -> Unit,
    onOpenCommands: () -> Unit,
    onOpenCmdView: () -> Unit
) {
    val context = LocalContext.current

    // ======== 从 ViewModel 读状态 ========
    // 发送按钮可用性依赖通道状态（WiFi 已连接才允许发）
    val channel by viewModel.commandChannel.collectAsState()
    val wireLines by WireLog.lines.collectAsState()
    val message by viewModel.message.collectAsState()
    val logs by viewModel.logs.collectAsState()
    val commands by viewModel.commands.collectAsState()
    val lastAck by viewModel.lastAck.collectAsState()
    // 连接板块 / 详细数据板块（2026-11-29：原「详细数据页」并入调试页）
    val status by viewModel.status.collectAsState()
    val deviceInfo by viewModel.deviceInfo.collectAsState()
    // 稳定数据（地址 / 设备码 / 连接状态）最后更新时刻，连接板块显示「更新于…」并判陈旧
    val stableAt by viewModel.stableDataUpdatedAt.collectAsState()
    // 点主板 / 副板后弹出的内存详情；点下去的同时已写入运行日志
    var memoryTarget by remember { mutableStateOf<String?>(null) }

    // ======== 本地 UI 状态 ========
    // 这几个状态只在 DebugScreen 内部用，不放 ViewModel
    // 0xD0 = CMD_AUDIO_TEST（分区 1 音频 / 类型 0），参数 1 = 1 kHz 测试音
    var typeInput by remember { mutableStateOf("D0") }
    var paramInput by remember { mutableStateOf("1") }

    // TYPE 十六进制、参数十进制；校验通过才允许发送
    val (parsedKindType, typeError) = validateTypeInput(typeInput)
    val (paramValue, paramError) = validateParamInput(
        paramInput,
        parsedKindType?.let { M.cmdLen(it) }
    )
    val canSend = parsedKindType != null && typeError == null && paramError == null

    // ======== Toast ========
    LaunchedEffect(message) {
        message?.let {
            U.t(context, it)
            viewModel.consumeMessage()
        }
    }

    // ======== 主布局：可滚动 Column ========
    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())  // 整页可滚动
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {

        // ==================== 1. 连接板块（2026-11-29：原「详细数据页」并入，排在 WiFi 之前） ====================
        ConnectionCard(
            status = status,
            stableAt = stableAt,
            onOpenBoard = { target ->
                viewModel.recordMemorySnapshot(target)
                memoryTarget = target
            }
        )

        // ==================== 2. 详细数据板块 ====================
        TelemetryCard(status = status)

        // ==================== 3. WiFi（板子保存的 WiFi + 主板地址，唯一 WiFi 入口） ====================
        WifiProvisionCard(viewModel = viewModel)

        // ==================== 4. 发送命令卡片 ====================
        // 边框内部左上角是「命令」标签，下方仅一行：两个输入框 + 圆形发送按钮
        OutlinedCard(modifier = Modifier.fillMaxWidth()) {
            Column(modifier = Modifier.padding(16.dp)) {

                Text(
                    text = "命令",
                    style = MaterialTheme.typography.titleMedium
                )
                Spacer(Modifier.height(8.dp))

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    OutlinedTextField(
                        value = typeInput,
                        onValueChange = { typeInput = it.take(6) },
                        modifier = Modifier.weight(1f),
                        label = { Text("TYPE（HEX）") },
                        singleLine = true,
                        isError = typeError != null
                    )
                    OutlinedTextField(
                        value = paramInput,
                        onValueChange = { paramInput = it.take(3) },
                        modifier = Modifier.weight(1f),
                        label = { Text("参数（DEC）") },
                        singleLine = true,
                        isError = paramError != null
                    )
                    FilledIconButton(
                        onClick = {
                            val kindType = parsedKindType
                            // LEN 由 TYPE 允许范围 + 实际 PAYLOAD 长度决定，用户不填 LEN
                            if (kindType != null && typeError == null && paramError == null) {
                                viewModel.sendCommand(kindType, paramValue)
                            }
                        },
                        enabled = canSend && channel == MainViewModel.CommandChannel.WIFI,
                        modifier = Modifier.size(48.dp),
                        shape = CircleShape
                    ) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.ArrowForward,
                            contentDescription = "发送"
                        )
                    }
                }
                // 输入不合法就地标红提示（两种错误最多各一行）
                if (typeError != null) {
                    Text(
                        text = typeError,
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.error
                    )
                }
                if (paramError != null) {
                    Text(
                        text = paramError,
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.error
                    )
                }

                // 就地回执：发出后不用再翻「命令记录」才知道板子怎么答的
                lastAck?.let { ack ->
                    Spacer(Modifier.height(6.dp))
                    Text(
                        text = "最近回执：SEQ ${ack.seq} · ${M.cmdName(ack.kindType)} · ${ack.statusText}",
                        style = MaterialTheme.typography.labelSmall,
                        color = when (ack.level) {
                            0 -> Color(0xFF2E7D32)
                            1 -> MaterialTheme.colorScheme.onSurfaceVariant
                            else -> Color(0xFFC62828)
                        }
                    )
                }
            }
        }

        // WiFi 配置卡片（0xC4~0xC7）与配网（0xC8/0xC9/0xCA）均已下线：
        // 2026-11-28 起凭据只由「添加」直接写板子存储，全部收敛到上面的 WiFi 卡片

        // ==================== 5. 命令查看入口 ====================
        EntryCard(
            title = "命令查看",
            subtitle = "协议命令速查（TYPE / DEC）",
            onClick = onOpenCmdView
        )

        // ==================== 6. 收发日志（实时） ====================
        Card(modifier = Modifier.fillMaxWidth()) {
            Column(modifier = Modifier.padding(16.dp)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Text(
                        text = "收发日志（实时）",
                        style = MaterialTheme.typography.titleMedium,
                        modifier = Modifier.weight(1f)
                    )
                    TextButton(onClick = { WireLog.clear() }) { Text("清空") }
                }
                if (wireLines.isEmpty()) {
                    Text(
                        text = "暂无收发记录",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                } else {
                    // 最新在上，固定只显示最新 12 条，完整内容看 Logcat：adb logcat -s JiangLingWire
                    wireLines.asReversed().take(12).forEach { line ->
                        Text(
                            text = line,
                            style = MaterialTheme.typography.bodySmall,
                            fontFamily = FontFamily.Monospace,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis
                        )
                    }
                }
            }
        }

        // ==================== 7. 入口卡片（详细数据已并入上方板块，2026-11-29 移除入口） ====================
        EntryCard(
            title = "命令记录",
            subtitle = "共 ${commands.size} 条命令",
            onClick = onOpenCommands
        )
        EntryCard(
            title = "运行日志",
            subtitle = "共 ${logs.size} 条记录",
            onClick = onOpenLogs
        )
    }

    // 点主板 / 副板后的内存详情（点击那一刻已把快照写入运行日志，这里只做展示）
    memoryTarget?.let { target ->
        MemoryDialog(
            target = target,
            status = status,
            deviceInfo = deviceInfo,
            onDismiss = { memoryTarget = null }
        )
    }
}

// ======================================================================
//  调试页内部子 Composable
// ======================================================================

/**
 * 连接板块（2026-11-29）：主板 / 副板的连接状态与设备码、地址。
 *
 * 点任意一行 = 查看该板内存，并把当前快照写入运行日志（[MainViewModel.recordMemorySnapshot]）。
 */
@Composable
private fun ConnectionCard(
    status: CarStatus,
    stableAt: Long,
    onOpenBoard: (String) -> Unit
) {
    // 稳定数据只在变化时推，必须显示更新时刻，否则用户会把旧值当实时（数据.md §3.6）
    val stableAgeMs = SystemClock.elapsedRealtime() - stableAt
    val stableText = when {
        stableAt == 0L -> "尚未收到"
        stableAgeMs > 90_000L -> "${stableAgeMs / 60_000} 分钟前（陈旧）"
        stableAgeMs > 3_000L -> "${stableAgeMs / 1_000} 秒前"
        else -> "刚刚"
    }
    Card(modifier = Modifier.fillMaxWidth()) {
        Column(modifier = Modifier.padding(16.dp)) {
            Text(text = "连接", style = MaterialTheme.typography.titleMedium)
            Spacer(Modifier.height(8.dp))

            BoardRow(
                role = "主板",
                state = if (status.connected) "已连接" else "未连接",
                detail = "设备码：${status.deviceId ?: "—"}",
                onClick = { onOpenBoard("主板") }
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 6.dp))

            // 副板在线判据：视频端点已上报，或已收到副板内存心跳（0x8A）
            val peerState = when {
                status.videoEndpointAvailable == true || status.peerHeapFreeKb != null -> "在线"
                status.videoEndpointAvailable == false -> "离线"
                else -> "未知"
            }
            val peerDetail = when {
                status.videoIp == null -> "设备码/地址：—"
                status.videoPort != null -> "地址：${status.videoIp}:${status.videoPort}"
                else -> "地址：${status.videoIp}"
            }
            BoardRow(
                role = "副板",
                state = peerState,
                detail = peerDetail,
                onClick = { onOpenBoard("副板") }
            )

            Spacer(Modifier.height(6.dp))
            Text(
                text = "稳定数据更新：$stableText",
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
            Text(
                text = "点击主板 / 副板查看内存，并把快照写入运行日志",
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
    }
}

/** 连接板块的一行：角色 + 状态 + 设备码/地址，整行可点 */
@Composable
private fun BoardRow(role: String, state: String, detail: String, onClick: () -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(10.dp))
            .clickable(onClick = onClick)
            .padding(vertical = 8.dp, horizontal = 4.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Column(modifier = Modifier.weight(1f)) {
            Text(text = role, style = MaterialTheme.typography.titleSmall)
            Text(
                text = "状态：$state",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
            Text(
                text = detail,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis
            )
        }
        Text(
            text = "内存 ›",
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.primary
        )
    }
}

/** 详细数据板块：电量 / 电压 / 速度 / 转速 / 前方障碍距离（全部为 DAT 原始量换算） */
@Composable
private fun TelemetryCard(status: CarStatus) {
    Card(modifier = Modifier.fillMaxWidth()) {
        Column(modifier = Modifier.padding(16.dp)) {
            Text(text = "详细数据", style = MaterialTheme.typography.titleMedium)
            Spacer(Modifier.height(8.dp))
            DebugMetricRow(
                "电量",
                if (status.batteryVoltage > 0.0) "%.1f%%".format(status.battery) else "—"
            )
            DebugMetricRow(
                "电压",
                if (status.batteryVoltage > 0.0) "%.2f V".format(status.batteryVoltage) else "—"
            )
            DebugMetricRow("速度", "%.2f m/s".format(status.speed))
            DebugMetricRow("转速", "%.2f r/s".format(status.wheelLeftRps))
            // 固件 ULTRASONIC_ENABLE=0 时不发 0x81，保持 null → 显示「—」，不拿 0 冒充
            DebugMetricRow(
                "前方障碍距离",
                status.obstacleDistance?.let { "$it cm" } ?: "—"
            )
        }
    }
}

/** 一行「标签 + 数值」（调试页内部用，与详细数据页原样式一致） */
@Composable
private fun DebugMetricRow(label: String, value: String) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .padding(vertical = 4.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Text(
            text = label,
            modifier = Modifier.weight(1f),
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant
        )
        Text(text = value, style = MaterialTheme.typography.bodyLarge)
    }
}

/**
 * 主板 / 副板内存详情弹窗。
 *
 * 数据源：主板 `0x90 DAT_MEM`；副板 `0x92 DAT_SUB_INFO` + `0x8A DAT_PEER_INFO`。
 * 缺项一律显示「—」，不用 0 冒充（`0xFFFF` 无效值已在解析层被丢弃）。
 */
@Composable
private fun MemoryDialog(
    target: String,
    status: CarStatus,
    deviceInfo: DeviceInfo?,
    onDismiss: () -> Unit
) {
    val rows: List<Pair<String, String>> = if (target == "主板") {
        listOf(
            "内部 RAM 剩余" to (status.ramFreeKb?.let { "$it KB" } ?: "—"),
            "内部 RAM 最低" to (status.ramMinKb?.let { "$it KB" } ?: "—"),
            "PSRAM 剩余" to (status.psramFreeKb?.let { "$it KB" } ?: "—"),
            "PSRAM 最低" to (status.psramMinKb?.let { "$it KB" } ?: "—"),
            "运行时长" to (status.uptimeSeconds?.let { "$it s" } ?: "—"),
            "日志队列" to (status.logQueue?.toString() ?: "—"),
            "DAT 队列" to (status.datQueue?.toString() ?: "—"),
            "日志丢弃累计" to (status.logDropped?.toString() ?: "—")
        )
    } else {
        listOf(
            "型号" to (deviceInfo?.subModel?.takeIf { it.isNotBlank() } ?: "—"),
            "Flash" to (deviceInfo?.subFlashMb?.let { "$it MB" } ?: "—"),
            "PSRAM" to (deviceInfo?.subPsramMb?.let { "$it MB" } ?: "—"),
            "剩余堆" to (
                if (status.peerHeapFreeKb != null && status.peerHeapTotalKb != null) {
                    "${status.peerHeapFreeKb}/${status.peerHeapTotalKb} KB"
                } else {
                    "—"
                }
                ),
            "PSRAM 剩余" to (status.peerPsramFreeKb?.let { "$it KB" } ?: "—"),
            "视频地址" to (status.videoStreamUrl ?: "—")
        )
    }
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("$target 内存信息") },
        text = {
            Column {
                rows.forEach { (label, value) -> DebugMetricRow(label, value) }
                Spacer(Modifier.height(4.dp))
                Text(
                    text = "快照已写入运行日志（等级 I）",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
        },
        confirmButton = {
            TextButton(onClick = onDismiss) { Text("关闭") }
        }
    )
}

/**
 * 通用入口卡片：左边标题+描述，右边一个"›"箭头。
 * 点击整块触发 onClick。
 */
@Composable
private fun EntryCard(title: String, subtitle: String, onClick: () -> Unit) {
    Card(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onClick)   // 整块可点
    ) {
        Row(
            modifier = Modifier.padding(16.dp),
            verticalAlignment = Alignment.CenterVertically
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(text = title, style = MaterialTheme.typography.titleMedium)
                Text(
                    text = subtitle,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            Text(
                text = "›",
                style = MaterialTheme.typography.titleLarge,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
    }
}

// ======================================================================
//  手动命令输入校验（校验通过才允许发送）
// ======================================================================

/**
 * 解析 TYPE 输入，返回 (KIND_TYPE, 错误提示)。
 *
 * - 接受 `D0` / `0xD0` 两种写法，忽略大小写与 `0x` 前缀；
 * - TYPE 三段布局：KIND(bit7-6) + 分区(bit5-4) + 类型(bit3-0)，
 *   调试页只允许发送 **CMD**（`0xC0~0xFF`），取低 6 bit 作为 KIND_TYPE；
 * - `0x00~0xBF` 属于 CMD_EXT / LOG / DAT，不是 CMD，拒绝发送；
 * - 未登记在协议 21 长度范围表（[M.payloadLenRange]）内的 CMD TYPE 拒绝发送；
 * - `0xC5/0xC6` 是变长凭据命令，本卡片无法表达，提示改用下方 WiFi 配置卡片；
 * - 超出 `0xFF` 报错。
 */
private fun validateTypeInput(raw: String): Pair<Int?, String?> {
    val text = raw.trim()
    if (text.isEmpty()) return null to "请输入 TYPE"
    val value = text.removePrefix("0x").removePrefix("0X").trim().toIntOrNull(16)
        ?: return null to "请输入十六进制，如 D0"
    if (value > 0xFF) return null to "TYPE 超出 0xFF"
    if (value in 0xC0..0xFF) {
        val kindType = value and 0x3F
        if (M.cmdLenRange(kindType) == null) return null to "该 TYPE 不是已登记的 CMD（0xC0~0xFF）"
        if (M.cmdLen(kindType) < 0) return null to "变长凭据命令请用下方 WiFi 配置卡片发送"
        return kindType to null
    }
    return null to "该 TYPE 不是已登记的 CMD（0xC0~0xFF）"
}

/**
 * 解析参数输入：只允许十进制 0~255 的整数。
 * 长度为 0 的命令（CMD_STOP / CMD_REQ_RECORD / CMD_REQ_INFO / CMD_WIFI_STATUS）参数不参与组装，留空也合法；
 * 其余命令按 [M.cmdLen] 取唯一的 PAYLOAD 长度，参数固定 1 字节。
 */
private fun validateParamInput(raw: String, expectedLen: Int?): Pair<Int, String?> {
    val text = raw.trim()
    if (text.isEmpty()) {
        return if (expectedLen == 0) 0 to null else 0 to "请输入参数（0~255）"
    }
    val value = text.toIntOrNull() ?: return 0 to "参数必须是十进制整数"
    if (value !in 0..255) return 0 to "参数超出 0~255"
    return value to null
}
