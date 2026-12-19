#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod audio_engine;

use audio_engine::{MicEngine, MicSnapshot, VU_BARS};
use gpui::{
    App, AppContext, Bounds, Context, Entity, IntoElement, ParentElement, Render, SharedString,
    Styled, Subscription, Window, WindowBounds, WindowOptions, div, px, rgb, size,
};
use gpui_component::button::{Button, ButtonVariants};
use gpui_component::searchable_list::SearchableVec;
use gpui_component::select::{Select, SelectEvent, SelectState};
use gpui_component::separator::Separator;
use gpui_component::switch::Switch;
use gpui_component::tag::Tag;
use gpui_component::theme::{ActiveTheme, Theme, ThemeMode};
use gpui_component::{Icon, IndexPath, Root, Sizable, TitleBar, h_flex, v_flex};
use gpui_kit_assets::{AllAssets, IconName};
use std::time::Duration;

struct WifiMicView {
    engine: MicEngine,
    snap: MicSnapshot,
    output_select: Entity<SelectState<SearchableVec<SharedString>>>,
    _select_sub: Subscription,
}

impl WifiMicView {
    fn new(window: &mut Window, cx: &mut Context<Self>) -> Self {
        let engine = MicEngine::start();
        let snap = engine.snapshot();

        let (items, selected_idx) = Self::build_output_items(&snap);
        let output_select = cx.new(|cx| {
            SelectState::new(SearchableVec::new(items), selected_idx, window, cx)
        });

        let select_sub = cx.subscribe(&output_select, |view, _, event: &SelectEvent<SearchableVec<SharedString>>, cx| {
            if let SelectEvent::Confirm(Some(name)) = event {
                view.engine.select_output_device(name.as_ref());
                view.snap = view.engine.snapshot();
                cx.notify();
            }
        });

        // Poll engine snapshot at ~20Hz for silky VU bars (numbers inside are throttled to 400ms / 1Hz)
        cx.spawn(async move |this, cx| {
            loop {
                cx.background_executor()
                    .timer(Duration::from_millis(50))
                    .await;
                let ok = this.update(cx, |view, cx| {
                    view.snap = view.engine.snapshot();
                    cx.notify();
                });
                if ok.is_err() {
                    break;
                }
            }
        })
        .detach();

        Self {
            engine,
            snap,
            output_select,
            _select_sub: select_sub,
        }
    }

    fn build_output_items(snap: &MicSnapshot) -> (Vec<SharedString>, Option<IndexPath>) {
        let items: Vec<SharedString> = snap
            .output_devices
            .iter()
            .map(|d| SharedString::from(d.name.clone()))
            .collect();
        let selected_idx = items
            .iter()
            .position(|n| n.as_ref() == snap.output_name)
            .map(IndexPath::new);
        (items, selected_idx)
    }

    fn reload_output_devices(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.engine.refresh_output_devices(None);
        self.snap = self.engine.snapshot();
        let (items, selected_idx) = Self::build_output_items(&self.snap);
        self.output_select.update(cx, |state, cx| {
            *state = SelectState::new(SearchableVec::new(items), selected_idx, window, cx);
        });
        cx.notify();
    }
}

