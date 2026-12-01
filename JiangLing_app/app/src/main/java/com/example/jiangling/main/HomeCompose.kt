package com.example.jiangling.main

import android.content.ContentValues
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.provider.MediaStore
import android.widget.Toast
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.BatteryFull
import androidx.compose.material.icons.filled.Campaign
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.material.icons.filled.KeyboardArrowLeft
import androidx.compose.material.icons.filled.KeyboardArrowRight
import androidx.compose.material.icons.filled.KeyboardArrowUp
import androidx.compose.material.icons.filled.Stop
import androidx.compose.material.icons.filled.Wifi
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.example.jiangling.data.CarStatus
import com.example.jiangling.data.DeviceDataCenter
import com.example.jiangling.data.MainViewModel
import com.example.jiangling.main.control.DriveDpad
import com.example.jiangling.main.control.GearBarPicker
import com.example.jiangling.main.control.GimbalDpad
import com.example.jiangling.main.control.GimbalJoystick
import com.example.jiangling.main.control.JoystickDrive
import com.example.jiangling.main.control.ThrottledSender
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import com.example.jiangling.main.control.VoicePillButton
import com.example.jiangling.main.control.rememberThrottledSender
import com.example.jiangling.main.photo.AlbumButton
import com.example.jiangling.main.photo.AlbumScreen
import com.example.jiangling.main.video.MjpegVideo
import com.example.jiangling.util.M
import com.example.jiangling.util.U
import com.example.jiangling.voice.VoiceMode
import com.example.jiangling.voice.VoiceState
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.net.URL
import kotlin.math.roundToInt

/*
 * ======================================================================
 *  首页（HomeScreen）——竖屏，自上而下：状态行 / 摄像头 / 速度·语音 / 双轮盘
 * ======================================================================
 *
 *  ┌───────────────────────────────────────────────┐
 *  │ 状态行（圆角矩形底，左右各 18dp）                │
 *  ├───────────────────────────────────────────────┤ ← 18dp 边距
 *  │  摄像头 200dp 高（左右各 18dp，整块可点进详细操控） │
 *  │  （画面上不放任何按钮，不被遮挡）               │
 *  ├───────────────────────────────────────────────┤
 *  │ (速度 44)                          (语音 44)   │ ← 摄像头下方独立一行
 *  ├───────────────────────────────────────────────┤
 *  │  ┌────────┐            ┌────────┐              │
 *  │  │ 方向轮盘 │            │ 云台轮盘 │              │ ← 120dp，暗色同尺寸
 *  │  └────────┘            └────────┘              │
 *  └───────────────────────────────────────────────┘
 *
 *  - 速度与语音在摄像头下方一行：速度靠左、语音靠右（首页保持并排，不改竖排）；
 *  - 速度按钮点击**向右展开一条横向挡位条**（25/50/75/100 一行排开），
 *    宽度按屏幕可用宽度收敛，不越过右边界，也不压到下方轮盘；
 *  - 两个轮盘为暗色样式（深底 + 浅色刻度/摇杆头），深色背景上更清楚；
 *  - 两个轮盘下发复用详细操控页同一套链路（sendMoveVector / sendGimbalVector +
 *    40ms 节拍 + 松手补 0xE0 + 切后台停车），没有第二套发送逻辑。
 *
 *  标题栏在 MainCompose 的 SharedTopBar（显示「江灵」）。
 * ======================================================================
 */

/** 页面左右内容边距：摄像头、状态行、按钮行、轮盘行都用它，保证左右对齐 */
private val HOME_MARGIN = 18.dp

/** 摄像头区固定高度 */
private val HOME_CAMERA_HEIGHT = 200.dp

/** 状态行高度 */
private val HOME_STATUS_HEIGHT = 48.dp

/** 垂直间距（状态行 / 摄像头 / 按钮行之间） */
private val HOME_GAP = 10.dp

/** 首页速度 / 语音按钮直径 */
private val HOME_SPEED_SIZE = 44.dp
private val HOME_VOICE_SIZE = 44.dp

