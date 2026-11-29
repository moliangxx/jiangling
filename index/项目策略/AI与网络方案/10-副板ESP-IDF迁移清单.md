# 副板 ESP-IDF 迁移清单（M2 前置）

> 适用对象：副板 `JiangLing_vedio_idf`（ESP32-S3 N16R8 + OV3660）。2026-11-26 起副板只保留本工程，原 Arduino 工程 `JiangLing_vedio` 已删除；下文的「Arduino 基线」只作迁移历史保留。
> 关联文档：[07-副板视觉与AI工具调用方案](07-副板视觉与AI工具调用方案.md)（§6 里程碑、§7.1 分区评审）、[09-AI工具调用规范](09-AI工具调用规范.md)
> 文档性质：**迁移前的核对清单**。按用户要求，先出清单并确认，**确认后才动代码**。
> 核实口径：`【源码】`= 直接读 `JiangLing_vedio_idf/src/`（迁移前读的是 Arduino 版 `JiangLing_vedio/src/main.cpp`，该工程已于 2026-11-26 删除）；`【组件】`= 乐鑫组件注册表；`【待核实】`= 尚未验证，落地时必须实测。
> 版本：v0.1（2026-11-15）

---

## 0. 结论速览

| # | 结论 |
| --- | --- |
| 1 | 迁移范围**比预想小**：`httpd`、`esp_camera` 本来就是 IDF API，不用改；真正要重写的是 **WiFi 状态机、UDP 广播、板间 UART、Preferences、`ESP.getXxx` 系列** |
| 2 | 现有 `main.cpp` 约 700 行、**13 个函数**，按职责拆成 5 个模块即可，业务逻辑（帧格式、引脚、分辨率、状态位）**逐字节保留** |
| 3 | 迁移必须**分两步**：① 先迁出「和 Arduino 完全等价」的副板守护进程并验收；② 再接 ESP-DL。**不许一步到位** |
| 4 | 分区改动（app 4 MiB / model 8 MiB / spiffs 3.875 MiB、取消 `app1`）与迁移是**两件独立的事**，先改分区再迁框架，避免两个变量同时变 |
| 5 | 最大风险是 **Octal PSRAM 的 `sdkconfig` 配置**（`CONFIG_SPIRAM_MODE_OCT`）：配错会直接起不来或 PSRAM 变 0，必须先验证 |
| 6 | ESP-DL / ESP-WHO 组件版本与 Arduino core 无关，切 IDF 后不受 ABI 约束；具体版本号落地时以组件注册表实际可用版本为准【待核实】 |
| 7 | 回滚路径：保留当前 Arduino 工程与 `.pio/build` 产物，IDF 工程另起目录，不覆盖原文件 |

---

## 1. 现状清点（迁移的真实起点）

### 1.1 函数级清单

| # | 函数 | 行数区间 | 职责 | 迁移动作 |
| --- | --- | --- | --- | --- |
| 1 | `sendPeerFrame` | L100-L110 | 板间帧封包 + CRC + `Serial1.write` | **改 UART 驱动**，帧逻辑不动 |
| 2 | `sendState` | L112-L150 | `0xF3` 状态：阶段/RSSI/PSRAM/Heap | WiFi RSSI、heap_caps 改 IDF |
| 3 | `sendEndpoint` | L152-L158 | `0xF4` 端点（IP/端口/MAC） | 改 lwip/`esp_netif` |
| 4 | `sendDiscoveryTo` / `sendDiscovery` | L159-L215 | UDP 8083 广播，3 帧 + 每 2 s | **改 BSD socket** |
| 5 | `initCamera` | L218-L265 | OV3660 引脚、两档分辨率、`esp_camera_init` | **几乎不动** |
| 6 | `runVisionProbe` | L267-L355 | M1 探针 | 改 `heap_caps_get_free_size` |
| 7 | `jpgHandler` / `streamHandler` / `startHttpServer` | L359-L466 | HTTP :81 单帧 + MJPEG + `[STAT]` | **几乎不动**（已用 `httpd_*`） |
| 8 | `handlePeerFrame` | L468-L510 | `0xF0`~`0xF4` 板间命令分发 | 逻辑不动，串口读写改 |
| 9 | `pollPeerUart` | L512-L545 | 逐字节收帧 + 超时复位 | **改 UART 驱动/队列** |
| 10 | `updateWifi` | L547-L600 | STA 连接、退避、状态上报 | **改 `esp_wifi` + 事件组** |
| 11 | `setup` / `loop` | L602-L700 | 初始化顺序、主循环调度 | 改 `app_main` + FreeRTOS 任务 |

