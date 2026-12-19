#include "app_wifi_mic.h"
#include "app_wifi_ntp.h"
#include "bsp_mic.h"
#include "bsp_power.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "wifi_mic";

#define PKT_MAGIC_0         'W'
#define PKT_MAGIC_1         'M'
#define PKT_MAGIC_2         'I'
#define PKT_MAGIC_3         'C'
#define PKT_VERSION         1
#define PKT_FLAG_PTT        (1U << 0)
#define PKT_FLAG_MUTED      (1U << 1)
#define PKT_FLAG_LIVE       (1U << 2)
#define PKT_HEADER_SIZE     16

typedef struct __attribute__((packed)) {
    uint8_t  magic[4];
    uint8_t  ver;
    uint8_t  flags;
    uint8_t  channels;
    uint8_t  sr_code;     /* 16 = 16000 Hz */
    uint32_t seq;
    uint16_t sample_count;
    uint16_t peak_level;
} wmic_hdr_t;

static SemaphoreHandle_t s_lock = NULL;
static int s_tx_sock = -1;
static int s_rx_sock = -1;

static struct sockaddr_in s_pc_addr;
static bool s_pc_connected = false;
static int64_t s_last_pc_rx_ms = 0;
static char s_pc_ip[16] = {0};
static char s_pc_host[24] = {0};

static volatile bool s_muted = false;
static volatile bool s_ptt_active = false;
static volatile wifi_mic_mode_t s_mode = MIC_MODE_ALWAYS;
static volatile mic_channel_mode_t s_ch_mode = MIC_CH_MIX;
static volatile uint8_t s_gain_db = 30;
static volatile uint32_t s_packets_sent = 0;
static volatile uint16_t s_peak_level = 0;
static volatile uint16_t s_rms_level = 0;
static volatile uint16_t s_peak_left = 0;
static volatile uint16_t s_peak_right = 0;
static uint8_t s_vu_bars[WIFI_MIC_VU_BARS] = {0};
static uint8_t s_vu_idx = 0;
static float s_vu_accum = 0.0f;
static uint8_t s_vu_accum_cnt = 0;
static float s_vu_smooth = 0.0f;

/* Simple 1-pole DC blocker state */
static float s_dc_x_prev = 0.0f;
static float s_dc_y_prev = 0.0f;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000LL;
}

static const char *mode_to_str(wifi_mic_mode_t m)
{
    return (m == MIC_MODE_PTT) ? "ptt" : "always";
}

static const char *ch_to_str(mic_channel_mode_t ch)
{
    switch (ch) {
    case MIC_CH_LEFT:  return "l";
    case MIC_CH_RIGHT: return "r";
    default:           return "mix";
    }
}

static void send_json_event(const char *json, bool broadcast)
{
    if (s_tx_sock < 0 || !json) return;
    size_t len = strlen(json);

    if (broadcast) {
        struct sockaddr_in baddr = {0};
        baddr.sin_family = AF_INET;
        baddr.sin_port = htons(WIFI_MIC_AUDIO_PORT);
        baddr.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        (void)sendto(s_tx_sock, json, len, 0, (struct sockaddr *)&baddr, sizeof(baddr));
        return;
    }

    struct sockaddr_in dst;
    bool have = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_pc_connected) {
        dst = s_pc_addr;
        have = true;
    }
    xSemaphoreGive(s_lock);

    if (have) {
        (void)sendto(s_tx_sock, json, len, 0, (struct sockaddr *)&dst, sizeof(dst));
    }
}

static void send_beacon(void)
{
    net_status_t net;
    app_wifi_get_status(&net);
    if (net.wifi_state != NET_CONNECTED || net.ip_str[0] == '\0') {
        return;
    }
    char buf[220];
    snprintf(buf, sizeof(buf),
             "{\"evt\":\"beacon\",\"name\":\"ESP32-WiFi-Mic\",\"ip\":\"%s\",\"bat\":%u,\"usb\":%d,\"mode\":\"%s\",\"gain\":%u,\"mic\":\"%s\",\"muted\":%s}",
             net.ip_str,
             (unsigned)bsp_power_get_battery_pct(),
             bsp_power_is_usb_powered() ? 1 : 0,
             mode_to_str(s_mode),
             (unsigned)s_gain_db,
             ch_to_str(s_ch_mode),
             s_muted ? "true" : "false");
    send_json_event(buf, true);
}

