#include "bsp_cores3.h"

#include <esp_codec_dev.h>
#include <esp_codec_dev_defaults.h>
#include <esp_log.h>
#include <driver/i2s_std.h>
#include <driver/i2s_tdm.h>
#include <aw88298_dac.h>
#include <esp_ae_rate_cvt.h>
#include <es7210_adc.h>

/*
 * Audio path ported verbatim from xiaozhi-esp32 CoreS3:
 *   main/boards/m5stack/core-s3/cores3_audio_codec.cc
 *     - CreateDuplexChannels() : std TX 32-bit + TDM RX 4x16-bit
 *     - constructor            : esp_codec_dev interface wiring
 *     - EnableOutput()         : fs = {32 bit, 1 ch, 24 kHz}
 *     - Write()                : PCM16 * 65536 into int32 slot
 *
 * IDF 5.5.4 note: xiaozhi's audio_codec.h has an IDF6-only branch in its
 * Read()/Write() wrappers; we call esp_codec_dev directly so no IDF6 shim
 * is needed here. The I2S struct init uses designated initializers that
 * are valid in both IDF 5.x and 6.x.
 */

static const char *TAG = "bsp/audio";

#define AUDIO_CODEC_DMA_DESC_NUM  6
#define AUDIO_CODEC_DMA_FRAME_NUM 240

/* TDM RX: four 16-bit slots per frame; mic1 is slot 0, the reference
 * channel (when AUDIO_INPUT_REFERENCE) rides slot 1. */
#define BSP_MIC_TDM_SLOTS 4

static i2s_chan_handle_t s_tx_handle;
static i2s_chan_handle_t s_rx_handle;

static const audio_codec_data_if_t *s_data_if;
static const audio_codec_ctrl_if_t *s_out_ctrl_if;
static const audio_codec_ctrl_if_t *s_in_ctrl_if;
static const audio_codec_gpio_if_t *s_gpio_if;
static const audio_codec_if_t *s_out_codec_if;
static const audio_codec_if_t *s_in_codec_if;
static esp_codec_dev_handle_t s_output_dev;
static esp_codec_dev_handle_t s_input_dev;

static bool s_output_enabled;
static int s_volume_pct;
static bool s_muted;