### 1.2 用到的 Arduino 专有 API（必须替换的部分）

| Arduino API | 位置 | IDF 对应 | 风险 |
| --- | --- | --- | --- |
| `WiFi.begin/disconnect/status/localIP/subnetMask/RSSI/macAddress` | L193-L201、L494-L558 | `esp_wifi_*` + `esp_event` + `esp_netif_get_ip_info` | 中：状态机要重写，ARC/重连策略需复刻 |
| `WiFiUDP` | L69、L163-L167 | BSD `socket/sendto`（lwip） | 低：报文字节不变 |
| `Serial1` | L108、L515 | `uart_driver_install` + `uart_read_bytes` | 低：921600 8N1 不变 |
| `Serial` | 全局日志 | `printf`/`ESP_LOGI` | 低 |
| `Preferences` | L76、L487 附近 | NVS API | 低：键名不变，值语义不变 |
| `ESP.getFreePsram/getPsramSize/getFreeHeap/getHeapSize` | L136-L138、L277、L348 | `heap_caps_get_free_size(MALLOC_CAP_SPIRAM)` 等 | 低 |
| `millis()` / `delay()` / `vTaskDelay` | 多处 | `esp_timer_get_time()` / `vTaskDelay` | 低 |
| `Arduino.h` 的 `clampKb` 等工具函数 | 多处 | 原样保留为普通 C++ 函数 | 无 |

### 1.3 **不需要动**的部分

| 项 | 原因 |
| --- | --- |
| `esp_camera_init` / `camera_fb_get/return` | 本身就是 IDF 组件 API |
| `httpd_start` / `httpd_register_uri_handler` / `httpd_resp_send_chunk` | 本身就是 IDF API |
| 摄像头引脚、两档 `VIDEO_PROFILE_OPTIMIZED` 参数 | 业务参数，逐字保留 |
| 板间帧格式（`0xF0`~`0xF4`、`PEER_MAX_PAYLOAD=97`） | 协议已定，**一个字节都不改** |
| UDP 8083 的 19 B 报文布局 | App 侧已依赖，不改 |
| M1 探针逻辑 | 只换计时/内存 API |

---

## 2. 目标工程结构

```
JiangLing_vedio_idf/            # 新目录，不覆盖原 Arduino 工程
├── CMakeLists.txt              # 顶层：PROJECT_NAME + include 组件
├── sdkconfig.defaults          # PSRAM OCT / 16MB Flash / 240MHz
├── partitions_16mb_vision.csv  # app 4M + model 8M + spiffs 3.875M（07 §7.1）
├── main/
│   ├── CMakeLists.txt
│   ├── app_main.c(pp)          # 初始化顺序 + 任务创建（对应 setup/loop）
│   ├── board_pins.h            # 从 Arduino 工程**原样拷贝**
│   ├── peer_uart.cpp/.h        # sendPeerFrame / pollPeerUart / handlePeerFrame
│   ├── wifi_sta.cpp/.h         # updateWifi：连接、退避、RSSI、IP
│   ├── discovery_udp.cpp/.h    # UDP 8083 广播
│   ├── camera_http.cpp/.h      # initCamera + /jpg + /stream + [STAT]
│   ├── probe_vision.cpp/.h     # M1 探针（迁移期保留，M2 后由 vision_* 取代）
│   └── vision/                 # M2 起新增，迁移阶段为空
└── components/                 # ESP-DL / ESP-WHO 由 idf_component.yml 拉取
```

**分层原则**：`app_main` 只做「初始化顺序 + 建任务」，业务模块之间不互相 include 头文件里的全局变量；跨模块只用已有的板间帧与一个共享状态结构。

---

## 3. 组件清单（ESP-DL / ESP-WHO）

| 组件 | 用途 | 引入方式 | 状态 |
| --- | --- | --- | --- |
| `espressif/esp32-camera` | 摄像头驱动 | `idf_component.yml` | 必需 |
| `espressif/esp-dl` | 推理框架（含量化算子） | `idf_component.yml` | 必需 |
| `espressif/esp-who`（或拆分的 `human_face_detect`） | 人脸检测 | `idf_component.yml` | M2 必需 |
| `human_face_recognition` | 人脸识别（MFN） | 同上 | M3 必需 |
| `motion_detect` | 运动检测 | 同上 | M2 必需 |
| `color_detect` | 颜色检测 | 同上 | P1，按需 |
| `quirc` | 二维码 | 同上 | P1，按需 |
| `espressif/esp32-camera` 之外不引第三方视觉库 | — | — | 避免许可不清的依赖 |

