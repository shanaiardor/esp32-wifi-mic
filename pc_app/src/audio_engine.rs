use cpal::traits::{DeviceTrait, HostTrait, StreamTrait};
use cpal::{SampleFormat, Stream, StreamConfig};
use parking_lot::Mutex;
use serde_json::{Value, json};
use std::collections::VecDeque;
use std::net::{IpAddr, Ipv4Addr, SocketAddr, UdpSocket};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

pub const AUDIO_PORT: u16 = 55100;
pub const CTRL_PORT: u16 = 55101;
pub const SRC_SAMPLE_RATE: u32 = 16_000;
pub const VU_BARS: usize = 28;
const PKT_MAGIC: &[u8; 4] = b"WMIC";
const PKT_HEADER_SIZE: usize = 16;

const FLAG_PTT_ACTIVE: u8 = 1 << 0;
const FLAG_MUTED: u8 = 1 << 1;
const FLAG_LIVE_STREAM: u8 = 1 << 2;

#[derive(Clone, Debug)]
pub struct AudioOutputOption {
    pub name: String,
    #[allow(dead_code)]
    pub is_virtual_cable: bool,
}

#[derive(Clone, Debug)]
pub struct MicSnapshot {
    pub connected: bool,
    pub paired_ip: Option<String>,
    #[allow(dead_code)]
    pub device_name: String,
    #[allow(dead_code)]
    pub live_stream: bool,
    pub dev_muted: bool,
    pub local_muted: bool,
    pub ptt_active: bool,
    pub mode: String,   // "always" | "ptt"
    pub gain_db: u8,    // 18 | 24 | 30 | 36
    pub mic_ch: String, // "mix" | "l" | "r"
    pub battery_pct: i32,
    pub usb_powered: bool,
    pub packets_rx: u64,
    pub packets_lost: u64,
    pub peak_display: u16, // smoothed/throttled every 400ms
    pub vu_bars: [f32; VU_BARS],
    pub output_name: String,
    #[allow(dead_code)]
    pub output_ok: bool,
    pub output_is_vbcable: bool,
    pub output_error: Option<String>,
    pub output_devices: Vec<AudioOutputOption>,
    pub auto_win_h: bool,
}

impl Default for MicSnapshot {
    fn default() -> Self {
        Self {
            connected: false,
            paired_ip: None,
            device_name: "ESP32-WiFi-Mic".to_string(),
            live_stream: false,
            dev_muted: false,
            local_muted: false,
            ptt_active: false,
            mode: "always".to_string(),
            gain_db: 30,
            mic_ch: "mix".to_string(),
            battery_pct: -1,
            usb_powered: false,
            packets_rx: 0,
            packets_lost: 0,
            peak_display: 0,
            vu_bars: [0.0; VU_BARS],
            output_name: "检测中...".to_string(),
            output_ok: false,
            output_is_vbcable: false,
            output_error: None,
            output_devices: Vec::new(),
            auto_win_h: false,
        }
    }
}

struct JitterBuffer {
    buf: VecDeque<i16>,
    prebuffer: usize,
    max_cap: usize,
    primed: bool,
}

impl JitterBuffer {
    fn new(prebuffer_ms: usize) -> Self {
        Self {
            buf: VecDeque::with_capacity(SRC_SAMPLE_RATE as usize),
            prebuffer: (SRC_SAMPLE_RATE as usize * prebuffer_ms) / 1000,
            max_cap: (SRC_SAMPLE_RATE as usize * 200) / 1000,
            primed: false,
        }
    }

    fn push(&mut self, samples: &[i16]) {
        if self.buf.len() + samples.len() > self.max_cap {
            let keep = (SRC_SAMPLE_RATE as usize * 80) / 1000;
            while self.buf.len() > keep {
                self.buf.pop_front();
            }
        }
        self.buf.extend(samples.iter().copied());
        if !self.primed && self.buf.len() >= self.prebuffer {
            self.primed = true;
        }
    }

