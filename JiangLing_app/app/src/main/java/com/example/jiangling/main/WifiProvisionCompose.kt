package com.example.jiangling.main

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.ui.unit.dp
import com.example.jiangling.data.MainViewModel
import com.example.jiangling.util.M
import kotlinx.coroutines.delay

/**
 * ======================================================================
 *  WifiProvisionCard —— 板子 WiFi（唯一 WiFi 入口）
 * ======================================================================
 *
 *  【2026-11-28 配网已整组废弃】
 *  固件侧不再执行 `0xC4`（WiFi 模式）/ `0xC5`（STA 凭据）/ `0xC6`（AP 凭据）/
 *  `0xC8`（提交初始化）/ `0xC9`（查询初始化状态）；`0xCA`（清数据重启）固件保留但 App 无入口。
 *  App 侧对应的「手填 SSID/密码 → 保存并下发 / 重下发 / 开 AP 换网 / 清凭据重启」
 *  整套界面与状态机一并删除，本卡片不再有档位、输入框与下发按钮。
 *
 *  【凭据只由「添加」命令写板子】
 *  添加（`0xCF`）直接把 `[ssidLen][SSID][密码]` 写进板子存储，不经过任何配网状态机；
 *  查看（`0xCE`）逐条读回 `0x96`，删除（`0xD5`）按槽号删。
 *  板子存储里**槽 0 是出厂默认网络 `jianglingApp`，不可删除**（App 先禁用按钮，板子也会回 result=2）。
 *  密码只下发、不回传：App 不缓存任何凭据。
 *
 *  【联网拓扑（不变）】
 *  手机开热点 `jianglingApp`，板子上电直接用槽 0 的默认凭据连入，App 也连在同一热点；
 *  双方同网段走唯一 TCP 8080 长连接（UDP 8081 为历史入口，当前 App 不使用）。
 *  主板地址由板子向 UDP 8082 广播 V21 `0x87` 自动发现（App 只监听），
 *  10 s 收不到才退到「手动填 IP」；**不是固定 192.168.4.1**。
 */
@Composable
fun WifiProvisionCard(viewModel: MainViewModel) {
    val status by viewModel.status.collectAsState()
    val boardIp by viewModel.boardIp.collectAsState()

    Card(modifier = Modifier.fillMaxWidth()) {
        Column(modifier = Modifier.padding(16.dp)) {
            Text(text = "WiFi", style = MaterialTheme.typography.titleMedium)
            Spacer(Modifier.height(8.dp))

            // 板子当前 WiFi 状态（一行）
            val stateText = when (status.wifiState) {
                null -> "未查询"
                0 -> "未连"
                1 -> "已连"
                2 -> "有外网"
                else -> "未知(${status.wifiState})"
            }
            Text(
                text = "板子：$stateText · IP ${status.wifiIp ?: "—"} · " +
                    "RSSI ${status.wifiRssi?.let { "$it dBm" } ?: "—"}",
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )

            // ---- 板子保存的 WiFi：查看 / 添加 / 删除（默认那条不可删）----
            SavedWifiSection(viewModel = viewModel, connected = status.connected)

            // ---- 主板地址：广播自动发现，10 s 没收到就允许手填 ----
            BoardAddressRow(viewModel = viewModel, boardIp = boardIp)
        }
    }
}

/**
 * 板子保存的 WiFi（2026-11-28）：查看 / 添加 / 删除三个命令的入口。
 *
 * 板子最多存 10 条，槽 0 是出厂默认 `jianglingApp`，**不可删除**（按钮禁用，板子也会回 result=2）。
 * 添加（`0xCF`）只写板子存储、不立即换网；掉线后板子会按「扫描匹配 → 槽 0 优先」的顺序自己试连。
 * 密码只下发、不回传（板子只回 SSID 与标志位）。
 */
