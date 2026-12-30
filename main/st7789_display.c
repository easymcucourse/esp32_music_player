#include "st7789_display.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "audio_visualizer.h"
#include "board_pins.h"
#include "bundle_gsp.h"
#include "driver/spi_master.h"
#include "esp_gsp_esp_lcd.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "music_player.h"

#define SKIN_ROOT_DIR         "/sdcard/skin"
#define SPECTRUM_BAR_COUNT    8U
#define PLAYLIST_VISIBLE_ROWS 3U
#define UI_UPDATE_PERIOD_MS   33U

typedef struct {
    char name[48];
    uint8_t *player_qoi;
    size_t player_qoi_size;
    uint8_t *pl_qoi;
    size_t pl_qoi_size;
    uint32_t pl_normal;
    uint32_t pl_current;
    uint32_t pl_normal_bg;
    uint32_t pl_selected_bg;
    uint32_t spec_color;
} gsp_sd_skin_t;

static const char *TAG = "st7789_gsp";
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_panel_io;
static esp_gsp_handle_t s_ui;
static SemaphoreHandle_t s_ui_mutex;
static bool s_ready;

static gsp_sd_skin_t s_skins[ST7789_MAX_SKINS];
static uint8_t s_skin_count;
static uint8_t s_skin_index;
static uint32_t s_last_skin_switch_us;
static uint32_t s_skin_switch_count;
static bool s_is_playing;
static size_t s_selected_row;
static uint32_t s_play_elapsed_ms;
static uint32_t s_mem_log_ticks;
static uint8_t s_spec_levels[SPECTRUM_BAR_COUNT];

