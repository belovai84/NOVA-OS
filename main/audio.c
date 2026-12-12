/* Board I2S and codec configuration adapted from Waveshare's Apache-2.0 factory example. */
#include "audio.h"
#include "wake.h"
#include "gemini.h"
#include <stdbool.h>
#include <stdatomic.h>
#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define I2S_MCK_PIN 19
#define I2S_BCK_PIN 20
#define I2S_LRCK_PIN 22
#define I2S_DOUT_PIN 23
#define I2S_DIN_PIN 21
#define PA_CTRL_PIN 15
#define INPUT_SAMPLE_RATE 16000
#define OUTPUT_SAMPLE_RATE 16000

static i2s_chan_handle_t tx_handle, rx_handle;
static esp_codec_dev_handle_t output_dev, input_dev;
static const audio_codec_data_if_t *data_if_;
static const audio_codec_ctrl_if_t *out_ctrl_if_, *in_ctrl_if_;
static const audio_codec_if_t *out_codec_if_, *in_codec_if_;
static const audio_codec_gpio_if_t *gpio_if_;
static atomic_bool output_ready, input_ready;
static atomic_bool ringing, measuring;
static atomic_uint mic_peak;
static atomic_uint speaker_volume = 82;
static TaskHandle_t audio_task;

static bool init_codec(i2c_master_bus_handle_t bus_handle)
{
    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = 4,
        .dma_frame_num = 160,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    if (i2s_new_channel(&chan_cfg, &tx_handle, &rx_handle) != ESP_OK) { return false; }

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)OUTPUT_SAMPLE_RATE,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256},
        .slot_cfg = {.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT, .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO, .slot_mode = I2S_SLOT_MODE_STEREO, .slot_mask = I2S_STD_SLOT_BOTH, .ws_width = I2S_DATA_BIT_WIDTH_16BIT, .ws_pol = false, .bit_shift = true, .left_align = true, .big_endian = false, .bit_order_lsb = false},
        .gpio_cfg = {.mclk = (gpio_num_t)I2S_MCK_PIN, .bclk = (gpio_num_t)I2S_BCK_PIN, .ws = (gpio_num_t)I2S_LRCK_PIN, .dout = (gpio_num_t)I2S_DOUT_PIN, .din = I2S_GPIO_UNUSED, .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false}}};

    i2s_tdm_config_t tdm_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)INPUT_SAMPLE_RATE,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            .bclk_div = 8,
        },
        .slot_cfg = {.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT, .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO, .slot_mode = I2S_SLOT_MODE_STEREO, .slot_mask = I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3, .ws_width = I2S_TDM_AUTO_WS_WIDTH, .ws_pol = false, .bit_shift = true, .left_align = false, .big_endian = false, .bit_order_lsb = false, .skip_mask = false, .total_slot = I2S_TDM_AUTO_SLOT_NUM},
        .gpio_cfg = {.mclk = (gpio_num_t)I2S_MCK_PIN, .bclk = (gpio_num_t)I2S_BCK_PIN, .ws = (gpio_num_t)I2S_LRCK_PIN, .dout = I2S_GPIO_UNUSED, .din = (gpio_num_t)I2S_DIN_PIN, .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false}}};

    if (i2s_channel_init_std_mode(tx_handle, &std_cfg) != ESP_OK) { return false; }
    if (i2s_channel_init_tdm_mode(rx_handle, &tdm_cfg) != ESP_OK) { return false; }
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = rx_handle,
        .tx_handle = tx_handle,
    };
    data_if_ = audio_codec_new_i2s_data(&i2s_cfg);
    if (!data_if_) { return false; }

    audio_codec_i2c_cfg_t i2c_cfg = {
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = bus_handle,
    };
    out_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (!out_ctrl_if_) { return false; }

    gpio_if_ = audio_codec_new_gpio();
    if (!gpio_if_) { return false; }

    es8311_codec_cfg_t es8311_cfg = {};
    es8311_cfg.ctrl_if = out_ctrl_if_;
    es8311_cfg.gpio_if = gpio_if_;
    es8311_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    es8311_cfg.pa_pin = PA_CTRL_PIN;
    es8311_cfg.use_mclk = true;
    es8311_cfg.hw_gain.pa_voltage = 5.0;
    es8311_cfg.hw_gain.codec_dac_voltage = 3.3;
    out_codec_if_ = es8311_codec_new(&es8311_cfg);
    if (!out_codec_if_) { return false; }

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = out_codec_if_,
        .data_if = data_if_,
    };
    output_dev = esp_codec_dev_new(&dev_cfg);
    if (!output_dev) { return false; }

    i2c_cfg.addr = ES7210_CODEC_DEFAULT_ADDR;
    in_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (!in_ctrl_if_) { return false; }

    es7210_codec_cfg_t es7210_cfg = {};
    es7210_cfg.ctrl_if = in_ctrl_if_;
    es7210_cfg.mic_selected = ES7120_SEL_MIC1 | ES7120_SEL_MIC2 | ES7120_SEL_MIC3 | ES7120_SEL_MIC4;
    in_codec_if_ = es7210_codec_new(&es7210_cfg);
    if (!in_codec_if_) { return false; }

    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
    dev_cfg.codec_if = in_codec_if_;
    input_dev = esp_codec_dev_new(&dev_cfg);
    if (!input_dev) { return false; }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 1,
        .channel_mask = 0,
        .sample_rate = (uint32_t)OUTPUT_SAMPLE_RATE,
        .mclk_multiple = 0,
    };
    if (esp_codec_dev_open(output_dev, &fs) != ESP_CODEC_DEV_OK) { return false; }
    if (esp_codec_dev_set_out_vol(output_dev, speaker_volume) != ESP_CODEC_DEV_OK) { return false; }


    output_ready = true;

    fs.bits_per_sample = 16;
    fs.channel = 4;
    fs.channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0);//MIC1
    fs.sample_rate = (uint32_t)INPUT_SAMPLE_RATE;
    fs.mclk_multiple = 0;


    if (esp_codec_dev_open(input_dev, &fs) != ESP_CODEC_DEV_OK) { return false; }
    if (esp_codec_dev_set_in_channel_gain(input_dev, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0), 30) != ESP_CODEC_DEV_OK) { return false; }

    input_ready = true;
    return true;
}

