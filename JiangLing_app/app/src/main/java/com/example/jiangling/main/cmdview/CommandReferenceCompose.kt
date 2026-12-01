package com.example.jiangling.main.cmdview

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.Card
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp

/**
 * 命令速查表的一条记录。
 *
 * 数据来源：`index/江灵通信协议/命令.md`，并只保留 App 侧已登记/已处理的命令。
 * TYPE 用十六进制，DEC 列用十进制。
 */
private data class CommandInfo(
    val function: String,
    val zone: String,
    val typeHex: String,
    val decValue: String,
    val decNote: String,
    val special: String
)

/**
 * App 实际登记/会发送的命令清单（2026-12-01 按 M.kt 常量与协议 23 全量刷新）。
 *
 * TYPE = 0xC0 | KIND_TYPE（KIND_CMD 区）。以前的表停留在协议早期：
 *  - `0xE1~0xE4`（前进/后退/左转/右转）已在 2026-11-28 废弃，固件回 reason=4；
 *  - `0xEB CMD_MOVE` / `0xEC CMD_GIMBAL_VECTOR` 当时误标"App 没有实现"，
 *    实际 App 已用摇杆/D-pad 持续下发，是本次补录的重点。
 *
 * 不收录：配网命令 `0xC4~0xCA`（固件整组废弃）；无 App 入口的保代码。
 */
private val commands = listOf(
    CommandInfo("会话初始化", "系统", "0xC0", "协议版本", "PROTOCOL_VERSION=23", "SEQ=0、免去重；新会话第一帧；版本不匹配回 reason=1"),
    CommandInfo("查询序列号", "系统", "0xC1", "0~255", "targetSeq", "调试用；回执 0x8E reason=0"),
    CommandInfo("请求设备信息", "系统", "0xC2", "—", "无参数 LEN=0", "回执后补发一轮 DAT_INFO（0x83→0x84→0x85→0x90）"),
    CommandInfo("查询 WiFi 状态", "系统", "0xC7", "—", "无参数 LEN=0", "回执后补一帧 DAT_WIFI_STATUS(0x86)"),
    CommandInfo("拍照", "系统", "0xCC", "—", "无参数 LEN=0", "主板经板间 0xF1 转副板；结果走 0x93，图由 App HTTP 直取"),
    CommandInfo("拍照状态", "系统", "0xCD", "0~255", "photoId", "查询指定照片的抓取状态"),
    CommandInfo("查看板子 WiFi", "系统", "0xCE", "—", "无参数 LEN=0", "逐条走 0x96，结束标志 0x9F(result=1)"),
    CommandInfo("添加 WiFi", "系统", "0xCF", "变长", "[len][SSID][len][密码]", "只写存储不换网；密码不写进命令记录 content"),
    CommandInfo("删除 WiFi", "系统", "0xD5", "0~3", "槽位序号", "槽 0 出厂默认不可删，回 result=2（未执行）"),
    CommandInfo("音频自检", "音频", "0xD0", "0 / 1 / 2", "0=上电提示音 1=1kHz 2=停止", "回执 0x8E reason=0；0x8F state 1/2/4"),
    CommandInfo("音量调节", "音频", "0xD1", "0~100", "音量百分比", "响度上限由功放 GAIN 决定；回执 0x8E reason=0"),
    CommandInfo("录音并回放", "音频", "0xD2", "1~10", "录音秒数", "录完自动回放；0 或 >10 回 reason=2"),
    CommandInfo("请求录音", "音频", "0xD3", "—", "无参数 LEN=0", "App 实际由 DAT_REQ 请求码 2 触发"),
    CommandInfo("语音控制", "音频", "0xD4", "0 / 1 / 2", "0=开始 1=停止 2=只打断", "固件接 AI 语音会话"),
    CommandInfo("喇叭播放", "音频", "0xD6", "0~3", "提示音编号", "短/长提示音"),
    CommandInfo("急停", "运动", "0xE0", "—", "无参数 LEN=0", "最高优先级，立即停车；回执 0x8E reason=0"),
    CommandInfo("云台俯仰", "运动", "0xE5", "0~255", "线性映射 0°~180°", "位置型；每条立即执行"),
    CommandInfo("云台水平", "运动", "0xE6", "0~255", "线性映射 0°~180°", "位置型；每条立即执行"),
    CommandInfo("横向左移", "运动", "0xE7", "0~100", "横移速度百分比", "固件未实现（本机型差速轮），回 0x8E reason=4"),
    CommandInfo("横向右移", "运动", "0xE8", "0~100", "横移速度百分比", "固件未实现（本机型差速轮），回 0x8E reason=4"),
    CommandInfo("移动矢量", "运动", "0xEB", "2B [前后][转向]", "各 27~229，偏置 128", "摇杆/D-pad 20Hz 下发；收帧即执行，120ms 无新帧自停"),
    CommandInfo("云台矢量", "运动", "0xEC", "2B [pan][tilt]", "int8 只取符号 ±1/0", "云台轮盘下发；每条该轴转 1°，120ms 无新帧停转")
)

/**
 * 命令查看页：静态速查列表，不依赖链路连接。
 */
@Composable
fun CommandReferenceCompose() {
    LazyColumn(
        modifier = Modifier
            .fillMaxSize()
            .padding(horizontal = 16.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
        contentPadding = PaddingValues(top = 12.dp, bottom = 24.dp)
    ) {
        item {
            Text(
                text = "共 ${commands.size} 条 · 仅收录 App 已实现的命令",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
        items(commands, key = { it.typeHex }) { item ->
            CommandCard(item)
        }
    }
}

@Composable
private fun CommandCard(item: CommandInfo) {
    Card(modifier = Modifier.fillMaxWidth()) {
        Column(modifier = Modifier.padding(14.dp)) {

            Row(verticalAlignment = Alignment.CenterVertically) {
                Text(
                    text = item.function,
                    style = MaterialTheme.typography.titleMedium,
                    modifier = Modifier.weight(1f)
                )
                Text(
                    text = item.zone,
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            Spacer(Modifier.height(6.dp))

            Text(
                text = "TYPE：${item.typeHex}",
                style = MaterialTheme.typography.bodySmall,
                fontFamily = FontFamily.Monospace,
                color = MaterialTheme.colorScheme.primary
            )
            Spacer(Modifier.height(2.dp))
            Text(
                text = "DEC 取值：${item.decValue}",
                style = MaterialTheme.typography.bodySmall
            )
            Spacer(Modifier.height(2.dp))
            Text(
                text = "DEC 说明：${item.decNote}",
                style = MaterialTheme.typography.bodySmall
            )
            Spacer(Modifier.height(2.dp))
            Text(
                text = "特殊说明：${item.special}",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
    }
}