    fn pop_into(&mut self, out: &mut Vec<i16>, n: usize) {
        out.clear();
        out.reserve(n);
        if !self.primed {
            out.resize(n, 0);
            return;
        }
        let avail = self.buf.len().min(n);
        for _ in 0..avail {
            out.push(self.buf.pop_front().unwrap_or(0));
        }
        if avail < n {
            out.resize(n, 0);
            self.primed = false;
        }
    }
}

struct SharedState {
    paired_ip: Option<Ipv4Addr>,
    device_name: String,
    last_rx: Option<Instant>,
    last_beacon: Option<Instant>,
    last_seq: Option<u32>,
    packets_rx: u64,
    packets_lost: u64,
    raw_peak_window: u16,
    last_peak_refresh: Instant,
    peak_display: u16,
    last_stat_refresh: Instant,
    packets_rx_display: u64,
    packets_lost_display: u64,
    vu_bars: [f32; VU_BARS],
    vu_idx: usize,
    vu_smooth: f32,
    vu_accum: f32,
    vu_accum_cnt: u8,
    live_stream: bool,
    dev_muted: bool,
    local_muted: bool,
    ptt_active: bool,
    mode: String,
    gain_db: u8,
    mic_ch: String,
    battery_pct: i32,
    usb_powered: bool,
    auto_win_h: bool,
    output_name: String,
    output_ok: bool,
    output_is_vbcable: bool,
    output_error: Option<String>,
    output_devices: Vec<AudioOutputOption>,
}

impl Default for SharedState {
    fn default() -> Self {
        Self {
            paired_ip: None,
            device_name: "ESP32-WiFi-Mic".to_string(),
            last_rx: None,
            last_beacon: None,
            last_seq: None,
            packets_rx: 0,
            packets_lost: 0,
            raw_peak_window: 0,
            last_peak_refresh: Instant::now(),
            peak_display: 0,
            last_stat_refresh: Instant::now(),
            packets_rx_display: 0,
            packets_lost_display: 0,
            vu_bars: [0.0; VU_BARS],
            vu_idx: 0,
            vu_smooth: 0.0,
            vu_accum: 0.0,
            vu_accum_cnt: 0,
            live_stream: false,
            dev_muted: false,
            local_muted: false,
            ptt_active: false,
            mode: "always".to_string(),
            gain_db: 30,
            mic_ch: "mix".to_string(),
            battery_pct: -1,
            usb_powered: false,
            auto_win_h: false,
            output_name: "检测中...".to_string(),
            output_ok: false,
            output_is_vbcable: false,
            output_error: None,
            output_devices: Vec::new(),
        }
    }
}

pub struct MicEngine {
    state: Arc<Mutex<SharedState>>,
    jitter: Arc<Mutex<JitterBuffer>>,
    running: Arc<AtomicBool>,
    tx_sock: UdpSocket,
    stream: Option<Stream>,
    _rx_thread: Option<JoinHandle<()>>,
    _hb_thread: Option<JoinHandle<()>>,
    selected_output_name: Option<String>,
}

