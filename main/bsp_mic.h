#ifndef BSP_MIC_H
#define BSP_MIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MIC_SAMPLE_RATE         16000
#define MIC_FRAME_SAMPLES       320   /* 20 ms per frame @ 16 kHz */

typedef enum {
    MIC_CH_MIX = 0,
    MIC_CH_LEFT,
    MIC_CH_RIGHT,
} mic_channel_mode_t;

esp_err_t bsp_mic_init(uint8_t gain_db);
esp_err_t bsp_mic_read_stereo(int16_t *stereo_buf, size_t frames);
esp_err_t bsp_mic_set_gain(uint8_t gain_db);
uint8_t bsp_mic_get_gain(void);
bool bsp_mic_is_ready(void);

#ifdef __cplusplus
}
#endif

#endif /* BSP_MIC_H */
