# 开发日志

每个阶段(每个合并进 `main` 的 PR)在这里追加一条,**最新的在最上面**。格式见 `CLAUDE.md` 的"开发日志"一节。
设计和 TODO 见 Obsidian 笔记 `Vuebuds Hm0360迁移对比.md`。

## 2026-12-24 · fw_alif 加耳夹板编译选项：自己的引脚、PMIC 上电顺序、充电、底座轮询、音量上限（PR #93，hub #325）

- **阶段**：耳夹板固件准备（hub #325 A 组），板子还没到，**全部没上板**
- **改了什么**：
  - `fw_alif/CMakeLists.txt`：`-DCAM_BOARD=SK_B1|EARCLIP`（默认 SK_B1）。EARCLIP 加 `boards/earclip.overlay`、`earclip.conf`、`src/earclip.c`，定义 `BOARD_EARCLIP`。
  - `fw_alif/src/board.h`（新）：XSHUTDOWN / XSLEEP 的引脚。SK-B1 是 P15_1（lpgpio）和 P1_3；耳夹板是 P0_5（gpio0）和 P1_3。
  - `fw_alif/boards/earclip.overlay`（新）：
    - gpio0 只取 P0_5（默认组会占 SE-UART 和 SWDCLK）；
    - P15_1（IMU INT1）、P15_0、P3_0 设成输入、下拉；
    - 关掉 UART2（P1_6 / P1_7 = I2S）、AHI 调试 UART（P3_6 = IMU INT2）、CAM_ENBUF、显示控制器、LED、按键；
    - adc0 只取 P0_4（AMUX）；
    - i2c1 去掉 sleep 组（会把 P7_2 = PSRAM CE# 切成 GPIO）；
    - `vdd-ioflex` 显式设 1.8 V（SDK 默认值）。
  - `fw_alif/src/earclip.c / .h`（新），MAX77650A，I2C1 0x48：
    - 开机先把 XSHUTDN 和 AMP_EN 拉低；
    - 核对是 A 版（不是就一个寄存器都不写）；
    - +2V8 每步 50 mV 降到 2.8 V 并读回，之后才放开相机复位；+1V8 只读；PMIC GPIO 推挽输出低；
    - 充电先写 VSYS_REG 4.40 V、再写 CV 4.20 V，30 mA、定时 5 h、开热敏电阻，全部读回对才允许充电；
    - 每 1 s 轮询底座：放上去重写 ICHGIN_LIM 190 mA、CHG_EN 1，拿下来 CHG_EN 0，在底座上时每次核对 CV；
    - `earclipBatteryMv()`（AMUX → ADC，满量程是假设值）；`earclipSpeakerClampDbfs()`（默认 −9、上限 −6、3.6 V 以下 −12、3.4 V 以下静音）。
  - `fw_alif/src/camera_alif.c`：引脚改用 `board.h`；耳夹板上 +2V8 没到 2.8 V 时不放开 XSHUTDN；启动日志写板名和引脚。
  - `fw_alif/src/main.c`：`holdEnbufLow()`（P3_2）只在 SK-B1 上做。`fw_alif/README.md` 加"Ear clip"一节，有引脚差异表。
- **行为差异**（和改之前比）：
  - SK-B1 版：相机那行启动日志多了板名（"SK-B1: XSHUTDOWN P15_1"），其他不变（引脚宏的值和原来一样）。
  - EARCLIP 是新的编译选项，原来没有。`fw_nrf5340` 没改。
- **为什么**：hub #325（板子会话 12-24 付款前审查的 "For the firmware" 一节）：耳夹板要有自己的板级文件，相机复位在 P0_5，P15_1 是 IMU 输出，不能驱动；+2V8 先到 2.8 V 再放开 XSHUTDN；充电数值；音量上限；PMIC 中断叫不醒 STOP，只能轮询底座。
- **验证**：
  - 只做了编译：SK_B1 和 EARCLIP 都 0 警告；FLASH 214 060 / 218 540 B。
  - 用编译出来的设备树逐个核对了已启用节点占的引脚：耳夹板版里没有节点再去驱动 P15_1、P3_6、P1_5–P1_7、P0_0 / P0_1 / P0_7。
  - 没上板，没量任何电压。
- **遗留 / 下一步**：
  - ADC 满量程、AMUX 稳定时间没核实；
  - 看门狗复位能不能自己起来要靠 hub #325 B 组实测（读文档答不了）；
  - 190 mA 对 D3 没余量、JEITA 默认 CV 3.6 V（35 °C 以上只充到 3.6 V），已在 #325 提出，等定；
  - I2S、PDM、IMU 的驱动没写。

## 2026-12-17 · Alif 两块板走通 V3 硬件流程：经桥对时（INTERFACES D3）、同一时刻拍、按时间取图，蓝牙卡死查到原因并能自己恢复（PR #92，hub #307）

- **阶段**：Alif SK-B1 评估第二阶段（hub #307，A–E6；E2 亮度和 E7 按复位键等她在场）
- **改了什么**：
  - `fw_alif/`：编译 `fw_nrf5340/src` 的共用文件（蓝牙协议、拍照、环形缓存、取帧、JPEG / PNG），相机、对时、PSRAM 换成
    `camera_alif.c`、`timesync_alif.c`、`psram_none.c`，命令、回复、帧头和 V3 相同；`-DCAM_SIDE=L|R` 选 `mustardL / R`。
    `timesync_alif.c` 用 `0xBE` 样本拟合桥的时间（最近 30 s 直线，晚到的重传样本丢掉，连续 3 个偏 > 50 ms 才算桥重启）；
    `main.c` 卡死恢复（只重启蓝牙控制器，失败或 20 s 没结束再整片复位）、测试命令 `0xE7`（唤醒后丢几帧，默认 0）、`0xE8`；
    `prj.conf` 关主机到控制器的流控、不发连接参数请求；`lprtc.conf / .overlay`（不默认）；`tools/`（ATOC、SWD 烧录、RTT、B2 / B4 脚本）。
  - `fw_nrf5340/src/ble.c / ble.h`（和 V3 共用）：认 `0xBE` 交给 `bleSetAnchorHandler`（nRF 不设，忽略）；通知 2 s 发不出去时调
    `bleNotifyStalled`（nRF 是空函数）；`bleRestartController()`（只有 Alif 调用）。**V3 固件行为不变**（V3L 编译通过）。
  - `fw_bridge/`：5340 版 RTC0 = 控制器的钟（D0）；`0xBE` 每秒一次、只在板子 200 ms 没发通知时发；`A` 命令（`0xBB` 放在已知连接事件里，
    回锚点）；**`0xB5` 不再发给公开地址（Alif）的板子**。
  - `host/`：`bridge.py` 认 `/public` 地址、`anchored_time()`；`direct_accept.py ring3 --pair-ago`；`protocol.py` Alif 两块板。
    `fw_bridge/tools/anchored_test.py`、`pair_ring_test.py`。`fw_alif/README.md`、`fw_bridge/README.md` 新增 #307 一节。
- **行为差异**（和改之前比）：
  - 桥：对所有板子每秒多一个 `0xBE` 写（nRF 板忽略）；对公开地址的板子不发 `0xB5`。nRF 板都是随机静态地址，`0xB5` 照旧。
  - V3 / nRF5340 固件：没有行为差异（新增代码只在 Alif 用到）。
- **为什么**：Xiaomeng 12-17 定的范围：两块 V3 在硬件端做到的事（对上时间、同一时刻拍、按时间取图）在两块 Alif 上做到；
  经桥对时尽量接近 V3；卡死都尝试解决。
- **验证**（两块 SK-B1 + HM0360，nRF5340 DK 桥，NCM；数据都在 hub #307）：
  - **E4 经桥 500 ms × 5 min，两块同时**：各拍 610 张，坏帧 0、跳帧 0；27 次按时间同时取一对，27 对都拿到，左右拍摄时间差 ≤ 16 µs
    （两块板各自换算的桥时间）；取帧左 70 KB 1.2 s（57 KB/s）、右 4 KB（暗场景）0.17 s。两块推流 5 min：左 58、右 25 KB/s，0 断线。
  - **E5 对时**（板子估的桥时间 − 桥的锚点，60 s 空闲）：左 sd 79 µs / p95 86 / 最大 418；右 sd 204 / 466 / 877。V3 方案 E 是 sd 3–5、
    最大 27–38 µs。Alif 控制器报不出连接事件时间，样本的抖动就是 ES0 → 主机的延迟抖动。
  - **E6 卡死**：原因是**板子在发通知时收到中心设备的写**，ROM 控制器有时就此停住（通知不再完成、HCI 命令也不回、也不断线）。
    `0xBE` 每秒一次：两块推流 5 min 每块 3–7 次；不发：2 × 5 min 0 次。`0xB5` 每 5 s：环 + 取帧 10 min 1 次；不发：20 min 0 次。
    不发通知时连写 200 次不卡；取帧时每秒 5 次 `0xB9` 4–22 s 必卡（复现方法）。改后最终 5 min 环 + 取帧、5 min 推流都 0 次。
    恢复：只重启控制器 160–250 ms，环、钟的代、对时都在，桥 0.5–5 s 重连，重连后按时间取帧正常。`NVIC_SystemReset` 会让 M55-HE
    和调试口都死掉（要 SE 复位），所以用 `sys_reboot`。
  - **E3 直连**（不经桥，板子自己的钟，`ring3`）：5 min 各 603 张、跳帧 0；两块的钟相对漂 6 ppm（5 min 后网格差 1.8 ms，
    28 min 差到 10 ms）。按时间取对：Mac 同时连两块时左板一张 70 KB 要 7–9 s，环只放约 3.5 s，10 对里只有 2 对是同一网格点（差 0.0 / 0.2 ms）。
  - **E1 右板**：0x0360，walking-1 VGA / QVGA 0 错，XSLEEP / XSHUTDOWN 正常，真 VGA。
- **遗留 / 下一步**：
  - E2（唤醒后亮度跳）、拍秒表核对、E7（RESET 键 / 只拉 NSRST / 断电进维护模式）等 Xiaomeng 在场。
  - 环放不下（847 KB 片内，VGA JPEG 约 70 KB），等 PSRAM。
  - 右板吞吐和对时都比左板差（单板推流 54 对 147 KB/s），原因没核实（摆放 / 天线？）。
  - 电脑直接写命令时（直连或经桥 `W`）如果正赶上板子发通知，仍可能卡，靠恢复。
  - 桥 NCM：重烧后 Mac 有时一直不开数据接口，12-17 一次要复位 4 次。
  - 关流控后单板推流帧数从 322 降到 278 的原因没查。

## 2026-12-17 · Alif：8 位 PCLK 上限摸清（规格内 22.86 MHz，超频到 40 MHz 数据仍正确），自动曝光帧变长和画面变暗的原因查清（PR #91，hub #300 R2）

- **阶段**：文档（Alif SK-B1 评估，hub #300 第二批 R2 的后续）
- **改了什么**：只改文档和注释，固件行为不变（开机默认仍 1.82 MHz）
  - `fw_alif/README.md`：新增 PCLK 上限、行时间、ES1、蓝牙、门控方式、自动曝光的结论。
  - `fw_alif/src/main.c`：`MCLK_DIV` 上面"1.82 MHz 是最快正确设置"的注释改掉。
- **为什么**：PR #90 修好后 Xiaomeng 要求把没验证的都做完，并找出 8 位 PCLK 实际能到多少、不影响蓝牙。
- **验证**（SK-B1 + HM0360，经 BLE；测试图逐字节比，实景和 1.82 MHz 用相同的绝对曝光和增益比；诊断代码没进这个 PR）：
  - **时钟树**（datasheet 图 6.4）：8 位 PCLK = Sensor_Core = MCLK ÷ 1/2/4/8，PLL 只给 MIPI，所以 PCLK ≤ MCLK；MCLK 规格
    6–24 MHz，XVCLK = 160 MHz ÷ 整数，**规格内最高 ÷7 = 22.86 MHz**。
  - **超频**：MCLK 26.67 / 32 / 40 MHz 测试图逐字节正确（32、40 MHz 各 30 次 0 错）；53.3 MHz 错，而且 core ÷2（PCLK
    26.67 MHz）也错，所以是传感器跟不上 MCLK，不是 Alif 采集；换回 1.82 MHz 马上恢复。
  - **实景**：VGA（行长 688）22.86 / 26.67 / 32 MHz 亮度是 1.82 MHz 的 0.97–1.00、相关 0.985；40 MHz 暗 11%。QVGA
    子采样在 core ÷1 要每行 ≥ 420 个时钟（376–400 竖条，408–416 部分错），而且约 20 µs：22.86 MHz 行长 440、
    32 / 40 MHz 要 688。core ÷2 行长 376 都正常。
  - **ES1**：开机时（蓝牙启动前）换 6 种 ES1，1.82 / 16 / 22.86 / 40 MHz 全部 0 重复像素，恢复后蓝牙正常；之前门限随 ES1
    移动只是停采集时机的关系。
  - **蓝牙**：传感器以 40 MHz 持续出帧时和空闲时交替测吞吐，87.6 / 92.5 / 92.5 / 91.1 kB/s，0 丢包，没影响。
  - **门控方式**：只有 0x309E = 0x02（按行门控）数据对；0x01 / 0x05（按帧，base 表是 0x05）或不门控，每行多约 4 字节、
    行漂移，1.82 和 22.86 MHz 一样，不是频率问题。
  - **自动曝光帧变长**：0x309E = 0x02 时，自动曝光开着时帧 = (输出行 + 36) + 积分行 + 1，帧长寄存器被忽略（QVGA 积分
    20 / 100 / 272 / 568 行 → 297 / 377 / 549 / 845 行，VGA 516 + 284 + 1 = 801，全对上）；自动曝光关时用帧长寄存器，
    积分超出时拉长到积分 + 4。
  - **变暗**：积分按行算、按 60 Hz 防闪烁步长（默认 284 行）取整、上限 MAX_INTG（VGA 512）：VGA 只能用 284 行，
    1.82 MHz 是 107 ms、22.86 MHz 只有 8.5 ms。MAX_INTG 提到 3408（12 步）后 22.86 MHz 亮度回到 61（1.82 MHz 64），
    暗室里帧 118 ms（1.82 MHz 303 ms）。
- **遗留 / 下一步**：
  - 默认 PCLK 和曝光设置（MAX_INTG、防闪烁步长、QVGA 行长）没改，等 Xiaomeng 定。
  - 一次见到 VGA 自动曝光关时帧间隔 29.9 ms（应 15.5 ms），重测 3 次都是 15.5 ms，没复现。
  - 同等曝光下 QVGA 几种正确设置之间亮度差 ±15%，原因没查。
  - 只在室内一个场景、室温测；超频没有规格保证。

## 2026-12-16 · Alif：8 位并口的"PCLK 过 2 MHz 就坏"是停采集时 CPI 改写了上一帧，修好后 22.86 MHz 逐字节正确（PR #90，hub #300 R2）

- **阶段**：修 bug（Alif SK-B1 评估，hub #300 第二批 R2）
- **改了什么**：`fw_alif/src/cam.c` 的 `camRun()`：开始时只给驱动排 `min(2, 帧数)` 个缓冲，之后只在后面还有帧要采时才把缓冲还回去。
  这样最后一帧出来时驱动已经没有缓冲、自己在帧间停了 CPI，`video_stream_stop()` 不会再打断一帧正在进行的采集。
  `README.md` 的结论改掉。**和原来的行为差异**：最后一帧取出后不再有一帧在采（原来总有一帧采到一半被停）；每帧的数据、
  帧头、BLE 协议都没变。
- **为什么**：板上逐步定位（诊断代码没进这个 PR，补丁留在本机 scratchpad）：
  - 只用寄存器、不经驱动采集：START 放在帧里任意位置、帧后 0–5 ms 重新开始、连续 8 帧，1.8–16 MHz 全部正确；
    经驱动时每一帧在取出的那一刻也都正确。
  - 坏的永远是**交给应用的最后一帧**，而且是在 `alif_cam_stream_stop()` 写 `CAM_CTRL = 0` 之后、等 BUSY 清掉的那 1 ms 里变坏
    （1.82 MHz 时等值率 0 → 976‰，4 MHz 0 → 941‰；写完 CTRL 读回 BUSY）。这时 `FRAME_ADDR` 一直指着另一个缓冲：
    **CPI 在采集中被停时，会把按自己时钟重复采样的数据写进它上一次写的缓冲**。
  - 原来看上去像门限：PCLK 低时一帧长，`camRun` 停的时候常常正好没在采；PCLK 高时帧短，停的时候总有一帧在采。
    ES1 改频率时门限跟着动，也是时间关系（没单独核实）。网上找到的 Alif PR #662（并口不要开 `CAMERA_PIXCLK_CTRL`）
    在我们这里不相关：我们的驱动本来就不开它。
- **验证**（SK-B1 + HM0360，经 BLE 取图，ES1 保持默认 160 MHz、蓝牙照常）：
  - 测试图 0x21，QVGA，每次跑 1 / 2 / 5 帧取最后一帧：PCLK 1.82、8、16、22.86 MHz 下**同样帧数的图逐字节相同**（md5 一致），
    没有相邻像素重复；不同帧数之间的差别来自自动曝光的数字增益（测试图也经过增益）。
  - 诊断版另测 1 / 2 / 4 / 7 帧 × 3 次，1.82 / 2 / 4 / 8 / 16 MHz 全部正确。
  - 实景 VGA：22.86 MHz（行长 768）和 1.82 MHz 用相同的绝对曝光（积分行数按 PCLK 换算、同样增益）拍同一场景，
    平均亮度 63.9 / 64.9，相关 0.984，看不出错位或条纹。
  - BLE：每张图 0 丢包，VGA 一张约 3.3 s，和修之前一样。
- **遗留 / 下一步**：
  - **PCLK 高了画面变暗**：自动曝光的最长积分按"帧长 − 4 行"算，PCLK 越高一帧越短、曝光越短；要亮就得加帧长（降帧率）
    或换别的曝光上限，属于要 Xiaomeng 定的取舍，默认 PCLK 仍是 1.82 MHz。
  - **QVGA（子采样 2）在 core ÷1、行长 376 时实景是竖条**，测试图却正确；行长加到 768 后正常（只测了一次）。像是传感器读出
    每行要有最短时间，没查 datasheet 核实。core ÷2（11.4 MHz）行长 376 正常。
  - 只测了门控输出（g = 1），连续 PCLK 没重测；"一次一帧重新开传感器"时看到过的每行错 3 字节没再出现，但没专门重测那种模式。

## 2026-12-16 · Alif SK-B1 先行测试：SWD 也能烧，BLE 直连 Mac 约 90 kB/s，HM0360 8 位并口在 PCLK 1.82 MHz 内逐字节正确（PR #89，hub #300）

- **阶段**：新硬件评估（Alif Balletto B1，M55-HE）
- **改了什么**：新目录 `fw_alif/`（不碰 `fw_nrf5340/`、`fw/` 的代码；`fw/sensors/hm0360` 的寄存器表直接编译、不改）
  - `src/ble.c`、`ble.h`：从 `fw_nrf5340/src/ble.c` 删减而来。同一个 GATT 服务、包格式、帧头 v2，ATT MTU 498，DLE 251；
    名字 `mustardA`。去掉对时、环形缓存回复、V3 的电源灯；**多了一条**：连上后主动请求 2M PHY（nRF 板交给中心设备决定）。
  - `src/cam.c`、`cam.h`：开 MCLK（直接写 `HE_CAMERA_PIXCLK` 0x43007020，因为 B1 的时钟驱动不支持这个时钟的 `set_rate`），
    读 ID，**软件复位**（0x0103 = 0x00，只写不回读），然后依次写 base 表、模式表、8 位输出设置（PLL1CFG core ÷8、
    0x310F 8 位、门控输出：PCLK 按行门控、行前后沿 0、VSYNC 模式，和 `fw/` 1 位表里的输出设置相同），用 Alif LP-CAM 驱动采集，
    统计帧数、帧间隔、走 1 测试图逐字节检查。
  - `src/hm0360_dvp.c`：给 Alif CPI 驱动用的薄视频端点（驱动必须有一个传感器设备，初始化什么都不做）。
  - `src/main.c`：开机拉低 CAM_ENBUF（P3_2），开蓝牙，T3a + 一次 QVGA 测试图 + 一次 VGA 实景；
    命令 0xB1 / 0xB0 推流、0xB2 拍一张，调试用 0xE0（跑一次采集并回结果）、0xE1（换 MCLK 分频）、0xE2 / 0xE3（追加寄存器写）、0xE4（CPI 行宽）。
  - `boards/…rtss_he.overlay`：I2C1 上的 HM0360、LP-CAM 并口 8 位快照模式、去掉 led0（P4_5 = D5）、
    **打开 `ns` 区域并扩到 768 KB**（视频缓冲放在这里，见下）。
  - `tools/swd_flash.sh`：只用 SWD 烧（SETOOLS 只生成 ATOC，J-Link 写 MRAM，复位脚复位整片）。
  - `tools/alif_ble.py`：Mac 端测试工具（`host/protocol.py` 拼帧）：吞吐、拍照、0xE0 系列。
  - `README.md`：编译、烧录、日志、结论。
- **和 VueBuds / `fw/` 的行为差异**：
  - HM0360 用**软件复位**代替 XSHUTDOWN 脉冲（这块板 XSHUTDOWN 没接；不复位时传感器不出帧，见验证）。
  - 8 位并口 + 门控输出，不是 1 位串行；PCLK 1.82 MHz（MCLK 160 MHz ÷ 11 = 14.5 MHz，Sensor_Core = MCLK ÷ 8）。
  - BLE 名字 `mustardA`；主动请求 2M PHY；没有对时、环形缓存、M2 命令。
- **为什么**：hub #300（Xiaomeng 在本会话批准 T1→T4 一口气做完）。
- **验证**（SK-B1 + UC-806，MacBook 直连）：
  - T1 / T1b：SE-UART `west flash` 16–19 s；**只用 SWD** 写 MRAM（zephyr.bin @0x80000000 + AppTocPackage.bin @0x801c9200，
    读回校验通过）、复位脚复位整片后新程序自己启动，全程约 9 s。
  - T2：Mac 直连，2M PHY、DLE 251、MTU 498、间隔 15 ms（Mac 定）；三次 20 s：86.4 / 94.5 / 88.8 kB/s，0 丢包；
    一帧 VGA（307,200 B）发 3.4–4.9 s。
  - T3a：MCLK 开后读到 0x0360。
  - T3b：走 1 测试图（周期 9 个像素）**整帧逐字节 0 错**：QVGA 在 PCLK 0.74 / 1.18 / 1.54 / 1.82 MHz，VGA 在 1.82 MHz。
    实景帧间隔（PCLK 1.82 MHz，连续 8 帧取中位数）：QVGA 57.08 ms、VGA 195.25 ms，等于一个传感器帧周期
    （376 × 276、688 × 516 个时钟 ÷ 1.818 MHz）；数据行读出按寄存器算是 QVGA 49.6 ms、VGA 181.6 ms（V3：91 / 375 ms）。
  - T4：0xB2 拍一张 VGA，帧头 v2，经 BLE 到 Mac，4.39 s，0 丢包，画面正常。
- **遗留 / 下一步**：
  - **PCLK ≥ 2.22 MHz 时每一行变成同一个值**（2.22 / 2.35 / 2.86 MHz 都这样，换 PCLK 极性也一样；1.82 MHz 正常），原因没查清。
    6 / 12 / 24 MHz 没做到。
  - 每行第一个字节总是 0（测试图和实景都这样），原因没查。
  - 测试图模式下快照驱动每两帧才收一帧（实景不会），没查。
  - 时钟驱动报 HE 时钟 10 MHz，而 CPU 是 160 MHz，没查。
  - SETOOLS 生成 ATOC 时用的 `app-device-config.json` 是 Ensemble E7（AE722F80F55D5AS）的配置，没动。
  - `host/viewer.py` 按前缀 `mustard` 找板，会连上 `mustardA`。

## 2026-12-12 · 一块 nRF5340 同时当两块 V3 的中心设备和 USB 网卡：Mac、iPhone 上各 60 KB/s、0 丢包（PR #88，hub #277）

- **阶段**：工具 / 实验（给 USB 棒桥 ISP2053 打样前验证）
- **改了什么**：
  - `fw_bridge/`：多了一种 nRF5340 DK 的编译方式。默认的 52840 USB 串口版没有改。
    - `prj_5340_ncm.conf`：新 USB 栈的 CDC-NCM、网络协议栈、和 `prj.conf` 相同的 BLE 主机设置；日志走 UART0。
    - `ncm.overlay`：NCM 网卡节点。
    - `sysbuild_5340.conf`、`sysbuild/ipc_radio/prj.conf`：网络核 `ipc_radio`。配成 2 条中心链路、0 条从机链路；不这样配，第二块板连接报 `-12`。
  - 新文件 `src/net.c`，用 TCP 实现 `usb.h` 的接口：
    - 板子地址 192.168.7.1，带 DHCP 服务；桥协议走 TCP 5000 端口；
    - 80 端口有一个测试网页，iPhone 用它测两块板的速度和丢包。
  - `CMakeLists.txt`：开了 NCM 时编 `net.c`，否则照旧编 `usb.c`。
  - `Kconfig`：引入 Zephyr 例程的 `Kconfig.sample_usbd`。52840 版因此多了几个不用的 `SAMPLE_USBD_*` 选项（只是配置项，代码没用到）。
  - `src/central.c/.h`：加 `centralIsReady()`，给测试网页用。
  - `host/bridge.py`：`--bridge tcp:<ip>:<port>` 走 TCP（`TcpPort`）；串口用法不变。
  - `fw_bridge/README.md`：加一节，写编译、用法和已知问题。
  - VueBuds 的原有行为没有改；相机板固件没有改。
- **为什么**：hub #277。验证一块 nRF5340 能不能同时连两块 V3 耳夹，并通过 USB 网卡把数据交给 Mac 和 iPhone，确认后再画 USB 棒桥的板子。
- **验证**：
  - 开发板：HM0360B（1050017384）。测前备份了两个核，测完恢复，用 nrfutil 读回逐字节比对，开机广播 `mustard`。
  - 两块 V3 照常跑相机程序，没有重新烧。
  - Mac，`ble_bench.py --bridge tcp:…`，连接间隔 15 ms、2M PHY、MTU 498：
    - 3 次 30 s：每块 57–60 KB/s，0 丢包；
    - 10 分钟：左 59、右 58 KB/s，各约 115 帧，0 丢包，没有断线；
    - 和 12-11 的 52840 桥（56–60 KB/s）一样。
  - 应用核推流时 CPU 忙 47–49%（64 MHz）。RAM 静态占用 153 KB / 448 KB，网络核 46.5 KB / 64 KB。
  - iPhone，Safari 测试网页：
    - 60 s：59.8 + 60.3 = 120 KB/s，0 丢包；
    - 锁屏 3 分钟后解锁，15 s：60.1 + 61.7 KB/s，0 丢包，板子日志里没有 USB 断开。
  - 只靠 iPhone 供电：开发板不亮、网页打不开。开发板上还有 J-Link 接口芯片等，所以这个结果不代表 USB 棒。
- **遗留 / 下一步**：
  - Mac 上偶尔开机后网卡不通（见 README "Known issues"），复位能好，原因没查。iPhone 上没遇到。
  - 锁屏只测了 3 分钟，没测 1 小时。
  - 这个移植版的 `Q` / `T` 对时不对：应用核的 RTC0 不是控制器的钟。
  - 网络核 CPU 余量没测。

## 2026-12-11 · 桥当 USB 网卡：Mac、iPhone 都认，iPhone 要用 NCM；直连和经桥测速可以不发 0xBC（PR #87，hub #268）

- **阶段**：工具 / 实验准备（只编译，没有烧录）
- **改了什么**：
  - 新目录 `fw_usbnet/`（nRF5340 DK 应用核，NCS v3.2.1 新 USB 栈）：
    - DK 的 nRF5340 USB 口报自己是 USB 网卡，`usbnet_ecm.overlay` 是 CDC-ECM，`usbnet_ncm.overlay` 是 CDC-NCM；
    - 固定地址 192.168.7.1/24，带 DHCPv4 服务（地址池从 .10 开始）；
    - 网页 `/`：浏览器测速，下载 `/dl?kb=N`、上传 `POST /ul`，计数 `/stat`；
    - TCP 回显 7、吞吐 9（只收）、发送 19（只发）；
    - 日志走 J-Link 虚拟串口。
    - `README.md` 写了第二天的步骤、用哪块 DK、怎么备份和恢复。
  - `host/usbnet_speed.py`：Mac 上测上传、下载和回显往返（只用标准库）。
  - `host/direct_test.py`：`speed` / `rtt` 加 `--no-reboot`，断开时不发 `0xBC`。默认行为不变。
  - `host/ble_bench.py`（12-11 加）：
    - `--no-reboot`：经桥测完不发 `0xBC`，并让桥放开所有板子（和 `bridge.release()` 发同样的字节）。只断开的话，桥会马上把板子连回去，12-11 实测遇到过；
    - `--no-reset`：不用 J-Link 复位、不开 RTT，用于戴着、没接 J-Link 的板子；
    - 新增一行"notifications … KB/s"，按收到的全部通知字节算速度。VGA 原图一帧约 300 KB，慢的一边 30 s 内可能一帧都收不完，原来按整帧算会得 0。CSV 末尾加 `notify_kb_per_s` 列。
    - 默认行为不变。
