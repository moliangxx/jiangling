package com.example.jiangling.main.control

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawingPadding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.unit.dp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import com.example.jiangling.data.MainViewModel
import com.example.jiangling.main.video.MjpegVideo
import com.example.jiangling.util.M
import com.example.jiangling.util.U
import com.example.jiangling.voice.VoiceMode
import com.example.jiangling.voice.VoiceState
import kotlin.math.roundToInt

/*
 * ======================================================================
 *  详细操控页（横屏全屏）——首页的二级页面
 * ======================================================================
 *
 *  ┌───────────────────────────────────────────────────────────┐
 *  │                                        [← 返回 40]         │ ← 安全区上沿再上移 4dp / 距右 30
 *  │                                                           │
 *  │  [速度 38]                             [云台轮盘 108]      │ ← 竖排：
 *  │       ↕ 8                                                 │    速度上、语音下，
 *  │  [语音 38]                                                 │    左边与左轮盘对齐
 *  │       ↕ 10                                                │
 *  │  [方向轮盘 108]                                           │ ← 同尺寸、同距底 38
 *  └───────────────────────────────────────────────────────────┘
 *    距左 48                                    距右 48
 *
 *  根布局没有任何内边距，视频铺满整屏；控件是透明白浮层，只避让系统栏 / 挖孔。
 *  两处「距右 48dp」：右侧云台按字面执行；左侧方向轮盘按字面对称会与右侧完全
 *  重叠，因此落在**距左 48dp**（详见 WHEEL_LEFT 注释）。
 * ======================================================================
 */

/** 方向轮盘距左（字面要求是「距右 48dp」，两个轮盘都贴右会重叠，见文件头） */
private val WHEEL_LEFT = 48.dp

/** 云台轮盘距右 */
private val WHEEL_RIGHT = 48.dp

/** 两个轮盘统一的距底 */
private val WHEEL_BOTTOM = 38.dp

/** 两个轮盘统一尺寸（同大小、同高度） */
private val CONTROL_WHEEL_SIZE = 108.dp

/** 速度按钮 38dp（在左轮盘正上方，左边与轮盘左边对齐） */
private val SPEED_SIZE = 38.dp

/** 语音按钮 38dp（在速度按钮右侧 8dp） */
private val VOICE_SIZE = 38.dp

/** 按钮行与轮盘之间的间距 */
private val SPEED_GAP = 10.dp

/** 速度与语音上下竖排之间的间距 */
private val BUTTON_GAP = 8.dp

/**
 * 返回键距右 30dp。
 *
 * 顶部不再用 padding：safeDrawingPadding() 已经把 0dp 顶到安全区上沿，
 * 再上移只能让**这一个按钮**脱离安全区约束（见 [BACK_UP_OFFSET]），其余控件不动。
 */
private val BACK_END = 30.dp

/**
 * 返回键在安全区上沿基础上再上移 4dp。
 *
 * 用 offset 负值实现（padding 不接受负值）：父 Box 没有 clip，
 * 所以按钮可以画进状态栏内边距区域 4dp，不会被裁切；
 * 其它控件仍按 safeDrawingPadding() 排布，不受影响。
 */
private val BACK_UP_OFFSET = (-4).dp

private val FILL_10 = Color.White.copy(alpha = 0.10f)
private val STROKE_25 = Color.White.copy(alpha = 0.25f)

/**
 * 详细操控页。
 *
 * @param onBack 页面内返回键（系统返回由 MainCompose 的 BackHandler 处理，同样回首页）
 */
