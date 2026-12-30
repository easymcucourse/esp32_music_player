# ESP32-S3 SDSPI + I2S / USB UAC Lossless Music Player (ESP-GSP)

[中文说明 (Chinese README)](READMECN.md)

This project targets **ESP32-S3-WROOM-1-N16R8** (512 KB internal SRAM, 8 MB Octal PSRAM, 16 MB Flash). It recursively scans a FAT32 SD card for **MP3, PCM WAV, and lossless FLAC** files, software-decodes them to Q1.31 PCM, and plays audio over a **USB Host UAC1/UAC2 DAC** (such as Synaptics CX31993, Savitech SA9023/ES9318, CS43131, etc. via `easy-esp-uacx`) with automatic fallback to onboard **I2S** when no USB DAC is connected.

The `main` branch uses **ESP-IDF 6.1.1**, **`easy-esp-uacx`**, and **ESP-GSP 1.13.0** (`espressif/esp-gsp`) to render a **320×240 ST7789** Winamp-style UI with hot-swappable SD-card QOI skins, anti-aliased CJK dynamic fonts, live 8-band spectrum, and a Wi-Fi Web control interface. (An LVGL 9.6.1 reference implementation is preserved on the `lvgl` branch.)

## Features

- Recursive scanning and continuous playback of **MP3, PCM WAV, and 8–32 bit lossless FLAC**
- **ESP-GSP 1.13.0** 320×240 ST7789 UI with **7 Winamp `.wsz` skins** converted to lossless RGB24 QOI on SD card (`/sdcard/skin/`)
- **CJK + ASCII dynamic font** (FreeType subset of SIL OFL `fusion-pixel-12px-proportional-zh_hans.ttf`, 5,663 glyphs)
- Live **8-band vertical spectrum**, playback timer, progress bar, 3-row playlist, and right-side status panel (state, 4-line IP, USB/I2S DAC, audio format)
- **USB Host UAC1/UAC2** via `easy-esp-uacx` with hot-plug support and automatic **I2S** fallback
- UART0 keyboard controls, HTTP Web dashboard (track/volume/skin switching + memory telemetry), and LAN **TCP OTA**
- 16 MB Flash with dual **4 MB OTA partitions** (`ota_0` / `ota_1`) and 8 MB Octal PSRAM audio/UI buffering

## Requirements & Dependencies

- **ESP-IDF 6.1.1** (ESP-GSP requires ESP-IDF 6.0+)
- **ESP32-S3-WROOM-1-N16R8** (16 MB Flash, 8 MB Octal PSRAM)
- FAT32 SD card (copy `gsp_skins/*` to `/sdcard/skin/` for Winamp skins)
- Python 3 (for `tcp_ota.py` and `tools/wsz_to_gsp.py`)

Bundled / managed components:

| Path / Component | Description | License |
| --- | --- | --- |
| `components/easy-esp-uacx` | Unified ESP32 USB Host UAC1/UAC2 driver (CX31993, ES9318, CS43131, CS43198, ES9039, generic) | MIT |
| `components/esphome__micro-flac` | microFLAC 0.1.1 streaming FLAC decoder with Xtensa ASM optimization | Apache-2.0 |
| `espressif/esp-gsp` (`1.13.0`) | Espressif Graphics Scene Processor (ahead-of-time compiled UI) | Espressif Modified MIT |

## Quick Start

```powershell
idf.py set-target esp32s3
idf.py menuconfig
idf.py build
idf.py -p <PORT> -b 115200 flash monitor
```

Configure Wi-Fi under `Music Player` in `idf.py menuconfig` (stored in gitignored local `sdkconfig`). Leaving SSID empty runs the player offline without Web UI or TCP OTA. Copy audio files to the FAT32 SD card and copy `gsp_skins/<skin_name>` folders into `/sdcard/skin/`.

## ST7789 Display (SPI3)