/** 首页两个轮盘直径（方向 / 云台同尺寸） */
private val HOME_WHEEL_SIZE = 120.dp

/** 状态行里"信号差"的红线 */
private const val SIGNAL_POOR_THRESHOLD = 30

/**
 * 首页根 Composable。
 *
 * @param onOpenDetail 进详细操控页（摄像头整块点击触发）
 */
@Composable
fun HomeScreen(viewModel: MainViewModel, onOpenDetail: () -> Unit) {

    val status by viewModel.status.collectAsState()
    val message by viewModel.message.collectAsState()
    // 拍照结果（0x93）：成功后弹窗显示，照片由 App 直连副板 HTTP 拉取。
    val photo by viewModel.photoResult.collectAsState()
    // 相册（2026-11-28）：每拍到一张就入库，这里订阅列表给入口角标与全屏相册用。
    val photos by viewModel.photos.collectAsState()
    var albumOpen by rememberSaveable { mutableStateOf(false) }
    // 语音按钮两种模式（见 VoiceMode）：
    //   PHONE（默认）= 手机采音 → UDP 8888 → 主板喇叭；开麦前先发 0xD4[2] 打断 AI 播报；
    //   DEVICE       = 只发 0xD4[0]/[1] 让设备自己录音，App 不占麦克风。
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
    // 生命周期回调只在首次组合时注册，用 rememberUpdatedState 取最新的开关与关闭动作
    val voiceOnNow by rememberUpdatedState(voiceOn)
    val stopVoiceNow by rememberUpdatedState(stopVoice)

    // 离开首页 / 切后台时关闭语音，避免麦克风在后台一直开着。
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
    // 控制模式（2026-11-28）：false=轮盘（默认，连续向量）；true=八向键（前后/转向两分量，含斜向）。
    // 两种模式下发的是同一种帧（0xEB 向量），切模式不改变协议，只改变取值方式。
    var dpadMode by rememberSaveable { mutableStateOf(false) }
    // 云台模式（2026-11-28）：false=轮盘（0xEC 矢量）；true=四向键（0xE5/0xE6 绝对角 ±1°）。
    var gimbalDpadMode by rememberSaveable { mutableStateOf(false) }

    val onToggleVoice: () -> Unit = {
        if (voiceMode == VoiceMode.PHONE) {
            if (phoneOn) {
                viewModel.stopVoice()
            } else {
                // 先打断 AI 播报（barge-in），再开手机采音；权限被拒不静默失败
                viewModel.sendCommand(M.CMD_VOICE_CONTROL, M.VOICE_CTL_ABORT)
                if (viewModel.hasVoicePermission()) {
                    viewModel.startVoice()
                } else {
                    viewModel.reportVoicePermissionDenied()
                }
            }
        } else {
            val next = !deviceVoiceOn
            val param = if (next) M.VOICE_CTL_START else M.VOICE_CTL_STOP
            if (viewModel.sendCommand(M.CMD_VOICE_CONTROL, param)) {
                deviceVoiceOn = next
            }
        }
    }

    Column(modifier = Modifier.fillMaxSize()) {

        // ==================== 1. 状态行：标题栏下，圆角矩形底 ====================
        HomeStatusRow(
            status = status,
            modifier = Modifier
                .fillMaxWidth()
                .padding(start = HOME_MARGIN, end = HOME_MARGIN, top = HOME_GAP)
                .height(HOME_STATUS_HEIGHT)
                .clip(RoundedCornerShape(12.dp))
                .background(MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.45f))
                .padding(horizontal = 12.dp)
        )

        // ==================== 1.1 视觉摘要（仅在收到 0x94 后出现）====================
        // DAT_VISION(0x94)：副板视觉结果，事件型；没收到就不占位置。
        status.vision?.let { vision ->
            Text(
                text = if (vision.detected) {
                    "视觉：${M.visionClsName(vision.cls)} ×${vision.count}"
                } else {
                    "视觉：未检出"
                },
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.padding(start = HOME_MARGIN, end = HOME_MARGIN, top = 4.dp)
            )
        }

        // ==================== 1.5 小智绑定验证码（仅在设备上报 0x8D 后出现）====================
        // 六位码来自 OTA 的 activation.code，设备侧产生；用户要在 xiaozhi.me 控制台输入它完成绑定。
        // 放在首页最显眼的位置，收到即常驻，点一下复制，不必再进「调试 → 详细数据」找。
        status.aiActivationCode?.takeIf { it.isNotBlank() }?.let { code ->
            ActivationBanner(
                code = code,
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(start = HOME_MARGIN, end = HOME_MARGIN, top = HOME_GAP)
            )
        }

        // ==================== 2. 摄像头 200dp（左右 18dp，画面上不放按钮） ====================
        CameraBlock(
            url = status.videoStreamUrl,
            modifier = Modifier
                .fillMaxWidth()
                .padding(start = HOME_MARGIN, end = HOME_MARGIN, top = HOME_GAP)
                .height(HOME_CAMERA_HEIGHT),
            onOpenDetail = onOpenDetail
        )

        // ==================== 3. 速度 + 拍照/相册：摄像头下方独立一行，不压画面 ====================
        // 2026-11-28：语音挪到页面底部；拍照紧挨相册左侧、固定 8dp 间距，整组靠右。
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(start = HOME_MARGIN, end = HOME_MARGIN, top = HOME_GAP)
                .height(HOME_SPEED_SIZE),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically
        ) {
            GearBarPicker(
                gear = gear,
                expanded = gearMenuOpen,
                onExpandedChange = { gearMenuOpen = it },
                onSelect = {
                    gear = it
                    gearMenuOpen = false
                },
                buttonSize = HOME_SPEED_SIZE,
                // 首页是浅色底：用暗色样式，否则透明白风格=白底白字，等于看不见
                dark = true
            )
            // 拍照（0xCC）在相册左边，间距 8dp（2026-11-28 布局调整）。
            Row(
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically
            ) {
                PhotoCircleButton(
                    size = HOME_SPEED_SIZE,
                    onClick = { viewModel.capturePhoto() },
                    onLongClick = { viewModel.queryPhotoStatus() },
                    dark = true
                )
                // 相册入口（2026-11-28）：显示已入库张数，点开全屏相册。
                AlbumButton(
                    count = photos.size,
                    size = HOME_SPEED_SIZE,
                    dark = true,
                    onClick = { albumOpen = true }
                )
            }
        }

        // ==================== 4. 方向轮盘 + 云台轮盘（并排、同尺寸、暗色）====================
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(start = HOME_MARGIN, end = HOME_MARGIN, top = HOME_GAP)
                .weight(1f),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.Top
        ) {
            WheelUnit(caption = "方向") {
                // 2026-11-28：轮盘 / 四向键由右下角切换按钮决定，两者都发 0xEB 向量帧。
                if (dpadMode) {
                    DriveDpad(
                        size = HOME_WHEEL_SIZE,
                        gear = gear,
                        viewModel = viewModel,
                        dark = true
                    )
                } else {
                    JoystickDrive(
                        size = HOME_WHEEL_SIZE,
                        gear = gear,
                        viewModel = viewModel,
                        dark = true
                    )
                }
            }
            WheelUnit(caption = "云台") {
                // 2026-11-28：云台也支持切换 —— 轮盘（0xEC 矢量）/ 四向键（0xE5/0xE6 绝对角 ±1°）。
                if (gimbalDpadMode) {
                    GimbalDpad(
                        panDeg = status.gimbalPanDeg,
                        tiltDeg = status.gimbalTiltDeg,
                        onPan = {
                            if (!viewModel.sendGimbalPan(it)) viewModel.notifyCommandDropped()
                        },
                        onTilt = {
                            if (!viewModel.sendGimbalTilt(it)) viewModel.notifyCommandDropped()
                        },
                        size = HOME_WHEEL_SIZE,
                        dark = true
                    )
                } else {
                    GimbalJoystick(
                        size = HOME_WHEEL_SIZE,
                        onVector = { pan, tilt ->
                            if (!viewModel.sendGimbalVector(pan, tilt)) viewModel.notifyCommandDropped()
                        },
                        onStop = {
                            if (viewModel.canSendCommand()) viewModel.sendGimbalVector(0, 0)
                        },
                        dark = true
                    )
                }
            }
        }

        // 模式切换（2026-11-28，右下角竖排两个圆形按钮）：
        // 上面 = 方向（八向键 ⇄ 轮盘），下面 = 云台（四向键 ⇄ 轮盘）；只切按键形态，不改帧类型。
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(start = HOME_MARGIN, end = HOME_MARGIN, top = 6.dp),
            horizontalArrangement = Arrangement.End
        ) {
            Column(
                horizontalAlignment = Alignment.End,
                verticalArrangement = Arrangement.spacedBy(8.dp)
            ) {
                ModeToggleButton(
                    active = dpadMode,
                    glyph = if (dpadMode) "✥" else "◎",
                    description = if (dpadMode) "方向：八向键，点击切回轮盘" else "方向：轮盘，点击切八向键",
                    onClick = { dpadMode = !dpadMode }
                )
                ModeToggleButton(
                    active = gimbalDpadMode,
                    glyph = if (gimbalDpadMode) "✛" else "◎",
                    description = if (gimbalDpadMode) "云台：四向键，点击切回轮盘" else "云台：轮盘，点击切四向键",
                    onClick = { gimbalDpadMode = !gimbalDpadMode }
                )
            }
        }

        // 0x91 DAT_GIMBAL：固件回报的当前命令角度，摆好姿态后可直接读数设初始位
        status.gimbalPanDeg?.let { pan ->
            val tilt = status.gimbalTiltDeg
            if (tilt != null) {
                Text(
                    text = "云台角度：水平 ${pan}° / 俯仰 ${tilt}°",
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(
                        start = HOME_MARGIN,
                        end = HOME_MARGIN,
                        top = 4.dp
                    )
                )
            }
        }

        // 语音开关（2026-11-28）：圆形改为圆角矩形，固定放首页底部、水平居中。
        // 2026-11-29：语音胶囊左侧加「喇叭」按钮（0xD6 CMD_SPEAKER_PLAY，长短鸣由固件实现）。
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(top = 10.dp, bottom = 10.dp),
            horizontalArrangement = Arrangement.Center,
            verticalAlignment = Alignment.CenterVertically
        ) {
            HornCircleButton(
                size = HOME_VOICE_SIZE,
                dark = true,
                onClick = {
                    viewModel.sendCommand(M.CMD_SPEAKER_PLAY, M.SPEAKER_PLAY_SHORT)
                }
            )
            Spacer(Modifier.size(12.dp))
            VoicePillButton(
                on = voiceOn,
                onClick = onToggleVoice,
                dark = true,
                width = 150.dp,
                height = HOME_VOICE_SIZE
            )
        }

        // 相册（2026-11-28）：三列缩略图 + 点开大图
        if (albumOpen) {
            AlbumScreen(photos = photos, onDismiss = { albumOpen = false })
        }

        // 拍照结果弹窗（0x93）：失败给原因；成功后直连副板 HTTP 拉原图并展示。
        photo?.let { result ->
            PhotoResultDialog(
                result = result,
                onDismiss = { viewModel.consumePhotoResult() }
            )
        }
    }
}

