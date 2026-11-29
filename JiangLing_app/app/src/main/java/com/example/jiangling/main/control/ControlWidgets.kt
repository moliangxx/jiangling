package com.example.jiangling.main.control

import androidx.compose.animation.core.animateOffsetAsState
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.gestures.waitForUpOrCancellation
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Call
import androidx.compose.material.icons.filled.CallEnd
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntRect
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Popup
import androidx.compose.ui.window.PopupPositionProvider
import androidx.compose.ui.window.PopupProperties
import com.example.jiangling.data.MainViewModel
import com.example.jiangling.data.log.WireLog
import com.example.jiangling.util.M
import kotlin.math.cos
import kotlin.math.hypot
import kotlin.math.roundToInt
import kotlin.math.sin

/*
 * ======================================================================
 *  首页 / 详细操控页共用的操控控件（只有控件本身，不含任何页面布局）
 * ======================================================================
 *
 *  - JoystickDrive     移动轮盘（八方位 → 转向 + 前后两轴分量，40ms 节拍下发）
 *  - GimbalJoystick    云台轮盘（八方位 → 偏航 + 俯仰两轴增量）
 *  - GearBarPicker     圆形挡位按钮 + 向右展开的横向挡位条（首页 / 详细操控页共用）
 *  - VoiceCircleButton 圆形语音开关
 *
 * 轮盘的 dark = true 是首页专用暗色样式（深底 + 浅色刻度/摇杆头），默认为透明风格。
 *
 * 方位判定与分量换算在 JoystickMath.kt（纯函数），节流下发在 ThrottledSender.kt，
 * 本文件只负责「画 + 收手势」。
 *
 * 两页各自的排版（位置、间距、尺寸）写在各自文件里，互不复用布局。
 * ======================================================================
 */

/** 透明白风格：填充 10~12%、描边 25%、摇杆头 45% */
private val FILL_10 = Color.White.copy(alpha = 0.10f)
private val FILL_12 = Color.White.copy(alpha = 0.12f)
private val STROKE_25 = Color.White.copy(alpha = 0.25f)
private val FILL_45 = Color.White.copy(alpha = 0.45f)

/** 首页暗色轮盘：深底 + 高对比浅色刻度与摇杆头（透明风格在深色背景上对比不足） */
private val DARK_FILL = Color(0xFF14181F)
private val DARK_STROKE = Color(0xFF3A4553)
private val DARK_TICK = Color(0xFFDDE5EF).copy(alpha = 0.55f)
private val DARK_KNOB = Color(0xFFE9EEF6)
private val DARK_KNOB_STROKE = Color(0xFF9FB0C4)

/** 可选的四个挡位 */
val GEAR_OPTIONS = listOf(25, 50, 75, 100)

// ======================================================================
//  可拖拽轮盘
// ======================================================================

/**
 * 可拖拽轮盘（替代四方向键）。
 *
 * 拖拽时摇杆头跟随手指（限制在圆内），把归一化向量回调给外部；
 * 松手 / 手势取消 / 手指拖出轮盘范围时，摇杆头弹回中心并回调 [onRelease]。
 *
 * @param onMove 归一化偏移，x/y ∈ [-1, 1]，y 为负表示向上（前进）
 * @param dark true = 暗色样式（深底 + 浅色刻度/摇杆头），首页用；默认透明风格给详细操控页
 */