static uint8_t rms_to_vu_pct(uint16_t rms)
{
    if (rms < 40) return 0;
    float db = 20.0f * log10f((float)rms / 32768.0f);
    /* Calibrated to actual ES7210 @ 30dB desktop readings:
     *   - <= -55 dBFS (rms ~58)       ->  0%
     *   - -55 .. -48 dBFS (rms 58..130)  ->  0..14%  (quiet room floor stays low)
     *   - -48 .. -32 dBFS (rms 130..820) -> 14..80%  (normal speech & music: big expressive swing!)
     *   - -32 .. -12 dBFS (rms 820..8200)-> 80..100% (loud peaks softly compressed toward top)
     */
    float pct = 0.0f;
    if (db <= -55.0f) {
        pct = 0.0f;
    } else if (db < -48.0f) {
        pct = ((db + 55.0f) / 7.0f) * 14.0f;
    } else if (db < -32.0f) {
        pct = 14.0f + ((db + 48.0f) / 16.0f) * 66.0f;
    } else if (db < -12.0f) {
        float t = (db + 32.0f) / 20.0f;
        pct = 80.0f + (1.0f - (1.0f - t) * (1.0f - t)) * 20.0f;
    } else {
        pct = 100.0f;
    }
    if (pct < 0.0f) pct = 0.0f;
    if (pct > 100.0f) pct = 100.0f;
    return (uint8_t)pct;
}

