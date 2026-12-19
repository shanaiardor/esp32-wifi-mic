#include "ui_wifi_mic.h"
#include "app_wifi_mic.h"
#include "app_wifi_ntp.h"
#include "bsp_display.h"
#include "bsp_power.h"
#include "terminal_fonts.h"
#include "esp_timer.h"
#include "lvgl.h"
#include <stdio.h>
#include <string.h>

/* Dark Studio Palette */
#define CLR_BG          lv_color_hex(0x0B1018)
#define CLR_CARD        lv_color_hex(0x141C28)
#define CLR_CARD_ALT    lv_color_hex(0x1B2535)
#define CLR_BORDER      lv_color_hex(0x273549)
#define CLR_TEXT        lv_color_hex(0xF1F5F9)
#define CLR_SUB         lv_color_hex(0x8FA3BF)
#define CLR_GREEN       lv_color_hex(0x10B981)
#define CLR_GREEN_DK    lv_color_hex(0x0C3A2D)
#define CLR_CYAN        lv_color_hex(0x06B6D4)
#define CLR_CYAN_DK     lv_color_hex(0x0A3340)
#define CLR_RED         lv_color_hex(0xEF4444)
#define CLR_RED_DK      lv_color_hex(0x3F141A)
#define CLR_AMBER       lv_color_hex(0xF59E0B)
#define CLR_AMBER_DK    lv_color_hex(0x3B2A0C)
#define CLR_GRAY_BTN    lv_color_hex(0x1F2937)

static lv_obj_t *s_lbl_wifi = NULL;
static lv_obj_t *s_pc_pill = NULL;
static lv_obj_t *s_lbl_pc = NULL;
static lv_obj_t *s_lbl_bat = NULL;

static lv_obj_t *s_btn_main = NULL;
static lv_obj_t *s_lbl_main_title = NULL;
static lv_obj_t *s_lbl_main_sub = NULL;

static lv_obj_t *s_vu_bars[WIFI_MIC_VU_BARS];
static lv_obj_t *s_lbl_vu_info = NULL;

static lv_obj_t *s_btn_mode = NULL;
static lv_obj_t *s_lbl_mode = NULL;
static lv_obj_t *s_btn_gain = NULL;
static lv_obj_t *s_lbl_gain = NULL;

static lv_obj_t *s_lbl_bottom_info = NULL;
static lv_obj_t *s_btn_ch = NULL;
static lv_obj_t *s_lbl_ch = NULL;
static lv_obj_t *s_btn_portal = NULL;
static lv_obj_t *s_lbl_portal = NULL;

static lv_obj_t *s_portal_overlay = NULL;
static lv_obj_t *s_lbl_portal_msg = NULL;
static lv_obj_t *s_portal_qr = NULL;
static bool s_portal_ui_active = false;
static char s_last_portal_ssid[32] = {0};

static void on_main_btn_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_RELEASED &&
        code != LV_EVENT_PRESS_LOST && code != LV_EVENT_CLICKED) {
        return;
    }
    wifi_mic_status_t st;
    app_wifi_mic_get_status(&st);

    if (st.mode == MIC_MODE_PTT) {
        if (code == LV_EVENT_PRESSED) {
            app_wifi_mic_set_ptt(true);
            bsp_display_reset_idle_timer();
        } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            app_wifi_mic_set_ptt(false);
        }
    } else {
        if (code == LV_EVENT_CLICKED) {
            app_wifi_mic_toggle_mute();
            bsp_display_reset_idle_timer();
        }
    }
}

static void on_mode_clicked(lv_event_t *e)
{
    (void)e;
    app_wifi_mic_toggle_mode();
    bsp_display_reset_idle_timer();
}

static void on_gain_clicked(lv_event_t *e)
{
    (void)e;
    app_wifi_mic_cycle_gain();
    bsp_display_reset_idle_timer();
}

static void on_ch_clicked(lv_event_t *e)
{
    (void)e;
    app_wifi_mic_cycle_channel();
    bsp_display_reset_idle_timer();
}