@Composable
fun JoystickPad(
    size: Dp,
    onMove: (x: Float, y: Float) -> Unit,
    onRelease: () -> Unit,
    modifier: Modifier = Modifier,
    dark: Boolean = false
) {
    val radiusPx = with(LocalDensity.current) { (size / 2).toPx() }
    // 摇杆头最多能离中心这么远：外圆半径 - 摇杆头半径（留一点边）
    val maxTravel = radiusPx * 0.56f

    var knob by remember { mutableStateOf(Offset.Zero) }
    val animatedKnob by animateOffsetAsState(targetValue = knob, label = "joystickKnob")

    Box(
        modifier = modifier
            .size(size)
            .clip(CircleShape)
            .background(if (dark) DARK_FILL else FILL_10)
            .border(1.dp, if (dark) DARK_STROKE else STROKE_25, CircleShape)
            .pointerInput(radiusPx) {
                var aborted = false
                detectDragGestures(
                    onDragStart = { aborted = false },
                    onDrag = drag@{ change, dragAmount ->
                        change.consume()
                        if (aborted) return@drag
                        val raw = knob + dragAmount
                        // 超出轮盘范围一律按松手处理，本次手势后续事件全部忽略
                        if (hypot(raw.x, raw.y) > radiusPx) {
                            aborted = true
                            knob = Offset.Zero
                            onRelease()
                            return@drag
                        }
                        knob = clampToCircle(raw, maxTravel)
                        onMove(knob.x / maxTravel, knob.y / maxTravel)
                    },
                    // 松手 / 手势被系统取消：都按"回到中心 + 停止"处理，避免小车一直跑
                    onDragEnd = {
                        if (!aborted) {
                            knob = Offset.Zero
                            onRelease()
                        }
                    },
                    onDragCancel = {
                        knob = Offset.Zero
                        onRelease()
                    }
                )
            },
        contentAlignment = Alignment.Center
    ) {
        // 暗色样式的八向刻度：45° 一格，浅色短线，确保在深底上看得清
        if (dark) {
            Canvas(modifier = Modifier.matchParentSize()) {
                val radius = this.size.minDimension / 2f
                val strokePx = 1.5.dp.toPx()
                repeat(8) { index ->
                    val angle = Math.toRadians((index * 45).toDouble())
                    val cosA = cos(angle).toFloat()
                    val sinA = sin(angle).toFloat()
                    drawLine(
                        color = DARK_TICK,
                        start = Offset(radius + cosA * radius * 0.92f, radius + sinA * radius * 0.92f),
                        end = Offset(radius + cosA * radius * 0.78f, radius + sinA * radius * 0.78f),
                        strokeWidth = strokePx
                    )
                }
            }
        }

        Box(
            modifier = Modifier
                .size(size * 0.42f)
                .offset { IntOffset(animatedKnob.x.roundToInt(), animatedKnob.y.roundToInt()) }
                .clip(CircleShape)
                .background(
                    when {
                        dark -> DARK_KNOB
                        else -> FILL_45
                    }
                )
                .border(
                    1.dp,
                    if (dark) DARK_KNOB_STROKE else Color.White.copy(alpha = 0.35f),
                    CircleShape
                )
        )
    }
}

/** 把偏移限制在半径 [maxTravel] 的圆内 */
private fun clampToCircle(raw: Offset, maxTravel: Float): Offset {
    val distance = hypot(raw.x, raw.y)
    return if (distance <= maxTravel || distance == 0f) {
        raw
    } else {
        raw * (maxTravel / distance)
    }
}

/**
 * 移动轮盘：八方位 → 「纵向 drive + 转向 turn」两轴，各自带符号，装进同一帧 `0xEB` 下发。
 *
 * 下发规则（定稿协议 `CMD_MOVE_VECTOR`）：
 *  - 八格全部下发。正左 / 正右是**原地转向**（drive=0、turn=±T），不是横移；
 *    差速车做不到横移，但固件按 `左轮=drive−turn`、`右轮=drive+turn` 能原地自转。
 *  - 斜向例如右前 = `drive>0 且 turn<0`，两个分量同帧下发，由固件合成；
 *    `drive` 正=前进、负=后退；`turn` 正=左转、负=右转（后退两格符号相反）；
 *  - 节拍统一交给 [ThrottledSender]：按住期间 40ms 一帧重发，松手补一帧 `0xE0` 并停发。
 *
 * 速度 = 挡位（25/50/75/100）× 拖拽幅度，输出 `-100`~`100` 的百分比。
 */
