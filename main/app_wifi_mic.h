#ifndef APP_WIFI_MIC_H
#define APP_WIFI_MIC_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "bsp_mic.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_MIC_AUDIO_PORT     55100
#define WIFI_MIC_CTRL_PORT      55101
#define WIFI_MIC_VU_BARS        24

typedef enum {
    MIC_MODE_ALWAYS = 0,   /* Continuous stream (toggle mute) */
    MIC_MODE_PTT = 1,      /* Push-to-talk (hold button/screen) */
} wifi_mic_mode_t;

typedef struct {
    bool mic_ready;
    bool pc_connected;
    bool live_streaming;
    bool muted;
    bool ptt_active;
    wifi_mic_mode_t mode;
    mic_channel_mode_t ch_mode;
    uint8_t gain_db;
    uint16_t peak_level;
    uint16_t rms_level;
    uint16_t peak_left;
    uint16_t peak_right;
    uint32_t packets_sent;
    char pc_ip[16];
    char pc_host[24];
    uint8_t vu_bars[WIFI_MIC_VU_BARS];
} wifi_mic_status_t;

esp_err_t app_wifi_mic_init(void);
void app_wifi_mic_get_status(wifi_mic_status_t *out);

void app_wifi_mic_set_muted(bool muted);
void app_wifi_mic_toggle_mute(void);
void app_wifi_mic_set_mode(wifi_mic_mode_t mode);
void app_wifi_mic_toggle_mode(void);
void app_wifi_mic_set_ptt(bool active);
void app_wifi_mic_cycle_gain(void);
void app_wifi_mic_set_gain(uint8_t gain_db);
void app_wifi_mic_cycle_channel(void);
void app_wifi_mic_set_channel(mic_channel_mode_t ch);

#ifdef __cplusplus
}
#endif

#endif /* APP_WIFI_MIC_H */
