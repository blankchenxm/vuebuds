# host/:电脑端工具

通过 BLE 实时接收 vuebuds 固件(设备名 `mustard`)发来的 HM01B0 图像,并在窗口里显示。

双目图片 / 拼接 / VLM 的两个交互 DEMO：运行 `demo.ps1` 或 `python demo.py`，详见 [DEMO.md](DEMO.md)。

## 安装

```bash
cd host
python3 -m venv .venv            # Python ≥ 3.10;Windows: python -m venv .venv
.venv/bin/python -m pip install -r requirements.txt    # Windows: .\.venv\Scripts\python.exe -m pip ...
```

- J-Link 工具(`--rtt`、`--reset`):读环境变量 `JLINK_DIR`,没有就用 `/Applications/SEGGER/JLink`(macOS)
  或 `C:\Program Files\SEGGER\JLink`(Windows);复位用 `nrfjprog`(有就用)或 `nrfutil device`。代码在 `../tools/devtools.py`。
- **macOS 直连要先认板子**:CoreBluetooth 不给 BLE 地址,bleak 只能用本机给每个外设编的 UUID。
  `python ble_identify.py` 依次通过 J-Link 暂停每块 5340 板的网络核几秒,看哪个 `mustard` 停止广播,
  结果写到 `boards.local.json`(gitignore,每台 Mac 自己的)。`--board` / `stereo.py` / `ble_bench.py` 直连时
  从这里查 UUID;Windows / Linux 照旧按地址连。经桥(`--bridge`)不受影响,桥按地址连板子。

## 运行

```powershell
.\.venv\Scripts\python.exe viewer.py                  # 实时预览
.\.venv\Scripts\python.exe viewer.py --rtt --reset    # 同时抓取固件 RTT 日志(先复位板子,从开机开始记录)
.\.venv\Scripts\python.exe viewer.py --duration 30 --snapshot shot.png   # 30 秒后自动退出,并保存最后一帧画面
```

- 窗口右上角显示实时 FPS(取最近 5 帧的平均值)和当前帧的尺寸与字节数。超过 5 秒没有收到新帧时,会显示 `(stalled)`。
- 窗口标题显示连接状态、累计帧数和累计丢包数。
- 按 **空格** 保存当前帧到 `captures/frame-<时间>.png`:原始 324×239 灰度图,不带叠加文字。保存后画面上会短暂提示 `saved ...`。
- 按 `q` 或 `Esc` 退出。固件断开连接后会自动复位,viewer 会自动重连。
- 使用 `--rtt` 前,请先关闭 JLinkRTTViewer,否则两者会抢同一个 RTT 通道。

## 测电流(PPK2,hub #113)

Nordic PPK2 用 Source meter 模式当电池,接一块 V3 的 BT1,录电流。库:IRNAS `ppk2-api`(Nordic 不出 PPK2 的 Python API,
指向这个库),`requirements.txt` 里固定在提交 `6f5cdcc`。

```bash
.venv/bin/python ppk2.py list                                  # 找 PPK2
.venv/bin/python ppk2.py on --mv 3700 --seconds 60             # 开 60 s,每秒打一次平均电流,然后关
.venv/bin/python ppk2.py cycle --mv 3700 --seconds 10          # 关 2 s 再开(板子重启、退出调试状态)
.venv/bin/python ppk2.py record --mv 3700 --seconds 300 --label M1
.venv/bin/python power_run.py --label M2 --setting ring --period 1000   # 一个设置的整个流程(见文件开头)
```

- **输出上限 4200 mV 写死在 `ppk2.py`**(BT1 只能 3.0–4.2 V,PPK2 能出 5 V),超过直接拒绝,没有参数能绕过;
  顺序固定:关输出 → Source meter → 设电压 → 开输出。命令结束(包括 Ctrl-C)都会关输出。
- **被测的板上不能有第二个电源**:不接电池、不接 XM3 的电池、TP24 不接 5 V。
- 结果在 `logs/ppk2/<时间>_<label>/`(gitignore):`current_uA.f32`(每个采样点,float32 µA,每秒 10 万个)、
  `summary.json`(电压、时长、设置、固件提交、开始时间、采样数 / 计数器缺口、平均 / 最小 / 最大、每秒平均;
  `power_run.py` 还记下发的命令、录之前 / 之后的 `R_STATUS`、这段时间存了几张 / 跳了几张)。