@Composable
private fun SavedWifiSection(viewModel: MainViewModel, connected: Boolean) {
    val savedWifi by viewModel.wifiList.collectAsState()
    val reply by viewModel.cmdReply.collectAsState()

    var showAdd by remember { mutableStateOf(false) }
    var ssidInput by rememberSaveable { mutableStateOf("") }
    var passwordInput by rememberSaveable { mutableStateOf("") }
    var passwordVisible by remember { mutableStateOf(false) }

    Spacer(Modifier.height(12.dp))
    Row(verticalAlignment = Alignment.CenterVertically) {
        Text(text = "板子保存的 WiFi", style = MaterialTheme.typography.titleSmall)
        Spacer(Modifier.weight(1f))
        TextButton(
            onClick = { viewModel.requestWifiList() },
            enabled = connected
        ) { Text("查看") }
        TextButton(
            onClick = { showAdd = !showAdd },
            enabled = connected
        ) { Text(if (showAdd) "收起" else "添加") }
    }

    if (savedWifi.isEmpty()) {
        Text(
            text = "未查看 / 暂无记录：点「查看」读取板子存储（板子最多存 10 条）",
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant
        )
    } else {
        savedWifi.forEach { item ->
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text(text = item.ssid, style = MaterialTheme.typography.bodyMedium)
                if (item.isDefault) {
                    Spacer(Modifier.width(6.dp))
                    Text(
                        text = "默认",
                        style = MaterialTheme.typography.labelSmall,
                        color = Color(0xFF2E7D32)
                    )
                }
                if (item.connected) {
                    Spacer(Modifier.width(6.dp))
                    Text(
                        text = "已连",
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.primary
                    )
                }
                Spacer(Modifier.weight(1f))
                TextButton(
                    onClick = { viewModel.deleteSavedWifi(item.index) },
                    // 默认那条不可删：App 先禁掉，板子也会回 result=2（未执行）
                    enabled = connected && !item.isDefault
                ) { Text("删除") }
            }
        }
    }

    if (showAdd) {
        OutlinedTextField(
            value = ssidInput,
            onValueChange = { ssidInput = it.take(32) },
            modifier = Modifier.fillMaxWidth(),
            label = { Text("SSID") },
            singleLine = true,
            enabled = connected
        )
        Spacer(Modifier.height(6.dp))
        OutlinedTextField(
            value = passwordInput,
            onValueChange = { passwordInput = it.take(63) },
            modifier = Modifier.fillMaxWidth(),
            label = { Text("密码") },
            singleLine = true,
            enabled = connected,
            visualTransformation =
                if (passwordVisible) VisualTransformation.None
                else PasswordVisualTransformation()
        )
        Row(verticalAlignment = Alignment.CenterVertically) {
            Text(
                text = "显示密码",
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
            Spacer(Modifier.weight(1f))
            Switch(
                checked = passwordVisible,
                onCheckedChange = { passwordVisible = it }
            )
        }
        Button(
            onClick = {
                if (viewModel.addSavedWifi(ssidInput.trim(), passwordInput)) {
                    ssidInput = ""
                    passwordInput = ""
                    showAdd = false
                }
            },
            enabled = connected && ssidInput.trim().isNotEmpty(),
            modifier = Modifier.fillMaxWidth()
        ) { Text("保存到板子") }
    }

    // 简单回复只给结果码（0 失败 / 1 成功 / 2 未执行），具体原因看日志
    reply?.let {
        Text(
            text = "上次 WiFi 操作：${M.cmdResultName(it.result)}（seq=${it.seq}）",
            style = MaterialTheme.typography.labelSmall,
            color = if (it.ok) Color(0xFF2E7D32) else MaterialTheme.colorScheme.error
        )
    }
}

/**
 * 主板地址行：显示当前建链目标，并在「10 秒没收到广播」时放出「手动填 IP」入口。
 *
 * 地址优先来自板子的 UDP 8082 广播（V21 `0x87`），其次 TCP 上收到的 `0x87`，
 * 最后才是手填。手填值持久化，有广播后自动让位。
 */
@Composable
private fun BoardAddressRow(
    viewModel: MainViewModel,
    boardIp: String?
) {
    val manual by viewModel.manualBoardIp.collectAsState()
    var waited by remember { mutableStateOf(false) }
    var editing by remember { mutableStateOf(false) }
    var input by rememberSaveable { mutableStateOf("") }

    // 有地址就不等；没地址等 MANUAL_IP_REVEAL_MS 才把入口露出来，避免一进来就催手填
    LaunchedEffect(boardIp) {
        if (boardIp == null) {
            waited = false
            delay(MANUAL_IP_REVEAL_MS)
            waited = true
        } else {
            waited = false
        }
    }

    Spacer(Modifier.height(6.dp))
    Text(
        text = "主板：${boardIp ?: "未发现"}" +
            if (manual != null && boardIp == manual) " · 手动" else "",
        style = MaterialTheme.typography.labelSmall,
        color = MaterialTheme.colorScheme.onSurfaceVariant
    )

    if (boardIp != null || waited) {
        TextButton(onClick = {
            input = manual.orEmpty()
            editing = true
        }) { Text("手动填 IP") }
    }

    if (editing) {
        AlertDialog(
            onDismissRequest = { editing = false },
            title = { Text("主板 IP") },
            text = {
                OutlinedTextField(
                    value = input,
                    onValueChange = { input = it.trim().take(15) },
                    modifier = Modifier.fillMaxWidth(),
                    label = { Text("IP") },
                    singleLine = true
                )
            },
            confirmButton = {
                TextButton(onClick = {
                    if (viewModel.setManualBoardIp(input)) editing = false
                }) { Text("保存") }
            },
            dismissButton = {
                Row {
                    TextButton(onClick = {
                        viewModel.setManualBoardIp("")
                        editing = false
                    }) { Text("清除") }
                    TextButton(onClick = { editing = false }) { Text("取消") }
                }
            }
        )
    }
}

/** 「手动填 IP」入口从「未发现」到「露出」的等待时间 */
private const val MANUAL_IP_REVEAL_MS = 10_000L

/**
 * 麦克风占用状态（语音 ↔ AI 对话互斥）。
 *
 * 互斥由主板判定：语音首包一到达，主板自己把 AI 让出。
 * App 不提供 AI 开关，这里只如实显示「麦克风被谁占着」，避免出现两边同时可用的假象。
 */
@Composable
fun MicOccupancyCard(viewModel: MainViewModel) {
    val occupied by viewModel.micOccupied.collectAsState()
    Card(modifier = Modifier.fillMaxWidth()) {
        Column(modifier = Modifier.padding(16.dp)) {
            Text(text = "麦克风占用", style = MaterialTheme.typography.titleMedium)
            Spacer(Modifier.height(4.dp))
            Text(
                text = if (occupied) "语音通话占用中（AI 对话由主板自动让出）" else "空闲",
                style = MaterialTheme.typography.labelMedium,
                color = if (occupied) Color(0xFF2E7D32) else MaterialTheme.colorScheme.onSurfaceVariant
            )
            Spacer(Modifier.height(4.dp))
            Text(
                text = "语音通话开始即独占麦克风，结束后释放；App 只上报占用状态，不做 AI 开关。",
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
    }
}