@Composable
fun ControlCompose(viewModel: MainViewModel, onBack: () -> Unit) {

    val message by viewModel.message.collectAsState()
    val status by viewModel.status.collectAsState()
    // 语音按钮两种模式（见 VoiceMode）：默认手机对讲，DEVICE 模式才让设备自己录音。
    val voiceMode by viewModel.voiceMode.collectAsState()
    val voiceState by viewModel.voiceState.collectAsState()
    val phoneOn = voiceState is VoiceState.On
    var deviceVoiceOn by rememberSaveable { mutableStateOf(false) }
    val voiceOn = if (voiceMode == VoiceMode.PHONE) phoneOn else deviceVoiceOn

    val context = LocalContext.current
    LaunchedEffect(message) {
        message?.let {
            U.t(context, it)
            viewModel.consumeMessage()
        }
    }

    // 关闭当前模式下的语音：手机对讲走 stopVoice，设备录音发 0xD4[1]
    val stopVoice: () -> Unit = {
        if (voiceMode == VoiceMode.PHONE) {
            viewModel.stopVoice()
        } else {
            viewModel.sendCommand(M.CMD_VOICE_CONTROL, M.VOICE_CTL_STOP)
            deviceVoiceOn = false
        }
    }
    val voiceOnNow by rememberUpdatedState(voiceOn)
    val stopVoiceNow by rememberUpdatedState(stopVoice)

    // 离开本页 / 切后台时关闭语音。
    val lifecycleOwner = LocalLifecycleOwner.current
    DisposableEffect(lifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_STOP && voiceOnNow) {
                stopVoiceNow()
            }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose {
            lifecycleOwner.lifecycle.removeObserver(observer)
            if (voiceOnNow) {
                stopVoiceNow()
            }
        }
    }

    var gear by rememberSaveable { mutableIntStateOf(M.SPEED_MAX) }
    var gearMenuOpen by remember { mutableStateOf(false) }

    Box(
        modifier = Modifier
            .fillMaxSize()
            // 视频层：铺满整个窗口（状态栏 / 导航栏 / 挖孔区域都画进去），根布局无内边距
            .background(Color(0xFF0E0E10))
    ) {
        // 视频层：铺满整个窗口（状态栏 / 导航栏 / 挖孔区域都画进去），根布局无内边距；
        // 与首页摄像头区共用同一套 MjpegVideo 播放实现。
        MjpegVideo(
            url = status.videoStreamUrl,
            modifier = Modifier.fillMaxSize(),
            contentScale = ContentScale.Crop
        )

        // 控件浮层：只让控件避让系统栏 / 挖孔，视频层不受影响、不会被挤小
        Box(
            modifier = Modifier
                .fillMaxSize()
                .safeDrawingPadding()
        ) {
            // ---- 左侧：按钮行在方向轮盘正上方，左边与轮盘左边对齐 ----
            Column(
                modifier = Modifier
                    .align(Alignment.BottomStart)
                    .padding(start = WHEEL_LEFT, bottom = WHEEL_BOTTOM)
            ) {
                // 速度在上、语音在下，竖排；左缘与左轮盘左缘重合
                Column {
                    GearBarPicker(
                        gear = gear,
                        expanded = gearMenuOpen,
                        onExpandedChange = { gearMenuOpen = it },
                        onSelect = {
                            gear = it
                            gearMenuOpen = false
                        },
                        buttonSize = SPEED_SIZE
                    )

                    Spacer(Modifier.size(BUTTON_GAP))

                    VoiceCircleButton(
                        on = voiceOn,
                        size = VOICE_SIZE,
                        onClick = {
                            if (voiceMode == VoiceMode.PHONE) {
                                if (phoneOn) {
                                    viewModel.stopVoice()
                                } else {
                                    // 先打断 AI 播报，再开手机采音
                                    viewModel.sendCommand(M.CMD_VOICE_CONTROL, M.VOICE_CTL_ABORT)
                                    if (viewModel.hasVoicePermission()) {
                                        viewModel.startVoice()
                                    } else {
                                        viewModel.reportVoicePermissionDenied()
                                    }
                                }
                            } else {
                                val next = !deviceVoiceOn
                                val param =
                                    if (next) M.VOICE_CTL_START else M.VOICE_CTL_STOP
                                if (viewModel.sendCommand(M.CMD_VOICE_CONTROL, param)) {
                                    deviceVoiceOn = next
                                }
                            }
                        }
                    )
                }

                Spacer(Modifier.size(SPEED_GAP))

                JoystickDrive(
                    size = CONTROL_WHEEL_SIZE,
                    gear = gear,
                    viewModel = viewModel
                )
            }

            // ---- 右侧：云台轮盘（2026-11-28 由四向键换回，0xEC 连续矢量）----
            GimbalJoystick(
                size = CONTROL_WHEEL_SIZE,
                onVector = { pan, tilt ->
                    if (!viewModel.sendGimbalVector(pan, tilt)) viewModel.notifyCommandDropped()
                },
                onStop = {
                    if (viewModel.canSendCommand()) viewModel.sendGimbalVector(0, 0)
                },
                modifier = Modifier
                    .align(Alignment.BottomEnd)
                    .padding(end = WHEEL_RIGHT, bottom = WHEEL_BOTTOM)
            )

            // ---- 右上：页面内返回键（安全区上沿再上移 4dp / 距右 30dp） ----
            BackButton(
                onClick = onBack,
                modifier = Modifier
                    .align(Alignment.TopEnd)
                    .offset(y = BACK_UP_OFFSET)
                    .padding(end = BACK_END)
            )
        }
    }
}

/** 页面内返回键（40dp，透明白风格） */
@Composable
private fun BackButton(onClick: () -> Unit, modifier: Modifier) {
    Box(
        modifier = modifier
            .size(40.dp)
            .clip(CircleShape)
            .background(FILL_10)
            .border(1.dp, STROKE_25, CircleShape)
            .clickable(onClick = onClick),
        contentAlignment = Alignment.Center
    ) {
        Icon(
            imageVector = Icons.AutoMirrored.Filled.ArrowBack,
            contentDescription = "返回首页",
            tint = Color.White,
            modifier = Modifier.size(20.dp)
        )
    }
}
