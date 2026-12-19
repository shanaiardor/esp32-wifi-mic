#ifndef APP_PORTAL_H
#define APP_PORTAL_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t app_portal_start_http(void);
esp_err_t app_portal_start(void);
void app_portal_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_PORTAL_H */
