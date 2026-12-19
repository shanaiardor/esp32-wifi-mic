#ifndef UI_WIFI_MIC_H
#define UI_WIFI_MIC_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ui_wifi_mic_init(void);
void ui_wifi_mic_refresh(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_WIFI_MIC_H */
