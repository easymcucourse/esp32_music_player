#include "audio_output.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "audio_visualizer.h"
#include "easy_uacx.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "i2s_output.h"

#define CX31993_VID 0x06CB
#define CX31993_PID 0x1594
#define CX31993_WINDOWS_50PCT_DB256 ((int16_t)0xF580)

#define OUTPUT_BLOCK_FRAMES 256U
#define DEFAULT_SAMPLE_RATE 48000U
#define USB_PLAYBACK_CHANNELS 2U
#define USB_WRITE_TIMEOUT_MS 1000U
#define VOLUME_PERMILLE_MAX 1000U

static const char *TAG = "audio_output";

static SemaphoreHandle_t s_output_mutex;
static euacx_port_t *s_port;
static bool s_usb_connected;
static euacx_info_t s_usb_info;
static bool s_stream_active;
static uint8_t s_usb_bit_resolution;
static uint32_t s_sample_rate;
static uint32_t s_usb_sample_rate;
static uint32_t s_usb_source_rate;
static uint32_t s_usb_failed_source_rate;

static int32_t scale_sample_q31(int32_t sample, unsigned volume_permille)
{
    int64_t scaled = (int64_t)sample * (int64_t)volume_permille;
    /* Round symmetrically instead of truncating low-level samples. */
    scaled += scaled >= 0 ? (int64_t)VOLUME_PERMILLE_MAX / 2
                          : -(int64_t)VOLUME_PERMILLE_MAX / 2;
    return (int32_t)(scaled / (int64_t)VOLUME_PERMILLE_MAX);
}

static bool rate_list_contains(const euacx_rate_list_t *list, uint32_t rate)
{
    for (uint8_t i = 0; i < list->num_rates && i < EUACX_MAX_RATES; ++i) {
        if (list->rates[i] == rate) {
            return true;
        }
    }
    return false;
}

static uint8_t select_bits_for_rate(const euacx_info_t *info, uint32_t rate)
{
    /* Prefer 24-bit, then 16-bit, then 32-bit. */
    if (rate_list_contains(&info->pcm[1], rate)) {
        return 24;
    }
    if (rate_list_contains(&info->pcm[0], rate)) {
        return 16;
    }
    if (rate_list_contains(&info->pcm[2], rate)) {
        return 32;
    }
    return 0;
}

static void on_usb_connected(euacx_port_t *port, const euacx_info_t *info,
                             void *user)
{
    (void)user;
    ESP_LOGI(TAG,
             "USB DAC connected: VID=0x%04X PID=0x%04X driver='%s' "
             "product='%s' speed=%s verified=%d",
             info->vid, info->pid,
             info->driver != NULL ? info->driver : "generic",
             info->product,
             info->speed == EUACX_SPEED_HS ? "HS" : "FS",
             info->verified ? 1 : 0);

    if (info->has_mute) {
        const esp_err_t err = euacx_set_mute(port, false);
        ESP_LOGI(TAG, "USB DAC unmute: %s", esp_err_to_name(err));
    }
    if (info->has_volume && info->vid == CX31993_VID &&
        info->pid == CX31993_PID) {
        const esp_err_t err =
            euacx_set_volume(port, CX31993_WINDOWS_50PCT_DB256);
        ESP_LOGI(TAG, "CX31993 initial volume -10.50 dB: %s",
                 esp_err_to_name(err));
    }

    xSemaphoreTake(s_output_mutex, portMAX_DELAY);
    s_usb_info = *info;
    s_usb_connected = true;
    s_usb_failed_source_rate = 0;
    xSemaphoreGive(s_output_mutex);
}

static void on_usb_disconnected(euacx_port_t *port, uint32_t conn_id,
                                void *user)
{
    (void)port;
    (void)user;
    ESP_LOGW(TAG, "USB DAC disconnected (conn_id=%" PRIu32 "); falling back to I2S",
             conn_id);

    xSemaphoreTake(s_output_mutex, portMAX_DELAY);
    s_usb_connected = false;
    s_usb_failed_source_rate = 0;
    xSemaphoreGive(s_output_mutex);
}