static uint8_t *read_file_to_psram(const char *path, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    const long len = ftell(f);
    if (len <= 0 || len > 512 * 1024) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    uint8_t *buf = heap_caps_malloc((size_t)len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    const size_t rd = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (rd != (size_t)len) {
        heap_caps_free(buf);
        return NULL;
    }
    *out_size = (size_t)len;
    return buf;
}

static void parse_skin_txt(const char *path, gsp_sd_skin_t *sk)
{
    sk->pl_normal = 0x00FF00U;
    sk->pl_current = 0xFFFFFFU;
    sk->pl_normal_bg = 0x000000U;
    sk->pl_selected_bg = 0x0000C6U;
    sk->spec_color = 0x00FF55U;

    FILE *f = fopen(path, "r");
    if (f == NULL) {
        return;
    }
    char line[64];
    while (fgets(line, sizeof(line), f) != NULL) {
        unsigned val = 0;
        if (sscanf(line, "normal=%x", &val) == 1) sk->pl_normal = val;
        else if (sscanf(line, "current=%x", &val) == 1) sk->pl_current = val;
        else if (sscanf(line, "normalbg=%x", &val) == 1) sk->pl_normal_bg = val;
        else if (sscanf(line, "selectedbg=%x", &val) == 1) sk->pl_selected_bg = val;
        else if (sscanf(line, "spec=%x", &val) == 1) sk->spec_color = val;
    }
    fclose(f);
}

static void apply_skin_locked(uint8_t index)
{
    if (s_ui == NULL || s_skin_count == 0) {
        return;
    }
    if (index >= s_skin_count) {
        index = 0;
    }
    const int64_t t0 = esp_timer_get_time();
    s_skin_index = index;
    const gsp_sd_skin_t *sk = &s_skins[index];

    if (sk->player_qoi != NULL && sk->player_qoi_size > 0) {
        (void)gsp_main_player_bg_set_image(
            s_ui, sk->player_qoi, sk->player_qoi_size);
    }
    if (sk->pl_qoi != NULL && sk->pl_qoi_size > 0) {
        (void)gsp_main_pl_bg_set_image(
            s_ui, sk->pl_qoi, sk->pl_qoi_size);
    }

    (void)esp_gsp_flush(s_ui, 1000);
    s_last_skin_switch_us = (uint32_t)(esp_timer_get_time() - t0);
    ++s_skin_switch_count;
}

static void format_ip_4lines(const char *ip, char *out, size_t out_size)
{
    if (ip == NULL || ip[0] == '\0') {
        snprintf(out, out_size, "IP\nWAIT");
        return;
    }
    size_t j = 0;
    for (size_t i = 0; ip[i] != '\0' && j + 1 < out_size; ++i) {
        out[j++] = (ip[i] == '.') ? '\n' : ip[i];
    }
    out[j] = '\0';
}

static void format_media_multiline(const char *media, char *out, size_t out_size)
{
    if (media == NULL || media[0] == '\0') {
        out[0] = '\0';
        return;
    }
    size_t j = 0;
    for (size_t i = 0; media[i] != '\0' && j + 1 < out_size; ++i) {
        out[j++] = (media[i] == ' ') ? '\n' : media[i];
    }
    out[j] = '\0';
}

static void gsp_update_task(void *arg)
{
    (void)arg;
    int16_t wave[AUDIO_VISUALIZER_POINTS];
    int64_t last_tick_us = esp_timer_get_time();
    int64_t last_sec_us = last_tick_us;

    while (true) {
        if (xSemaphoreTake(s_ui_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            const int64_t now_us = esp_timer_get_time();
            const uint32_t step_ms = (uint32_t)((now_us - last_tick_us) / 1000);
            last_tick_us = now_us;

            const music_player_status_t st = music_player_get_status();
            const bool active_play = s_is_playing || (st.running && !st.paused);

            audio_visualizer_get_waveform(wave, AUDIO_VISUALIZER_POINTS);
            for (unsigned i = 0; i < SPECTRUM_BAR_COUNT; ++i) {
                int32_t mag = 0;
                for (unsigned k = 0; k < 4; ++k) {
                    int32_t v = wave[i * 4 + k];
                    if (v < 0) v = -v;
                    mag += v;
                }
                mag /= 4;
                int32_t target = (mag * 100) / 3000;
                if (target > 100) target = 100;
                if (!active_play) target = 5;
                if (target >= (int32_t)s_spec_levels[i]) {
                    s_spec_levels[i] = (uint8_t)target;
                } else if (s_spec_levels[i] > 5) {
                    s_spec_levels[i] = (uint8_t)(s_spec_levels[i] - 5);
                }
            }
            (void)gsp_main_spec0_set_value(s_ui, s_spec_levels[0]);
            (void)gsp_main_spec1_set_value(s_ui, s_spec_levels[1]);
            (void)gsp_main_spec2_set_value(s_ui, s_spec_levels[2]);
            (void)gsp_main_spec3_set_value(s_ui, s_spec_levels[3]);
            (void)gsp_main_spec4_set_value(s_ui, s_spec_levels[4]);
            (void)gsp_main_spec5_set_value(s_ui, s_spec_levels[5]);
            (void)gsp_main_spec6_set_value(s_ui, s_spec_levels[6]);
            (void)gsp_main_spec7_set_value(s_ui, s_spec_levels[7]);

            if (active_play) {
                s_play_elapsed_ms += step_ms;
                const int32_t prog = (int32_t)((s_play_elapsed_ms / 2400U) % 100U);
                (void)gsp_main_pos_bar_set_value(s_ui, prog);
            }

            if (now_us - last_sec_us >= 1000000) {
                last_sec_us = now_us;
                char time_buf[12];
                const uint32_t sec_total = s_play_elapsed_ms / 1000U;
                snprintf(time_buf, sizeof(time_buf), "%02" PRIu32 ":%02" PRIu32,
                         (sec_total / 60U) % 100U, sec_total % 60U);
                (void)gsp_main_time_lbl_set_text(s_ui, time_buf);

                if (++s_mem_log_ticks >= 5U) {
                    s_mem_log_ticks = 0;
                    const size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                    const size_t int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
                    const size_t int_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
                    const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
                    ESP_LOGI(TAG,
                             "MEM skin=%s int_free=%u (%.1fKB) "
                             "largest=%u (%.1fKB) min=%u (%.1fKB) psram_free=%u (%.1fKB)",
                             s_skin_count > 0 ? s_skins[s_skin_index].name : "default",
                             (unsigned)int_free, (double)int_free / 1024.0,
                             (unsigned)int_largest, (double)int_largest / 1024.0,
                             (unsigned)int_min, (double)int_min / 1024.0,
                             (unsigned)psram_free, (double)psram_free / 1024.0);
                }
            }
            xSemaphoreGive(s_ui_mutex);
        }
        vTaskDelay(pdMS_TO_TICKS(UI_UPDATE_PERIOD_MS));
    }
}

esp_err_t st7789_display_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    s_ui_mutex = xSemaphoreCreateMutex();
    if (s_ui_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const spi_bus_config_t bus_config = {
        .sclk_io_num = MUSIC_LCD_PIN_SCLK,
        .mosi_io_num = MUSIC_LCD_PIN_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = MUSIC_LCD_WIDTH * 24 * sizeof(uint16_t) + 8,
    };
    esp_err_t error =
        spi_bus_initialize(MUSIC_LCD_SPI_HOST, &bus_config, SPI_DMA_CH_AUTO);
    if (error != ESP_OK) {
        ESP_LOGE(TAG, "SPI3 bus init failed: %s", esp_err_to_name(error));
        return error;
    }

    const esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = MUSIC_LCD_PIN_DC,
        .cs_gpio_num = MUSIC_LCD_PIN_CS,
        .pclk_hz = MUSIC_LCD_PIXEL_FREQ_HZ,
        .spi_mode = 0,
        .trans_queue_depth = 4,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    error = esp_lcd_new_panel_io_spi(
        (esp_lcd_spi_bus_handle_t)MUSIC_LCD_SPI_HOST, &io_config, &s_panel_io);
    if (error != ESP_OK) {
        return error;
    }

    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = MUSIC_LCD_PIN_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .data_endian = LCD_RGB_DATA_ENDIAN_LITTLE,
        .bits_per_pixel = 16,
    };
    error = esp_lcd_new_panel_st7789(s_panel_io, &panel_config, &s_panel);
    if (error != ESP_OK) {
        return error;
    }

    if ((error = esp_lcd_panel_reset(s_panel)) != ESP_OK ||
        (error = esp_lcd_panel_init(s_panel)) != ESP_OK ||
        (error = esp_lcd_panel_swap_xy(s_panel, true)) != ESP_OK ||
        (error = esp_lcd_panel_mirror(s_panel, false, true)) != ESP_OK ||
        (error = esp_lcd_panel_invert_color(s_panel, true)) != ESP_OK ||
        (error = esp_lcd_panel_set_gap(s_panel, 0, 0)) != ESP_OK ||
        (error = esp_lcd_panel_disp_on_off(s_panel, true)) != ESP_OK) {
        return error;
    }

    esp_gsp_config_t app = gsp_bundle_config();
    esp_gsp_esp_lcd_config_t lcd = ESP_GSP_ESP_LCD_CONFIG_INIT();
    lcd.display.hw.panel = s_panel;
    lcd.display.hw.io = s_panel_io;
    lcd.display.hw.panel_type = ESP_DISPLAY_PRESENT_PANEL_IO;
    lcd.display.hw.input_pixel_format = ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565;
    lcd.display.hw.rotation = ESP_DISPLAY_PRESENT_ROTATE_0;
    lcd.display.hw.swap_bytes = false;
    lcd.display.hw.te_enabled = false;
    lcd.display.hw.te_sync = ESP_DISPLAY_PRESENT_TE_SYNC_DISABLED();
    lcd.display.fb.mode = ESP_DISPLAY_PRESENT_MODE_NONE;
    lcd.display.drawbuf.lines = 12;
    lcd.display.drawbuf.buffers = 2;
    lcd.task_priority = 4;
    lcd.task_stack_psram = true;
    lcd.perf_log = true;

    error = esp_gsp_esp_lcd_start(&app, &lcd, &s_ui);
    if (error != ESP_OK) {
        ESP_LOGE(TAG, "esp_gsp_esp_lcd_start failed: %s", esp_err_to_name(error));
        return error;
    }

    xTaskCreatePinnedToCore(gsp_update_task, "gsp_ui", 4096, NULL, 4, NULL, 1);
    s_ready = true;
    ESP_LOGI(TAG, "ESP-GSP 1.13.0 ST7789 ready (320x240, SPI=%d MHz)",
             MUSIC_LCD_PIXEL_FREQ_HZ / 1000000);
    return ESP_OK;
}

esp_err_t st7789_display_scan_sd_skins(void)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    DIR *dir = opendir(SKIN_ROOT_DIR);
    if (dir == NULL) {
        ESP_LOGW(TAG, "No SD skin directory at %s", SKIN_ROOT_DIR);
        return ESP_ERR_NOT_FOUND;
    }

    xSemaphoreTake(s_ui_mutex, portMAX_DELAY);
    s_skin_count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && s_skin_count < ST7789_MAX_SKINS) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        char player_path[300];
        char pl_path[300];
        char txt_path[300];
        snprintf(player_path, sizeof(player_path), "%s/%s/player.qoi",
                 SKIN_ROOT_DIR, ent->d_name);
        snprintf(pl_path, sizeof(pl_path), "%s/%s/pl.qoi",
                 SKIN_ROOT_DIR, ent->d_name);
        snprintf(txt_path, sizeof(txt_path), "%s/%s/skin.txt",
                 SKIN_ROOT_DIR, ent->d_name);

        size_t p_sz = 0, pl_sz = 0;
        uint8_t *p_buf = read_file_to_psram(player_path, &p_sz);
        if (p_buf == NULL) {
            continue;
        }
        uint8_t *pl_buf = read_file_to_psram(pl_path, &pl_sz);
        if (pl_buf == NULL) {
            heap_caps_free(p_buf);
            continue;
        }

        gsp_sd_skin_t *sk = &s_skins[s_skin_count];
        memset(sk, 0, sizeof(*sk));
        snprintf(sk->name, sizeof(sk->name), "%.47s", ent->d_name);
        sk->player_qoi = p_buf;
        sk->player_qoi_size = p_sz;
        sk->pl_qoi = pl_buf;
        sk->pl_qoi_size = pl_sz;
        parse_skin_txt(txt_path, sk);
        ESP_LOGI(TAG, "Loaded SD skin[%u] '%s' (player=%u B, pl=%u B)",
                 (unsigned)s_skin_count, sk->name, (unsigned)p_sz, (unsigned)pl_sz);
        ++s_skin_count;
    }
    closedir(dir);

    if (s_skin_count > 0) {
        apply_skin_locked(0);
    }
    xSemaphoreGive(s_ui_mutex);
    return s_skin_count > 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t st7789_display_show(const char *status, const char *detail)
{
    (void)detail;
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_ui_mutex, portMAX_DELAY);
    (void)gsp_main_side_state_set_text(s_ui, status != NULL ? status : "BOOT");
    xSemaphoreGive(s_ui_mutex);
    return ESP_OK;
}

