package com.example.jiangling.main.debug

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Card
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.unit.dp
import android.os.SystemClock
import android.widget.Toast
import com.example.jiangling.data.MainViewModel
import com.example.jiangling.data.VisionResult
import com.example.jiangling.util.M

/**
 * 详细数据页：从调试页进入，展示链路信息 + DAT 帧遥测（电量/电压/轮转速/线速度）。
 *
 * 【Compose 笔记：页面结构】
 * - 一进入页面就是「Column → 顶部返回栏 + Card」的纵向结构；
 * - 每一个 @Composable 都只负责一小块 UI，像积木一样组合起来；
 * - 想加一行数据：复制一个 MetricRow(...) + HorizontalDivider(...) 即可。
 */
@Composable
fun DetailCompose(viewModel: MainViewModel) {
    // 订阅合并后的小车状态（链路字段 + DAT 遥测），值变化时本函数自动重组
    val status by viewModel.status.collectAsState()
    // DAT_INFO 静态信息（型号 / Flash / PSRAM / 副板信息）；未收到时为 null
    val deviceInfo by viewModel.deviceInfo.collectAsState()
    // 稳定数据（地址 / 设备码 / 连接状态）最后更新时刻
    val stableAt by viewModel.stableDataUpdatedAt.collectAsState()

    // 副板地址：有端口就拼 ip:port，缺 IP 显示「—」
    val peerIp = status.videoIp
    val peerPort = status.videoPort
    val peerAddr = when {
        peerIp == null -> "—"
        peerPort != null -> "$peerIp:$peerPort"
        else -> peerIp
    }

    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        // 顶部返回/标题已统一由共享 TopBar 承担，这里不再重复
        // ---------------- 连接 ----------------
        Section(title = "连接") {
            MetricRow(
                label = "主控连接",
                value = if (status.connected) "已连接" else "未连接"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "副板连接",
                value = if (status.videoEndpointAvailable == true ||
                    status.peerHeapFreeKb != null
                ) "在线" else "离线/未知"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(label = "主板地址", value = status.boardIp ?: status.wifiIp ?: "—")
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            // 小智三件套：Device-Id(0x8B) / Client-Id(0x8C) / 激活码(0x8D)，都可一键复制
            CopyableRow(
                label = "设备码",
                value = status.deviceId,
                emptyText = "—",
                copiedText = "设备码已复制"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            CopyableRow(
                label = "Client-Id",
                value = status.clientId,
                emptyText = "—",
                copiedText = "Client-Id 已复制"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            CopyableRow(
                label = "激活码",
                value = status.aiActivationCode,
                emptyText = "待联网获取",
                copiedText = "激活码已复制"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            // DAT_VIDEO_ENDPOINT(0x88) 或副板 UDP 8083 广播：副板地址，App 直连取流
            MetricRow(label = "副板地址", value = peerAddr)
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "副板视频",
                value = when {
                    status.videoEndpointAvailable == true &&
                        peerIp != null && peerPort != null ->
                        "http://$peerIp:$peerPort/stream" +
                            (status.videoEndpointSource?.let { "（$it）" } ?: "")
                    status.videoEndpointAvailable == false -> "不可用（副板离线）"
                    else -> "未发现副板（等 0x88 / UDP 8083）"
                }
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            // 稳定数据（地址 / 设备码 / 连接状态）只在变化时推，必须显示更新时刻，
            // 否则用户会把旧值当实时（数据.md §3.6）。
            val stableAgeMs = SystemClock.elapsedRealtime() - stableAt
            MetricRow(
                label = "稳定数据更新",
                value = when {
                    stableAt == 0L -> "尚未收到"
                    stableAgeMs > 90_000L -> "${stableAgeMs / 60_000} 分钟前（陈旧）"
                    stableAgeMs > 3_000L -> "${stableAgeMs / 1_000} 秒前"
                    else -> "刚刚"
                }
            )
        }

        // ---------------- 主板 ----------------
        Section(title = "主板") {
            MetricRow(
                label = "型号",
                value = deviceInfo?.model?.takeIf { it.isNotBlank() } ?: "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "Flash",
                value = deviceInfo?.flashMb?.let { "$it MB" } ?: "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            // psramKb 是 KB，显示时换算成 MB（保留 1 位小数）
            MetricRow(
                label = "PSRAM",
                value = deviceInfo?.psramKb?.let { "%.1f MB".format(it / 1024.0) } ?: "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "内部 RAM 剩余",
                value = status.ramFreeKb?.let { "$it KB" } ?: "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "PSRAM 剩余",
                value = status.psramFreeKb?.let { "$it KB" } ?: "—"
            )
        }

        // ---------------- 副板 ----------------
        Section(title = "副板") {
            MetricRow(
                label = "型号",
                value = deviceInfo?.subModel?.takeIf { it.isNotBlank() } ?: "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "Flash",
                value = deviceInfo?.subFlashMb?.let { "$it MB" } ?: "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "PSRAM",
                value = deviceInfo?.subPsramMb?.let { "$it MB" } ?: "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            // DAT_PEER_INFO(0x8A)：副板未就绪时不发帧 → 显示「—」
            MetricRow(
                label = "剩余堆",
                value = if (status.peerHeapFreeKb != null && status.peerHeapTotalKb != null) {
                    "${status.peerHeapFreeKb}/${status.peerHeapTotalKb} KB"
                } else "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "剩余 PSRAM",
                value = status.peerPsramFreeKb?.let { "$it KB" } ?: "—"
            )
        }

        // ---------------- 运行数据 ----------------
        Section(title = "运行数据") {
            MetricRow(
                label = "电量",
                value = if (status.batteryVoltage > 0.0) "%.1f%%".format(status.battery) else "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "电压",
                value = if (status.batteryVoltage > 0.0) "%.2f V".format(status.batteryVoltage) else "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "转速",
                value = "%.2f r/s".format(status.wheelLeftRps)
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(label = "速度", value = "%.2f m/s".format(status.speed))
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            // 当前固件 ULTRASONIC_ENABLE=0：DAT_US(0x81) 不发帧，保持 null → 显示「未接入」
            MetricRow(
                label = "前方障碍",
                value = status.obstacleDistance?.let { "$it cm" } ?: "未接入（ULTRASONIC_ENABLE=0）"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "云台水平角度",
                value = status.gimbalPanDeg?.let { "$it°" } ?: "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(
                label = "云台俯仰角度",
                value = status.gimbalTiltDeg?.let { "$it°" } ?: "—"
            )
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            MetricRow(label = "运行状态", value = status.runStatus)
        }

        Spacer(Modifier.height(4.dp))
        // DAT_VISION(0x94)：结构化视觉结果，只读展示
        VisionCard(vision = status.vision)
        Spacer(Modifier.height(4.dp))
        Text(
            text = "电量由小车上报的电压经 App 曲线换算（小车只交原始电压）；线速度由单路轮速按 v = r/s × π × 0.068m 换算。",
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant
        )
    }
}

/**
 * 一个带标题的圆角卡片板块：标题 + 分隔线 + 内容行（复用 [MetricRow] / [CopyableRow]）。
 */
@Composable
private fun Section(title: String, content: @Composable ColumnScope.() -> Unit) {
    Card(modifier = Modifier.fillMaxWidth()) {
        Column(modifier = Modifier.padding(16.dp)) {
            Text(text = title, style = MaterialTheme.typography.titleSmall)
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            content()
        }
    }
}

/**
 * 视觉识别（DAT_VISION 0x94）：类别 / 数量 / 置信度 / 时间戳 / 是否检出目标。
 *
 * 未收到过 0x94 时只显示「暂无识别结果」，**不拿 0 冒充**"识别到 0 个目标"。
 * 时间戳是**设备侧** `tsMs`（副板 `millis()` 低 32 位），不是手机时间，所以直接显示原始毫秒值。
 */
@Composable
private fun VisionCard(vision: VisionResult?, modifier: Modifier = Modifier) {
    Card(modifier = modifier.fillMaxWidth()) {
        Column(modifier = Modifier.padding(16.dp)) {
            Text(text = "视觉识别", style = MaterialTheme.typography.titleSmall)
            HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
            if (vision == null) {
                MetricRow(label = "识别结果", value = "暂无识别结果")
            } else {
                MetricRow(label = "类别", value = M.visionClsName(vision.cls))
                HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
                MetricRow(label = "数量", value = "${vision.count} 个")
                HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
                MetricRow(label = "置信度", value = "${vision.conf}%")
                HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
                MetricRow(label = "时间戳", value = "设备时钟 ${vision.tsMs} ms")
                HorizontalDivider(modifier = Modifier.padding(vertical = 10.dp))
                MetricRow(
                    label = "是否检出",
                    value = if (vision.detected) "已检出目标" else "未检出目标"
                )
            }
        }
    }
}

/**
 * 一行“标签 + 数值”。
 * - label 用 weight(1f) 占满左侧剩余空间，数值自然被推到最右边；
 * - 想改对齐方式：把 weight 放到 value 上，会让标签靠左、数值紧跟其后。
 */
/**
 * 一行「标签 + 可复制数值」。
 *
 * 复制的就是屏幕上显示的字符串（小写冒号 MAC / UUID / 激活码），
 * 保证「显示一种、复制另一种」不会发生；没有值时只显示占位文案，不出现复制按钮。
 */
@Composable
private fun CopyableRow(
    label: String,
    value: String?,
    emptyText: String,
    copiedText: String
) {
    val clipboard = LocalClipboardManager.current
    val context = LocalContext.current
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Column(modifier = Modifier.weight(1f)) {
            Text(
                text = label,
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
            Text(text = value ?: emptyText, style = MaterialTheme.typography.bodyLarge)
        }
        if (value != null) {
            TextButton(onClick = {
                clipboard.setText(AnnotatedString(value))
                Toast.makeText(context, copiedText, Toast.LENGTH_SHORT).show()
            }) {
                Text("复制")
            }
        }
    }
}

@Composable
private fun MetricRow(label: String, value: String) {
    Row(
        modifier = Modifier.fillMaxWidth(),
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