static void ctrl_rx_task(void *arg)
{
    (void)arg;
    char rx_buf[512];
    int64_t last_beacon_ms = 0;

    for (;;) {
        int64_t t = now_ms();

        /* Check PC heartbeat timeout */
        bool need_beacon = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_pc_connected && (t - s_last_pc_rx_ms > 5500)) {
            s_pc_connected = false;
            s_pc_ip[0] = '\0';
            s_pc_host[0] = '\0';
            ESP_LOGW(TAG, "PC heartbeat timeout, returning to discovery mode");
        }
        int64_t beacon_interval = s_pc_connected ? 4000 : 1200;
        if (t - last_beacon_ms >= beacon_interval) {
            last_beacon_ms = t;
            need_beacon = true;
        }
        xSemaphoreGive(s_lock);

        if (need_beacon) {
            send_beacon();
        }

        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(s_rx_sock, rx_buf, sizeof(rx_buf) - 1, 0,
                         (struct sockaddr *)&from, &from_len);
        if (n <= 0) {
            continue;
        }
        rx_buf[n] = '\0';

        cJSON *root = cJSON_Parse(rx_buf);
        if (!root) continue;

        const cJSON *cmd_j = cJSON_GetObjectItem(root, "cmd");
        const char *cmd = (cmd_j && cJSON_IsString(cmd_j)) ? cmd_j->valuestring : "";

        if (strcmp(cmd, "pair") == 0) {
            int port = WIFI_MIC_AUDIO_PORT;
            const cJSON *port_j = cJSON_GetObjectItem(root, "port");
            if (port_j && cJSON_IsNumber(port_j) && port_j->valueint > 0 && port_j->valueint < 65536) {
                port = port_j->valueint;
            }
            const cJSON *host_j = cJSON_GetObjectItem(root, "host");
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_pc_addr = from;
            s_pc_addr.sin_port = htons((uint16_t)port);
            inet_ntop(AF_INET, &from.sin_addr, s_pc_ip, sizeof(s_pc_ip));
            if (host_j && cJSON_IsString(host_j)) {
                strlcpy(s_pc_host, host_j->valuestring, sizeof(s_pc_host));
            }
            bool was_conn = s_pc_connected;
            s_pc_connected = true;
            s_last_pc_rx_ms = now_ms();
            xSemaphoreGive(s_lock);
            if (!was_conn) {
                ESP_LOGI(TAG, "Paired with PC %s (%s:%d)", s_pc_host, s_pc_ip, port);
            }
        } else if (strcmp(cmd, "ping") == 0) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_pc_connected && from.sin_addr.s_addr == s_pc_addr.sin_addr.s_addr) {
                s_last_pc_rx_ms = now_ms();
            }
            xSemaphoreGive(s_lock);
        } else if (strcmp(cmd, "unpair") == 0) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_pc_connected && from.sin_addr.s_addr == s_pc_addr.sin_addr.s_addr) {
                s_pc_connected = false;
                s_pc_ip[0] = '\0';
                s_pc_host[0] = '\0';
                ESP_LOGI(TAG, "PC disconnected cleanly");
            }
            xSemaphoreGive(s_lock);
        } else if (strcmp(cmd, "set_gain") == 0) {
            const cJSON *db_j = cJSON_GetObjectItem(root, "db");
            if (db_j && cJSON_IsNumber(db_j)) {
                int db = db_j->valueint;
                if (db < 0) db = 0;
                if (db > 36) db = 36;
                app_wifi_mic_set_gain((uint8_t)db);
            }
        } else if (strcmp(cmd, "set_mute") == 0) {
            const cJSON *m_j = cJSON_GetObjectItem(root, "muted");
            if (m_j && cJSON_IsBool(m_j)) {
                app_wifi_mic_set_muted(cJSON_IsTrue(m_j));
            }
        } else if (strcmp(cmd, "set_mode") == 0) {
            const cJSON *mode_j = cJSON_GetObjectItem(root, "mode");
            if (mode_j && cJSON_IsString(mode_j)) {
                app_wifi_mic_set_mode(strcmp(mode_j->valuestring, "ptt") == 0 ? MIC_MODE_PTT : MIC_MODE_ALWAYS);
            }
        } else if (strcmp(cmd, "set_mic") == 0) {
            const cJSON *ch_j = cJSON_GetObjectItem(root, "ch");
            if (ch_j && cJSON_IsString(ch_j)) {
                if (strcmp(ch_j->valuestring, "l") == 0) app_wifi_mic_set_channel(MIC_CH_LEFT);
                else if (strcmp(ch_j->valuestring, "r") == 0) app_wifi_mic_set_channel(MIC_CH_RIGHT);
                else app_wifi_mic_set_channel(MIC_CH_MIX);
            }
        }

        cJSON_Delete(root);
    }
}