@Composable
fun JoystickDrive(
    size: Dp,
    gear: Int,
    viewModel: MainViewModel,
    modifier: Modifier = Modifier,
    dark: Boolean = false
) {
    val radiusPx = with(LocalDensity.current) { (size / 2).toPx() }

    val sender = rememberThrottledSender<JoystickVector>(
        onFrame = { vector ->
            // 2026-11-28 新载荷：前后 = 挡位 × 纵向位移；转向 = 100 × 横向位移。
            // 两者独立，互不抢量程：可以「前进 50% 同时右转 30%」。
            val forward = (vector.forward * gear).roundToInt().coerceIn(-100, 100)
            val turn = (vector.turn * 100f).roundToInt().coerceIn(-100, 100)
            if (forward != 0 || turn != 0) {
                // 发不出去要看得见，不能静默吞掉
                if (!viewModel.sendMove(forward, turn)) viewModel.notifyCommandDropped()
            }
        },
        onStop = {
            // 松手立刻补一帧停车（0xE0），然后停止节拍；车端 120ms 无新帧也会自停，双保险
            if (viewModel.canSendCommand()) viewModel.sendCommand(M.CMD_STOP, 0)
        }
    )

    var lastLoggedWay by remember { mutableStateOf<DriveWay?>(null) }

    JoystickPad(
        size = size,
        modifier = modifier,
        dark = dark,
        onMove = { nx, ny ->
            val vector = resolveJoystick(nx * radiusPx, ny * radiusPx, radiusPx)
            // 取证：方位变化时留一行，把**映射中间值**打全，方便和载荷对照：
            // 纵向位移 × 挡位 → 前后载荷；横向位移 × 100 → 转向载荷；再经偏置 128 编码成线上字节。
            if (vector.way != lastLoggedWay) {
                lastLoggedWay = vector.way
                val logForward = (vector.forward * gear).roundToInt().coerceIn(-100, 100)
                val logTurn = (vector.turn * 100f).roundToInt().coerceIn(-100, 100)
                WireLog.log(
                    "GESTURE way=${vector.way} nx=${(nx * 100).roundToInt()} " +
                        "ny=${(ny * 100).roundToInt()} gear=$gear " +
                        "前后=$logForward 转向=$logTurn " +
                        "载荷=${M.moveByte(logForward)} ${M.moveByte(-logTurn)}"
                )
            }
            if (vector.way == DriveWay.NONE) {
                /*
                 * 回中：不下发方向命令，并把上一帧停掉——节拍循环会重发「最新状态」，
                 * 若不清理，回到死区后仍会每 40ms 重发上一帧（例如前进）。
                 */
                sender.release()
            } else {
                sender.submit(vector)
            }
        },
        onRelease = {
            lastLoggedWay = null
            WireLog.log("GESTURE release → 补发 STOP(0xE0)")
            sender.release()
        }
    )
}

/** 分量（-1..1）× 量程（挡位 25/50/75/100）→ -100..100 的整数百分比，保留符号 */
private fun percentOf(component: Float, range: Int): Int =
    (component * range).roundToInt().coerceIn(-100, 100)

/** 云台 `0xEC` 只认符号：正 → +1、负 → -1、0 不动（固件按符号每帧转 1°） */
private fun signOf(component: Float): Int = when {
    component > 0f -> 1
    component < 0f -> -1
    else -> 0
}

// ======================================================================
//  挡位：圆形按钮 + 向右展开的横向挡位条
// ======================================================================

/** 横向挡位条：单档最小宽度、条高、内边距、与按钮的间隙、右侧安全边 */
private val BAR_SEGMENT_MIN_WIDTH = 44.dp
private val BAR_HEIGHT = 34.dp
private val BAR_PADDING = 3.dp
private val BAR_GAP = 6.dp
private val BAR_SAFE_EDGE = 18.dp

/**
 * 圆形挡位按钮 + 点击**向右展开一条横向挡位条**（25/50/75/100 排成一行）。
 *
 * 首页与详细操控页共用这一个控件，弹条永远是**一行横排**，不是竖列。
 *
 * 位置按按钮自身算（不是按屏幕）：弹条左缘贴按钮右缘、垂直居中对齐按钮；
 * 只占按钮右侧同一行，不压摄像头、不压轮盘。
 *
 * 展开宽度：先取「4 档 × 44dp + 左右内边距」的期望宽度，
 * 再与「屏幕宽 − 左右安全边 − 按钮直径 − 间隙」能用的宽度取较小值，
 * 因此在窄屏上也不会越过屏幕右边界（各档用 weight 均分，不会被裁掉）。
 *
 * @param buttonSize 按钮直径（首页 44dp / 详细操控页 38dp）
 * @param dark true = 暗色样式（首页浅色背景用），默认透明白风格给详细操控页
 */