/** 圆形模式切换键（2026-11-28）：上面切方向、下面切云台，只改按键形态不改帧类型 */
@Composable
private fun ModeToggleButton(
    active: Boolean,
    glyph: String,
    description: String,
    onClick: () -> Unit
) {
    // 圆形切换键（2026-11-28）：激活时实心高亮，未激活时描边空心。
    Box(
        modifier = Modifier
            .size(44.dp)
            .clip(CircleShape)
            .background(
                if (active) MaterialTheme.colorScheme.primary.copy(alpha = 0.18f)
                else MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.55f)
            )
            .border(
                width = 1.5.dp,
                color = if (active) MaterialTheme.colorScheme.primary
                else MaterialTheme.colorScheme.outline.copy(alpha = 0.5f),
                shape = CircleShape
            )
            .clickable(onClickLabel = description) { onClick() },
        contentAlignment = Alignment.Center
    ) {
        Text(
            text = glyph,
            style = MaterialTheme.typography.titleMedium,
            color = if (active) MaterialTheme.colorScheme.primary
            else MaterialTheme.colorScheme.onSurfaceVariant
        )
    }
}

// ======================================================================
//  小智绑定验证码（六位）
// ======================================================================

/**
 * 设备上报的六位绑定验证码。
 *
 * 来源链：副/主固件 OTA 响应 `activation.code` → `DAT_AI_ACTIVATION(0x8D)` → `status.aiActivationCode`。
 * 只在码非空时渲染；点整块即复制，用户切到 xiaozhi.me 控制台粘贴即可。
 * 没有码就不出现（未联网、已绑定、OTA 失败都表现为不显示，不占用首页空间）。
 */
