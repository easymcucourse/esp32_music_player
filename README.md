# ESP32-S3 SDSPI + I2S/CX31993 音乐播放器

当前工程面向 ESP32-S3-WROOM-1-N16R8。它从 SD 卡扫描 MP3、PCM WAV 和 FLAC，
软件解码为 PCM。检测到支持的 USB 声卡时优先通过 USB 播放；USB 不可用、流启动失败或设备
断开时自动回退到板载 I2S 声卡。支持 Synaptics CX31993（UAC2）和 Creative Sound
Blaster PLAY! 3（UAC1，VID:PID `041E:324D`）。

## 功能概览

- MP3、PCM WAV、FLAC 递归扫描与循环播放
- ST7789 状态显示和音频频谱
- I2S、UAC1、UAC2 音频输出与 USB 热插拔回退
- 串口按键控制、Web 控制页和局域网 TCP OTA
- 16 MB Flash、双 OTA 分区和 PSRAM 音频缓冲

## 环境与依赖

- ESP-IDF 5.5.1
- ESP32-S3-WROOM-1-N16R8
- FAT32 SD 卡
- Python 3（仅 TCP OTA 上传脚本需要）

音频依赖已放入项目的 `components/`，克隆仓库后无需再下载相邻参考工程或设置本机
路径：

| 目录 | 组件 | 版本/来源 | 许可证 |
| --- | --- | --- | --- |
| `components/uac2_host` | ESP32 UAC2 Host | 0.1.2，Averyy/esp-uac2-host | Apache-2.0 |
| `components/esphome__micro-flac` | microFLAC | 0.1.1，esphome-libs/micro-flac | Apache-2.0 |
| `components/uac1_host` | Espressif UAC1 Host 源码 | UAC 1.3.3 兼容配置 | Apache-2.0 |

各组件的许可证和上游说明保留在对应目录。microFLAC 的体积较大的示例测试音频未纳入
仓库，不影响 ESP-IDF 固件构建。

## 快速开始

```powershell
idf.py set-target esp32s3
idf.py menuconfig
idf.py build
idf.py -p <串口> flash monitor
```

在 `menuconfig` 的 `Music Player` 菜单中设置 Wi-Fi。留空时，播放器仍可离线运行，
但不会启动 Web 控制和 TCP OTA。将音乐文件复制到 FAT32 SD 卡后，固件会递归扫描并播放。

## ST7789 显示屏

使用原生 240×320 ST7789、RGB565 和硬件 SPI3。显示屏左转 90°，逻辑分辨率为
320×240。显示屏在 SD 卡测试之前初始化，并显示
启动、FAT32 挂载、音乐扫描和播放状态。播放页顶部显示硬件信息、Wi-Fi IP
和当前实际播放声卡，中间显示当前文件名，底部显示 Visualizer 条形区。SD 卡单独使用 SPI2，因此两个设备
不会重复初始化同一个 SPI Host。

| ST7789 信号 | ESP32-S3 |
| --- | ---: |
| SCLK | GPIO42 |
| MOSI / SDA | GPIO41 |
| RST / RES | GPIO40 |
| DC / A0 | GPIO39 |
| CS | GPIO38 |

背光引脚未由软件控制；模块的 `BL`、`LED` 或 `BLK` 应按模块规格接到 3.3V。

## 音频输出

I2S 声卡使用标准 Philips I2S、32-bit 双声道，支持随文件在 8–96 kHz 之间动态切换；
MCLK 固定为采样率的 256 倍。内部采用 Q1.31 音频和千分比音量运算，24/32-bit PCM WAV
不会再预先截断到 16-bit；16-bit MP3 解码结果也会在调节音量前扩展到 Q1.31。

FLAC 使用仓库内置的 microFLAC 0.1.1 流式解码器。支持原生
`.flac`、单声道或双声道、8–32 bit PCM；解码器输出保持为左对齐 Q1.31，24-bit
文件不会先降为 16-bit。解码工作缓冲优先放入 PSRAM，并启用 ESP32-S3 Xtensa
LPC 优化。FLAC 文件输入缓存为 64KB，低于 16KB 时提前从 SD 卡补充，减小 SD
读抖动造成的爆音。FLAC 解码任务会提前把 PCM 写入 768KB PSRAM ring buffer，
播放任务从 ring 中稳定读取并写声卡。采样率直接采用文件原始值，不进行重采样；
当前音频输出范围为 8–96 kHz。