@Composable
fun GearBarPicker(
    gear: Int,
    expanded: Boolean,
    onExpandedChange: (Boolean) -> Unit,
    onSelect: (Int) -> Unit,
    modifier: Modifier = Modifier,
    buttonSize: Dp = 40.dp,
    dark: Boolean = false
) {
    val screenWidth = LocalConfiguration.current.screenWidthDp.dp
    val desiredBarWidth = BAR_SEGMENT_MIN_WIDTH * GEAR_OPTIONS.size + BAR_PADDING * 2
    val availableBarWidth = screenWidth - BAR_SAFE_EDGE * 2 - buttonSize - BAR_GAP
    val barWidth = minOf(desiredBarWidth, availableBarWidth.coerceAtLeast(BAR_SEGMENT_MIN_WIDTH))

    val buttonPx = with(LocalDensity.current) { buttonSize.roundToPx() }
    val gapPx = with(LocalDensity.current) { BAR_GAP.roundToPx() }
    val safeEdgePx = with(LocalDensity.current) { BAR_SAFE_EDGE.roundToPx() }

    Box(modifier = modifier.size(buttonSize)) {
        Box(
            modifier = Modifier
                .size(buttonSize)
                .clip(CircleShape)
                .background(if (dark) DARK_FILL else FILL_12)
                .border(1.dp, if (dark) DARK_STROKE else STROKE_25, CircleShape)
                .clickable { onExpandedChange(!expanded) },
            contentAlignment = Alignment.Center
        ) {
            Text(
                text = "$gear",
                style = MaterialTheme.typography.labelLarge,
                color = if (dark) DARK_KNOB else Color.White
            )
        }

        if (expanded) {
            Popup(
                // 关键：位置以「按钮」为锚点（anchorBounds），不是按屏幕对齐
                popupPositionProvider = remember(buttonPx, gapPx, safeEdgePx) {
                    object : PopupPositionProvider {
                        override fun calculatePosition(
                            anchorBounds: IntRect,
                            windowSize: IntSize,
                            layoutDirection: LayoutDirection,
                            popupContentSize: IntSize
                        ): IntOffset {
                            // 左缘贴按钮右缘、垂直居中；右侧越过安全边时向左收
                            val x = (anchorBounds.left + buttonPx + gapPx).coerceAtMost(
                                windowSize.width - popupContentSize.width - safeEdgePx
                            )
                            val y = anchorBounds.top +
                                (anchorBounds.height - popupContentSize.height) / 2
                            return IntOffset(x, y)
                        }
                    }
                },
                onDismissRequest = { onExpandedChange(false) },
                properties = PopupProperties(focusable = true)
            ) {
                Row(
                    modifier = Modifier
                        .width(barWidth)
                        .height(BAR_HEIGHT)
                        .clip(RoundedCornerShape(BAR_HEIGHT / 2))
                        .background(Color(0xFF1C1E24))
                        .border(1.dp, STROKE_25, RoundedCornerShape(BAR_HEIGHT / 2))
                        .padding(BAR_PADDING),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    GEAR_OPTIONS.forEach { option ->
                        val selected = option == gear
                        Box(
                            modifier = Modifier
                                .weight(1f)
                                .fillMaxHeight()
                                .clip(RoundedCornerShape(BAR_HEIGHT / 2))
                                .background(if (selected) DARK_KNOB else Color.Transparent)
                                .clickable { onSelect(option) },
                            contentAlignment = Alignment.Center
                        ) {
                            Text(
                                text = "$option",
                                style = MaterialTheme.typography.labelMedium,
                                color = if (selected) Color.Black else Color.White
                            )
                        }
                    }
                }
            }
        }
    }
}

// ======================================================================
//  语音开关
// ======================================================================

/**
 * 圆形语音开关：关闭 = Call / 白，开启 = CallEnd / 黑图标。
 *
 * @param dark true = 暗色样式（首页浅色背景用，白底上看不见透明白风格），
 *   默认透明白风格给详细操控页（深色视频底上）
 */