@Composable
private fun ActivationBanner(code: String, modifier: Modifier = Modifier) {
    val clipboard = LocalClipboardManager.current
    val context = LocalContext.current
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(12.dp))
            .background(Color(0xFFFFF3E0))
            .clickable {
                clipboard.setText(AnnotatedString(code))
                Toast.makeText(context, "验证码已复制：$code", Toast.LENGTH_SHORT).show()
            }
            .padding(horizontal = 14.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Column(Modifier.weight(1f)) {
            Text(
                "小智绑定验证码",
                style = MaterialTheme.typography.labelMedium,
                fontWeight = FontWeight.SemiBold,
                color = Color(0xFF8A5A00)
            )
            Text(
                "在 xiaozhi.me 控制台「添加设备」输入，点此复制",
                style = MaterialTheme.typography.labelSmall,
                color = Color(0xFF8A5A00).copy(alpha = 0.75f)
            )
        }
        Text(
            text = code,
            style = MaterialTheme.typography.headlineSmall,
            fontWeight = FontWeight.Bold,
            letterSpacing = 4.sp,
            color = Color(0xFF5C3B00)
        )
    }
}

/** 轮盘 + 下方小标题（两个轮盘看起来一样，需要文字区分方向 / 云台） */
@Composable
private fun WheelUnit(caption: String, content: @Composable () -> Unit) {
    Column(horizontalAlignment = Alignment.CenterHorizontally) {
        content()
        Spacer(Modifier.height(6.dp))
        Text(
            text = caption,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant
        )
    }
}

