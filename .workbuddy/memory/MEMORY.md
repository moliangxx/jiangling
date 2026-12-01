# 江灵项目长期记忆

## 项目定位
ESP32-S3 智能小车，单仓库管理：Android 控制端（Kotlin + Compose）、主板固件（PlatformIO / Arduino）、副板、硬件/协议文档。

## 目录与职责
- `index/`：唯一文档区。协议权威文档在 `index/江灵通信协议/`，硬件在 `index/硬件配置/`，选型背景在 `index/项目策略/`，`index/diagrams/` 图纸保持原位。
- `JiangLing_app/`：Android App。入口 `MainActivity.kt`，核心 `data/MainViewModel.kt`，帧编解码 `ble/FrameCodec.kt`，网络 `net/WifiLink.kt` / `BoardDiscovery.kt`，UI 在 `main/`。
- `JiangLing_ctrl/`：主板固件，`platformio.ini`（ESP32-S3-DevKitC-1 / Arduino / **16 MB 分区 `partitions_16MB.csv`**，实物 N16R8），入口 `src/main.cpp`；协议/引脚在 `src/config/{Protocol.h,Pin.h}`，通信在 `src/comm/{cmd,dat,log,wifi,subBoard}`，其余 `src/{ai,audio,motion,screen,sensor}`。**旧记忆里的 `src/base`、`src/main/*`、`m.h` 路径均已失效。**
- `JiangLing_vedio_idf/`：副板固件（ESP-IDF），**有实质源码**——`src/` 下 12 个文件约 1706 行（`main.c`、`camera_http.c`、`peer_link.c`、`wifi_sta.c`、`app_state.c`、`board_pins.h`），另有 764 个 `managed_components/` 第三方组件；由 2026-11-29 的 checkpoint 提交 `0616d1d` 从 `feat/idf-vision` 分支带入。**旧记忆「副板只剩构建缓存、无源码」是错的，已纠正。**
- `JiangLing_vedio/`、`JiangLing_motor_test/`、`JiangLing_servo_test/`：只有占位或构建缓存，无实质源码。

## 现行架构口径（2026-11）
- BLE 已整体取消，WiFi 是唯一控制通道；上电默认 STA 连手机热点 `jianglingAPP / 31957172yz`，AP 仅兜底配网（`192.168.4.1`），凭据只存 RAM、不持久化。
- App → 主板命令走 UDP 8081（V21 帧 `AA|SEQ|TYPE|LEN|PAYLOAD|CRC8`，一包一帧）；ACK/LOG/DAT 走 TCP 8080；发现广播 UDP 8082 复用 `0x87`；双向语音 UDP 8888。视频规划为副板直推手机 WS 81。
- 优先级：移动/云台命令 > 手机语音 > 数据/日志/遥测 > 视频 > AI 问答。断链即停车 + 300 ms 命令看门狗两层保护。
- AI 通道：固件已有 OTA + WSS + PCM 上下行 + 字幕（`src/ai/AiLink.cpp`），Opus、唤醒词、两级门控未接。

## DAT 推送结构（2026-11-29 收束）
- `src/comm/dat/OneShotDataPublisher`：一次性/会话态——主板内存 0x90、AI 信息（0x8B/0x8C/0x8D）、副板内存 0x8A、主板地址 0x87、副板地址 0x88、静态轮 0x83~0x85/0x92；含稳定推送开关状态机（广播期 1 s/轮 → App 确认后变化即推）。
- `src/comm/dat/TelemetryDataPublisher`：持续遥测——电量 **30 s**、红外测速 **500 ms**（沿用）、超声 **1 s**、云台 100 ms、WiFi 心跳 5 s；边沿阈值与最小间隔不变。
- 两者统一由 `CommandManager::update()` 调度，`begin()/reset()/sendInfoRound()` 由 CommandManager 与 `Wifi.cpp` 握手路径调用；**CommandManager 不再持有任何 DAT 状态**。TYPE/LEN/帧格式/`PROTOCOL_VERSION=23` 均未变。
- 编译验证：`pio run -d JiangLing_ctrl -e esp32-s3-jiangling` PASS，Flash 上限 `0x8F0000`（9.44 MB），RAM 33.5% / Flash 16.3%。

## 当前落地状态
- 固件：WiFi/Cmd/运动/云台/屏幕/音频/录音/语音 UDP 8888 已实现；副板通信、视频推流、命令转发仍是规划。
- App：控制/命令/日志/配网 UI 已实现；`voice/VoiceCallManager.kt` 只是本机麦克风采集，尚未接 UDP 8888 对讲。