| 声卡信号 | ESP32-S3 | 方向/用途 |
| --- | ---: | --- |
| WS | GPIO9 | 左右声道时钟 |
| DIN | GPIO10 | ESP32 数据输出到声卡 |
| BCK | GPIO11 | 位时钟 |
| MC / MCLK | GPIO12 | 主时钟，256fs |
| SD | GPIO13 | 声卡使能，当前配置为高有效 |

默认音乐音量为 17.5%，是原 35% 幅度的一半；每次音量按键仍增减 5.0%。启动时会播放
约 250 ms 的测试音，其幅度也已减半。若声卡的 `SD` 实际为低有效，可在
`main/board_pins.h` 中把 `MUSIC_I2S_SD_ENABLE_LEVEL` 改为 `0`。

播放器不会等待 USB 设备；无 USB 时立即使用 I2S。运行中发现可用 UAC2 TX 接口后，
动态打开设备并按当前曲目采样率启动音频流，USB 成功启流后自动成为首选输出：

- USB Host：原生 `D-=GPIO19`、`D+=GPIO20`
- 目标设备：CX31993，VID:PID `06CB:1594`
- UAC：USB Audio Class 2.0
- USB 播放流：优先 24-bit 立体声，不支持时尝试 16-bit。CX31993 的同步 OUT 端点
  原生支持 44.1 kHz，驱动使用 44/45 帧的分数包调度，不进行采样率转换
- 热插拔：发现 UAC2 TX 接口后创建设备任务；CX31993 会额外应用静音和音量控制，
  其他 UAC2 播放设备也可尝试启流；拔出后自动停止、关闭并恢复 I2S
- USB 配置：控制传输 2048 字节、周期 OUT FIFO、4 个等时 URB、每 URB 1 包

UAC2 驱动位于：

```text
components/uac2_host
```

Sound Blaster PLAY! 3 使用内置的 Espressif UAC1 类驱动，按曲目原生采样率自动选择
24-bit 或 16-bit 播放格式，不执行采样率转换：

```text
components/uac1_host
```

`components/uac1_host/CMakeLists.txt` 将其注册为独立 ESP-IDF 组件；播放器在此基础上
加入 PLAY! 3 专用的 VID/PID 过滤、动态启流和热插拔管理。

## SDSPI 接线

使用 SPI2 Host，接线如下：

| SD 信号 | 原接口标识 | ESP32-S3 |
| --- | --- | ---: |
| CS | CS | GPIO15 |
| MOSI | MOSI | GPIO16 |
| CLK | CLK | GPIO17 |
| MISO | MISO | GPIO18 |

SD 卡 SPI 协议规定使用 Mode 0（CPOL=0、CPHA=0）。启动时不再执行多档速度扫描，
直接以固定 20 MHz 初始化并挂载 SD 卡；挂载失败时每 3 秒仍以 20 MHz 重试。

### 实机测试记录

2026-08-29 在测试板上验证：CX31993 枚举、描述符解析、静音和左右音量控制全部
通过，并打印 `CX31993 DRIVER LOAD PASS`。SDSPI 实测结果：

| 请求/实际频率 | 64 KiB 重复读速度 | 结果 |
| ---: | ---: | --- |
| 0.4 MHz | 46 KiB/s | PASS，兼容字节寻址 |
| 1 MHz | 112 KiB/s | PASS |
| 4 MHz | 389 KiB/s | PASS |
| 10 MHz | 765 KiB/s | PASS |
| 20 MHz | 1133 KiB/s | PASS，运行档位 |
| 40 MHz | — | High Speed 初始化返回 `ESP_ERR_INVALID_RESPONSE` |

GPIO15–18 在 20 MHz 下读取稳定。当前 1864 MiB 卡存在非标准行为：OCR/CSD 报告
SDHC 块寻址，但实际 CMD17/CMD24 参数仍按字节地址解释。Windows 已验证该卡的 MBR
分区从 LBA 4096 开始，FAT32 BPB 和 `55AA` 签名完整，`chkdsk` 无错误。