// ======================================================================
//  状态行（48dp）
// ======================================================================

/**
 * 标题栏与摄像头之间的状态行。
 *
 * 左：WiFi（图标 + 百分比），靠左；
 * 右：前方障碍距离、速度 `x.x m/s`、电量（图标 + 百分比）。
 *
 * 更新来源（无数据时显示「—」占位，不写死灰字）：
 * - WiFi 百分比：由 DAT_WIFI_STATUS 的 RSSI（dBm）换算 → `status.wifiRssi`
 * - 电量：DAT_BAT 电压换算出的百分比 → `status.battery`
 * - 速度：DAT_WHEEL 单路轮速换算 → `status.speed`
 * - 障碍距离：DAT_US(0x81) 原始 cm → `status.obstacleDistance`（固件未接入时保持 null）
 */
@Composable
private fun HomeStatusRow(status: CarStatus, modifier: Modifier = Modifier) {
    val wifiPercent: Int? = status.wifiRssi?.let { rssiToPercent(it) }
    // 2026-11-27：判断依据从「百分比 > 0」改成「电压 > 0」。
    // 原来电池真的低到 6.0 V（换算正好 0%）时会被当成「没数据」显示「—」；
    // 收到过 DAT_BAT（电压 > 0）就一定是真实数据，0% 也要如实显示。
    val batteryPercent: Double? = status.battery.takeIf { status.batteryVoltage > 0.0 }
    val speed: Double? = status.speed.takeIf { status.connected }

    Row(
        modifier = modifier,
        verticalAlignment = Alignment.CenterVertically
    ) {
        // ---- 左：WiFi ----
        SignalItem(
            icon = Icons.Filled.Wifi,
            percent = wifiPercent,
            description = "WiFi 信号"
        )

        Spacer(Modifier.weight(1f))

        // ---- 右：障碍距离 + 速度 + 电量 ----
        val obstacle = status.obstacleDistance
        Text(
            text = obstacle?.let { "障碍 $it cm" } ?: "障碍 —",
            style = MaterialTheme.typography.labelLarge,
            color = if (obstacle == null) {
                MaterialTheme.colorScheme.onSurfaceVariant
            } else {
                MaterialTheme.colorScheme.onSurface
            }
        )
        Spacer(Modifier.size(10.dp))
        Text(
            text = speed?.let { "%.1f m/s".format(it) } ?: "—",
            style = MaterialTheme.typography.labelLarge,
            color = if (speed == null) {
                MaterialTheme.colorScheme.onSurfaceVariant
            } else {
                MaterialTheme.colorScheme.onSurface
            }
        )
        Spacer(Modifier.size(10.dp))
        BatteryItem(percent = batteryPercent)
    }
}