- **为什么**：hub #268。Xiaomeng 要用数据定两件事：以后的耳夹还要不要桥；桥能不能做成手机和电脑都能用的 U 盘式。iPhone 应用打不开普通 USB 串口，所以先试"桥当网卡"。直连对比时现场配置不发 `0xBC`。
- **和原来行为的差别**：相机固件和桥固件都没改。`direct_test.py`、`ble_bench.py` 只有加了新选项才不同；`ble_bench.py` 多打印一行速度，CSV 多一列。
- **验证**：
  - 两份镜像都编译通过，0 个警告。ECM 版 flash 135272 B、RAM 115632 B；NCM 版 136364 B、116768 B。`.config` 里分别是 `USBD_CDC_ECM_CLASS=y` / `USBD_CDC_NCM_CLASS=y`。
  - 三个脚本 `py_compile` 通过；`ble_bench.report()` 用假数据跑过一遍，输出和 CSV 列都对。
  - **12-11 上板**（HM0360B 5340 DK，J-Link 1050017384，Xiaomeng 在场并说开始）：
    - Mac（macOS 26.6）：插上 nRF5340 USB 口后自动出现网卡"vuebuds usbnet test"（en8），DHCP 拿到 192.168.7.10，不用手动设置。

      | 镜像 | 设备 | 下载 KB/s | 上传 KB/s | TCP 回显往返 | iPhone 锁屏 1 分钟 |
      |---|---|---|---|---|---|
      | ECM | Mac | 387（TCP）/ 386（HTTP） | 441（TCP）/ 438（HTTP） | 2.05 ms | — |
      | ECM | iPhone，Safari 页面 | 389–397 | 450–453 | — | **断了**，拔插线后恢复；板子没重启 |
      | NCM | iPhone，Safari 页面 | 365–371 | 428–436 | — | **没断**，板子运行时间接着涨 |
      | NCM | Mac | 364（TCP）/ 362（HTTP） | 422（TCP）/ 420（HTTP） | 2.1 ms | — |

      Mac 的数是 `usbnet_speed.py` 跑 3 遍，3 遍几乎一样；iPhone 的数是 Xiaomeng 从页面上读的。
    - iPhone 是 USB-C，用 USB-C 转 micro-USB 线接 DK 的 nRF5340 USB 口，J-Link 口插着 Mac 供电。"设置"里出现了"以太网"。
    - 测完把 DK 恢复成测试前的备份（`backups/vuebuds-fw/backup/2026-12-11-dk5340b/`）：应用核 flash、UICR、网络核 flash 读回来和备份逐字节相同，开机后又以 `mustard` 广播。
    - `ble_bench.py --no-reset --no-reboot` 经桥 8 遍（桌上 / 戴着）、`direct_test.py --no-reboot` 直连 22 遍都跑通，数在 hub #268。最后改的"让桥放开板子"这一步，因为桥的 USB 线已经拔掉，没能在板上再跑；改前每次手动调用 `bridge.release()`，和它发同样的字节。
- **遗留 / 下一步**：
  - 必须用 `--no-sysbuild` 编：在 sysbuild 下 `-DDTC_OVERLAY_FILE` 传不到应用，USB 类会被悄悄去掉，第一次编出来就是这样。
  - iPhone 上 ECM 锁屏后会断，以后做桥用 NCM。更长时间的锁屏（USB 限制模式，1 小时以上）没测。
  - 这个实验不回答"同一颗芯片同时跑蓝牙时 USB 网卡有多快"。

## 2026-12-09 · 文件夹整理后改路径：工作台 clone、烧录包目录（PR #85，hub #257）

- **阶段**：工具 / 文档
- **改了什么**：
  - `CLAUDE.md`：工作台 clone 的路径改成 `~/Documents/Research Projects/proactive-agent/proactive-av-agent-hub`（Xiaomeng 12-09 在 fw-mac 会话里说"改 CLAUDE.md 里工作台的路径"）。
  - `fw_nrf5340/tools/v3_images.py`：`--out` 的默认值从 `~/vuebuds-fw/v3` 改成 `<project>/backups/vuebuds-fw/v3`。`<project>` 是主 clone 的上一级，用 `git rev-parse --git-common-dir` 找，在 worktree 里跑也对。`manifest.json` 里的 `flash_command` 给路径加了引号，因为新路径有空格。
  - `fw_nrf5340/tools/v3_flash.py`、`host/power_run.py`、`fw_nrf5340/README.md`：用法说明里的 `~/vuebuds-fw/v3/…` 改成 `"$FW/…"`，并写明 `FW` 是新位置。
- **为什么**：hub #257 把 MacBook 上这个项目的东西收进了 `proactive-agent/`，`~/vuebuds-fw` 挪到了 `proactive-agent/backups/vuebuds-fw`。原位置现在只剩一个过渡链接，等这个 PR 和软件那边的 PR 都合并后再谈删。
- **和原来行为的差别**：只有 `v3_images.py` 不带 `--out` 时输出到新目录，`manifest.json` 的 `flash_command` 多了引号。没有改固件。
- **验证**（不连板子）：
  - `default_out()` 在 worktree 里解析成 `…/proactive-agent/backups/vuebuds-fw/v3`，目录存在；
  - 三个脚本 `py_compile` 通过，`v3_images.py --help` 正常；
  - 整理后的编译检查：主 clone 在新位置编 V3L VGA（`--cflags REORG_CHECK=1`，新构建目录）成功，app 183592 B / 1 MB，net 170052 B / 256 KB。
- **遗留 / 下一步**：
  - 整理前留下的 84 个 `build_*` 不能直接用。`dk5340.py --pristine` 清不掉它们：west 按 CMakeCache 里旧的 `~/.cache/vuebuds-src/aac2c9fe/...` 去清，那个路径已经没了，结果报"CMakeCache 目录不一致"。要么删掉对应的 `build_*` 再编，要么换一个构建目录名。
  - 软件那边 `config/default.yaml` 的烧录路径由 sw-mac 的 PR 改。

## 2026-12-06 · v3_flash.py 的进度提示按认出的板子写（PR #83，hub #195）

- **阶段**：工具 / 修 bug
- **改了什么**：`fw_nrf5340/tools/v3_flash.py` 的两行输出（"programming the application core of …"、最后的 "OK …"），板名改用从芯片地址认出的那块，不再用"序列号 → 左右"的旧表。"OK" 行字段顺序不变（序列号、板、镜像、秒数），后面加上 (桌上板 / 耳机板, 地址)。
- **为什么**：12-06 重烧耳机板时，J-Link 和左右的对应和旧表相反，认板和烧的镜像都对，但提示打成了 "V3R (J-Link 53001982)"，容易看错（hub #195）。
- **验证**：只改了打印。语法检查通过；下次烧板时看输出。
- **遗留 / 下一步**：`v3_images.py` 写进 manifest 的 `"boards"`（序列号 → 左右）也是旧的对应，只作参考，烧录工具不再用它。

## 2026-12-06 · VGA 行长 688、开机自动曝光最长约 8.3 ms、R_STATUS 59 字节（PR #82，hub #184）

- **阶段**：第四阶段（帧率、曝光），接口 INTERFACES C2（hub PR #180、#198，Xiaomeng 12-06 批）
- **改了什么**：
  - `fw/sensors/hm0360/hm0360_modes.c`：VGA 行长 768 → **688**（一行 640 µs 数据 + 48 µs 消隐；帧 516 行，396 → 355 ms）。QVGA / QQVGA 的表不动（`fw/` 52840 也用这两张表，行为不变）。
  - `fw_nrf5340/src/camera.c`：
    - 开机上限 `AE_BOOT_LINES`：VGA 12 行（8.26 ms），QVGA / QQVGA 22 行（8.27 ms），防闪烁步长同值。写完配置表后马上写进相机（`aeLimitAfterInit`），所以第一张就生效。
    - `0xB6 0` 和 `0xB6 2` 里填 0 = **不加上限**：最长积分 = 帧长 − 4（VGA 512、QVGA 272、QQVGA 152），步长 = 上电值 284（再夹到不超过最长积分）。数值和原来"回到配置表默认"一样。
    - 新的 `cameraAeCeilingLines()`、`cameraLineUs()`。
  - `ringcmd.c`：`R_STATUS` 55 → **59 字节**，末尾加"已设定的最长积分行数 u16"（固定曝光 / 没有相机时 0）和"一行的时间 u16 µs"（VGA 688、QVGA / QQVGA 376，没有相机时 0）。RTT 那一行也打出来。
  - `host/protocol.py`：解析这两个字段（`ae_ceiling`、`line_us`，旧固件为 None）；`set_ae_limit_command` 的说明。
  - `host/power_run.py`、`stereo.py`、`timesync_test.py`：说明里加一句"发过 `0xB6 0` 以后板子是不加上限"（行为不改）。
  - `host/exposure_test.py`：档位注释按 688 µs 换算。`CLAUDE.md`：已定的决定。
- **为什么**：
  - Xiaomeng 12-05 看了曝光对比页后定"开机就是 11 行"（hub #134 C3）；
  - 12-06 定行长 688 做成通用设定（hub #160 第 2 步：读出 370 → 332 ms，最短周期 500 → 475 ms），开机上限跟着变成 12 行。
- **和原来行为的差别**：
  - VGA 一行 768 → 688 µs，帧周期 396 → 355 ms；
  - 开机从"自动、不加上限"变成"自动、最长约 8.3 ms"，曝光短了，暗处图更暗、噪点更多（12-05 测过）；
  - `R_STATUS` 多 4 个字节。
- **验证**（12-06，桌上两块 V3，这个分支的镜像）：
  - **开机 / `0xBC` 后不发 `0xB6`**：R_STATUS 最长积分 = 12、一行的时间 = 688，拍第一张之前就是；每张帧头积分 = 12，从第一张起（两块各 3 张，两次）。
  - **`0xB6 0`**：字段 = 512，室内积分 198–208 行。**`0xB6 2 22 22`**：22 / 22。**`0xB6 2 0 0`**：同 `0xB6 0`。**`0xB6 1 30,0,256`**：字段 = 0，积分 30。改上限后的第一张仍是旧上限，从下一张起生效，和约定一致。
  - **行长**：一行实测 690.9 µs（读出 331.6 ms，963 帧的中位数），每帧 DMA 都是 5 × 61440。读回寄存器 = 688 是在测试镜像（同样的配置表值）上读的。和 768 的图比，没有错行、条纹、坏列（测试镜像上看的，hub #160）。
  - **存原图 500 ms**（Xiaomeng 12-06 定只测 500 ms，"我们后续也用 500 毫秒的"）：两块各连续 481 张（约 4 分钟，帧号连续），**0 跳帧、0 坏帧**。存好在 +444–450 ms（读完后约 77–80 ms）。两块都开着 RTT。
  - **环开着时取图**（500 ms，取时压 JPEG q85）：3 对，每对 3.1–3.3 s，约 44 KB 一张，取的过程中 0 跳帧，左右拍摄时刻差 0.4 ms。
  - **没做的**（Xiaomeng 12-06 定）：475 ms、500 ms 各 5 分钟改成上面的 500 ms；1000 ms 连跑 30 分钟数坏帧不做；电流不量；亮 / 暗 / 正常三组照片不拍。
  - 软件联调（hub #185）在耳机板重烧后由 sw-mac 做。
- **遗留 / 下一步**：
  - 亮 / 暗 / 正常三组照片 Xiaomeng 12-06 定暂时不拍；
  - 很亮的地方自动曝光能不能降到 12 行以下，没测；
  - 和 sw-mac 的客户端改动（hub #185）联调。

## 2026-12-06 · 修板上 JPEG 编码器在 q ≥ 93 时丢码（PR #81，hub #175，Issue #61）

- **阶段**：修 bug（Xiaomeng 12-05 定"修"）
- **改了什么**：
  - `fw_nrf5340/lib/jpegenc/JPEGENC.h`：32 位的 `STORECODE` 宏。冲完整字节后，码还放不下（累加器里剩 7 位、码长 26 位）时，先写高位部分、冲 4 字节、再留下低位。原来移位量变成负数，Cortex-M 上结果是 0，这个码整个丢了。
  - `fw_nrf5340/lib/README.md`：记下这处补丁。
- **为什么**：
  - 12-05 曝光测试（hub #134 C3）的 576 张 q95 JPEG 里，201 张有一条 8 行高的乱块。libjpeg 报 "extraneous bytes before marker"。
  - 从 PR #44（10-11）板上压缩进 main 起就有。10 月记过的"VGA q95 偶尔坏图，不是 PSRAM"（#61）就是它。
  - **只有质量 ≥ 93 才会触发**：要 AC 量化步长等于 1，8 位像素的 AC 系数最大约 924。默认 q85、q90 按构造不会出错。
- **和原来行为的差别**：q ≥ 93 时写出的 JPEG 变成正确的了，长度多 1–3 字节。q ≤ 92 输出逐字节不变。帧头、命令都不变。
- **验证**：
  - 电脑上（同一份源码，强制走 32 位路径、移位照 Cortex-M 规则）：
    - 改之前，和板子发来的 32 张 JPEG 逐字节一致（包括出错的 16 张）；
    - 改之后，和 64 位参考路径逐字节一致：q95 936 / 936、q85 936 / 936。
  - 板上（12-06，桌上两块 V3，这个分支的镜像）：
    - **桌上平常的场景**：存 JPEG q95 400 张、q85 400 张（每块 200），取时压 q95 60 张、q85 60 张（每块 30）。**0 张有解码警告、0 张丢图**。
      但对照不成立：同一场景的 6 张原图用旧编码器（电脑上模拟芯片）编 q95 也 0 张出错，场景触发不了。相机内置的测试图案也试了，同样触发不了。
    - **Xiaomeng 把 12-05 的字卡放到镜头前**：同一场景的 6 张原图，旧编码器 **2 / 6 出错**，修后 6 / 6 对。这时板上存 q95 200 张（每块 100）、取时压 q95 60 张（每块 30），**0 张有解码警告、0 张丢图**。按约 1/3 的比例，旧固件这 260 张里会坏 80 多张。
    - 电流回归按 Xiaomeng 12-06 的决定不做。
- **遗留 / 下一步**：和 #160（快速 CRC + 不清零）、#184（开机 11 行）同一轮烧录，各自单独的 PR。

## 2026-12-06 · 环存原图更快：快速 CRC、布置下一张时不清零整个槽（PR #80，hub #160）

- **阶段**：第四阶段第 2 步（整幅 VGA 的帧率），Xiaomeng 12-06 定"做成通用设定，进正式固件"
- **改了什么**：
  - `fw_nrf5340/src/crc32_fast.c` / `.h`（新）：CRC-32（IEEE），一次查 8 字节的表（slice-by-8，8 × 1 KB 表放 flash）。算出来的值和 Zephyr 的 `crc32_ieee_update`、zlib 的 `crc32` 完全一样。VGA 原图 300 KB 从约 105 ms 降到约 32 ms。
  - `ring.c`、`ringcmd.c`：所有 CRC 都换成它，包括：
    - 存原图；
    - 取图时的读回核对（`ringVerify`）；
    - 存 JPEG / PNG 时边写边算的 CRC；
    - 取的时候压 JPEG 时按 8 行一条读回算的 CRC；
    - `0xBA` 取原图时的 CRC。
  - `capture/capture.c`：布置下一张时**只清 DMA 不会写的行**（`first_line` 行：HM0360 是 0 行，HM01B0 是第 0 行），不再把整个槽清零。VGA 每张省约 33 ms。
- **为什么**：hub #160 第 2 步实测（测试镜像、带计时打点，环存原图，`0xB6 2 11 11`），每档 2 分钟，跳了就停：

  | | 最短稳定周期 | 600 ms 时左板电流 |
  |---|---|---|
  | 基准 | 600 ms | 4.18–4.30 mA |
  | 加快速 CRC | 550 ms | 3.39 mA |
  | 再加不清零 | 500 ms（5 分钟 0 跳） | — |

  - 帧头、R_FRAME、命令都没变。
- **和 VueBuds 原来行为的差别**：
  - 原来每次布置都把整个槽清零（PR #32 时加的，用意是"DMA 没写到的行显示成黑，而不是上一张的残留"）。
  - 现在只清 DMA 永远不写的行。HM0360 每帧所有行都由 DMA 写，没收满的帧照旧靠每段 DMA 的字节数判断、丢掉或重拍。所以 V3 上看不到区别。
  - **HM01B0 不再维护、没上板验**：Xiaomeng 12-06 定只针对 HM0360；代码保留了清第 0 行。
- **验证**（12-06，桌上两块 V3，烧的是这个分支的镜像，默认设置：环存原图、不加曝光上限）：
  - **存原图**（`direct_accept.py ring3`，1000 ms，5 分钟）：两块 0 跳帧；取时压 JPEG 取 22 张，每块 22 / 22 能解码；板上读回 CRC 22 / 22 对。
  - **存 JPEG q85**（`ring3 --format jpeg85`）：两块 0 跳帧，30 / 30 取到、解码，CRC 30 / 30 对。
  - **取原图**（`ring3 --fetch-raw`）：
    - 右板 22 / 22 取到，CRC 对；
    - 左板 12 张原图板上都发出了，每张 `crc ... ok`，0 张读坏。但 Mac 到左板这条连接只有约 17 KB/s（300 KB 要 18 s），超过电脑端脚本 15 s 的超时，所以脚本记成"没取到"。这是连接速度和脚本超时的问题，不是固件的。
  - **`0xB2`**：两块各 3 张原图（307200 字节）、3 张 JPEG q85（libjpeg 无警告），12 / 12。
  - **存原图的耗时**（RTT）：CRC + 写 PSRAM 平均 **73.5 ms**（这次改之前约 137–145 ms），存好 = 读完 + 约 78 ms。
  - 电脑上：快速 CRC 和 zlib 在 2000 个随机缓冲区上 0 不一致（含不对齐、分段）。
- **遗留 / 下一步**：
  - VGA 行长 768 → 688（再快 25 ms，最短 475 ms）等接口 PR 批了再单独一个 PR。
  - 提前布置（`RING_EARLY_ARM`）不用。
  - 计时打点不进默认编译；测试分支 `test/vga-rate2` 留着。

## 2026-12-06 · v3_flash.py 先认板再烧、不再自己整片擦除（PR #79，hub #160 / #195）

- **阶段**：工具 / 修 bug
- **改了什么**：`fw_nrf5340/tools/v3_flash.py`
  - 网络核读不到、或者看起来"锁住 / 保护"时，**停下来报错（exit 3）**，附上 nrfutil 的原话。只有加 `--allow-recover` 才会走 recover（整片擦除两个核，含 UICR），再烧网络核和应用核。原来是自动走 recover（Xiaomeng 11-22 同意过，只针对桌上两块板，hub #83）。
  - J-Link 被别的程序占着（`maximum number of connections` / `Cannot connect to the probe`）时，直接报"被占用、什么都没动"（exit 4）。
  - **先认板再烧**：烧之前只读一次芯片网络核 FICR 里的蓝牙地址，查 `KNOWN_BOARDS` 表。要烧的镜像（V3L / V3R）和这块板对不上、或者是不认识的板，就停下来报错（exit 2），什么都不动。`--expect desk|xm3` 还会核对是桌上板还是耳机板。不再按"哪根 J-Link 接哪块板"判断左右，J-Link 序列号只用来限定"只认这两根"。
  - 四块板的地址：

    | 板 | 蓝牙地址 |
    |---|---|
    | 桌上左 | DD:C9:F2:D9:59:42 |
    | 桌上右 | EC:43:66:7E:29:1E |
    | XM3 左耳 | E0:A5:65:DB:66:DF |
    | XM3 右耳 | EE:B8:92:D7:D1:92 |

- **为什么**：12-06 两根 J-Link 在桌上板和耳机板之间换过接法，53001962 / 53001982 和左右的对应反过来了；按序列号认左右会把左耳的镜像烧进右耳（hub #195）。另外，12-06 右板烧录失败，脚本转去 recover，只是因为缺网络核镜像文件才没执行。原因是我的测试脚本中途出错时留下 6 个孤儿 JLinkExe（RTT），把右板 J-Link 的连接数占满了。读保护状态失败被当成了"网络核被锁"。hub 12-06：recover 不能自动做，接着 XM3 的两块板重烧时绝不能走到这一步。
- **验证**：
  - 读地址（只读）：接着两只耳机时读到 EE:B8:92:D7:D1:92（53001962）、E0:A5:65:DB:66:DF（53001982），和开机日志里的一致。
  - 桌上两块的地址取自以前的开机日志（同一次开机里 "V3 board L / R" 和 "[ble] address" 都在，各 60 多次）。J-Link 接回桌上板后再读一次核对。
  - 桌上两块板：错的镜像和 `--expect` 不对都被挡住（exit 2，什么都没写），正确的镜像正常烧录（OK、读回校验、复位），左右各一次（12-06）。
  - "被占用"的报错按 12-06 实际看到的 nrfutil 原话匹配。
  - "锁住"那条路没有能安全触发的板子，没上板验，按代码核对。
- **遗留 / 下一步**：sw-mac 设置页用的烧录命令不变，只是不会再自己 recover。真要 recover 时由人加 `--allow-recover`。

## 2026-12-05 · 曝光上限测试脚本和分析脚本（PR #78，hub #134 C3）

- **阶段**：工具
- **改了什么**：
  - `host/exposure_test.py`（新）：带屏幕提示的曝光上限测试。两块 V3 板、VGA、环每秒一张原图；2 种光 × 4 档（`0xB6 0`、`0xB6 2` 43 / 22 / 11 行）× 晃手 15 s / 摆卡 15 s / 静止 3 张；每段停环后按 JPEG q95（`0xBD 2 95`）取回全部，静止段另取 2 张原图（`0xBD 0`）。结束时恢复 `0xB6 0`、`0xBD 2 85`。图和 `pictures.csv` 存在 `host/captures/exposure_c3/<时间>/`（gitignore）。
  - `host/exposure_c3_analyze.py`（新）：只读一次测试的文件夹，结果写到旁边的 `<时间>_analysis/`。
    - 用字卡 PDF 的竖条版面做模板匹配找卡片：尺度、转角，摆卡帧再加横向模糊和卷帘斜切。
    - 每张图量这些：拖影（拟合）、竖条边缘 10–90 %、三组竖条的对比度，静止帧另外量白底和黑块的噪点（两张原图相减 /√2）。
    - 用卷帘斜切算卡片速度，拿"速度 × 曝光"去和实测拖影对账。
    - 标出板上 JPEG 编码器写坏的图（libjpeg 报警告的那些）。
    - 输出 metrics.csv、summary.json、本地对比页 index.html（图不出这台电脑）。
- **为什么**：hub #134 C3，Xiaomeng 要定曝光上限用哪一档。
- **验证**：
  - Xiaomeng 12-05 跑完一整轮（20261205-191920）：608 张，0 缺帧，0 跳帧。
  - 分析的结果贴在 hub #134：拖影 ÷ (速度 × 曝光) 中位 1.06，四分位 0.73–1.39，共 54 帧；静止边缘四档都是 2.0–2.5 px；比例尺 0.78–0.92 px/mm。
  - 分析过程中发现板上 JPEGENC 的 32 位输出 bug（q ≥ 93 才会触发），另开 hub #175 修。
- **遗留 / 下一步**：
  - 认卡片用的是竖条模板。竖条糊到分不开的帧，拖影和斜切都量不准，只记"分不开"。
  - 右板认出的比例偏低，原因没确认（可能卡片出了画面）。

## 2026-12-05 · 开发脚本默认存原图（PR #77，hub #163）

- **阶段**：工具（Xiaomeng 12-05 定的三条里的第 1 条，等 `0xBD` 做好以后做）
- **改了什么**：
  - `host/power_run.py`：`--format` 默认从 `jpeg85` 改成 `raw`（#134 / #142 / #151 的测量用的是 jpeg85，要比较时显式写 `--format jpeg85`）。
  - `host/direct_accept.py`：`time`、`reconnect`、`ring3` 都默认存原图（原来写死 JPEG q85）。`ring3 --format jpeg85` 保留，`--fetch-raw` 取原图。
    - 取回来的是取的时候压的 JPEG（帧头 0x20），CRC 改由板子核对：RTT 里 `sent N (… from raw …): raw crc ok` 算对上，坏的板子不会发。
    - 抽查帧改成从"停环时还在环里的帧"里挑，原图的环只放 25 张。
  - 没改的：`xm3_demo/`（给同学，走 `0xB2`）；`direct_test.py pictures` 和 `stereo.py`（走 `0xB2`，原图要传好几秒；`stereo.py` 本来就默认原图）。`0xB2` 跟不跟取图格式走还没定。
- **验证**：两块桌上的板（main 6bcfe5c），`direct_accept.py ring3`（默认存原图，60 s，`--rtt`）：左右各存满 25 张，skipped 0；各抽 5 张都是 JPEG（约 33.5 KB），能解码，板上 CRC 5/5；取一对中位 2.80 s。

## 2026-12-05 · 环里的原图取的时候压成 JPEG（0xBD，默认 q85）、运行时改自动曝光的上限（0xB6 2）（PR #76，hub #163）

- **阶段**：接口实现（INTERFACES C2「存原图、取的时候压成 JPEG；运行时改最长曝光」，hub PR #162，Xiaomeng 12-05 批）
- **改了什么**：
  - `src/ringcmd.c` / `ringcmd.h`：`0xBD <格式> [<质量>]` 取图格式，开机默认 `2 85`，设一次一直有效，`0xBC` / 重启回默认，不回复。
    - 环里存的是原图、取图格式是 JPEG 时，`0xBA` 先压后发：按 8 行一条从 PSRAM 读原图，用同一个编码器压。
    - 输出先放片内缓冲区（PNG 状态区 + 剩下的 RAM，#151），放不下就把已经压好的搬进 PSRAM 后面那 512 KB，接着压，质量不变；那块也拿不到才按存的样子发。
    - 读条时顺手算原图的 CRC，和存的时候比，对不上就不发，回 `R_NONE` **6**。
    - `R_FRAME` 和帧头的长度 = JPEG 长度，格式 2，质量 = 取图格式的质量，帧头标志加 **0x20**。
    - J-Link 计数：`ringcmdFetchMoved`、`ringcmdFetchRawFallbacks`、`ringcmdFetchBadCrc`。测试选项 `RINGCMD_FETCH_RAM_CAP` 把片内那部分调小。
  - `src/codec_jpeg.c`：JPEG 编码器加互斥锁（主线程的环存 JPEG / `0xB2` 和取图线程共用一个状态）。
  - `src/image.c` / `image.h`：PSRAM 输出区（512 KB）加锁：`0xB2` 压图发图时等锁，取图线程只试一下（`imageOutTake()`）。`imageJpegBatchBuf()` 开发板上也能用。
  - `src/camera.c` / `camera.h`、`image.c`、`snapshot.c`：`0xB6 2 <最长积分行数> <防闪烁步长>`。
    - 自动曝光，用给的上限；0 = 配置表默认。超范围取最近的允许值：最长积分 2 – 帧长 − 4（VGA 512、QVGA 272、QQVGA 152），步长 1 – 最长积分。
    - 相机醒着时写，环里是拍完一张、进 S2 之前写，从下一次唤醒起生效。
    - `0xB6 0` 把上限恢复成默认，`0xB6 1` 固定曝光，三种用法后发的生效。
  - `src/ble.h`：`BLE_HEADER_FETCH_ENCODED 0x20`。`src/main.c`：`0xBD` 交给 ringcmd。
  - `host/protocol.py`：`fetch_format_command()`、`set_ae_limit_command()`、`HEADER_FETCH_ENCODED`、`R_NONE` 原因 6。
  - 取原图来分析的脚本，存原图时先发 `0xBD 0`：`m2_test.py`、`ring_period_test.py`、`ae_check.py`（这两个也会取帧，12-05 核对）、`v3_bringup.py --format raw`、`direct_accept.py ring3 --format raw`（新选项）。
  - `power_run.py`：`--fetch-raw`（不加时，存原图取到的是 JPEG）。`direct_test.py`：`VUEBUDS_BY_UUID=1` 只按存的 UUID 找板（XM3 上的两块和桌上的同名）。
- **和 VueBuds 原来行为的差别**：都是接口里批过的。
  - 不发 `0xBD` 时，环里的原图取出来是 JPEG q85，原来是原图。
  - `0xB6 0` 会把最长曝光恢复成默认，原来上限只能编译时改。
  - JPEG 编码器、PSRAM 输出区的锁只在两条线程同时用时才起作用。
- **验证**（两块桌上的板，本 PR 镜像，VGA 每秒 1 张存原图，环开着、两块板都连着）：
  - 不发 `0xBD`：按时间取 5 对 + 左板单取 3 张，全是 JPEG q85，能解码（640 × 480），帧头标志 0x28（0x20 + 0x08），帧号、拍摄时间和 `R_FRAME` 对得上。取的过程中左右各存 26 张，0 跳。
  - **取一张**：右板约 1.2 s（压 0.67 s + 发 0.44 s），左板约 2.6 s（压 0.5–0.68 s + 发 1.69 s；macOS 给左板的连接慢，#151 存 JPEG 时也一样）。**取一对**：2.55–2.73 s。
  - `0xBD 0`：取到原图（307,200 B，没有 0x20），18.8 s。`0xBD 2 60`：取到 q60 的 JPEG（19 KB）。环里存的是 JPEG 时发 `0xBD 2 60`：照原样发（q85，标志 0x08）。`0xBC` 重启后：回到 JPEG q85。
  - 片内缓冲区调到 8 KB（`RINGCMD_FETCH_RAM_CAP=8192`）：33 KB 的 JPEG 搬进 PSRAM（RTT "via PSRAM"），仍是 q85，能解码。
  - `0xB6 2 22 22`：之后取的每张积分 22 行（原来 173）。`0xB6 2 0 0` 和 `0xB6 0` 都回到 173 行。相机照旧每张之间睡，环没跳帧。
  - `direct_accept.py ring3`（存 JPEG，120 s）：左右各 121 帧，skipped 0，CRC 5/5，解码 5/5，取一对中位 2.50 s。
  - **取的时候压花多少电**（左板，PPK2 3.7 V，各 5 分钟）：存原图、不取 2.753 mA；存原图、每约 12.7 s 取一对（24 对，取一对 2.55–2.82 s）3.054 mA，多 0.30 mA，折合左板每取一张约 3.8 mA·s。两遍都 0 跳。
- **遗留 / 下一步**：
  - `0xB2` / `0xB8 1` 要不要也跟着取图格式走，等 Xiaomeng 定。
  - "开发脚本默认改成存原图"另开一个 PR。
  - `m2_test.py` 要接桥，这次桥没接在 Mac 上，没跑。
  - `R_NONE 6` 没有实际触发过：PSRAM 没坏，没有办法造出 CRC 不对的帧。

## 2026-12-05 · 环里的 JPEG 先在片内 RAM 攒满，再一次写进 PSRAM（PR #75，hub #151）

- **阶段**：省电（hub #151，功耗优化的最后一项；Xiaomeng 12-05："可以的，进正式固件"）
- **改了什么**：
  - `src/ring.c`：`ringAppendJpeg()` 压出来的数据先 `memcpy` 进片内 RAM 的缓冲区、顺手算 CRC。压完以后腾出位置，一次 `storeWrite()` 写进 PSRAM。
    - 放不下时（缓冲区 61,776 B，V3 VGA），把已经攒的先写出去，剩下的回到边压边写（原来的做法），计入 `ringJpegBatchFallbacks`。
    - J-Link 能读的计数：`ringJpegWrites`、`ringJpegBatchFallbacks`、`ringJpegBatchBusy`、`ringJpegMaxLen`、`ringJpegBatchCap`。
  - `src/image.c` / `image.h`：`imageJpegBatchBuf()` 给出缓冲区 = PNG 编码器的状态区 + 工作区后面剩下的 RAM（环在 PSRAM 时没人用）。
    - `JPEG_BATCH` 只在 V3 上默认开；编译时加 `JPEG_STREAM_WRITE` 回到原来的做法。
  - `src/codec.c` / `codec.h` / `codec_png.c`：PNG 状态区要先"拿到"才能用（`codecPngStateTake()`，原子操作）。
    - PNG 编码拿不到时返回错误，这张图按原来的逻辑改发原图。
    - 环存 JPEG 拿不到时回到边压边写，计入 `ringJpegBatchBusy`。