impl MicEngine {
    pub fn start() -> Self {
        let state = Arc::new(Mutex::new(SharedState::default()));
        let jitter = Arc::new(Mutex::new(JitterBuffer::new(50)));
        let running = Arc::new(AtomicBool::new(true));

        let rx_sock = UdpSocket::bind(("0.0.0.0", AUDIO_PORT))
            .or_else(|_| UdpSocket::bind(("0.0.0.0", 0)))
            .expect("failed to bind UDP audio socket");
        let _ = rx_sock.set_broadcast(true);
        let _ = rx_sock.set_read_timeout(Some(Duration::from_millis(200)));
        let tx_sock = rx_sock.try_clone().expect("failed to clone UDP socket");

        let mut engine = Self {
            state: Arc::clone(&state),
            jitter: Arc::clone(&jitter),
            running: Arc::clone(&running),
            tx_sock,
            stream: None,
            _rx_thread: None,
            _hb_thread: None,
            selected_output_name: None,
        };

        engine.refresh_output_devices(None);

        // RX Thread
        let rx_state = Arc::clone(&state);
        let rx_jitter = Arc::clone(&jitter);
        let rx_running = Arc::clone(&running);
        let rx_tx = engine.tx_sock.try_clone().expect("clone tx");
        let rx_handle = thread::spawn(move || {
            let mut buf = [0u8; 4096];
            let mut prev_ptt = false;
            while rx_running.load(Ordering::Relaxed) {
                let (n, src) = match rx_sock.recv_from(&mut buf) {
                    Ok(v) => v,
                    Err(_) => continue,
                };
                if n == 0 {
                    continue;
                }
                let src_ip = match src.ip() {
                    IpAddr::V4(ip) => ip,
                    _ => continue,
                };

                if buf[0] == b'{' {
                    handle_json_event(&buf[..n], src_ip, &rx_state, &rx_tx);
                    continue;
                }

                if n < PKT_HEADER_SIZE || &buf[0..4] != PKT_MAGIC {
                    continue;
                }
                let ver = buf[4];
                let flags = buf[5];
                let seq = u32::from_le_bytes([buf[8], buf[9], buf[10], buf[11]]);
                let sample_cnt = u16::from_le_bytes([buf[12], buf[13]]) as usize;
                let peak = u16::from_le_bytes([buf[14], buf[15]]);
                if ver != 1 || sample_cnt == 0 || n < PKT_HEADER_SIZE + sample_cnt * 2 {
                    continue;
                }

                let mut samples = Vec::with_capacity(sample_cnt);
                let mut sum_sq: u64 = 0;
                for i in 0..sample_cnt {
                    let off = PKT_HEADER_SIZE + i * 2;
                    let s = i16::from_le_bytes([buf[off], buf[off + 1]]);
                    samples.push(s);
                    let si = s as i32;
                    sum_sq += (si * si) as u64;
                }
                let rms = ((sum_sq as f64) / (sample_cnt as f64)).sqrt();
                let vu = rms_to_vu(rms);

                let now = Instant::now();
                let mut trigger_win_h = false;
                let (local_muted, dev_muted) = {
                    let mut st = rx_state.lock();
                    if st.paired_ip.is_none() {
                        st.paired_ip = Some(src_ip);
                        send_pair_cmd(&rx_tx, src_ip);
                    } else if st.paired_ip != Some(src_ip) {
                        let stale = st
                            .last_rx
                            .map(|t| now.duration_since(t) > Duration::from_secs(5))
                            .unwrap_or(true);
                        if stale {
                            st.paired_ip = Some(src_ip);
                        } else {
                            continue;
                        }
                    }

                    if let Some(last_seq) = st.last_seq {
                        let diff = seq.wrapping_sub(last_seq);
                        if diff > 1 && diff < 1000 {
                            st.packets_lost += (diff - 1) as u64;
                        }
                    }
                    st.last_seq = Some(seq);
                    st.last_rx = Some(now);
                    st.packets_rx += 1;
                    st.ptt_active = (flags & FLAG_PTT_ACTIVE) != 0;
                    st.dev_muted = (flags & FLAG_MUTED) != 0;
                    st.live_stream = (flags & FLAG_LIVE_STREAM) != 0;

                    if peak > st.raw_peak_window {
                        st.raw_peak_window = peak;
                    }
                    if now.duration_since(st.last_peak_refresh) >= Duration::from_millis(400) {
                        st.last_peak_refresh = now;
                        let w = st.raw_peak_window;
                        st.peak_display = if w >= st.peak_display {
                            w
                        } else {
                            ((st.peak_display as u32 * 3 + w as u32) / 4) as u16
                        };
                        st.raw_peak_window = peak;
                    }

                    if now.duration_since(st.last_stat_refresh) >= Duration::from_secs(1) {
                        st.last_stat_refresh = now;
                        st.packets_rx_display = st.packets_rx;
                        st.packets_lost_display = st.packets_lost;
                    }

                    // Fast-enough attack / smooth release ballistics, push 1 bar every 80ms (4 frames)
                    if vu > st.vu_smooth {
                        st.vu_smooth = st.vu_smooth * 0.30 + vu * 0.70;
                    } else {
                        st.vu_smooth = st.vu_smooth * 0.75 + vu * 0.25;
                    }
                    st.vu_accum += st.vu_smooth;
                    st.vu_accum_cnt += 1;
                    if st.vu_accum_cnt >= 4 {
                        let avg = (st.vu_accum / st.vu_accum_cnt as f32).clamp(0.0, 1.0);
                        let idx = st.vu_idx;
                        st.vu_bars[idx] = avg;
                        st.vu_idx = (idx + 1) % VU_BARS;
                        st.vu_accum = 0.0;
                        st.vu_accum_cnt = 0;
                    }

                    if st.ptt_active != prev_ptt {
                        prev_ptt = st.ptt_active;
                        if st.auto_win_h {
                            trigger_win_h = true;
                        }
                    }
                    (st.local_muted, st.dev_muted)
                };

                if trigger_win_h {
                    send_win_h_hotkey();
                }

                if local_muted || dev_muted {
                    let zeros = vec![0i16; sample_cnt];
                    rx_jitter.lock().push(&zeros);
                } else {
                    rx_jitter.lock().push(&samples);
                }
            }
        });

        // Heartbeat / discovery thread
        let hb_state = Arc::clone(&state);
        let hb_running = Arc::clone(&running);
        let hb_tx = engine.tx_sock.try_clone().expect("clone hb tx");
        let hb_handle = thread::spawn(move || {
            while hb_running.load(Ordering::Relaxed) {
                let (ip, connected, beacon_stale) = {
                    let st = hb_state.lock();
                    let conn = st
                        .last_rx
                        .map(|t| t.elapsed() < Duration::from_secs(4))
                        .unwrap_or(false);
                    let bstale = st
                        .last_beacon
                        .map(|t| t.elapsed() > Duration::from_secs(6))
                        .unwrap_or(true);
                    (st.paired_ip, conn, bstale)
                };

                match ip {
                    Some(addr) if connected => send_json_cmd(&hb_tx, addr, &json!({"cmd": "ping"})),
                    Some(addr) if !beacon_stale => send_pair_cmd(&hb_tx, addr),
                    _ => broadcast_pair_cmd(&hb_tx),
                }
                thread::sleep(Duration::from_secs(1));
            }
        });

        engine._rx_thread = Some(rx_handle);
        engine._hb_thread = Some(hb_handle);
        engine
    }