/** WiFi 信号一项：图标 + 百分比。0 或无数值灰，良好白，差红 */
@Composable
private fun SignalItem(icon: ImageVector, percent: Int?, description: String) {
    val color = when {
        percent == null || percent <= 0 -> MaterialTheme.colorScheme.onSurfaceVariant
        percent < SIGNAL_POOR_THRESHOLD -> MaterialTheme.colorScheme.error
        else -> MaterialTheme.colorScheme.onSurface
    }
    Row(verticalAlignment = Alignment.CenterVertically) {
        Icon(
            imageVector = icon,
            contentDescription = description,
            tint = color,
            modifier = Modifier.size(18.dp)
        )
        Spacer(Modifier.size(4.dp))
        Text(
            text = if (percent == null || percent <= 0) "—" else "$percent%",
            style = MaterialTheme.typography.labelLarge,
            color = color
        )
    }
}

/** 电量一项：<15% 红、15~20% 橙、20~50% 蓝、其余白 */
@Composable
private fun BatteryItem(percent: Double?) {
    val color = when {
        percent == null -> MaterialTheme.colorScheme.onSurfaceVariant
        percent < 15.0 -> MaterialTheme.colorScheme.error
        percent < 20.0 -> Color(0xFFFF9800)
        percent < 50.0 -> Color(0xFF2196F3)
        else -> MaterialTheme.colorScheme.onSurface
    }
    Row(verticalAlignment = Alignment.CenterVertically) {
        Icon(
            imageVector = Icons.Filled.BatteryFull,
            contentDescription = "电量",
            tint = color,
            modifier = Modifier.size(18.dp)
        )
        Spacer(Modifier.size(4.dp))
        Text(
            text = percent?.let { "${it.roundToInt()}%" } ?: "—",
            style = MaterialTheme.typography.labelLarge,
            color = color
        )
    }
}

/** dBm → 0~100 百分比：-100dBm 及以下算 0，-40dBm 及以上算 100 */
private fun rssiToPercent(rssi: Int): Int =
    ((rssi + 100) * 100 / 60).coerceIn(0, 100)

// ======================================================================
//  摄像头区
// ======================================================================

/**
 * 摄像头区（200dp）：副板 MJPEG 连续流 + 整块点击进详细操控页。
 *
 * 播放实现与详细操控页共用 [MjpegVideo]，这里只负责定尺寸、裁圆角、接地址。
 * 无地址 / 连不上时由 [MjpegVideo] 显示占位与重连提示，不出现黑屏。
 */