/* --- I2S duplex channels (shared MCLK/BCLK/WS) ----------------------- */
static esp_err_t create_duplex_channels(void)
{
    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM,
        .dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    esp_err_t aerr = i2s_new_channel(&chan_cfg, &s_tx_handle, &s_rx_handle);
    if (aerr != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(aerr));
        return aerr;
    }

    /* TX: standard Philips, 32-bit slots, stereo (2 slots/frame).
     * Mono PCM16 is placed in the high half of one 32-bit slot. */
    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = BSP_AUDIO_SAMPLE_RATE_HZ,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_32BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_STD_SLOT_BOTH,
            .ws_width = I2S_DATA_BIT_WIDTH_32BIT,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false,
        },
        .gpio_cfg = {
            .mclk = BSP_PIN_MCLK,
            .bclk = BSP_PIN_BCLK,
            .ws = BSP_PIN_WS,
            .dout = BSP_PIN_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    /* RX: TDM 4x16-bit slots on the same MCLK/BCLK/WS. */
    i2s_tdm_config_t tdm_cfg = {
        .clk_cfg = {
            .sample_rate_hz = BSP_AUDIO_SAMPLE_RATE_HZ,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            .bclk_div = 8,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3,
            .ws_width = I2S_TDM_AUTO_WS_WIDTH,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = false,
            .big_endian = false,
            .bit_order_lsb = false,
            .skip_mask = false,
            .total_slot = I2S_TDM_AUTO_SLOT_NUM,
        },
        .gpio_cfg = {
            .mclk = BSP_PIN_MCLK,
            .bclk = BSP_PIN_BCLK,
            .ws = BSP_PIN_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = BSP_PIN_DIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    if ((aerr = i2s_channel_init_std_mode(s_tx_handle, &std_cfg)) != ESP_OK ||
        (aerr = i2s_channel_init_tdm_mode(s_rx_handle, &tdm_cfg)) != ESP_OK ||
        (aerr = i2s_channel_enable(s_tx_handle)) != ESP_OK ||
        (aerr = i2s_channel_enable(s_rx_handle)) != ESP_OK) {
        ESP_LOGE(TAG, "I2S channel config failed: %s", esp_err_to_name(aerr));
        return aerr;
    }

    ESP_LOGI(TAG, "duplex channels: TX std 32-bit / RX TDM 4x16 @ %u Hz, MCLK x256",
             BSP_AUDIO_SAMPLE_RATE_HZ);
    return ESP_OK;
}

/* --- esp_codec_dev interface wiring --------------------------------- */
static esp_err_t create_codec_interfaces(void)
{
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = s_rx_handle,
        .tx_handle = s_tx_handle,
    };
    s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (s_data_if == NULL) {
        return ESP_FAIL;
    }

    /* NOTE: esp_codec_dev's i2c_cfg.addr is the 8-bit form (it does >>1
     * internally). Use the official default macros, same as xiaozhi. */
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = I2C_NUM_1,
        .addr = AW88298_CODEC_DEFAULT_ADDR,
        .bus_handle = bsp_i2c_bus(),
    };
    s_out_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (s_out_ctrl_if == NULL) {
        return ESP_FAIL;
    }
    s_gpio_if = audio_codec_new_gpio();
    if (s_gpio_if == NULL) {
        return ESP_FAIL;
    }

    aw88298_codec_cfg_t aw88298_cfg = {
        .ctrl_if = s_out_ctrl_if,
        .gpio_if = s_gpio_if,
        .reset_pin = GPIO_NUM_NC,   /* hardware reset driven by AW9523 in P0-b */
        .hw_gain = {
            .pa_voltage = 5.0,
            .codec_dac_voltage = 3.3,
            .pa_gain = 1,
        },
    };
    s_out_codec_if = aw88298_codec_new(&aw88298_cfg);
    if (s_out_codec_if == NULL) {
        return ESP_FAIL;
    }

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = s_out_codec_if,
        .data_if = s_data_if,
    };
    s_output_dev = esp_codec_dev_new(&dev_cfg);
    if (s_output_dev == NULL) {
        return ESP_FAIL;
    }

    /* Input path: ES7210, mic1|mic2|mic3. Kept for parity with xiaozhi. */
    i2c_cfg.addr = ES7210_CODEC_DEFAULT_ADDR;
    s_in_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (s_in_ctrl_if == NULL) {
        return ESP_FAIL;
    }
    es7210_codec_cfg_t es7210_cfg = {
        .ctrl_if = s_in_ctrl_if,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3,
    };
    s_in_codec_if = es7210_codec_new(&es7210_cfg);
    if (s_in_codec_if == NULL) {
        return ESP_FAIL;
    }
    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
    dev_cfg.codec_if = s_in_codec_if;
    s_input_dev = esp_codec_dev_new(&dev_cfg);
    if (s_input_dev == NULL) {
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "codec interfaces created (AW88298 out / ES7210 in)");
    return ESP_OK;
}

/* --- Public API ------------------------------------------------------ */
esp_err_t bsp_audio_init(void)
{
    s_volume_pct = CONFIG_AUDIO_DEFAULT_VOLUME_PCT;
    s_muted = false;
    s_output_enabled = false;

    /* Fixed init order (review contract):
     * i2s_new_channel -> std TX init -> tdm RX init -> channel enable
     * -> codec_if new -> esp_codec_dev_new -> open -> set_vol */
    esp_err_t err = create_duplex_channels();
    if (err != ESP_OK) return err;
    err = create_codec_interfaces();
    if (err != ESP_OK) return err;

    /* Open the output device now so the amp is ready before any phrase. */
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 32,
        .channel = 1,
        .channel_mask = 0,
        .sample_rate = BSP_AUDIO_SAMPLE_RATE_HZ,
        .mclk_multiple = 0,
    };
    err = esp_codec_dev_open(s_output_dev, &fs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "codec open failed: %s", esp_err_to_name(err));
        return err;
    }
    s_output_enabled = true;
    err = esp_codec_dev_set_out_vol(s_output_dev, s_volume_pct);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "codec set volume failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "output open: 32-bit/1ch/24kHz, vol=%d%%", s_volume_pct);
    return ESP_OK;
}

