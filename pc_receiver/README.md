# ESP32-S3 Wi-Fi 麦克风 PC 接收端

将 **ESP32-S3-Touch-LCD-3.49 V2** 通过 Wi-Fi 局域网传输的音频实时写入 **VB-CABLE 虚拟音频线**，让 Windows 系统将其识别为标准麦克风（`CABLE Output`），供 **Win+H、微信输入法、搜狗、豆包、Typeless** 等所有语音输入法直接调用。

## 安装步骤（仅需一次）

1. **安装 VB-CABLE 虚拟声卡（免费、微软签名，无需测试模式）**
   - 下载地址：https://vb-audio.com/Cable/
   - 解压 `.zip` 后，右键 **`VBCABLE_Setup_x64.exe` → 以管理员身份运行**
   - 点击 **Install Driver**，安装完成后重启电脑

2. **安装 Python 依赖**
   ```powershell
   python -m pip install sounddevice pystray pillow numpy
   ```

3. **启动接收端**
   - 双击 `start_receiver.bat`，或运行：
   ```powershell
   python wifi_mic_receiver.py --verbose
   ```
   - 系统托盘会出现麦克风图标：
     - **黄色**：等待设备连接
     - **绿色**：正在实时收音
     - **蓝色**：PTT 待机（未按下说话）
     - **红色**：已静音

4. **在 Windows 语音输入法 / 系统声音设置中选择麦克风**
   - `设置 → 系统 → 声音 → 输入` → 选择 **`CABLE Output (VB-Audio Virtual Cable)`**

## 常用命令行参数

| 参数 | 说明 |
| --- | --- |
| `--list-devices` | 列出本机所有音频输出设备 |
| `--device "CABLE"` | 手动指定输出设备编号或名称关键字 |
| `--ip 192.168.x.x` | 手动指定 ESP32 IP（默认自动局域网发现） |
| `--win-h` | 设备端按下/松开 PTT 时自动发送 `Win+H` 唤起语音输入 |
| `--record test.wav --record-sec 5` | 录制 5 秒音频到本地 WAV 文件用于测试音质 |
| `--no-tray --verbose` | 纯控制台模式并每 2 秒打印电平与丢包率 |
