#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "nvs_flash.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_timer.h"

#include "board_config.h"
#include "bsp_i2c.h"
#include "bsp_display.h"
#include "bsp_power.h"
#include "bsp_rtc.h"
#include "bsp_imu.h"
#include "bsp_mic.h"
#include "app_settings.h"
#include "app_wifi_ntp.h"
#include "app_portal.h"
#include "app_wifi_mic.h"
#include "terminal_fonts.h"
#include "ui_wifi_mic.h"

static const char *TAG = "main";

static void app_main_loop_task(void *arg)
{
    (void)arg;
    bool prev_boot_pressed = false;
    int64_t last_bat_ms = 0;

    for (;;) {
        int64_t now_ms = esp_timer_get_time() / 1000LL;

        /* Instant BOOT button handling for PTT or Mute toggle */
        bool boot_pressed = (gpio_get_level(PIN_BOOT_BTN) == 0);
        if (boot_pressed != prev_boot_pressed) {
            prev_boot_pressed = boot_pressed;
            wifi_mic_status_t st;
            app_wifi_mic_get_status(&st);
            if (st.mode == MIC_MODE_PTT) {
                app_wifi_mic_set_ptt(boot_pressed);
                bsp_display_reset_idle_timer();
                if (bsp_display_is_sleeping()) {
                    bsp_display_sleep(false);
                }
            } else if (boot_pressed) {
                app_wifi_mic_toggle_mute();
                bsp_display_reset_idle_timer();
                if (bsp_display_is_sleeping()) {
                    bsp_display_sleep(false);
                }
            }
        }

        /* PWR button handling via bsp_power */
        bsp_btn_event_t evt = bsp_power_poll_buttons();
        if (evt == BTN_EVT_PWR_SHORT) {
            bool sleeping = bsp_display_is_sleeping();
            bsp_display_sleep(!sleeping);
            if (sleeping) {
                bsp_display_reset_idle_timer();
            }
        } else if (evt == BTN_EVT_PWR_LONG) {
            ESP_LOGW(TAG, "PWR long press -> shutdown");
            bsp_power_shutdown();
        }

        /* Refresh battery reading every 2 seconds */
        if (now_ms - last_bat_ms >= 2000) {
            last_bat_ms = now_ms;
            bsp_power_sample_battery();
        }

        /* Refresh UI (~20 Hz for snappy VU meter) */
        if (!bsp_display_is_sleeping()) {
            ui_wifi_mic_refresh();
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void app_main(void)
{
    bsp_display_early_bl_off();
    ESP_LOGI(TAG, "=== ESP32-S3 Wi-Fi Microphone (V2 Rev1.1) ===");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* Lock CPU at 240MHz for low-latency audio + smooth VU UI */
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 240,
        .light_sleep_enable = false,
    };
    (void)esp_pm_configure(&pm_cfg);
#endif

    ESP_ERROR_CHECK(bsp_i2c_init());
    ESP_ERROR_CHECK(bsp_exio_init());
    ESP_ERROR_CHECK(bsp_power_init());
    bsp_power_sample_battery();

    /* Load saved settings (auto-migrates Wi-Fi from aiterm / deskclock NVS) */
    ESP_ERROR_CHECK(app_settings_init());
    app_settings_t cfg;
    app_settings_get(&cfg);

    /* Ensure BOOT button GPIO is configured as input with pull-up */
    gpio_config_t boot_cfg = {
        .pin_bit_mask = (1ULL << PIN_BOOT_BTN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    (void)gpio_config(&boot_cfg);

    /* Initialize display & Chinese font */
    disp_rot_t init_rot = (cfg.locked_rot == DISP_ROT_270) ? DISP_ROT_270 : DISP_ROT_90;
    ESP_ERROR_CHECK(bsp_display_init(init_rot));
    bsp_display_set_brightness(cfg.brightness);
    (void)bsp_font_cn_init();

    /* Initialize ES7210 microphone ADC */
    esp_err_t mic_err = bsp_mic_init(30);
    if (mic_err != ESP_OK) {
        ESP_LOGE(TAG, "ES7210 init failed: %s", esp_err_to_name(mic_err));
    }

    /* Initialize UI */
    ESP_ERROR_CHECK(ui_wifi_mic_init());
    bsp_display_fade_in(cfg.brightness, 220);

    /* Initialize Wi-Fi (keep low_power=false for minimal UDP audio jitter) */
    ESP_ERROR_CHECK(app_wifi_ntp_init());
    app_wifi_set_low_power(false);
    (void)app_portal_start_http();
    if (cfg.wifi_ssid[0] == '\0') {
        (void)app_wifi_start_portal();
    }

    /* Start UDP Wi-Fi Mic streaming service */
    ESP_ERROR_CHECK(app_wifi_mic_init());

    xTaskCreatePinnedToCore(app_main_loop_task, "ui_loop", 4096, NULL, 3, NULL, 1);
}