static void audio_tx_task(void *arg)
{
    (void)arg;
    static int16_t stereo_buf[MIC_FRAME_SAMPLES * 2];
    static uint8_t pkt_buf[PKT_HEADER_SIZE + MIC_FRAME_SAMPLES * sizeof(int16_t)];
    uint32_t seq = 0;
    int64_t last_log_ms = 0;

    for (;;) {
        if (!bsp_mic_is_ready()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        esp_err_t err = bsp_mic_read_stereo(stereo_buf, MIC_FRAME_SAMPLES);
        if (err != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        mic_channel_mode_t ch_mode = s_ch_mode;
        wifi_mic_mode_t mode = s_mode;
        bool muted = s_muted;
        bool ptt = s_ptt_active;
        bool live = (!muted) && (mode == MIC_MODE_ALWAYS || ptt);

        int16_t *pcm_out = (int16_t *)(pkt_buf + PKT_HEADER_SIZE);
        uint16_t peak = 0;
        uint16_t peak_l = 0;
        uint16_t peak_r = 0;
        uint64_t sum_sq = 0;

        for (size_t i = 0; i < MIC_FRAME_SAMPLES; i++) {
            int32_t l = stereo_buf[i * 2];
            int32_t r = stereo_buf[i * 2 + 1];
            uint16_t al = (uint16_t)(l < 0 ? -l : l);
            uint16_t ar = (uint16_t)(r < 0 ? -r : r);
            if (al > peak_l) peak_l = al;
            if (ar > peak_r) peak_r = ar;

            int32_t s_raw;
            if (ch_mode == MIC_CH_LEFT) s_raw = l;
            else if (ch_mode == MIC_CH_RIGHT) s_raw = r;
            else s_raw = (l + r) / 2;

            /* Lightweight DC blocker (y[n] = x[n] - x[n-1] + 0.995 * y[n-1]) */
            float x = (float)s_raw;
            float y = x - s_dc_x_prev + 0.995f * s_dc_y_prev;
            s_dc_x_prev = x;
            s_dc_y_prev = y;
            if (y > 32767.0f) y = 32767.0f;
            if (y < -32768.0f) y = -32768.0f;
            int16_t s = (int16_t)y;

            uint16_t ab = (uint16_t)(s < 0 ? -s : s);
            if (ab > peak) peak = ab;
            sum_sq += (uint64_t)((int32_t)s * (int32_t)s);

            pcm_out[i] = live ? s : 0;
        }

        uint16_t rms = (uint16_t)sqrtf((float)(sum_sq / MIC_FRAME_SAMPLES));
        uint8_t vu_raw = rms_to_vu_pct(rms);

        /* Fast-enough attack / smooth release ballistics, scroll 1 bar every 80ms (4 frames) */
        if ((float)vu_raw > s_vu_smooth) {
            s_vu_smooth = s_vu_smooth * 0.30f + (float)vu_raw * 0.70f;
        } else {
            s_vu_smooth = s_vu_smooth * 0.75f + (float)vu_raw * 0.25f;
        }
        s_vu_accum += s_vu_smooth;
        s_vu_accum_cnt++;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_peak_level = peak;
        s_rms_level = rms;
        s_peak_left = peak_l;
        s_peak_right = peak_r;
        if (s_vu_accum_cnt >= 4) {
            s_vu_bars[s_vu_idx] = (uint8_t)(s_vu_accum / (float)s_vu_accum_cnt);
            s_vu_idx = (uint8_t)((s_vu_idx + 1) % WIFI_MIC_VU_BARS);
            s_vu_accum = 0.0f;
            s_vu_accum_cnt = 0;
        }

        bool send_pkt = s_pc_connected;
        struct sockaddr_in dst = s_pc_addr;
        xSemaphoreGive(s_lock);

        if (send_pkt && s_tx_sock >= 0) {
            wmic_hdr_t *hdr = (wmic_hdr_t *)pkt_buf;
            hdr->magic[0] = PKT_MAGIC_0;
            hdr->magic[1] = PKT_MAGIC_1;
            hdr->magic[2] = PKT_MAGIC_2;
            hdr->magic[3] = PKT_MAGIC_3;
            hdr->ver = PKT_VERSION;
            hdr->flags = (ptt ? PKT_FLAG_PTT : 0) |
                         (muted ? PKT_FLAG_MUTED : 0) |
                         (live ? PKT_FLAG_LIVE : 0);
            hdr->channels = 1;
            hdr->sr_code = 16;
            hdr->seq = seq++;
            hdr->sample_count = MIC_FRAME_SAMPLES;
            hdr->peak_level = live ? peak : 0;

            int sent = sendto(s_tx_sock, pkt_buf, sizeof(pkt_buf), 0,
                              (struct sockaddr *)&dst, sizeof(dst));
            if (sent > 0) {
                s_packets_sent++;
            }
        }

        int64_t t = now_ms();
        if (t - last_log_ms >= 3000) {
            last_log_ms = t;
            ESP_LOGI(TAG, "mic ch=%s gain=%udB L=%u R=%u peak=%u rms=%u live=%d pc=%d sent=%lu",
                     ch_to_str(ch_mode), (unsigned)s_gain_db, peak_l, peak_r, peak, rms,
                     live ? 1 : 0, send_pkt ? 1 : 0, (unsigned long)s_packets_sent);
        }
    }
}

esp_err_t app_wifi_mic_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }

    s_tx_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s_tx_sock < 0) {
        ESP_LOGE(TAG, "create tx socket failed");
        return ESP_FAIL;
    }
    int bcast = 1;
    setsockopt(s_tx_sock, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    s_rx_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s_rx_sock < 0) {
        ESP_LOGE(TAG, "create rx socket failed");
        return ESP_FAIL;
    }
    int reuse = 1;
    setsockopt(s_rx_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
    setsockopt(s_rx_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in bind_addr = {0};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(WIFI_MIC_CTRL_PORT);
    if (bind(s_rx_sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "bind ctrl port %d failed", WIFI_MIC_CTRL_PORT);
        return ESP_FAIL;
    }

    s_gain_db = bsp_mic_get_gain();

    xTaskCreatePinnedToCore(ctrl_rx_task, "wmic_ctrl", 4096, NULL, 5, NULL, 0);
    xTaskCreatePinnedToCore(audio_tx_task, "wmic_tx", 6144, NULL, 6, NULL, 1);

    ESP_LOGI(TAG, "Wi-Fi Mic service started (audio UDP %d, ctrl UDP %d)",
             WIFI_MIC_AUDIO_PORT, WIFI_MIC_CTRL_PORT);
    return ESP_OK;
}

void app_wifi_mic_get_status(wifi_mic_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->mic_ready = bsp_mic_is_ready();
    if (!s_lock) {
        out->gain_db = s_gain_db;
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->pc_connected = s_pc_connected;
    out->muted = s_muted;
    out->ptt_active = s_ptt_active;
    out->mode = s_mode;
    out->ch_mode = s_ch_mode;
    out->gain_db = s_gain_db;
    out->live_streaming = (!s_muted) && (s_mode == MIC_MODE_ALWAYS || s_ptt_active);
    out->peak_level = s_peak_level;
    out->rms_level = s_rms_level;
    out->peak_left = s_peak_left;
    out->peak_right = s_peak_right;
    out->packets_sent = s_packets_sent;
    strlcpy(out->pc_ip, s_pc_ip, sizeof(out->pc_ip));
    strlcpy(out->pc_host, s_pc_host, sizeof(out->pc_host));
    /* Copy VU ring oldest -> newest */
    for (int i = 0; i < WIFI_MIC_VU_BARS; i++) {
        out->vu_bars[i] = s_vu_bars[(s_vu_idx + i) % WIFI_MIC_VU_BARS];
    }
    xSemaphoreGive(s_lock);
}

void app_wifi_mic_set_muted(bool muted)
{
    if (s_muted == muted) return;
    s_muted = muted;
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"evt\":\"mute\",\"muted\":%s}", muted ? "true" : "false");
    send_json_event(buf, false);
}

void app_wifi_mic_toggle_mute(void)
{
    app_wifi_mic_set_muted(!s_muted);
}

void app_wifi_mic_set_mode(wifi_mic_mode_t mode)
{
    s_mode = mode;
    if (mode == MIC_MODE_ALWAYS) {
        s_ptt_active = false;
    }
}

void app_wifi_mic_toggle_mode(void)
{
    app_wifi_mic_set_mode(s_mode == MIC_MODE_ALWAYS ? MIC_MODE_PTT : MIC_MODE_ALWAYS);
}

void app_wifi_mic_set_ptt(bool active)
{
    if (s_ptt_active == active) return;
    s_ptt_active = active;
    if (s_mode == MIC_MODE_PTT) {
        char buf[64];
        snprintf(buf, sizeof(buf), "{\"evt\":\"ptt\",\"active\":%s}", active ? "true" : "false");
        send_json_event(buf, false);
    }
}

void app_wifi_mic_set_gain(uint8_t gain_db)
{
    if (gain_db > 36) gain_db = 36;
    s_gain_db = gain_db;
    (void)bsp_mic_set_gain(gain_db);
}

void app_wifi_mic_cycle_gain(void)
{
    uint8_t g = s_gain_db;
    if (g < 24) g = 24;
    else if (g < 30) g = 30;
    else if (g < 36) g = 36;
    else g = 18;
    app_wifi_mic_set_gain(g);
}

void app_wifi_mic_set_channel(mic_channel_mode_t ch)
{
    s_ch_mode = ch;
}

void app_wifi_mic_cycle_channel(void)
{
    mic_channel_mode_t next = (mic_channel_mode_t)((s_ch_mode + 1) % 3);
    app_wifi_mic_set_channel(next);
}