Uses a 240×320 ST7789 panel in RGB565 landscape mode (**320×240** logical resolution) on **SPI3**, independent from the SD card on **SPI2**.

| ST7789 Signal | ESP32-S3 GPIO |
| --- | ---: |
| SCLK | GPIO42 |
| MOSI / SDA | GPIO41 |
| RST / RES | GPIO40 |
| DC / A0 | GPIO39 |
| CS | GPIO38 |

Backlight (`BL` / `LED` / `BLK`) is wired to 3.3V directly per module specification.

## Audio Output (I2S & USB Host UAC)

- **I2S**: Standard Philips I2S, 32-bit stereo, dynamic 8–96 kHz sample rate switching, MCLK = 256×fs. Internal pipeline uses Q1.31 PCM with per-mille volume scaling so 24/32-bit FLAC/WAV is never prematurely truncated to 16-bit.
- **FLAC**: Streaming `microFLAC` 0.1.1 with 64 KB input cache, 768 KB PSRAM PCM ring buffer, and ESP32-S3 Xtensa LPC assembly optimization.

| I2S Signal | ESP32-S3 GPIO | Notes |
| --- | ---: | --- |
| WS | GPIO9 | Word select (LRCK) |
| DIN | GPIO10 | Data out to DAC |
| BCK | GPIO11 | Bit clock |
| MC / MCLK | GPIO12 | Master clock (256fs) |
| SD | GPIO13 | Amp/DAC enable (active-high by default) |

- **USB Host (`easy-esp-uacx`)**: Native USB OTG pins **`D- = GPIO19`**, **`D+ = GPIO20`**. Automatically selects native sample rate and 24-bit/16-bit stereo without resampling when a supported USB DAC is attached, and falls back to I2S on disconnect.
  > **Hardware Note**: When using a USB-C Host receptacle, connect **56 kΩ pull-up resistors (Rp) to 5V on CC1 and CC2** so strict USB-C DACs (such as ES9318 / Savitech SA9023) detect the host and enumerate.

## SDSPI Wiring (SPI2)

| SD Signal | ESP32-S3 GPIO |
| --- | ---: |
| CS | GPIO15 |
| MOSI | GPIO16 |
| CLK | GPIO17 |
| MISO | GPIO18 |

Initializes in SPI Mode 0 at 20 MHz with automatic byte-addressing compatibility fallback for non-standard SD cards (`SD ADDRESS COMPAT PASS`).

## UART0 Controls (`115200 8N1`)

| Key | Action |
| --- | --- |
| `P` or `Space` | Play / Pause |
| `N` | Next track |
| `B` | Previous track |
| `R` | Restart current track |
| `+` / `-` | Volume ±5% |
| `S` | Print status |
| `L` | List tracks |
| `H` or `?` | Help |

## Wi-Fi & TCP OTA

When Wi-Fi is configured, the player serves the HTTP control UI on port `80` and listens for raw binary firmware uploads on TCP port `3333`:

```powershell
python tcp_ota.py <DEVICE_IP> build\esp32_s3_music_player.bin
```

> **Security Note**: TCP OTA has no authentication or TLS. Use only on a trusted, isolated LAN. See [docs/FLASHING.md](docs/FLASHING.md) for full flashing and troubleshooting instructions.

## ESP-GSP UI, Skins & Benchmark Notes

### 1. Winamp `.wsz` Skins on SD Card
- `tools/wsz_to_gsp.py` converts Winamp `.wsz` skins into lossless RGB24 QOI packages under `gsp_skins/<name>/{player.qoi, pl.qoi, skin.txt}` (7 skins total ~130 KB).
- On boot, skins in `/sdcard/skin/` are loaded into PSRAM (< 0.4 s) and hot-swapped via `gsp_main_*_set_image()` with zero UI rebuild and zero audio interruption.