> 版本号与是否拆分为独立组件：以组件注册表实际可安装版本为准【待核实】。**不写死版本号**，落地时用 `idf.py add-dependency` 拉取后在文档回填实际版本。

---

## 4. `sdkconfig.defaults` 关键项

| 配置 | 值 | 理由 |
| --- | --- | --- |
| `CONFIG_ESPTOOLPY_FLASHSIZE` | `16MB` | 与分区表一致，否则烧录校验失败 |
| `CONFIG_SPIRAM` | `y` | PSRAM 必需 |
| `CONFIG_SPIRAM_MODE_OCT` | `y` | N16R8 是 **Octal** PSRAM，配成 Quad 会起不来或容量识别错误 |
| `CONFIG_SPIRAM_SPEED_80M` | `y`（若板子支持） | 解码与推理都吃带宽，**需实测稳定性** |
| `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240` | `y` | 推理耗时按 240 MHz 估算 |
| `CONFIG_FREERTOS_HZ` | `1000` | 20 ms / 60 ms 级调度需要毫秒节拍 |
| `CONFIG_ESP_MAIN_TASK_STACK_SIZE` | `8192` | 含相机初始化 |
| `CONFIG_HTTPD_MAX_REQ_HDR_LEN` | 默认即可 | 现有请求头很短 |
| `CONFIG_LWIP_MAX_SOCKETS` | ≥ 8 | HTTP 客户端 + UDP 广播 + 预留 |
| `CONFIG_ESP_TASK_WDT` | 保持默认 | 长耗时推理任务需显式喂狗或放行 |

---

## 5. 迁移步骤（每步都可独立验收）

| 步 | 内容 | 验收（必须全过才进下一步） |
| --- | --- | --- |
| S1 | 建 IDF 工程骨架 + `board_pins.h` 原样拷贝 + 分区 CSV + `sdkconfig.defaults` | 空工程能启动，串口打印 PSRAM 容量为 8 MB、Flash 为 16 MB |
| S2 | 迁 `initCamera` + `/jpg` + `/stream` | 手机浏览器能看流；`[STAT]` fps 与 Arduino 版同档（QVGA 15 fps / VGA 10 fps） |
| S3 | 迁 `wifi_sta` + `discovery_udp` | App 能通过 UDP 8083 发现副板，IP/端口/MAC 正确 |
| S4 | 迁 `peer_uart`（`0xF0`~`0xF4`） | 主板能下发 `0xCC` 拍照、副板回 `0xF2`；心跳 `0xF3` 正常 |
| S5 | 迁 M1 探针 | `[VISION]` 数字与 Arduino 版**同量级**（差异 >20% 需解释） |
| S6 | 功能等价性回归 | WiFi 断开重连、串口半帧超时复位、MJPEG 中途断开、PSRAM 余量 |
| S7 | 接 `motion_detect` + `human_face_detect`（M2 正题） | 15 fps 推流不掉帧，检测 ≥5 fps，内存不涨 |

### 5.1 S1 实测记录（2026-11-15，已完成）

工程：`JiangLing/JiangLing_vedio_idf`（分支 `feat/idf-vision`），PlatformIO + `framework = espidf`。

| 项 | 实测值 | 判定 |
| --- | --- | --- |
| IDF 版本 | framework-espidf `4.60100.0` = **ESP-IDF 6.1.0**（platform espressif32 8.0.0 默认） | 与预想的 5.x 不同，见下方风险 |
| xtensa 工具链 | `esp-15.2.0_20251204`（IDF 6.1 强校验，14.2.0 会报 `Tool doesn't match supported version`） | 必须用 15.2 |
| 编译 | SUCCESS | 通过 |
| Flash 占用 | 181,693 B / 4,194,304 B（4.3%） | app 分区按 4 MiB 生效 |
| RAM 占用 | 16,300 B / 327,680 B（5.0%） | — |
| 分区表（反解 `partitions.bin`） | `nvs 20K` / `otadata 8K` / `app0 4M` / `model data,64 8M` / `spiffs 3968K` / `coredump 64K` | 与设计一致，`app1` 已取消 |
| `sdkconfig` 关键项 | `FLASHSIZE=16MB`、`SPIRAM=y`、`SPIRAM_MODE_OCT=y`、`SPIRAM_SPEED_40M=y`（80M 未开）、`CPU=240MHz`、`FREERTOS_HZ=1000`、main task stack 8192 | 全部生效 |

说明与注意：