esp_err_t bsp_audio_play_pcm16(const int16_t *samples, size_t count)
{
    if (!s_output_enabled || samples == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* PCM16 -> int32 high half, same as xiaozhi Write(). A stack buffer
     * sized to one DMA frame keeps the conversion off the heap. */
    int32_t frame[AUDIO_CODEC_DMA_FRAME_NUM];
    size_t written = 0;
    while (written < count) {
        size_t chunk = count - written;
        if (chunk > AUDIO_CODEC_DMA_FRAME_NUM) {
            chunk = AUDIO_CODEC_DMA_FRAME_NUM;
        }
        for (size_t i = 0; i < chunk; ++i) {
            frame[i] = (int32_t)samples[written + i] * 65536;
        }
        int ret = esp_codec_dev_write(s_output_dev, frame, chunk * sizeof(int32_t));
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "esp_codec_dev_write failed: %d", ret);
            return ESP_FAIL;
        }
        written += chunk;
    }
    return ESP_OK;
}

esp_err_t bsp_audio_set_volume_pct(int percent)
{
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    s_volume_pct = percent;
    if (s_output_enabled) {
        esp_err_t err = esp_codec_dev_set_out_vol(s_output_dev, percent);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "codec set volume failed: %s", esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

esp_err_t bsp_audio_set_muted(bool muted)
{
    s_muted = muted;
    /* Mute via volume 0 rather than closing the device — closing/reopening
     * mid-stream causes pops. Volume 0 is a codec register write. */
    if (s_output_enabled) {
        esp_err_t err = esp_codec_dev_set_out_vol(s_output_dev, muted ? 0 : s_volume_pct);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "codec set mute failed: %s", esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

int bsp_audio_volume_pct(void)
{
    return s_volume_pct;
}

bool bsp_audio_muted(void)
{
    return s_muted;
}

/* ------------------------------------------------------------------ */
/* Microphone capture (ES7210 via the shared TDM RX channel)           */
/* ------------------------------------------------------------------ */
/*
 * Ported from xiaozhi-esp32 CoreS3 EnableInput()/Read() plus the
 * AudioService input resampler:
 *
 *   EnableInput(): esp_codec_dev_open(input_dev, {16 bit, 4 ch,
 *                  mask ch0, 24 kHz}) + set_in_channel_gain(ch0, 30 dB)
 *   Read():        esp_codec_dev_read(input_dev, dest, samples * 2)
 *   AudioService:  esp_ae_rate_cvt 24 kHz -> 16 kHz mono (complexity 2)
 *
 * The previous implementation read the I2S channel directly and did a
 * hand-rolled linear 3:2 resample. The official path keeps ES7210
 * register configuration inside esp_codec_dev (which sets the TDM slot
 * mask / total_slot from channel_mask/channel) and uses the same AFE
 * resampler the xiaozhi voice pipeline uses, so the 16 kHz frame the
 * wake-word / listen paths consume matches upstream byte-for-byte.
 */
#define BSP_MIC_INPUT_GAIN_DB 30.0f
#define BSP_MIC_RESAMPLE_COMPLEXITY 2

static bool s_mic_open;
static esp_ae_rate_cvt_handle_t s_resampler;

esp_err_t bsp_audio_mic_open(uint32_t sample_rate_hz)
{
    if (s_input_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Same fs as xiaozhi CoreS3 EnableInput(true): 4 TDM 16-bit slots,
     * only channel 0 (mic1) selected on the data interface. */
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = BSP_MIC_TDM_SLOTS,
        .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0),
        .sample_rate = BSP_AUDIO_SAMPLE_RATE_HZ,
        .mclk_multiple = 0,
    };
    int ret = esp_codec_dev_open(s_input_dev, &fs);
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "mic open failed: %d", ret);
        return ESP_FAIL;
    }
    ret = esp_codec_dev_set_in_channel_gain(
        s_input_dev, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0), BSP_MIC_INPUT_GAIN_DB);
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "mic gain set failed: %d", ret);
    }

    /* 24 kHz -> 16 kHz mono, same config as xiaozhi AudioService
     * (RATE_CVT_CFG(..., ESP_AUDIO_MONO, complexity 2, SPEED)). */
    esp_ae_rate_cvt_cfg_t cvt_cfg = {
        .src_rate = BSP_AUDIO_SAMPLE_RATE_HZ,
        .dest_rate = BSP_MIC_SAMPLE_RATE_HZ,
        .channel = 1,
        .bits_per_sample = 16,
        .complexity = BSP_MIC_RESAMPLE_COMPLEXITY,
        .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,
    };
    if (esp_ae_rate_cvt_open(&cvt_cfg, &s_resampler) != ESP_AE_ERR_OK) {
        ESP_LOGE(TAG, "mic resampler open failed");
        esp_codec_dev_close(s_input_dev);
        return ESP_FAIL;
    }
    (void)sample_rate_hz; /* callers always request BSP_MIC_SAMPLE_RATE_HZ */
    s_mic_open = true;
    ESP_LOGI(TAG, "mic open: ES7210 4ch TDM 24 kHz -> 16 kHz (esp_codec_dev)");
    return ESP_OK;
}