esp_err_t st7789_display_show_player(const char *hardware_info,
                                     const char *ip_address,
                                     const char *sound_card,
                                     const char *filename,
                                     const char *media_info)
{
    (void)hardware_info;
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_ui_mutex, portMAX_DELAY);
    (void)gsp_main_track_lbl_set_text(s_ui, filename != NULL ? filename : "NO FILE");
    (void)gsp_main_side_state_set_text(s_ui, "READY");
    if (ip_address != NULL) {
        char ip_buf[24];
        format_ip_4lines(ip_address, ip_buf, sizeof(ip_buf));
        (void)gsp_main_side_ip_set_text(s_ui, ip_buf);
    }
    if (sound_card != NULL) {
        const bool is_usb = (strstr(sound_card, "USB") != NULL);
        (void)gsp_main_side_dac_set_text(s_ui, is_usb ? "USB" : "I2S");
    }
    if (media_info != NULL) {
        char fmt_buf[48];
        format_media_multiline(media_info, fmt_buf, sizeof(fmt_buf));
        (void)gsp_main_side_fmt_set_text(s_ui, fmt_buf);
    }
    xSemaphoreGive(s_ui_mutex);
    return ESP_OK;
}

esp_err_t st7789_display_update_track_info(const char *filename,
                                           const char *media_info)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_ui_mutex, portMAX_DELAY);
    (void)gsp_main_track_lbl_set_text(s_ui, filename != NULL ? filename : "NO FILE");
    if (media_info != NULL) {
        char fmt_buf[48];
        format_media_multiline(media_info, fmt_buf, sizeof(fmt_buf));
        (void)gsp_main_side_fmt_set_text(s_ui, fmt_buf);
    }
    s_play_elapsed_ms = 0;
    (void)gsp_main_pos_bar_set_value(s_ui, 0);
    (void)gsp_main_time_lbl_set_text(s_ui, "00:00");
    xSemaphoreGive(s_ui_mutex);
    return ESP_OK;
}