static void audio_loop(void *arg)
{
    if (!init_codec(arg)) {
        ESP_LOGE("nova_audio", "Codec initialization incomplete");
    }
    ESP_LOGI("nova_audio", "Speaker: %d, microphone: %d", (int)output_ready, (int)input_ready);
    int16_t pcm[320];
    bool fed_wake = false;
    unsigned applied = speaker_volume;
    while (true) {
        unsigned requested = speaker_volume;
        if (output_ready && requested != applied) {
            applied = requested;
            if (esp_codec_dev_set_out_vol(output_dev, requested) != ESP_CODEC_DEV_OK) {
                ESP_LOGW("nova_audio", "Could not apply speaker volume");
            }
        }
        if (ringing && output_ready) {
            if (fed_wake) nova_wake_reset_capture();
            fed_wake = false;
            for (unsigned block = 0; block < 40 && ringing && applied == speaker_volume; ++block) {
                for (unsigned i = 0; i < 320; ++i) {
                    pcm[i] = block < 12 ? ((i / 10) % 2 ? 4800 : -4800) : 0;
                }
                if (esp_codec_dev_write(output_dev, pcm, sizeof(pcm)) != ESP_CODEC_DEV_OK) {
                    ESP_LOGE("nova_audio", "Speaker write failed");
                    output_ready = false;
                    break;
                }
            }
        } else if (nova_gemini_speaking() && output_ready) {
            if (fed_wake) nova_wake_reset_capture();
            fed_wake = false;
            size_t bytes = nova_gemini_play(pcm, sizeof(pcm) / sizeof(pcm[0]));
            if (bytes && esp_codec_dev_write(output_dev, pcm, bytes) != ESP_CODEC_DEV_OK) {
                ESP_LOGE("nova_audio", "Gemini playback failed");
                nova_gemini_stop();
            }
        } else if ((measuring || nova_wake_active() || nova_gemini_listening()) && input_ready) {
            if (esp_codec_dev_read(input_dev, pcm, sizeof(pcm)) != ESP_CODEC_DEV_OK) {
                ESP_LOGE("nova_audio", "Microphone read failed");
                input_ready = false;
                continue;
            }
            if (nova_gemini_listening()) {
                if (fed_wake) nova_wake_reset_capture();
                fed_wake = false;
                nova_gemini_record(pcm, sizeof(pcm) / sizeof(pcm[0]));
            } else if (nova_wake_active() && !nova_gemini_speaking()) {
                nova_wake_feed(pcm, sizeof(pcm) / sizeof(pcm[0]));
                fed_wake = true;
            }
            unsigned peak = 0;
            for (unsigned i = 0; i < 320; ++i) {
                unsigned amplitude = pcm[i] < 0 ? -pcm[i] : pcm[i];
                if (amplitude > peak) {
                    peak = amplitude;
                }
            }
            unsigned previous = mic_peak;
            previous = previous * 9 / 10;
            mic_peak = peak > previous ? peak : previous;
        } else {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
    }
}

void nova_audio_init(i2c_master_bus_handle_t bus)
{
    if (bus) {
        xTaskCreate(audio_loop, "nova_audio", 4096, bus, 4, &audio_task);
    }
}

void nova_audio_alarm(bool enabled)
{
    ringing = enabled;
    if (audio_task) {
        xTaskNotifyGive(audio_task);
    }
}

void nova_audio_meter(bool enabled)
{
    measuring = enabled;
    mic_peak = 0;
    if (audio_task) {
        xTaskNotifyGive(audio_task);
    }
}

int nova_audio_peak(void)
{
    return input_ready ? (int)mic_peak : -1;
}


void nova_audio_notify(void)
{
    if (audio_task) xTaskNotifyGive(audio_task);
}


void nova_audio_volume(unsigned percent)
{
    speaker_volume = percent > 100 ? 100 : percent;
    nova_audio_notify();
}
