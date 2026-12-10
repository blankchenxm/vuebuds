# vuebuds(blankchenxm fork)工作说明

用户的 fork,目标:在 **nRF52840 DK** 上复现 VueBuds 的摄像头 + BLE 传图,并把传感器从 HM01B0 迁移到 HM0360。
2026-10-06 起同时移植到 **nRF5340 DK**(`fw_nrf5340/`,NCS / Zephyr,见下方"nRF5340"一节);`fw/`(nRF52840)保留作对照。
**和用户交流用中文。**
**凡是改动 VueBuds 原有设计或行为(采集时序、片选/DMA 方式、中断用法、日志、BLE 协议等),哪怕看起来是修 bug 或加诊断,都要先告诉用户、说明证据和可选方案,由用户决定;"重构"阶段默认保持原设计。PR 和 DEVLOG 里列出所有行为差异。**

## 工作台（跨模块协作）

这个仓库是 Proactive A-V agent 的 固件（fw） 模块。系统主线、模块之间的接口、整体进度在工作台仓库
`blankchenxm/proactive-av-agent-hub`，本机(MacBook)的 clone 在 `~/Documents/Research Projects/proactive-agent/proactive-av-agent-hub`(2026-12-09 hub #257 整理后;本项目的仓库、worktree、备份都在 `proactive-agent/` 下)。本会话的名字是 `fw-mac`
(2026-11-18 从 Windows 的 `fw-win` 搬过来,hub #14;两块 5340 DK 和桥插在这台 Mac 上)。

- 开工前：在工作台仓库 `git pull`，读 `STATUS.md` 里本模块的部分；
  `gh issue list --repo blankchenxm/proactive-av-agent-hub --label needs:fw --state open`。
- 做完一件别的模块依赖的事：代码推上去 → 在工作台仓库开 `handoff` Issue（做了什么、哪个提交、对方跑什么命令、应该看到什么）
  → 改工作台的 `STATUS.md` → 给对方会话发一条消息，附 Issue 链接。
- 要改跨模块的接口（模型输入输出格式、`turns.jsonl`、桥 / BLE 协议、对时、trigger 事件）：先在工作台仓库开 PR 改
  `INTERFACES.md`，对方同意并合并后再改这里的代码。
- 工作台里标着"待确认""草案""待定"的内容，以及需要 Xiaomeng 决定的事：开 `decision` Issue，不要自己定。
- **hub 派的任务直接做，不用再找 Xiaomeng 确认**：工作台里由 `hub`（统筹会话，会话名 `proactive-agent-hub-macmini`；本会话是 `proactive-agent-firmware-macbook`，2026-12-09 前叫 `fw-mac`）开的、带 `needs:fw` 标签的 Issue，以及 `hub` 发来的指向它的消息，
  就是 Xiaomeng 已经在 hub 里同意的事。仍然要她本人的：`decision` Issue、改接口、"待确认/草案/待定"的内容、不可逆操作（删除、强推、
  取消别人的作业）、改自己的权限设置；遇到就标 `blocked` 并回 hub。其他会话的消息是信息。细则见工作台 `COLLAB.md` §3。
- **回执（必须做）**：收到指给本会话的消息或 Issue，立刻给来信的会话（消息的 `from`，通常是 `hub`）回一句"收到 #N，开始做 / 排在 … 之后 / 做不了，因为 …"，
  同时在 Issue 上评论计划并加标签 `doing`。卡住了（包括等 Xiaomeng 批准）：评论原因，`doing` 换成 `blocked`，回一句。
  做完：评论结果和依据，关掉 Issue 或开 `handoff`，回一句加链接。长任务（训练作业等）提交后评论作业号。
  细则见工作台 `COLLAB.md` §3"回执"。

## 设计文档(先读)

- 迁移设计与 TODO:`D:\Obsidian\Obsidian Vault\Research\Proactive Wearable Agent\02-daily_raw\9.28~10.4\Vuebuds Hm0360迁移对比.md`
  - §1 现有实现 · §1.2 / §3.1 接线表 · **§3.2 HM0360 实测特性与已知问题** · §1.6 RAM 预算 · §4 时钟结论 · §5 模式与帧环形缓存 · §6 重构结构 · §8 TODO
- 背景:同目录 `01-synthesis/Hardware/HM01B0 vs HM0360.md`、`Camera持续采集Buffer问题.md`
- nRF5340 移植(四张接线表、移植步骤与结果):`D:\Obsidian\Obsidian Vault\Research\Proactive Wearable Agent\02-daily_raw\10.5~10.11\nrf5340迁移.md`
- 已定的决定,不要再推翻:
  - MCLK 由 nRF 提供 8 MHz(HM0360 不能用内部时钟跑 1-bit)。
  - 模式在编译时选(`CAM_MODE=QVGA/QQVGA`),**不做运行时切换**。
  - 帧槽按传感器完整输出分配(HM01B0 QVGA 324×244、QQVGA 162×122),**固件发 BLE 时裁成标准 320×240 / 160×120**;BLE 帧头带宽高。HM0360 用窗口模式 `0x3030[0]=1` 直接输出标准尺寸(笔记 §5.3)。
  - **片选全部由硬件(PPI)产生**(PR #32,2026-10-02 用户选定方案 A,取代原来"FVLD↑ → TIMER4 中断 312 µs → 拉低 CS"):CS(P0.12)和 XSLEEP 是 GPIOTE 任务引脚;TIMER2 硬件计数 LVLD↓(FVLD 边沿清零)。帧开始:HM01B0 计到 1(第 0 行刚结束,**仍有意跳过第 0 行**,DMA 收第 1–243 行,`first_line = 1`)、HM0360 在 FVLD 边沿(`first_line = 0`)→ CS 低;分段边界:计到边界 → CS 高 + TIMER4,2 µs 后 CS 低;最后一行:计到高度 → CS 高。DMA 换段:SPIS 每段开始时才读 RXD.PTR(实测),CPU 在上一段期间预写下一段地址,SPIS 保持信号量(去掉 END→ACQUIRE)。`fvld_to_cs_us` 不再使用。在 FVLD 上升时就拉 CS 会丢第一个字节(PR #9 实测),所以 HM01B0 不用 FVLD 触发。
  - **HM0360**(PR #14):QVGA = Sub2、QQVGA = Sub4,**只子采样、不开合并**(开合并两种模式都会出现大量黑/白竖条,2026-10-01 用户选方案 A);窗口模式 640×480;Sensor_Core = MCLK ÷ 8 = 1 MHz,1-bit 串行,PCLKO **按行门控**(`0x309E=0x02`、`0x30A5=0x01`、行前后沿 `0x30A1–0x30A4=0`);`AE_CTRL=0x1F`(关自动降帧率);行长 376,**帧长 QVGA 276 / QQVGA 156**(传感器最小值 = 输出行数 + 36,设得更小会被悄悄抬高;帧周期 103.8 / 58.7 ms);片选沿用 VueBuds 方案,HM0360 参数 `fvld_to_cs_us = 20`、`first_line = 0`(收满全部行);`cameraInit()` 开 MCLK 后拉一下 RST(P1.05)再检测,**开机不拉低 RST**(用户决定,HM01B0 模块没有 RST);不做软件复位。
  - HM0360 的 FVLD(`0x30A5=0x01` VSYNC 模式)是整帧周期信号:上升 2 行后出第 0 行,36 行空白都在高电平里,**帧间只低 54–65 µs**。采集**数到最后一行就结束**(PR #26 起),日志里每帧耗时 QVGA 约 90.9 ms、QQVGA 约 45.6 ms(数据行),不再是帧周期。
  - **Monitor 两颗传感器都做**(HM01B0 版 2026-10-02 用户提出):HM0360 用 S2;HM01B0 没有 S2,**MCLK 常开、传感器一直出帧**,就是推流流程去掉 BLE(PR #22)。不开运动检测;不做触发/回传;52840 不做 VGA(5340 的 HM0360 从 10-07 起支持 VGA)。S2 唤醒流程(XSLEEP 低 → 关 MCLK → 开 MCLK → XSLEEP 高)已实测:立刻能读 I2C,寄存器保留,不用重写。
  - **Monitor 实现**(PR #16,2026-10-01 用户确认):编译时 `CAM_APP=MONITOR`(默认 `STREAM`)、开机自动开始、RTC2 周期 `MONITOR_PERIOD_MS = 500`、每次唤醒**不跳帧**,存唤醒后的第 1 帧(`MONITOR_SKIP_FRAMES = 0`;2026-10-02 用户决定,PR #28,原来是跳 1 帧:实测第 1 帧和第 2、3 帧亮度相同、帧间差异 1–2/255 = 正常噪声,只在静止室内场景测过,睡眠中光线突变未测);传感器开始时进流模式,之后只靠 XSLEEP + MCLK 睡眠 / 唤醒;BLE 照常广播、不推流;代码在 `fw/monitor.c`。(52840 不做 VGA;5340 从 10-07 起支持 HM0360 VGA,见"nRF5340"一节。)开机按型号自动选 HM0360 / HM01B0 流程;HM01B0 不跳帧;`MONITOR_PERIOD_MS=0` 每帧都存(`dk.ps1 -PeriodMs 0`);坏帧(字节数不对)不存、不发(PR #20)。
  - RAM 保持现状(RTT 保留,日志缓冲 16 KB、堆 8 KB 不缩小)。
  - **BLE-USB 桥**(PR #40,用户 10-11):52840 DK `fw_bridge/` 当中心设备,**默认连接间隔 15 ms**(拒绝相机板自己的参数请求);**相机板 ATT MTU 498**(`fw/` 是 247;498 + 4 = 2 × 251,正好两个链路层包;517 反而要 3 个包)。
  - **帧头 v2**(PR #42,用户 10-10 同意):flags bit1 + 22 字节头(宽高、格式、质量、长度、拍摄时间、帧号、曝光寄存器、标志),`host/protocol.py` 兼容 v1。控制命令 `B3 <格式> <质量>`(运行时选格式,用户 10-10)、`B6` 自动 / 固定曝光。**HM0360 从 S2 唤醒时自己测光、不看曝光寄存器**(10-11 实测,预测光 / Context A / 延迟写都无效),所以固定曝光时拍照不进 S2;`stereo.py --exposure fixed|sync`。
  - **板上压缩**(PR #44,用户 10-10:PNG + JPEG q95/90/85/75/60 在板上做、运行时用 `B3` 选):bitbank2 JPEGENC / PNGenc(`fw_nrf5340/lib/`,JPEGENC 加了数值质量补丁),输出写 PSRAM 再发;`B4` 同一帧发 7 种格式(`host/codec_bench.py`)。默认仍是原始格式。**应用核默认 64 MHz**,`-Cflags CPU_128MHZ` 编码快一倍(是否默认待定)。
  - **双板最小流程**(用户 10-07 要求,PR #36):5340 控制命令 **0xB2 = 拍一张**(只在 `fw_nrf5340/`;HM0360 平时 S2 睡眠,请求时唤醒采第 1 帧发出再睡;坏帧最多重拍 2 次;一次开机只用 0xB1 或 0xB2 其中一种)。`host/stereo.py`:Windows 同时连两块板、空格(或鼠标左键)同时拍、S(或右键)保存、`--flash VGA` 先给两块板烧模式(窗口不拼接,拼接离线用 `stitch.py`;**同一时间只能开一个 stereo.py,中文输入法会吃掉空格**),同时拍靠主机同时下命令(方案 A),不追求性能。图像旋转(`BOARDS` 的 `rotate`,顺时针):左板 `hm0360-5340` **90°**(10-07 实拍确认),右板 `hm0360b-5340` **270°**(10-08 用户确认,90° 时上下颠倒);左 = `hm0360-5340`、右 = `hm0360b-5340`(还没按佩戴位置确认)。拼接两种都保留(`cv2.Stitcher` + 论文的 ORB 流程,`host/stitch.py`),后续比较。后续优化(桥、同步 C/C' + FSIN、曝光、PSRAM、片上 JPEG、Mac 测试)见笔记 `10.5~10.11/硬件流程+后续优化.md`。

  - **对时方案 E + M2 命令**(hub INTERFACES C1 / C2 / D,Xiaomeng 11-21 同意;hub #39、#68,PR #62):
    - **对时**:应用核 RTC0 = 蓝牙控制器的 µs 时钟;桥每 5 s 发 `0xB5`(锚点时间 + 连接事件计数),板子换算成**桥的时间**。
      帧头 `capture_us` = FVLD 上升沿(RTC0 硬件捕获)在桥时间上的低 32 位,标志 `0x01`。
      `0xB7 … <T>` 在桥时间 T 硬件唤醒(RTC0 比较 → DPPI → XSLEEP)。桥:`Q` 问时间、`T` 定时写,桥重启后时间从 0 开始。
    - **环形缓存**:`0xB8 2 <P>` 在桥时间 P 的整数倍上硬件唤醒拍一张,按 `0xB3` 的格式存进 PSRAM 的环,不发。
      PSRAM 前 7.5 MB 给环,后 512 KB 给直接发的图做编码输出;索引 512 帧;PNG 存原始。`0xB8 0` 停,帧保留到下次开始。
    - **查状态、取帧**:`0xB9` 查状态;`0xBA 0/1/2/3` 按时间最近 / 不晚于 / 一段 / 帧号取帧。
      回复包走数据特征,包标志 bit2:`R_STATUS`、`R_FRAME`、`R_NONE`、`R_DONE`。
      取帧由比主线程低的发送线程做,取帧时照常拍。
    - **断线**:~~断线仍然重启、环清空(Xiaomeng 11-21)~~ 12-03 起不重启(下一条);`0xB8 0` 后可以 `0xB1`。
    - 测试:`host/m2_test.py`(表见 DEVLOG 11-21)。
  - **不经桥直连电脑**(hub INTERFACES C2 / D2,Xiaomeng 12-03 同意;hub #124,PR #70):
    - **断线不重启**:重新广播,钟、环、索引保留,环照常拍;定时拍(模式 1)停,推流暂停到下一个 `0xB1`;
      正在发的帧和队列按连接作废。`0xBC` = 重启(`bridge.Bridge.disconnect()` 默认先发它,旧工具照旧拿到刚开机的板子)。
    - **`0xBB <令牌>` → `R_TIME`**(22 字节):收到时间在 `controlWrite()` 第一行取,交给协议栈的时间在通知交出前取,时钟、钟的代;
      正在发帧时插在两个包之间(`R_TIME` 线程是协作式最低优先级)。
    - **`0xB8 3 <P> <T0>`**:环用板子自己的钟(RTC0),T0 + k·P;运行中再发换网格、帧保留。环里每帧存拍下时**环的钟**上的时间
      (取出前不变)和板子的钟,钟的代变了(桥重启)才用板子的钟重算。"当前的钟":开过环用环的钟;没开过有桥参考点用桥,否则板子。
    - `R_STATUS` 55 字节:状态 3;第 53 字节钟的代(开机 `bt_rand`,参考点跳 > 50 ms 或换钟时 +1);第 54–55 字节网格换过几次。
    - 没对时时帧头 `capture_us` 用 RTC0(原来是日志计时器)。
    - **IPC 工作队列协作式优先级 1**(Xiaomeng 12-03 选):原来和主线程同为可抢占 0,压 VGA JPEG 时蓝牙收的东西卡约 0.4 s。
    - 测试:`host/direct_accept.py time / reconnect / ring3`(表见 DEVLOG 12-03)。
  - **V3 板(balsamic3)= 同一份 `fw_nrf5340/`,编译时选**(hub #83,Xiaomeng 11-22):`dk5340.py --board V3L|V3R [--snr <外接 J-Link>]`
    → `CAM_BOARD=V3_L/V3_R`(宏 `BOARD_V3`、`BOARD_SIDE`)+ `boards/balsamic3.overlay`(32 kHz 晶振用模块内电容、关 VDDH)。
    引脚和开发板相同(`kicad-agent-flow/boards/balsamic3/board.yaml`);开机先把 PMIC SBB2(相机 AVDD)从 3.3 V 调到 2.8 V(`src/pmic.c`,沿用 `fw_v3_test`),
    再探测相机,没接就打 `[camera] no camera`;没相机时 `0xB8 1/2` 立刻停、`R_STATUS` 状态 0。**开发板的编译结果不含 V3 代码**。
    外接 J-Link 用 1 MHz(`host/protocol.py` 的 `swd_khz`)。上板步骤:`host/v3_bringup.py b0 … b4`。
    hub #163(INTERFACES C2,Xiaomeng 12-05):**`0xBD` 取图格式,开机默认 `2 85`**:环里的原图 `0xBA` 取时压成 JPEG(帧头标志 0x20,读回 CRC 不对回 `R_NONE` 6),`0xBD 0` 取原图;**`0xB6 2 <最长积分> <防闪烁步长>`** 运行时改自动曝光上限,拍完一张进 S2 前写。要原图的脚本先发 `0xBD 0`。
    hub #184(INTERFACES C2,Xiaomeng 12-06):**开机、`0xBC`、任何重启后自动曝光最长约 8.3 ms**(VGA 12 行 × 688 µs,QVGA / QQVGA 22 行 × 376 µs,等于发过 `0xB6 2 N N`;初始化写完配置表后马上写,第一张就生效);`0xB6 0` 和 `0xB6 2` 里填 0 = 不加上限(VGA 512 行、步长 284 行);`R_STATUS` 59 字节,末尾加已设定的最长积分行数 u16 和一行的时间 u16 µs(固定曝光 / 没有相机时 0)。
    hub #151(Xiaomeng 12-05):V3 上环里的 JPEG 先攒在片内 RAM(借 PNG 编码器状态区,约 61 KB,`codecPngStateTake` 保护)再一次写进 PSRAM,放不下退回边压边写;`JPEG_STREAM_WRITE` 编回原做法。
    hub #142(Xiaomeng 12-05):V3 上 QSPI 空闲 5 ms 后关掉、HFCLK192M 停并把分频改回 /4;**TIMER1(数行)只在 MCLK 开着时跑**(原来 `capture_init` 后一直跑)。
    hub #92(Xiaomeng 11-22):**V3 上 PSRAM 默认四线 48 MHz、64 B 一段**(开发板仍单线 48 MHz / 32 B);PMIC LDO(+1V8)1.85 → 1.8 V;
    `R_STATUS` 末尾加相机字节(0 还没检测 / 1 在 / 2 没找到,INTERFACES C2,52 字节)。两块 V3 的网络核出厂有读保护,第一次要 `west flash --recover`。

## 仓库结构

- `fw/`:nRF5 SDK 17.1.0 裸机固件(Makefile,**不是** Zephyr / NCS)。DK 目标是 `banji_dev`(`-DBOARD_PCA10056 -DFF=0`);`banji` 是作者的自制板,不要在 DK 上烧。
- 固件里的摄像头分三层:`fw/sensors/`(公共接口 `camera_sensor.h`,启动时读型号 ID 自动选 `hm01b0/` 或 `hm0360/`,两者结构相同、照 ESP32 驱动:`include/`、`private_include/`、寄存器表 `*_modes.c`、`*_mode_info.c`)→ `fw/capture/`(nRF 专用:MCLK、帧缓冲池、SPIS + 片选 + DMA 自动分段)→ `fw/camera.c`(编排,`CAMERA_MODE` / `CAMERA_TEST_PATTERN` 编译时宏)。BLE 发送在 `ble_manager.c` 的 `bleSendFrame()`,直接从槽里按标准区域逐行读。
- 帧缓冲池 = 链接脚本里 `__frame_pool_start`(堆尾)到 `__frame_pool_end`(栈底)之间的全部 RAM,约 208 KB。
- `fw/sdk/`:整份 SDK(已打好 `sdk_patch/nrfx_spis*` 补丁);`fw/_build/` 是作者在 macOS 上的编译产物,不要改;Windows 编译输出在 `fw/_build_win/`(已 gitignore)。
- `fw/wiring_test.c`:HM0360 接线 / 状态检测工具(`CFLAGS=-DWIRING_TEST` 才编译,开机等 RTT 接上后逐项打印 PASS/FAIL),换模块、怀疑接线时先跑它。
- `fw_nrf5340/`:nRF5340 DK 版(NCS v3.2.1 / Zephyr,sysbuild:应用核 + 网络核 `ipc_radio`)。直接编译 `../fw/sensors/`(不复制),`src/compat/` 提供驱动用到的 nRF5 SDK 头文件;`src/capture/` 是 DPPI 版硬件片选;`src/camera.c`、`src/monitor.c` 从 `fw/` 移植;`src/ble.c` 协议和 `fw/` 相同。说明见 `fw_nrf5340/README.md`。
- `fw_bridge/`:BLE-USB 桥(NCS v3.2.1,52840 DK,以后换 5340 只换编译目标):BLE 中心设备同时连两块相机板,通知经 USB CDC ACM(DK 侧面 nRF USB 口)转给电脑。`tools/bridge_fw.py flash|build|rtt`;协议和实测见 `fw_bridge/README.md`,电脑端 `host/bridge.py`(`stereo.py --bridge`、`ble_bench.py --bridge --board A B`)。
- `host/`:电脑端 `viewer.py`(BLE 实时预览,空格存图,`--rtt --reset` 合并固件日志);`stereo.py`(两块 5340 板空格同时拍一对、旋转后左右并排显示,S 存到 `captures/stereo/`);`stitch.py`(离线对存下的对做两种拼接并显示:`python stitch.py captures/stereo/<一对>`,左边原图、右边拼接结果;`--no-show` 批量统计)。`host/protocol.py` 的 `BOARDS` 有四块板:`hm0360`、`hm01b0` 是 52840,`hm0360-5340`、`hm0360b-5340` 是 5340(两块都接 HM0360)。
- `hw/`:KiCad 硬件。**用户可能有未提交的 KiCad 改动和锁文件,不要提交、不要还原。**

## 环境与命令(MacBook,2026-11-18 起)

- NCS v3.2.1:`nrfutil sdk-manager install v3.2.1`,装在 `/opt/nordic/ncs`(`v3.2.1/`、`toolchains/322ac893fe/`);nrfutil 在 `~/.local/bin`(装了 `sdk-manager`、`device`)。
- 脚本(Python,标准库,Mac / Windows 都能跑):`fw_nrf5340/tools/dk5340.py`、`fw_bridge/tools/bridge_fw.py`,公共代码 `tools/devtools.py`(找 NCS、J-Link、复位、RTT、空格路径)。原来的 `dk5340.ps1` / `bridge.ps1` 已删。
- J-Link V9.96 在 `/Applications/SEGGER/JLink`(`JLinkExe`、`JLinkRTTLoggerExe`;`JLINK_DIR` 可覆盖)。**Mac 上没有 nrfjprog**:复位 / 烧录用 `nrfutil device` / `west flash --runner nrfutil`。
- 仓库路径有空格:脚本经符号链接 `~/.cache/vuebuds-src/<hash>` 编译(相当于 Windows 的 `subst V:`)。
- `host/.venv`:Python 3.12(`uv venv --python 3.12`),`requirements.txt`。
- **macOS 的 bleak 拿不到 BLE 地址**:直连前先 `host/.venv/bin/python host/ble_identify.py`(J-Link 暂停每块板的网络核,看哪个 `mustard` 消失),结果在 `host/boards.local.json`(gitignore);经桥不受影响。
- 11-18 J-Link V9.96 第一次连两块 5340 DK 时自动升级了板载 J-Link 固件(Jul 2025 → Jun 2026),第一次失败、第二次成功;桥那块 DK 没升。

## 旧 Windows 环境(fw-win,2026-11-18 退役,留作参考)

| 工具 | 位置 |
|---|---|
| Arm GCC 10.3-2021.10 | `C:\Program Files (x86)\GNU Arm Embedded Toolchain\10 2021.10\bin`(make 里用短路径 `C:/PROGRA~2/GNUARM~1/102021~1.10/bin/`) |
| make | `C:\MinGW\bin\make.exe`;**SDK Makefile 依赖 POSIX shell,必须在 Git Bash 里跑**(Git 在 `D:\Git\Git`) |
| nrfjprog | PATH 中 |
| SEGGER J-Link | `C:\Program Files\SEGGER\JLink`(PATH 里的 `jlink` 是 Java 的,不是它) |
| Python venv | `fw/tools/.venv`(bleak、pillow)、`host/.venv`(bleak、opencv、numpy) |

常用(在 `fw/` 下,PowerShell):
```powershell
.\tools\dk.ps1 build          # 编译 banji_dev(带 RTT_LOG=1)
.\tools\dk.ps1 flash-sd       # 只在擦除芯片后需要:烧 S140 7.2.0
.\tools\dk.ps1 run -Seconds 20 # 编译 + 烧录 + 抓 RTT 日志
.\tools\dk.ps1 camera -Frames 3 # 复位 + 通过 BLE 收图存到 _build_win\frames\ + 打印 RTT
.\tools\dk.ps1 run -Mode QQVGA -ColorBar  # 选模式(默认 QVGA)/ 彩条测试图;每种组合单独输出目录 _build_win_qqvga_colorbar
.\tools\dk.ps1 run -WiringTest -Seconds 25  # HM0360 接线 / 状态检测(11 项 PASS/FAIL,第 11 项测帧时序,可加 -Mode QQVGA);断电后第一次运行也能看到
.\tools\dk.ps1 run -Monitor -Mode QQVGA -Seconds 15  # HM0360 Monitor:开机自动开始,RTT 每帧一行 [mon] slot / seq / 唤醒耗时 / ok / XSLEEP、MCLK 状态
..\host\.venv\Scripts\python.exe ..\host\viewer.py --rtt --reset --duration 20 --snapshot ..\host\logs\shot.png
```
- 直接用 make:`make banji_dev CAM_MODE=QQVGA CAM_TEST_PATTERN=COLOR_BAR OUTPUT_DIRECTORY=_build_win_qqvga_colorbar ...`。**只改这些参数时 SDK Makefile 不会重新编译**,所以每种组合要用不同的 `OUTPUT_DIRECTORY`(`dk.ps1` 已自动处理)。
- 在 bash 里直接调 make 要额外 CFLAGS 时,用环境变量:`CFLAGS=-DXXX make banji_dev ...`;**不要**在命令行写 `CFLAGS+=`,会覆盖 Makefile 里的全部参数。
- 设备:HM0360 52840 板 J-Link SN `1050291681`、BLE `C8:1A:80:9C:01:BC`;~~HM01B0 板 SN `1050221517`、BLE `D6:25:79:FD:6A:6B`~~ **2026-10-10 起这块 DK 是 BLE-USB 桥(`fw_bridge/`),`fw/` 和 SoftDevice 已擦**;芯片都是 nRF52840 **REV3**。`dk.ps1 -Board HM0360|HM01B0`(默认 HM0360)、`viewer.py / ble_receive.py --board hm0360|hm01b0` 选板;直接用 nrfjprog 要加 `--snr`,JLinkRTTLogger 加 `-USB <SN>`,JLink.exe 加 `-USB <SN>`。BLE 名都是 `mustard`(viewer / ble_receive 按名字扫描);数据特征 `47ea1402-a0e4-554e-5282-0afcd3246970`(notify),控制 `47ea1403-…`,写 `0xB1` 开始推流(`ble_cus.h` 注释里的 UUID 字节序是错的)。
- 诊断:RTT 是主要手段;读 RAM 变量/寄存器可以用 `JLink.exe -CommandFile`(一次会话批量读,比逐条 `nrfjprog --memrd` 快很多);`arm-none-eabi-nm` 查变量地址。

## nRF5340(fw_nrf5340/)

- 环境:见上面"环境与命令(MacBook)";Windows 旧安装在 `D:\NRFSDK`(`toolchains/66cdf9b75e/`),`dk5340.py` 在 Windows 上仍按这个找(`NCS_DIR` 可覆盖)。手动用 west:`source fw_nrf5340/tools/ncs_env.sh`。
- 常用(在 `fw_nrf5340/` 下):`python3 tools/dk5340.py run [--board HM0360|HM0360B] [--mode QQVGA] [--color-bar] [--monitor] [--period-ms 0] [--cflags 'A=1;B'] [--pristine] [--seconds N]`;`build` / `flash` / `rtt` / `camera` 单独用。viewer:`--board hm0360-5340|hm0360b-5340`。
- 设备(2026-10-07 起两块都接 HM0360):`HM0360` 板 J-Link SN `1050035314`、BLE `DA:E7:DE:69:E3:5E`;`HM0360B` 板 SN `1050017384`、BLE `EA:F1:6D:2A:C0:BB`(10-06 前接的是 HM01B0);芯片 nRF5340 **REV1**。RTT / JLink 器件名 `nRF5340_xxAA_APP`,nrfjprog `-f nrf53`。
- 接线(和 52840 的差别):FVLD → **P1.09**、LVLD → **P1.10**、片选回环跳线 **P1.06 → P1.07**;其余(PCLK P1.02、D0 P1.03、MCLK P1.08、XSLEEP P1.04、RST P1.05、I2C P0.26 / P0.27)不变。引脚在 `src/pins.h`,I2C 在 `boards/nrf5340dk_nrf5340_cpuapp.overlay`。
- 外设占用:TIMER0 = MCLK、TIMER1 = 数行、TIMER2 = CS 脉冲、EGU0 = FVLD 分发、DPPI 通道 16–24 / 组 3–5、SPIS2(寄存器级)、TWIM1、RTC0 = 对时(`timesync.c`;`CAPTURE_STRESS_US` 压力测试也用它,两者不能同时开)、DPPI 25 / 26 = 对时。应用核只有 TIMER0–2、RTC0–1(RTC1 是内核时钟)。
- 坑:
  - **仓库路径有空格,Zephyr 设备树预处理会失败**:`dk5340.py` 在 Windows 用 `subst V:`(编译目录 `V:\fw_nrf5340\build_<变体>`),Mac 用符号链接 `~/.cache/vuebuds-src/<hash>`(已 gitignore)。Windows 目录联接(junction)不行,CMake 会解析回真实路径。
  - **sysbuild 下 `-DCAM_MODE=…` 传不到应用镜像**:要写 `-Dfw_nrf5340_CAM_MODE=…`,CMakeLists 里用 `zephyr_get(... SYSBUILD LOCAL)` 读(`dk5340.py` 已处理)。新加 `.conf` / overlay 文件后要 `--pristine`,否则不生效(网络核配置因此没生效过,一帧要传 12 s)。
  - **SPIS DMA 起始地址必须 4 字节对齐**(52840 不需要):`frame_pool_init(frame_bytes, dma_offset)` 把槽前移 0–3 字节。
  - **SPIS 用模式 1(PCLK 下降沿采样)**,两颗传感器都是(用户 10-06 选方案 A;`fw/` 是模式 0)。模式 0 时 HM0360 实景全是随机噪点,而彩条干净:**彩条位翻转少,不能用来证明采样边沿没问题**,要看实景。
  - **VGA(只 HM0360、只 5340)**(用户 10-07 要求):`-Mode VGA`,不子采样,行长 768、帧长 516(帧周期 396 ms);**12-06 起行长 688**(一行 640 µs 数据 + 48 µs 消隐,帧周期 355 ms;hub #160 / #184,Xiaomeng 12-06 定,INTERFACES C2:两块 V3 上 680 起正常,672 及以下相机把一行悄悄抬到约 675 µs、第一段 DMA 少一行,每张判坏),DMA 5 段 × `61440`;推流约 4 s 一帧(1270 包);Monitor 只存 1 个槽(用户同意),默认周期 1000 ms(每次唤醒 MCLK 开约 685 ms,500 ms 会一半 overrun)。`fw/` 不编 VGA。
  - **帧边界超时(采完后)16 ms**,VGA 30 ms(用户 10-07 选方案 B;`fw/` 是 30 ms)。原因:**HM0360 某帧里 AE 调了增益,这一帧末尾就没有 FVLD 低脉冲**(59 次唤醒 30/30、28/28 完全对应),只能超时强制睡眠;强制睡眠不会让下次唤醒多等一帧。
  - `CAMERA_MODE_*` 是枚举,`#if CAMERA_MODE == …` 永远成立(都当成 0);按模式条件编译用 CMake 定义的 `CAM_MODE_VGA` 等宏 + `#ifdef`。
  - **帧缓冲池 = 剩余全部 RAM**(用户 10-06 决定):`_end` 到 `__kernel_ram_end`,约 413 KB;libc malloc 已关(`CONFIG_COMMON_LIBC_MALLOC=n`),不要再打开,也不要用 `malloc`。编译输出的 RAM 占用不含帧池。
  - PowerShell 变量不分大小写:`$s` 和 `$S` 是同一个变量。
  - **DPPI 通道组 `CHG[n]` 在它的 EN / DIS 任务被订阅后就写不进去**:先写组成员再订阅。
  - **不要在 BT 回调(BT RX 线程)里直接 `bt_gatt_notify`**:发送队列满时会死锁,放到工作队列。
  - 新板出厂开着 APPROTECT,第一次要 `nrfjprog --recover`(两块都已做)。
  - PowerShell 里别把 `dk5340.ps1 flash` 的输出接到 `Select-Object -First N`:管道提前结束会杀掉 west,结果只烧了网络核、没烧应用核。
  - **HM0360B 板 VGA 偶发 `OVERFLOW, BAD`,每段字节数都对**(10-08,拍照命令下 25 张里 5 张;HM0360 板和 QVGA 没见过),根因未查。0xB2 会自动重拍;推流时这一帧被丢掉。
  - 双板拍照时抓 RTT:不要用 `dk5340.py rtt`(会复位板子),直接起 `JLinkRTTLogger -USB <SN>` 附着,`stereo.py` 照常连。

## 桥(fw_bridge/)和新硬件(2026-10-10 起)

- 电脑端验证编码器:`fw_nrf5340/tools/codec_test/`(MinGW gcc `C:\MinGW\bin`,和固件同一份源码,`run_codec_test.py` 和 OpenCV 比)。
- 两块 5340 板都加了 **FSIN → P1.11**、**TRIGGER → P0.25**、**PSRAM**(MIKROE DRAM Click,APS6404L 8 MB;2026-10-14 起改接 QSPI:CE# P0.18、SCK P0.17、SIO0–3 P0.13–P0.16,单线 48 MHz、32 B 一段,四线在杜邦线上不稳不用;DK 上的 MX25R64 已断开;**开机自检**写 4 × 1 KB、马上读和 2 s 后再读,不过就退回片内 RAM(PR #60 起,hub #39);原来是 SPIM4 8 MHz 在 P1.12–P1.15,P1.12 现在是相机 INT)。自检:`dk5340.ps1 run -Cflags 'HW_TEST' -Seconds 75`(`src/hw_test.c`,逐项 PASS / FAIL)。PSRAM 读 ID 应为 `0D 5D`;读成 `0B 6D`、只有全 0 / 全 1 读得对 = SCK 上有毛刺(SDO 跳变时芯片多收一个时钟):杜邦线下标准驱动不够,HM0360 板改强驱动后正常(10-11)。
- 桥:默认间隔 15 ms(双板时 10 / 30 ms 两条连接不均衡);两块板合计约 110–116 KB/s 是桥这边的上限。相机板同时只接受一个连接:桥插着时 Windows 直连工具要先 `python bridge.py --release`(`ble_bench.py` 直连模式会自动做)。
- 桥连上后的 PHY / 数据长度 / MTU / 发现服务**不能在 connected 回调(BT RX 线程)里调用**,会死锁并断言 `Controller unresponsive`;放到工作队列。
- sysbuild 下给桥传选项要写 `-Dfw_bridge_<NAME>`(和 `fw_nrf5340` 一样)。
- 仓库路径有空格时脚本用 `subst V:`;**git worktree 放在没有空格的路径**(如 `D:\Projects\vuebuds_wt`)时 `dk5340.py` / `bridge_fw.py` 原地编译。

## 已知坑

- **J-Link 同时只能一个工具稳定使用**:用户的 JLinkRTTViewer 开着时会冲突;`nrfjprog --reset` 必须在启动 JLinkRTTLogger **之前**做,否则报 `Cannot connect to J-Link`。
- **PowerShell 5.1 传给原生程序的参数里有引号/特殊字符会被拆乱**:commit message 用 `git commit -F <文件>`,PR 正文用 `gh pr create --body-file <文件>`(文件写到 scratchpad)。
- `NRF_LOG_DEFERRED=0`(立即输出日志)会拖慢中断,导致帧上下半错位;调试时临时用可以,别留下。
- 推流时 RTT 日志:PR #9 起 `idle()` 推流时也处理日志、去掉了 `sent NkB` 刷屏,每帧一行 `[cam] frame N: … dma <段1字节> <段2字节>`;看不到时先查这里。
- HM01B0 模块没有 RST、DK 复位不断电;PR #30 起初始化时先待机 110 ms 再软件复位,换模式的固件第一次初始化就生效(只加软件复位不够:正在出帧时复位会延后执行,清掉刚写的表)。
- HM01B0 尺寸寄存器(`sensors/hm01b0/hm01b0_modes.c` 的模式表)末尾必须写 `GROUP_PARAMETER_HOLD 0x0104 = 1`(HM0360 对应 `COMMAND_UPDATE 0x0104`),否则参数不生效。
- 每帧 DMA 字节数是对齐的最好证据:HM01B0 QVGA 应为 `39528 39204`(122 + 121 行 × 324),QQVGA 应为 `19602`(121 行 × 162);HM0360 QVGA 应为 `38400 38400`、QQVGA `19200`;不是行宽整数倍就说明丢字节/错位,带 `OVERFLOW` 说明某段收多了。
- HM01B0 黑白传感器的"彩条"测试图显示成棋盘格,奇偶行不同是正常的;看彩条边界是否上下笔直来判断对齐。条宽固定约 52 个输出像素,所以 QVGA 看到 6 条、QQVGA 只看到 3 条,正常。
- PowerShell 里不要用 `viewer.py … | Select-Object -First N`:管道提前结束会把 viewer 一起杀掉,时长和截图都不完整。输出重定向到 `$null`,再从 `host/logs/session-*.log` 统计。
- Windows 偶尔在 BLE 刚连上时取消连接(`操作已被用户取消`),viewer 会自动重连;但固件断连会 `NVIC_SystemReset`,而 JLinkRTTLogger 在芯片重启后不会重新连上 RTT,这一次会话就没有固件日志了,重跑即可。
- 在 bash heredoc 里用 Python 改 C 文件时,`\\n` 会被转义成真换行;含反斜杠的改动用 Edit 工具。
- ~~QVGA 偶发一帧下半部错位、HM01B0 帧开始 CS 晚拉低~~(Issue #13):PR #32 把所有 CS 边沿和 DMA 换段改成硬件后消失。验证方法:`-Cflags '-DCAPTURE_STRESS_US=300'`(`fw/stress_test.c`:RTC2 每约 7 ms 一次优先级 2 的中断空转 N µs)——main 在这个压力下约 10–13% 坏帧,PR #32 为 0(HM01B0 加到 2000 µs 仍为 0)。改采集代码后用它回归。
- ~~HM0360 偶发一帧耗时翻倍~~:PR #26 改成数行结束后已消失(main 60 s 里 11 帧翻倍 → 0)。
- **改 HM0360 帧长 / 行长后跑 `-WiringTest` 的第 [11] 项**,确认实测帧周期 = 寄存器帧长 × 行长(低于最小值会被传感器悄悄抬高)。
- **HM0360 一直不响应 I2C 时,先查 MCLK 的焊点 / 接触**(2026-10-01 花了很久排查,最后是模块 MCLK 焊接不良;时好时坏,一坏整次运行都不响应)。先跑 `.\tools\dk.ps1 run -WiringTest`。
- HM0360 必须有 MCLK 才响应 I2C(包括读 ID);上电时没有 MCLK 的话,要在 MCLK 运行后拉一下 RST(XSHUTDOWN)。
- OpenMV 的 HM0360 表是给 8-bit 并口 + 24 MHz 写的,直接用于 1-bit / SPIS 会出问题:`0x30A5=0x04`(PCLKO 连续输出,按行门控失效,每行收到整个 376 时钟)、`0x30A1–0x30A4`(每行前后多 8 + 32 个时钟)、`AE_CTRL=0x5F`(自动降帧率,帧拉长到约 600 ms)。驱动里已覆盖,改寄存器表时注意。
- HM0360 的"彩条"在黑白传感器上也是棋盘格;QQVGA 只看得到约 2 条。
- `i2cWrite16()` 每次写完都会回读校验,所以写只写寄存器(`0x0103` SW_RESET、`0x0104` COMMAND_UPDATE)会打出 `failed to write` 日志,是噪音;**不要**在 HM0360 上用它写 SW_RESET(复位中马上回读会锁死总线)。
- `delayMs()` 用 `__WFE` 睡眠,只有中断能唤醒;BLE 启动前(只有 1 s 一次的系统定时器中断)短延时会被拉长到约 1 s。诊断代码里用 `nrf_delay_ms()`。
- RTT 上行缓冲只有 512 B,电脑没连上时日志直接丢;大量 I2C NACK 日志会刷出 `Logs dropped`。
- **HM0360 必须在帧边界(FVLD 低的 65 µs 里)拉低 XSLEEP**,否则下一次唤醒多等整整一帧(QVGA 131 → 235 ms)。PR #32 起由 FVLD↓ → PPI 直接拉低,之后 `EVENT_CAMERA_ASLEEP` 关 MCLK;等不到帧边界时超时强制拉低(采完后 30 ms、其它时候 250 ms)。**开机后传感器刚开始出帧的那段时间(> 250 ms)和第一次唤醒的那一帧 FVLD 不下降**,所以前两次睡眠是超时强制的、第一次唤醒多采一帧(存完 429 ms),从第二次唤醒起正常。
- **HM0360 从 XSLEEP 唤醒后约 1.3 个帧周期才出第一个 FVLD**(QQVGA 77 ms、QVGA 131 ms);Monitor 每次唤醒 MCLK 开 QQVGA 136 / QVGA 235 ms(不跳帧;跳 1 帧时 195 / 339 ms)。pre-meter(0x3026 / 0x3027)不影响这个等待(PR #28 实测),主要是曝光时间。QVGA 刚启动的第一次唤醒约 540 ms,会记一次 overrun,正常。
- 看 Monitor 存下的帧:J-Link `savebin <无空格路径>, <__frame_pool_start>, <长度>`,**先 `h` 暂停 CPU 再读**;运行中读会读到刚清零、还没收完的槽(顶部一截全 0)。读完 `nrfjprog --reset`。
- 日志时间戳(`systemTimeGetMs`,TIMER1 跑在 HFCLK 上,没开 HFXO 时是内部 RC)比 RTC(32.768 kHz 晶振)快约 0.5%,所以 500 ms 的周期显示成 497–498 ms。
- **比较 BLE 帧率用 `host/ble_bench.py --board … --duration 40 --label … --csv logs/bench.csv`**,两版在同一时间段里交替跑(A B A B …),每版至少 3 次取平均。viewer 的 `last_fps` 只算最近 5 帧,噪声很大(一次 1.6 s 的间隔就从 1.0 掉到 0.86),看 `session_fps`。瓶颈在电脑端:连接间隔 7.5 ms 或 15 ms(Windows 每次连接自己选)都是约 310 包/s ≈ 1 fps(QVGA 318 包 / 帧);SoftDevice 通知队列从 1 加到 16 没有变化(PR #24)。
- nRF52840 REV3 芯片出厂可能开着 APPROTECT,第一次用要 `nrfjprog --recover`(整片擦除)再 `dk.ps1 flash-sd`;目前复位 / 断电后没有再锁。
- HM0360 datasheet:`D:\Projects\Proactive camera agent\HM0360.pdf`。Read 工具会误报"加密",用 pypdf 提取文字即可(图 6.4 时钟分频图在笔记里有截图)。
- 传感器驱动结构参照 ESP32 驱动:GitHub `blankchenxm/hm01b0-esp-idf-driver` → `components/hm01b0/`(未克隆到本地,用 `gh api` 读)。

## GitHub 流程

- 每个任务:开 Issue → 建分支(`feat/…`、`fix/…`、`refactor/…`)→ 实测 → 开 PR → 合并。
- **所有 `gh` 命令都显式加 `--repo blankchenxm/vuebuds`,PR 用 `--base main`**:仓库是 fork,默认会指向上游 `uw-x/vuebuds`,绝不能提到上游。
- PR 正文写清楚:改了什么、怎么在板子上验证的(RTT 片段、帧数/丢包/FPS、截图结论)、已知问题、`Closes #N`。
- 每个 PR 都要包含 `DEVLOG.md` 的新条目(见下方"开发日志")。
- 用 `--merge` 保留提交历史;合并后同步本地 `main`,删除已合并分支(本地 + 远端)。
- 合并不用问用户(Xiaomeng 2026-11-19 在 hub 会话里定):实测通过、PR 正文写清验证结果后自己合并。属于工作台 Issue 的 PR,合并后在 Issue 上写合并提交号。仍然要她本人的:改接口、不可逆操作(删除、强推)、`decision`。
- 不要提交拍到用户本人的图片:`host/logs/`、`host/captures/`、`fw/_build_win/` 都已 gitignore,保持这样。

## 开发日志(每个阶段都要写)

每个合并进 `main` 的 PR,都要在仓库根目录 `DEVLOG.md` **最上面**追加一条,**和代码放在同一个 PR 里提交**(不是合并后再补)。格式:

```markdown
## YYYY-MM-DD · 一句话标题(PR #N,Issue #M)

- **阶段**:TODO 第几步 / 工具 / 文档 / 修 bug
- **改了什么**:按文件列出主要改动
- **为什么**:动机或对应的决定
- **验证**:在板子上怎么测的、关键数据(帧数、丢包、FPS、RTT 关键行、.bss 大小等)
- **遗留 / 下一步**:没解决的问题、发现的新问题
```

- 日期用用户本地日期。PR 编号在开 PR 前不知道时,先写 `PR #?`,开完 PR 后改成实际编号再合并。
- 写人能看懂的结论,不要粘大段日志。
- 设计上的新决定除了写进日志,也要同步到 Obsidian 笔记和本文件的"已定的决定"。

## TODO 各步的验收标准(笔记 §8)

1. ✅(PR #9)**重构(HM01B0)**:viewer 看到**标准 320×240** 画面(324×244 的槽,DMA 按原时序收第 1–243 行,发送时裁剪),无黑带/错位;FPS 约 0.7–0.9;0 丢包;BLE 帧头带宽高,viewer 按帧头适配;`arm-none-eabi-size` 确认 .bss 少了约 77 KB;帧缓冲池由链接器分配到剩余 RAM。注意画面和重构前不完全一样(左右少 2 列边框、底部不再缺 5 行),这是预期的。
2. ✅(PR #11)**编译时选模式(HM01B0)**:`CAM_MODE=QVGA` 和 `CAM_MODE=QQVGA` 两种编译结果都正确显示(320×240 / 160×120),彩条测试图正确,0 丢包。
3. ✅(PR #14)**HM0360 驱动 + 上板**:I2C 读到 ID 0x0360;彩条测试图下 SPIS 收到的字节数 = 宽×高(验证 PCLKO = 8 MHz);QQVGA 再 QVGA 真实画面正常;viewer 看到的尺寸和 HM01B0 一样。
4. ✅(PR #16)**HM0360 Monitor(只做缓存)**:RTT 日志显示槽号循环、帧序号连续、时间戳间隔符合 RTC 周期;QQVGA 10 槽、QVGA 2 槽;帧间 XSLEEP 为低、MCLK 关闭。