    pub fn snapshot(&self) -> MicSnapshot {
        let st = self.state.lock();
        let connected = st
            .paired_ip
            .is_some()
            && st
                .last_rx
                .map(|t| t.elapsed() < Duration::from_secs(4))
                .unwrap_or(false);
        let mut ordered = [0.0f32; VU_BARS];
        for i in 0..VU_BARS {
            ordered[i] = st.vu_bars[(st.vu_idx + i) % VU_BARS];
        }
        MicSnapshot {
            connected,
            paired_ip: st.paired_ip.map(|ip| ip.to_string()),
            device_name: st.device_name.clone(),
            live_stream: st.live_stream && !st.local_muted,
            dev_muted: st.dev_muted,
            local_muted: st.local_muted,
            ptt_active: st.ptt_active,
            mode: st.mode.clone(),
            gain_db: st.gain_db,
            mic_ch: st.mic_ch.clone(),
            battery_pct: st.battery_pct,
            usb_powered: st.usb_powered,
            packets_rx: st.packets_rx_display,
            packets_lost: st.packets_lost_display,
            peak_display: if connected { st.peak_display } else { 0 },
            vu_bars: ordered,
            output_name: st.output_name.clone(),
            output_ok: st.output_ok,
            output_is_vbcable: st.output_is_vbcable,
            output_error: st.output_error.clone(),
            output_devices: st.output_devices.clone(),
            auto_win_h: st.auto_win_h,
        }
    }