/*
 * Read up to `max_samples` mono s16 samples at 16 kHz. Each call pulls
 * enough 24 kHz TDM frames from esp_codec_dev to feed the 3:2 resampler.
 *
 * The TDM slot_mask configured in bsp_audio_mic_open() selects only slot 0
 * (mic1), so esp_codec_dev_read() returns that slot's samples already
 * de-interleaved — `frames` 16-bit mono samples for `frames * 2` bytes, the
 * same contract xiaozhi's CoreS3AudioCodec::Read() relies on.
 */
esp_err_t bsp_audio_mic_read(int16_t *out, size_t max_samples, size_t *out_count)
{
    if (out == NULL || out_count == NULL) return ESP_ERR_INVALID_ARG;
    *out_count = 0;
    if (!s_mic_open || s_input_dev == NULL) return ESP_ERR_INVALID_STATE;

    /* Frames needed so the resampler can produce max_samples at 2/3. */
    size_t frames = (max_samples * 3) / 2 + 2;
    if (frames > 480) frames = 480;
    static int16_t mono[480];
    int ret = esp_codec_dev_read(s_input_dev, mono,
                                 (int)(frames * sizeof(int16_t)));
    if (ret != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }

    uint32_t in_samples = (uint32_t)frames;
    uint32_t out_samples = 0;
    esp_ae_err_t aerr = esp_ae_rate_cvt_get_max_out_sample_num(
        s_resampler, in_samples, &out_samples);
    if (aerr != ESP_AE_ERR_OK) {
        return ESP_FAIL;
    }
    uint32_t cap = (uint32_t)max_samples;
    if (out_samples > cap) out_samples = cap;
    uint32_t produced = out_samples;
    aerr = esp_ae_rate_cvt_process(s_resampler, (esp_ae_sample_t)mono,
                                   in_samples, (esp_ae_sample_t)out, &produced);
    if (aerr != ESP_AE_ERR_OK) {
        return ESP_FAIL;
    }
    *out_count = produced;
    return ESP_OK;
}