static void on_usb_stream_stopped(euacx_port_t *port,
                                  euacx_stop_reason_t reason,
                                  esp_err_t err, void *user)
{
    (void)port;
    (void)user;
    ESP_LOGI(TAG, "USB DAC stream stopped: reason=%d err=%s",
             (int)reason, esp_err_to_name(err));

    if (reason == EUACX_STOP_CLOSED) {
        return;
    }

    xSemaphoreTake(s_output_mutex, portMAX_DELAY);
    s_stream_active = false;
    s_usb_bit_resolution = 0;
    s_usb_sample_rate = 0;
    s_usb_source_rate = 0;
    xSemaphoreGive(s_output_mutex);
}

/* Must be called with s_output_mutex held, and ONLY from the playback task
 * that owns the push stream. */
static esp_err_t ensure_usb_stream_locked(uint32_t sample_rate)
{
    if (s_port == NULL || sample_rate == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    if (!s_usb_connected) {
        if (s_stream_active) {
            (void)euacx_stream_close(s_port);
            s_stream_active = false;
            s_usb_bit_resolution = 0;
            s_usb_sample_rate = 0;
            s_usb_source_rate = 0;
        }
        return ESP_ERR_INVALID_STATE;
    }

    if (s_stream_active && s_usb_source_rate == sample_rate) {
        return ESP_OK;
    }

    if (s_stream_active) {
        (void)euacx_stream_close(s_port);
        s_stream_active = false;
        s_usb_bit_resolution = 0;
        s_usb_sample_rate = 0;
        s_usb_source_rate = 0;
    }

    if (s_usb_failed_source_rate == sample_rate) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    const uint8_t bits = select_bits_for_rate(&s_usb_info, sample_rate);
    if (bits == 0) {
        ESP_LOGW(TAG,
                 "USB DAC '%s' does not support %" PRIu32 " Hz; keeping I2S",
                 s_usb_info.driver != NULL ? s_usb_info.driver : "generic",
                 sample_rate);
        s_usb_failed_source_rate = sample_rate;
        return ESP_ERR_NOT_SUPPORTED;
    }

    const euacx_stream_config_t stream_cfg = {
        .format = EUACX_FORMAT_PCM,
        .sample_rate = sample_rate,
        .bits = bits,
        .channels = USB_PLAYBACK_CHANNELS,
        .on_data = NULL,
        .data_user = NULL,
    };
    const esp_err_t error = euacx_stream_open(s_port, &stream_cfg, NULL);
    if (error != ESP_OK) {
        ESP_LOGW(TAG,
                 "USB DAC stream open failed at %" PRIu32 " Hz/%u-bit (%s); keeping I2S",
                 sample_rate, bits, esp_err_to_name(error));
        s_usb_failed_source_rate = sample_rate;
        return error;
    }

    s_stream_active = true;
    s_usb_bit_resolution = bits;
    s_usb_sample_rate = sample_rate;
    s_usb_source_rate = sample_rate;
    s_usb_failed_source_rate = 0;
    ESP_LOGI(TAG,
             "USB AUDIO SELECTED (%s): %" PRIu32 " Hz native, %u-bit stereo",
             s_usb_info.driver != NULL ? s_usb_info.driver : "generic",
             s_usb_sample_rate, s_usb_bit_resolution);
    return ESP_OK;
}

static esp_err_t write_stereo_q31(const int32_t *pcm, size_t frame_count)
{
    static uint8_t usb_pcm[OUTPUT_BLOCK_FRAMES * USB_PLAYBACK_CHANNELS * 4];

    xSemaphoreTake(s_output_mutex, portMAX_DELAY);
    const uint32_t target_rate = s_sample_rate;
    if (ensure_usb_stream_locked(target_rate) == ESP_OK && s_stream_active) {
        uint8_t *destination = usb_pcm;
        const uint8_t bits = s_usb_bit_resolution;
        const size_t total_samples = frame_count * USB_PLAYBACK_CHANNELS;

        for (size_t i = 0; i < total_samples; ++i) {
            if (bits == 24) {
                const int32_t sample_24 = pcm[i] >> 8;
                *destination++ = (uint8_t)(sample_24 & 0xff);
                *destination++ = (uint8_t)((sample_24 >> 8) & 0xff);
                *destination++ = (uint8_t)((sample_24 >> 16) & 0xff);
            } else if (bits == 32) {
                const int32_t sample_32 = pcm[i];
                *destination++ = (uint8_t)(sample_32 & 0xff);
                *destination++ = (uint8_t)((sample_32 >> 8) & 0xff);
                *destination++ = (uint8_t)((sample_32 >> 16) & 0xff);
                *destination++ = (uint8_t)((sample_32 >> 24) & 0xff);
            } else {
                const int16_t sample_16 = (int16_t)(pcm[i] >> 16);
                *destination++ = (uint8_t)(sample_16 & 0xff);
                *destination++ = (uint8_t)((sample_16 >> 8) & 0xff);
            }
        }

        const size_t total_bytes = (size_t)(destination - usb_pcm);
        size_t written = 0;
        const esp_err_t error = euacx_write(
            s_port, usb_pcm, total_bytes, &written, USB_WRITE_TIMEOUT_MS);
        if (error == ESP_OK) {
            xSemaphoreGive(s_output_mutex);
            return ESP_OK;
        }

        ESP_LOGW(TAG, "USB audio write failed (%s); falling back to I2S",
                 esp_err_to_name(error));
        (void)euacx_stream_close(s_port);
        s_usb_failed_source_rate = s_usb_source_rate;
        s_stream_active = false;
        s_usb_bit_resolution = 0;
        s_usb_sample_rate = 0;
        s_usb_source_rate = 0;
    }
    xSemaphoreGive(s_output_mutex);

    return i2s_output_write(pcm, frame_count);
}

esp_err_t audio_output_init(void)
{
    if (s_output_mutex != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_ERROR(i2s_output_init(), TAG, "I2S output init failed");

    s_output_mutex = xSemaphoreCreateMutex();
    if (s_output_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    euacx_config_t cfg = EUACX_CONFIG_DEFAULT();
    cfg.cb.on_connected = on_usb_connected;
    cfg.cb.on_disconnected = on_usb_disconnected;
    cfg.cb.on_stream_stopped = on_usb_stream_stopped;
    cfg.install_usb_host = true;
    cfg.task_core = 0;

    ESP_RETURN_ON_ERROR(euacx_init(&cfg), TAG, "easy-esp-uacx init failed");
    s_port = euacx_get_port(0);
    if (s_port == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG,
             "automatic output ready: easy-esp-uacx USB DAC has priority; "
             "I2S is fallback");
    return ESP_OK;
}

esp_err_t audio_output_set_sample_rate(uint32_t sample_rate)
{
    if (sample_rate < 8000 || sample_rate > 384000) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (s_output_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_ERROR(i2s_output_set_sample_rate(sample_rate), TAG,
                        "I2S sample rate failed");

    xSemaphoreTake(s_output_mutex, portMAX_DELAY);
    s_sample_rate = sample_rate;
    s_usb_failed_source_rate = 0;
    xSemaphoreGive(s_output_mutex);
    return ESP_OK;
}

void audio_output_get_status_text(char *buffer, size_t buffer_size)
{
    if (buffer == NULL || buffer_size == 0) {
        return;
    }

    xSemaphoreTake(s_output_mutex, portMAX_DELAY);
    const bool usb_active = s_usb_connected && s_stream_active;
    const uint32_t usb_rate = s_usb_sample_rate;
    const uint8_t usb_bits = s_usb_bit_resolution;
    const char *driver =
        s_usb_info.driver != NULL ? s_usb_info.driver : "UAC";
    const uint32_t i2s_rate = s_sample_rate;
    xSemaphoreGive(s_output_mutex);

    if (usb_active) {
        snprintf(buffer, buffer_size, "%s USB %" PRIu32 "K %uB",
                 driver, usb_rate / 1000U, usb_bits);
    } else {
        snprintf(buffer, buffer_size, "I2S PCM5100A %" PRIu32 "K",
                 i2s_rate / 1000U);
    }
}

esp_err_t audio_output_write_s16(const int16_t *pcm, size_t frame_count,
                                 unsigned channels,
                                 unsigned volume_permille)
{
    if (pcm == NULL || frame_count == 0 ||
        (channels != 1 && channels != 2)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (volume_permille > VOLUME_PERMILLE_MAX) {
        volume_permille = VOLUME_PERMILLE_MAX;
    }

    static int32_t i2s_output[OUTPUT_BLOCK_FRAMES * 2];
    size_t offset = 0;
    while (offset < frame_count) {
        size_t frames = frame_count - offset;
        if (frames > OUTPUT_BLOCK_FRAMES) {
            frames = OUTPUT_BLOCK_FRAMES;
        }

        for (size_t frame = 0; frame < frames; ++frame) {
            const size_t source = (offset + frame) * channels;
            const int32_t left_q31 = (int32_t)pcm[source] * 65536;
            const int32_t right_q31 = channels == 2
                                          ? (int32_t)pcm[source + 1] * 65536
                                          : left_q31;
            i2s_output[frame * 2] =
                scale_sample_q31(left_q31, volume_permille);
            i2s_output[frame * 2 + 1] =
                scale_sample_q31(right_q31, volume_permille);
        }

        audio_visualizer_submit_q31(i2s_output, frames);
        ESP_RETURN_ON_ERROR(write_stereo_q31(i2s_output, frames), TAG,
                            "audio output failed");
        offset += frames;
    }
    return ESP_OK;
}

esp_err_t audio_output_write_q31(const int32_t *pcm, size_t frame_count,
                                 unsigned channels,
                                 unsigned volume_permille)
{
    if (pcm == NULL || frame_count == 0 ||
        (channels != 1 && channels != 2)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (volume_permille > VOLUME_PERMILLE_MAX) {
        volume_permille = VOLUME_PERMILLE_MAX;
    }

    static int32_t i2s_output[OUTPUT_BLOCK_FRAMES * 2];
    size_t offset = 0;
    while (offset < frame_count) {
        size_t frames = frame_count - offset;
        if (frames > OUTPUT_BLOCK_FRAMES) {
            frames = OUTPUT_BLOCK_FRAMES;
        }

        for (size_t frame = 0; frame < frames; ++frame) {
            const size_t source = (offset + frame) * channels;
            const int32_t left =
                scale_sample_q31(pcm[source], volume_permille);
            const int32_t right =
                channels == 2
                    ? scale_sample_q31(pcm[source + 1], volume_permille)
                    : left;
            i2s_output[frame * 2] = left;
            i2s_output[frame * 2 + 1] = right;
        }

        audio_visualizer_submit_q31(i2s_output, frames);
        ESP_RETURN_ON_ERROR(write_stereo_q31(i2s_output, frames), TAG,
                            "audio output failed");
        offset += frames;
    }
    return ESP_OK;
}

esp_err_t audio_output_silence(size_t frame_count)
{
    static const int32_t silence[OUTPUT_BLOCK_FRAMES * 2] = {0};
    while (frame_count > 0) {
        const size_t frames = frame_count > OUTPUT_BLOCK_FRAMES
                                  ? OUTPUT_BLOCK_FRAMES
                                  : frame_count;
        ESP_RETURN_ON_ERROR(
            audio_output_write_q31(silence, frames, 2, VOLUME_PERMILLE_MAX),
            TAG, "silence write failed");
        frame_count -= frames;
    }
    return ESP_OK;
}

esp_err_t audio_output_test_tone(void)
{
    enum { TONE_HZ = 997, DURATION_MS = 250 };
    ESP_RETURN_ON_ERROR(audio_output_set_sample_rate(DEFAULT_SAMPLE_RATE), TAG,
                        "tone sample rate failed");

    static int16_t block[OUTPUT_BLOCK_FRAMES * 2];
    const unsigned total_frames = DEFAULT_SAMPLE_RATE * DURATION_MS / 1000;
    const unsigned half_period = DEFAULT_SAMPLE_RATE / TONE_HZ / 2;
    for (unsigned offset = 0; offset < total_frames;
         offset += OUTPUT_BLOCK_FRAMES) {
        unsigned frames = total_frames - offset;
        if (frames > OUTPUT_BLOCK_FRAMES) {
            frames = OUTPUT_BLOCK_FRAMES;
        }
        for (unsigned frame = 0; frame < frames; ++frame) {
            const int16_t value = ((offset + frame) / half_period) & 1
                                      ? -1800
                                      : 1800;
            block[frame * 2] = value;
            block[frame * 2 + 1] = value;
        }
        ESP_RETURN_ON_ERROR(audio_output_write_s16(block, frames, 2, 500), TAG,
                            "tone output failed");
    }
    return audio_output_silence(OUTPUT_BLOCK_FRAMES);
}
