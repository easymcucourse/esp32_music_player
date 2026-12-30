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
├── main/                 # 播放器、ESP-GSP 显示、存储、网络和音频输出源码
├── components/           # 内置 easy-esp-uacx 和 microFLAC 依赖
├── scenes/               # ESP-GSP 场景 JSON 及 CJK 动态字体子集 (cjk12.ttf)
├── gsp_skins/            # 从 Winamp .wsz 转换的无损 QOI 皮肤包（复制到 SD 卡 /skin/）
├── tools/wsz_to_gsp.py   # Winamp .wsz 转 ESP-GSP QOI 皮肤脚本
├── docs/FLASHING.md      # 完整烧录与 OTA 说明
├── hardware/pcb.json     # EasyEDA PCB 可编辑源文件
├── CMakeLists.txt        # ESP-IDF 工程入口
├── partitions.csv        # 16 MB 双 4 MB OTA 分区表
├── sdkconfig.defaults    # 可公开的默认构建配置
└── tcp_ota.py            # TCP OTA 上传客户端
```

## ESP-GSP 界面与实测说明（`gsp` 分支）

本分支基于 **ESP-IDF 6.1.1**、`easy-esp-uacx` 与 **ESP-GSP 1.13.0**（`espressif/esp-gsp`）重构 ST7789 320×240 显示与 Web 控制界面：

### 1. Winamp 皮肤与 SD 卡加载

- 使用 `tools/wsz_to_gsp.py` 将 7 套 Winamp `.wsz` 皮肤（`d11amp059_theme`、`Ember`、`Vaporwave`、`VFD`、`YTMinamp-Classic`、`YTMinamp-Frutiger-Aero`、`YTMinamp-Green`）转换为无损 RGB24 QOI 皮肤包，输出在 `gsp_skins/<skin_name>/{player.qoi, pl.qoi, skin.txt}`。
- 将 `gsp_skins/` 下的皮肤目录复制到 SD 卡 `/sdcard/skin/` 后，开机自动扫描加载到 PSRAM，可通过 Web 控制页实时切换皮肤。

### 2. 中日文动态字体与界面布局

- `scenes/main.json` 定义主面板（275×116 `player_bg`、播放时间、曲目名、8 段动态竖条频谱 `spec0..spec7`、进度条 `pos_bar`）、播放列表（275×116 `pl_bg` + 3 行曲目 `pl_0..pl_2`）以及右侧 45×240 状态栏（运行状态、4 行 IP、USB/I2S DAC、音频格式）。
- 通过 `gsp_add_bundle(... DYNAMIC_FONT "scenes/assets/cjk12.ttf")` 启用 FreeType 动态字体，字库由 SIL OFL 的 `fusion-pixel-12px-proportional-zh_hans.ttf` 子集化生成（5,663 字形，覆盖常用中文、日文假名/汉字与 ASCII），固件分区表已扩展为双 4 MB OTA 分区（`ota_0` / `ota_1`）。

### 3. 内部 SRAM 优化与实测结果

启用 FreeType 动态字体后，ESP-GSP 默认的 32 KB 渲染任务栈、4 KB 解码任务栈及场景/文本缓存会占用内部 SRAM，导致 FLAC 解码与 USB Host 端点分配出现 `ESP_ERR_NO_MEM`。通过以下配置将非 DMA 内存迁入 8 MB Octal PSRAM：

- `CONFIG_ESP_GSP_SCENE_STORAGE_PSRAM=y`
- `CONFIG_ESP_GSP_TEXT_STORAGE_PSRAM=y`
- `CONFIG_ESP_GSP_RENDER_TASK_STACK_PSRAM=y`
- `CONFIG_ESP_GSP_DECODE_TASK_STACK_PSRAM=y`
- `CONFIG_ESP_GSP_IMAGE_CACHE_ENTRIES=8`
- `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024`
- 显示 DMA 绘制缓冲：`drawbuf.lines = 12`，`drawbuf.buffers = 2`

**实机串口实测（ESP32-S3-N16R8 + ST7789 + CX31993 USB DAC + 24-bit/48 kHz FLAC）**：

- 待机空闲内存：`int_free=66.4 KB`，`largest=31.0 KB`，`min=42.2 KB`，`psram_free=7584.1 KB`
- 播放 24-bit/48 kHz FLAC + USB DAC（`cx31993`，`errors=0 underruns=0`）+ ESP-GSP 渲染（`25.4 rendered fps`）：`int_free=24.6 KB`，`min=13.7 KB`，`psram_free=6683.4 KB`

## 皮肤、字体与商标版权说明

- **Winamp 商标**：Winamp 是 Llama Group（原 Nullsoft）的注册商标。官方及受版权保护的第三方 Winamp 皮肤（如 `base-2.91.wsz`）归原版权方所有，**本仓库不包含也不分发**此类文件。
- **`gsp_skins/` 内置皮肤包**：仓库 `gsp_skins/` 目录下的 7 套 QOI 皮肤（`d11amp059_theme`、`Ember`、`Vaporwave`、`VFD`、`YTMinamp-Classic`、`YTMinamp-Frutiger-Aero`、`YTMinamp-Green`）由社区开源 / CC0 1.0 公有领域皮肤（如 `YTMinamp-limusic` / Winamp Skin Museum）转换而来；如需商业再分发，请自行复核对应皮肤的原始许可条款。
- **皮肤转换工具**：`tools/wsz_to_gsp.py` 仅用于转换用户自行提供的 `.wsz` 皮肤文件，使用者需自行确保对所转换的第三方皮肤拥有合法使用权限。
- **中日文字库**：`scenes/assets/cjk12.ttf` 由开源像素字体 `fusion-pixel-12px-proportional-zh_hans.ttf`（Fusion Pixel Font）子集化生成，遵循 **SIL Open Font License 1.1（OFL-1.1）** 协议。