    pub fn toggle_mute(&self) {
        let (ip, next_muted) = {
            let mut st = self.state.lock();
            let next = !(st.dev_muted || st.local_muted);
            st.local_muted = next;
            st.dev_muted = next;
            (st.paired_ip, next)
        };
        if let Some(addr) = ip {
            send_json_cmd(&self.tx_sock, addr, &json!({"cmd": "set_mute", "muted": next_muted}));
        }
    }

    pub fn set_mode(&self, mode: &str) {
        let ip = {
            let mut st = self.state.lock();
            st.mode = mode.to_string();
            st.paired_ip
        };
        if let Some(addr) = ip {
            send_json_cmd(&self.tx_sock, addr, &json!({"cmd": "set_mode", "mode": mode}));
        }
    }

    pub fn set_gain(&self, db: u8) {
        let ip = {
            let mut st = self.state.lock();
            st.gain_db = db;
            st.paired_ip
        };
        if let Some(addr) = ip {
            send_json_cmd(&self.tx_sock, addr, &json!({"cmd": "set_gain", "db": db}));
        }
    }

    pub fn set_channel(&self, ch: &str) {
        let ip = {
            let mut st = self.state.lock();
            st.mic_ch = ch.to_string();
            st.paired_ip
        };
        if let Some(addr) = ip {
            send_json_cmd(&self.tx_sock, addr, &json!({"cmd": "set_mic", "ch": ch}));
        }
    }

    pub fn select_output_device(&mut self, name: &str) {
        self.refresh_output_devices(Some(name));
    }

    #[allow(dead_code)]
    pub fn toggle_mode(&self) {
        let (ip, next) = {
            let mut st = self.state.lock();
            let next = if st.mode == "ptt" { "always" } else { "ptt" };
            st.mode = next.to_string();
            (st.paired_ip, next)
        };
        if let Some(addr) = ip {
            send_json_cmd(&self.tx_sock, addr, &json!({"cmd": "set_mode", "mode": next}));
        }
    }

    #[allow(dead_code)]
    pub fn cycle_gain(&self) {
        let (ip, next_db) = {
            let mut st = self.state.lock();
            let next = match st.gain_db {
                0..=23 => 24,
                24..=29 => 30,
                30..=35 => 36,
                _ => 18,
            };
            st.gain_db = next;
            (st.paired_ip, next)
        };
        if let Some(addr) = ip {
            send_json_cmd(&self.tx_sock, addr, &json!({"cmd": "set_gain", "db": next_db}));
        }
    }

    #[allow(dead_code)]
    pub fn cycle_channel(&self) {
        let (ip, next_ch) = {
            let mut st = self.state.lock();
            let next = match st.mic_ch.as_str() {
                "mix" => "l",
                "l" => "r",
                _ => "mix",
            };
            st.mic_ch = next.to_string();
            (st.paired_ip, next)
        };
        if let Some(addr) = ip {
            send_json_cmd(&self.tx_sock, addr, &json!({"cmd": "set_mic", "ch": next_ch}));
        }
    }

    pub fn toggle_auto_win_h(&self) {
        let mut st = self.state.lock();
        st.auto_win_h = !st.auto_win_h;
    }

    #[allow(dead_code)]
    pub fn cycle_output_device(&mut self) {
        let list = { self.state.lock().output_devices.clone() };
        if list.is_empty() {
            self.refresh_output_devices(None);
            return;
        }
        let cur_idx = self
            .selected_output_name
            .as_ref()
            .and_then(|n| list.iter().position(|d| &d.name == n))
            .unwrap_or(0);
        let next = list[(cur_idx + 1) % list.len()].name.clone();
        self.refresh_output_devices(Some(&next));
    }