- `CONFIG_PARTITION_TABLE_CUSTOM` 在生成的 `sdkconfig` 里显示 **未置位**，但实际链接与产物用的是自定义 CSV（PlatformIO 通过自身机制注入，不走该 Kconfig 项）。**校验方式**：不要看 `sdkconfig` 那一行，看 `gen_esp32part.py` 反解 `partitions.bin` 的结果。
- 本机网络到 PlatformIO 官方 CDN 拉 15.2 工具链极慢（多次回滚重下），已改为从 `dl.espressif.cn` 手动下载同版本压缩包、解包到 `~/.platformio/packages/toolchain-xtensa-esp-elf@15.2.0+20251204` 并补 `package.json`，PlatformIO 直接复用；**Arduino 工程用的 14.2.0 仍保留在同一目录树下（`toolchain-xtensa-esp-elf@14.2.0+20260121`），两个环境互不影响**。
- `platformio.ini` 里只钉了用不到的 `toolchain-riscv32-esp@14.2.0`（省一次下载），xtensa 工具链**不钉版**，必须跟随 IDF 版本。
- **组件兼容性已验证（2026-11-15，编译级）**：`espressif/esp32-camera`（2.x，连带 `esp_jpeg`）与 `espressif/esp-dl`（3.x）在 IDF 6.1.0 下**均编译通过**（esp-dl 仅有未使用变量类 warning），依赖写在 `src/idf_component.yml`。结论：**不需要为兼容性降 IDF 版本**。
  - 仍需注意两点：① 旧 `esp-who / human_face_detect` 那套组件是 IDF 5.x 时代的，6.1 上应改用 **esp-dl 3.x 的 `dl::Model` + `.espdl` 模型**；② 官方模型文件要从 **GitHub（esp-dl model zoo releases）** 下载，而本机到 GitHub 会超时，S2/M2 前需先确认模型获取渠道（镜像或手动下载），否则会卡在「模型拿不到」。
  - 若确实需要旧 `human_face_detect` 接口，则必须整体降到 IDF 5.x（换 platform 版本 + 重新下载框架与工具链），代价明确但可控。
- S1 的**设备侧**验收（串口打印 PSRAM 8 MB / Flash 16 MB / 分区尺寸）依赖烧录，当前**无可用 COM 口**，与 M1 探针一起等用户换 USB 数据线后补做。

### 5.2 S2/S3/S4 实测记录（2026-11-15，编译级已完成）

| 步 | 内容 | 落地文件 |
| --- | --- | --- |
| S2 | 摄像头初始化 + `/jpg` + `/stream`（MJPEG，boundary 逐字节一致）+ `[STAT]` 每 2 s | `camera_http.c/.h` |
| S3 | WiFi STA 状态机（前 3 次 20 s、之后 30 s 永不放弃）+ UDP 8083 发现广播（3 帧 200 ms 突发后 2 s） | `wifi_sta.c/.h` |
| S4 | 板间 UART：`0xF3` 200 ms 心跳、`0xF4` 5 s 端点、`0xF0` 凭据、`0xF1`→`0xCC` 拍照（`0xF2` LEN=18）、`0xE0` 急停、`0xF5` 对时 | `peer_link.c/.h`、`camera_http.c` |
| 公共 | 全局状态/CRC/毫秒时钟、`app_main` 初始化顺序、任务创建 | `app_state.c/.h`、`main.c` |

- 编译：**SUCCESS**，Flash 969,049 B / 4,194,304 B（23.1%）、RAM 51,392 B / 327,680 B（15.7%），IDF 6.1.0 + xtensa 15.2.0。
- 唯一编译错误：`camera_http.c` 的 multipart 头部缓冲 `char part[80]` 被 `-Werror=format-truncation` 判超长（定长部分 81 B + 最长 10 位 Content-Length），扩到 `part[128]` 后通过。
- **与 Arduino 版逐字节一致**：multipart boundary 字符串、`/stream` `/jpg` 路径、`VIDEO_PORT=81`、19 B 发现报文布局（`JLV`/ver/flags/port/ip/mac/seq/crc8）、板间帧 `AA|SEQ|TYPE|LEN|PAYLOAD|CRC8`（CRC 覆盖 SEQ~PAYLOAD）、`0xF3` LEN=10、`0xF4` LEN=6、`0xF0` 凭据布局、UART1 `TX=GPIO1 / RX=GPIO2 @921600`、心跳 200 ms / 端点 5 s / 发现 2 s。
- 刻意差异（以协议文档为准）：`0xF2` 的 SEQ **原样回显**主板下发的 SEQ（Arduino 版是自增）；`0xF0` 按 `总览 §3.6.3` 的「需应答」回 `0xF2 {0xF0, 3}`。
- 移植时补的两个时序细节（Arduino 版没有拍照，故未暴露）：
  - **心跳不放在收帧任务里**：`0xCC` 抓拍会让该任务阻塞 1~2 s，而主板 600 ms 无 `0xF3` 就判副板离线，所以 `0xF3` 由 net_task 专责发送（20 ms 调度、不阻塞）。
  - **同一 SEQ 的 `0xCC` 去重**：主板 200 ms × 3 重传时副板可能仍在抓拍，重传帧会排队；对同一 SEQ 只重发缓存的结果帧，不再重复抓拍。