@Composable
private fun CameraBlock(
    url: String?,
    modifier: Modifier,
    onOpenDetail: () -> Unit
) {
    Box(
        modifier = modifier
            .clip(RoundedCornerShape(16.dp))
            .background(Color(0xFF1C1C1E))
            // 不画涟漪，保持视频画面干净
            .clickable(
                interactionSource = remember { MutableInteractionSource() },
                indication = null,
                onClick = onOpenDetail
            )
    ) {
        MjpegVideo(
            url = url,
            modifier = Modifier.fillMaxSize(),
            contentScale = ContentScale.Crop
        )
    }
}

// 首页的操控已全部由「速度 + 语音 + 方向/云台双轮盘」承担，
// 发送链路仍是详细操控页那一套（JoystickDrive → ThrottledSender → sendMoveVector）。

/**
 * 首页拍照按钮（0xCC）。
 *
 * 不覆盖摄像头画面（原设计“画面上不放按钮”保持不变），放在「速度 + 语音」那一行最右侧，
 * 与语音按钮同尺寸、同配色。点击只发命令，照片由副板 WiFi 直连拉取。
 */
@OptIn(androidx.compose.foundation.ExperimentalFoundationApi::class)
@Composable
private fun PhotoCircleButton(
    size: Dp,
    onClick: () -> Unit,
    onLongClick: () -> Unit = {},
    dark: Boolean = true
) {
    val bg = if (dark) Color(0xFF2B2B2B) else MaterialTheme.colorScheme.surfaceVariant
    val fg = if (dark) Color.White else MaterialTheme.colorScheme.onSurface
    Box(
        modifier = Modifier
            .size(size)
            .clip(CircleShape)
            .background(bg)
            .combinedClickable(onClick = onClick, onLongClick = onLongClick),
        contentAlignment = Alignment.Center
    ) {
        Text("拍", color = fg, fontSize = 15.sp, fontWeight = FontWeight.Bold)
    }
}

/**
 * 首页喇叭按钮（2026-11-29）：发 `0xD6 CMD_SPEAKER_PLAY`，参数 0 = 短鸣。
 *
 * 与语音胶囊同高、同暗色风格；喇叭由车端功放出声，App 只发命令。
 */
@Composable
private fun HornCircleButton(
    size: Dp,
    onClick: () -> Unit,
    dark: Boolean = true
) {
    val bg = if (dark) Color(0xFF2B2B2B) else MaterialTheme.colorScheme.surfaceVariant
    val fg = if (dark) Color.White else MaterialTheme.colorScheme.onSurface
    Box(
        modifier = Modifier
            .size(size)
            .clip(CircleShape)
            .background(bg)
            .clickable(onClick = onClick),
        contentAlignment = Alignment.Center
    ) {
        Icon(
            imageVector = Icons.Filled.Campaign,
            contentDescription = "播放喇叭",
            tint = fg,
            modifier = Modifier.size(22.dp)
        )
    }
}

/**
 * 拍照结果弹窗（0x93 DAT_PHOTO_RESULT）。
 *
 * - 失败：显示原因码（0xFE 主板超时 / 0xFF 副板离线 / 4 抓拍失败 / 5 忙 / 6 不支持）；
 * - 成功：用 [videoIp]:[videoPort] 直连副板 `http://<ip>:<port>/photo/<id>` 拉原图，
 *   展示后可「保存」到系统相册（Pictures/JiangLing）。
 * 照片本体不经主板/串口，这是链路设计的硬约束。
 */