    pub fn refresh_output_devices(&mut self, preferred: Option<&str>) {
        // Drop previous stream cleanly before reopening
        self.stream = None;

        let host = cpal::default_host();
        let devices = match host.output_devices() {
            Ok(iter) => iter.collect::<Vec<_>>(),
            Err(e) => {
                let mut st = self.state.lock();
                st.output_ok = false;
                st.output_name = "无输出设备".to_string();
                st.output_error = Some(e.to_string());
                return;
            }
        };

        let mut options = Vec::new();
        let mut named_devices = Vec::new();
        for dev in devices {
            let name = dev
                .description()
                .map(|d| d.name().to_string())
                .unwrap_or_else(|_| "Unknown".to_string());
            let low = name.to_lowercase();
            let is_vc = low.contains("cable input")
                || low.contains("vb-audio virtual cable")
                || low.contains("voicemeeter input");
            options.push(AudioOutputOption {
                name: name.clone(),
                is_virtual_cable: is_vc,
            });
            named_devices.push((name, is_vc, dev));
        }

        // Choose requested device or auto-prefer plain "CABLE Input (VB-Audio Virtual Cable)"
        let chosen = if let Some(pref) = preferred {
            named_devices.iter().position(|(n, _, _)| n == pref)
        } else {
            named_devices
                .iter()
                .position(|(n, _, _)| n.to_lowercase().contains("cable input (vb-audio virtual cable)"))
                .or_else(|| {
                    named_devices
                        .iter()
                        .position(|(n, _, _)| n.to_lowercase().contains("cable input"))
                })
                .or_else(|| named_devices.iter().position(|(_, is_vc, _)| *is_vc))
        };

        let Some(idx) = chosen else {
            let mut st = self.state.lock();
            st.output_devices = options;
            st.output_ok = false;
            st.output_is_vbcable = false;
            st.output_name = "未安装 VB-CABLE".to_string();
            st.output_error = Some("请从 vb-audio.com/Cable 安装虚拟麦克风驱动".to_string());
            return;
        };

        let (name, is_vc, dev) = named_devices.remove(idx);
        let default_cfg = match dev.default_output_config() {
            Ok(c) => c,
            Err(e) => {
                let mut st = self.state.lock();
                st.output_devices = options;
                st.output_ok = false;
                st.output_name = name;
                st.output_error = Some(e.to_string());
                return;
            }
        };

        let channels = default_cfg.channels().clamp(1, 2);
        let sample_rate = default_cfg.sample_rate();
        let sample_fmt = default_cfg.sample_format();
        let cfg = StreamConfig {
            channels,
            sample_rate,
            buffer_size: cpal::BufferSize::Default,
        };

        let jitter = Arc::clone(&self.jitter);
        let state_cb = Arc::clone(&self.state);
        let err_fn = |err| {
            let _ = err;
        };

        let build_res = match sample_fmt {
            SampleFormat::F32 => {
                let mut tmp = Vec::new();
                dev.build_output_stream(
                    cfg,
                    move |data: &mut [f32], _| {
                        let muted = state_cb.lock().local_muted;
                        let frames = data.len() / channels as usize;
                        if muted || frames == 0 {
                            data.fill(0.0);
                            return;
                        }
                        fill_resampled(&jitter, &mut tmp, frames, sample_rate);
                        for (f, &s) in tmp.iter().enumerate() {
                            let val = (s as f32) / 32768.0;
                            for c in 0..channels as usize {
                                data[f * channels as usize + c] = val;
                            }
                        }
                    },
                    err_fn,
                    None,
                )
            }
            SampleFormat::I16 => {
                let mut tmp = Vec::new();
                dev.build_output_stream(
                    cfg,
                    move |data: &mut [i16], _| {
                        let muted = state_cb.lock().local_muted;
                        let frames = data.len() / channels as usize;
                        if muted || frames == 0 {
                            data.fill(0);
                            return;
                        }
                        fill_resampled(&jitter, &mut tmp, frames, sample_rate);
                        for (f, &s) in tmp.iter().enumerate() {
                            for c in 0..channels as usize {
                                data[f * channels as usize + c] = s;
                            }
                        }
                    },
                    err_fn,
                    None,
                )
            }
            _ => Err(cpal::Error::with_message(
                cpal::ErrorKind::UnsupportedConfig,
                "unsupported sample format",
            )),
        };

        match build_res {
            Ok(stream) => {
                if let Err(e) = stream.play() {
                    let mut st = self.state.lock();
                    st.output_devices = options;
                    st.output_ok = false;
                    st.output_name = name;
                    st.output_error = Some(e.to_string());
                    return;
                }
                self.selected_output_name = Some(name.clone());
                self.stream = Some(stream);
                let mut st = self.state.lock();
                st.output_devices = options;
                st.output_ok = true;
                st.output_is_vbcable = is_vc;
                st.output_name = name;
                st.output_error = None;
            }
            Err(e) => {
                let mut st = self.state.lock();
                st.output_devices = options;
                st.output_ok = false;
                st.output_name = name;
                st.output_error = Some(e.to_string());
            }
        }
    }
}