- **和 VueBuds 原来行为的差别**：
  - 只在 V3 上。环存 JPEG 时 PSRAM 每张写 1 次，原来约 22 次；环里存的内容和 CRC 不变。
  - **借用 PNG 编码器的状态区**：PNG 直接发图（`0xB3 1` + `0xB2`）和环存 JPEG 如果同时进行，会争这块内存。
    - 现在两者都在主线程里、不会同时进行，上面的"先拿到才能用"只是保护。
    - 万一同时发生：PNG 那张改发原图，或者环那张回到边压边写，不会写坏。
- **为什么**：hub #151 的测量（左板，3.7 V，两块板连着，VGA 每秒 1 张 JPEG q85，每遍 5 分钟，A → B → C → A）：
  - 边压边写：每张 QSPI 唤醒 22 次，3.575 / 3.576 mA；
  - 攒满一次写：每张 1 次，**3.264 mA（省 0.311 mA，8.7 %）**；
  - 存原图：2.731 mA。
- **验证**（本 PR 的镜像，12-05，左板）：
  - `direct_accept.py ring3`，VGA 每秒 1 张，120 s：左右各 121 帧，skipped 0；各取 5 帧能解码，CRC 5/5；取 10 对中位 2.43 s。JPEG 33.4–33.7 KB。
  - PNG 直接发图（`0xB3 1` + `0xB2`）2 张都能解码（640 × 480）。
  - 之后环存 JPEG 40 s，39 张：`ringJpegWrites` = 39（每张 1 次），放不下 0 次，被 PNG 占着 0 次。最新一帧取回能解码。
  - 编译：V3L、V3R、开发板 VGA、V3L + `JPEG_STREAM_WRITE` 都通过。
- **遗留 / 下一步**：取原图时压成 JPEG 要改接口，hub 在起草 INTERFACES。

## 2026-12-05 · 空闲省电两项进 main：QSPI 空闲时 192 MHz 时钟分频改回 /4、数行定时器只在相机醒着时跑（PR #74，hub #142）

- **阶段**：省电（hub #142 的结论，Xiaomeng 12-05 定："像时钟、分频、定时器都进正式固件"）
- **改了什么**：
  - `src/psram.c`（只在 V3 的 `PSRAM_IDLE` 里）：QSPI 空闲关掉后把 HFCLK192M 分频改回默认的 /4，下次访问前先改成 /1、等 10 µs 再启动。做法和 Zephyr 自带驱动 `nrf_qspi_nor.c` 的 `qspi_clock_div_restore()` 一样。原来分频一直停在 /1。
  - `src/capture/capture.c`、`capture.h`、`capture_mclk.c`：数行用的 TIMER1 跟着 MCLK 走：`capture_mclk_enable(true)` 时清零并启动，`false` 时停。`capture_init()` 之前不碰它（开机时的相机探测）。
- **和 VueBuds 原来行为的差别**：
  - TIMER1 原来在 `capture_init()` 里启动后一直计数（PR #32 起），现在相机睡着时停。每帧在 FVLD 边沿由 DPPI 清零，所以停和清零不影响数行。开发板也一样。
  - 分频那条只在 V3 上（开发板没有 `PSRAM_IDLE`）。
- **为什么**：hub #142 的测量（左板，3.7 V，两块板连着）：
  - PSRAM 只要用过一次，分频停在 /1，就一直多 0.42 mA（拍照时 0.81 mA）。
  - 环开着时，两张图之间 TIMER1 一直跑，多 0.50 mA。
- **验证**：
  - 电流（12-04 测试分支上，同一份改动用宏开关；含两颗灯的整遍平均）：
    - 连着、空闲：0.890 → 0.464 mA；
    - VGA 每秒 1 张 JPEG：4.396 → 3.583 → 3.563 mA；
    - 环每 10 s 一张，两次之间（扣掉灯）：1.168 → 0.662 mA。
  - 本 PR 的镜像（12-05，左板）：`direct_accept.py ring3`，VGA 每秒 1 张，120 s，两块板。
    - 左右各存 121 帧，skipped 0；
    - 按时间各取 5 帧：都能解码，和板上 RTT 记的 CRC 5/5 对上；
    - 取 10 对，中位 2.49 s。
  - 编译：V3L、V3R、开发板 VGA 都通过。
- **遗留 / 下一步**：
  - **开机后第一次开环，到第一张环里的图之前，多约 0.5 mA，原因没找到。**
    - 12-04 和 12-05 各录到一次。约在 `0xB8` 后 3 s 开始，到第一张环里的图拍完就没了。之后每次两张图之间都正常。
    - 只在 TIMER1 跟着 MCLK 的版本里有：12-04 只开分频那遍，开头和后面一样。
    - 开着环再发一次 `0xB8 3` 不会出现。
    - 读代码没找到 TIMER1 在 MCLK 关着时被启动的路径。想用 J-Link 停 TIMER1 来验证，但一接 J-Link 电流本身就会涨，这个办法不能用。
    - 影响：每次开机只有一次，最长一个环周期。

## 2026-12-04 · 接在 XM3 上的那一版：mustardL / R、电源键、两个灯、PSRAM 省电、给同学的 xm3_demo（PR #73，hub #145）

- **阶段**：固件 + 工具 + 给同学的例子（Xiaomeng 12-04 定的，用来和同学对接）
- **改了什么**：
  - `src/ble.c`、`prj.conf`：V3 广播 `mustardL` / `mustardR`，GATT 设备名同名（INTERFACES C2，hub PR #128）。开发板还是 `mustard`。
  - `src/power.c` / `power.h`（新，只编进 V3）：
    - **电源键**：PMIC nIRQ（P0.23，用 SENSE 中断）报 nEN 按下或松开，按住满 1.5 s 就写 CNFG_GLBL SFT_RST = 0b10 关机。开机那一下要先松开，之后的按键才算数。
    - **两个灯**：用 PMIC 的灌电流口自己闪，亮时 1 mA。电源灯 D2：开机常亮 1 s，之后每 4 s 闪 250 ms；关机前快闪 1.5 s。蓝牙灯 D1：没连上灭，连着每 4 s 闪 250 ms，拍照或传图时常亮。
    - **读电压**（只在 `POWER_BATTERY` 编译时，打到日志）：MUX_SEL = 3，AMUX → SAADC AIN0，VBATT = VAMUX × 4.6 / 1.25。不经蓝牙上报（Xiaomeng 12-04：读电量那 3 个字节不要了）。
  - `src/psram.c`：V3 上最后一次访问后 5 ms 关 QSPI（deactivate）、停 HFCLK192M，下次访问前再打开（`PSRAM_ALWAYS_ON` 编回原来的行为）。
  - `sysbuild/ipc_radio/prj.conf`：网络核关掉串口控制台。
  - `src/camera.c`：相机唤醒时点亮蓝牙灯。
  - `tools/dk5340.py`：`--cmake`。
  - `host/`：`protocol.name_side()` / `scan_sides()`；`direct_test.Link` 先按广播名找左右，找不到再用存的 UUID；`ble_identify.py`、`viewer.py` 按前缀找。
  - `xm3_demo/`（新，给同学）：一页中文说明、`vuebuds_xm3.py`（只依赖 bleak）、`capture_pair.py`、`snapshot_one.py`。
    - 默认 `snap_pair()`：同时给两块板发 `0xB2`，马上拍、马上发回（Xiaomeng 12-04 定：直接发命令就行）。
    - `capture_pair()`：`0xBB` 对时 → `0xB8 3` 约定时刻 → `0xBA 3` 取回 → `0xB8 0`，两张开始曝光的时刻差 1 ms 以内。
- **和 VueBuds 原来行为的差别**（都只在 V3 上，开发板不变，网络核串口那条除外）：
  - 广播名变了；
  - 多了电源键关机、两个灯；
  - PSRAM 接口空闲时关掉；
  - 网络核没有串口控制台了（开发板也一样，我们从没用过它）。
- **为什么**：Xiaomeng 要把接在 XM3 上的两块板给同学用。省电改动来自 hub #142：QSPI 一直开着占了空闲电流 3.6 mA 里的 2.73 mA，网络核串口占 0.13–0.21 mA。
- **验证**（两块接 XM3 的板；左耳机 = E0:A5:65:DB:66:DF，右耳机 = EE:B8:92:D7:D1:92，旧固件已备份）：
  - **报左右**：只扫描就能分清。把 UUID 配置挪开后，`v3-left` / `v3-right` 照样连到对的板。
  - **同一刻拍（`capture_pair`）20 次**：20 次两张都到，0 丢包，3.0–3.4 s。帧头时刻差 36 ms，等于两边曝光行数之差；开始曝光的时刻差 < 1 ms。第一张就稳。
  - **省电改动的功能检查**：
    - VGA 每秒 1 张 120 s，skipped 0；CRC 5/5；
    - R_TIME 往返和 12-03 一样（空闲中位 23.6 ms）；
    - 断线 5 次都不重启、环不断；
    - 重新打开 QSPI 最长 458 µs。
  - **电源键和两个灯**：Xiaomeng 在实物上试过，没问题。
  - **例子**：在新的 Python 3.15 环境里装 bleak 3.1，从头跑通。
- **遗留**：
  - **读电压读不到**：AMUX → P0.04 在这两块板上是悬空的（加下拉读 0、加上拉读满，寄存器、引脚、建立时间都排除了），可能是 B4 / C1 的焊点或过孔。读电量这一项 Xiaomeng 12-04 定先不做，hub PR #144 的 3 个字节没有加。
  - `snap_pair()` 只试了 3 对：左右差 30–120 ms，2.7–3.2 s 两张都到；没有再细测（Xiaomeng：能用就行）。

## 2026-12-04 · power_run.py --then：一次连上、几项接着测（PR #72，hub #134）

- **阶段**：工具
- **改了什么**：
  - `host/power_run.py`：
    - 第 5–7 步（设置 → 录 → 统计）提成函数 `run_step`。
    - 新选项 `--then '<参数>'`，可以给多次：在同一组连接上接着测下一项。
    - 两项之间发 `0xB8 0` 停掉上一项；没写的选项沿用第一项的。
    - 每项单独一个文件夹，`summary.json` 里记 `step` 和 `same_links_as`。
  - `host/direct_power.py`：每次开始"每 N 秒取一对"时清空上一项的记录。
- **和原来行为的差别**：没有，不加 `--then` 时流程和原来一样。
- **为什么**：hub #134 要在 XM3 开着麦时重测 M3 / M4。原来每项都会断开再重连两块板，不好判断 XM3 的通话断掉是不是板子重连引起的。
- **验证**：14:47 空跑了一遍 ring-fetch → ring 2 s → timed 2 s，每项 12 s。三项都在同一组连接上，命令和取帧都正常，每项的 summary 也都对。
- **遗留**：XM3 的电池撑不住通话（两次开录，分别 25 秒和 6 秒后耳机自己断开），所以正式重测没做（Xiaomeng 定：先不测）。

## 2026-12-04 · 直连测电流：ppk2.py serve、power_run 直连、连接间隔和曝光上限的编译选项（PR #71，hub #134）

- **阶段**：工具 + 测量（硬件优化计划阶段三：直连下的功耗和图像清晰度）
- **改了什么**：
  - `host/ppk2.py`：
    - `serve`：常驻进程，一直开着输出，在 127.0.0.1:47913 接 JSON 请求（status / record / cycle / off），空闲时每秒记一次平均电流到 `logs/ppk2/serve.log`。
    - 为什么要它：V3 只靠 BT1 供电时，PMIC 要按 S1 才开机，每断一次电就要人按一次，所以输出不能关。
    - `summary.json` 里写进 PPK2 自己存的校准系数。
  - `host/direct_power.py`（新）：在后台线程里保持和两块板的直连，供 `power_run.py` 发命令、查状态、取帧、每 N 秒取一对。
  - `host/power_run.py`：
    - 从经桥改成直连，环用 `0xB8 3`。
    - 新选项：`--serve`（不断电，经 serve 录）、`--pin-reset`（J-Link 复位脚复位，代替断电）、`--elf`（录完经 J-Link 读连接间隔）、`--sample-frames N`（录完取几张存在曲线旁边，记灰度和曝光寄存器）、`--xm3`（记 XM3 状态）。
    - `summary.json` 新增：每张图的大小、传输时间和丢包（`frames_in_window`），以及上电后的开机时长和钟的代。
  - `fw_nrf5340/src/ble.c`：
    - 全局变量 `bleConnIntervalUnits`，当前连接间隔，单位 1.25 ms，给 J-Link 读。
    - 编译选项 `CONN_INTERVAL_MS`：连上约 6 s 后请求 [N, N+15] ms 的间隔，按 Apple 的规则。
  - `fw/sensors/hm0360/hm0360_modes.c`、`hm0360_regs.h`：VGA 表里加编译选项 `HM0360_MAX_INTG_LINES`（自动曝光的最长积分行数）和 `HM0360_FS_60HZ_LINES`（0x203C / 0x203D，60 Hz 防闪步长）。
- **和原来行为的差别**：没有。
  - 新的固件代码只在给了 `CONN_INTERVAL_MS` / `HM0360_MAX_INTG_LINES` / `HM0360_FS_60HZ_LINES` 时才编进去。
  - `bleConnIntervalUnits` 只是记下当前间隔，默认镜像的行为不变。
- **为什么**：hub #134，阶段三。在直连下逐项测电流（M0–M8、N1），并看压低曝光上限对画面的影响（C2）。
- **验证**：左板，PPK2 3.7 V 接 BT1，每项 5 分钟，VGA JPEG q85，结果都贴在 hub #134。
  - 两块板直连空闲：3.59 mA。拔掉 J-Link 排线后 3.591 mA，排线不影响读数。复位脚复位和冷启动的读数一样。
  - 每秒存一张（M2）：5.58–5.62 mA，测了三次，误差约 0.036 mA。
  - 其他存图设置：存原始图 5.19 mA；固定曝光 5.94 mA，跳 128 张；主控 128 MHz 6.63 mA；QVGA 每 0.5 秒一张 5.00 mA。
  - 每 10 秒取一对（M3）：5.70 mA，XM3 开着麦。每 2 秒存一张（M4a）：4.75 mA。
  - 每 2 秒拍发（M4b）：4.69 mA，但左板只拿到一半的带宽，实际每 4 秒发一张，这个数要补测。
  - 连接间隔 15 / 30 / 105 / 450 ms：3.59 / 3.51 / 3.45 / 3.43 mA。macOS 都按请求给了，但空闲电流的大头不在蓝牙。
  - C2：最长积分压到 22 行 / 11 行时，读回的积分正好等于上限，增益补到 4× / 8×，灰度只降 3–4 %，JPEG 变大（噪声多），电流不变。
  - 和 Nordic 官方 pc-nrfconnect-ppk 的换算逐项对过：公式、默认系数、尖峰滤波、平均都一致。
  - 计数器缺口是切量程时计数器那几位读错，不是丢采样。按官方处理方法重放，平均值只差 0.0006 %。
- **遗留 / 下一步**：
  - 还没有和官方 Power Profiler 软件在实物上对读数，这批数仍是 🟡。
  - PPK2 自己存的校准系数还没读出来：serve 一直占着 PPK2，下次重启时会写进 summary。
  - M4b 要在两条连接均衡时补测，或者只连被测板测。
  - C3 / C4（拍运动的东西、偏暗的场景）要 Xiaomeng 在场。
  - 空闲 3.4 mA 具体耗在哪，属于第二轮。

## 2026-12-03 · 直连电脑的固件：断线不重启、0xBB R_TIME、0xB8 3、0xBC（PR #70，hub #124）