固件会先用标准 SDHC 寻址并严格验证 FAT BPB；若失败，再以 `LBA × 512` 字节寻址
重读。只有兼容读取获得有效 BPB 时才切换，并让 FatFs 后续读写沿用相同模式。该检测
不会格式化卡片。卡内可放置 `.mp3` 或 PCM `.wav`，程序会递归扫描并循环播放。

兼容固件实测打印 `SD ADDRESS COMPAT PASS`，各通过档位读取 FAT32 卷数据的校验和
均为 `d97a744b`。20 MHz 挂载后容量为 1858 MiB、空闲 1854 MiB，扫描到
`EGOIST - Euterpe.mp3`，并由 I2S 以 44.1 kHz、32-bit stereo 播放；CX31993 仅完成
驱动加载，USB Streaming 接口保持 IDLE。

## 串口控制

调试串口为 `115200 8N1`：

| 按键 | 功能 |
| --- | --- |
| `P` 或空格 | 播放/暂停 |
| `N` | 下一曲 |
| `B` | 上一曲 |
| `R` | 重播 |
| `+` / `-` | 音量增减 5% |
| `S` | 状态 |
| `L` | 曲目列表 |
| `H` 或 `?` | 帮助 |

## Wi-Fi 与 TCP OTA

Wi-Fi 凭据不保存在仓库中。执行 `idf.py menuconfig`，在 `Music Player` 菜单中设置
SSID 和密码；配置写入已被 Git 忽略的本地 `sdkconfig`。SSID 留空时禁用 Wi-Fi、
Web 控制和 TCP OTA。启用后，设备以 Station 模式连接并在 TCP `3333` 端口等待 OTA，
串口日志会打印 DHCP 分配的 IPv4 地址。

编译后执行：

```powershell
python tcp_ota.py <设备IP> build\esp32_s3_music_player.bin
```

成功时客户端显示 `OTA READY` 和 `OTA OK REBOOTING`，设备切换到另一个应用分区并
自动重启。此端口只更新应用程序，不能更新 Bootloader 或分区表。它没有 OTA 身份验证
或 TLS，仅应在可信、隔离的局域网使用，不能暴露到互联网。

## 编译

```powershell
idf.py build
```

完整烧录、OTA 限制和故障排查见 [docs/FLASHING.md](docs/FLASHING.md)。

## PCB 硬件图纸

`hardware/pcb.json` 为本项目的 PCB 源文件，使用 EasyEDA 编辑器格式（文件记录的
编辑器版本为 6.5.51），包含 ESP32-S3-WROOM-1-N16R8 主控板的器件、网络和 PCB
布线数据。可在 EasyEDA 标准版中通过“文件 → 打开 → EasyEDA 文件”导入并继续编辑。

该文件是可编辑设计源文件，不是可直接投产的 Gerber 包。生成 Gerber、BOM 和坐标文件
前，请结合 `main/board_pins.h` 和本文接线表复核以下内容：

- ESP32-S3、SD 卡、ST7789、I2S 和 USB 的引脚对应关系
- 电源网络、电压等级、去耦、地平面及 USB 差分线
- 封装方向、板框、安装孔、设计规则检查（DRC）和制造商工艺限制

仓库不包含历史导出的 Gerber，避免设计源文件更新后误用过期生产文件。

## 项目结构

```text
.
├── main/                 # 播放器、显示、存储、网络和音频输出源码
├── components/           # 内置 UAC1、UAC2 和 microFLAC 依赖
├── docs/FLASHING.md      # 完整烧录与 OTA 说明
├── hardware/pcb.json     # EasyEDA PCB 可编辑源文件
├── CMakeLists.txt        # ESP-IDF 工程入口
├── partitions.csv       # 16 MB 双 OTA 分区表
├── sdkconfig.defaults   # 可公开的默认构建配置
└── tcp_ota.py           # TCP OTA 上传客户端
```

## LVGL 9.6 实测记录与切歌问题分析（`lvgl` 分支）