- `power_run.py`(hub #134 起直连,不经桥):[烧录] → PPK2 关 2 s 再开 → 电脑直连两块板 → 发设置命令 → 等几秒 → 录 → `0xB9`;
  录的时候不读 RTT。`--no-bridge` 只用 PPK2(接电阻验证时)。
- **V3 只接 BT1 时 PMIC 要按 S1 才开机**,断一次电就要再按一次。所以正式测用常驻的 `ppk2.py serve --mv 3700`
  (一直开着输出,先设电压再开),`power_run.py --serve` 经它录、不断电;要复位用 `--pin-reset`(J-Link 复位脚)。
  serve 用 `nohup` 起,和 Claude 会话分开(会话结束时后台进程会被一起停掉,左板就断电了)。
- 每张收到的图的大小 / 传输时间 / 丢包在 `summary.json` 的 `frames_in_window`;`--xm3` 记 XM3 状态;`--elf` 录完经 J-Link
  读连接间隔(固件变量 `bleConnIntervalUnits`);`--sample-frames N` 录完取 N 张存在曲线旁边。
- 计数器缺口(`counter_gaps`)是切量程时计数器那几位读错,不是丢采样,`lost_by_counter` 不要看(hub #134 按官方
  pc-nrfconnect-ppk 的处理重放过,平均值差 0.0006 %)。
- **电流读数还没核对过**(12-02 只验证了空载 VOUT 的电压、断电再上电、4.3 V 被拒绝)。阶段三接上板子后,
  先用 `power_run.py` 录一个设置,再用 Nordic 官方的 Power Profiler 软件录同一个设置一次(先关掉脚本,PPK2 同时只能
  一个程序用),两边平均电流对上了再开始正式测。
  12-02 空载(VOUT 什么都不接)读到 0.157 µA、全在最低档;接着万用表时是约 4.16 mA,是表那一路耗的电。

## 不经过桥直连(hub #119)

电脑自带的蓝牙直接连一块或两块 V3。不需要 J-Link,也不改固件。断线后板子会重启,所以推流(`0xB1`)和拍照(`0xB2`)
要分两次连接。

```bash
.venv/bin/python direct_test.py scan                            # 列出 "mustard"(macOS 上是这台 Mac 自己编的 UUID)
.venv/bin/python direct_test.py scan --save v3-left             # 只开一块板时,把它的 UUID 记成 v3-left(没有 J-Link 时用)
.venv/bin/python direct_test.py speed --board v3-left --label T1                 # 推流 30 s + 取 10 张 VGA JPEG
.venv/bin/python direct_test.py speed --board v3-left v3-right --label T3        # 两块同时
.venv/bin/python direct_test.py rtt --board v3-left v3-right --count 300 --state two   # 0xB9 一问一答
```

- 有 J-Link 时用 `ble_identify.py --boards v3-left v3-right` 对 UUID 更快。
- 结果在 `logs/direct/<时间>-<label>/result.json`(gitignore,不存图)。每段传输都有 `windows`
  (`start_wall` / `end_wall`,`time.time()`),用来和同时录的音对时间;`rtt` 另外写 `rtt.jsonl`(`side`、`m1`、`m2`、`b_us`、`state`、`wall`),
  抖动用 pipeline 仓库的 `scripts/rtt_jitter.py` 算。
- macOS 拿不到连接间隔和 PHY,通知也是一个一个送上来的,从到达时间估不出连接事件。要看这些就挂上 RTT
  (`devtools.RttLogger` 不复位地附着),固件会打 `Connection interval updated` / `PHY updated` / `MTU`。

## 直连固件的验收(hub #124)

需要 hub #124 的固件(断线不重启、`0xBB` `R_TIME`、`0xB8 3`、`0xBC`)。

```bash
.venv/bin/python direct_accept.py time --board v3-left v3-right --seconds 300 --state two --ring 1000 --fetch
.venv/bin/python direct_accept.py reconnect --board v3-left --cycles 10           # 断开 3-30 s 再连,其中 3 次断在取帧中
.venv/bin/python direct_accept.py ring3 --board v3-left v3-right --seconds 300 --rtt # 两块对齐、取一对、按时间取 + CRC
```

- `time` 写 `rtt.jsonl` / `rtt_quiet.jsonl`(没在取帧的),格式给 pipeline 仓库的 `scripts/rtt_jitter.py`;
  `b_us` = 板子收到命令的时间,另有 `tx_us`、`clock`、`generation`、`fetching`。
- 断线不再重启:要刚开机的板子就发 `0xBC`(`protocol.reboot_command()`;`bridge.Bridge.disconnect()` 默认先发)。

## 日志与排查

每次运行都会把日志写到 `logs/session-<时间>.log`:`[host]` 是电脑端的日志,`[fw]` 是固件 RTT 日志,每行开头都是电脑端的接收时间。

| 现象 | `[fw]` | `[host]` | 问题在哪边 |
|---|---|---|---|
| 没有画面 | 没有 `image start` | 没有 `frame #` | 摄像头或接线 |
| 没有画面 | 有 `IMAGE READ DONE` 和 `sent NkB` | 没有 `frame #` | BLE 或电脑端 |
| 花屏 | 正常 | 有 `seq gap` 或 `lost>0` | BLE 链路丢包 |
| 花屏 | `IMAGE READ DONE` 字节数不对 | 正常 | 采集时序(SPIS/CS) |

注意:固件在流模式下,只有事件队列非空时才输出日志,而且每发 1 KB 就打一行 `sent NkB`。所以 `[fw]` 日志会有明显延迟,也可能丢失一部分。对照两边时间时,请以每条固件日志开头的**固件毫秒时间戳**为准,不要看它到达电脑的时间。