- **分辨率/帧率默认取方案推荐值 QVGA 320×240 / 15 fps**，档位在 `board_pins.h` 的 `VIDEO_PROFILE_OPTIMIZED` 切换；**待 `[VISION]` 实测数字校准后再定档**（推流 `[STAT]` 每 2 s 一行 fps/avgLen，可直接对照）。
- 设备侧验收（浏览器看流、App 经 8083 发现、主板下发 `0xCC` 出图）仍需烧录，与 S1 自检一起等可用 COM 口。
- S5（探针等价性）、S6（回归）、S7（接 ESP-DL）按用户要求**暂不做**，等硬件与模型获取渠道。

---

## 6. 风险与对策

| # | 风险 | 影响 | 对策 |
| --- | --- | --- | --- |
| 1 | Octal PSRAM 配置错误 | 起不来 / PSRAM=0 | S1 先只验证内存，不接摄像头 |
| 2 | WiFi 重连策略复刻不全 | 掉线不恢复，App 看不到副板 | 逐条对照现有 `updateWifi` 的退避与状态位 |
| 3 | UART 收帧语义变化（半帧/超时） | 板间帧错位、拍照失败 | 保留原有「逐字节 + 超时复位」逻辑，只换读写 API |
| 4 | 16 MB 分区与烧录参数不一致 | 烧录校验失败 / 起不来 | 分区 CSV 与 `FLASHSIZE` 必须同时改 |
| 5 | `httpd` 任务栈不足（接视觉后） | 推流中断或看门狗复位 | S7 时按实测调 `httpd_config.stack_size` |
| 6 | 推理与推流抢 PSRAM 带宽 | 帧率掉、推理变慢 | 先按 M1 实测排预算，必要时降 QVGA 帧率或减 `fb_count` |
| 7 | 模型缺失导致启动失败 | 变砖观感 | 固件必须支持「模型缺失→只检测不识别」降级 |
| 8 | **分区 CSV 含非 ASCII 字节** | Windows 下 PlatformIO 按 GBK 解析 CSV，构建到 `_parse_partitions` / `checkprogsize` 阶段抛 `UnicodeDecodeError: 'gbk' codec can't decode byte ...`，**烧录前即失败** | `partitions_16mb_vision.csv` 必须**纯 ASCII、无 BOM**：注释用英文，禁止中文/全角字符；改完用字节扫描确认无 `>127` 的字节（2026-11-26 已按此修复） |

**回滚**：IDF 工程在独立目录，Arduino 工程与 `.pio/build` 产物原样保留；出问题直接切回 Arduino 工程重刷，不需要逆向迁移。

---

## 7. 明确不做的事

| 项 | 原因 |
| --- | --- |
| 不改板间帧格式、不改 `0xF0`~`0xF4` 的 payload | 协议已定，主板已按此实现 |
| 不改 UDP 8083 的 19 B 报文 | App 已依赖 |
| 不顺手重构摄像头参数 / 分辨率档位 | 与迁移无关，保持单一变量 |
| 不在 S1~S6 阶段引入任何推理代码 | 先证明「等价」，再叠加能力 |
| 不迁移主板、App、协议文档 | 本次只动副板 |

---

## 8. 待确认（已定案）

| # | 事项 | 结论 |
| --- | --- | --- |
| 1 | IDF 工程目录名与是否新建 git 分支 | 目录 `JiangLing_vedio_idf`，与 Arduino 工程并列；分支 `feat/idf-vision`；`main` 与 Arduino 工程不动 |
| 2 | `SPIRAM_SPEED_80M` 是否开启 | **先不开**，用默认 40 MHz 走通 S1~S7；S6 回归通过后再单独试 80 MHz |
| 3 | S5 的「同量级」判定阈值 | **±20%**（吞吐与单帧耗时都在范围内即算等价） |

新增待确认：

| # | 事项 | 影响 |
| --- | --- | --- |
| 4 | IDF 6.1 与 `esp32-camera` / `esp-dl` 的兼容性 | 决定 S2 是否要先降 IDF 版本（见 §5.1 末条） |