- **阶段**:固件 + 工具(硬件优化计划,"加上直连、桥留着",Xiaomeng 12-03;接口 hub PR #112,INTERFACES C2 / D2)
- **改了什么**:
  - `src/ble.c` / `ble.h`:
    - 断线不再重启,`recycled` 回调里重新广播;每次连接有编号(`bleConnection()`),发帧时连接一变就停;
    - 连上时把"在协议栈里的通知"计数重置;
    - `0xBB` 在 `controlWrite()` 第一行取时间,交给 `ringcmd.c`;
    - 发帧时每个包之后检查有没有 `R_TIME` 要插;
    - 开机用 `bt_rand` 取钟的代的初值。
  - `src/main.c`:断线 → 定时拍停、推流暂停(下一个 `0xB1` 继续);`0xBC` → 重启;不再因为数据通知关掉而重启。
  - `src/timesync.c` / `.h`:
    - 断线时冻结"桥 − 板子"的换算,重连后旧锚点作废,等桥的新参考点;
    - 新参考点让换算跳 > 50 ms 时,钟的代 +1;`timesyncHasReference()` 包括冻结的换算。
  - `src/snapshot.c` / `.h`:
    - 环的网格通用化:模式 2 是桥的时间、P 的整数倍,模式 3 是板子的钟、T0 + k·P;
    - 运行中再发 `0xB8 3`:新网格从 ≥ 现在 + 50 ms 的第一个点开始,换网格计数;
    - T0 太远(> 300 s)时先不挂硬件唤醒;断线停定时拍。
  - `src/ringcmd.c` / `.h`:
    - `0xB8 3`;环里每帧存拍下时"环的钟"上的时间(模式 2 桥的、模式 3 板子的,取出前不变)和板子的钟,
      钟的代变了(桥重启)才用板子的钟重算(`ringRebase`);`R_STATUS` / `R_TIME` 的"现在"按"当前的钟";
    - 没收到桥的参考点、也没开模式 3 的环时,`0xBA` 照旧回 `R_NONE` 5;
    - `R_TIME` 线程(协作式);`R_STATUS` 55 字节(状态 3、钟的代、网格换过几次 u16);
    - 任务和回复都带连接编号,断线后作废。
  - `src/image.c` / `.h`:记录 RTC0 上的拍摄时间(`imageCaptureLocal()`);没对时时帧头 `capture_us` 用 RTC0。
  - `boards/nrf5340dk_nrf5340_cpuapp.overlay`:`&ipc0 { zephyr,priority = <1 PRIO_COOP>; }`。
  - `tools/v3_flash.py`:网络核里不是 `net_ipc_radio.hex`(比较前 16 字节)时先烧网络核(hub #119 的新板)。
  - `host/protocol.py`:`time_command`、`ring_local_command`、`reboot_command`;`R_TIME` / `R_STATUS` 新字段的解析。
  - `host/bridge.py`:`disconnect()` 默认先发 `0xBC`、等桥看到这条连接断开(监督超时 4 s)再发 `X`,所以 `m2_test`、`v3_bringup`、`timed_capture`、`ble_bench` 等照旧拿到刚开机的板子。
  - `host/direct_test.py`:`Link.request / rtime / status`;断开时可以先发 `0xBC`。**新** `host/direct_accept.py`:`time`、`reconnect`、`ring3`。
  - `CLAUDE.md` 的"已定的决定"、`fw_nrf5340/README.md`、`host/README.md`。
- **为什么**:hub #124。直连时没有桥的参考点,原来不能开环、不能按时间取帧;断线就重启,环和钟都丢了。
- **和原来行为的差别**(都属于 hub #124 / INTERFACES C2 批准的改动,最后一条是 Xiaomeng 12-03 单独选的):
  - 断线不再重启(`fw/` 和 VueBuds 原来都重启),数据通知关掉也不再重启;
  - 定时拍断线即停;推流断线后暂停;
  - 没对时时 `0xB2` 帧头 `capture_us` 从日志计时器(`systemTimeGetUs`)改成 RTC0;
  - 环里每帧多存一份板子的钟(索引每帧 +8 B,RAM +4 KB),桥重启(钟的代变)时用它重算桥的时间、不清空环;
  - `R_STATUS` 从 52 字节变 55 字节(只在末尾加);
  - IPC 工作队列从可抢占 0 改成协作式 1。
- **验证**(两块新 V3,VGA,直连 MacBook Air;数字表在 hub #124):
  - **断线 10 次**(左板,模式 3 每秒 1 张,断开 3.5–29.8 s,其中 3 次断在取帧中):
    钟的代不变、钟连续(偏移只按约 20 ppm 漂);帧号连续、0 跳过;断线中间的帧按时间取得到、能解码。
  - **`R_TIME` 每遍 300 s**(环开着、约 1/4–1/2 时间在取帧):
    - 没在取帧时往返中位 23 ms、95 % 25–38 ms;交给协议栈 − 收到命令中位 0.12 ms;
    - 偏离直线(只取往返最短 10 %):单块 0.5–1.3 ms,左右合起来最坏 2.6 ms(两块)/ 1.2 ms(两块 + XM3 在录);
    - 漂移:左约 +19 ppm、右约 +14.5 ppm;
    - 修 IPC 优先级前,约 1/5 样本往返 0.33–0.4 s。
  - **模式 3 两块对齐 300 s**:各 301 张、0 跳过;按时间抽 30 张,CRC 30/30 一致、都在半个周期内;
    两块网格差从 +0.3 ms 到 −1.0 ms(晶振差 4.4 ppm,约 38 分钟到 10 ms);实际拍摄时刻差 −19 ms(两块唤醒到 FVLD 151.7 / 169.7 ms,曝光决定)。
  - **从缓存取一对 VGA JPEG**:XM3 不在录 2.50 s(左右到达差 1.8 s,Mac 排连接不均);XM3 在录 1.49 s(差 0.05 s)。
  - XM3 在录的那几遍,录音 0 丢样本、0 块晚到,通话链路没塌(sw-mac)。
  - 编译:V3L / V3R VGA、开发板 QVGA、Monitor 都没有警告。
  - **经桥回归**(Xiaomeng 插桥,XM3 没连;`m2_test.py --tests 1-8 --period-ms 2000 --duration 300` 和 `3s`):**全部 OK**,
    CRC 左 82 / 右 89 全部一致;测试 4 存 30 / 30、跳过 0;测试 6 一帧 0.54 / 0.56 s;测试 7 300 s 60 / 60。
    前两轮没过,查出两个问题并修掉:
    ① 环里存板子的钟、发出去才换算,同一帧的桥时间会随参考点漂几 µs,正好卡在拍摄时间上的查询翻过去(测试 2),
       违背"取出前不变",改回存拍下时的环钟时间(`f032bfb`);
    ② 没开环、没对时的 `0xBA` 回了 2 而不是 5(测试 3s);`Bridge.disconnect()` 发完 `0xBC` 不等就发 `X`,
       `m2_test` 把头几条命令发给了正在重启的板子(`1f4241f`)。
  - 最终固件 `1f4241f` 上又直连复查:模式 3 60 s 两块各 61 张、0 跳过、按时间 10 / 10、CRC 10 / 10;右板断线 3 次,钟的代不变、帧都在。
- **遗留 / 下一步**:
  - 取帧正在传的时候,`R_TIME` 排在已交给协议栈的 10 个包后面(两块 + 慢链路时约 0.37 s,XM3 在录时约 0.17 s);Xiaomeng 12-03 定不改,电脑端不用这些样本。
  - VGA JPEG q85 约 34 KB,环装约 220 张(1 fps 约 3.7 分钟)。
  - 板子自己报左右(hub PR #128,`mustardL` / `mustardR`)等合并后再做。

## 2026-12-03 · 不经过桥直连一块 / 两块 V3 的测速和一问一答脚本（PR #69，hub #119）

- **阶段**:工具(硬件优化计划阶段二,hub #119:"不用桥"这条路行不行)
- **改了什么**:
  - **新** `host/direct_test.py`:电脑自带的蓝牙直连一块或两块板,不需要 J-Link,不改固件。
    - `scan [--save v3-left]`:列出 `mustard`;只开一块板时把它的 macOS UUID 记下来。
    - `speed --board …`:先推流(`0xB1`)N 秒,算 KB/s;再重连一次,`0xB3` JPEG q85,热身一张后 `0xB2` 取 N 张,记从发命令到第一个包、
      传输、收齐的时间;两块板时同时发命令,记一对收齐的时间和左右到达差。
    - `rtt --board … --state one|two|two+xm3`:`0xB9` 一问一答,每次一行 jsonl(`side`、`m1`、`m2`、`b_us`、`state`、`wall`),
      格式和 pipeline 仓库的 `scripts/rtt_jitter.py` 约好。
    - 结果写 `logs/direct/<时间>-<label>/`(gitignore,不存图):`result.json` 里每段传输都有 `start_wall` / `end_wall`(`time.time()`),
      用来和同时录的音对时间;`events.jsonl` 边跑边写(连上、命令、第一个包、每秒字节数、断开),跑到一半被打断也有准确时间。
  - `host/README.md`:新增"不经过桥直连"一节。
- **为什么**:hub #119 要四个数:单板直连速率、XM3 录音时慢多少、两块同时直连、一问一答的抖动。原来的 `ble_bench.py`
  直连要用 J-Link 复位、只能连一块。
- **和原来行为的差别**:只加了电脑端工具,固件和其他脚本都没改。
- **验证**(MacBook Air 自带蓝牙;两块**新换的** V3,J-Link 还是 53001962 / 53001982;固件 `1ef718b` VGA,
  烧录前把板上原来的出厂程序存在 `~/vuebuds-fw/backup/2026-12-03-new-boards/`;板子的 RTT 日志:连接间隔 15 ms、2M PHY、数据长度 251、MTU 498):
  - 单板(XM3 没连接):推流 95–98 KB/s;取一张 VGA JPEG(约 34 KB)从发命令到收齐中位 1.19 s,其中传输 0.27 s;0 丢包。
  - XM3 在录音时,单板降到 29.5 KB/s(每个 15 ms 的连接事件只到 1 个包),取一张 2.0 s。
  - 两块同时(XM3 没连接):合计约 100 KB/s,但一块 80–88 KB/s、另一块 16–18 KB/s;取一对 3.0 s,左右差约 1.75 s。
  - 一问一答:来回中位约 28 ms,偏离直线 95 % 在 0.4–0.8 ms(用 sw-mac 的 `rtt_jitter.py` 算)。
  - 完整的表在 hub #119。
- **遗留 / 下一步**:
  - XM3 录音时测两块同时、测一问一答:没测成。XM3 的通话链路塌了以后耳机自己断开。三次都在 XM3 连上后约 5 分钟,和 Sony "没戴 5 分钟自动关机"对得上,
    和板子撞在一起是巧合(sw-mac 和 hub 在 #119 的分析)。等 Xiaomeng 戴着耳机再测。
  - 两块同时直连分得不均:是 Mac 蓝牙芯片的排法,两块板的固件报的连接参数一样。
  - `fw_nrf5340/tools/v3_flash.py` 只在网络核是空的时候才重烧网络核。网络核里有别的程序时(这次的新板),它只会烧应用核,
    板子启动后没有蓝牙。这次是手动用它里面同样的 nrfutil 命令烧的(recover → 网络核 → 应用核),脚本以后要补这个情况。
  - macOS 拿不到连接间隔和 PHY,只能挂 RTT 从固件日志里看。

## 2026-12-02 · PPK2 采集脚本（Source meter，上限 4.2 V）和一个设置的测量流程（PR #68，hub #113）

- **阶段**:工具(硬件优化计划阶段一,hub #113;Xiaomeng 笔记 `12.02 硬件讨论-2` §1.4 / §5)
- **改了什么**:
  - **新** `host/ppk2.py`:PPK2 Source meter 模式,`list` / `on` / `off` / `cycle`(关 N 秒再开)/ `record`。
    - 输出上限 `MAX_MV = 4200` 写死在代码里,超过直接拒绝,不提供绕过的参数;顺序固定:关输出 → Source meter → 设电压 → 开输出;
      命令结束(包括 Ctrl-C)都会关输出。
    - 录制:原始 4 字节采样先写文件,录完用库自己的换算(包括它的换量程滤波)转成 µA;检查每个采样里 6 位计数器的缺口。
    - 每次存 `logs/ppk2/<时间>_<label>/`:`current_uA.f32`(每秒 10 万点)和 `summary.json`(电压、时长、设置、固件提交号、
      开始时间、采样数 / 缺口、平均 / 最小 / 最大、每秒平均)。
  - **新** `host/power_run.py`:一个设置的整套流程:[烧录(`v3_flash.py`)] → PPK2 关 2 s 再开 → 等桥重新连上 → 发设置命令
    (idle / ring / ring-fixed / ring-fetch / timed,格式、周期、桥连接间隔)→ 等几秒 → 录(不读 RTT)→ `0xB9` 查这段时间存了几张、
    跳了几张。`--no-bridge` 只用 PPK2。
  - `host/requirements.txt`:`ppk2-api` 固定在 IRNAS GitHub 提交 `6f5cdcc`(Nordic 不出 PPK2 的 Python API、指向这个库;
    PyPI 0.9.2 少了打开时清缓冲的修复)。`host/README.md`:用法、安全、阶段三要先和 Power Profiler 软件对一次电流。
- **为什么**:hub #113(Xiaomeng 12-02 说"开始"):第一轮功耗测量(M0–M8、N1、M7)要脚本化;BT1 只能 3.0–4.2 V,PPK2 能出 5 V。
- **和原来行为的差别**:只加了电脑端工具,固件和其他脚本都没改。
- **验证**(MacBook,只插 PPK2,序列号 C3A34C88159D,VOUT 空着、只接 Xiaomeng 的万用表,没接板子):
  - 先用假的 PPK2 数据流测脚本:4.3 V / 4201 mV / 5 V 都拒绝,而且拒绝的电压不会发到 PPK2;没设电压时不能开输出;
    电流换算和公式一致;人为丢掉的 3 个采样点能被计数器查出来。
  - 认设备、读元数据:HW 38900,这台自己的 5 档校准常数都读到了。
  - ① 3.70 V 开 120 s:**万用表读 3.7 V**。② 关 5 s 再开:命令顺序正确,但这次**没人看表,电压的掉落没有从外面核对**,
    留到阶段三看板子有没有重启。③ `on` / `cycle` / `power_run.py` 设 4300 mV 都输出 `REFUSED 4300 mV refused: above the 4200 mV limit`,
    退出码 2,没有打开 PPK2。④ 空载录 10 s:990720 个采样,计数器 0 个缺口,平均 4156.9 µA。
- **遗留 / 下一步**:
  - ①②④ 时 VOUT 只接着万用表,电流读到约 4.16 mA(第 2 档,读数稳定)。**表笔拿掉后再录 10 s:平均 0.157 µA,100 % 在最低档(第 0 档)**,
    ADC 原值约 136,991232 个采样、0 个缺口;所以那 4 mA 是表那一路在耗电(3.7 V / 4.16 mA ≈ 0.9 kΩ,档位或接线原因没查),不是库或换算的问题。
    电流准不准仍然要在阶段三和 Power Profiler 软件对一次。
  - 实际采样数比按时长算的少约 1 %(990720 / 1000784),计数器没有缺口,像是开始测量时有约 0.1 s 的延迟,影响不大,记一笔。
  - 阶段三:接板子、和 Power Profiler 软件对一次电流,然后跑第一轮。

---

## 2026-11-23 · V3 四份镜像 + 不用人工的烧录命令 + VGA 在 V3 上的环形缓存实测(PR #67,hub #104)

- **阶段**:工具 / 上板验证(Xiaomeng 11-23:界面上选 VGA / QVGA,不一样就重新烧;默认 VGA;不做运行时切换,接口不改)
- **改了什么**:
  - **新** `fw_nrf5340/tools/v3_images.py`:从当前提交全新编译 V3L / V3R × QVGA / VGA,放到 `~/vuebuds-fw/v3/`(`V3L_VGA.hex` 等应用核镜像、`net_ipc_radio.hex`、`manifest.json`(提交号、板、分辨率、sha256)、`v3_flash.py` 副本);有没提交的改动就拒绝。四份的网络核完全相同,所以切分辨率只烧应用核。
  - **新** `fw_nrf5340/tools/v3_flash.py`(给 sw-mac 设置页的 `camera.flash.command`,`python3 ~/vuebuds-fw/v3/v3_flash.py --serial {serial} --image {image}`):只认 53001962 / 53001982,按清单 sha256 拒绝装错边的镜像;查网络核(锁着 / 不能访问 → recover + 网络核 + 应用核;空的 → 先烧网络核);只擦应用核镜像覆盖的范围、读回校验、复位。退出码 0 / 2 拒绝 / 3 失败 / 4 找不到 J-Link 或板子没电(`LOW_VOLTAGE`);最后一行 `OK …` / `FAIL …`。第一版用 `nrfutil device list --serial-number`,这台 Mac 的 nrfutil 没这个参数,sw-mac 第一次用就全部退出 4(没动板子),已修。
  - `host/m2_test.py` 测试 1:`now` 改成"在发请求和收到回复之间 ±100 ms"(`R_STATUS` 在主线程存完当前这帧后才组,VGA 时可能晚近 1 s;原来按发请求的时刻比,VGA 上必然超);帧数期望按周期算(1 s 时和原来一样 4–7、≥ 9)。
  - `host/v3_bringup.py ringtime`:加 `--pairs N`(两块板同时取同一时刻)和环能存多少张的换算。
  - `fw_nrf5340/README.md`:镜像和烧录命令一节。固件没改。
- **验证**(两块 V3 接相机,VGA,JPEG q85,64 MHz,PSRAM 四线,经桥):
  - 烧录:两块同时 7.2–7.3 s(只烧应用核);拒绝桥序列号、装错边、不存在的文件、网络核镜像(都退出 2,不碰板子);擦掉左板网络核后 18.3 s(先烧网络核)、之后蓝牙正常。`nrfutil device recover` 后网络核这次仍可访问、内容还在,脚本照常只烧应用核,蓝牙正常;网络核锁着时走 recover 那条路这次没遇到(11-22 的 `west flash --recover` 是同样的做法)。
  - `m2_test.py`:测试 2–6、7、8 OK;测试 1 在 1 s 周期下只有"换成 500 ms"那一步不过(VGA 存一张要 ~0.87 s,500 ms 必然跳过,预期);用 2000 ms 周期(换成 1000 ms)全部 OK,换周期后间隔正好 1000 ms。
  - **每秒一张**:连续 300 s(每 5 s 两块各取一次)302 帧、跳过 0;测试 4 边不停取边拍 60 s,跳过 0。唤醒 → 存完 左 861 / 868 ms(中位 / 最大)、右 874 / 882 ms;其中 FVLD 在 171 / 186–192 ms、采完 +542 ms、编码 + 写 315 ms。余量约 120 ms,和画面有关(#92 时左板画面 24 KB 要 948 ms)。
  - **环容量**:这次 JPEG 平均 17.4 KB → 7.5 MB 约 440 张 ≈ 7.3 min(1 s 一张;索引上限 512)。
  - **取帧**(经桥):一帧中位 0.33–0.63 s、最大 0.72 s;一对(两块同时)中位 0.48 s、最大 0.54 s(10 对);一段 10 张 4.4–5.0 s。
  - **整秒后多少 ms 拍**:左 171.0 ms、右 186–192 ms(两块同一整点差约 −21 ms;QVGA 时两块都是 119.6 ms)。
  - CRC:取回的帧和存的时候全部一致(测试 1–6 左 21 / 右 32,测试 7 各 60,0 不一致);所有 VGA 日志 0 坏帧。
- **遗留 / 下一步**:VGA 每秒一张余量只有约 50–120 ms,画面复杂时 JPEG 更大、编码更久就会跳过(`R_STATUS` 的 skipped 会加);可选做法(都要 Xiaomeng 定):周期 1.5 s、128 MHz(编码快一倍)、`RING_EARLY_ARM`。

## 2026-11-22 · V3：PSRAM 默认四线、LDO 1.8 V、R_STATUS 加相机字节(PR #66,hub #92)

- **阶段**:V3 后续(hub #92,Xiaomeng 11-22 同意)
- **改了什么**:
  - `src/psram.h`:**只在 V3**(`BOARD_V3`)默认改成**四线 48 MHz、64 B 一段**;开发板仍是单线 48 MHz / 32 B。开机自检照旧(现在用四线跑),不过就退回片内 RAM,和原来一样。
  - `src/pmic.c`(只在 V3):SBB2 之后把 LDO(+1V8)从 OTP 默认 0x28 = 1.85 V 调到 **0x24 = 1.80 V**(往低调,在 PSRAM 1.62–1.98 V、nRF 1.7–3.6 V 范围内),回读打日志;`pmicInit()` 的返回值也要求 LDO 回读对。
  - `src/camera.c/.h`:`cameraState()`(0 还没检测 / 1 在 / 2 没找到):`cameraInit()` 检测后、V3 的 `cameraProbe()` 后更新。`src/ringcmd.c`:`R_STATUS` 末尾加这个字节(51 → 52 字节,INTERFACES C2,hub PR #95),RTT 那一行加 `camera N`。
  - `host/protocol.py`:`R_STATUS` 多一个 `camera` 字段,51 字节的旧回复给 `None`(`unpack_from` 本来就忽略多出的字节)。`host/m2_test.py` 测试 1 检查它(开机后 0 或 1,开环后 1)。`host/v3_bringup.py`:`b1-ble` 要求没相机时为 2;新加 `ringtime`(开环 N 秒,RTT 取每帧"唤醒 → 存完"和"编码 / 拷贝 + 写 PSRAM",电脑端取帧时间)。
- **为什么**:hub #83 后续三件。V3 的 PSRAM 在板上走线,四线 8–96 MHz 都 0 错(#83 B1);board.yaml 写着 LDO 由固件设 1.8 V;sw-mac 要能从 `R_STATUS` 知道相机在不在。
- **和原来行为的差别**:开发板:`R_STATUS` 多 1 字节(值 0 → 第一次拍照后 1 / 2),其余不变;镜像和 main(e419561)比,只有 `cameraInit`(+0x14)、`drainReplies`(`sendStatus` 内联在里面,+0x10)变了,新增 `cameraState`、`m_state`;PSRAM 函数和网络核镜像完全相同。V3:PSRAM 四线、LDO 1.8 V。
- **四线选哪一档**:48 MHz(和开发板单线同一个时钟,是能过的最高 96 MHz 的一半)、64 B 一段:CE# 最长读 3.6 / 写 4.2 µs(1000 段里最坏,`[5f]`),不到 tCEM 8 µs 的一半;128 B 一段要约 7.2 µs,太贴近。
- **验证**(两块 V3 接相机,经桥):
  - `b1-psram`(`HW_TEST;HW_TEST_PSRAM_ONLY`,默认四线):两块 **ALL PASS**:[5f] CE# 最坏 3.6 / 4.2 µs;[5g] 写 7.3 / 读 6.6 MB/s(单线时 2.7 / 2.7);**8 MB × 2 遍 0 错**(一遍写 2.0 s、读 + 比较 3.75 s;单线 3.9 / 5.5 s);非对齐 400 次 0 错。
  - 开机:`[pmic] +1V8 LDO 0x28 -> 0x24: 1850 -> 1800 mV`(之后复位保持 0x24);SBB2 仍 0xe8 2.80 V;ERCFLAG 0x00;`[psram] QSPI quad 48 MHz, 64 B bursts`,开机自检 OK。
  - 环形缓存一帧(`v3_bringup.py ringtime`,中位,左 / 右):

    | | 单线(改之前) | 四线 |
    |---|---|---|
    | QVGA JPEG q85:编码 + 写 PSRAM / 唤醒 → 存完 | 68.0 / 59.4 ms;283 / 273 ms | 65.8 / 58.2 ms;280 / 272 ms |
    | QVGA 原始 76.8 KB:写 PSRAM / 唤醒 → 存完 | 50.4 ms;265 ms | **33.1 ms;248 ms** |
    | VGA 原始 300 KB:写 PSRAM / 唤醒 → 存完 | 204.8 ms;828 / 737 ms | **135.7 ms;759 / 667 ms** |
    | VGA JPEG q85:编码 + 写 / 唤醒 → 存完 | 328.7 / 306.9 ms;952 / 838 ms | 323.7 / 304.2 ms;948 / 835 ms |
    | 取一帧(经桥) | QVGA JPEG 0.18 / 0.10 s,原始 1.35 s;VGA 原始 6.2 / 6.0 s | 0.19 / 0.11 s,1.4 s;5.7 / 5.4 s |

    JPEG 时间主要是编码,四线只省 2–3 ms;原始格式写 PSRAM 省 1/3。取帧受 BLE 限制,没变化(差别在噪声里)。
  - `m2_test.py` 1–8 全部 OK:`R_STATUS` 开机后 camera 1(V3 开机就检测);测试 4 取 305 / 524 帧、跳过 0;测试 5 左 − 右 +0.05 到 +0.09 ms;测试 7 300 s 60 / 60、跳过 0;CRC 左 82 / 右 86 全部一致;0 坏帧。
  - 编译:V3L / V3R QVGA、VGA、V3 `HW_TEST;HW_TEST_PSRAM_ONLY`、DK QVGA、DK `HW_TEST` 都通过。
  - 一次 `ringtime`(VGA 原始)里左板没收到 `0xB3` / `0xB8`(RTT 里没有 `writing to 1403 0xb3/0xb8`,对时和取帧都收到了),重跑正常、m2_test 里没出现;记一笔,像是桥那边丢了一次写。
- **遗留 / 下一步**:board.yaml 里其它"固件设置"项没做:VSYS_REG 4.3 V(充电器寄存器,F7)、SBB0 可选降到 2.0 V(只会减少 LDO 余量,不做)、电源键 5 s 关机(F7)。开发板(杜邦线)仍是单线。

## 2026-11-22 · V3 第二段 B2–B4 结果 + 上板脚本汇总修正(PR #65,hub #83)

- **阶段**:上板验证 / 工具
- **改了什么**:`host/v3_bringup.py` 的 `record()`:同一关左右分开跑(`--side L` 再 `--side R`)时合并,原来后跑的会把先跑的盖掉(`b4` 表里左板 PSRAM 一栏因此是空的)。固件没改。
- **为什么**:hub #83 第二段(Xiaomeng 11-22),补上 PR #64 合并后的 B2–B4 结果。
- **验证**(两块 V3 接 HM0360,经桥,QVGA、JPEG q85):
  - B2:两块相机都是 HM0360 **硅片版本 0x03**;`0xB2` 10 / 10 张,请求 → 收到中位 0.46 s(9.4 / 5.1 KB);唤醒 → FVLD 左 119.6–119.8、右 119.5–119.7 ms,固定(和开发板上 0x03 那块的 120.7 ms 一样)。图像正常(320×240,没有噪点 / 竖条 / 错位)。
  - B3:`m2_test.py` 1–8 全部 OK。测试 4:60 s 取 319 / 507 帧,存 60 / 60,跳过 0。测试 5:同一整点 17 对,**左 − 右 +0.18 到 +0.32 ms**(开发板两块版本不同时约 −100 ms)。测试 6:一帧 0.18 / 0.11 s。测试 7:300 s 60 / 60,跳过 0、覆盖 0。CRC 左 82 / 右 86 全部一致;RTT 里 0 坏帧。
  - B4:开发板 vs V3 对比表在 hub #83(评论 7090154917):PSRAM 四线在 V3 上 8–96 MHz 都过(开发板杜邦线上不过),其余和开发板一致;时间类数字和场景(JPEG 大小)有关,只能说明不比开发板慢。
- **遗留 / 下一步**(都要 Xiaomeng 定):V3 上 PSRAM 默认改四线;LDO 1.85 → 1.8 V 等 board.yaml 里"固件设置"的项;`R_STATUS` 加相机字段(INTERFACES C2)。没测:电源键、电池、充电、LED、功耗、蓝牙距离、128 MHz、秒表端到端(不在 #83 里)。

## 2026-11-22 · V3 板（balsamic3）作为编译选项进正式固件 + 上板脚本（PR #64,hub #83 第一段）

- **阶段**:V3 迁移(hub #83 / #8;STATUS F2、H1、H2 的一部分)
- **改了什么**:
  - `fw_nrf5340/tools/dk5340.py`:`--board V3L|V3R` → `-Dfw_nrf5340_CAM_BOARD=V3_L|V3_R` + `EXTRA_DTC_OVERLAY_FILE=boards/balsamic3.overlay`;`--snr` 按外接 J-Link 烧录 / 抓日志(没给时读 `host/v3_boards.local.json`);编译目录 `build_v3l_qvga` 等;V3 的 RTT 用 1 MHz。
  - `CMakeLists.txt`:`CAM_BOARD`(DK 默认 / V3_L / V3_R)→ 宏 `BOARD_V3`、`BOARD_SIDE`。
  - **新** `boards/balsamic3.overlay`:沿用 `fw_v3_test/`(10 月在 V3 上验证过):32.768 kHz 晶振用模块内的负载电容(ISP2053 DS R11 p.8)、关 VDDH 稳压器(VDD = VDDH = +1V8)。32 MHz 晶振 Zephyr 默认就不加片内电容,和模块一致。引脚和开发板完全相同(board.yaml 逐脚核对过:相机、I2C、QSPI PSRAM);FSIN 在 V3 上没接,HW_TEST 跳过 FSIN 项。
  - **新** `src/pmic.c` / `.h`(只在 V3 编译):`main()` 第一件事把 MAX77650 SBB2(相机 AVDD)从 3.3 V 调到 2.8 V(同 `fw_v3_test`),再打印 STAT_GLBL / CID / ERCFLAG / 充电输入状态和各路的寄存器值。LDO(+1V8)、LED、充电、电源键都不动。
  - `src/camera.c`:`cameraProbe()`(只在 V3):开机开 MCLK、复位、静默读 0x0000–0x0003,打印 `[camera] no camera …` 或型号 + 硅片版本,然后关 MCLK、XSHUTDOWN 拉回低。`compat/i2c.c` 加不打日志的 `i2cTryRead16()`(只在 V3)。
  - `src/snapshot.c`:**所有板子**:找不到相机时同时停掉定时拍 / 环形缓存,`R_STATUS` 回状态 0(原来 `0xB8 2` 后状态一直是 2,但一张也不拍)。
  - `host/protocol.py`:`BOARDS` 加 `v3-left` / `v3-right`(序列号、地址从 `v3_boards.local.json` 读,gitignore);`tools/devtools.py`:`SWD_KHZ` 按 J-Link 序列号选 SWD 速度(V3 1 MHz),`RttLogger` / `jlink_commands` 都用它。
  - **新** `host/v3_bringup.py`:第二段的关卡脚本,`b0`(认 J-Link、左右、读芯片)→ `b1`(烧正式固件,看 PMIC / 各路 / PSRAM 开机自检 / 没接相机 / 蓝牙地址)→ `b1-psram`(HW_TEST 只测 PSRAM:单线、8 MB × 2、四线)→ `b1-ble`(桥连两块板、`R_STATUS`、没相机时的行为)→ `b2`(相机型号和硅片版本、`0xB2` JPEG 经桥、唤醒到出帧)→ `b3`(`m2_test.py` 1–8)→ `b4`(开发板 vs V3 对比表)。每关只做自己的事,结果写 `logs/v3/summary.json`。
- **为什么**:Xiaomeng 11-22:开发板上的功能做完了,正式固件移植到 V3,两块板快速过一遍;开发板的编译结果不能变。
- **和原来行为的差别**:开发板上只有一处:找不到相机时停掉定时拍 / 环形缓存(上面 `snapshot.c`)。V3 的代码都在 `BOARD_V3` 里。
- **验证(第一段,没有板子)**:
  - 编译:V3L、V3R、V3L + `HW_TEST;HW_TEST_PSRAM_ONLY`、DK QVGA、DK `HW_TEST` 都通过。V3 的 `zephyr.dts`:`lfxo` 为 external、`vregh` disabled;`.config` 和 DK 只差 `REGULATOR_HV` 一项。
  - 开发板编译结果:和改动前的 `main`(870d836)比,符号表只有 `request`(snapshot.c)变了大小(0xa4 → 0xc0),网络核镜像完全相同;V3 的函数 / 字符串(`pmicInit`、`cameraProbe`、`[pmic]`)不在 DK 镜像里。
  - 没有在 V3 上跑过:第二段(hub #83)按 `v3_bringup.py` 上板后补结果,通过后再合并。
- **验证(第二段 B0 / B1,两块 V3,没接相机,11-22)**:
  - B0:左 V3L = 外接 J-Link 53001962,右 V3R = 53001982(序列号小的是左);VTref 1.86 / 1.89 V;FICR PART 0x5340、VARIANT `CLAA`。
  - 两块的**网络核**出厂开着读保护(应用核没有):Xiaomeng 同意后 `west flash --recover` 整片擦除 + 烧录;单独 `nrfutil device recover` 后网络核复位又锁上,`west flash` 仍失败,要用 `--recover` 一次做完。之后 `dk5340.py flash --snr` 正常。
  - B1:MAX77650(DIDM 0)、ERCFLAG 0x00;**SBB2 回读 0xe8 = 2.80 V**(右板第一次开机看到 0xf2 3.3 V → 2.8 V;nRF 复位时 PMIC 不断电,保持 2.8 V);LDO / SBB1 / SBB0 寄存器换算 1.85 / 1.20 / 2.05 V(没表测,Xiaomeng 说不用量)。PSRAM 开机自检 OK,`[camera] no camera`,正常启动。
  - PSRAM(`HW_TEST;HW_TEST_PSRAM_ONLY`):单线 8–96 MHz 0 错,默认单线 48 MHz 写 / 读 2730 KB/s、CE# 最长 7.1 µs;**8 MB × 2 遍 0 错**;**四线 8–96 MHz 0 错**、单线 / 四线交叉 0 错(开发板杜邦线上四线不稳,V3 上稳;默认仍是单线)。唯一 FAIL 是 [1] HM0360 I2C(没接相机)。
  - 蓝牙经桥同时连两块:`R_STATUS` psram 0、环 7680 KB、synced 1;没相机时 `0xB8 2` → 状态 0、`0xB2` 没有帧。
  - `v3_bringup.py` 修一处:`nrfutil device list --json` 的设备列表在 `data.data.devices`。
- **遗留 / 下一步**:
  - LDO 1.85 → 1.8 V、VSYS_REG 等 board.yaml 里写着"fw sets"的设置没做(没在板上验证过,不在 #83 里)。
  - 除 SBB2 外各路电压的换算用的是数据手册的步进,要和表测(TP25 / TP27 / TP28)对一下。
  - `R_STATUS` 里没有单独的"相机"字段;没接相机靠日志和 `0xB8 2` 后状态 0 看出来。要单独字段需要改 INTERFACES C2。
  - 外接 J-Link 用 `nrfutil` 烧录在 V3 上可以(解锁后)。
  - B2(接相机)/ B3 / B4 在 hub #83 里继续,合并后另补。

## 2026-11-21 · VGA 存进环更快（编译选项）+ 左板自动曝光检查（PR #63,hub #68 第 2、3 项）

- **阶段**:F9 / F6(hub #68 第 2、3 项)
- **改了什么**:
  - `src/snapshot.c`:
    - 每张环形缓存的图打一行 RTT `[ring] timing: fvld +a done +b, stored +c ms`,都是相对拍摄时刻 T 的毫秒数。
    - **编译选项 `RING_EARLY_ARM`**(默认关):采完后在这里等帧边界(最多等到睡眠超时),先排好下一次唤醒再编码,让编码和下一次唤醒到第一个 FVLD 的 0.2–0.3 s 重叠。槽要等存完才 arm(arm 会清零槽,第一次试时就因此存成了全黑);存完前下一次的第一个 FVLD 已经来了的话,改拍下一帧并打日志。
  - `src/camera.c` / `capture.c`:`cameraWaitAsleep()`、`capture_asleep_count()`(给 `RING_EARLY_ARM` 用)。
  - `src/ring.c`:`ringDropNewest()`。
  - `src/camera.c`:**编译选项 `CAMERA_REG_DUMP`**,开相机后把传感器的 ID、版本、曝光和 AE 寄存器打到 RTT。
  - **新** `host/ring_period_test.py`:每个周期下两块板的环形缓存能不能按时存,以及每张图各阶段的耗时。
  - **新** `host/ae_check.py`:跑一段环形缓存后把每张取回来,记曝光寄存器、亮度、唤醒 → FVLD;对比两块板的寄存器。
- **和原代码的行为差异**:默认编译只多了每张一行 `[ring] timing` 日志,其他不变。128 MHz(`CPU_128MHZ`,10-11 就有)和 `RING_EARLY_ARM` 都是编译选项,默认不开(hub #68:不改 main 的默认值)。
- **验证 · 第 2 项 VGA**(两块板,JPEG q85,存的时候压,每种 45 s;时间是相对 T 的毫秒数,左 / 右板):

  | 做法 | 1.0 s | 1.2 s | 1.5 s | 第一个 FVLD | 读出 | 编码 | 存完 |
  |---|---|---|---|---|---|---|---|
  | 64 MHz(现在的默认) | 都跟不上(各存 23 / 45 张) | 左跟不上、右按时 | 都按时 | +391(最多 538)/ +250 | 371 / 374 | 464 / 418 | +1221 / +1047 |
  | **128 MHz** | **都按时** | 都按时 | 都按时 | +3–11(左板这段很亮)/ +251 | 371 / 374 | 236 / 214 | +614 / +842(最多 +862) |
  | 64 MHz + `RING_EARLY_ARM` | 都按时 | 都按时 | — | +209 / +251 | 371 / 374 | 456 / 404 | +1109 / +1102(下一次的 FVLD 在 +1209 / +1251,余量只有约 100 ms) |
  | 128 MHz + `RING_EARLY_ARM` | 都按时;**0.8 s 也按时** | — | — | +210 / +251 | 371 / 374 | 240 / 210 | +873 / +888 |

  - 慢在哪:唤醒 → 第一个 FVLD 是传感器自己测光,固件已经不跳帧(`MONITOR_SKIP_FRAMES = 0`),没有能少等的帧;左板跟着曝光变(0–540 ms),右板固定(VGA 250 ms)。读出 371 ms 由帧长决定。剩下就是编码:VGA 现在晚上的画面 JPEG 有 50–74 KB,64 MHz 编码要 0.4–0.46 s(10-11 白天约 11 KB、0.32 s)。左右差约 140–170 ms:主要是左板第一个 FVLD 晚(曝光),其次是左板 JPEG 更大。
  - 想缩短唤醒后的等待:能动的只有"最长积分时间"(`MAX_INTG`),但会让暗处变暗,没有试。
  - 每次睡眠都走超时(QVGA 16 ms、VGA 30 ms),帧边界没触发。试过先排睡眠、再读曝光(I2C),没有变化,所以不是 I2C 的问题;Monitor 里这种情况只有约 5%。原因没查出来,现在的代价只是每张多开 16–30 ms 的 MCLK。
- **验证 · 第 3 项 左板自动曝光**(两块板,QVGA,JPEG q90,每秒一张,180 张,`ae_check.py`;两块板各对着自己面前静止的画面):
  - 寄存器只有一处不同:**传感器硅片版本 0x0002,左 0x01、右 0x03**。AE 的设置(目标亮度、回差、阻尼、最大积分 / 增益等,0x2000–0x203F)完全相同。
  - 左板:画面静止时**不来回摆**。180 张里 174 张唤醒 → FVLD 为 11–13 ms,平均灰度约 103;只有开头 3 张和第 54–57 张变过(灰度 6–128,应该是光线变了)。
  - 右板:数字增益在 848–1020 之间来回调(灰度 61–71),但唤醒 → FVLD 一直是 120.7 ms。
  - 两块板的积分时间都顶在最大值 272(晚上室内,靠数字增益)。
  - 推测:唤醒 → FVLD 的规律不同和硅片版本有关。版本 0x01 跟着曝光走,0x03 固定。11-20 左板 0–200 ms 的摆动,应该是当时画面或光线在变。要 Xiaomeng 把两个相机对着同一处、在不同亮度下各拍一段,才能确认。
  - 亮度台阶:按"相邻 8 行平均亮度的最大跳变"统计,两块板几乎每张都超过 10,是画面里本来的边缘,这个指标分不出台阶。要看图才能判断,没有做。
- **遗留 / 下一步**:128 MHz 和 `RING_EARLY_ARM` 要不要做成 VGA 的默认,写在 hub #68 等 Xiaomeng 定。睡眠超时的原因还没查。

## 2026-11-21 · M2：环形缓存 / 查状态 / 按时间取帧 + 对时方案 E 进 main(PR #62,hub #68 / #39)

- **阶段**:M2 固件(工作台 F3 / F4;hub INTERFACES C1 / C2 / D,Xiaomeng 11-21 同意,hub PR #28)
- **改了什么**:
  - 合并 `feat/time-sync`(对时方案 E,hub #39 第 3 步)和 `feat/ring-buffer`(PSRAM 环形缓存,hub #39 第 2 步)。这两个分支之前没进 main,这里一起记:
    - `src/timesync.c`:RTC0 计控制器 µs,网络核在控制器 RTC 启动时经 IPC 清零。用连接事件锚点和桥发的 `0xB5` 换算到桥的时间;FVLD 边沿 → RTC0 CAPTURE2;`0xB7` 在 T 硬件唤醒。
    - `src/ring.c`:帧首尾相接存 PSRAM,512 帧时间索引,存时压 JPEG / 取时压。
    - 桥 `central.c`:`Q` 问时间、`T` 定时写、自己数 RTC0 回绕。
    - 电脑端 `host/timesync_test.py`、`host/bridge_clock_test.py`。
  - **新** `src/ringcmd.c` / `.h`:`0xB8 2 <P>` / `0xB8 0` / `0xB9` / `0xBA 0–3`,回复 `R_STATUS` / `R_FRAME` / `R_NONE` / `R_DONE`(数据特征,包标志 bit2)。
    - 取帧和回复由一个比主线程低的发送线程做,一帧的包连续发、回复在两帧之间。
    - `R_STATUS` 在开机 2 s 内等 PSRAM 自检出结果再发(最多约 2.5 s),所以 PSRAM 状态只会是接口里的 0–3。
  - `src/snapshot.c`:环形缓存的拍摄调度。
    - 每次在桥时间 P 的下一个整数倍硬件唤醒(`cameraWakeAt`),赶不上的整点记"跳过"。
    - 开机第一次 `0xB8 2` 先拍一张启动传感器,这张不存。
    - 固定曝光时传感器不睡,取 T 之后的第一帧。
    - 环开着时的 `0xB2`:取消还没开始的那次定时拍(离唤醒 > 3 ms 时),马上拍一张,存进环,再发 `R_FRAME` + 帧;如果定时那张已经在拍,就把那张作为回答。
    - `0xB8 1` / `0xB8 2` 互斥,后发的生效。
    - `snapshotHandOver()`:`0xB8 0` 后可以 `0xB1`(sw-mac 的建议,写在接口里)。
  - `src/ring.c` / `.h`:
    - 环占 PSRAM 前 7.5 MB(`RING_BYTES`),后 512 KB 给 `image.c` 直接发的图做编码输出,所以停下后拍 `0xB2` 不会冲掉环。
    - 没有 PSRAM 时环放在编码器后面的片内 RAM 里。
    - 索引里加了曝光寄存器和帧头标志,取出时原样发回。
    - 加了索引锁和"正在发的帧不被覆盖"(pin)。
    - 新增按帧号查找、范围查找;拍摄时间直接用 u64(桥时间)。
  - `src/psram.c`:读写加互斥锁(发送线程读的同时主线程在写)。
  - `src/ble.c`:`bleSendReply()`、`bleLock()`;`bleSendImage()` 整帧持锁。
  - `src/image.c`:编码输出挪到 PSRAM 的 `RING_BYTES` 之后;记下 u64 拍摄时间;加 getter。
  - `src/camera.c`:`cameraCancelWakeAt()`。
  - `fw_bridge/src/central.c`:**"ready" 改到 CCC 写完成之后再报**。原来是写一发出就报 ready,板子要约 60 ms 后才开通知,在这之间发的命令,回复会丢。
  - `host/protocol.py`:回复包解析(`FrameAssembler(on_reply=…)`)、M2 命令构造。
  - **新** `host/m2_test.py`:跑 hub #68 第 1 项的全部测试,给 sw-mac 写客户端时对照。
- **和原代码的行为差异**:
  - 帧头 `capture_us`:收到桥的参考点后是桥的时间(低 32 位,标志 `0x01`);之前是板子自己的 HFCLK 定时器。
  - 新命令 `0xB5` / `0xB7`(对时)、`0xB8 2`、`0xB9`、`0xBA`;桥新命令 `Q` / `T`。
  - **`0xB8 0` 现在回一个 `R_STATUS`**(定时拍时也回);`0xB8` 参数不对时回 `R_NONE 4`(原来只打日志)。旧版 `protocol.py` 不认回复包,要用这一版。
  - `0xB8 0` 后可以发 `0xB1`(原来一次开机只能用一组)。
  - 编码输出在 PSRAM 里的位置从 0 挪到 7.5 MB 处。
  - 桥的 ready 晚约 60 ms 报出。
  - Monitor 的环形缓存测试(`MONITOR_RING`)也是 7.5 MB;拍摄时间不再扩展过 32 位回绕(只是测试)。
- **验证**(两块板 + 桥,QVGA、JPEG q85、每秒一帧、存的时候压;`host/m2_test.py`,RTT 在 `host/logs/m2/`):

  | 测试 | 结果 |
  |---|---|
  | 1 开 / 停 / 换周期 | `R_STATUS` 每个字段都对:状态、周期、格式、帧数、帧号连续、时间间隔、现在时间和电脑换算差 < 100 ms、已用 / 总 KB(7680)、跳过 0、PSRAM 0、已对时 1。<br>换 500 ms 后的间隔 500 ± 5 ms。停后 2 s 没有新帧。重新开始时环清空 |
  | 2 四种取法 | 两块板各 8 种情况全部取到预期的帧(最近 ×2、不晚于 ×3、帧号、范围 ×2,n 截断正确)。<br>`R_FRAME` 的帧号、时间、长度和帧头一致,标志 `0x09`。取回的 51 帧 CRC 和存进去时 RTT 记的一致 |
  | 3 `R_NONE` | 0 已被覆盖、1 还没拍到(按时间 / 按帧号)、2 环是空的、3 正忙、4 参数不对(n = 0、t1 > t2、模式 7)、5 未对时:两块板都按预期 |
  | 4 取帧时不停拍 | 60 s 里不停取最新帧(左 191 / 右 173 帧),同时存了 61 / 60 帧,**跳过 0** |
  | 5 环开着时 `0xB2` | 先 `R_FRAME` 再帧,也存进了环。<br>两块板同一整点的 14 对:拍摄时间 − kP,左 17–24 ms、右 120.7 ms(sd < 0.05 ms),左 − 右约 −97 到 −103 ms(自动曝光,见 hub #39) |
  | 6 取帧耗时 | 一帧(16–20 KB)中位 0.30 / 0.35 s,最长 0.45 s;一段 10 张 2.9–3.7 s |
  | 7 连续 12.6 min | 环一直开着(757 帧,两段 `--no-reset` 接着跑),每 5 s 两块板各取一次:148 / 148 全对,R_NONE 0,跳过 0。<br>环写满后覆盖了 286 / 375 帧。第二段 148 帧 CRC 全部一致 |
  | 8 `0xB8 0` 后 `0xB1` | 推流开始(8 s 里 14 / 19 帧),之后还能从环里取帧 |

  编译:QVGA / VGA / Monitor(`MONITOR_RING;RING_TEST_CYCLE`)都通过。
- **遗留 / 下一步**:
  - 每次硬件定时唤醒(`0xB7` / `0xB8 2`)之后,睡眠都走 16 ms 超时(`no frame boundary within 16 ms`),11-20 的对时日志里就是这样(175 / 175)。帧边界的 PPI 没触发,原因没查,放到 #68 第 2 项(VGA 唤醒耗时)一起看。
  - `0xBA 2` 的范围里一张都没有、而 t2 不早于最旧帧时,回原因 1(还没拍到);接口没写这种情况,已写在 hub #68。
  - 左右拍摄时刻差约 100 ms(左板自动曝光),Xiaomeng 11-21 定在开发板上先接受;#68 第 3 项轻量检查。
  - 秒表验收明天和 Xiaomeng 一起做(sw-mac 的 `camera.py --stopwatch`)。

## 2026-11-20 · PSRAM 改走 QSPI 进 main + 开机自检(PR #60,Issue #59)

- **阶段**:硬件 / 驱动(工作台 hub #39 第 1 步;F1)
- **改了什么**:
  - `src/psram.c` / `.h`:APS6404L 从 SPIM4 8 MHz(P1.12–P1.15)改到 QSPI(nrfx,CE# P0.18、SCK P0.17、SIO0–3 P0.13–P0.16;10-14 写的,11-19 / 11-20 两块板验收)。默认单线 `0x0B` / `0x02`、48 MHz、32 B 一段(CE# 低约 6.6 µs < tCEM 8 µs),约 2.7 MB/s;四线能用但杜邦线上四根同时为高时读坏,不用。地址不对齐走中转缓冲;ID 读不回时用 GPIO 发 QPI 退出 + 复位。
  - **开机自检**(新,Xiaomeng 11-20 定):开机写 4 × 1 KB(分散在 0、2.7 MB、5.3 MB、8 MB 末尾,内容随地址变,地址线混叠也查得出),马上读一次,`PSRAM_CHECK_WAIT_MS = 2000` 后再读一次;不过 → `psramPresent()` 为假,压缩输出退回片内 RAM,RTT 打印 `[psram] boot check: … FAILED (…), using on-chip RAM`,状态分"读不到 ID / 写完马上就错(接线、时钟)/ 2 s 后才错(保持)"。
  - `src/main.c`:开机 `psramCheckStart()`(写 + 第一次读,约 2 ms),k_timer 2 s 后发 `EVENT_PSRAM_CHECK`,主线程做第二次读;`src/event.h` 加这个事件;`src/image.c` 第一次要用 PSRAM 时调 `psramCheckFinish()`(还没到 2 s 就等到 2 s)。
  - `src/hw_test.c`:[4] INT(P1.12)、[5a]–[5j] QSPI PSRAM(接线、ID、单线 / 四线 8–96 MHz、引脚上量 CE# 低电平时间、8 MB × 2、不对齐读写、四线诊断);`HW_TEST_QUAD_DRIVE` 四线驱动强度扫描。
  - `src/pins.h`:FSIN P1.11、TRIGGER P0.25、INT P1.12;设备树关掉板载 MX25R64 / qspi 节点(我们的 DK 上 SB10–15 已断开);`prj.conf` 开 `CONFIG_NRFX_QSPI`。
- **为什么**:main 的 SPIM4 驱动在改线后读不到 PSRAM,压缩输出退回 RAM,VGA JPEG q85 放不下(PR #58 遗留)。开机自检:HM0360B 11-19 的故障是写进去后 1–3 s 才开始翻位、写完马上读是对的,不等查不出来。
- **和原代码的行为差异**:
  - PSRAM 引脚和外设换了(SPIM4 → QSPI);P1.12 现在是相机 INT。
  - **开机不多等**:BLE 照常在约 0.3 s 广播;但开机 2 s 内第一张要压缩的图会等自检做完(最多约 2 s)。原始格式、不压缩的图不等。
  - 自检会覆盖 PSRAM 里那 4 KB(开机时 PSRAM 里本来就没有要保留的东西)。
- **验证**:
  - 自检:两块板开机都是 `4 x 1024 B written, 0 wrong at once, 0 wrong 2005 ms later: OK`;临时编译开关在两次读之间改 4 个字节(没提交)→ `4 wrong 2005 ms later: FAILED (lost bits after the wait: retention), using on-chip RAM`。
  - HW_TEST:左板 11-20 晚上全部单线项、8 MB × 2、不对齐读写 0 错;右板 11-20 下午同样全部通过(hub #26)。四线 [5d] / [5e] 两块板都不过(杜邦线,预期)。
  - 左板 [5c](64 B 一段)晚上那次每档约一半错:查明是芯片停在 **32 B 回绕模式**(`0xC0` 切换,软件复位 `0x66 / 0x99` 能清掉;发一次 `0xC0` 后 64 B 读写 16 段全部是回绕特征)。是上一次 HW_TEST 四线项发的乱码切进去的;只跑 PSRAM 项时 [5c] 两次都 0 错。默认 32 B 一段、对齐到 32 B 格子,回绕模式不影响。完整流程里开机复位后为什么仍在回绕模式没查清(那一刻摄像头在出帧)。
  - 经桥(两块板同时,QVGA,`timed_capture.py` 2 s):原始和 JPEG q85 都 0 丢包。
  - **定时拍重测**(两块板经桥同时拍,`timed_capture.py`,QVGA 每种 20 s、VGA 30 s;间隔按帧头拍摄时间,左 / 右板):

    | 分辨率 / 格式 | 设 500 ms | 设 1000 ms | 设 2000 ms | 每张大小 左 / 右 · 收齐 |
    |---|---|---|---|---|
    | QVGA 原始 | 1517 / 1944 ms | 2000 / 2000 | 1983 / 2000 | 76800 B · 1.2–1.4 s |
    | QVGA JPEG q85 | **502 / 603 ms**(11-19 约 1000) | 1000 / 1000 | 1988 / 2000 | 4.5–6.4 KB / 15 KB · 0.06–0.1 / 0.26 s |
    | **VGA JPEG q85** | 1501 / 2000 | 2000 / 2000 | **2001 / 2000** | 14 KB / 46 KB · 0.22 / 0.8 s |
    | VGA JPEG q60 | — | 2001 / 2000 | — | 8.5 KB / 24 KB · 0.13 / 0.39 s |
    | VGA JPEG q95 | — | 1975 / 3000 | — | 35 KB / 99 KB · 0.54 / 1.65 s |
    | VGA 原始 | — | — | 5969 / 6689 | 307200 B · 4.9–5.1 s |

    全部 0 丢包。**VGA JPEG q85 现在能发了**(PR #58 时输出满、退回原始);VGA 最快 2 s 一张(唤醒 + 曝光约 0.7 s、编码约 0.3 s,再加发送)。右板场景亮、图大,所以慢一些。
  - **VGA JPEG q95 偶尔出坏图**(两块板都有,约 30 张里 0–2 张,OpenCV 报 `Corrupt JPEG data: N extraneous bytes before marker 0xdN`):临时在固件里记编码器写出的 CRC、从 PSRAM 读回两遍的 CRC,放进帧头让电脑比 —— 坏图这三个 CRC 和电脑收到的完全一致,**所以不是 PSRAM,是编码器在 q95 时自己写出了坏的一段**(多半是 PR #44 的数值质量补丁:q95 量化表很小,系数超出基线霍夫曼表的范围)。q85 约 95 张、q60 32 张没见过。另开 Issue。
- **遗留 / 下一步**:
  - 状态命令(C2 草案 PR #28)里加 PSRAM 自检结果,改 #28 时一起提。
  - HW_TEST [5c] 偶尔被上一次的回绕状态影响;要的话 [5c] 前补一次复位。
  - JPEG q95 坏图(编码器,见上);左板 HM0360 偶尔有一条亮度台阶(sw-mac 11-20 报的,main 上也有,像自动曝光在一帧读出中途改了),记在 hub #39 第 3 步的曝光测试里。
  - 右板环形缓存补测、环形缓存各种设置(hub #39 第 2 步)。

## 2026-11-19 · 定时拍 0xB8:拍摄周期运行时可调(PR #58,Issue #57)

- **阶段**:新功能(工作台 hub #6 F5;接口 hub PR #24,Xiaomeng 同意,`a2f88e1`)
- **改了什么**:
  - `src/snapshot.c` / `.h`:`0xB8 01 <周期 u16 ms>` 每 P ms 拍一张(k_timer,32.768 kHz,第一张马上拍),流程和 `0xB2` 相同(S2 唤醒 → 第 1 帧 → 按 `0xB3` 压缩 → 发 → 睡);`0xB8 00` 停;运行中再发换周期。**到点时上一张还在拍或发,就在定时器中断里记一次跳过、不排队**,下一张帧头标志 `0x04`;定时拍的帧标志 `0x10`(插进来的 `0xB2` 没有)。
  - `src/main.c`:`0xB8` 交给 snapshot(推流 `0xB1` 时忽略);`src/event.h` 加 `EVENT_CAMERA_TIMED`;`src/ble.h` 加两个帧头标志;`src/image.c` 加 `imageAddFlags()`。
  - `host/protocol.py`:`CMD_TIMED`、`timed_command()`、`HEADER_SKIPPED` / `HEADER_TIMED`;`host/timed_capture.py`(新):经桥给两块板开定时拍,统计实际周期(帧头拍摄时间)、跳过、丢包。
- **为什么**:F5,拍摄周期(0.5 / 1 / 2 s)和压缩运行时可选;压缩本来就能用 `0xB3` 运行时改。
- **和原代码的行为差异**:新命令;原有命令行为不变。第一版的跳过放在主线程处理事件时判断,主线程发帧时阻塞,结果到点的事件排队、下一张"晚拍"(原始 QVGA 500 / 1000 ms 实际约 1.3 s 一张、不在周期点上),不符合接口"跳过不排队";改成在定时器中断里判断。
- **验证**(两块板经桥同时拍,`timed_capture.py`,每种 20 s,VGA 30 s;间隔按帧头拍摄时间,去掉第 1 张):

  | 分辨率 / 格式 | 设 500 ms | 设 1000 ms | 设 2000 ms | 每张大小 / 收齐 |
  |---|---|---|---|---|
  | QVGA 原始 | 1500 ms(每 3 个周期 1 张) | 2000 ms | **2000 ms** | 76800 B / 1.2 s |
  | QVGA JPEG q85 | 约 1000 ms(两块板同时);**单板 500.0 ms、0 跳过** | **1000 ms** | **2000 ms** | 12–19 KB / 0.2–0.3 s(单板 0.13 s) |
  | VGA 原始 | 约 6000 ms | 6000 ms | 6000 ms | 307200 B / 4.8 s |
  | VGA JPEG q85 | — | — | — | 放不下,退回原始(见遗留) |
  | VGA JPEG q60 | — | 约 1900–2000 ms | — | 22–30 KB / 0.35–0.46 s |

  - 所有设置 0 丢包;跳过的张数和帧头标志 `0x04` 一致。右板间隔 ±0.1 ms 对准周期;左板 ±50–200 ms(拍摄时间是 FVLD 上升,唤醒到 FVLD 主要是曝光时间,左板场景暗、曝光变化大)。
  - 一张 QVGA JPEG q85 的时间:唤醒 → 采完 220 ms、编码 78 ms(64 MHz)、经桥发送单板 0.13 s / 两块板同时 0.28 s;所以 0.5 s 只有单板跟得上。
- **遗留 / 下一步**:
  - **VGA JPEG q85 现在发不出去**:PSRAM 已改接 QSPI,main 的 SPIM4 驱动读不到,压缩输出退回 RAM,VGA 时只剩约 45 KB(q85 一张约 60–80 KB,输出满了就发原始帧;q75 看场景,q60 放得下)。要等 `feat/psram-qspi` 合并,而合并要等 HM0360B 的 PSRAM 接线修好(hub #6)。
  - 0.5 s 两块板同时 QVGA JPEG:可试 `CPU_128MHZ`(编码快一倍,是否默认待定)或更低质量。
  - 断开连接时板子照旧重启,定时拍停止(INTERFACES C2)。

## 2026-11-19 · 桥:板子重连后订阅被清掉就重新订阅(PR #56,Issue #55)

- **阶段**:修 bug(工作台 hub #6 ④,sw-mac 报)
- **改了什么**:`fw_bridge/src/central.c`:
  - 订阅取消回调(`onNotify` 收到 `data == NULL`):原来只打 `notifications off` 并把 `value_handle` 清 0;现在记下"订阅已移除",**如果这块板的连接还在,就在工作队列里重新订阅**(`resub`),订阅成功后再发一次 `ready` 事件。
  - `subscribe()`:订阅参数还在协议栈的列表里(上一条连接的订阅没清完)时不重用它,等它的取消回调再订阅;`bt_gatt_subscribe` 返回 `-EALREADY` 不再当成功(原来当成功,但这时并没有写 CCC)。
- **为什么**:sw-mac 发现板子刚重连、`ready` 后马上发命令时,桥会打出 `notifications off`,之后那块板的数据全没了。复现:J-Link 复位两块板(链路超时断开)后马上发 `0xB3 / 0xB6 / 0xB2`,12 次重连里 1 次在 `ready` 后 0.01 s 出现 `notifications off`,那块板收不到图(用 `X` 正常断开时 16 次都没出现)。Zephyr 的订阅按对方地址记,最可能是上一条连接的清理晚到,清掉了新连接的订阅。
- **和原代码的行为差异**:订阅被清掉而连接还在时,桥自己重新订阅,并多发一次 `ready`(电脑端照常处理)。正常断开时不变。
- **验证**(MacBook,两块 5340 + 桥):
  - 修前:复位 6 轮 12 次重连,1 次收不到图;修后:复位 20 轮 40 次重连 **0 次**(其中 1 次晚到的 `notifications off` 照样出现,桥重新订阅后那块板照常收到图);`X` 断开 6 轮 0 次。
  - 吞吐 `ble_bench.py --bridge` 30 s:57 / 60 KB/s、0 丢包(修前 58 / 60)。
- **遗留 / 下一步**:电脑端 `bridge.py --stream` 不等新连接就绪(复位后旧连接要 4 s 超时,`wait_ready` 会把它当成就绪),那种情况下仍会 0 帧;`ble_bench.py` / `stereo.py` 已经处理。

## 2026-11-19 · balsamic3(V3)上板测试固件 fw_v3_test 进 git + 跨平台脚本(PR #54,Issue #53,工作台 #13 / #6)

- **阶段**:工具 / 新硬件
- **改了什么**:`fw_v3_test/`(新,11-15 在 Windows 上写、之前没进 git):`src/main.c`(V3 上板自检:MAX77650 PMIC、APS6404L PSRAM、HM0360 I2C / MCLK、LED、电源键,RTT 逐项 PASS / FAIL)、`boards/nrf5340dk_nrf5340_cpuapp.overlay`(DK 设备树改成 ISP2053 模块)、`boards/v3_module.overlay`(给别的程序叠加用,例如在 V3 上跑 `fw_nrf5340`)、`tools/v3test.ps1`(编译 / 烧录 / RTT)、`.gitignore`(`build*/`、`build_logs/`)。
- **为什么**:固件开发搬到 MacBook(工作台 Issue #13 / #14,用户 11-18),Mac 只能从 GitHub 拉代码。
- **和原代码的行为差异**:无(新目录,不改 `fw/`、`fw_nrf5340/`)。
- **验证**:只提交 11-15 在 V3 板上跑过的源码,这次没有重新上板。
- **11-19(fw-mac,hub #6 F1)**:并入 main;`tools/v3test.ps1` 换成 `tools/v3test.py`(用 `tools/devtools.py`,Mac / Windows 都能跑,和 `dk5340.py` 一样),参数 `build | flash | rtt | run [--seconds 70] [--snr 53001982] [--pristine]`。差异:烧录的 runner 按 `devtools.flash_runner()`(Mac 上 nrfutil);RTT 改用 J-Link Commander 的 RTT telnet(同 PR #51),先复位再接上(原来先接 logger 再复位),SWD 1 MHz 不变。
- **遗留 / 下一步**:Mac 上只验证了编译(V3 板子和 J-Link EDU Mini 不在这台 Mac 上),烧录 / RTT 等板子接上再测。

## 2026-11-19 · 离线比较与实时双目视觉 DEMO(PR #47,Issue #46;10-12 写成,11-19 合并)

- **阶段**:演示工具，接续 Claude 已确认的 Gradio 方案。
- **改了什么**:增加 `host/demo.py` 两页界面、`demo_core.py` 拍摄/拼接/烧录编排、`demo_vlm.py` 五模型流式接口、`demo.ps1` 启动器和独立回归测试。
- **界面调整**:两个 DEMO 标签页统一为英文，放大标题、正文、操作按钮和图片预览，并增加分区留白；进度和错误提示也改为英文。
- **为什么**:在窗口中比较现有图片的拼接和 VLM，并一键演示双板拍照、自动拼接、视觉理解与各段延迟。
- **行为**:复用现有 0xB2 拍照与压缩/曝光命令；不改固件。依次尝试并采用首个合格拼接，全失败则回退原图。DEMO 首次连接及失败重试前释放旧 BLE 连接，避免混入旧请求。未同步的板端时钟不用于测拍摄时间差。
- **验证**:13 项确定性回归通过；浏览器离线切换/重算/两种 VLM 输入和实时保存回读通过；5 个模型均实际流式返回；QVGA/VGA 真实照片运行全部 9 种拼接。双板 QVGA/VGA 编译烧录通过，右板 raw/PNG/JPEG 五档均正确解码、0 丢包。左板最初 I2C 无响应，用户重新接线后浏览器端到端通过：QVGA q85 左/右收齐 0.376/0.349 s，拼接失败按约定回退原图；VGA q85 同步曝光左/右寄存器相同（169/0/256，右板 manual），收齐 1.183/1.505 s，SIFT 71 ms / 70 内点后用拼接图完成 VLM；两档均 0 丢包。Qwen 首字/总耗时：QVGA 双原图 2.764/6.584 s，VGA 拼接图 7.429/39.950 s（单次测试，非基准）。仓库未配置 CI。
- **遗留 / 下一步**:时钟同步仍在独立 `feat/time-sync` 分支；本 PR 不合入。
- **11-19 合并前(fw-mac,hub #6 F1)**:并入 main(PR #51 起脚本跨平台);界面里的"编译烧录"改调 `fw_nrf5340/tools/dk5340.py`(原来调已删的 `dk5340.ps1`),Mac 上直接 `host/.venv/bin/python host/demo.py`(`demo.ps1` 仍给 Windows 用)。Mac 上的验证见 PR #47 的评论。

## 2026-11-18 · 固件开发搬到 MacBook:跨平台脚本 + macOS BLE(PR #51,Issue #50)

- **阶段**:工具(工作台 hub #14,fw-win → fw-mac)
- **改了什么**:
  - `tools/devtools.py`(新):找 NCS v3.2.1(`nrfutil sdk-manager toolchain env`,否则 `NCS_DIR` / `D:\NRFSDK` + 工具链 `66cdf9b75e`)、空格路径(Windows `subst V:`,Mac 符号链接 `~/.cache/vuebuds-src/<hash>`,**源码目录要显式传给 west**,传 `.` 会被 getcwd 解析回带空格的真实路径)、J-Link 工具(`JLINK_DIR`,否则 `/Applications/SEGGER/JLink` 或 `C:\Program Files\SEGGER\JLink`)、复位(有 nrfjprog 用它,否则 `nrfutil device reset`)、RTT。
  - `fw_nrf5340/tools/dk5340.py`(新,替代 `dk5340.ps1`,已删):`build / flash / rtt / run / camera`,参数同原脚本(`--board --mode --color-bar --monitor --period-ms --cflags --pristine --seconds`),编译目录名不变;`camera` = 复位 + `viewer.py --rtt --reset` + 截图。
  - `fw_bridge/tools/bridge_fw.py`(新,替代 `bridge.ps1`,已删):`build / flash / rtt`。
  - `host/`:`viewer.py`、`ble_bench.py`、`codec_bench.py` 的 J-Link 路径和复位改用 `devtools`;`stereo.py --flash` 调 `dk5340.py`;`protocol.ble_target()`:Windows / Linux 照旧按 MAC 连,**macOS 按本机 UUID**(`boards.local.json`,gitignore);`ble_identify.py`(新)认板子。`requirements.txt` 加 `pyserial`。
  - `fw_nrf5340/tools/ncs_env.sh` 支持 macOS;README(`fw_nrf5340`、`fw_bridge`、`host`)和 `CLAUDE.md`(会话名 `fw-mac`、Mac 环境一节)更新。
- **为什么**:Xiaomeng 11-18 在 hub 定:固件开发搬到 MacBook,"改固件 → 烧录 → Mac 客户端验证"在一台机器上闭环;脚本两边都要能跑。
- **和原代码的行为差异**(固件没改):
  - **RTT 不再用 JLinkRTTLogger**:V9.96 在 Mac 上对 nRF5340 一直报 `RTT Control Block not found`(加 `-RTTAddress 0x20001010` 也一样),而 J-Link Commander 能找到。改成 Commander 连上(不暂停 CPU)+ 读它的 RTT telnet 端口(每个实例一个空闲端口,两块板可同时抓),Windows 上也走这条路。日志文件内容相同(去掉 telnet 开头的横幅行)。
  - 本工具开的 J-Link 会话都 `exec DisableAutoUpdateFW`(见下面板载 J-Link 固件升级)。
  - Mac 上没有 nrfjprog:复位用 `nrfutil device reset`,烧录 `west flash --runner nrfutil`(有 nrfjprog 时仍用 nrfjprog;`WEST_RUNNER` 可改)。
  - 桥的烧录从 `nrfjprog --program merged.hex --sectorerase --verify --reset` 改成 `west flash`(同样只擦固件占用的扇区、校验、复位)。
  - 脚本参数从 PowerShell 风格(`-Mode`)变成 `--mode`。
- **验证**(MacBook,M 系列,macOS 26):
  - 编译(同 `fb6b10e` 的固件源码,`--pristine`)和 Windows 基线(hub #13)**逐字节一致**:QVGA / VGA 应用核 FLASH 158216 B、RAM 55508 B;网络核 171352 B / 45416 B;桥 181996 B / 93552 B。
  - 两块 5340 板按 SN 烧录(`nrfutil`,两核都校验通过);RTT:两块板都抓到开机日志(地址 `DA:E7:DE:69:E3:5E`、`EA:F1:6D:2A:C0:BB` 与原来一致),桥也抓到。
  - `ble_identify.py` 认出两块板的 UUID(一次通过)。
  - `dk5340.py camera`(viewer,QVGA 推流 20 s):两块板各 20 帧、0 丢包、每帧 DMA `38400 38400`,约 1.2 fps(Windows 直连约 1 fps)。
  - `stereo.py --flash QVGA --auto 3`:先经 `dk5340.py` 给两块板各烧一次(约 39 s / 块),再拍 3 对、全部保存、0 丢包。左板每张约 4.7 s、右板约 0.8 s(Mac 给两条连接的间隔不同,和 Windows 双连时的不均衡类似;桥模式不受影响)。
  - 经桥(11-19,桥 DK 的 nRF USB 口接到 Mac 后出现 `/dev/cu.usbmodem1101`,VID 0x2FE3 "VueBuds bridge"):`stereo.py --bridge --auto 3` 两块板都经桥连上(间隔 15 ms、PHY 2M、MTU 498),拍 4 对(第 1 对预热)、存 3 对、0 丢包,每张约 1.5 s,左右一致;`ble_bench.py --bridge --board hm0360-5340 hm0360b-5340 --duration 30` 两块板 0.77 / 0.80 fps、58 / 60 KB/s(合计 118 KB/s,和 PR #40 的桥上限 110–116 KB/s 一致)、0 丢包、固件 0 坏帧;`bridge.py --stream` 两块板各 7 帧 / 10 s。
  - 注意:`bridge.py --stream` 前板子这次开机要没用过 0xB2(固件一次开机只接受 0xB1 / 0xB2 其中一种),也不要刚用 `nrfutil` 复位完就跑(旧连接要 4 s 才超时,`wait_ready` 会把它当成已就绪),否则收到 0 帧;`ble_bench.py` 自己处理了这两点。
- **遗留 / 下一步**:
  - J-Link V9.96 第一次连两块 5340 DK 时自动升级了板载 J-Link 固件(Jul 2025 → Jun 2026):第一次连 HM0360 板时失败(bootloader 超时),第二次成功;HM0360B 板第一次连上时已经停在 bootloader,随后升级成功。两块现在都正常。桥那块 DK 没升(之后的会话都禁止自动升级)。
  - `fw/`(52840 旧固件,Makefile)、`fw/tools/dk.ps1`、`codec_test`(MinGW)没有移植,Mac 上暂不能用。

## 2026-11-17 · CLAUDE.md 加入工作台协作规则(PR #49,Issue #48)

- **阶段**:文档
- **改了什么**:`CLAUDE.md` 开头加"工作台(跨模块协作)"一节,内容来自工作台仓库 `snippets/module-claude-md-block.md`:本仓库 = 固件(fw)模块,会话名 `fw-win`,任务标签 `needs:fw`,工作台本机 clone 在 `D:\Projects\Proactive camera agent\proactive-av-agent-hub`。11-18 按工作台 PR #10 / #12 的新段落补两条:**hub 派的 `needs:fw` Issue 直接做**(`decision`、改接口、待定内容、不可逆操作、改权限仍要用户本人),**回执**(回来信会话一句 + Issue 评论 + `doing` / `blocked` 标签)。
- **为什么**:四个模块仓库(vuebuds、kicad-agent-flow、数据 / 模型、Mac 管线)改成在工作台仓库 `blankchenxm/proactive-av-agent-hub` 里协作(见其 `COLLAB.md`):开工前看 `STATUS.md` 和 `needs:fw` 的 Issue,交接走 `handoff` Issue,跨模块接口先改 `INTERFACES.md`。后两条是用户 11-18 在 hub 定的,并在 fw-win 里确认改本文件。
- **和原代码的行为差异**:无(只改文档)。
- **验证**:无需上板。
- **遗留 / 下一步**:跨机器会话消息(Remote Control)还没在三台机器上实测(`COLLAB.md` §6 第 4 步)。

## 2026-10-11 · 板上压缩(JPEG / PNG)+ PSRAM 驱动 + 压缩测试命令(PR #44,Issue #43)

- **阶段**:硬件优化计划阶段 3(压缩)+ PSRAM P2(驱动,用作编码输出)
- **改了什么**:
  - `fw_nrf5340/lib/`(新):bitbank2 **JPEGENC**、**PNGenc**(Apache-2.0,原样复制,来源和 commit 见 `lib/README.md`)。JPEGENC 只有 4 档固定质量 → **补丁** `JPEGEQuant()`:0–3 保持原样,`JPEGE_Q_IJG + q` 按 libjpeg 公式缩放量化表(q95 / 90 / 85 / 75 / 60 和 OpenCV 同义)。PNGenc 的 C 原型有两处错,在 `codec_png.c` 里用宏绕开(库文件不改)。
  - `src/codec.c`、`codec_jpeg.c`、`codec_png.c`(新):8 位灰度 JPEG(4:4:4)/ PNG(zlib 级别 6,4 KB 窗口)编码,输出走 `codec_io_t`(PNG 结束时要回读、跳转)。编码器状态约 50 KB,**放在帧池槽 0 之后**,不占 .bss(Monitor 的槽数不变)。编码器文件用 `-O2`。
  - `src/psram.c`(新):APS6404L 驱动(SPIM4 8 MHz、强驱动、1 KB 页内突发、命令和数据两段传输不复制)。
  - `src/image.c`:非原始格式先编码到 PSRAM(没有 PSRAM 时到帧池剩余 RAM),再从那里发 BLE;编码失败就发原始图。`B3` 现在接受 PNG / JPEG;**`B4` 压缩测试**:下一张同一帧依次发 原始、PNG、JPEG q95 / 90 / 85 / 75 / 60(帧号相同),RTT 打印每种的大小和编码耗时。
  - `src/capture/frame_pool.c`:`frame_pool_after(n)`(前 n 个槽之后的内存)。
  - `src/main.c`:`-Cflags CPU_128MHZ` 实验选项(应用核默认 64 MHz)。
  - `tools/codec_test/`(新):同一份编码器源码用 MinGW gcc 在电脑上编译,和 OpenCV 比体积 / PSNR / PNG 是否无损。
  - `host/codec_bench.py`(新):经桥发 `B4`,统计体积、PSNR、BLE 时间、板上编码时间(RTT 不复位挂上),文件存 `captures/codec/`,结果追加 `logs/codec_bench.csv`。`host/stereo.py --format raw|png|jpeg:Q`。
- **为什么**:传输是瓶颈;压缩必须在板上、发送前做。用户 10-10 要求 PNG 和 JPEG q95 / 90 / 85 / 75 / 60 都在板上实现、运行时用命令选。
- **和原代码的行为差异**:默认格式仍是原始图(行为不变),只有发了 `B3` / `B4` 才压缩。新命令 `B4`。
- **验证**:
  - 电脑端(实拍 VGA 480×640):固件编码器和 OpenCV 体积差 ≤ 2%、PSNR 差 ≤ 0.4 dB(q85:19.5 对 19.7 KB,47.4 对 47.5 dB);PNG 解码后和原图逐字节一致。
  - 板上 QVGA(HM0360 板,2 轮):原始 75 KB / BLE 0.75 s;PNG 32.7 KB,编码 654 ms;JPEG q95 12.8 KB / 47.3 dB / 84 ms,q85 5.7 KB / 45.3 dB / 65 ms,q60 3.2 KB / 43.0 dB / 60 ms。
  - 板上 VGA,**两块板同时经桥**(3 轮):原始 300 KB / BLE 5.1 s;PNG 96 KB,编码 4.8–5.0 s;JPEG q95 30–32 KB / 50.8 dB / 编码 0.38 s + BLE 0.61 s;**q85 11 KB / 49.1 dB / 0.32 s + 0.28 s**;q60 5–7 KB / 47.2 dB / 0.31 s + 0.09 s。
  - `-O2`:JPEG 321 → 313 ms,PNG 4.9 → 4.2 s。**128 MHz**(`CPU_128MHZ`):JPEG q85 313 → 161 ms,PNG 4.2 → 2.2 s,无坏帧。
  - 两块板都检测到 PSRAM(`ID 0d 5d`),输出在 PSRAM。
- **遗留 / 下一步**:是否默认 128 MHz(功耗,待用户决定);PNG 在板上太慢(VGA 2–5 s),预计最终用 JPEG;把收到的图送 VLM 比 OCR(`host/vlm_eval.py` 在另一个分支)。

## 2026-10-11 · 帧头 v2 + 每帧曝光记录 + 手动 / 同步曝光(PR #42,Issue #41)

- **阶段**:硬件优化计划阶段 2(帧头 v2)+ 阶段 5 的 X1 / X2 / X3(曝光)
- **改了什么**:
  - `fw_nrf5340/src/ble.h/.c`:**帧头 v2**(用户 10-10 同意):帧开始包 flags bit1 = v2,负载开头是 22 字节 `ble_frame_header_t`:宽、高、格式、质量、数据长度、拍摄时间(本帧 FVLD 上升沿,µs,板子本地时钟)、帧号、积分时间、模拟增益、数字增益、标志(共同时钟 / 手动曝光)。发送改成 `bleSendImage(header, reader)`(按偏移读数据,以后压缩 / PSRAM 共用)。控制特征接受多字节命令,进队列交给主线程(`EVENT_BLE_COMMAND`)。
  - `fw_nrf5340/src/image.c/.h`(新):组帧头、读曝光、发送;命令 `B3 <格式> <质量>`(现在只接受原始格式,PNG / JPEG 在下一阶段)、`B6 00` 自动曝光 / `B6 01 <积分 u16> <模拟增益> <数字增益 u16>` 固定曝光。
  - `fw_nrf5340/src/camera.c/.h`:`cameraReadExposure` / `cameraSetExposure`(AE_CTRL bit0 关 + 写积分 / 增益 + COMMAND_UPDATE,和 OpenMV 一样);睡着时记下来,唤醒后写。
  - `fw_nrf5340/src/snapshot.c`:曝光在帧采完、进 S2 之前读(S2 时 I2C 不应答);**固定曝光期间传感器不进 S2,一直出帧**,拍照取下一帧;切到固定曝光时立刻唤醒,300 ms 后再写一次。
  - `fw_nrf5340/src/capture`:统计里加 `start_us`(本帧 FVLD 上升沿时间)。
  - `host/protocol.py`:同时解析 v1 / v2;`Frame` 加格式、拍摄时间、帧号、曝光;PNG / JPEG 用 OpenCV 解码成灰度;`set_format_command` / `set_exposure_command`。
  - `host/stereo.py`:`info.json` 记录帧号、拍摄时间、曝光、格式、字节数;`--exposure auto | fixed I A D | sync`(sync:左板自动,每拍完一对把左板这一帧的曝光值设给右板,用于下一对)。
- **为什么**:压缩、对时、曝光都要在帧里带信息,一次定好协议;曝光是左右一致的前提。
- **和原代码的行为差异**:帧开始包格式变了(v2,电脑端兼容 v1);新命令 0xB3 / 0xB6。默认(自动曝光)拍照、推流、Monitor 行为不变;**固定曝光时拍照不再在两张之间进 S2**(新功能,手动期间多耗电)。
- **验证**(两块 5340 + HM0360,经桥,QVGA):
  - 帧头字段正确:帧号连续,拍摄时间 = 板子本地时间,曝光值和寄存器一致;推流 / 拍照 / `ble_bench` / `stereo.py` 照常,0 丢包。
  - 推流时固定曝光:积分 272 → 100 → 30 行,平均亮度 125 → 46 → 18,切回自动恢复 125(改设置那一帧,帧头已是新值、像素还是旧曝光)。
  - **拍照(S2)时固定曝光一开始完全不起作用**:寄存器读回是固定值,画面却始终在 AE 目标亮度(约 125)。试过:关掉唤醒时预测光(0x3026 bit1 / 全关)、写 Context A 的 AE_CTRL(0x3512)、关 AE 更新位(bit4)、唤醒后 40 ms 再写、跳过唤醒后第一帧、COMMAND_UPDATE 先写 0,都没用 → 结论:HM0360 从 S2 唤醒时自己测光定曝光,不看寄存器。改成固定曝光时不进 S2 后:两块板积分 200 / 100 时亮度 74–85 / 44–51,两轮一致。
  - `stereo.py --exposure fixed 150 0 0x100`:两块板每一对都是 150 / 0 / 0x100;`--exposure sync`:右板每对用左板上一对的值(光线变化时晚一对)。
- **遗留 / 下一步**:X4(长时间睡眠后、睡眠中开关灯时第一帧的曝光)要用户配合开关灯;压缩格式(阶段 3)。

## 2026-10-11 · BLE-USB 桥 fw_bridge(52840 DK 当中心设备)+ 新硬件自检(PR #40,Issue #39)

- **阶段**:硬件优化计划阶段 1(Obsidian `02-daily_raw/10.5~10.11/项目硬件优化进程.md`)
- **改了什么**:
  - `fw_bridge/`(新,NCS v3.2.1):52840 DK(SN `1050221517`,原 HM01B0 板,`fw/` 和 SoftDevice 已擦)当 BLE 中心设备,同时连两块 5340 相机板,通知经 USB CDC ACM(DK 侧面 nRF USB 口)转给电脑。`src/central.c`:按电脑给的地址一块一块连、掉线自动重连;连接间隔由电脑定(默认 15 ms),**拒绝相机板自己的参数请求**;2M PHY、数据长度 251、MTU 由相机板决定(桥支持到 498);连上后的 PHY / 数据长度 / MTU / 发现服务放在系统工作队列(在 BT RX 线程里调用会死锁,实测 `Controller unresponsive, opcode 0x2032`)。`src/usb.c`:中断 + 环形缓冲收发;`src/main.c`:命令 `I` / `C` 配置 / `W` 写控制特征(槽位掩码,两块板的命令紧接着发)/ `X` 断开。`src/usb_test.c`:USB 测速(`-Dfw_bridge_USB_TEST=1`)。`tools/bridge.ps1`:build / flash / rtt。说明在 `fw_bridge/README.md`。
  - `host/bridge.py`(新):串口收发、按槽位分流、`Bridge.configure / write / disconnect / wait_ready(after=…)`(相机板复位后旧连接要 4 s 监督超时才断,只认复位后的就绪事件);`release()` 让桥放开所有板子(Windows 直连工具要用);命令行 `python bridge.py --stream --duration 20` 两块板同时推流并打印速率。
  - `host/ble_bench.py`:`--bridge [PORT]`,`--board` 可给两块板(同时推流,每块一行结果 / 一行 CSV,CSV 加了 `link`、`kb_per_s` 列);直连模式先 `bridge.release()`。
  - `host/stereo.py`:`--bridge [PORT]`、`--interval-ms`:两块板经桥连接,拍照时一条桥命令同时写两块板的 0xB2。
  - `host/usb_test.py`(新):桥 USB 双向测速 + 数据校验。
  - `fw_nrf5340/src/hw_test.c`(新,`-Cflags HW_TEST`):10-10 新接的线的自检:HM0360 I2C、**FSIN**(P1.11,开 FSYNC 后脉冲才出帧)、**TRIGGER**(P0.25,Streaming 4)、**PSRAM**(SPIM4 8 MHz,引脚强驱动,CS P1.12 / SDI P1.13 / SDO P1.14 / SCK P1.15:线间短路、读 ID、图案、软件 SPI 对照、1–8 MHz、整片 8 MB × 2 轮)。`main.c` 里 `#ifdef HW_TEST` 时只跑自检。
  - `fw_nrf5340/tools/dk5340.ps1`:仓库路径没有空格(git worktree)时原地编译,不再 `subst V:`(否则会编到 V: 指向的另一份代码)。
- **为什么**:Windows 每次连接自己定参数、两块板同时连时速度不一致;桥固定参数,也是时间同步方案 E(`conn_time_sync`,需要桥当中心设备)的前提。
- **和原代码的行为差异**:相机板 **ATT MTU 247 → 498**(`fw_nrf5340/prj.conf`,用户 10-11 决定;`fw/` 是 247):一个 495 字节的通知正好填满两个 251 字节的链路层包,接收端要处理的通知数减半;帧格式、协议不变,电脑端不用改。其余相机板行为不变;新增的是桥、电脑端工具和 `HW_TEST` 编译选项。
- **验证**(QVGA,每轮 30 s,同一时段 Windows 直连 / 桥交替 2 轮,全部 0 丢包):
  | | Windows 直连 | 桥(15 ms) |
  |---|---|---|
  | 单板,相机 MTU 247 | 1.00 / 1.05 fps(75–79 KB/s) | 1.40 / 1.37 fps(103–105 KB/s) |
  | 单板,相机 MTU 498(实验) | 1.07 / 1.08 fps(81 KB/s) | **1.56 / 1.56 fps(117 KB/s)**,每帧 0.52–0.61 s |
  | 双板推流 | 合计 65 KB/s,左板慢一倍多(10-08) | 每块约 55 KB/s,两块一样 |
  | 双板 VGA 拍一对(`stereo.py`,5 对) | 9.2 s,左右差 3.7 s(10-08) | **5.6–5.9 s,左右差约 0.1 s** |
  - 间隔:单板 7.5 / 15 / 30 ms 差别不大;双板 30 ms、10 ms 时两条连接不均衡(一块 0.4 fps、一块 1.2 fps),7.5 / 15 ms 均衡 → 默认 15 ms。
  - 双板合计稳定在约 110–116 KB/s:桥不往 USB 转发(只计数)时一样,连接事件长度改成不限一样,相机板网络核发送缓冲 3 → 10 也没变化 → 瓶颈在桥的 BLE 协议栈每包处理(CPU 约 55% + 控制器中断)。MTU 498 让通知数减半,单板 +13%。
  - USB:双向 4 MB × 3 轮 0 错误,桥 → 电脑 212 KB/s(Zephyr CDC ACM 一次发一个 64 B 包,换独立工作队列不变),够两块板用。
  - 硬件自检:两块板 I2C / FSIN / TRIGGER 都通过。FSIN:不打脉冲 0 帧,每 500 ms 一个脉冲 4/4 出帧,每 250 ms 一个时 8 个只出 6 帧,脉冲 → FVLD 约 12 ms。PSRAM:两块板都通过(ID `0D 5D`,整片 8 MB 写读 2 轮 0 错误,写 910–917 KB/s、读 782–789 KB/s,片选连续拉低约 1 ms 写 1 KB,未遵守 tCEM)。HM0360 板一开始 ID 读成 `0B 6D`、只有全 0 / 全 1 读得对(规律:SDO 每次 0→1,芯片多收一个时钟;没有短路,GPIO 软件 SPI 也一样);**SCK / SDI / CS 改成强驱动(H0H1)后正常**,自检默认强驱动(`PSRAM_STANDARD_DRIVE` 可对比)。
  - MTU 498 定版后晚上(18:50)复测:桥单板 1.33–1.37 fps(上午同配置 1.56),Windows 直连 1.08 fps(和上午一样);这时 7.5 / 15 / 30 ms 三种间隔都约 1.36 fps。配置相同,差异归为时段 / 无线环境,原因没查清。双板 15 ms:0.71 / 0.74 fps,两块一样。
  - 定版(用户 10-11):**桥默认间隔 15 ms**(单板时间隔影响很小;双板 15 ms 均衡)、**相机 MTU 498**。
- **遗留 / 下一步**:FSIN 每 250 ms 一个脉冲时丢脉冲的原因;桥 RTT 里 Windows 枚举时的 `udc: Failed to allocate net_buf 4095`(端口正常)。下一阶段:帧头 v2。

## 2026-10-10 · 10-09 双目照片:多种拼接方法 + VLM 能看清多少(PR #38,Issue #37)

- **阶段**:工具 / 评估(计划见 Obsidian `10.5~10.11/HM0360图片sititch尝试.md`、`HM0360图片VLM理解.md`)
- **改了什么**:
  - `host/stitch.py`:改成多方法:基线 `opencv`(PANORAMA)、`opencv_scans`、`orb`(论文);更强的匹配 `sift`、`asift`(OpenCV 5 没有 AKAZE,换成 ASIFT,抗视角变化)、`lightglue`(SuperPoint + LightGlue)、`loftr`(kornia,稠密匹配);抗视差 `apap`(Moving DLT,每 10 px 一个局部单应)、`multi_h`(顺序 RANSAC 找多个平面,每格选最近的那个;Warping Residual 的简化版)。匹配类方法沿用论文的"一个单应 + 左图直接盖上去";apap / multi_h 用羽化融合(错位会显示成重影)。每对目录写 `stitch_<方法>.png`、`matches_<方法>.png`(绿 = 内点、红 = 外点)、`compare.png`、`stitch_results.json`;集合目录写 `stitch_summary.csv` 和人工评分表 `stitch_score.csv`(只追加新行,不覆盖已填的分)。`--methods` 只重跑部分方法时和已有结果合并。lightglue / loftr 需要 torch(可选依赖,没装就跳过)。
  - `host/vlm_eval.py`(新):左右两张原图放在同一次请求(Image 1 = 左、Image 2 = 右),英文提示词,temperature 0;任务 A(尽量详细描述、逐字转写文字、看不清写 [unreadable])、任务 B(手握 / 手指的是哪个物品 + 特征,只跑 `<集合>/eval_config.json` 里列出的对)。后端:OpenRouter(key 从环境变量或 `host/.env`,已 gitignore)、本地 Ollama。结果写 `<对>/vlm/<模型>_<任务>.json`、`<集合>/vlm_summary.csv`;429 限流时退避重试(30 s 起,最多 6 次)。
  - `host/vlm_score.py`(新):和 `<集合>/truth.json` 对比打分:按字号分组的文字召回、"编造词"(模型说读到、但任何真值文字里都没有的词)、物品召回、任务 B 目标对不对。
  - `host/.gitignore` 加 `.env`;`host/requirements.txt` 写明可选的 torch / kornia / lightglue(CUDA 版要从 PyTorch 的 cu128 源装,PyPI 只有 CPU 版)。
- **为什么**:用户 10-09 要求:试各种(优先不用 GPU 的)方法把左右图拼成一张正常的图;测 QVGA / VGA 下 VLM 能看清多小的字、能否判断手指的物品。
- **和原代码的行为差异**:只有电脑端工具;`stitch.py` 的 `orb` / `opencv` 结果不变,默认方法从 2 种变成 9 种。
- **验证**(数据:`20261009_QVGA` 15 对、`20261009_VGA` 12 对,照片不进 git):
  - 拼接成功率(自动判定,不代表好看):
    | 方法 | opencv | scans | orb | sift | asift | lightglue | loftr | apap | multi_h |
    |---|---|---|---|---|---|---|---|---|---|
    | QVGA | 5/15 | 4/15 | 4/15 | 11/15 | 15/15 | 15/15 | 15/15 | 11/15 | 11/15 |
    | VGA | 8/12 | 7/12 | 9/12 | 11/12 | 11/12 | 12/12 | 11/12 | 11/12 | 11/12 |
  - 看图:物品摆在同一张桌上时多数方法都能拼成一张完整的图;手离得近,apap / multi_h 里有重影。好坏等用户在 `stitch_score.csv` 打分。
  - VLM(只跑了 OpenRouter 上有的 Qwen3-VL-8B、Qwen3.5-9B;真值是 Claude 起草的草稿,待用户核对):
    | | 大字召回 | 中字 | 小字 | 编造词 / 次 | 任务 B 目标正确 |
    |---|---|---|---|---|---|
    | Qwen3-VL-8B QVGA | 0.92 | 0.23 | 0.19 | 2.9 | 6/9 |
    | Qwen3-VL-8B VGA | 1.00 | 0.88 | 0.68 | 1.8 | 5/5 |
    | Qwen3.5-9B QVGA | 0.96 | 0.25 | 0.19 | 2.9 | 6/9 |
    | Qwen3.5-9B VGA | 1.00 | 0.78 | 0.73 | 0.8 | 5/5 |
    QVGA 下中小字基本读不出,而且会编(把 KRYLON 读成 RAYLYN / HAYLON,把喷漆说成 "Aussie 护发喷雾");VGA 下中字读出约 80–90%、小字约 70%。
- **10-11 追加:本地 3 个模型 + 手机照片对照**:
  - Ollama 0.40 装在 D 盘(`D:\Ollama`,模型 `D:\OllamaModels`,约 18 GB),跑 Qwen2.5-VL-7B、MiniCPM-V 4.5、Gemma 4 E4B(RTX 4060,每次 10–50 s)。Moondream 3 这轮不测(用户决定)。
  - `vlm_eval.py`:本地模型加 `repeat_penalty 1.15`(temperature ≈0 时 Qwen2.5-VL / MiniCPM 会无限重复 "ALMOND ALMOND …" 直到 token 上限,QVGA 第一次跑约一半回答是这样,已全部重跑);Gemma 4 关掉思考(`think: false`,否则思考吃掉大部分 token 预算、正文被截断);`num_ctx 8192`;新增单张图模式(目录里放 `image.png`,用单图提示词)。**本地模型和 API 模型的解码设置不同(repeat_penalty)**。
  - `host/make_phone_eval.py`(新):用户 10-11 加了 6 个单物品的手机照片(`captures/20261009_phone`,5712×4284),生成 4 个版本:彩色 / 灰度长边 2048、灰度 640×480、灰度 320×240(后两个 = 和 VGA / QVGA 一样多的像素,但没有 HM0360 的镜头 / 噪声)。
  - 真值改成 **Claude 读手机原图(全分辨率局部)** 的结果,不再用 VGA 图起草;饼干盒手机拍的是另一面,前面分开记;每段文字估了在各图里的大写字母像素高度(±30 %)。`vlm_score.py` 加按像素高度统计"读出率"(`vlm_text_hits.csv`)。
  - 结果见 Obsidian `HM0360图片VLM理解.md` §9。要点:**大写字母约 8 px 以上基本都能读出,4–6 px 约三分之一,4 px 以下几乎读不出**;VGA 上大部分小字只有 2–6 px。
- **遗留 / 下一步**:用户核对 `truth.json`(饼干盒正面、万用表标了 verify)、给拼接打分。Warping Residual 官方代码没找到,`multi_h` 是简化版。字高是估计值,每个高度区间的样本数不多。


## 2026-10-08 · 双板最小流程:"拍一张"命令 0xB2 + 左右同时拍、旋转、拼接(PR #36,Issue #35)

- **阶段**:新功能(双耳最小流程,见 Obsidian `02-daily_raw/10.5~10.11/硬件流程+后续优化.md`)
- **改了什么**:
  - `fw_nrf5340/src/snapshot.c/.h`(新):控制命令 **0xB2 = 拍一张**(用户 10-07 同意加)。第一次请求时初始化相机、让传感器开始出帧并采第 1 帧;之后 HM0360 平时 S2 睡眠,收到请求 → 唤醒 → 采唤醒后第 1 帧到槽 0 → 帧边界睡回去 → 用原来的帧格式通过 BLE 发出。复用 Monitor 的唤醒 / 睡眠函数。**坏帧(字节数不对 / OVERFLOW)时传感器不睡、直接采下一帧,最多重拍 2 次**。HM01B0 没有 S2,MCLK 常开,请求时采下一帧。
  - `fw_nrf5340/src/main.c`、`ble.c`、`event.h`:新事件 `EVENT_CAMERA_SNAPSHOT`;一次开机只能用 0xB1(推流)或 0xB2(拍照)其中一种,另一种被忽略并打日志;Monitor 编译里 0xB2 被忽略。
  - `host/stereo.py`(新):Windows 同时连两块板(按地址,先连左再连右),**空格**同时给两块板写 0xB2,收齐左右两张 → 按 `BOARDS` 的 `rotate` 旋转 → 窗口左右并排显示(不拼接,用户 10-08 要求);**S** 把屏幕上这一对存到 `host/captures/stereo/<时间>/`:`left.png`、`right.png`(已旋转、原分辨率)、`info.json`(写命令完成时间、每张收完时间、丢包)。再按空格拍下一对。板子刚连上时自动拍一对"热身"(含相机初始化,不能存)。鼠标左键 = 空格、右键 = S(中文输入法开着时窗口收不到空格,10-08 实际遇到)。`--flash QVGA|VGA|QQVGA` 先编译并给两块板烧这个模式(调 `dk5340.ps1 flash`,每块约 90 s)。`--auto N` 不用键盘拍并存 N 对;一对 20 s 收不齐就放弃。
  - `host/stitch.py`(新,离线用):`stitch_opencv`(`cv2.Stitcher` PANORAMA,作参照)和 `stitch_orb`(论文 §3.2.3 的轻量流程:ORB → BFMatcher 汉明距离 + 比值测试 → `findHomography` RANSAC → `warpPerspective`,不裁边,失败就保留两张)。ORB 的合理性检查:内点 ≥ 15、变形后的右图是凸四边形、每条边长度 0.5–2 倍。`python stitch.py <一对的目录 或 captures/stereo>` 拼接并开窗口:左边左右原图、右边两种拼接结果(多对时空格 / 左键下一对、p / 右键上一对);`--no-show` 只拼接并统计两种方法各成功几对。结果写成每对目录里的 `stitch_opencv.png` / `stitch_orb.png`(成功才有)。
  - `host/protocol.py`:`CMD_SNAPSHOT = 0xB2`;左板 `hm0360-5340` `rotate: 90`,右板 `hm0360b-5340` `rotate: 270`(10-08 用户确认,90° 时上下颠倒)。
- **为什么**:双耳流程先跑通(用户 10-07 要求),不追求性能;同时拍靠"主机同时下命令"(方案 A,和论文一样)。
- **和原代码的行为差异**:新增 0xB2 命令(新协议命令,`fw/` 没有);0xB1 推流、Monitor 行为不变。坏帧重拍只在 0xB2 里(推流仍是丢掉不发)。
- **验证**(两块 5340 + HM0360,Windows 直连):
  | | QVGA | VGA |
  |---|---|---|
  | 拍到的对数 | 10 / 10 | 10 / 10(加重拍前:14 对里右板 4 对超时,见下) |
  | 唤醒 → 第一个 FVLD | 129 ms(每次相同) | 287 ms(每次相同) |
  | 请求 → 采完 | 221 ms | 662 ms |
  | 两块板写命令完成时间差 | 0–2 ms | 0–1 ms |
  | 右板收完 / 左板收完(请求后) | 1.3 s / 2.6 s | 5.5 s / 9.2 s |
  | 丢包 | 0 | 0 |
  - 时间差:两条写命令在 2–9 ms 内都完成,唤醒到出帧固定,所以估计两张图拍摄时刻差在 10 ms 量级(没有实测拍摄时刻,只量了写命令完成时间)。
  - 两块板同时传时,先连上的左板比右板慢一倍多;两块合计 VGA 600 KB / 9.2 s ≈ 65 KB/s,低于单板推流的 84 KB/s —— **Windows 的总带宽两块板分着用**,和讨论时的估计一致。
  - 旋转:两块板实拍画面都是"上"朝向图像左边,顺时针转 90° 后正常;ORB 能直接对齐,说明两块方向一致。
  - 拼接(两块 DK 放在桌上、指向不一样,近处有人,视差大):QVGA 10 对两种方法都"成功",VGA 10 对 OpenCV 9 次、ORB 10 次;但 ORB 有时对齐在近处物体上,背景错开;OpenCV PANORAMA 输出的是大幅弯曲的全景(重叠少时焦距估不准)。两种都只是能跑,效果要等板子按真实佩戴方式固定后再比较。ORB 早期有一次把右图拉成细三角也算成功,加了边长检查后排除。
- **遗留 / 下一步**:
  - **HM0360B 在 VGA 下偶发 `OVERFLOW, BAD`(每段字节数都对)**:3 次运行共 25 张里 5 张(5 张中 1、9 张中 3、11 张中 1);左板(HM0360)和 QVGA 都没出现。重拍可以兜住,但这一对左右会差约 0.8 s。根因没查(采集层,属于原设计,需另开 Issue)。
  - VGA 每张采完后都打 `no frame boundary within 30 ms, XSLEEP low anyway`(帧边界在约 28 ms 后,30 ms 超时有时等不到);不影响下次唤醒时间(都是 287 ms)。
  - 实测左右拍摄时刻差(手机毫秒秒表);同步方案 C / C' + D、桥、压缩等见笔记 TODO。

## 2026-10-07 · nRF5340:HM0360 VGA(推流 + Monitor)、帧边界超时 30 → 16 ms、第二块板换成 HM0360(PR #34,Issue #33)

- **阶段**:新功能(VGA)/ 修 bug(Monitor 帧边界)
- **改了什么**:
  - `fw/sensors/`(两个平台共用):`camera_sensor.h` 新增 `CAMERA_MODE_VGA`;`hm0360_modes.c` 新增 VGA 表(不子采样,行长 768、帧长 516、MAX_INTG 512);`hm0360_mode_info.c` / `hm0360_sensor.c` 支持 VGA。HM01B0 没有 VGA(返回不支持)。`fw/`(52840)不编 VGA(一帧 300 KB),编译确认不受影响。
  - `fw_nrf5340/src/camera.c`:帧边界超时(采完后)**30 → 16 ms**(用户 10-07 选方案 B),VGA 用 30 ms;其它时候的超时 VGA 用 850 ms(两帧);传感器没有所选模式时不再 panic,只打日志、不开相机。
  - `fw_nrf5340/src/monitor.c`:VGA 默认周期 **1000 ms**(QQVGA / QVGA 仍 500 ms,`-PeriodMs` 可覆盖)。
  - `fw_nrf5340/src/capture/capture.h`:`CAPTURE_MAX_SEGMENTS` 4 → 8(VGA 5 段)。
  - `fw_nrf5340/CMakeLists.txt`:`CAM_MODE=VGA`;额外定义 `CAM_MODE_<模式>` 宏给 `#ifdef` 用(`CAMERA_MODE_*` 是枚举,`#if` 里看不到,会被当成 0)。
  - `fw_nrf5340/tools/dk5340.ps1`:`-Mode VGA`;板名 `HM01B0` → **`HM0360B`**(SN 1050017384,10-07 起接 HM0360);`-Cflags` 的编译目录名改成短哈希(目录名太长超过 Windows 路径上限会编译失败)。`host/protocol.py`:`hm01b0-5340` → `hm0360b-5340`。
- **为什么**:
  - **帧边界有时等不到的原因**(10-07 查清):**某一帧里 HM0360 的 AE 调了增益,这一帧末尾就没有 FVLD 低脉冲**,FVLD 一直高到下一帧结束(晚 58.68 ms)。DWT 精确计时 + 每帧读 AE 寄存器,59 次唤醒:增益变了 30/30 次没有帧边界,没变 28/28 次都有;曝光一直顶在 152 行、帧长寄存器 156 不变。场景暗或闪时 AE 调得多,超时就多。之前"500 ms 周期锁在坏相位"的推测是错的。52840 用同样的传感器设置,应该也有,未验证。
  - 那一帧只能等超时强制睡眠;实测强制睡眠不会让下次唤醒多等一帧(第一个 FVLD 仍是 74.35 ms),所以把超时缩到刚过正常帧边界(13.5 ms)的 16 ms。
  - VGA:5340 的 RAM 够放一帧(用户 10-07 要求);Monitor 只存 1 个槽(用户同意)。
- **和原代码的行为差异**:超时 30 → 16 ms(仅 5340);新增 VGA 模式;VGA Monitor 周期 1000 ms、1 个槽。
- **验证**(两块板都是 HM0360:`HM0360` = 1050035314、`HM0360B` = 1050017384):

| 测试 | HM0360 | HM0360B |
|---|---|---|
| 推流 QVGA | 19 帧 0 坏帧,1.01 fps | 19 帧 0 坏帧,1.34 fps |
| 推流 QQVGA | 36 帧 0 坏帧,3.71 fps | 62 帧 0 坏帧,3.83 fps |
| 推流 VGA | 7 帧,每帧 `61440` × 5 段,370 ms,0 丢包,0.25 fps(1270 包 / 帧,约 4 s) | 7 帧,同左,画面清楚 |
| Monitor QQVGA | 38 帧 / 16 槽,MCLK 开 135–138 ms | 38 帧,137–140 ms |
| Monitor QVGA | 38 帧 / 5 槽,232–235 ms | 38 帧,234–238 ms |
| Monitor VGA(1000 ms) | 18 帧 / 1 槽,0 overrun,唤醒 → FVLD 285 ms → 存完 656 ms,MCLK 开 681–686 ms | 18 帧,689 ms |
| 压力测试 | VGA 300 µs:7 帧 0 坏帧 | QVGA 2000 µs:17 帧 0 坏帧 |

  - 超时改 16 ms 前,缺帧边界的帧 MCLK 开 152–154 ms;改后同样场景 135–140 ms。全部 Monitor 0 坏帧、0 overrun,唤醒前 XSLEEP 低 / MCLK 关。
  - VGA 500 ms 周期实测:每次唤醒 682 ms > 500 ms,20 s 里 19 次 overrun,所以默认 1000 ms。
  - VGA 帧长没有被传感器抬高:最后一行到 FVLD 下降约 26 ms ≈ 36 行 × 768 µs。
  - 52840 `fw/` 用改过的 `fw/sensors/` 编译通过。
- **遗留 / 下一步**:52840 上是否也有"AE 调增益时没有帧边界"未验证;`wiring_test.c` 仍未移植。

---

## 2026-10-06 · 移植到 nRF5340 DK:新建 fw_nrf5340/(NCS),两颗传感器推流 + Monitor 全部跑通(PR #34,Issue #33)

- **阶段**:新平台移植(nRF5340 DK,nRF Connect SDK v3.2.1)
- **改了什么**:
  - 新目录 `fw_nrf5340/`(和 `fw/` 平级,`fw/` 不动):
    - `CMakeLists.txt`:直接编译 `../fw/sensors/`(驱动和寄存器表只有一份);`CAM_MODE` / `CAM_TEST_PATTERN` / `CAM_APP` / `EXTRA_DEFINES` 编译时选择,名字和 `fw/Makefile` 一样。
    - `src/compat/`:传感器驱动用到的 nRF5 SDK 头文件(`i2c.h`、`timers.h`、`nrf_log.h`、`nrf_delay.h`、`sdk_errors.h`)的 Zephyr 实现。
    - `src/capture/`:PR #32 的硬件片选方案改用 DPPI 实现(通道表在 `capture.c` 开头);MCLK = TIMER0、数行 = TIMER1、2 µs CS 脉冲 = TIMER2;SPIS2 直接操作寄存器。
    - `src/camera.c`、`src/monitor.c`:从 `fw/` 移植,流程和常数不变。
    - `src/ble.c`:Zephyr GATT,服务 / 特征 UUID、`0xB1`、包格式和 `fw/` 相同;网络核跑 Nordic `ipc_radio`(`sysbuild/ipc_radio/prj.conf`)。
    - `src/stress_test.c`:`CAPTURE_STRESS_US` 压力测试。
    - `tools/dk5340.ps1`(build / flash / rtt / run,参数和 `dk.ps1` 对应)、`tools/ncs_env.sh`。
  - `host/protocol.py`:新增 `hm0360-5340`、`hm01b0-5340` 两块板(J-Link SN、BLE 地址、J-Link 器件名);`viewer.py`、`ble_bench.py` 按板选 RTT 器件名和 nrfjprog family。
  - `CLAUDE.md`:更正 Obsidian 笔记路径(`D:\Obsidian\Obsidian Vault\…`),加入 nRF5340 一节。
- **为什么**:换到 nRF5340 DK;nRF5340 不支持 nRF5 SDK / SoftDevice。
- **接线**:按 Obsidian `nrf5340迁移.md` §2,只改 FVLD → P1.09、LVLD → P1.10、片选回环 P1.06 → P1.07。两块板所有信号实测正常(DMA 字节数、彩条),**没有发现接线问题**。
- **和 `fw/`(nRF52840)的行为差异**:
  - **DPPI 通道结构**:DPPI 一个事件只能发布到一个通道、一个任务只能订阅一个通道,所以 FVLD 经 EGU0 分到"开始 / 睡眠"两个受控通道;CS 的三个任务(SET / CLR / OUT)分别用于拉高、帧开始拉低、脉冲结束拉低;数行计数器的"最后一行"和"分段边界"比较各复制一份(CC4 = CC0、CC5 = CC2)。**拉高 CS 的通道一直开着**(`fw/` 放在 run 组里):不采集时 CS 本来就是高,多出来的 SET 没有影响。时序和 PR #32 相同。
  - **SPIS DMA 起始地址必须 4 字节对齐**(nRF5340 实测,52840 不需要):HM01B0 QQVGA 跳过第 0 行后段 0 从槽 + 162 B 开始,DMA 每帧收到 0 字节;槽地址前移 0–3 字节让 DMA 起点对齐后正常。帧在槽里的布局、发送内容不变。
  - **SPIS 改成模式 1(PCLK 下降沿采样 D0)**,两颗传感器都用(用户 10-06 选方案 A;`fw/` 是模式 0、上升沿)。证据:模式 0 下 HM0360 实景画面全是随机噪点、几乎看不清,而彩条干净。原因是 5340 的上升沿采样点正好落在 HM0360 切换 D0 的时刻,彩条位翻转很少所以看不出。改下降沿(离 D0 变化半个时钟)后 HM0360 QVGA / QQVGA 画面清楚;HM01B0 两种边沿都正常。
  - **帧缓冲池 = 剩余全部 RAM**(用户 10-06 决定,和 `fw/` 的思路一样):从镜像结尾 `_end` 到 RAM 区结尾 `__kernel_ram_end`。Zephyr 的栈、堆都静态分配在镜像里;libc `malloc` 关掉(`CONFIG_COMMON_LIBC_MALLOC=n`,原本它会把这段当堆;没有代码用 malloc)。应用核 RAM 448 KB(512 KB 里最后 64 KB 是和网络核共享的 IPC 区;网络核自己的 64 KB 应用核访问不到),镜像占 45.7 KB,**帧池 413,000 B**:HM0360 QVGA 5 槽(52840:2)、QQVGA 21 槽(Monitor 最多用 16;52840:10)、HM01B0 QVGA 5 槽。
  - **时间基准**:`systemTimeGetMs/Us` 用 Zephyr 内核时钟(RTC1,32.768 kHz 晶振,30.5 µs 分辨率),不是 HFCLK 上的 TIMER1;Monitor 周期显示 500 ms(52840 显示 497–498 ms)。Monitor 唤醒用周期 `k_timer`(`fw/` 用 RTC2 比较),同样不累计漂移。睡眠超时用 `k_timer`(`fw/` 用 app_timer)。
  - **日志**:`printk` 直接写 RTT(`fw/` 是 NRF_LOG 延迟输出),RTT 上行缓冲 4 KB(`fw/` 512 B + 16 KB 日志缓冲)。采集中断里不打日志。
  - **BLE 发送**:主线程一次发完一帧(`bt_gatt_notify_cb`,最多 10 个通知在栈里),发完再采下一帧;`fw/` 是主循环轮询 `bleService()` 往 SoftDevice 队列里填(队列 1)。采集和发送的先后关系不变。连接参数请求(7.5–15 ms、5 s 后请求)、MTU 247、数据长度 251 和 `fw/` 一致;本板不主动请求 PHY(电脑端请求了 2M)。连接参数更新时写 `0xFF` 到控制特征改在系统工作队列里通知(在 BT RX 线程里直接通知会在发送队列满时死锁,实测卡死过一次)。
  - **压力测试**:RTC0、中断优先级 0(高于采集用的 TIMER1 / GPIOTE 中断,优先级 1);`fw/` 是 RTC2、优先级 2。
  - **没有移植**:`wiring_test.c`;VueBuds 自制板的 PMU、IMU、按键、LED、CLI、关机流程;`cameraDeInit` / `cameraEnableStandbyMode`;音频 / 时间同步控制命令(`fw/` 里也没有实现)。
  - BLE 地址是随机静态地址:HM0360 板 `DA:E7:DE:69:E3:5E`、HM01B0 板 `EA:F1:6D:2A:C0:BB`。
- **验证**(两块 nRF5340 DK,REV1,出厂开着 APPROTECT,先 `nrfjprog --recover`):
  - **型号**:J-Link `1050035314` = HM0360,`1050017384` = HM01B0(开机读 ID 0x0360 / 0x01B0)。
  - **推流 QVGA**:HM0360 每帧 `dma 38400 38400`、91.1 ms;HM01B0 `39528 39204`、92.6 ms。viewer 26 帧 / 25 s,0 丢包,**session_fps 1.21–1.38**(52840 约 1.0)。
  - **推流 QQVGA**:HM0360 `19200`,61 帧 0 坏帧,3.77 fps;HM01B0 `19602`,74 帧 0 坏帧,4.16 fps(第一帧 `OVERFLOW, BAD` 在 52840 上也有,10-02 日志)。
  - **彩条**:HM0360 QVGA 竖条笔直、无噪点。
  - **压力测试**:HM0360 QVGA `CAPTURE_STRESS_US=300` 42 帧 0 坏帧;HM01B0 QVGA `2000` 24 帧 0 坏帧。
  - **Monitor**:HM0360 QQVGA 28 帧序号连续,16 槽循环,周期 500 ms,唤醒 → 第一个 FVLD 76 ms → 存完 122 ms,MCLK 每次开 135–136 ms,唤醒前 XSLEEP 低 / MCLK 关;HM0360 QVGA 22 帧 5 槽循环,FVLD 128–130 ms,MCLK 开 233–235 ms;HM01B0 QVGA / QQVGA 各 22 帧,4 / 16 槽循环,MCLK 常开;`-PeriodMs 0` 每帧都存。全部 0 坏帧、0 overrun;开机前几次睡眠超时强制(QQVGA 2 次,QVGA 4 次)。
  - **改成模式 1 + 帧池用满剩余 RAM 后的回归**(上面的数字是改之前测的):
    - 推流:HM0360 QVGA 16 帧 0 坏帧(5 槽);HM0360 QQVGA 板子静止 40 s 139 帧 0 坏帧、0 丢包、3.75 fps(21 槽);HM01B0 QVGA 14 帧,只有第 1 帧 `OVERFLOW`(5 槽);HM01B0 QQVGA 49 帧,只有第 1 帧 `OVERFLOW`。实景画面两颗传感器都清楚。
    - 压力测试 `CAPTURE_STRESS_US=2000`:HM0360 QVGA 22 帧、HM01B0 QVGA 22 帧,都是 0 坏帧(HM0360 第一次跑 2000 µs)。
    - Monitor:HM0360 QQVGA 28 帧序号连续、16 槽循环、周期 500 ms、MCLK 开 135–137 ms;HM0360 QVGA 28 帧、5 槽循环、MCLK 开 232–235 ms;HM01B0 QVGA 29 帧、5 槽循环。全部 0 坏帧、0 overrun,唤醒前 XSLEEP 低 / MCLK 关。有一次 HM0360 QQVGA 每次睡眠都超时(MCLK 开 153 ms),马上重跑两次都正常,和下面的 FVLD 接触问题一致。
- **遗留 / 下一步**:
  - ~~HM0360 噪点是场景太暗~~:这个判断是错的。真正原因是 SPIS 采样边沿,已改成模式 1(见上)。
  - HM0360 板移动时偶发一帧采集跨好几帧(QQVGA 一帧最长 4.5 s,`OVERFLOW`):数行计数在帧中间被清零,像是 FVLD / LVLD 跳线接触不良。板子静止 40 s 139 帧 0 坏帧。建议检查 P1.09 / P1.10 两根线。
  - 模式 1 下 HM01B0 QVGA 推流第 1 帧也会 `OVERFLOW, BAD`(只有第 1 帧,丢弃不发;QQVGA 第 1 帧在 52840 上也有)。
  - 一次刚烧录后紧接着复位,HM0360 整次运行都不应答 I2C,之后重试 6 次都正常,没能复现;和 CLAUDE.md 记录的模块 MCLK 焊点接触不良的现象一致,需要检查接线。
  - `wiring_test.c` 还没移植。

---

## 2026-10-02 · 问题 3:HM0360 Monitor 改成不跳帧,每次唤醒 MCLK 少开约 30%(PR #28,Issue #27)

- **阶段**:调查 / 实验工具
- **改了什么**:
  - `fw/monitor.c`:**`MONITOR_SKIP_FRAMES` 默认 1 → 0**(用户 10-02 决定);`fw/Makefile` 注释 / 帮助同步。
  - `fw/monitor.c`:`MONITOR_FIRST_FRAMES_TEST` 实验:每次 HM0360 唤醒连续存第 1、2、3 帧(第 3 帧覆盖第 1 帧的槽),打印三帧平均亮度、|第1−第2| 和 |第2−第3|(后者就是正常帧之间的噪声);帧边界睡眠抽成 `sleep_on_frame_boundary()`,实验和正常流程共用。
  - `fw/sensors/hm0360/hm0360_sensor.c`:`HM0360_PMU_CFG_5` / `HM0360_PMU_CFG_6` 可在编译时覆盖 pre-meter 寄存器 0x3026 / 0x3027。
  - `fw/tools/dk.ps1`:`-Cflags '<defines>'`(每组 define 一个输出目录;已随 PR #32 先合并)。
- **为什么**:问题 3,Monitor 每次唤醒 MCLK 开 339 / 195 ms,只有约 91 / 46 ms 是有用的数据行。
- **和原代码的行为差异**:HM0360 Monitor 每次唤醒存第 1 帧,不再跳过 1 帧(10-01 定的是跳 1 帧)。实验开关默认关。
- **验证**(HM0360 板,QVGA,室内静止场景,每组 15 s):

| 0x3026 / 0x3027 | 唤醒 → 第一个 FVLD | 三帧平均亮度 | 第1−第2 | 第2−第3 |
|---|---|---|---|---|
| 0x03 / 0x81(当前:每次唤醒 pre-meter,时间上限 8) | 131 ms | 93 93 93 | 1–2 | 2 |
| 0x01 / 0x81(唤醒不做 pre-meter) | 131 ms | 92 92 92 | 1–2 | 1–2 |
| 0x03 / 0x21 | 131 ms | 93 93 92 | 1–2 | 1–2 |
| 0x03 / 0x11 | 131 ms | 93 93 93 | 1–2 | 1–2 |

  - **第 1 帧和第 2、3 帧一样**(差异和正常帧间噪声相同),跳过的那一帧在这个场景下没有用处。
  - **pre-meter 设置不影响唤醒等待**,四种都是 131 ms;这约 1.3 帧是传感器从 S2 醒来本身的时间。
  - 不跳帧(`-Cflags '-DMONITOR_SKIP_FRAMES=0'`)的 Monitor:QVGA 唤醒 → 存完 **235 ms**(原 339),QQVGA **136 ms**(原 195),各 15 s 28 帧,0 坏帧、0 overrun。
- **默认改成不跳帧后的验证**(合并 PR #32 之后,PPI 帧边界睡眠):QVGA 20 s 38 帧,唤醒 → 存完 223 ms,**MCLK 开 235–236 ms**(原 339);QQVGA 38 帧,123–124 ms,**MCLK 开 136–137 ms**(原 195);0 坏帧、0 overrun,平均亮度 112–113 和跳帧时相同。开机头两次睡眠由超时强制(PR #32 记录的启动期现象)。
- **遗留 / 下一步**:
  - 只在静止的室内场景测过;睡眠期间光线突变时第 1 帧的曝光还没验证(唤醒时会做 pre-meter,理论上就是为了这种情况)。如果发现不行,`MONITOR_SKIP_FRAMES=1` 改回即可。
  - 剩下的 131 ms 唤醒等待主要是曝光时间;可以限制自动曝光上限来缩短(暂不做)。

## 2026-10-02 · 方案 A:CS 和 DMA 换段全部交给硬件(PPI),PPI 拉低 XSLEEP(PR #32,Issue #31)

- **阶段**:修 bug(Issue #13 两种现象 + HM01B0 坏帧;用户 10-02 选定方案 A)
- **改了什么**:
  - `fw/capture/capture.c`(重写):CS(P0.12)和 XSLEEP(P1.04)改成 GPIOTE 任务引脚;TIMER2 计数 LVLD↓(FVLD 边沿清零),四个比较通道:CC1 = `first_line`(HM01B0 帧开始)、CC2 = 分段边界、CC0 = 最后一行、CC3 = `first_line + 1`(通知 CPU 预写下一段)。三个 PPI 通道组由硬件事件开关:arm(帧开始触发 → CS 低,关掉自己、打开 run)、run(边界 → CS 高 + 启动 TIMER4,TIMER4 2 µs 后 → CS 低;最后一行 → CS 高、关掉 run)、sleep(FVLD↓ → XSLEEP 低,关掉自己)。TIMER4 从"312 µs 延时"改成 2 µs 脉冲。HM0360 帧开始用 FVLD 边沿触发(第 0 行在 750 µs 后)。SPIS 去掉 END→ACQUIRE、关掉 END 中断,CPU 在上一段期间直接写下一段的 RXD.PTR / MAXCNT;跳帧改成按每帧最后一行(CC0)计数。
  - `fw/capture/capture.h`:说明更新;去掉 `ended_by_line_count`;新增 `capture_xsleep()`、`capture_xsleep_on_frame_boundary()`。
  - `fw/camera.c/.h`:`cameraSleep()` 换成 `cameraWake()`、`cameraSleepOnFrameBoundary()`(PPI 在帧边界拉低 XSLEEP,app_timer 超时保护:采完后 30 ms、其它时候 250 ms)、`cameraAsleep()`(`EVENT_CAMERA_ASLEEP` 后关 MCLK)。
  - `fw/monitor.c/.h`、`fw/main.c`、`fw/event.h`:Monitor 不再忙等 FVLD↓;新增 `EVENT_CAMERA_ASLEEP` → `monitorAsleep()`,每次睡下打印 MCLK 开了多久;开机后的第一次睡眠也在帧边界。
  - 新增 `fw/stress_test.c`(`-DCAPTURE_STRESS_US=N` 才编译):RTC2 每约 7 ms 一次优先级 2 的中断,空转 N µs,用来验证采集不依赖中断时机。`fw/tools/dk.ps1` 新增 `-Cflags`(和 PR #28 相同的改动)。
  - `fw/sensors/camera_sensor.h`:注明 `fvld_to_cs_us` 不再使用。
- **为什么**:原来每个 CS 边沿(帧开始、分段边界、最后一行)都在中断里拨,SoftDevice 能把中断推迟几十到几百 µs,而 HM01B0 帧开始和分段边界的窗口只有约 52 µs。
- **和原代码的行为差异**:
  - VueBuds 原设计是 FVLD↑ 中断启动 TIMER4、312 µs 后 TIMER4 中断拉低 CS,分段边界在 LVLD 中断里拉 1 µs 脉冲,换段在 SPIS 中断里。现在全部是 PPI。HM01B0 的 CS 拉低时刻从"FVLD↑ 后 312 µs"变成"第 0 行刚结束"(仍然跳过第 0 行,DMA 字节数不变);HM0360 从"FVLD↑ 后 20 µs"变成"FVLD 边沿"。
  - LVLD 不再有中断;中断只剩 TIMER2 的三个比较(每帧 2–4 次)和 FVLD(记时间、睡眠)。
  - 多用了 2 个 GPIOTE 通道、6 个 PPI 通道、3 个 PPI 通道组;TIMER4 用途改变。
- **验证**:
  - 推流(无压力):HM01B0 QVGA 90 s **101 帧 0 坏帧**、1.11 fps(之前同一块板 7–10% 坏帧、0.85–0.98 fps);HM01B0 QQVGA 40 s 155 帧 0 坏帧(之前 10%);HM0360 QVGA / QQVGA 0 坏帧,`38400 38400` / `19200`,90.9 / 45.7 ms。
  - **压力测试**(每约 7 ms 一次 300 µs 高优先级中断):

| 板 | main(中断拨 CS) | 本 PR |
|---|---|---|
| HM01B0 QVGA 60 s | 69 帧里 **9 帧坏帧**(帧开始晚、分段错位都有) | 62 帧 **0** |
| HM0360 QVGA 60 s | 66 帧里 **7 帧坏帧** | 60 帧 **0** |
| HM01B0 QVGA,2000 µs 压力 | — | 44 帧 **0** |

  - SPIS 换段前提实验:在第 1 段接收中途写 RXD.PTR,第 1 段不受影响(第 20 行后 0 个零字节),第 2 段完整落到新地址,两块板都是。
  - HM0360 Monitor:QVGA 唤醒 → 第一个 FVLD 131 ms、MCLK 开 339–340 ms;QQVGA 77 / 195 ms;各 20 s 38 帧,0 坏帧、0 overrun。HM01B0 Monitor QVGA 38 帧 0 坏帧。接线检测版本能编译。
- **发现**:**HM0360 开始出帧后的一段时间(> 250 ms)和开机后第一次唤醒的那一帧,FVLD 在帧与帧之间不下降**。所以开机后前两次睡眠由超时强制、第一次唤醒多采一帧(存完 429 ms,正常 326 ms),从第二次唤醒起正常。PR #26 的忙等版本同样碰到过(第一次睡眠等满 30 ms),原来的版本则是开机第一次唤醒 540 ms + 1 次 overrun。
- **遗留 / 下一步**:PR #28(唤醒实验工具)要和这个 PR 合并后的 `monitor.c` 对齐。

## 2026-10-02 · HM01B0 初始化加软件复位,换模式后第一次初始化就生效(PR #30,Issue #29)

- **阶段**:修 bug(用户 10-02 同意)
- **改了什么**:
  - `fw/sensors/hm01b0/hm01b0_sensor.c`:新增 `hm01b0_reset()`:先写待机(`0x0100 = 0`),等 110 ms(比最长的 QVGA 帧 97.8 ms 长)让正在出的那一帧结束,再软件复位(`0x0103 = 0x01`,和 ESP32 驱动一致),等 10 ms。`hm01b0_init()` 在读到 ID 之后、写寄存器表之前调用它。
  - `fw/i2c.c/.h`:新增 `i2cWrite16NoVerify()`(写完不回读),给软件复位这种只写 / 自动清零的寄存器用。
  - `fw/sensors/hm01b0/private_include/hm01b0_regs.h`:`HM01B0_SOFTWARE_RESET`、`HM01B0_RESET_RECOVERY_MS`、`HM01B0_FRAME_DRAIN_MS`。
- **为什么**:HM01B0 模块没有 RST,DK 复位不断电;换了模式的固件后第一次初始化有时不生效(帧周期还是旧模式、每帧 `19602 OVERFLOW`)。
- **和原代码的行为差异**:VueBuds 原初始化没有软件复位;现在初始化多了约 120 ms,且自动曝光每次都从默认值开始(和冷启动一样)。
- **验证**(HM01B0 板):
  - 只加软件复位(等 1 ms 或 10 ms):QVGA → QQVGA 3 次里仍有 1 次不生效(每帧 45 ms、`19602 OVERFLOW`)。推测传感器正在出帧时收到复位,要等这一帧结束才执行,把复位后马上写进去的寄存器表清掉了。等 1 ms 时还偶尔多出 `0x3057` / `0x0343` 回读失败。
  - 加上"先待机、等 110 ms":QVGA / QQVGA 交替 **10 次全部第一次就正常**,0 坏帧,没有新的写入失败(只剩原来就有的 `0x3052`)。
  - 副作用:QVGA 存下的第 1 帧平均亮度约 135,第 2 帧起约 100(自动曝光从默认值收敛);QQVGA 第 1 帧就正常。
  - 推流回归:和 main 交替各 3 次 × 40 s,0.84–0.85 vs 0.84–0.88 fps,坏帧数相当(这个时段整体比上午慢)。
- **遗留 / 下一步**:无。

## 2026-10-02 · 问题 1(方案 E):数到最后一行就结束采集,不等 FVLD↓(PR #26,Issue #25)

- **阶段**:修 bug(Issue #13 的第二种现象)
- **改了什么**:
  - `fw/capture/capture.c`:新增硬件行计数器 TIMER2(计数模式,16 位):PPI 把 LVLD 下降沿接到 COUNT、FVLD 每个边沿接到 CLEAR;CC[0] = `transport_height`,比较中断里拉高 CS 结束最后一段、关掉 FVLD 事件。FVLD↓ 仍是后备结束条件。LVLD 的 GPIOTE 事件从 arm 起一直开着(给计数器用),**中断**仍然只在分段边界附近打开(和原来一样)。
  - `fw/capture/capture.h`:统计里新增 `ended_by_line_count`;开头的时序说明更新。
  - `fw/camera.c`:由 FVLD↓ 结束的帧在 RTT 行末标 `(ended by FVLD)`。
  - `fw/monitor.c`:HM0360 采完后**等到 FVLD↓(帧边界)再拉低 XSLEEP**(最多等 30 ms),RTT 每帧多一行 `slept at FVLD fall, N us after the last line`。
- **为什么**:HM0360 的 FVLD 在最后一行后还要高 13 ms(36 行空白),两帧之间只低 54–65 µs,FVLD↓ 中断被 SoftDevice 推迟就会晚一个帧周期才结束。按行数结束后,中断有 13 ms 的余量。
- **和原代码的行为差异**:VueBuds 原来在 FVLD↓ 中断里结束采集;现在最后一行结束就结束,多用了 TIMER2 和 2 个 PPI 通道、每帧多一个 TIMER2 中断。TIMER2 原本留给 UART CLI(libuarte),`cliInit()` 在原代码里就是注释掉的;以后要开 CLI 得换一个定时器。Monitor 的睡眠时间点和原来一样(帧边界),只是现在是主循环里等 FVLD↓,不是 FVLD↓ 中断之后顺带发生。
- **验证**:
  - HM0360 QVGA 推流 60 s,和 main 在同一时间段对比:main 58 帧里 **11 帧耗时翻倍**(206.5 ms)、1 帧 OVERFLOW;本 PR 60 帧**全部 90.9–91.0 ms**(原 103.7),0 翻倍、0 坏帧、0 FVLD 结束,0.99 fps(main 0.94)。
  - HM0360 QQVGA 推流 40 s:134 帧,全部 45.6–45.8 ms(原 58.7),0 坏帧,3.28 fps。
  - HM0360 Monitor:QVGA 唤醒 → 第一个 FVLD 131 ms、→ 存完 339 ms;QQVGA 77 / 195 ms;各 20 s 38 帧,0 坏帧、0 overrun。和改动前一样。
  - HM01B0:QVGA 推流 60 s 61 帧,91695 µs(原 91705),0 丢包;1 帧由 FVLD 结束(数据正确:两个中断同时挂起时 GPIOTE 中断号更小先执行)。QQVGA 推流 161 帧、Monitor 正常。
- **发现**:**HM0360 进入 S2 的时间点决定下一次唤醒有多快**。QVGA 实测:在 FVLD 低的 65 µs 里拉低 XSLEEP → 下次唤醒 131 ms 出第一个 FVLD;在最后一行之后的空白里拉低 → 235 ms;在下一帧开始后拉低 → 235 ms(都是多一整帧)。所以 Monitor 必须在帧边界睡,原计划"Monitor 早 13 ms 关 MCLK"做不到(MCLK 开的时间和原来一样是 339 / 195 ms)。开始后的第一次睡眠会错过边界(等满 30 ms),之后都正好卡在边界上。
- **遗留 / 下一步**:等 FVLD↓ 是主循环里忙等约 13 ms;以后可以改成 FVLD↓ → PPI → GPIOTE 直接拉低 XSLEEP(纯硬件,不会错过 65 µs 的窗口)。问题 3。

## 2026-10-02 · 问题 4:BLE 帧率波动的来源 + 测量工具(PR #24,Issue #23)

- **阶段**:工具 / 调查
- **改了什么**:
  - 新增 `host/ble_bench.py`:按 `--board` 复位板子、同时抓 RTT,推流 `--duration` 秒,输出连接参数(固件日志里的连接间隔、PHY、数据长度、MTU)、帧数、平均帧率(从第 2 帧起)、每帧时间、包速率、每个连接事件的包数(按通知到达间隔 > 2 ms 分组估算)、固件丢掉的坏帧数;`--csv` 追加一行汇总。
  - `host/viewer.py`:结束时的 summary 除了 `last_fps`(最近 5 帧)再给 `session_fps`(整次会话平均)。
- **为什么**:用户提出的问题 4,同一份固件 0.7–1.0 fps,前后版本没法比。
- **和原代码的行为差异**:无(只是电脑端工具,固件不变)。
- **验证 / 结论**(HM01B0 板,QVGA,main 固件):
  - 同一时间段 9 次 40–60 s:**0.95–1.01 fps**,0 丢包。连接参数:2M PHY、数据长度 251、MTU 247,连接间隔有时 7.5 ms 有时 15 ms(Windows 每次连接自己选;前 5 s 是 Windows 默认间隔,所以第 1 帧慢)。
  - **瓶颈在电脑端蓝牙控制器**:7.5 ms 时每个连接事件平均 2.3 个包,15 ms 时约 4 个,两种情况都是约 **310 包/s**(≈ 75 KB/s)。按 2M PHY 计算,15 ms 里能发约 10 个 251 字节的包,所以不是空口的极限。
  - **SoftDevice 通知队列不是瓶颈**:实验把 `hvn_tx_queue_size` 从默认 1 加到 16(还要把应用 RAM 起点后移 4 KB,否则 `NRF_ERROR_NO_MEM`),A/B 交替各 4 次:16 → 平均 1.00 fps,默认 → 0.98 fps,差别在波动范围内。实验代码没有提交。
  - **之前看到的"0.7 fps"大多是 viewer 指标的噪声**:`last_fps` 只算最近 5 帧,一次 1.4–1.6 s 的长间隔(丢坏帧后重采、或者一次无线干扰)就会把它拉到 0.86 甚至 0.7;同一次会话的 `session_fps` 是 0.96。
  - 每帧约 1.0 s = BLE 发 318 包约 0.86 s + 发完后 arm、等下一个 FVLD↑(0–98 ms)+ 采集 91.7 ms。
- **对比方法**(写进 CLAUDE.md):用 `ble_bench.py`,两版在同一时间段交替跑(A B A B),每版至少 3 次取平均;不要和别的日子的数字比。
- **遗留 / 下一步**:要提高帧率只能隐藏采集时间(发送当前帧的同时往另一个槽采下一帧,约 +15%),这会改变 VueBuds 原来"发完再采"的流程,需用户决定;空口吞吐受电脑端限制,换手机 / 别的适配器可能不同。

## 2026-10-02 · HM01B0 Monitor:MCLK 常开,推流流程去掉 BLE(PR #22,Issue #21)

- **阶段**:新功能(用户 2026-10-02 提出,改变了之前"Monitor 只做 HM0360"的决定)
- **改了什么**:
  - `fw/monitor.c`:开机按读到的型号选流程。HM0360 不变(S2 睡眠 / 唤醒、跳 `MONITOR_SKIP_FRAMES` 帧);HM01B0 开机进流模式后 MCLK 和传感器一直开,每次 RTC2 到点只 arm 最旧的槽,不跳帧、不碰 XSLEEP。`MONITOR_PERIOD_MS=0` 时不开 RTC2,每采完一帧立刻 arm 下一个槽。坏帧日志加了耗时。去掉了槽里不再用的 `ok` 字段。
  - `fw/monitor.h`、`fw/Makefile` 注释;`fw/tools/dk.ps1` 新增 `-PeriodMs`(单独的输出目录 `_p<N>`),开头的用法说明补上 `-Board`。
- **为什么**:HM01B0 也要有只缓存的模式,和 HM0360 Monitor 对比(功耗基线:MCLK 常开 vs 睡眠 / 唤醒)。周期默认和 HM0360 一样 500 ms;想要"每帧都存"用 `-PeriodMs 0`。
- **和原代码的行为差异**:推流编译(`CAM_APP=STREAM`)不变;HM0360 Monitor 的流程不变。
- **验证**(HM01B0 板):
  - QVGA、500 ms:槽 0 / 1 交替,帧序号连续,间隔约 489 ms(系统时钟比 RTC 快约 0.5%,另外 HM01B0 在 arm 后要等下一个 FVLD↑,0–98 ms);20 s 39 帧全部正确。
  - QQVGA、500 ms:槽 0–9 循环,arm → 存完 34–54 ms。
  - QVGA、每帧都存:20 s 100 帧、0 坏帧(每 2 个帧周期存 1 帧,196 ms)。
  - QQVGA、每帧都存:20 s 存 346 帧、丢 2 帧坏帧;同样是每 2 个帧周期存 1 帧(57 ms),因为 HM01B0 QQVGA 帧间只有约 1.3 ms,主循环重新 arm 赶不上。
  - PR #20 的 Monitor 丢帧分支:坏帧打印 `BAD frame dropped`,下一次唤醒重写同一个槽,之后正常继续。
  - HM0360 Monitor 没法在板子上回归(HM0360 模块暂时不响应 I2C)。
- **发现**:HM01B0 模块没有 RST、DK 复位不断电;换模式的固件后第一次初始化有时不生效(QQVGA 固件下帧周期还是 QVGA 的 98 ms、每帧 `19602 OVERFLOW`,或者一帧都收不完),再复位一次就正常。VueBuds 原初始化也没有软件复位,推流时同样会这样(第 1 帧坏)。已记入 CLAUDE.md 已知坑。
- **遗留 / 下一步**:是否在 HM01B0 初始化时加软件复位(改原初始化流程,需用户决定);HM0360 恢复后回归 HM0360 Monitor。

## 2026-10-02 · 问题 2(方案 B):坏帧检测,推流不发、Monitor 不存(PR #20,Issue #19)

- **阶段**:修 bug(Issue #13 的第一种现象,先做方案 B)
- **改了什么**:
  - `fw/camera.c`:`cameraGetFrame()` 在采集层的 `ok` 为假(某段 DMA 字节数不等于该段行数 × 行宽,或 OVERFLOW)时返回 false,RTT 那一行末尾加 `, BAD, dropped`。
  - `fw/main.c`:推流时坏帧不调用 `bleSendFrame()`,直接放入 `EVENT_CAMERA_READY_NEXT_FRAME` 重新采下一帧。
  - `fw/monitor.c`:坏帧不标记就绪、不推进槽号、帧序号不加(下一次唤醒重写同一个槽),打印 `[mon] slot N: BAD frame dropped (dma …)` 和累计丢弃数;正常帧那一行去掉了 `BAD` 分支。
- **为什么**:用户选的方案 B,先保证坏帧不会发出去 / 存下来;根源(硬件切段 / 乒乓)以后再做。
- **和原代码的行为差异**:VueBuds 原来每一帧都发;现在字节数不对的帧不发,重采一帧(多等 1–2 个帧周期)。
- **验证**(HM01B0 板):
  - QVGA 推流 3 分钟:采 140 帧,坏帧 14 帧全部丢弃,viewer 收到 126 帧、0 丢包。
  - QQVGA 推流 2 分钟:采 366 帧,坏帧 38 帧全部丢弃,viewer 收到 327 帧、0 丢包。
  - 对照:PR #11 的版本(HM0360 改动之前)在同一块板上 QVGA 3 分钟 129 帧里 9 帧坏帧(只是没丢,直接发出去了),所以**不是 PR #14 / #16 引入的回退**。
  - Monitor 的丢帧分支:HM0360 板暂时不响应 I2C,在 HM01B0 Monitor 的 PR 里验证。
- **发现**:
  - HM01B0 上坏帧约占 **7–10%**,远多于之前以为的"偶发";而且大多不是分段切换(第 2 段),而是**第 1 段开头少 2–150 字节、没有 OVERFLOW**:帧开始时 CS 晚拉低,第 1 行开头被丢掉,整帧(QQVGA)或上半帧(QVGA)错位。
  - CS 晚拉低有两个来源:FVLD↑ 中断被推迟(TIMER4 晚启动,这时"耗时"也短几十 µs),以及 TIMER4 比较中断被推迟(耗时正常但字节数少)。HM01B0 第 1 行在 FVLD↑ 后约 376 µs(QVGA)/ 215 µs(QQVGA)开始,CS 定在 312 / 156 µs,余量只有几十 µs。
  - HM0360 第 0 行在 FVLD↑ 后 750 µs 才开始、CS 在 20 µs,有 700 多 µs 余量,所以 HM0360 上没出现这种坏帧。
  - 丢帧后的重采常常要等 2 个帧周期(重新 arm 时下一帧的 FVLD↑ 已经过去)。
- **遗留 / 下一步**:可选的根治办法(**改动 VueBuds 的片选方式,需要用户决定**):FVLD↑ 通过 PPI 直接启动 TIMER4,TIMER4 比较事件通过 PPI + GPIOTE 直接拉低 CS,时序不变(仍是 FVLD↑ 后 312 / 156 µs),只是不经过 CPU 中断。

## 2026-10-02 · 工具:两块 DK 同时接电脑时按板选择(PR #18,Issue #17)

- **阶段**:工具
- **改了什么**:
  - `fw/tools/dk.ps1`:新增 `-Board HM0360|HM01B0`(默认 HM0360),nrfjprog 用 `--snr`、JLinkRTTLogger 用 `-USB`;RTT 日志写到 `_build_win\rtt_<板>.log`,`camera` 按 BLE 地址连接、图存到 `_build_win\frames_<板>\`。
  - `host/protocol.py`:新增 `BOARDS`(两块板的 J-Link 序列号和 BLE 地址)。
  - `host/viewer.py`、`fw/tools/ble_receive.py`:新增 `--board hm0360|hm01b0`,设定 BLE 地址;viewer 的 `--rtt --reset` 用对应的 J-Link。
- **为什么**:两块板同时插着时,原来的工具不知道操作哪一块(两块都叫 `mustard`)。固件不变,两块板烧同一个 hex,开机自动识别传感器。
- **和原代码的行为差异**:无(只是工具)。不加 `-Board` 时默认操作 HM0360 板,只插一块 HM01B0 板时要加 `-Board HM01B0`。
- **验证**:
  - HM01B0 板:`dk.ps1 flash/camera -Board HM01B0` 收 3 帧 320×240、0 丢包;`viewer.py --board hm01b0 --rtt --reset` 20 s 收 8 帧、0 丢包,RTT 来自 HM01B0 板。
  - HM0360 板:`dk.ps1 flash/run -Board HM0360` 烧录、复位、RTT 都是这块板;但传感器不响应 I2C(接线检测 [4] MCLK 引脚翻转 PASS、[5] 0/5 读到 ID),和 10-01 的 MCLK 焊点问题症状一样,是硬件问题,等检查。
- **发现**:HM01B0 推流时出现一帧 `dma 39503 39204`(第 1 段少 25 字节、没有 OVERFLOW、耗时短 73 µs):FVLD↑ 中断被推迟,TIMER4 晚启动,CS 晚拉低,第 1 行开头少收 25 字节,上半帧错位。这是笔记 §4.4 的风险第一次实测出现。
- **遗留 / 下一步**:HM0360 模块硬件检查;问题 1–4 + HM01B0 Monitor。

## 2026-10-02 · HM0360 Monitor:RTC2 周期 S2 唤醒,帧写进环形缓存(PR #16,Issue #15)

- **阶段**:TODO 第 4 步(HM0360 Monitor,只做缓存)
- **改了什么**:
  - 新增 `fw/monitor.{c,h}`:
    - RTC2(nrfx 驱动,32.768 kHz)每 `MONITOR_PERIOD_MS`(默认 500)ms 产生一次中断,经事件队列交给主循环:开 MCLK → XSLEEP 高 → 采集层写入最旧的槽,先跳过 `MONITOR_SKIP_FRAMES`(默认 1)帧 → 采集完成后 XSLEEP 低 → 关 MCLK → 标记这个槽就绪(帧序号、时间戳、DMA 是否正确)。
    - 不是 HM0360 就不启动;上一帧还没完成时再次唤醒,记一次 overrun 并跳过。
  - `fw/capture/`:新增 `capture_arm_slot(slot, skip_frames)`,`capture_arm()` 改为调用 `capture_arm_slot(0, 0)`;统计里新增 `ok`(各段字节数正确且无溢出)和 `arm_to_fvld_us`;新增 `capture_mclk_running()`。
  - `fw/camera.c`:新增 `cameraSensorStream()`、`cameraSleep()`(XSLEEP 低 → 100 µs → 关 MCLK / 开 MCLK → 100 µs → XSLEEP 高)、`cameraArmSlot()`、`cameraSlotFrame()`、`cameraModelId()`、`cameraSlotCount()` 等。
  - `fw/main.c`:`CAMERA_APP_MONITOR` 时开机放入 `EVENT_MONITOR_START`;`EVENT_MONITOR_WAKE` → `monitorWake()`;采集完成 → `monitorFrameDone()`(不发 BLE);收到 0xB1 只打日志。`fw/event.h` 新增两个事件。
  - `fw/Makefile`:`CAM_APP=STREAM|MONITOR`,可选 `MONITOR_PERIOD_MS`、`MONITOR_SKIP_FRAMES`;`tools/dk.ps1` 新增 `-Monitor`。
- **为什么**:笔记 §5.2 / §8 第 4 步。用户确认的选择:编译时开关、开机自动开始、周期 500 ms、每次唤醒固定跳过 1 帧。
- **和原代码的行为差异**:默认的 `CAM_APP=STREAM` 编译下,推流行为不变(`capture_arm()` 仍然写槽 0、不跳帧;中断里只多了一次计时和一个字节数检查)。Monitor 是新功能。
- **验证**(DK SN 1050291681 + HM0360):
  - **QQVGA**:槽号 0→9→0 循环,帧序号连续,间隔约 497.5 ms,每帧 DMA 正确,每次唤醒前 XSLEEP 为低、MCLK 关闭;唤醒 → 第一个 FVLD 77 ms,唤醒 → 存完 195 ms。
  - **QVGA**:槽号 0↔1 交替,帧序号连续(1–27),间隔约 498 ms,每帧两段 DMA 正确,XSLEEP 低 / MCLK 关;唤醒 → 第一个 FVLD 131 ms,唤醒 → 存完 339 ms。
  - 用 J-Link 把帧缓冲池读出来看画面:QQVGA 10 个槽、QVGA 槽 0 都是完整的正常画面。运行中直接读会读到"清零后还没收完"的槽,要先暂停 CPU。
  - 推流回归(`CAM_APP=STREAM` QVGA):两次 20 帧 0 错位、0 丢包。帧率 0.70 fps,但同时间段 `main` 也是 0.69–0.70,属于 BLE 环境波动,不是这次改动造成的。
- **发现**:
  - **XSLEEP 唤醒后约 1.3 个帧周期才出第一个 FVLD**(QQVGA 77 ms、QVGA 131 ms),看起来传感器醒来后内部先跑约一帧。加上跳过的 1 帧和存下的 1 帧,每次唤醒 MCLK 要开 195 / 339 ms,在 500 ms 周期里占 39%(QQVGA)/ 68%(QVGA)。
  - QVGA 刚启动时第一次唤醒用了 542 ms,超过 500 ms 周期,第二次唤醒记了 1 次 overrun,之后正常。
  - 日志时间戳用的是系统定时器(内部 RC 振荡器),RTC2 用的是 32.768 kHz 晶振,两者差约 0.5%,所以间隔显示为 497–498 ms。
- **遗留 / 下一步**:
  - 降低 MCLK 开启时间的方向:不跳帧(要先验证唤醒后第一帧的曝光)、缩短唤醒等待、用 RTC → PPI → GPIOTE 由硬件翻转 XSLEEP。
  - QVGA 段间错位(Issue #13)在 Monitor 里同样可能发生,槽的 `ok` 标志会把它标出来。
  - 触发和回传、读出缓存的帧:按计划以后再做。

## 2026-10-01 · HM0360 驱动 + 上板:QVGA / QQVGA 出图,S2 唤醒预验证(PR #14,Issue #12)

- **阶段**:TODO 第 3 步(HM0360 驱动 + 上板)
- **改了什么**:
  - 新增 `fw/sensors/hm0360/`,结构和 `hm01b0/` 一样:`include/`、`private_include/hm0360_regs.h`(按 datasheet V04)、`hm0360_modes.c`(寄存器表)、`hm0360_mode_info.c`、`hm0360_reg.c`、`hm0360_sensor.c`。
  - 寄存器配置:
    - 1-bit 串行、MSB 先发、PCLKO 按行门控(datasheet 表 6.5)。
    - `PLL1CFG = 0x07`:Sensor_Core = 8 MHz ÷ 8 = 1 MHz,PCLKO = 8 MHz。
    - 窗口模式 640×480;QVGA = Sub2、QQVGA = Sub4,**不开合并**。
    - 行长 376;帧长取传感器在这个模式下的最小值 **QVGA 276、QQVGA 156**(= 输出行数 + 36),帧周期 103.8 ms / 58.7 ms(9.6 / 17 fps)。
    - 关闭上下文切换和运动检测。
    - 画质调校(黑电平、色调映射、AE、厂商模拟寄存器)沿用 OpenMV 的表,但覆盖了其中不适合 1-bit / SPIS 的几项(见下面的"行为差异")。
  - `fw/sensors/camera_sensor.c`:注册 HM0360;`camera_sensor_detect()` 改成轮询读 ID(带超时)。
  - `fw/camera.c`:开 MCLK 之后做硬件复位(XSHUTDOWN 低 → 高),XSLEEP 保持高。`fw/gpio.h`:新增 `CAM_XSLEEP` P1.04、`CAM_XSHUTDOWN` P1.05。
  - `fw/wiring_test.c` + `main.c` 里的 `#ifdef WIRING_TEST`:HM0360 接线 / 状态检测工具,11 项 PASS/FAIL(第 11 项用 CPU 周期计数器测帧时序,核对帧周期 = 寄存器帧长 × 行长);`tools/dk.ps1` 新增 `-WiringTest` 开关(可配 `-Mode`)。
  - `fw/Makefile`:加入 `sensors/hm0360`。
- **为什么**:笔记 §8 第 3 步。
- **和原代码的行为差异**(HM01B0 的寄存器和采集流程都不变):
  1. `cameraInit()` 开 MCLK 后多了一次硬件复位(P1.05 拉低 10 ms + 等 1 ms;HM01B0 模块没有 RST,这个引脚不连接,不起作用),检测传感器改成轮询读 ID(超时 1 s)。开机时**不再**拉低 P1.05(调试中加过,按用户意见去掉)。
  2. 检测到 HM0360 时走新的驱动;BLE 协议和采集层都不变。HM0360 的 `mode_info`:transport = standard = 320×240 / 160×120,片选延时 20 µs,从第 0 行开始收。
- **验证**(新 DK:SN 1050291681,nRF52840 REV3;模块 Arducam UC-806,MCLK = P1.08,RST = P1.05,XSLEEP = P1.04):
  - 接线检测 10 项全部 PASS:模块上拉、片选跳线、无 MCLK 时不应答、MCLK 输出、5/5 次复位都读到 0x0360、RST 能复位寄存器、XSLEEP 能断开 / 恢复 I2C、停 MCLK 后寄存器保留、**S2 唤醒流程寄存器保留且立刻可用**、FVLD / HVLD / PCLKO / D0 都有信号。
  - 彩条测试图:QQVGA 每帧 19,200 B,QVGA 每帧 38,400 + 38,400 B(= 宽 × 高,**验证了 PCLKO = 8 MHz**);奇偶行各自完全相同,条边笔直。
  - 接线检测第 [11] 项:实测帧周期 QVGA 103,776 µs = 276 × 376 µs、QQVGA 58,656 µs = 156 × 376 µs,和寄存器一致(PASS)。
  - 真实画面,30 s(修正帧长后):QQVGA 92 帧 160×120,0 丢包,约 3.3 fps,每帧耗时 58.6 ms;QVGA 24 帧 320×240,0 丢包,约 1.0 fps,每帧耗时 103.7 ms,25 帧 DMA 全部正确。第 1 帧(刚开始推流)耗时约两倍;QQVGA 92 帧里另有 3 帧耗时翻倍(帧结束中断赶不上 54 µs 的 FVLD 低电平,数据正确,只晚一帧,见 Issue #13)。
  - `.bss` 25,468 B。
- **过程中的教训**:
  - 一开始用的是 OpenMV 的表,出现了三个问题:`0x30A5=0x04` 让 PCLKO 连续输出,按行门控失效,每行收到 376 字节;`0x30A1–0x30A4` 让每行多出 40 字节;`AE_CTRL=0x5F` 打开了自动降帧率,帧被拉长到约 600 ms。三项都已经在驱动里覆盖。
  - 开合并(Bin2 / Bin4)时,两种模式都出现大量黑 / 白竖条,关掉就正常;用户选了"只子采样"(方案 A)。
  - "每帧耗时比计算值长"(QVGA 104 ms vs 99.6 ms):OpenMV 的帧长 265 / 132 **低于传感器在这个模式下的最小值**(输出行数 + 36),传感器自动改用 276 / 156;和自动曝光无关(关 AE、积分 32 行时序不变)。另外 HM0360 的 FVLD 是整帧周期信号:FVLD 上升 2 行后出第 0 行,36 行空白都在高电平里,帧间只低 54–65 µs,所以日志里的"耗时"≈ 帧周期。
  - 中间很长一段时间 HM0360 时好时坏、最后完全不响应 I2C,换引脚、断电都没用,**最后查出是模块 MCLK 的焊点不良**。期间先后怀疑过上电顺序、CPU 休眠影响 MCLK、XSHUTDOWN 断线,这些都被实验排除了。为了恢复调试,MCLK / RST 曾临时改到 P1.07 / P1.10 / P1.11,最后又改回了 P1.08 / P1.05。
- **遗留 / 下一步**:
  - **Issue #13**:QVGA 偶尔有一帧下半部错位(两段 DMA 之间的 CS 脉冲被 SoftDevice 推迟,超出约 56 µs 的行间消隐);帧结束的 FVLD 中断赶不上 54–65 µs 的帧间低电平时,采集晚一帧(数据正确)。暂未修,Issue 里列了方案 A–D,以及"关 VSYNC 模式让 FVLD 只覆盖数据行"的实验方向。
  - HM01B0 的板子这次没有回归测试(DK 上接的是 HM0360);HM01B0 的路径代码没有改,只多了 `cameraInit` 里对 P1.05 的复位脉冲(该引脚不连接)和 ID 轮询。
  - TODO 第 4 步:HM0360 Monitor(S2 唤醒已经提前验证可行)。

## 2026-09-30 · 编译时选模式 CAM_MODE=QVGA/QQVGA,QQVGA 首次上板(PR #11,Issue #10)

- **阶段**:TODO 第 2 步(编译时选模式,HM01B0)
- **改了什么**:
  - `fw/Makefile`:`CAM_MODE=QVGA`(默认)/ `QQVGA` → `-DCAMERA_MODE=…`,其他值直接报错;可选 `CAM_TEST_PATTERN=COLOR_BAR / WALKING_1`;`make help` 列出这些选项。
  - `fw/tools/dk.ps1`:新增 `-Mode QVGA|QQVGA`、`-ColorBar`;每种组合用单独的输出目录(如 `_build_win_qqvga_colorbar`),因为 SDK Makefile 只改编译参数时不会重新编译。
  - `fw/.gitignore`:改成 `_build_win*/`,覆盖所有编译目录。
- **为什么**:已定的决定,模式在编译时选,不做运行时切换。驱动和采集层在 PR #9 里已经按 `mode_info` 工作,这一步只需要接上编译选项并上板验证。
- **和原代码的行为差异**:默认编译(QVGA)和 PR #9 完全一样。QQVGA 在原代码里只能改头文件打开,收的是 162×119;现在按 `mode_info` 收第 1–121 行,发出 160×120。原来的 QQVGA 从没在 DK 上跑过。
- **验证**(nRF52840 DK + HM01B0):
  - QQVGA 真实画面:viewer 20 s 收 87 帧 160×120,7009 包 0 丢包,约 3.6–5 fps;RTT 抓到的 51 行逐帧日志全部是 `dma 19602`(= 121 行 × 162),无溢出,采集耗时 26.2 ms。这说明 156 µs 的片选延时**没有**切进第 0 行(PR #9 遗留问题排除)。
  - QQVGA 帧缓冲池 208,192 B = 10 槽 × 19,764 B,和笔记 §5.2 一致。
  - 彩条测试图:QQVGA 和 QVGA 都是奇偶行各自完全相同、条边笔直、0 丢包。QQVGA 只显示得下 3 条(条宽固定约 52 个输出像素),属于测试图本身的特点。
  - QVGA 回归:每帧 `dma 39528 39204`。
  - `CAM_MODE=VGA` 时 make 报错退出。
- **遗留 / 下一步**:
  - TODO 第 3 步:HM0360 驱动 + 上板。
  - 有一次 Windows 在 BLE 刚连上时取消了连接;固件断连就复位,RTT logger 因此断开,重跑即可(已记进 CLAUDE.md 已知坑)。

## 2026-09-30 · 重构 HM01B0 采集链路:传感器驱动分层 + 帧缓冲池 + 发送时裁剪 + 帧头带宽高(PR #9,Issue #8)

- **阶段**:TODO 第 1 步(重构 HM01B0)
- **改了什么**:
  - 删除 `fw/HM01B0/`,拆成三层:
    - `fw/sensors/camera_sensor.{h,c}`:公共接口(`camera_mode_info_t`、按型号 ID 选驱动)。
    - `fw/sensors/hm01b0/`:按 ESP32 驱动结构组织(`include/`、`private_include/hm01b0_regs.h`、寄存器表 `hm01b0_modes.c`、`hm01b0_mode_info.c`、`hm01b0_reg.c`、`hm01b0_sensor.c`)。寄存器值逐条照搬原 `hm01b0_init_optimized_vlm()`。
    - `fw/capture/`:MCLK(`capture_mclk.c`)、帧缓冲池(`frame_pool.c`)、SPIS + 片选 + DMA 自动分段(`capture.c`)。
  - `fw/camera.c`:只做编排(检测传感器 → 配置 → 采集),对外给出标准区域的帧描述;`CAMERA_MODE` / `CAMERA_TEST_PATTERN` 为编译时宏。
  - `fw/ble_manager.c`:删掉 77 KB 的 `ringBuffer` 拷贝,`bleSendFrame()` 直接从槽里按标准区域逐行发送;帧开始包带宽、高(各 uint16 LE)。
  - `fw/ble_app_template_gcc_nrf52.ld`:帧缓冲池 = 堆尾到栈底的剩余 RAM。
  - `fw/main.c`:`idle()` 推流时也处理日志;`fw/cli.c` 跟着新接口改。
  - `host/protocol.py` 按帧头取宽高;`fw/tools/ble_receive.py` 改为复用它。
- **为什么**:笔记 §6 的重构方案;为 HM0360 和 Monitor 帧环形缓存做准备。
- **和原代码的行为差异(逐条)**:
  1. BLE 发出的是裁剪后的 320×240(传感器列 2–321、行 2–241),原来是 324×239。
  2. DMA 分段按模式信息自动计算:收第 1–243 行,分成 122 + 121 行。原来是 118 + 121 行,第 240–243 行因缓冲区满被丢掉。**片选时序完全保持原设计**(FVLD 后 TIMER4 延时 312 µs,有意跳过第 0 行)。
  3. BLE 协议:帧开始包多 4 字节宽高,去掉 flags bit1(高分辨率标志);旧版 viewer 不兼容。
  4. 段边界的片选脉冲宽度:原来是 32 个 NOP(约 0.5 µs),现在是 `nrf_delay_us(1)`。
  5. 型号 ID 读高低两个字节,不是 0x01B0 就中止摄像头初始化(原来只打日志、照常继续)。
  6. 寄存器写入:进入待机只写一次 `MODE_SELECT=0`(原来写两次);测试图寄存器 `0x0601` 改在 `0x3067`、`0x3062` 之后写(写入的值不变)。
  7. 日志:推流时也输出 RTT;去掉每 KB 一行的 `sent NkB`;原来的 `image start/end`、`spiSlaveEventHandler 1/2`、`IMAGE READ DONE` 合并成每帧一行 `[cam] frame N: <耗时> us, dma <段字节数…>`(溢出时加 `OVERFLOW`)。
  8. 删掉没有调用者的接口:单帧拍摄 `cameraCaptureFrame()`(MODE_SELECT=0x03)、`cameraGetLines()` 等;CLI 删掉 `spis receive`,`camera print` 改为打印裁剪后的帧。
  9. 删掉 `hm_clk_out()` 里写 TIMER1 PRESCALER 的残留代码(TIMER1 本来就是 0,没有效果)。
  10. 摄像头未初始化时,`cameraEnableStandbyMode()` 不再访问 I2C。
- **验证**(nRF52840 DK + HM01B0,QVGA):
  - 重构前基线:viewer 20 s 收 17 帧,0 丢包,约 0.95–1.0 fps;`.bss` 180,244 B。
  - 重构后:viewer 25 s 收 22 帧 320×240,7133 包 0 丢包,约 0.95–1.01 fps;**每帧** RTT 都是 `dma 39528 39204`(= 122 + 121 行 × 324),无溢出,采集耗时 91.7 ms。
  - 彩条测试图:黑白传感器显示成棋盘格,奇偶行各自完全相同,包括段分界处,彩条边界上下笔直,没有错位。
  - `.bss` 25,460 B,少了 154,784 B(两份 77 KB 都移出了 `.bss`);帧缓冲池 0x2000B2C0–0x2003E000 = 208,192 B,QVGA 2 槽。
- **过程中的教训**:原来的 118/119 行切段不是 bug。第 0 行紧跟 FVLD 开始(FVLD 后约 327 µs 第 0 行就结束),312 µs 延时就是为了整行跳过它。实测在 FVLD 上升时就拉 CS(包括用 PPI 硬件拉)会丢第一个字节,整段错 1 像素。我中途曾改成别的片选方案,用户决定保持原设计。
- **遗留 / 下一步**:
  - TODO 第 2 步:Makefile `CAM_MODE`。QQVGA 用的 156 µs 延时比 QQVGA 一行(约 162 µs)短,有可能切进第 0 行中间,要用每段字节数确认。
  - `0x3052` 回读校验失败、`0x3401` 报错仍在(和原来一样)。

## 2026-09-30 · 文档:新增开发日志 DEVLOG.md(PR #7)

- **阶段**:基础设施
- **改了什么**:新增 `DEVLOG.md`,补记已完成的 PR #1 / #3 / #5 / #6;`CLAUDE.md` 新增"开发日志"规则(每个 PR 必须在同一个 PR 里追加一条)和条目格式。
- **为什么**:每个阶段改了什么、怎么验证的,在仓库里有据可查。
- **验证**:纯文档。

## 2026-09-30 · 文档:帧尺寸/裁剪决定 + 修订 TODO(PR #6)

- **阶段**:规划(TODO 修订)
- **改了什么**:`CLAUDE.md` 的"已定决定"和验收标准。
- **为什么**:确定模式在编译时选、不做运行时切换;DMA 收传感器完整输出(HM01B0 QVGA 324×244),固件发 BLE 时裁成标准 320×240 / 160×120;Monitor 只做 HM0360。
- **验证**:纯文档。
- **遗留 / 下一步**:开始 TODO 第 1 步(重构 HM01B0)。

## 2026-09-30 · 文档:新增 CLAUDE.md(PR #5,Issue #4)

- **阶段**:基础设施
- **改了什么**:新增 `CLAUDE.md`:设计文档入口、Windows 工具链与命令、已知坑、GitHub 流程、TODO 验收标准。
- **为什么**:新对话能直接接手,不用重新摸索环境。
- **验证**:纯文档。

## 2026-09-30 · 电脑端实时预览窗口(PR #3,Issue #2)

- **阶段**:工具
- **改了什么**:新增 `host/`:`viewer.py`(BLE 后台接收 + OpenCV 窗口,右上角 FPS / 帧尺寸,空格存图,断线自动重连,`--rtt --reset` 合并固件日志到 `logs/session-*.log`)、`protocol.py`(协议常量与拼帧)。
- **验证**:25 s 会话 17 帧、5440 包、0 丢包,FPS 约 0.72–0.86;空格存图读回与原始像素一致。
- **遗留**:推流时 RTT 日志延迟/丢失严重;FPS 被固件串行流程 + BLE 限制在约 0.8。

## 2026-09-23 · 在 nRF52840 DK(Windows)上跑通 banji_dev + 修 HM01B0 帧尺寸(PR #1)

- **阶段**:上板
- **改了什么**:
  - `fw/Makefile`:`-I./` → `-I.`(Windows GCC 不认结尾斜杠);新增 `RTT_LOG=1`;`banji_dev` 用开发板引脚映射 `-DFF=0`(PCLK P1.02、D0 P1.03)。
  - `fw/gpio.h`:`FF` 可在编译时覆盖。
  - `fw/main.c`:初始化 NRF_LOG。
  - `fw/HM01B0/HM01B0_FUNC.c`:全分辨率分支补写 `REG_GRP_PARAM_HOLD`(否则传感器停在 162×324,画面黑带)。
  - 新增 `fw/tools/dk.ps1`、`fw/tools/ble_receive.py`。
- **验证**:彩条测试图 324×239 完整对齐;真实画面多帧 0 丢包,每帧约 1.2 s。
- **遗留**:画面偏暗;`0x3052` 回读校验失败;连接初期 `0x3401` 报错。