@Composable
fun VoiceCircleButton(
    on: Boolean,
    size: Dp,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    dark: Boolean = false
) {
    Box(
        modifier = modifier
            .size(size)
            .clip(CircleShape)
            .background(
                when {
                    on && dark -> DARK_KNOB
                    on -> FILL_45
                    dark -> DARK_FILL
                    else -> FILL_12
                }
            )
            .border(1.dp, if (dark) DARK_STROKE else STROKE_25, CircleShape)
            .clickable(onClick = onClick),
        contentAlignment = Alignment.Center
    ) {
        Icon(
            imageVector = if (on) Icons.Filled.CallEnd else Icons.Filled.Call,
            contentDescription = if (on) "关闭语音" else "开启语音",
            tint = if (on) Color.Black else Color.White,
            modifier = Modifier.size(size * 0.5f)
        )
    }
}

// ======================================================================
//  云台轮盘
// ======================================================================

/**
 * 云台轮盘：与移动轮盘同一套八方位判定，斜向同样拆成两个轴分量，
 * 装进同一帧 `0xEC` 下发，**与移动轮盘完全独立**、各自计时、互不影响。
 *
 * 映射：`tilt` = forward（正=上）、`pan` = -turn（正=右，因 turn 的正方向是左）。
 * **两轴只取符号**：正数 +1、负数 -1、0 不动（固件按每条命令该轴转 1°），
 * 拖拽幅度不参与，不对应转速。
 * 停发即停转：定稿协议没有云台停止字段，固件 120ms 无新帧自停且不回中。
 *
 * 云台不拦截正左/正右——偏航本来就要左右转。
 */
/**
 * 方向八向键（2026-11-28 新增，调试用按键模式）。
 *
 * 与 [JoystickDrive] **输出完全相同的帧**：`0xEB` 向量（drive + turn 两轴），
 * 区别只是按键把方向离散成前/后/左/右与四个斜向：
 *  - 正方向：前后幅值 = 当前挡位；正左/正右的转向幅值 = 100（原地满转）；
 *  - 斜向：前后幅值仍 = 当前挡位，转向幅值固定 [DIAG_TURN_PERCENT]=50（半个转向，不满转）。
 *    例：前进 100 + 右上 → `(228,178)`，左轮 100、右轮 50。
 * 按住期间由 ThrottledSender 按固定节拍重发，松手补一帧 `0xE0` 停车；
 * 车端 120 ms 无新帧自停的双保险保持不变。
 */
private const val DIAG_TURN_PERCENT = 50

