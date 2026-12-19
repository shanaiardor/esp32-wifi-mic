#!/usr/bin/env python3
"""
ESP32-S3 Wi-Fi Microphone PC Receiver
Receives 16kHz / 16-bit / mono PCM over UDP from ESP32-S3-Touch-LCD-3.49 V2,
buffers against Wi-Fi jitter, and outputs into a virtual audio cable (VB-CABLE)
so Windows voice input methods (Win+H, WeChat Input, Sogou, Doubao, etc.)
can select "CABLE Output" as a normal microphone device.
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import queue
import socket
import struct
import sys
import threading
import time
import wave
from dataclasses import dataclass, field
from typing import Optional

import numpy as np

try:
    import sounddevice as sd
except ImportError:
    sd = None

try:
    import pystray
    from PIL import Image, ImageDraw
except ImportError:
    pystray = None

AUDIO_PORT = 55100
CTRL_PORT = 55101
MAGIC = b"WMIC"
SAMPLE_RATE = 16000
CHANNELS = 1
HEADER_FMT = "<4sBBBB IHH"  # magic(4), ver, flags, ch, sr_code, seq, samples, peak
HEADER_SIZE = struct.calcsize(HEADER_FMT)  # 16 bytes

FLAG_PTT_ACTIVE = 1 << 0
FLAG_MUTED = 1 << 1
FLAG_LIVE_STREAM = 1 << 2


def send_win_h_hotkey() -> None:
    """Send Win+H on Windows to toggle built-in Voice Typing."""
    if sys.platform != "win32":
        return
    try:
        user32 = ctypes.windll.user32
        VK_LWIN = 0x5B
        VK_H = 0x48
        KEYEVENTF_KEYUP = 0x0002
        user32.keybd_event(VK_LWIN, 0, 0, 0)
        user32.keybd_event(VK_H, 0, 0, 0)
        time.sleep(0.03)
        user32.keybd_event(VK_H, 0, KEYEVENTF_KEYUP, 0)
        user32.keybd_event(VK_LWIN, 0, KEYEVENTF_KEYUP, 0)
    except Exception as exc:
        print(f"[hotkey] failed: {exc}", flush=True)


def list_output_devices() -> list[tuple[int, str, float, int]]:
    if sd is None:
        raise RuntimeError("sounddevice is not installed (pip install sounddevice)")
    devices = sd.query_devices()
    out = []
    for idx, dev in enumerate(devices):
        if dev["max_output_channels"] > 0:
            out.append((idx, dev["name"], float(dev["default_samplerate"]), int(dev["max_output_channels"])))
    return out


def find_virtual_cable_device(preferred: Optional[str] = None) -> Optional[int]:
    outputs = list_output_devices()
    if preferred:
        # Match numeric index first
        if preferred.isdigit():
            idx = int(preferred)
            if any(d[0] == idx for d in outputs):
                return idx
        low = preferred.lower()
        for idx, name, _, _ in outputs:
            if low in name.lower():
                return idx
        return None

    # Auto-prefer VB-CABLE Input (avoid "16ch" unless no plain CABLE Input)
    candidates = [
        "cable input (vb-audio virtual cable)",
        "cable input",
        "vb-audio virtual cable",
        "voicemeeter input",
        "virtual audio cable",
    ]
    for pat in candidates:
        for idx, name, _, _ in outputs:
            if pat in name.lower():
                return idx
    return None


def get_local_broadcast_addresses() -> list[str]:
    addrs = {"255.255.255.255"}
    try:
        hostname = socket.gethostname()
        for info in socket.getaddrinfo(hostname, None, socket.AF_INET):
            ip = info[4][0]
            if not ip.startswith("127."):
                parts = ip.split(".")
                if len(parts) == 4:
                    addrs.add(f"{parts[0]}.{parts[1]}.{parts[2]}.255")
    except Exception:
        pass
    return sorted(addrs)


class RingJitterBuffer:
    """Thread-safe int16 PCM ring buffer with smooth underflow handling."""

    def __init__(self, max_samples: int = 16000, prebuffer_samples: int = 960):
        self.buf = np.zeros(max_samples, dtype=np.int16)
        self.max_samples = max_samples
        self.prebuffer = prebuffer_samples  # 60ms @ 16kHz
        self.rpos = 0
        self.wpos = 0
        self.count = 0
        self.primed = False
        self.lock = threading.Lock()
        self.underruns = 0
        self.overruns = 0

    def clear(self) -> None:
        with self.lock:
            self.rpos = 0
            self.wpos = 0
            self.count = 0
            self.primed = False

    def push(self, samples: np.ndarray) -> None:
        n = len(samples)
        if n == 0:
            return
        with self.lock:
            # If buffer gets too full (> 200ms latency), drop oldest samples
            target_cap = min(self.max_samples, int(SAMPLE_RATE * 0.20))
            if self.count + n > target_cap:
                drop = (self.count + n) - int(SAMPLE_RATE * 0.08)
                if drop > 0:
                    drop = min(drop, self.count)
                    self.rpos = (self.rpos + drop) % self.max_samples
                    self.count -= drop
                    self.overruns += 1
            first = min(n, self.max_samples - self.wpos)
            self.buf[self.wpos:self.wpos + first] = samples[:first]
            rem = n - first
            if rem > 0:
                self.buf[0:rem] = samples[first:first + rem]
            self.wpos = (self.wpos + n) % self.max_samples
            self.count += n
            if not self.primed and self.count >= self.prebuffer:
                self.primed = True

    def pop(self, n: int) -> np.ndarray:
        out = np.zeros(n, dtype=np.int16)
        with self.lock:
            if not self.primed:
                return out
            avail = min(n, self.count)
            first = min(avail, self.max_samples - self.rpos)
            if first > 0:
                out[:first] = self.buf[self.rpos:self.rpos + first]
            rem = avail - first
            if rem > 0:
                out[first:avail] = self.buf[0:rem]
            self.rpos = (self.rpos + avail) % self.max_samples
            self.count -= avail
            if avail < n:
                self.underruns += 1
                self.primed = False
        return out


@dataclass
class ReceiverState:
    paired_ip: Optional[str] = None
    device_name: str = "ESP32-WiFi-Mic"
    last_rx_time: float = 0.0
    last_beacon_time: float = 0.0
    last_seq: int = -1
    packets_rx: int = 0
    packets_lost: int = 0
    peak_level: int = 0
    battery_pct: int = -1
    usb_powered: bool = False
    ptt_active: bool = False
    dev_muted: bool = False
    local_muted: bool = False
    live_stream: bool = False
    auto_win_h: bool = False
    mode_str: str = "always"
    gain_db: int = 30
    mic_ch: str = "mix"
    output_device_name: str = "未选择"
    running: bool = True
    lock: threading.Lock = field(default_factory=threading.Lock)


class WiFiMicReceiver:
    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.state = ReceiverState(auto_win_h=args.win_h)
        self.jitter = RingJitterBuffer(max_samples=SAMPLE_RATE, prebuffer_samples=int(SAMPLE_RATE * args.latency_ms / 1000))
        self.wav_file: Optional[wave.Wave_write] = None
        self.wav_samples = 0
        self.wav_limit = int(args.record_sec * SAMPLE_RATE) if args.record_sec and args.record_sec > 0 else 0
        self.stop_event = threading.Event()
        self.audio_stream = None
        self.out_dev_idx: Optional[int] = None
        self.out_channels = 1
        self.out_sr = SAMPLE_RATE

        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 262144)
        self.sock.bind(("0.0.0.0", args.port))
        self.sock.settimeout(0.25)

        if args.ip:
            self.state.paired_ip = args.ip

        if args.record:
            self.wav_file = wave.open(args.record, "wb")
            self.wav_file.setnchannels(1)
            self.wav_file.setsampwidth(2)
            self.wav_file.setframerate(SAMPLE_RATE)
            print(f"[record] recording PCM to {args.record} (limit={args.record_sec}s)", flush=True)

        self.tray_icon = None

    def send_cmd(self, payload: dict, target_ip: Optional[str] = None) -> None:
        ip = target_ip or self.state.paired_ip
        if not ip:
            return
        data = json.dumps(payload, separators=(",", ":")).encode("utf-8")
        try:
            self.sock.sendto(data, (ip, CTRL_PORT))
        except OSError as exc:
            print(f"[ctrl] send to {ip}:{CTRL_PORT} failed: {exc}", flush=True)

    def broadcast_pair(self) -> None:
        msg = json.dumps({
            "cmd": "pair",
            "port": self.args.port,
            "host": socket.gethostname(),
        }, separators=(",", ":")).encode("utf-8")
        for addr in get_local_broadcast_addresses():
            try:
                self.sock.sendto(msg, (addr, CTRL_PORT))
            except OSError:
                pass

    def _open_audio_output(self) -> bool:
        if sd is None or self.args.no_audio:
            print("[audio] audio output disabled (headless/recording mode)", flush=True)
            return False
        idx = find_virtual_cable_device(self.args.device)
        if idx is None:
            print("\n[!] 未检测到 VB-CABLE 虚拟声卡设备 (CABLE Input)！", flush=True)
            print("    请前往 https://vb-audio.com/Cable/ 下载安装 VB-CABLE，", flush=True)
            print("    右键以管理员身份运行 VBCABLE_Setup_x64.exe，安装后重启电脑即可。", flush=True)
            print("    在安装前，程序仍可接收音频、显示电平，或使用 --record test.wav 测试录音。\n", flush=True)
            self.state.output_device_name = "未安装 VB-CABLE"
            return False

        dev_info = sd.query_devices(idx)
        name = dev_info["name"]
        # Prefer 16kHz if supported; fall back to device default rate with linear resampling
        out_sr = SAMPLE_RATE
        out_ch = min(2, int(dev_info["max_output_channels"]))
        try:
            sd.check_output_settings(device=idx, channels=out_ch, samplerate=SAMPLE_RATE, dtype="int16")
        except Exception:
            out_sr = int(dev_info["default_samplerate"])
            sd.check_output_settings(device=idx, channels=out_ch, samplerate=out_sr, dtype="int16")

        self.out_dev_idx = idx
        self.out_channels = out_ch
        self.out_sr = out_sr
        self.state.output_device_name = name

        blocksize = max(160, int(out_sr * 0.02))

        def callback(outdata, frames, time_info, status):
            if self.state.local_muted:
                outdata.fill(0)
                return
            if self.out_sr == SAMPLE_RATE:
                mono = self.jitter.pop(frames)
            else:
                # Simple fast linear resample from 16kHz -> out_sr
                need = max(1, int(round(frames * SAMPLE_RATE / self.out_sr)))
                src = self.jitter.pop(need).astype(np.float32)
                x_src = np.linspace(0.0, 1.0, len(src), endpoint=False)
                x_dst = np.linspace(0.0, 1.0, frames, endpoint=False)
                mono = np.interp(x_dst, x_src, src).astype(np.int16)
            if self.out_channels == 1:
                outdata[:, 0] = mono
            else:
                outdata[:, 0] = mono
                outdata[:, 1] = mono

        self.audio_stream = sd.OutputStream(
            device=idx,
            channels=out_ch,
            samplerate=out_sr,
            dtype="int16",
            blocksize=blocksize,
            callback=callback,
            latency="low",
        )
        self.audio_stream.start()
        print(f"[audio] outputting to [{idx}] {name} ({out_sr}Hz, {out_ch}ch)", flush=True)
        return True

    def _net_rx_loop(self) -> None:
        prev_ptt = False
        while not self.stop_event.is_set():
            try:
                data, addr = self.sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if not data:
                continue

            src_ip = addr[0]
            if data[0:1] == b"{":
                self._handle_json_event(data, src_ip)
                continue

            if len(data) < HEADER_SIZE or data[0:4] != MAGIC:
                continue

            magic, ver, flags, ch, sr_code, seq, sample_cnt, peak = struct.unpack_from(HEADER_FMT, data, 0)
            if ver != 1 or sample_cnt == 0:
                continue
            expected = HEADER_SIZE + sample_cnt * 2
            if len(data) < expected:
                continue

            now = time.monotonic()
            with self.state.lock:
                if self.state.paired_ip is None:
                    self.state.paired_ip = src_ip
                    self.send_cmd({"cmd": "pair", "port": self.args.port, "host": socket.gethostname()}, src_ip)
                    print(f"[net] auto-paired with {src_ip}", flush=True)
                elif self.state.paired_ip != src_ip:
                    # Only accept packets from paired IP unless timed out
                    if now - self.state.last_rx_time > 5.0:
                        self.state.paired_ip = src_ip
                    else:
                        continue

                if self.state.last_seq >= 0:
                    diff = (seq - self.state.last_seq) & 0xFFFFFFFF
                    if 1 < diff < 1000:
                        self.state.packets_lost += diff - 1
                self.state.last_seq = seq
                self.state.last_rx_time = now
                self.state.packets_rx += 1
                self.state.peak_level = peak
                self.state.ptt_active = bool(flags & FLAG_PTT_ACTIVE)
                self.state.dev_muted = bool(flags & FLAG_MUTED)
                self.state.live_stream = bool(flags & FLAG_LIVE_STREAM)
                is_ptt = self.state.ptt_active

            if is_ptt != prev_ptt:
                prev_ptt = is_ptt
                if self.state.auto_win_h:
                    threading.Thread(target=send_win_h_hotkey, daemon=True).start()

            pcm = np.frombuffer(data, dtype="<i2", count=sample_cnt, offset=HEADER_SIZE)
            if self.state.local_muted or self.state.dev_muted:
                pcm_out = np.zeros_like(pcm)
            else:
                pcm_out = pcm.copy()

            self.jitter.push(pcm_out)

            if self.wav_file is not None:
                self.wav_file.writeframes(pcm_out.tobytes())
                self.wav_samples += len(pcm_out)
                if self.wav_limit > 0 and self.wav_samples >= self.wav_limit:
                    print(f"[record] reached {self.wav_samples} samples, stopping.", flush=True)
                    self.stop_event.set()

    def _handle_json_event(self, raw: bytes, src_ip: str) -> None:
        try:
            evt = json.loads(raw.decode("utf-8", errors="ignore"))
        except json.JSONDecodeError:
            return
        et = evt.get("evt")
        if et == "beacon":
            with self.state.lock:
                self.state.device_name = str(evt.get("name", "ESP32-WiFi-Mic"))
                if "bat" in evt:
                    self.state.battery_pct = int(evt["bat"])
                if "usb" in evt:
                    self.state.usb_powered = bool(evt["usb"])
                if "mode" in evt:
                    self.state.mode_str = str(evt["mode"])
                if "gain" in evt:
                    self.state.gain_db = int(evt["gain"])
                if "mic" in evt:
                    self.state.mic_ch = str(evt["mic"])
                if "muted" in evt:
                    self.state.dev_muted = bool(evt["muted"])
                self.state.last_beacon_time = time.monotonic()
                if self.state.paired_ip is None or (time.monotonic() - self.state.last_rx_time > 5.0):
                    self.state.paired_ip = src_ip
                    need_pair = True
                else:
                    need_pair = (self.state.paired_ip == src_ip and time.monotonic() - self.state.last_rx_time > 2.5)
            if need_pair and (not self.args.ip or self.args.ip == src_ip):
                self.send_cmd({"cmd": "pair", "port": self.args.port, "host": socket.gethostname()}, src_ip)
                print(f"[net] beacon from {self.state.device_name} ({src_ip}), sending pair...", flush=True)
        elif et == "ptt":
            active = bool(evt.get("active", False))
            with self.state.lock:
                self.state.ptt_active = active
            print(f"[ptt] {'DOWN' if active else 'UP'}", flush=True)
            if self.state.auto_win_h:
                threading.Thread(target=send_win_h_hotkey, daemon=True).start()
        elif et == "mute":
            muted = bool(evt.get("muted", False))
            with self.state.lock:
                self.state.dev_muted = muted
            print(f"[mute] device muted={muted}", flush=True)

    def _heartbeat_loop(self) -> None:
        last_status = 0.0
        while not self.stop_event.is_set():
            now = time.monotonic()
            with self.state.lock:
                ip = self.state.paired_ip
                connected = ip is not None and (now - self.state.last_rx_time < 4.0)
                pkts = self.state.packets_rx
                lost = self.state.packets_lost
                peak = self.state.peak_level
                muted = self.state.dev_muted or self.state.local_muted
                live = self.state.live_stream
                bat = self.state.battery_pct
                usb = self.state.usb_powered
                mode = self.state.mode_str
                gain = self.state.gain_db
                mic = self.state.mic_ch

            if ip and not self.args.ip and not connected and (now - self.state.last_beacon_time > 6.0):
                self.broadcast_pair()
            elif ip:
                if connected:
                    self.send_cmd({"cmd": "ping"}, ip)
                else:
                    self.send_cmd({"cmd": "pair", "port": self.args.port, "host": socket.gethostname()}, ip)
            else:
                self.broadcast_pair()

            if self.tray_icon is not None:
                self._update_tray_icon(connected, muted, live)

            if self.args.verbose and (now - last_status >= 2.0):
                last_status = now
                bar_len = min(20, int(peak / 1600))
                bar = "#" * bar_len + "." * (20 - bar_len)
                pwr = "USB" if usb else (f"{bat}%" if bat >= 0 else "?")
                print(
                    f"[stat] ip={ip or '-'} conn={int(connected)} live={int(live)} mute={int(muted)} "
                    f"mode={mode} gain={gain}dB mic={mic} pkts={pkts} lost={lost} pwr={pwr} "
                    f"peak={peak:5d} [{bar}]",
                    flush=True,
                )

            self.stop_event.wait(1.0)

    def _make_tray_image(self, color: str):
        img = Image.new("RGBA", (64, 64), (0, 0, 0, 0))
        d = ImageDraw.Draw(img)
        d.ellipse((6, 6, 58, 58), fill=color)
        # Mic glyph
        d.rounded_rectangle((24, 15, 40, 38), radius=8, fill="white")
        d.arc((18, 22, 46, 46), start=0, end=180, fill="white", width=4)
        d.line((32, 46, 32, 52), fill="white", width=4)
        d.line((24, 52, 40, 52), fill="white", width=4)
        return img

    def _update_tray_icon(self, connected: bool, muted: bool, live: bool) -> None:
        if pystray is None or self.tray_icon is None:
            return
        if not connected:
            color = "#f59e0b"
            tip = "Wi-Fi Mic: 等待设备连接..."
        elif muted:
            color = "#ef4444"
            tip = f"Wi-Fi Mic: 已静音 ({self.state.paired_ip})"
        elif live:
            color = "#10b981"
            tip = f"Wi-Fi Mic: 正在收音 ({self.state.paired_ip})"
        else:
            color = "#3b82f6"
            tip = f"Wi-Fi Mic: 待机/PTT ({self.state.paired_ip})"
        self.tray_icon.title = tip
        if getattr(self, "_last_tray_color", None) != color:
            self._last_tray_color = color
            self.tray_icon.icon = self._make_tray_image(color)

    def _run_tray(self) -> None:
        def toggle_mute(icon, item):
            with self.state.lock:
                self.state.local_muted = not self.state.local_muted
                m = self.state.local_muted
            print(f"[tray] local_muted={m}", flush=True)

        def toggle_win_h(icon, item):
            with self.state.lock:
                self.state.auto_win_h = not self.state.auto_win_h
                v = self.state.auto_win_h
            print(f"[tray] auto Win+H={v}", flush=True)

        def do_quit(icon, item):
            self.stop_event.set()
            icon.stop()

        def status_text(item):
            ip = self.state.paired_ip or "未连接"
            return f"设备: {ip} -> {self.state.output_device_name}"

        menu = pystray.Menu(
            pystray.MenuItem(status_text, None, enabled=False),
            pystray.MenuItem("本地静音", toggle_mute, checked=lambda item: self.state.local_muted),
            pystray.MenuItem("PTT 自动触发 Win+H 语音输入", toggle_win_h, checked=lambda item: self.state.auto_win_h),
            pystray.Menu.SEPARATOR,
            pystray.MenuItem("退出", do_quit),
        )
        self.tray_icon = pystray.Icon("wifi_mic", self._make_tray_image("#f59e0b"), "Wi-Fi Mic", menu)
        self.tray_icon.run()

    def run(self) -> None:
        self._open_audio_output()
        rx_t = threading.Thread(target=self._net_rx_loop, daemon=True)
        hb_t = threading.Thread(target=self._heartbeat_loop, daemon=True)
        rx_t.start()
        hb_t.start()

        use_tray = (pystray is not None) and (not self.args.no_tray) and (self.wav_file is None)
        print(f"[wifi_mic] listening on UDP 0.0.0.0:{self.args.port} (ctrl {CTRL_PORT})", flush=True)
        try:
            if use_tray:
                self._run_tray()
            else:
                while not self.stop_event.is_set():
                    time.sleep(0.2)
        except KeyboardInterrupt:
            pass
        finally:
            self.stop_event.set()
            if self.state.paired_ip:
                self.send_cmd({"cmd": "unpair"}, self.state.paired_ip)
            if self.audio_stream is not None:
                try:
                    self.audio_stream.stop()
                    self.audio_stream.close()
                except Exception:
                    pass
            if self.wav_file is not None:
                self.wav_file.close()
                print(f"[record] saved {self.wav_samples} samples ({self.wav_samples / SAMPLE_RATE:.2f}s)", flush=True)
            self.sock.close()


def main() -> int:
    parser = argparse.ArgumentParser(description="ESP32-S3 Wi-Fi Microphone PC Receiver")
    parser.add_argument("--list-devices", action="store_true", help="List available output audio devices")
    parser.add_argument("--device", type=str, default=None, help="Output device index or substring (default: auto VB-CABLE)")
    parser.add_argument("--ip", type=str, default=None, help="Force specific ESP32 IP instead of auto-discovery")
    parser.add_argument("--port", type=int, default=AUDIO_PORT, help=f"UDP listen port (default {AUDIO_PORT})")
    parser.add_argument("--latency-ms", type=int, default=50, help="Jitter buffer prebuffer in ms (default 50)")
    parser.add_argument("--win-h", action="store_true", help="Send Win+H hotkey when ESP32 PTT changes")
    parser.add_argument("--record", type=str, default=None, help="Also save received audio to WAV file")
    parser.add_argument("--record-sec", type=float, default=0.0, help="Stop automatically after N seconds of recording")
    parser.add_argument("--no-audio", action="store_true", help="Disable audio playback output")
    parser.add_argument("--no-tray", action="store_true", help="Run in console without system tray icon")
    parser.add_argument("--verbose", action="store_true", help="Print live stats every 2s")
    args = parser.parse_args()

    if args.list_devices:
        for idx, name, sr, ch in list_output_devices():
            print(f"[{idx:2d}] {name} (default {sr:.0f}Hz, {ch}ch)")
        return 0

    receiver = WiFiMicReceiver(args)
    receiver.run()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