static void on_portal_clicked(lv_event_t *e)
{
    (void)e;
    bsp_display_reset_idle_timer();
    net_status_t net;
    app_wifi_get_status(&net);
    if (net.wifi_state == NET_PORTAL_AP) {
        (void)app_wifi_cancel_portal();
    } else {
        (void)app_wifi_start_portal();
    }
}

static void on_portal_cancel_clicked(lv_event_t *e)
{
    (void)e;
    (void)app_wifi_cancel_portal();
    bsp_display_reset_idle_timer();
}

static lv_obj_t *make_pill_btn(lv_obj_t *parent, lv_coord_t w, lv_coord_t h,
                               lv_color_t bg, lv_color_t border, lv_coord_t radius)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btn, border, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_radius(btn, radius, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    return btn;
}

static void create_portal_overlay(lv_obj_t *scr)
{
    s_portal_overlay = lv_obj_create(scr);
    lv_obj_set_size(s_portal_overlay, 640, 172);
    lv_obj_set_style_bg_color(s_portal_overlay, lv_color_hex(0x090D14), 0);
    lv_obj_set_style_bg_opa(s_portal_overlay, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_portal_overlay, 0, 0);
    lv_obj_set_style_radius(s_portal_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_portal_overlay, 12, 0);
    lv_obj_clear_flag(s_portal_overlay, LV_OBJ_FLAG_SCROLLABLE);

    s_portal_qr = lv_qrcode_create(s_portal_overlay, 120, lv_color_black(), lv_color_white());
    lv_obj_align(s_portal_qr, LV_ALIGN_LEFT_MID, 18, 0);
    lv_qrcode_update(s_portal_qr, "WIFI:T:nopass;S:WiFiMic-Setup;;", strlen("WIFI:T:nopass;S:WiFiMic-Setup;;"));

    s_lbl_portal_msg = lv_label_create(s_portal_overlay);
    lv_obj_set_width(s_lbl_portal_msg, 360);
    lv_obj_set_style_text_font(s_lbl_portal_msg, &font_cn_16, 0);
    lv_obj_set_style_text_color(s_lbl_portal_msg, CLR_TEXT, 0);
    lv_obj_set_style_text_line_space(s_lbl_portal_msg, 6, 0);
    lv_obj_align(s_lbl_portal_msg, LV_ALIGN_LEFT_MID, 160, -14);
    lv_label_set_text(s_lbl_portal_msg, "扫码或连接热点配网\n热点: WiFiMic-Setup\n地址: http://192.168.4.1");

    lv_obj_t *btn_cancel = make_pill_btn(s_portal_overlay, 110, 36, CLR_CARD_ALT, CLR_BORDER, 10);
    lv_obj_align(btn_cancel, LV_ALIGN_BOTTOM_RIGHT, -10, -4);
    lv_obj_add_event_cb(btn_cancel, on_portal_cancel_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl = lv_label_create(btn_cancel);
    lv_obj_set_style_text_font(lbl, &font_cn_16, 0);
    lv_obj_set_style_text_color(lbl, CLR_TEXT, 0);
    lv_label_set_text(lbl, "取消配网");
    lv_obj_center(lbl);

    lv_obj_add_flag(s_portal_overlay, LV_OBJ_FLAG_HIDDEN);
}

esp_err_t ui_wifi_mic_init(void)
{
    if (!bsp_display_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, CLR_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* ---------- Top Bar (y=0..32) ---------- */
    lv_obj_t *top_bar = lv_obj_create(scr);
    lv_obj_set_size(top_bar, 640, 32);
    lv_obj_set_pos(top_bar, 0, 0);
    lv_obj_set_style_bg_color(top_bar, lv_color_hex(0x0E1520), 0);
    lv_obj_set_style_border_width(top_bar, 0, 0);
    lv_obj_set_style_radius(top_bar, 0, 0);
    lv_obj_set_style_pad_all(top_bar, 0, 0);
    lv_obj_clear_flag(top_bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl_title = lv_label_create(top_bar);
    lv_obj_set_style_text_font(lbl_title, &font_cn_16, 0);
    lv_obj_set_style_text_color(lbl_title, CLR_TEXT, 0);
    lv_label_set_text(lbl_title, "Wi-Fi 麦克风");
    lv_obj_align(lbl_title, LV_ALIGN_LEFT_MID, 14, 0);

    s_lbl_wifi = lv_label_create(top_bar);
    lv_obj_set_style_text_font(s_lbl_wifi, &font_cn_16, 0);
    lv_obj_set_style_text_color(s_lbl_wifi, CLR_SUB, 0);
    lv_label_set_text(s_lbl_wifi, "正在连接 Wi-Fi...");
    lv_obj_align(s_lbl_wifi, LV_ALIGN_LEFT_MID, 126, 0);

    s_pc_pill = lv_obj_create(top_bar);
    lv_obj_set_size(s_pc_pill, 152, 22);
    lv_obj_align(s_pc_pill, LV_ALIGN_RIGHT_MID, -88, 0);
    lv_obj_set_style_bg_color(s_pc_pill, CLR_AMBER_DK, 0);
    lv_obj_set_style_border_color(s_pc_pill, CLR_AMBER, 0);
    lv_obj_set_style_border_width(s_pc_pill, 1, 0);
    lv_obj_set_style_radius(s_pc_pill, 11, 0);
    lv_obj_set_style_pad_all(s_pc_pill, 0, 0);
    lv_obj_clear_flag(s_pc_pill, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_pc = lv_label_create(s_pc_pill);
    lv_obj_set_style_text_font(s_lbl_pc, &font_cn_16, 0);
    lv_obj_set_style_text_color(s_lbl_pc, CLR_AMBER, 0);
    lv_label_set_text(s_lbl_pc, "等待电脑配对");
    lv_obj_center(s_lbl_pc);

    s_lbl_bat = lv_label_create(top_bar);
    lv_obj_set_style_text_font(s_lbl_bat, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_bat, CLR_SUB, 0);
    lv_label_set_text(s_lbl_bat, "USB");
    lv_obj_align(s_lbl_bat, LV_ALIGN_RIGHT_MID, -14, 0);

    /* ---------- Center Studio Area (y=40..130) ---------- */
    /* Big Main Control Button (Left) */
    s_btn_main = make_pill_btn(scr, 178, 88, CLR_GREEN_DK, CLR_GREEN, 16);
    lv_obj_set_pos(s_btn_main, 12, 42);
    lv_obj_add_event_cb(s_btn_main, on_main_btn_event, LV_EVENT_ALL, NULL);

    s_lbl_main_title = lv_label_create(s_btn_main);
    lv_obj_set_style_text_font(s_lbl_main_title, &font_cn_16, 0);
    lv_obj_set_style_text_color(s_lbl_main_title, CLR_GREEN, 0);
    lv_label_set_text(s_lbl_main_title, "正在收音");
    lv_obj_align(s_lbl_main_title, LV_ALIGN_CENTER, 0, -12);

    s_lbl_main_sub = lv_label_create(s_btn_main);
    lv_obj_set_style_text_font(s_lbl_main_sub, &font_cn_16, 0);
    lv_obj_set_style_text_color(s_lbl_main_sub, CLR_SUB, 0);
    lv_label_set_text(s_lbl_main_sub, "点击静音");
    lv_obj_align(s_lbl_main_sub, LV_ALIGN_CENTER, 0, 14);

    /* Live VU Meter Card (Center) */
    lv_obj_t *vu_card = lv_obj_create(scr);
    lv_obj_set_size(vu_card, 286, 88);
    lv_obj_set_pos(vu_card, 202, 42);
    lv_obj_set_style_bg_color(vu_card, CLR_CARD, 0);
    lv_obj_set_style_border_color(vu_card, CLR_BORDER, 0);
    lv_obj_set_style_border_width(vu_card, 1, 0);
    lv_obj_set_style_radius(vu_card, 14, 0);
    lv_obj_set_style_pad_all(vu_card, 0, 0);
    lv_obj_clear_flag(vu_card, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_vu_info = lv_label_create(vu_card);
    lv_obj_set_style_text_font(s_lbl_vu_info, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lbl_vu_info, CLR_SUB, 0);
    lv_label_set_text(s_lbl_vu_info, "INPUT VU  |  16kHz MONO  |  PK 0");
    lv_obj_align(s_lbl_vu_info, LV_ALIGN_TOP_LEFT, 12, 7);

    int bar_w = 8;
    int bar_gap = 3;
    int start_x = 12;
    for (int i = 0; i < WIFI_MIC_VU_BARS; i++) {
        lv_obj_t *b = lv_obj_create(vu_card);
        lv_obj_set_size(b, bar_w, 4);
        lv_obj_set_pos(b, start_x + i * (bar_w + bar_gap), 74);
        lv_obj_set_style_bg_color(b, CLR_GREEN, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_set_style_radius(b, 2, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        s_vu_bars[i] = b;
    }

    /* Right Control Stack: Mode + Gain */
    s_btn_mode = make_pill_btn(scr, 128, 40, CLR_CARD_ALT, CLR_BORDER, 10);
    lv_obj_set_pos(s_btn_mode, 500, 42);
    lv_obj_add_event_cb(s_btn_mode, on_mode_clicked, LV_EVENT_CLICKED, NULL);
    s_lbl_mode = lv_label_create(s_btn_mode);
    lv_obj_set_style_text_font(s_lbl_mode, &font_cn_16, 0);
    lv_obj_set_style_text_color(s_lbl_mode, CLR_TEXT, 0);
    lv_label_set_text(s_lbl_mode, "模式: 常开");
    lv_obj_center(s_lbl_mode);

    s_btn_gain = make_pill_btn(scr, 128, 40, CLR_CARD_ALT, CLR_BORDER, 10);
    lv_obj_set_pos(s_btn_gain, 500, 90);
    lv_obj_add_event_cb(s_btn_gain, on_gain_clicked, LV_EVENT_CLICKED, NULL);
    s_lbl_gain = lv_label_create(s_btn_gain);
    lv_obj_set_style_text_font(s_lbl_gain, &font_cn_16, 0);
    lv_obj_set_style_text_color(s_lbl_gain, CLR_CYAN, 0);
    lv_label_set_text(s_lbl_gain, "增益: +30dB");
    lv_obj_center(s_lbl_gain);

    /* ---------- Bottom Bar (y=138..170) ---------- */
    s_lbl_bottom_info = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_bottom_info, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lbl_bottom_info, CLR_SUB, 0);
    lv_label_set_text(s_lbl_bottom_info, "IP: --   |   UDP 55100   |   BOOT: Mute / PTT");
    lv_obj_set_pos(s_lbl_bottom_info, 14, 146);

    s_btn_ch = make_pill_btn(scr, 106, 26, CLR_CARD, CLR_BORDER, 8);
    lv_obj_set_pos(s_btn_ch, 424, 140);
    lv_obj_add_event_cb(s_btn_ch, on_ch_clicked, LV_EVENT_CLICKED, NULL);
    s_lbl_ch = lv_label_create(s_btn_ch);
    lv_obj_set_style_text_font(s_lbl_ch, &font_cn_16, 0);
    lv_obj_set_style_text_color(s_lbl_ch, CLR_TEXT, 0);
    lv_label_set_text(s_lbl_ch, "声道: 混音");
    lv_obj_center(s_lbl_ch);

    s_btn_portal = make_pill_btn(scr, 88, 26, CLR_CARD, CLR_BORDER, 8);
    lv_obj_set_pos(s_btn_portal, 540, 140);
    lv_obj_add_event_cb(s_btn_portal, on_portal_clicked, LV_EVENT_CLICKED, NULL);
    s_lbl_portal = lv_label_create(s_btn_portal);
    lv_obj_set_style_text_font(s_lbl_portal, &font_cn_16, 0);
    lv_obj_set_style_text_color(s_lbl_portal, CLR_TEXT, 0);
    lv_label_set_text(s_lbl_portal, "配网");
    lv_obj_center(s_lbl_portal);

    create_portal_overlay(scr);

    bsp_display_unlock();
    return ESP_OK;
}

void ui_wifi_mic_refresh(void)
{
    if (!s_btn_main || !bsp_display_lock(40)) {
        return;
    }

    wifi_mic_status_t st;
    app_wifi_mic_get_status(&st);

    net_status_t net;
    app_wifi_get_status(&net);

    /* Top bar: Wi-Fi */
    if (net.wifi_state == NET_CONNECTED) {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", net.ssid[0] ? net.ssid : "已连接");
        lv_label_set_text(s_lbl_wifi, buf);
        lv_obj_set_style_text_color(s_lbl_wifi, CLR_GREEN, 0);
    } else if (net.wifi_state == NET_PORTAL_AP) {
        lv_label_set_text(s_lbl_wifi, "热点配网中");
        lv_obj_set_style_text_color(s_lbl_wifi, CLR_AMBER, 0);
    } else if (net.wifi_state == NET_CONNECTING) {
        lv_label_set_text(s_lbl_wifi, "连接中...");
        lv_obj_set_style_text_color(s_lbl_wifi, CLR_SUB, 0);
    } else {
        lv_label_set_text(s_lbl_wifi, "未连接");
        lv_obj_set_style_text_color(s_lbl_wifi, CLR_RED, 0);
    }

    /* Top bar: PC status pill */
    if (st.pc_connected) {
        lv_obj_set_style_bg_color(s_pc_pill, CLR_GREEN_DK, 0);
        lv_obj_set_style_border_color(s_pc_pill, CLR_GREEN, 0);
        lv_obj_set_style_text_color(s_lbl_pc, CLR_GREEN, 0);
        lv_label_set_text(s_lbl_pc, "PC 已连接");
    } else {
        lv_obj_set_style_bg_color(s_pc_pill, CLR_AMBER_DK, 0);
        lv_obj_set_style_border_color(s_pc_pill, CLR_AMBER, 0);
        lv_obj_set_style_text_color(s_lbl_pc, CLR_AMBER, 0);
        lv_label_set_text(s_lbl_pc, "等待电脑配对");
    }

    /* Battery / USB */
    char bat_buf[16];
    if (bsp_power_is_usb_powered()) {
        snprintf(bat_buf, sizeof(bat_buf), "USB %u%%", (unsigned)bsp_power_get_battery_pct());
        lv_obj_set_style_text_color(s_lbl_bat, CLR_GREEN, 0);
    } else {
        uint8_t pct = bsp_power_get_battery_pct();
        snprintf(bat_buf, sizeof(bat_buf), "%u%%", (unsigned)pct);
        lv_obj_set_style_text_color(s_lbl_bat, (pct < 20) ? CLR_RED : CLR_SUB, 0);
    }
    lv_label_set_text(s_lbl_bat, bat_buf);

    /* Main Button state */
    if (!st.mic_ready) {
        lv_obj_set_style_bg_color(s_btn_main, CLR_RED_DK, 0);
        lv_obj_set_style_border_color(s_btn_main, CLR_RED, 0);
        lv_obj_set_style_text_color(s_lbl_main_title, CLR_RED, 0);
        lv_label_set_text(s_lbl_main_title, "麦克风异常");
        lv_label_set_text(s_lbl_main_sub, "检查 ES7210");
    } else if (st.muted) {
        lv_obj_set_style_bg_color(s_btn_main, CLR_RED_DK, 0);
        lv_obj_set_style_border_color(s_btn_main, CLR_RED, 0);
        lv_obj_set_style_text_color(s_lbl_main_title, CLR_RED, 0);
        lv_label_set_text(s_lbl_main_title, "已静音");
        lv_label_set_text(s_lbl_main_sub, st.mode == MIC_MODE_PTT ? "点击解除静音" : "点击恢复收音");
    } else if (st.mode == MIC_MODE_PTT) {
        if (st.ptt_active) {
            lv_obj_set_style_bg_color(s_btn_main, CLR_CYAN_DK, 0);
            lv_obj_set_style_border_color(s_btn_main, CLR_CYAN, 0);
            lv_obj_set_style_text_color(s_lbl_main_title, CLR_CYAN, 0);
            lv_label_set_text(s_lbl_main_title, "正在说话...");
            lv_label_set_text(s_lbl_main_sub, "松开停止发送");
        } else {
            lv_obj_set_style_bg_color(s_btn_main, CLR_GRAY_BTN, 0);
            lv_obj_set_style_border_color(s_btn_main, CLR_BORDER, 0);
            lv_obj_set_style_text_color(s_lbl_main_title, CLR_TEXT, 0);
            lv_label_set_text(s_lbl_main_title, "按住说话");
            lv_label_set_text(s_lbl_main_sub, "屏幕或 BOOT 键");
        }
    } else {
        lv_obj_set_style_bg_color(s_btn_main, st.pc_connected ? CLR_GREEN_DK : CLR_CARD_ALT, 0);
        lv_obj_set_style_border_color(s_btn_main, st.pc_connected ? CLR_GREEN : CLR_BORDER, 0);
        lv_obj_set_style_text_color(s_lbl_main_title, st.pc_connected ? CLR_GREEN : CLR_TEXT, 0);
        lv_label_set_text(s_lbl_main_title, st.pc_connected ? "实时收音中" : "麦克风就绪");
        lv_label_set_text(s_lbl_main_sub, "点击静音");
    }

    /* VU Bars */
    static int64_t s_last_vu_txt_ms = 0;
    static uint16_t s_win_pk = 0, s_win_l = 0, s_win_r = 0;
    static uint16_t s_disp_pk = 0, s_disp_l = 0, s_disp_r = 0;
    static char s_last_vu_txt[64] = {0};

    if (st.peak_level > s_win_pk) s_win_pk = st.peak_level;
    if (st.peak_left > s_win_l)   s_win_l  = st.peak_left;
    if (st.peak_right > s_win_r)  s_win_r  = st.peak_right;

    int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (now_ms - s_last_vu_txt_ms >= 400 || s_last_vu_txt_ms == 0) {
        s_last_vu_txt_ms = now_ms;
        s_disp_pk = (s_win_pk >= s_disp_pk) ? s_win_pk : (uint16_t)((s_disp_pk * 3U + s_win_pk) / 4U);
        s_disp_l  = (s_win_l  >= s_disp_l)  ? s_win_l  : (uint16_t)((s_disp_l  * 3U + s_win_l)  / 4U);
        s_disp_r  = (s_win_r  >= s_disp_r)  ? s_win_r  : (uint16_t)((s_disp_r  * 3U + s_win_r)  / 4U);
        s_win_pk = st.peak_level;
        s_win_l  = st.peak_left;
        s_win_r  = st.peak_right;

        char vu_txt[64];
        snprintf(vu_txt, sizeof(vu_txt), "INPUT VU  |  PK %u  |  L %u  R %u",
                 (unsigned)s_disp_pk, (unsigned)s_disp_l, (unsigned)s_disp_r);
        if (strcmp(vu_txt, s_last_vu_txt) != 0) {
            strlcpy(s_last_vu_txt, vu_txt, sizeof(s_last_vu_txt));
            lv_label_set_text(s_lbl_vu_info, vu_txt);
        }
    }

    const int max_h = 48;
    const int base_y = 78;
    for (int i = 0; i < WIFI_MIC_VU_BARS; i++) {
        uint8_t v = st.vu_bars[i];
        int h = 4 + (v * (max_h - 4)) / 100;
        lv_obj_set_height(s_vu_bars[i], h);
        lv_obj_set_y(s_vu_bars[i], base_y - h);
        lv_color_t c;
        if (st.muted || (st.mode == MIC_MODE_PTT && !st.ptt_active)) {
            c = lv_color_hex(0x334155);
        } else if (v > 88) {
            c = CLR_RED;
        } else if (v > 65) {
            c = CLR_AMBER;
        } else if (st.mode == MIC_MODE_PTT) {
            c = CLR_CYAN;
        } else {
            c = CLR_GREEN;
        }
        lv_obj_set_style_bg_color(s_vu_bars[i], c, 0);
    }

    /* Mode & Gain Buttons */
    lv_label_set_text(s_lbl_mode, st.mode == MIC_MODE_PTT ? "模式: PTT" : "模式: 常开");
    lv_obj_set_style_border_color(s_btn_mode, st.mode == MIC_MODE_PTT ? CLR_CYAN : CLR_BORDER, 0);

    char gain_buf[24];
    snprintf(gain_buf, sizeof(gain_buf), "增益: +%udB", (unsigned)st.gain_db);
    lv_label_set_text(s_lbl_gain, gain_buf);

    /* Channel button */
    const char *ch_name = "混音";
    if (st.ch_mode == MIC_CH_LEFT) ch_name = "左麦";
    else if (st.ch_mode == MIC_CH_RIGHT) ch_name = "右麦";
    char ch_buf[24];
    snprintf(ch_buf, sizeof(ch_buf), "声道: %s", ch_name);
    lv_label_set_text(s_lbl_ch, ch_buf);

    /* Bottom info (throttled to 1 Hz so PKT counter stays calm and readable) */
    static int64_t s_last_bot_ms = 0;
    static bool s_last_bot_conn = false;
    static wifi_mic_mode_t s_last_bot_mode = MIC_MODE_ALWAYS;
    static char s_last_bot_txt[96] = {0};

    if (now_ms - s_last_bot_ms >= 1000 || s_last_bot_ms == 0 ||
        st.pc_connected != s_last_bot_conn || st.mode != s_last_bot_mode) {
        s_last_bot_ms = now_ms;
        s_last_bot_conn = st.pc_connected;
        s_last_bot_mode = st.mode;

        char bot_buf[96];
        if (st.pc_connected) {
            snprintf(bot_buf, sizeof(bot_buf), "IP %s  ->  PC %s  |  PKT %lu",
                     net.ip_str[0] ? net.ip_str : "--",
                     st.pc_ip[0] ? st.pc_ip : "--",
                     (unsigned long)st.packets_sent);
        } else {
            snprintf(bot_buf, sizeof(bot_buf), "IP %s  |  UDP %d  |  BOOT: %s",
                     net.ip_str[0] ? net.ip_str : "--",
                     WIFI_MIC_AUDIO_PORT,
                     st.mode == MIC_MODE_PTT ? "Hold PTT" : "Mute");
        }
        if (strcmp(bot_buf, s_last_bot_txt) != 0) {
            strlcpy(s_last_bot_txt, bot_buf, sizeof(s_last_bot_txt));
            lv_label_set_text(s_lbl_bottom_info, bot_buf);
        }
    }

    /* Portal overlay */
    bool show_portal = (net.wifi_state == NET_PORTAL_AP);
    if (show_portal != s_portal_ui_active) {
        s_portal_ui_active = show_portal;
        if (show_portal) {
            lv_obj_clear_flag(s_portal_overlay, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(s_portal_overlay);
        } else {
            lv_obj_add_flag(s_portal_overlay, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (show_portal && net.ap_ssid[0] != '\0' && strcmp(s_last_portal_ssid, net.ap_ssid) != 0) {
        strlcpy(s_last_portal_ssid, net.ap_ssid, sizeof(s_last_portal_ssid));
        char qr_buf[96];
        snprintf(qr_buf, sizeof(qr_buf), "WIFI:T:nopass;S:%s;;", net.ap_ssid);
        lv_qrcode_update(s_portal_qr, qr_buf, strlen(qr_buf));
        char msg_buf[160];
        snprintf(msg_buf, sizeof(msg_buf),
                 "手机扫码或连接热点配网\n热点: %s\n地址: http://192.168.4.1",
                 net.ap_ssid);
        lv_label_set_text(s_lbl_portal_msg, msg_buf);
    }

    bsp_display_unlock();
}