@Composable
fun DriveDpad(
    size: Dp,
    gear: Int,
    viewModel: MainViewModel,
    modifier: Modifier = Modifier,
    dark: Boolean = false
) {
    val sender = rememberThrottledSender<JoystickVector>(
        onFrame = { vector ->
            // 八向键：前后幅值 = 当前挡位；转向幅值按方向取值——
            //   正左/正右（forward = 0）→ 满转向 100；四角斜向 → 50（半个转向，不满转）。
            // 例：前进 100 + 右上 → 载荷 (228,178)，左轮 100、右轮 100×(1−50%) = 50。
            val forward = (vector.forward * gear).roundToInt().coerceIn(-100, 100)
            val turnMag = if (vector.forward != 0f) DIAG_TURN_PERCENT else 100
            val turn = (vector.turn * turnMag).roundToInt().coerceIn(-100, 100)
            if (forward != 0 || turn != 0) {
                if (!viewModel.sendMove(forward, turn)) viewModel.notifyCommandDropped()
            }
        },
        onStop = {
            if (viewModel.canSendCommand()) viewModel.sendCommand(M.CMD_STOP, 0)
        }
    )

    // 当前按住的键：只用于高亮，不影响下发
    var pressed by remember { mutableStateOf<DriveWay?>(null) }
    // 四个斜向角（1=左上 2=右上 3=左下 4=右下），与正方向的 pressed 互斥
    var pressedDiag by remember { mutableStateOf(0) }

    val fill = if (dark) DARK_FILL else FILL_10
    val stroke = if (dark) DARK_STROKE else STROKE_25
    val keySize = size * 0.30f

    Box(
        modifier = modifier
            .size(size)
            .clip(CircleShape)
            .background(fill)
            .border(1.dp, stroke, CircleShape),
        contentAlignment = Alignment.Center
    ) {
        // 上
        DpadHoldKey(
            label = "▲",
            keySize = keySize,
            dark = dark,
            active = pressed == DriveWay.FORWARD,
            modifier = Modifier.align(Alignment.TopCenter).padding(top = size * 0.06f),
            onPress = {
                pressed = DriveWay.FORWARD
                sender.submit(JoystickVector(DriveWay.FORWARD, 1f, 0f, 1f))
            },
            onRelease = {
                pressed = null
                sender.release()
            }
        )
        // 下
        DpadHoldKey(
            label = "▼",
            keySize = keySize,
            dark = dark,
            active = pressed == DriveWay.BACKWARD,
            modifier = Modifier.align(Alignment.BottomCenter).padding(bottom = size * 0.06f),
            onPress = {
                pressed = DriveWay.BACKWARD
                sender.submit(JoystickVector(DriveWay.BACKWARD, -1f, 0f, 1f))
            },
            onRelease = {
                pressed = null
                sender.release()
            }
        )
        // 左（turn 正 = 左转，与 0xEB 协议一致）
        DpadHoldKey(
            label = "◀",
            keySize = keySize,
            dark = dark,
            active = pressed == DriveWay.LEFT,
            modifier = Modifier.align(Alignment.CenterStart).padding(start = size * 0.06f),
            onPress = {
                pressed = DriveWay.LEFT
                sender.submit(JoystickVector(DriveWay.LEFT, 0f, 1f, 1f))
            },
            onRelease = {
                pressed = null
                sender.release()
            }
        )
        // 右
        DpadHoldKey(
            label = "▶",
            keySize = keySize,
            dark = dark,
            active = pressed == DriveWay.RIGHT,
            modifier = Modifier.align(Alignment.CenterEnd).padding(end = size * 0.06f),
            onPress = {
                pressed = DriveWay.RIGHT
                sender.submit(JoystickVector(DriveWay.RIGHT, 0f, -1f, 1f))
            },
            onRelease = {
                pressed = null
                sender.release()
            }
        )
        // ===== 2026-11-28：八向键 —— 四角斜向，前向与转向两个分量同时非零 =====
        // 斜向不是新命令：仍是一帧 0xEB，只是 drive 与 turn 都不为 0（如 (1,1) 右上）。
        DiagHoldKey(code = 1, dark = dark, size = size, active = pressedDiag == 1,
            modifier = Modifier.align(Alignment.TopStart).padding(size * 0.07f),
            onPress = {
                pressedDiag = 1
                pressed = null
                sender.submit(JoystickVector(DriveWay.FORWARD, 1f, 1f, 1.414f))
            },
            onRelease = { pressedDiag = 0; sender.release() })
        DiagHoldKey(code = 2, dark = dark, size = size, active = pressedDiag == 2,
            modifier = Modifier.align(Alignment.TopEnd).padding(size * 0.07f),
            onPress = {
                pressedDiag = 2
                pressed = null
                sender.submit(JoystickVector(DriveWay.FORWARD, 1f, -1f, 1.414f))
            },
            onRelease = { pressedDiag = 0; sender.release() })
        DiagHoldKey(code = 3, dark = dark, size = size, active = pressedDiag == 3,
            modifier = Modifier.align(Alignment.BottomStart).padding(size * 0.07f),
            onPress = {
                pressedDiag = 3
                pressed = null
                sender.submit(JoystickVector(DriveWay.BACKWARD, -1f, 1f, 1.414f))
            },
            onRelease = { pressedDiag = 0; sender.release() })
        DiagHoldKey(code = 4, dark = dark, size = size, active = pressedDiag == 4,
            modifier = Modifier.align(Alignment.BottomEnd).padding(size * 0.07f),
            onPress = {
                pressedDiag = 4
                pressed = null
                sender.submit(JoystickVector(DriveWay.BACKWARD, -1f, -1f, 1.414f))
            },
            onRelease = { pressedDiag = 0; sender.release() })
        Text(
            text = "八向",
            style = MaterialTheme.typography.labelSmall,
            color = if (dark) DARK_TICK else Color.White.copy(alpha = 0.55f)
        )
    }
}