impl Drop for MicEngine {
    fn drop(&mut self) {
        self.running.store(false, Ordering::Relaxed);
        if let Some(ip) = self.state.lock().paired_ip {
            send_json_cmd(&self.tx_sock, ip, &json!({"cmd": "unpair"}));
        }
    }
}

fn fill_resampled(jitter: &Arc<Mutex<JitterBuffer>>, out: &mut Vec<i16>, dst_frames: usize, dst_sr: u32) {
    if dst_sr == SRC_SAMPLE_RATE {
        jitter.lock().pop_into(out, dst_frames);
        return;
    }
    let need = ((dst_frames as u64 * SRC_SAMPLE_RATE as u64) as f64 / dst_sr as f64)
        .round()
        .max(1.0) as usize;
    let mut src = Vec::with_capacity(need);
    jitter.lock().pop_into(&mut src, need);

    out.clear();
    out.reserve(dst_frames);
    let src_len = src.len();
    for i in 0..dst_frames {
        let pos = (i as f32) * (src_len as f32) / (dst_frames as f32);
        let idx = (pos as usize).min(src_len - 1);
        let next = (idx + 1).min(src_len - 1);
        let frac = pos - (idx as f32);
        let v = src[idx] as f32 * (1.0 - frac) + src[next] as f32 * frac;
        out.push(v.clamp(-32768.0, 32767.0) as i16);
    }
}

fn rms_to_vu(rms: f64) -> f32 {
    if rms < 40.0 {
        return 0.0;
    }
    let db = 20.0 * (rms / 32768.0).log10();
    // Calibrated to actual ES7210 @ 30dB desktop readings:
    //   <= -55 dBFS       ->  0%
    //   -55 .. -48 dBFS   ->  0..14%  (quiet room floor stays low)
    //   -48 .. -32 dBFS   -> 14..80%  (normal speech & music: big expressive swing!)
    //   -32 .. -12 dBFS   -> 80..100% (loud peaks softly compressed toward top)
    let pct = if db <= -55.0 {
        0.0
    } else if db < -48.0 {
        ((db + 55.0) / 7.0) * 14.0
    } else if db < -32.0 {
        14.0 + ((db + 48.0) / 16.0) * 66.0
    } else if db < -12.0 {
        let t = (db + 32.0) / 20.0;
        80.0 + (1.0 - (1.0 - t) * (1.0 - t)) * 20.0
    } else {
        100.0
    };
    (pct / 100.0).clamp(0.0, 1.0) as f32
}