在 ESP32-S3（512 KB 内部 SRAM + 8 MB PSRAM，ESP-IDF 6.1.1，LVGL 9.6.1，7 套 `.wsz`
转换 Winamp 皮肤 + 16×16 中日文字库，开启 Wi-Fi Web + USB Host UAC `easy-esp-uacx` +
FLAC/MP3 解码）同板实测中，记录到以下数据与切歌异常现象（日志来源：`teraterm.log`）。

### 1. 内存与帧率实测数据

| 运行阶段 | FPS | 内部 SRAM 剩余 | 内部最大连续块 | 历史最低内部 SRAM | PSRAM 剩余 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 启动初期（Wi-Fi 启动前） | 52.7 | 244.9 KB | 136.0 KB | 181.0 KB | 8063.6 KB |
| Wi-Fi + Web + USB DAC 待机（暂停） | 51.1–51.3 | 80.8 KB | 31.0 KB | 60.4 KB | 8012.5 KB |
| 播放 48 kHz / 24-bit FLAC + 频谱 | 14.5–31.7 | 23.3–34.3 KB | 7.5 KB | 11.4–18.1 KB | 7083.5 KB |
| 20 次连续换肤压测 | 5.7（压测期） | 30.7 KB | 7.5 KB | 17.0 KB | 7083.5 KB |
| 切歌至 44.1 kHz MP3 后 | 17.6–34.0 | 25.8–32.8 KB | 10.5 KB | 11.4 KB | 7844.8 KB |

- 单次换肤首帧耗时：约 `190.4 ~ 211.8 ms`（20 次连续换肤平均 `187.1 ms`）。
- 播放 FLAC 期间（独立解码任务在 Core 1，配合 768 KB PSRAM 环形缓冲），USB 音频统计为
  `errors=0 underruns=0`。

### 2. 切歌（FLAC → MP3）时出现的问题与根因分析

当播放从第 1 首 48 kHz FLAC 切换到第 6 首 44.1 kHz MP3（`EGOIST - Euterpe.mp3`）时，
USB DAC 成功切换至 44.1 kHz / 24-bit，但随后连续出现 **CPU 0 任务看门狗超时
（`task_wdt`）** 与 **USB 音频欠载飙升**：

```text
E (113384) task_wdt: Task watchdog got triggered. ... - IDLE0 (CPU 0)
E (113384) task_wdt: CPU 0: music_player | CPU 1: IDLE1
E (118384) task_wdt: CPU 0: tcpip        | CPU 1: IDLE1
E (123384) task_wdt: CPU 0: httpd        | CPU 1: IDLE1
I (131759) euacx: STATS errors=0 underruns=542 buffered=28296 inflight=4
E (136667) task_wdt: CPU 0: tcpip        | CPU 1: IDLE1
E (141667) task_wdt: CPU 0: music_player | CPU 1: IDLE1
```

**原因分析**：

1. **CPU 0 调度饥饿（双核负载严重不均）**：
   - 播放 FLAC 时，解码工作由独立子任务运行在 Core 1，并通过 768 KB PSRAM ring buffer
     与音频输出解耦，因此播放 FLAC 时 `underruns=0` 且无 `task_wdt`。
   - 切换到 MP3 后，MP3 软解直接在 `music_player` 任务内同步执行，而该任务运行在
     **CPU 0**，与 Wi-Fi 驱动（优先级 23）、`tcpip`（lwIP）、`httpd`（Web 轮询与控制）
     以及 `easy-esp-uacx` USB Host（`task_core = 0`）全部挤在 CPU 0 上抢占算力，同时
     **CPU 1 处于 `IDLE1` 空闲状态**。
   - 结果导致 `IDLE0` 超过 5 秒无法获得调度，连续触发 `task_wdt`，并导致 USB 等时音频
     喂数不及时，出现 **`underruns=542`**。
2. **内部 SRAM 碎片化与紧绷**：
   - 四重并发（FLAC/MP3 + USB Host UAC + Wi-Fi/Web + LVGL 9.6）下，内部 SRAM 剩余最低
     跌至 `11.4 KB`，最大连续块仅 `7.5 ~ 10.5 KB`。在更高并发或内存碎片化场景下，会
     导致 USB 音频流申请内部缓冲失败（`ESP_ERR_NO_MEM`）而回退 I2S。