/**
 * 语音开关（2026-11-28 改为**圆角矩形**，放首页底部）：关闭 = 电话/“语音”，开启 = 挂断/“通话中”。
 *
 * 与 [VoiceCircleButton] 行为相同，只是形态换成胶囊；详细操控页仍可用圆形版本。
 */
@Composable
fun VoicePillButton(
    on: Boolean,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    width: Dp = 132.dp,
    height: Dp = 44.dp,
    dark: Boolean = false
) {
    Row(
        modifier = modifier
            .width(width)
            .height(height)
            .clip(RoundedCornerShape(height / 2))
            .background(
                when {
                    on && dark -> DARK_KNOB
                    on -> FILL_45
                    dark -> DARK_FILL
                    else -> FILL_12
                }
            )
            .border(
                1.dp,
                if (dark) DARK_STROKE else STROKE_25,
                RoundedCornerShape(height / 2)
            )
            .clickable { onClick() }
            .padding(horizontal = 16.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.Center
    ) {
        Icon(
            imageVector = if (on) Icons.Filled.CallEnd else Icons.Filled.Call,
            contentDescription = if (on) "结束语音" else "开始语音",
            tint = if (on && dark) Color(0xFF14181F) else if (dark) DARK_KNOB else Color.White,
            modifier = Modifier.size(20.dp)
        )
        Text(
            text = if (on) "通话中" else "语音",
            color = if (on && dark) Color(0xFF14181F) else if (dark) DARK_KNOB else Color.White,
            style = MaterialTheme.typography.labelLarge,
            modifier = Modifier.padding(start = 8.dp)
        )
    }
}

/** 斜向角：无文字的 45° 热区（八向键的“角”），按下即发两分量非零的同一帧 0xEB */
@Composable
private fun DiagHoldKey(
    code: Int,
    size: Dp,
    dark: Boolean,
    active: Boolean,
    modifier: Modifier = Modifier,
    onPress: () -> Unit,
    onRelease: () -> Unit
) {
    val zone = size * 0.20f
    Box(
        modifier = modifier
            .size(zone)
            .clip(RoundedCornerShape(zone * 0.35f))
            .background(
                when {
                    active && dark -> DARK_KNOB.copy(alpha = 0.85f)
                    active -> Color.White.copy(alpha = 0.50f)
                    else -> Color.Transparent
                }
            )
            .pointerInput(code) {
                awaitEachGesture {
                    awaitFirstDown(requireUnconsumed = false)
                    onPress()
                    waitForUpOrCancellation()
                    onRelease()
                }
            }
    )
}

/** 按键本体：按下即发，抬起/取消即停（与轮盘共用同一套 sender 节拍） */
@Composable
private fun DpadHoldKey(
    label: String,
    keySize: Dp,
    dark: Boolean,
    active: Boolean,
    modifier: Modifier = Modifier,
    onPress: () -> Unit,
    onRelease: () -> Unit
) {
    val bg = when {
        active && dark -> Color(0xFFE9EEF6)
        active -> Color.White.copy(alpha = 0.55f)
        dark -> Color(0xFF1E2530)
        else -> Color.White.copy(alpha = 0.08f)
    }
    val fg = when {
        active && dark -> Color(0xFF14181F)
        active -> Color(0xFF14181F)
        dark -> DARK_KNOB
        else -> Color.White
    }
    Box(
        modifier = modifier
            .size(keySize)
            .clip(RoundedCornerShape(keySize * 0.28f))
            .background(bg)
            .pointerInput(Unit) {
                awaitEachGesture {
                    awaitFirstDown(requireUnconsumed = false)
                    onPress()
                    waitForUpOrCancellation()
                    onRelease()
                }
            },
        contentAlignment = Alignment.Center
    ) {
        Text(text = label, color = fg, fontSize = (keySize.value * 0.55f).sp)
    }
}

/**
 * 云台轮盘（2026-11-28 恢复）：→ `0xEC` 云台矢量，固件只取符号、每帧该轴 1°。
 *
 * 与四向键版本（`0xE5`/`0xE6` 绝对角）并存：轮盘连续推，四向键逐度点。
 */
@Composable
fun GimbalJoystick(
    size: Dp,
    onVector: (pan: Int, tilt: Int) -> Unit,
    onStop: () -> Unit,
    modifier: Modifier = Modifier,
    dark: Boolean = false
) {
    val radiusPx = with(LocalDensity.current) { (size / 2).toPx() }

    val sender = rememberThrottledSender<JoystickVector>(
        onFrame = { vector ->
            // 0xEC 云台矢量：tilt 正 = 上（直接用 forward）；
            // pan 正 = 右，而 resolveJoystick 的 turn 是「正 = 左」，所以这里取反。
            // 固件只取符号，每帧该轴转 1°，幅度不参与。
            val tilt = signOf(vector.forward)
            val pan = signOf(-vector.turn)
            if (pan != 0 || tilt != 0) onVector(pan, tilt)
        },
        onStop = onStop
    )

    JoystickPad(
        size = size,
        modifier = modifier,
        dark = dark,
        onMove = { nx, ny ->
            val vector = resolveJoystick(nx * radiusPx, ny * radiusPx, radiusPx)
            if (vector.way == DriveWay.NONE) sender.release() else sender.submit(vector)
        },
        onRelease = { sender.release() }
    )
}

/**
 * 云台四向键（2026-11-27，调试阶段）。
 *
 * 替代云台轮盘：上/下按键控制俯仰（`0xE5` 绝对角 ±1°），左/右按键控制水平（`0xE6` 绝对角 ±1°）。
 * 不用 `0xEC` 连续矢量——绝对角每按一次只动 1°，便于逐度确认俯仰舵机的实际行程与异响。
 * 角度取 `0x91` 回报值；未收到回报前默认 90°。到 0°/180° 边界时对应按键自动禁用。
 */
@Composable
fun GimbalDpad(
    panDeg: Int?,
    tiltDeg: Int?,
    onPan: (Int) -> Unit,
    onTilt: (Int) -> Unit,
    modifier: Modifier = Modifier,
    size: Dp = 120.dp,
    dark: Boolean = false
) {
    val pan = (panDeg ?: 90).coerceIn(0, 180)
    val tilt = (tiltDeg ?: 90).coerceIn(0, 180)
    val bg = if (dark) Color(0xFF1E1E1E) else MaterialTheme.colorScheme.surfaceVariant
    val fg = if (dark) Color.White else MaterialTheme.colorScheme.onSurface
    val cell = size / 3.4f

    Column(
        modifier = modifier
            .size(size)
            .clip(RoundedCornerShape(size / 6))
            .background(bg)
            .padding(size / 24),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.Center
    ) {
        DpadKey("▲", cell, fg, enabled = tilt < 180) { onTilt(tilt + 1) }
        Row(verticalAlignment = Alignment.CenterVertically) {
            DpadKey("◀", cell, fg, enabled = pan > 0) { onPan(pan - 1) }
            Box(modifier = Modifier.size(cell), contentAlignment = Alignment.Center) {
                Text(
                    text = "$pan/$tilt",
                    color = fg,
                    style = MaterialTheme.typography.labelSmall
                )
            }
            DpadKey("▶", cell, fg, enabled = pan < 180) { onPan(pan + 1) }
        }
        DpadKey("▼", cell, fg, enabled = tilt > 0) { onTilt(tilt - 1) }
    }
}

@Composable
private fun DpadKey(
    label: String,
    size: Dp,
    color: Color,
    enabled: Boolean,
    onClick: () -> Unit
) {
    Box(
        modifier = Modifier
            .size(size)
            .clip(CircleShape)
            .clickable(enabled = enabled, onClick = onClick),
        contentAlignment = Alignment.Center
    ) {
        Text(
            text = label,
            color = if (enabled) color else color.copy(alpha = 0.3f),
            style = MaterialTheme.typography.titleMedium
        )
    }
}
