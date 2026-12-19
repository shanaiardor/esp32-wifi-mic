#include "bsp_mic.h"
#include "bsp_i2c.h"
#include "board_config.h"
#include "driver/i2s_std.h"
#include "driver/i2c_master.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "esp_check.h"

static const char *TAG = "bsp_mic";

static i2s_chan_handle_t s_rx_chan = NULL;
static const audio_codec_data_if_t *s_data_if = NULL;
static const audio_codec_ctrl_if_t *s_ctrl_if = NULL;
static const audio_codec_if_t *s_codec_if = NULL;
static esp_codec_dev_handle_t s_rec_dev = NULL;
static uint8_t s_gain_db = 30;
static bool s_mic_ready = false;

static uint8_t probe_es7210_addr_8bit(i2c_master_bus_handle_t bus)
{
    static const uint8_t addrs_7bit[] = { 0x40, 0x41, 0x42, 0x43 };
    for (size_t i = 0; i < sizeof(addrs_7bit); i++) {
        if (i2c_master_probe(bus, addrs_7bit[i], 50) == ESP_OK) {
            ESP_LOGI(TAG, "Detected ES7210 at I2C 7-bit addr 0x%02X (8-bit 0x%02X)",
                     addrs_7bit[i], (unsigned)(addrs_7bit[i] << 1));
            return (uint8_t)(addrs_7bit[i] << 1);
        }
    }
    ESP_LOGW(TAG, "ES7210 probe did not ACK on 0x40..0x43, falling back to default 0x80");
    return ES7210_CODEC_DEFAULT_ADDR;
}

esp_err_t bsp_mic_init(uint8_t gain_db)
{
    if (gain_db > 36) gain_db = 36;
    s_gain_db = gain_db;

    /* Ensure speaker PA is disabled to avoid noise/feedback during mic capture */
    (void)bsp_exio_set_level(EXIO_PIN_NS_MODE, false);

    i2c_master_bus_handle_t bus0 = bsp_i2c_get_bus0_handle();
    ESP_RETURN_ON_FALSE(bus0 != NULL, ESP_ERR_INVALID_STATE, TAG, "I2C0 bus not initialized");

    uint8_t addr_8bit = probe_es7210_addr_8bit(bus0);

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(AUDIO_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = MIC_FRAME_SAMPLES;
    chan_cfg.auto_clear = false;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_rx_chan), TAG, "i2s_new_channel failed");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MIC_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = PIN_I2S_MCLK,
            .bclk = PIN_I2S_BCLK,
            .ws = PIN_I2S_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = PIN_I2S_DIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_chan, &std_cfg), TAG, "i2s std init failed");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx_chan), TAG, "i2s enable failed");

    audio_codec_i2s_cfg_t i2s_data_cfg = {
        .port = AUDIO_I2S_PORT,
        .rx_handle = s_rx_chan,
    };
    s_data_if = audio_codec_new_i2s_data(&i2s_data_cfg);
    ESP_RETURN_ON_FALSE(s_data_if != NULL, ESP_FAIL, TAG, "audio_codec_new_i2s_data failed");

    audio_codec_i2c_cfg_t i2c_ctrl_cfg = {
        .port = SYS_I2C_PORT,
        .addr = addr_8bit,
        .bus_handle = bus0,
    };
    s_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_ctrl_cfg);
    ESP_RETURN_ON_FALSE(s_ctrl_if != NULL, ESP_FAIL, TAG, "audio_codec_new_i2c_ctrl failed");

    es7210_codec_cfg_t es7210_cfg = {
        .ctrl_if = s_ctrl_if,
        .master_mode = false,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
        .mclk_div = 256,
    };
    s_codec_if = es7210_codec_new(&es7210_cfg);
    ESP_RETURN_ON_FALSE(s_codec_if != NULL, ESP_FAIL, TAG, "es7210_codec_new failed");

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = s_codec_if,
        .data_if = s_data_if,
    };
    s_rec_dev = esp_codec_dev_new(&dev_cfg);
    ESP_RETURN_ON_FALSE(s_rec_dev != NULL, ESP_FAIL, TAG, "esp_codec_dev_new failed");

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .sample_rate = MIC_SAMPLE_RATE,
        .mclk_multiple = I2S_MCLK_MULTIPLE_256,
    };
    int ret = esp_codec_dev_open(s_rec_dev, &fs);
    ESP_RETURN_ON_FALSE(ret == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "esp_codec_dev_open failed (%d)", ret);

    (void)esp_codec_dev_set_in_gain(s_rec_dev, (float)s_gain_db);
    s_mic_ready = true;
    ESP_LOGI(TAG, "ES7210 mic ready (%dHz, 16-bit stereo I2S, gain=%udB, addr=0x%02X)",
             MIC_SAMPLE_RATE, s_gain_db, addr_8bit);
    return ESP_OK;
}

esp_err_t bsp_mic_read_stereo(int16_t *stereo_buf, size_t frames)
{
    if (!s_mic_ready || !s_rec_dev || !stereo_buf || frames == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    int bytes = (int)(frames * 2 * sizeof(int16_t));
    int ret = esp_codec_dev_read(s_rec_dev, stereo_buf, bytes);
    return (ret == ESP_CODEC_DEV_OK) ? ESP_OK : ESP_FAIL;
}

esp_err_t bsp_mic_set_gain(uint8_t gain_db)
{
    if (gain_db > 36) gain_db = 36;
    s_gain_db = gain_db;
    if (s_mic_ready && s_rec_dev) {
        int ret = esp_codec_dev_set_in_gain(s_rec_dev, (float)s_gain_db);
        ESP_LOGI(TAG, "Set ES7210 gain=%udB (ret=%d)", s_gain_db, ret);
        return (ret == ESP_CODEC_DEV_OK) ? ESP_OK : ESP_FAIL;
    }
    return ESP_OK;
}

uint8_t bsp_mic_get_gain(void)
{
    return s_gain_db;
}

bool bsp_mic_is_ready(void)
{
    return s_mic_ready;
}
