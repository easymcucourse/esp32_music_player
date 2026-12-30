#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ST7789_MAX_SKINS 16U

typedef struct {
    float fps;
    uint32_t internal_free_bytes;
    uint32_t internal_largest_bytes;
    uint32_t psram_free_bytes;
    uint8_t skin_index;
    uint8_t skin_count;
    char skin_name[48];
    uint32_t last_skin_switch_us;
    uint32_t skin_switch_count;
} st7789_gsp_metrics_t;

esp_err_t st7789_display_init(void);
esp_err_t st7789_display_scan_sd_skins(void);
esp_err_t st7789_display_show(const char *status, const char *detail);
esp_err_t st7789_display_show_player(const char *hardware_info,
                                     const char *ip_address,
                                     const char *sound_card,
                                     const char *filename,
                                     const char *media_info);
esp_err_t st7789_display_update_track_info(const char *filename,
                                           const char *media_info);
esp_err_t st7789_display_update_status_bar(const char *hardware_info,
                                           const char *ip_address,
                                           const char *sound_card);
esp_err_t st7789_display_update_file_list(const char *const *filenames,
                                          size_t count,
                                          size_t selected_row);
esp_err_t st7789_display_update_cd(bool playing);

esp_err_t st7789_display_set_skin(uint8_t skin_index);
esp_err_t st7789_display_next_skin(void);
esp_err_t st7789_display_run_skin_benchmark(unsigned iterations);
void st7789_display_get_metrics(st7789_gsp_metrics_t *metrics);
const char *st7789_display_get_skin_name(uint8_t skin_index);

#ifdef __cplusplus
}
#endif