impl Render for WifiMicView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let theme = cx.theme().clone();
        let s = &self.snap;
        let is_muted = s.dev_muted || s.local_muted;
        let is_ptt = s.mode == "ptt";
        let is_live = s.connected && !is_muted && (!is_ptt || s.ptt_active);

        let conn_tag = if s.connected {
            let ip = s.paired_ip.as_deref().unwrap_or("");
            Tag::success()
                .small()
                .outline()
                .child(h_flex().gap(px(5.0)).items_center().child(Icon::new(IconName::Wifi).xsmall()).child(format!("已连接 {ip}")))
        } else {
            Tag::warning()
                .small()
                .outline()
                .child(h_flex().gap(px(5.0)).items_center().child(Icon::new(IconName::WifiOff).xsmall()).child("等待设备配对"))
        };

        let pwr_tag = if s.usb_powered {
            let txt = if s.battery_pct >= 0 {
                format!("USB {}%", s.battery_pct)
            } else {
                "USB".to_string()
            };
            Tag::success()
                .small()
                .child(h_flex().gap(px(4.0)).items_center().child(Icon::new(IconName::BatteryCharging).xsmall()).child(txt))
        } else if s.battery_pct >= 0 {
            Tag::secondary()
                .small()
                .child(h_flex().gap(px(4.0)).items_center().child(Icon::new(IconName::BatteryMedium).xsmall()).child(format!("{}%", s.battery_pct)))
        } else {
            Tag::secondary().small().child("--")
        };

        let mut bars_row = h_flex()
            .items_end()
            .justify_between()
            .w_full()
            .h(px(58.0))
            .gap(px(4.0));

        for i in 0..VU_BARS {
            let v = s.vu_bars[i].clamp(0.0, 1.0);
            let h = 4.0 + v * 54.0;
            let bar_color = if !s.connected || is_muted || (is_ptt && !s.ptt_active) {
                theme.muted_foreground.opacity(0.32)
            } else if v > 0.88 {
                rgb(0xef4444).into()
            } else if v > 0.65 {
                rgb(0xf59e0b).into()
            } else if is_ptt {
                rgb(0x06b6d4).into()
            } else {
                rgb(0x10b981).into()
            };
            bars_row = bars_row.child(div().flex_1().h(px(h)).rounded(px(3.0)).bg(bar_color));
        }

        let (hero_label, hero_icon, hero_is_danger, hero_is_live) = if !s.connected {
            ("等待设备连接...", IconName::WifiOff, false, false)
        } else if is_muted {
            ("已静音（点击恢复）", IconName::MicOff, true, false)
        } else if is_ptt {
            if s.ptt_active {
                ("正在说话...", IconName::Mic, false, true)
            } else {
                ("PTT 待机（按住设备/BOOT）", IconName::Mic, false, false)
            }
        } else {
            ("实时收音中（点击静音）", IconName::Mic, false, true)
        };

        let mut main_btn = Button::new("btn-main-mute")
            .w_full()
            .h(px(42.0))
            .icon(Icon::new(hero_icon))
            .label(hero_label)
            .on_click(cx.listener(|view, _, _, cx| {
                view.engine.toggle_mute();
                view.snap = view.engine.snapshot();
                cx.notify();
            }));
        main_btn = if hero_is_danger {
            main_btn.danger()
        } else if hero_is_live {
            main_btn.success()
        } else {
            main_btn.secondary()
        };

        let gain_levels: [u8; 4] = [18, 24, 30, 36];
        let mut gain_row = h_flex().gap(px(4.0)).flex_1();
        for db in gain_levels {
            let active = s.gain_db == db;
            let mut b = Button::new(("btn-gain", db as usize))
                .xsmall()
                .flex_1()
                .label(format!("+{db}"))
                .on_click(cx.listener(move |view, _, _, cx| {
                    view.engine.set_gain(db);
                    view.snap = view.engine.snapshot();
                    cx.notify();
                }));
            b = if active { b.primary() } else { b.outline() };
            gain_row = gain_row.child(b);
        }

        let ch_opts = [("mix", "混音"), ("l", "左麦"), ("r", "右麦")];
        let mut ch_row = h_flex().gap(px(4.0));
        for (idx, (val, label)) in ch_opts.iter().enumerate() {
            let active = s.mic_ch == *val;
            let ch_val = *val;
            let mut b = Button::new(("btn-ch", idx))
                .xsmall()
                .label(*label)
                .on_click(cx.listener(move |view, _, _, cx| {
                    view.engine.set_channel(ch_val);
                    view.snap = view.engine.snapshot();
                    cx.notify();
                }));
            b = if active { b.primary() } else { b.outline() };
            ch_row = ch_row.child(b);
        }

        let mut mode_always = Button::new("btn-mode-always")
            .xsmall()
            .label("常开")
            .on_click(cx.listener(|view, _, _, cx| {
                view.engine.set_mode("always");
                view.snap = view.engine.snapshot();
                cx.notify();
            }));
        mode_always = if !is_ptt { mode_always.primary() } else { mode_always.outline() };

        let mut mode_ptt = Button::new("btn-mode-ptt")
            .xsmall()
            .label("PTT 按住说话")
            .on_click(cx.listener(|view, _, _, cx| {
                view.engine.set_mode("ptt");
                view.snap = view.engine.snapshot();
                cx.notify();
            }));
        mode_ptt = if is_ptt { mode_ptt.info() } else { mode_ptt.outline() };

        v_flex()
            .size_full()
            .bg(theme.background)
            .text_color(theme.foreground)
            // Integrated dark custom TitleBar (replaces white OS titlebar)
            .child(
                TitleBar::new().child(
                    h_flex()
                        .w_full()
                        .items_center()
                        .justify_between()
                        .pr(px(12.0))
                        .child(
                            h_flex()
                                .items_center()
                                .gap(px(8.0))
                                .child(
                                    Icon::new(if is_live { IconName::Mic } else { IconName::MicOff })
                                        .small()
                                        .text_color(if is_live {
                                            rgb(0x10b981).into()
                                        } else if is_muted {
                                            rgb(0xef4444).into()
                                        } else {
                                            theme.muted_foreground
                                        }),
                                )
                                .child(
                                    div()
                                        .text_sm()
                                        .font_weight(gpui::FontWeight::SEMIBOLD)
                                        .child("Wi-Fi 麦克风"),
                                ),
                        )
                        .child(h_flex().items_center().gap(px(6.0)).child(conn_tag).child(pwr_tag)),
                ),
            )
            // Body
            .child(
                v_flex()
                    .flex_1()
                    .p(px(14.0))
                    .pb(px(16.0))
                    .gap(px(10.0))
                    // VU Meter Card
                    .child(
                v_flex()
                    .p(px(12.0))
                    .gap(px(8.0))
                    .rounded(px(10.0))
                    .bg(theme.secondary)
                    .border_1()
                    .border_color(theme.border)
                    .child(
                        h_flex()
                            .items_center()
                            .justify_between()
                            .text_xs()
                            .text_color(theme.muted_foreground)
                            .child(
                                h_flex()
                                    .gap(px(6.0))
                                    .items_center()
                                    .child(Icon::new(IconName::AudioWaveform).xsmall())
                                    .child(format!("INPUT VU  ·  PK {}  ·  16kHz MONO", s.peak_display)),
                            )
                            .child(format!("包 {}  丢 {}", s.packets_rx, s.packets_lost)),
                    )
                    .child(bars_row),
            )
            // Primary Mute/Live Button
            .child(main_btn)
            // Controls Card (Mode / Gain / Channel)
            .child(
                v_flex()
                    .p(px(12.0))
                    .gap(px(10.0))
                    .rounded(px(10.0))
                    .bg(theme.secondary)
                    .border_1()
                    .border_color(theme.border)
                    .child(
                        h_flex()
                            .items_center()
                            .justify_between()
                            .gap(px(8.0))
                            .child(
                                h_flex()
                                    .gap(px(6.0))
                                    .items_center()
                                    .text_xs()
                                    .text_color(theme.muted_foreground)
                                    .child(Icon::new(IconName::SlidersHorizontal).xsmall())
                                    .child("工作模式"),
                            )
                            .child(h_flex().gap(px(4.0)).child(mode_always).child(mode_ptt)),
                    )
                    .child(
                        h_flex()
                            .items_center()
                            .justify_between()
                            .gap(px(10.0))
                            .child(
                                div()
                                    .text_xs()
                                    .text_color(theme.muted_foreground)
                                    .w(px(64.0))
                                    .child("增益 dB"),
                            )
                            .child(gain_row),
                    )
                    .child(
                        h_flex()
                            .items_center()
                            .justify_between()
                            .gap(px(8.0))
                            .child(
                                div()
                                    .text_xs()
                                    .text_color(theme.muted_foreground)
                                    .child("采集声道"),
                            )
                            .child(ch_row),
                    ),
            )
            .child(Separator::horizontal())
            // Output Device Select + Refresh + Win+H Switch
            .child(
                v_flex()
                    .gap(px(10.0))
                    .child(
                        h_flex()
                            .items_center()
                            .gap(px(8.0))
                            .child(
                                h_flex()
                                    .gap(px(5.0))
                                    .items_center()
                                    .text_xs()
                                    .text_color(theme.muted_foreground)
                                    .w(px(64.0))
                                    .child(Icon::new(IconName::Volume2).xsmall())
                                    .child("虚拟线"),
                            )
                            .child(
                                div().flex_1().child(
                                    Select::new(&self.output_select)
                                        .small()
                                        .placeholder("选择音频输出设备 (推荐 CABLE Input)"),
                                ),
                            )
                            .child(
                                Button::new("btn-refresh-dev")
                                    .ghost()
                                    .small()
                                    .icon(Icon::new(IconName::RefreshCw).xsmall())
                                    .on_click(cx.listener(|view, _, window, cx| {
                                        view.reload_output_devices(window, cx);
                                    })),
                            ),
                    )
                    .child(
                        h_flex()
                            .items_center()
                            .justify_between()
                            .child(
                                Switch::new("sw-win-h")
                                    .small()
                                    .checked(s.auto_win_h)
                                    .label("PTT 自动触发 Win+H 语音输入")
                                    .on_click(cx.listener(|view, _, _, cx| {
                                        view.engine.toggle_auto_win_h();
                                        view.snap = view.engine.snapshot();
                                        cx.notify();
                                    })),
                            )
                            .child(if s.output_is_vbcable {
                                Tag::success().small().outline().child("VB-CABLE 就绪")
                            } else {
                                Tag::warning().small().outline().child("未选 VB-CABLE")
                            }),
                    ),
            )
                    .child(
                        div()
                            .text_xs()
                            .text_color(theme.muted_foreground)
                            .child(if s.output_is_vbcable {
                                "提示: 在语音输入法或系统声音输入中选择 CABLE Output (VB-Audio Virtual Cable)".to_string()
                            } else if let Some(err) = &s.output_error {
                                format!("注意: {err}")
                            } else {
                                "提示: 请从下拉框选择 CABLE Input (VB-Audio Virtual Cable)".to_string()
                            }),
                    ),
            )
    }
}

fn main() {
    gpui_platform::application()
        .with_assets(AllAssets)
        .run(|cx: &mut App| {
            gpui_component::init(cx);
            Theme::change(ThemeMode::Dark, None, cx);

            let bounds = Bounds::centered(None, size(px(540.0), px(468.0)), cx);
            cx.open_window(
                WindowOptions {
                    window_bounds: Some(WindowBounds::Windowed(bounds)),
                    titlebar: Some(TitleBar::title_bar_options()),
                    is_resizable: false,
                    ..Default::default()
                },
                |window, cx| {
                    let view = cx.new(|cx| WifiMicView::new(window, cx));
                    cx.new(|cx| Root::new(view, window, cx))
                },
            )
            .detach();
            cx.activate(true);
        });
}