esp_err_t st7789_display_update_status_bar(const char *hardware_info,
                                           const char *ip_address,
                                           const char *sound_card)
{
    (void)hardware_info;
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_ui_mutex, portMAX_DELAY);
    (void)gsp_main_side_state_set_text(s_ui, s_is_playing ? "PLAY" : "PAUSE");
    if (ip_address != NULL) {
        char ip_buf[24];
        format_ip_4lines(ip_address, ip_buf, sizeof(ip_buf));
        (void)gsp_main_side_ip_set_text(s_ui, ip_buf);
    }
    if (sound_card != NULL) {
        const bool is_usb = (strstr(sound_card, "USB") != NULL);
        (void)gsp_main_side_dac_set_text(s_ui, is_usb ? "USB" : "I2S");
    }
    xSemaphoreGive(s_ui_mutex);
    return ESP_OK;
}

esp_err_t st7789_display_update_file_list(const char *const *filenames,
                                          size_t count,
                                          size_t selected_row)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_ui_mutex, portMAX_DELAY);
    s_selected_row = selected_row < PLAYLIST_VISIBLE_ROWS ? selected_row : 0;
    const char *t0 = (count > 0 && filenames != NULL && filenames[0] != NULL) ? filenames[0] : "";
    const char *t1 = (count > 1 && filenames != NULL && filenames[1] != NULL) ? filenames[1] : "";
    const char *t2 = (count > 2 && filenames != NULL && filenames[2] != NULL) ? filenames[2] : "";
    (void)gsp_main_pl_0_set_text(s_ui, t0);
    (void)gsp_main_pl_1_set_text(s_ui, t1);
    (void)gsp_main_pl_2_set_text(s_ui, t2);
    xSemaphoreGive(s_ui_mutex);
    return ESP_OK;
}