fn handle_json_event(raw: &[u8], src_ip: Ipv4Addr, state: &Arc<Mutex<SharedState>>, tx: &UdpSocket) {
    let Ok(val) = serde_json::from_slice::<Value>(raw) else {
        return;
    };
    let evt = val.get("evt").and_then(|v| v.as_str()).unwrap_or("");
    match evt {
        "beacon" => {
            let need_pair = {
                let mut st = state.lock();
                if let Some(n) = val.get("name").and_then(|v| v.as_str()) {
                    st.device_name = n.to_string();
                }
                if let Some(b) = val.get("bat").and_then(|v| v.as_i64()) {
                    st.battery_pct = b as i32;
                }
                if let Some(u) = val.get("usb").and_then(|v| v.as_i64()) {
                    st.usb_powered = u != 0;
                }
                if let Some(m) = val.get("mode").and_then(|v| v.as_str()) {
                    st.mode = m.to_string();
                }
                if let Some(g) = val.get("gain").and_then(|v| v.as_u64()) {
                    st.gain_db = g as u8;
                }
                if let Some(c) = val.get("mic").and_then(|v| v.as_str()) {
                    st.mic_ch = c.to_string();
                }
                if let Some(mu) = val.get("muted").and_then(|v| v.as_bool()) {
                    st.dev_muted = mu;
                }
                st.last_beacon = Some(Instant::now());
                let stale = st
                    .last_rx
                    .map(|t| t.elapsed() > Duration::from_secs(4))
                    .unwrap_or(true);
                if st.paired_ip.is_none() || stale {
                    st.paired_ip = Some(src_ip);
                    true
                } else {
                    false
                }
            };
            if need_pair {
                send_pair_cmd(tx, src_ip);
            }
        }
        "ptt" => {
            let active = val.get("active").and_then(|v| v.as_bool()).unwrap_or(false);
            let win_h = {
                let mut st = state.lock();
                st.ptt_active = active;
                st.auto_win_h
            };
            if win_h {
                send_win_h_hotkey();
            }
        }
        "mute" => {
            let muted = val.get("muted").and_then(|v| v.as_bool()).unwrap_or(false);
            let mut st = state.lock();
            st.dev_muted = muted;
        }
        _ => {}
    }
}

fn send_json_cmd(sock: &UdpSocket, ip: Ipv4Addr, payload: &Value) {
    if let Ok(bytes) = serde_json::to_vec(payload) {
        let _ = sock.send_to(&bytes, SocketAddr::new(IpAddr::V4(ip), CTRL_PORT));
    }
}

fn send_pair_cmd(sock: &UdpSocket, ip: Ipv4Addr) {
    let host = std::env::var("COMPUTERNAME").unwrap_or_else(|_| "Windows-PC".to_string());
    send_json_cmd(sock, ip, &json!({"cmd": "pair", "port": AUDIO_PORT, "host": host}));
}

fn broadcast_pair_cmd(sock: &UdpSocket) {
    let host = std::env::var("COMPUTERNAME").unwrap_or_else(|_| "Windows-PC".to_string());
    let payload = json!({"cmd": "pair", "port": AUDIO_PORT, "host": host});
    if let Ok(bytes) = serde_json::to_vec(&payload) {
        let _ = sock.send_to(&bytes, SocketAddr::new(IpAddr::V4(Ipv4Addr::BROADCAST), CTRL_PORT));
    }
}

#[cfg(target_os = "windows")]
fn send_win_h_hotkey() {
    unsafe extern "system" {
        fn keybd_event(bVk: u8, bScan: u8, dwFlags: u32, dwExtraInfo: usize);
    }
    const VK_LWIN: u8 = 0x5B;
    const VK_H: u8 = 0x48;
    const KEYEVENTF_KEYUP: u32 = 0x0002;
    unsafe {
        keybd_event(VK_LWIN, 0, 0, 0);
        keybd_event(VK_H, 0, 0, 0);
        thread::sleep(Duration::from_millis(30));
        keybd_event(VK_H, 0, KEYEVENTF_KEYUP, 0);
        keybd_event(VK_LWIN, 0, KEYEVENTF_KEYUP, 0);
    }
}

#[cfg(not(target_os = "windows"))]
fn send_win_h_hotkey() {}