## 移动命令执行链路（2026-11-30 优化定稿）
- **控制频率**：App `ThrottledSender` 节拍 `SEND_PERIOD_MS=50L` = **20 Hz**（历史注释/协议文档写 40 ms 是笔误）；固件 `VECTOR_HOLD_MS=120 ms` 无新帧自停；电机 PWM 20 kHz/10 bit。
- **命令栈保留、不去除**：`Command::add()`（Cmd.cpp）是同步分派器而非队列——校验/去重（64 条 SEQ 窗口）/DAT_ACK 入队后，同一调用栈同步回调 handler，零排队。动作类（0xEB/0xEC/0xE0/0xE5/0xE6）经 `_motionHandler` 直连 MotionManager，其余经 `_handler` 到 CommandManager。只要不往里加阻塞，这套设计就是低延迟的。
- **0xEB/0xEC 收帧即执行**：`MotionManager::execute()` 收到帧就同步合成并写电机/舵机，无缓存无节拍。已删除 `_movePending`/`_gimbalPending`/`VECTOR_APPLY_MS=20` 等落地节拍机制；`update()` 只做 120 ms 超时停车。N 帧写 N 次、最后一帧胜出，语义等价旧「最新覆盖」但延迟为 0。
- **高频日志必须节流**：`logRxFrame()` 对流式帧（0xEB/0xEC）500 ms 节流短格式——115200 串口阻塞打印在 20 Hz 下会拖慢主循环、吃掉收帧即执行的收益。逐帧取证走 `MOTOR seq=.. rx=..` 文本日志（200 ms 变化节流，TCP 无线通道）。新增高频 CMD 路径时牢记这条。
- **后退单轮排查（2026-12-01 修正）**：代码层前进/后退完全对称，无 bug。用户"接线坏应该前进也单轮"的质疑成立。自洽解释：右轮 IN1=GPIO2 在需要**高电平**（后退）时拉不起来 → `IN1=0/IN2=0` 刹车（前进时 IN1 本就该低，恰好正常）。完整分析+取证见 `index/项目策略/09-后退单轮排障.md`。**当前保持 GPIO2 默认引脚不动**，勿凭猜测改 `MOTOR_RIGHT_INVERT=1` 或换脚。取证先看 App 日志的 `PINS ... R1=<duty>/2:<电平>/42:../41:..`，`2:0` 即坐实 GPIO2 拉不高。

## App 命令记录与日志（2026-12-01）
- **命令发送即入库、回复回填**：`recordSentCommand()` 每条发出即写 Room，`0x8E/0x8F` 按 `(seq,kindType)` 回填 reply。**流式帧不再节流**（原 300ms 节流会把短促点按的移动帧吞掉、只剩 0xE0 停止——"列表全是停止"根因），`recordStreamingCommand` 已退化为直接调 `recordSentCommand`。详情页 `CmdCompose.CommandItem` 只显示 5 项：原始命令码/中文含义/序列号/入库时间/回复信息（无角色标签）。
- **固件日志**：启动 `[BOOT]` 里程碑在 main.cpp 累积到 `g_bootSummary[320]`（`bootSummaryText()`），`onClientAttached()` 清 Log 后以一条文本日志入队，握手成功后 App 可见（解决"拔串口看不到启动过程"）。`-DLOG_BACKFILL_ENABLE=0` 锁定不补发。两端编码均 UTF-8，未动字库。
- **命令速查表** `CommandReferenceCompose.kt` 已按协议 23 全量刷新（含 0xEB/0xEC、拍照、WiFi 列表；删废弃 0xE1~E4）。

## 维护约定
- 协议改动先改 `index/江灵通信协议/` 七份分册（总览/命令/回复/数据/日志/语音/操控），再改 `Protocol.h` 和代码；App/固件侧不放协议副本。
- 引脚改动以 `index/硬件配置/05-接线文档.md` 头部列出的代码清单为准（`src/config/Pin.h`、`src/audio/AudioBus.h`、`src/motion/{Motor.cpp,ServoControl.h}`、`src/sensor/{Sensor.h,Ultrasonic.h}`、`src/comm/subBoard/PeerLink.h`），另同步 `index/diagrams/接线图.svg`；`01-硬件配置文档.md` 不放引脚表。旧「五处 `src/base/m.h`」口径已失效。现行引脚：电压 GPIO8、测速 GPIO38、超声 TRIG=40 / ECHO=39。
- 策略性「为什么」写进 `index/项目策略/`，不要写回协议分册；SVG 图纸按功能分区维护。
- `partitions_16MB.csv` 必须保持**纯 ASCII**（注释也用英文）：PlatformIO 的 `_parse_partitions` 在 Windows 用系统默认编码 GBK 读 CSV，中文注释（UTF-8）会在 `checkprogsize` 阶段触发 `UnicodeDecodeError: 'gbk' codec can't decode byte 0x9a`；UTF-8 BOM 则会让首行表头被当数据行。两种坑都踩过，现已修好。
- **16MB 分区表改动的烧录两步**：`pio run -t upload`（bootloader+partitions+firmware）+ `pio run -t uploadfs`（字库到 spiffs 新偏移 0x900000）。`upload` 不含 SPIFFS，全片擦除后不 uploadfs 会 `SPIFFS mount failed -10025`、屏幕停字体错误页。排障看 COM3 `[BOOT]` 里程碑；`image at 0x10000 invalid magic` = firmware 没烧进去（重烧 upload 即可）。board json 仍显示 N8/8MB 描述但固件头已编码 16MB，无害。
- 遗留：`Sensor.h/cpp`、`main.cpp`、`Protocol.h`、`Ultrasonic.h` 等历史**注释**仍写旧引脚 GPIO15 / 9/10（代码实值已是 38 / 40 / 39），尚未批量清理。