### 2. Internal SRAM Optimization for FreeType + FLAC + USB Host
Enabling FreeType (`DYNAMIC_FONT`) causes ESP-GSP to allocate a 32 KB render task stack, 4 KB decode stack, and scene/text metadata in internal SRAM by default, which can exhaust internal SRAM (`ESP_ERR_NO_MEM`) under concurrent FLAC + USB Host + Wi-Fi load. Moving non-DMA allocations to Octal PSRAM solves this cleanly:

- `CONFIG_ESP_GSP_SCENE_STORAGE_PSRAM=y`
- `CONFIG_ESP_GSP_TEXT_STORAGE_PSRAM=y`
- `CONFIG_ESP_GSP_RENDER_TASK_STACK_PSRAM=y`
- `CONFIG_ESP_GSP_DECODE_TASK_STACK_PSRAM=y`
- `CONFIG_ESP_GSP_IMAGE_CACHE_ENTRIES=8`
- `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024`
- `drawbuf.lines = 12`, `drawbuf.buffers = 2`

### 3. Measured On-Device Telemetry (ESP32-S3-N16R8 + ST7789 + CX31993 + 24-bit/48 kHz FLAC)
- **Idle internal SRAM**: `66.4 KB` free (`largest = 31.0 KB`, `min = 42.2 KB`), PSRAM free `7584.1 KB`
- **Playing 24-bit/48 kHz FLAC over CX31993 USB DAC**: `25.4 rendered fps`, internal SRAM `24.6 KB` (`min = 13.7 KB`), PSRAM free `6683.4 KB`, **`errors=0, underruns=0`**

## PCB Hardware Design

`hardware/pcb.json` is an editable EasyEDA Standard (v6.5.51) PCB design file for the 4-layer ESP32-S3-WROOM-1-N16R8 carrier board. Always verify pinouts against `main/board_pins.h`, power rails, decoupling, USB differential routing, and DRC rules before generating Gerbers.

## Project Structure

```text
.
├── main/                 # Player, ESP-GSP display, storage, Web server, and audio output
├── components/           # Bundled easy-esp-uacx and microFLAC dependencies
├── scenes/               # ESP-GSP scene JSON and CJK dynamic font subset (cjk12.ttf)
├── gsp_skins/            # Lossless QOI skins converted from Winamp .wsz (copy to /sdcard/skin/)
├── tools/wsz_to_gsp.py   # Winamp .wsz to ESP-GSP QOI converter script
├── docs/FLASHING.md      # Detailed flashing and OTA guide
├── hardware/pcb.json     # Editable EasyEDA PCB source file
├── CMakeLists.txt        # ESP-IDF project entry point
├── partitions.csv        # 16 MB dual 4 MB OTA partition table
├── sdkconfig.defaults    # Public default build configuration
├── tcp_ota.py            # LAN TCP OTA uploader
├── README.md             # English documentation
└── READMECN.md           # Chinese documentation
```

## Skin, Font & Trademark Notice

- **Winamp Trademark**: Winamp is a trademark of Llama Group (formerly Nullsoft). Official and proprietary Winamp skins (such as `base-2.91.wsz`) are copyright of their respective owners and are **not** distributed in this repository.
- **Bundled `gsp_skins/`**: The 7 QOI skin packages in `gsp_skins/` (`d11amp059_theme`, `Ember`, `Vaporwave`, `VFD`, `YTMinamp-Classic`, `YTMinamp-Frutiger-Aero`, `YTMinamp-Green`) are converted from community open / public-domain (CC0 1.0) skins (e.g. `YTMinamp-limusic` / Winamp Skin Museum). Please verify individual skin license terms before commercial redistribution.
- **Converter Script**: `tools/wsz_to_gsp.py` is provided for converting user-supplied `.wsz` archives; users are responsible for respecting the copyright of any third-party skins they convert.
- **CJK Font Subset**: `scenes/assets/cjk12.ttf` is subsetted from `fusion-pixel-12px-proportional-zh_hans.ttf` (Fusion Pixel Font), licensed under the **SIL Open Font License 1.1 (OFL-1.1)**.