@Composable
private fun PhotoResultDialog(
    result: DeviceDataCenter.PhotoResult,
    onDismiss: () -> Unit
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    var bitmap by remember(result.photoId) { mutableStateOf<Bitmap?>(null) }
    var error by remember(result.photoId) { mutableStateOf<String?>(null) }
    var saving by remember { mutableStateOf(false) }

    val photoUrl = if (result.ok && result.photoId != 0L && result.port != 0) {
        "http://${result.ip}:${result.port}/photo/${result.photoId}"
    } else {
        null
    }

    LaunchedEffect(photoUrl) {
        if (photoUrl == null) return@LaunchedEffect
        error = null
        val decoded = withContext(Dispatchers.IO) {
            runCatching {
                val conn = URL(photoUrl).openConnection()
                conn.connectTimeout = 4000
                conn.readTimeout = 8000
                conn.getInputStream().use { BitmapFactory.decodeStream(it) }
            }.getOrNull()
        }
        if (decoded == null) {
            error = "照片下载失败（副板 HTTP 不可达）"
        } else {
            bitmap = decoded
        }
    }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = {
            Text(
                when {
                    result.inFlight -> "拍照进行中"
                    result.ok -> "拍照成功"
                    else -> "拍照失败"
                }
            )
        },
        text = {
            Column {
                when {
                    result.inFlight -> Text("正在拍照，请稍候…拍完会自动弹出结果")
                    !result.ok -> Text(photoErrorText(result.err))
                    photoUrl == null -> Text("缺少副板视频地址，无法拉取照片")
                    bitmap != null -> Image(
                        bitmap = bitmap!!.asImageBitmap(),
                        contentDescription = "拍照结果",
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(max = 360.dp),
                        contentScale = ContentScale.Fit
                    )
                    error != null -> Text(error!!)
                    else -> Text("正在下载照片…")
                }
                if (result.ok) {
                    Text(
                        text = "分辨率 ${result.width}×${result.height} / ${result.bytes / 1024} KB",
                        style = MaterialTheme.typography.labelSmall,
                        modifier = Modifier.padding(top = 8.dp)
                    )
                }
            }
        },
        confirmButton = {
            if (bitmap != null) {
                TextButton(
                    enabled = !saving,
                    onClick = {
                        val captured = bitmap ?: return@TextButton
                        saving = true
                        scope.launch {
                            val ok = withContext(Dispatchers.IO) {
                                savePhotoToGallery(context, captured)
                            }
                            saving = false
                            Toast.makeText(
                                context,
                                if (ok) "已保存到相册 Pictures/JiangLing" else "保存失败",
                                Toast.LENGTH_SHORT
                            ).show()
                        }
                    }
                ) {
                    Text(if (saving) "保存中…" else "保存")
                }
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("关闭") }
        }
    )
}

/** 0x9A 的错误码 → 可读原因；与 命令.md 的 err 表一一对应。 */
private fun photoErrorText(err: Int): String = when (err) {
    1 -> "对焦失败，可对准目标重试"
    2 -> "副板内存不足"
    3 -> "JPEG 编码失败"
    4 -> "副板忙（上一张未完成/视频切换中）"
    5 -> "摄像头未就绪"
    6 -> "图 ID 已失效，请重拍"
    7 -> "主板等待副板回执超时"
    8 -> "副板离线"
    9 -> "副板地址未知"
    else -> "拍照失败（$err）"
}

/** 把 Bitmap 写入系统相册 Pictures/JiangLing（minSdk 36，无需存储权限）。 */
private fun savePhotoToGallery(context: Context, bitmap: Bitmap): Boolean = runCatching {
    val values = ContentValues().apply {
        put(MediaStore.Images.Media.DISPLAY_NAME, "JiangLing_${System.currentTimeMillis()}.jpg")
        put(MediaStore.Images.Media.MIME_TYPE, "image/jpeg")
        put(MediaStore.Images.Media.RELATIVE_PATH, "Pictures/JiangLing")
    }
    val uri = context.contentResolver.insert(
        MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values
    ) ?: return false
    context.contentResolver.openOutputStream(uri)?.use { out ->
        bitmap.compress(Bitmap.CompressFormat.JPEG, 95, out)
    } ?: return false
    true
}.getOrDefault(false)

