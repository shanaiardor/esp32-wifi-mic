# ESP32-S3 Wi-Fi Microphone

基于 **微雪 Waveshare `ESP32-S3-Touch-LCD-3.49` (V2 / Rev1.1)** 打造的低延迟局域网无线麦克风，配套 **Rust + GPUI Kit (`gpui-component`)** 单文件 Windows 桌面端 **`WiFiMic.exe`**，通过 **VB-CABLE** 将无线音频注册为系统标准麦克风，供 `Win+H`、微信输入法、搜狗、豆包、Typeless 等语音输入法直接使用。

## 架构总览

```text
ESP32-S3-Touch-LCD-3.49 V2 (ES7210 双麦)
   │  16kHz / 16-bit / Mono PCM (20ms/包, ~32.8 KB/s)
   │  UDP 55100 (音频流 + 信标) / UDP 55101 (双向控制)
   ▼
WiFiMic.exe (Rust + GPUI Kit + cpal WASAPI)
   │  自动局域网发现 · 50ms 抖动缓冲 · 重采样
   ▼
VB-CABLE (CABLE Input → CABLE Output)
   │
   ▼
Windows 系统麦克风（语音输入法 / 会议软件直接调用）
```

## 核心特性

### 1. ESP32-S3 固件（`main/`）
- **ES7210 双麦低延迟采集**：`16kHz / 16-bit` I2S 输入（`MIC1 + MIC2`），一阶去直流滤波，关闭板载扬声器功放防止啸叫与底噪。
- **低抖动 Wi-Fi 推流**：锁定 `WIFI_PS_NONE` 与 `240MHz` 主频，零配置局域网广播发现与心跳重连。
- **暗色工作室触控 UI（`640×172` 横屏）**：
  - 实时显示 Wi-Fi / PC 配对状态、电量 / USB 状态。
  - **24 格分段感知曲线 VU 电平表**：针对桌面人声实测标定（`-48 ~ -32 dBFS` 大幅展开，安静底噪贴底收敛，极限峰值软拐点压缩），`80ms` 滚动阻尼 + `400ms` 峰值平滑 + `1Hz` `PKT` 刷新。
  - 支持触控切换 **常开 / PTT 按住说话**、**增益（`+18 / +24 / +30 / +36 dB`）**、**声道（混音 / 左麦 / 右麦）** 及一键静音。
  - **物理按键**：`BOOT` 键在常开模式下短按静音切换、PTT 模式下按住说话；`PWR` 短按息屏/唤醒（后台持续推流），长按关机。
- **扫码配网与调试**：未配置 Wi-Fi 时自动开启开放热点 `WiFiMic-XXXX`（`192.168.4.1`），屏幕展示二维码；配网后支持 `http://<设备IP>/screenshot.bmp` 抓取实时屏幕截图。

### 2. Windows 桌面端（`pc_app/` — GPUI Kit）
- 基于 **`gpui 0.3.0` + `gpui-component 1.0.0`（[gpui-kit.com](https://gpui-kit.com/)）+ `cpal 0.18.2`** 构建。
- **单文件便携运行**：无黑框控制台，拷贝 `WiFiMic.exe` 到桌面即可双击使用。
- 沉浸式暗色无边框 `TitleBar`、原生 `Tag` / `Button` / `Select` 下拉声卡选择 / `Switch` 开关与 Lucide SVG 图标。
- 与设备端**双向实时同步**：在电脑上切换静音、模式、增益、采集声道即时生效。
- 可选 **`PTT 自动触发 Win+H 语音输入`**：按下设备 PTT 或 `BOOT` 键时自动唤起/结束 Windows 系统语音听写。

### 3. 备用 Python 接收端（`pc_receiver/`）
- 提供轻量级 `wifi_mic_receiver.py` 脚本，支持系统托盘图标、命令行指定设备与 `--record` 本地 WAV 录音测试。

## 硬件要求

- **Waveshare `ESP32-S3-Touch-LCD-3.49` V2 (`Rev1.1`)**
  - ESP32-S3R8（16MB Flash + 8MB Octal PSRAM）
  - AXS15231B（172×640 IPS QSPI + I2C1 电容触控）
  - ES7210 双麦 ADC（I2C0 地址 `0x40` / 8-bit `0x80`）+ TCA9554PWR + QMI8658C + PCF85063A

> **注意**：本项目引脚配置严格对应 **V2 (`Rev1.1`)** 硬件版本（与 V1 的背光/复位引脚互换）。

## 编译与部署

### 1. 编译烧录 ESP32-S3 固件（ESP-IDF v5.x / v6.1+）
```bash
idf.py set-target esp32s3
idf.py build
idf.py -p COM5 flash
```
> 已验证环境：ESP-IDF `v6.1.1`。Windows 下若通过 EIM 安装，请先激活对应 PowerShell Profile。

### 2. 编译桌面端 `WiFiMic.exe`（Rust）
```bash
cd pc_app
cargo build --release
# 生成单文件: pc_app/target/release/WiFiMic.exe
```

### 3. 安装 VB-CABLE 虚拟麦克风（仅需一次）
1. 前往 [vb-audio.com/Cable](https://vb-audio.com/Cable/) 下载并解压 VB-CABLE。
2. 右键 **`VBCABLE_Setup_x64.exe` → 以管理员身份运行** → 点击 **Install Driver** → 重启电脑。
3. 在 Windows `设置 → 系统 → 声音` 中：
   - **输入（麦克风）**：选择 **`CABLE Output (VB-Audio Virtual Cable)`**
   - **输出（扬声器）**：确认切回你自己的物理耳机/音箱（VB-CABLE 安装后可能会被设为默认输出）
4. 双击 **`WiFiMic.exe`**，程序会自动发现局域网内的 ESP32 并选中 `CABLE Input`。

## 通信协议简介

| 方向 | 端口 | 格式 | 说明 |
| --- | --- | --- | --- |
| ESP32 → PC | UDP `55100` | 二进制 `WMIC` 头 (16B) + `int16` PCM (320 采样) | 20ms/包，`16kHz` 单声道音频流 |
| ESP32 → PC | UDP `55100` | JSON (`{"evt":"beacon\|ptt\|mute", ...}`) | 广播信标、PTT/静音事件 |
| PC → ESP32 | UDP `55101` | JSON (`{"cmd":"pair\|ping\|unpair\|set_mute\|set_mode\|set_gain\|set_mic", ...}`) | 配对、心跳、双向参数控制 |

## License

[MIT](LICENSE)