esp_err_t st7789_display_update_cd(bool playing)
{
    s_is_playing = playing;
    return ESP_OK;
}

esp_err_t st7789_display_set_skin(uint8_t skin_index)
{
    if (!s_ready || s_skin_count == 0) return ESP_ERR_INVALID_STATE;
    if (skin_index >= s_skin_count) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_ui_mutex, portMAX_DELAY);
    apply_skin_locked(skin_index);
    xSemaphoreGive(s_ui_mutex);
    ESP_LOGI(TAG, "Skin -> %s (%" PRIu32 " us, int_free=%u B, largest=%u B)",
             s_skins[s_skin_index].name, s_last_skin_switch_us,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

esp_err_t st7789_display_next_skin(void)
{
    if (s_skin_count == 0) return ESP_ERR_INVALID_STATE;
    return st7789_display_set_skin((uint8_t)((s_skin_index + 1U) % s_skin_count));
}

esp_err_t st7789_display_run_skin_benchmark(unsigned iterations)
{
    if (!s_ready || s_skin_count == 0) return ESP_ERR_INVALID_STATE;
    if (iterations == 0) iterations = 20U;
    uint64_t total_us = 0;
    for (unsigned i = 0; i < iterations; ++i) {
        const uint8_t next = (uint8_t)((s_skin_index + 1U) % s_skin_count);
        xSemaphoreTake(s_ui_mutex, portMAX_DELAY);
        apply_skin_locked(next);
        total_us += s_last_skin_switch_us;
        xSemaphoreGive(s_ui_mutex);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGI(TAG,
             "GSP %u-skin benchmark: avg=%" PRIu64 " us, int_free=%u B, largest=%u B",
             iterations, total_us / iterations,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

void st7789_display_get_metrics(st7789_gsp_metrics_t *metrics)
{
    if (metrics == NULL) return;
    memset(metrics, 0, sizeof(*metrics));
    metrics->fps = 0.0f;
    metrics->internal_free_bytes =
        (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    metrics->internal_largest_bytes =
        (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    metrics->psram_free_bytes =
        (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    metrics->skin_index = s_skin_index;
    metrics->skin_count = s_skin_count;
    snprintf(metrics->skin_name, sizeof(metrics->skin_name), "%s",
             s_skin_count > 0 ? s_skins[s_skin_index].name : "default");
    metrics->last_skin_switch_us = s_last_skin_switch_us;
    metrics->skin_switch_count = s_skin_switch_count;
}

const char *st7789_display_get_skin_name(uint8_t skin_index)
{
    if (skin_index >= s_skin_count) return NULL;
    return s_skins[skin_index].name;
}
