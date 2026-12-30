#include "st7789_display.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "audio_visualizer.h"
#include "board_pins.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "lvgl_skins_data.h"
#include "music_player.h"
#include "utf8_font.h"

#define LVGL_DRAW_BUF_LINES   12U
#define LVGL_TICK_PERIOD_MS   2U
#define LVGL_TASK_PERIOD_MS   16U
#define SPECTRUM_BAR_COUNT    16U
#define PLAYLIST_VISIBLE_ROWS 3U

/* --------------------------------------------------------------------------
 * Custom LVGL 9.x CJK + ASCII Font backed by utf8_font.c (16x16 efont)
 * -------------------------------------------------------------------------- */
static bool cjk_get_glyph_dsc(const lv_font_t *font,
                              lv_font_glyph_dsc_t *dsc_out,
                              uint32_t letter, uint32_t letter_next)
{
    (void)letter_next;
    if (letter < 0x20U || letter > 0xFFFFU) {
        return false;
    }
    uint8_t dummy[32];
    if (!utf8_font_get_glyph((uint16_t)letter, dummy)) {
        return false;
    }
    const bool ascii = (letter < 0x80U);
    dsc_out->resolved_font = font;
    dsc_out->adv_w = ascii ? 8U : 16U;
    dsc_out->box_w = ascii ? 8U : 16U;
    dsc_out->box_h = 16U;
    dsc_out->ofs_x = 0;
    dsc_out->ofs_y = 0;
    dsc_out->format = LV_FONT_GLYPH_FORMAT_A8;
    dsc_out->is_placeholder = 0;
    dsc_out->gid.index = letter;
    return true;
}

static const void *cjk_get_glyph_bitmap(lv_font_glyph_dsc_t *g_dsc,
                                        lv_draw_buf_t *draw_buf)
{
    uint8_t raw[32];
    if (!utf8_font_get_glyph((uint16_t)g_dsc->gid.index, raw)) {
        return NULL;
    }
    const uint32_t w = g_dsc->box_w;
    const uint32_t h = g_dsc->box_h;
    const uint32_t stride = draw_buf->header.stride;
    uint8_t *dst = draw_buf->data;
    for (uint32_t y = 0; y < h; ++y) {
        const uint16_t row_bits =
            ((uint16_t)raw[y * 2U] << 8) | (uint16_t)raw[y * 2U + 1U];
        uint8_t *line = dst + y * stride;
        for (uint32_t x = 0; x < w; ++x) {
            line[x] = (row_bits & (0x8000U >> x)) ? 0xFFU : 0x00U;
        }
    }
    return draw_buf;
}

static const lv_font_t s_cjk_font = {
    .get_glyph_dsc = cjk_get_glyph_dsc,
    .get_glyph_bitmap = cjk_get_glyph_bitmap,
    .line_height = 16,
    .base_line = 0,
    .subpx = LV_FONT_SUBPX_NONE,
    .underline_position = -1,
    .underline_thickness = 1,
    .fallback = &lv_font_montserrat_12,
};

/* --------------------------------------------------------------------------
 * Tiny 4x6 Winamp-style pixel font for format/sample-rate (5px advance)
 * -------------------------------------------------------------------------- */
static uint32_t mini_glyph_bits(char ch)
{
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    /* 4x6 bitmap packed row-by-row (bits 23..0, 4 bits per row) */
    switch (ch) {
    case '0': return 0x699996U; case '1': return 0x262227U;
    case '2': return 0x69124FU; case '3': return 0xE1611EU;
    case '4': return 0x99F111U; case '5': return 0xF8E11EU;
    case '6': return 0x68E996U; case '7': return 0xF12444U;
    case '8': return 0x696996U; case '9': return 0x697116U;
    case 'A': return 0x699F99U; case 'B': return 0xE9E99EU;
    case 'C': return 0x698896U; case 'D': return 0xE9999EU;
    case 'E': return 0xF8E88FU; case 'F': return 0xF8E888U;
    case 'G': return 0x698B96U; case 'H': return 0x99F999U;
    case 'I': return 0xE4444EU; case 'K': return 0x9AC999U;
    case 'L': return 0x88888FU; case 'M': return 0x9FF999U;
    case 'N': return 0x9DFB99U; case 'O': return 0x699996U;
    case 'P': return 0xE99E88U; case 'R': return 0xE99EA9U;
    case 'S': return 0x78611EU; case 'T': return 0xE44444U;
    case 'U': return 0x999996U; case 'V': return 0x999966U;
    case 'W': return 0x999FF9U; case 'X': return 0x996699U;
    case 'Z': return 0xF1248FU; case '.': return 0x000004U;
    case ':': return 0x040040U; case '-': return 0x00F000U;
    case '/': return 0x112488U; case ' ': return 0x000000U;
    default:  return 0x000000U;
    }
}

static bool mini_get_glyph_dsc(const lv_font_t *font,
                               lv_font_glyph_dsc_t *dsc_out,
                               uint32_t letter, uint32_t letter_next)
{
    (void)letter_next;
    if (letter < 0x20U || letter > 0x7EU) return false;
    dsc_out->resolved_font = font;
    dsc_out->adv_w = (letter == '.' || letter == ' ') ? 3U : 5U;
    dsc_out->box_w = 4U;
    dsc_out->box_h = 6U;
    dsc_out->ofs_x = 0;
    dsc_out->ofs_y = 0;
    dsc_out->format = LV_FONT_GLYPH_FORMAT_A8;
    dsc_out->is_placeholder = 0;
    dsc_out->gid.index = letter;
    return true;
}

static const void *mini_get_glyph_bitmap(lv_font_glyph_dsc_t *g_dsc,
                                         lv_draw_buf_t *draw_buf)
{
    const uint32_t bits = mini_glyph_bits((char)g_dsc->gid.index);
    const uint32_t stride = draw_buf->header.stride;
    uint8_t *dst = draw_buf->data;
    for (uint32_t y = 0; y < 6U; ++y) {
        const uint32_t row = (bits >> ((5U - y) * 4U)) & 0xFU;
        uint8_t *line = dst + y * stride;
        for (uint32_t x = 0; x < 4U; ++x) {
            line[x] = (row & (8U >> x)) ? 0xFFU : 0x00U;
        }
    }
    return draw_buf;
}

static const lv_font_t s_mini_font = {
    .get_glyph_dsc = mini_get_glyph_dsc,
    .get_glyph_bitmap = mini_get_glyph_bitmap,
    .line_height = 6,
    .base_line = 0,
    .subpx = LV_FONT_SUBPX_NONE,
    .underline_position = -1,
    .underline_thickness = 1,
    .fallback = NULL,
};

/* --------------------------------------------------------------------------
 * Display & Winamp Skin State
 * -------------------------------------------------------------------------- */
static const char *TAG = "st7789_lvgl";
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_panel_io;
static lv_display_t *s_disp;
static esp_timer_handle_t s_lvgl_tick_timer;
static SemaphoreHandle_t s_lvgl_mutex;
static uint16_t *s_draw_buf1;
static uint16_t *s_draw_buf2;
static uint16_t *s_player_fb;
static uint16_t *s_pl_fb;
static lv_image_dsc_t s_player_dsc;
static lv_image_dsc_t s_pl_dsc;
static bool s_ready;

/* LVGL UI objects */
static lv_obj_t *s_scr;
static lv_obj_t *s_player_img;
static lv_obj_t *s_pl_img;
static lv_obj_t *s_time_lbl;
static lv_obj_t *s_track_lbl;
static lv_obj_t *s_progress_bar;
static lv_obj_t *s_spec_bars[SPECTRUM_BAR_COUNT];
static lv_obj_t *s_pl_rows[PLAYLIST_VISIBLE_ROWS];
static lv_obj_t *s_pl_labels[PLAYLIST_VISIBLE_ROWS];

/* Right 45x240 sidebar */
static lv_obj_t *s_side_panel;
static lv_obj_t *s_side_state_lbl;
static lv_obj_t *s_side_ip_lbl;
static lv_obj_t *s_side_dac_lbl;
static lv_obj_t *s_side_fmt_lbl;

/* Shared state & metrics */
static uint8_t s_skin_index;
static uint32_t s_last_skin_switch_us;
static uint32_t s_skin_switch_count;
static uint32_t s_frame_counter;
static int64_t s_fps_window_start_us;
static float s_measured_fps;
static bool s_is_playing;
static size_t s_selected_row;
static uint32_t s_play_elapsed_ms;
static uint32_t s_mem_log_ticks;
static uint8_t s_spec_levels[SPECTRUM_BAR_COUNT];

static bool lcd_transfer_done_cb(esp_lcd_panel_io_handle_t panel_io,
                                 esp_lcd_panel_io_event_data_t *event_data,
                                 void *user_context)
{
    (void)panel_io;
    (void)event_data;
    (void)user_context;
    if (s_disp != NULL) {
        lv_display_flush_ready(s_disp);
    }
    return false;
}

static void lvgl_tick_cb(void *arg)
{
    (void)arg;
    lv_tick_inc(LVGL_TICK_PERIOD_MS);
}

static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area,
                          uint8_t *px_map)
{
    if (s_panel == NULL) {
        lv_display_flush_ready(disp);
        return;
    }
    esp_lcd_panel_draw_bitmap(s_panel, area->x1, area->y1,
                              area->x2 + 1, area->y2 + 1, px_map);
}

static void apply_skin_locked(uint8_t index)
{
    if (index >= LVGL_SKIN_COUNT) {
        index = 0;
    }
    const int64_t t0 = esp_timer_get_time();
    s_skin_index = index;
    const lvgl_embedded_skin_t *sk = &LVGL_EMBEDDED_SKINS[index];
    const size_t pixels = (size_t)LVGL_SKIN_WIDTH * LVGL_SKIN_HEIGHT;

    lvgl_skin_rle_decode(sk->player_rle, sk->player_rle_size, s_player_fb, pixels);
    lvgl_skin_rle_decode(sk->pl_rle, sk->pl_rle_size, s_pl_fb, pixels);

    lv_image_set_src(s_player_img, &s_player_dsc);
    lv_image_set_src(s_pl_img, &s_pl_dsc);
    lv_obj_invalidate(s_player_img);
    lv_obj_invalidate(s_pl_img);

    lv_obj_set_style_bg_color(s_time_lbl, lv_color_hex(sk->pl_normal_bg), 0);
    lv_obj_set_style_text_color(s_time_lbl, lv_color_hex(sk->spec_color), 0);
    lv_obj_set_style_text_color(s_track_lbl, lv_color_hex(sk->pl_current), 0);
    lv_obj_set_style_bg_color(s_progress_bar, lv_color_hex(sk->pl_normal_bg), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_progress_bar, lv_color_hex(sk->spec_color), LV_PART_INDICATOR);

    for (unsigned i = 0; i < SPECTRUM_BAR_COUNT; ++i) {
        lv_obj_set_style_bg_color(s_spec_bars[i], lv_color_hex(sk->spec_color), 0);
    }

    for (size_t row = 0; row < PLAYLIST_VISIBLE_ROWS; ++row) {
        const bool sel = (row == s_selected_row);
        lv_obj_set_style_bg_color(
            s_pl_rows[row],
            lv_color_hex(sel ? sk->pl_selected_bg : sk->pl_normal_bg), 0);
        lv_obj_set_style_text_color(
            s_pl_labels[row],
            lv_color_hex(sel ? sk->pl_current : sk->pl_normal), 0);
    }

    lv_obj_set_style_text_color(s_side_state_lbl, lv_color_hex(sk->spec_color), 0);
    lv_obj_set_style_text_color(s_side_dac_lbl, lv_color_hex(sk->pl_current), 0);
    lv_obj_set_style_text_color(s_side_fmt_lbl, lv_color_hex(sk->pl_normal), 0);

    if (s_ready) {
        lv_refr_now(s_disp);
    }
    s_last_skin_switch_us = (uint32_t)(esp_timer_get_time() - t0);
    ++s_skin_switch_count;
}

static void build_winamp_ui(void)
{
    s_scr = lv_screen_active();
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_pad_all(s_scr, 0, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Top: 275 x 116 Winamp Player Skin Image */
    s_player_img = lv_image_create(s_scr);
    lv_obj_set_pos(s_player_img, 0, 0);
    lv_obj_set_size(s_player_img, LVGL_SKIN_WIDTH, LVGL_SKIN_HEIGHT);

    /* Dynamic playback time MM:SS over Winamp digit area (x=46..98, y=24..40) */
    s_time_lbl = lv_label_create(s_player_img);
    lv_obj_set_pos(s_time_lbl, 46, 25);
    lv_obj_set_size(s_time_lbl, 52, 16);
    lv_obj_set_style_bg_opa(s_time_lbl, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(s_time_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(s_time_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_time_lbl, "00:00");

    /* Track name in Winamp marquee area (with CJK font!) */
    s_track_lbl = lv_label_create(s_player_img);
    lv_obj_set_pos(s_track_lbl, 111, 23);
    lv_obj_set_width(s_track_lbl, 154);
    lv_obj_set_style_text_font(s_track_lbl, &s_cjk_font, 0);
    lv_label_set_long_mode(s_track_lbl, LV_LABEL_LONG_CLIP);
    lv_label_set_text(s_track_lbl, "");

    /* 16-bar spectrum analyzer in Winamp vis box (x=24..100, y=43..59) */
    for (unsigned i = 0; i < SPECTRUM_BAR_COUNT; ++i) {
        s_spec_bars[i] = lv_obj_create(s_player_img);
        lv_obj_set_style_radius(s_spec_bars[i], 0, 0);
        lv_obj_set_style_border_width(s_spec_bars[i], 0, 0);
        lv_obj_set_style_pad_all(s_spec_bars[i], 0, 0);
        lv_obj_set_pos(s_spec_bars[i], 24 + (int32_t)(i * 4 + i / 2), 57);
        lv_obj_set_size(s_spec_bars[i], 3, 2);
    }

    /* Progress bar in Winamp posbar slot */
    s_progress_bar = lv_bar_create(s_player_img);
    lv_obj_set_pos(s_progress_bar, 16, 72);
    lv_obj_set_size(s_progress_bar, 248, 8);
    lv_bar_set_range(s_progress_bar, 0, 1000);
    lv_bar_set_value(s_progress_bar, 0, LV_ANIM_OFF);

    /* Bottom: 275 x 116 Winamp Playlist (PL) Skin Image */
    s_pl_img = lv_image_create(s_scr);
    lv_obj_set_pos(s_pl_img, 0, 120);
    lv_obj_set_size(s_pl_img, LVGL_SKIN_WIDTH, LVGL_SKIN_HEIGHT);

    for (size_t row = 0; row < PLAYLIST_VISIBLE_ROWS; ++row) {
        s_pl_rows[row] = lv_obj_create(s_pl_img);
        lv_obj_set_pos(s_pl_rows[row], 12, 20 + (int32_t)(row * 19));
        lv_obj_set_size(s_pl_rows[row], 242, 18);
        lv_obj_set_style_radius(s_pl_rows[row], 0, 0);
        lv_obj_set_style_border_width(s_pl_rows[row], 0, 0);
        lv_obj_set_style_pad_all(s_pl_rows[row], 0, 0);
        lv_obj_clear_flag(s_pl_rows[row], LV_OBJ_FLAG_SCROLLABLE);

        s_pl_labels[row] = lv_label_create(s_pl_rows[row]);
        lv_obj_set_pos(s_pl_labels[row], 2, 1);
        lv_obj_set_width(s_pl_labels[row], 238);
        lv_obj_set_style_text_font(s_pl_labels[row], &s_cjk_font, 0);
        lv_label_set_long_mode(s_pl_labels[row], LV_LABEL_LONG_CLIP);
        lv_label_set_text(s_pl_labels[row], "-");
    }

    /* Right: 45 x 240 Sidebar (Status + 4-line IP + DAC USB/I2S + Format) */
    s_side_panel = lv_obj_create(s_scr);
    lv_obj_set_pos(s_side_panel, 275, 0);
    lv_obj_set_size(s_side_panel, 45, 240);
    lv_obj_set_style_bg_color(s_side_panel, lv_color_hex(0x0E1218), 0);
    lv_obj_set_style_border_color(s_side_panel, lv_color_hex(0x2A3240), 0);
    lv_obj_set_style_border_width(s_side_panel, 1, 0);
    lv_obj_set_style_radius(s_side_panel, 0, 0);
    lv_obj_set_style_pad_all(s_side_panel, 0, 0);
    lv_obj_clear_flag(s_side_panel, LV_OBJ_FLAG_SCROLLABLE);

    s_side_state_lbl = lv_label_create(s_side_panel);
    lv_obj_set_pos(s_side_state_lbl, 2, 8);
    lv_obj_set_width(s_side_state_lbl, 39);
    lv_obj_set_style_text_font(s_side_state_lbl, &s_mini_font, 0);
    lv_obj_set_style_text_align(s_side_state_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_side_state_lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_side_state_lbl, "BOOT");

    s_side_ip_lbl = lv_label_create(s_side_panel);
    lv_obj_set_pos(s_side_ip_lbl, 2, 42);
    lv_obj_set_width(s_side_ip_lbl, 39);
    lv_obj_set_style_text_font(s_side_ip_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_side_ip_lbl, lv_color_hex(0xDCE6F5), 0);
    lv_obj_set_style_text_align(s_side_ip_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_side_ip_lbl, "IP\nWAIT");

    s_side_dac_lbl = lv_label_create(s_side_panel);
    lv_obj_set_pos(s_side_dac_lbl, 2, 122);
    lv_obj_set_width(s_side_dac_lbl, 39);
    lv_obj_set_style_text_font(s_side_dac_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_align(s_side_dac_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_side_dac_lbl, "I2S");

    s_side_fmt_lbl = lv_label_create(s_side_panel);
    lv_obj_set_pos(s_side_fmt_lbl, 2, 154);
    lv_obj_set_width(s_side_fmt_lbl, 39);
    lv_obj_set_style_text_font(s_side_fmt_lbl, &s_mini_font, 0);
    lv_obj_set_style_text_align(s_side_fmt_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_side_fmt_lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_side_fmt_lbl, "");

    apply_skin_locked(0);
}

static void lvgl_task(void *arg)
{
    (void)arg;
    int16_t wave[AUDIO_VISUALIZER_POINTS];
    int64_t last_tick_us = esp_timer_get_time();
    s_fps_window_start_us = last_tick_us;

    while (true) {
        if (xSemaphoreTake(s_lvgl_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            const int64_t now_us = esp_timer_get_time();
            const uint32_t step_ms =
                (uint32_t)((now_us - last_tick_us) / 1000);
            last_tick_us = now_us;

            const music_player_status_t st = music_player_get_status();
            const bool active_play = s_is_playing || (st.running && !st.paused);

            /* 16-band spectrum / waveform bars with smooth decay */
            audio_visualizer_get_waveform(wave, AUDIO_VISUALIZER_POINTS);
            for (unsigned i = 0; i < SPECTRUM_BAR_COUNT; ++i) {
                int32_t v0 = wave[i * 2];
                int32_t v1 = wave[i * 2 + 1];
                if (v0 < 0) v0 = -v0;
                if (v1 < 0) v1 = -v1;
                int32_t mag = (v0 + v1) / 2;
                int32_t target = (mag * 16) / 3000;
                if (target > 16) target = 16;
                if (!active_play) target = 1;
                if (target >= (int32_t)s_spec_levels[i]) {
                    s_spec_levels[i] = (uint8_t)target;
                } else if (s_spec_levels[i] > 1) {
                    s_spec_levels[i] = (uint8_t)(s_spec_levels[i] - 1);
                }
                const int32_t h = s_spec_levels[i] < 1 ? 1 : s_spec_levels[i];
                lv_obj_set_pos(s_spec_bars[i],
                               24 + (int32_t)(i * 4 + i / 2), 59 - h);
                lv_obj_set_height(s_spec_bars[i], h);
            }

            /* Dynamic playback timer (MM:SS) & progress bar (240s cycle) */
            if (active_play) {
                s_play_elapsed_ms += step_ms;
                const int32_t prog = (int32_t)((s_play_elapsed_ms / 240U) % 1000U);
                lv_bar_set_value(s_progress_bar, prog, LV_ANIM_OFF);
            }
            char time_buf[12];
            const uint32_t sec_total = s_play_elapsed_ms / 1000U;
            snprintf(time_buf, sizeof(time_buf), "%02" PRIu32 ":%02" PRIu32,
                     (sec_total / 60U) % 100U, sec_total % 60U);
            lv_label_set_text(s_time_lbl, time_buf);

            ++s_frame_counter;
            const int64_t dt_us = now_us - s_fps_window_start_us;
            if (dt_us >= 1000000) {
                s_measured_fps =
                    (float)s_frame_counter * 1000000.0f / (float)dt_us;
                s_frame_counter = 0;
                s_fps_window_start_us = now_us;

                const size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                const size_t int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
                const size_t int_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
                const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

                if (++s_mem_log_ticks >= 5U) {
                    s_mem_log_ticks = 0;
                    ESP_LOGI(TAG,
                             "MEM fps=%.1f skin=%s int_free=%u (%.1fKB) "
                             "largest=%u (%.1fKB) min=%u (%.1fKB) psram_free=%u (%.1fKB)",
                             (double)s_measured_fps,
                             LVGL_EMBEDDED_SKINS[s_skin_index].name,
                             (unsigned)int_free, (double)int_free / 1024.0,
                             (unsigned)int_largest, (double)int_largest / 1024.0,
                             (unsigned)int_min, (double)int_min / 1024.0,
                             (unsigned)psram_free, (double)psram_free / 1024.0);
                }
            }

            lv_timer_handler();
            xSemaphoreGive(s_lvgl_mutex);
        }
        vTaskDelay(pdMS_TO_TICKS(LVGL_TASK_PERIOD_MS));
    }
}

esp_err_t st7789_display_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    s_lvgl_mutex = xSemaphoreCreateMutex();
    const size_t buf_bytes =
        MUSIC_LCD_WIDTH * LVGL_DRAW_BUF_LINES * sizeof(uint16_t);
    const size_t skin_fb_bytes =
        (size_t)LVGL_SKIN_WIDTH * LVGL_SKIN_HEIGHT * sizeof(uint16_t);

    s_draw_buf1 = heap_caps_malloc(buf_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_draw_buf2 = heap_caps_malloc(buf_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_player_fb = heap_caps_malloc(skin_fb_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_pl_fb = heap_caps_malloc(skin_fb_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_lvgl_mutex == NULL || s_draw_buf1 == NULL || s_draw_buf2 == NULL ||
        s_player_fb == NULL || s_pl_fb == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_player_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_player_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_player_dsc.header.w = LVGL_SKIN_WIDTH;
    s_player_dsc.header.h = LVGL_SKIN_HEIGHT;
    s_player_dsc.header.stride = LVGL_SKIN_WIDTH * sizeof(uint16_t);
    s_player_dsc.data_size = (uint32_t)skin_fb_bytes;
    s_player_dsc.data = (const uint8_t *)s_player_fb;

    s_pl_dsc = s_player_dsc;
    s_pl_dsc.data = (const uint8_t *)s_pl_fb;

    const spi_bus_config_t bus_config = {
        .sclk_io_num = MUSIC_LCD_PIN_SCLK,
        .mosi_io_num = MUSIC_LCD_PIN_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = (int)buf_bytes + 8,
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
        .trans_queue_depth = 2,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .on_color_trans_done = lcd_transfer_done_cb,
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

    lv_init();
    s_disp = lv_display_create(MUSIC_LCD_WIDTH, MUSIC_LCD_HEIGHT);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(s_disp, lvgl_flush_cb);
    lv_display_set_buffers(s_disp, s_draw_buf1, s_draw_buf2,
                           (uint32_t)buf_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);

    const esp_timer_create_args_t tick_args = {
        .callback = lvgl_tick_cb,
        .name = "lvgl_tick",
    };
    error = esp_timer_create(&tick_args, &s_lvgl_tick_timer);
    if (error != ESP_OK) {
        return error;
    }
    error = esp_timer_start_periodic(s_lvgl_tick_timer,
                                     LVGL_TICK_PERIOD_MS * 1000U);
    if (error != ESP_OK) {
        return error;
    }

    xSemaphoreTake(s_lvgl_mutex, portMAX_DELAY);
    build_winamp_ui();
    xSemaphoreGive(s_lvgl_mutex);

    xTaskCreatePinnedToCore(lvgl_task, "lvgl_ui", 8192, NULL, 4, NULL, 1);

    s_ready = true;
    ESP_LOGI(TAG,
             "LVGL 9.x Winamp ready (%u skins, CJK font enabled, dual DMA=%u B x 2)",
             (unsigned)LVGL_SKIN_COUNT, (unsigned)buf_bytes);
    return ESP_OK;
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

static void update_sidebar_locked(const char *state_text,
                                  const char *ip_address,
                                  const char *sound_card,
                                  const char *media_info)
{
    if (state_text != NULL) {
        lv_label_set_text(s_side_state_lbl, state_text);
    }
    if (ip_address != NULL) {
        char ip_buf[24];
        format_ip_4lines(ip_address, ip_buf, sizeof(ip_buf));
        lv_label_set_text(s_side_ip_lbl, ip_buf);
    }
    if (sound_card != NULL) {
        const bool is_usb = (strstr(sound_card, "USB") != NULL);
        lv_label_set_text(s_side_dac_lbl, is_usb ? "USB" : "I2S");
    }
    if (media_info != NULL) {
        char fmt_buf[48];
        format_media_multiline(media_info, fmt_buf, sizeof(fmt_buf));
        lv_label_set_text(s_side_fmt_lbl, fmt_buf);
    }
}

esp_err_t st7789_display_show(const char *status, const char *detail)
{
    (void)detail;
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lvgl_mutex, portMAX_DELAY);
    update_sidebar_locked(status != NULL ? status : "BOOT", NULL, NULL, NULL);
    xSemaphoreGive(s_lvgl_mutex);
    return ESP_OK;
}

esp_err_t st7789_display_show_player(const char *hardware_info,
                                     const char *ip_address,
                                     const char *sound_card,
                                     const char *filename,
                                     const char *media_info)
{
    (void)hardware_info;
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lvgl_mutex, portMAX_DELAY);
    lv_label_set_text(s_track_lbl, filename != NULL ? filename : "NO FILE");
    update_sidebar_locked("READY", ip_address, sound_card, media_info);
    xSemaphoreGive(s_lvgl_mutex);
    return ESP_OK;
}

esp_err_t st7789_display_update_track_info(const char *filename,
                                           const char *media_info)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lvgl_mutex, portMAX_DELAY);
    lv_label_set_text(s_track_lbl, filename != NULL ? filename : "NO FILE");
    update_sidebar_locked(NULL, NULL, NULL, media_info);
    s_play_elapsed_ms = 0;
    lv_bar_set_value(s_progress_bar, 0, LV_ANIM_OFF);
    lv_label_set_text(s_time_lbl, "00:00");
    xSemaphoreGive(s_lvgl_mutex);
    return ESP_OK;
}

esp_err_t st7789_display_update_status_bar(const char *hardware_info,
                                           const char *ip_address,
                                           const char *sound_card)
{
    (void)hardware_info;
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lvgl_mutex, portMAX_DELAY);
    update_sidebar_locked(s_is_playing ? "PLAY" : "PAUSE", ip_address,
                          sound_card, NULL);
    xSemaphoreGive(s_lvgl_mutex);
    return ESP_OK;
}

esp_err_t st7789_display_update_file_list(const char *const *filenames,
                                          size_t count,
                                          size_t selected_row)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lvgl_mutex, portMAX_DELAY);
    s_selected_row = selected_row < PLAYLIST_VISIBLE_ROWS ? selected_row : 0;
    const lvgl_embedded_skin_t *sk = &LVGL_EMBEDDED_SKINS[s_skin_index];
    for (size_t row = 0; row < PLAYLIST_VISIBLE_ROWS; ++row) {
        if (row < count && filenames != NULL && filenames[row] != NULL) {
            lv_label_set_text(s_pl_labels[row], filenames[row]);
        } else {
            lv_label_set_text(s_pl_labels[row], "");
        }
        const bool sel = (row < count && row == s_selected_row);
        lv_obj_set_style_bg_color(
            s_pl_rows[row],
            lv_color_hex(sel ? sk->pl_selected_bg : sk->pl_normal_bg), 0);
        lv_obj_set_style_text_color(
            s_pl_labels[row],
            lv_color_hex(sel ? sk->pl_current : sk->pl_normal), 0);
    }
    xSemaphoreGive(s_lvgl_mutex);
    return ESP_OK;
}

esp_err_t st7789_display_update_cd(bool playing)
{
    s_is_playing = playing;
    return ESP_OK;
}

esp_err_t st7789_display_set_skin(uint8_t skin_index)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (skin_index >= LVGL_SKIN_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lvgl_mutex, portMAX_DELAY);
    apply_skin_locked(skin_index);
    xSemaphoreGive(s_lvgl_mutex);
    ESP_LOGI(TAG, "Skin -> %s (%" PRIu32 " us, int_free=%u B, largest=%u B)",
             LVGL_EMBEDDED_SKINS[s_skin_index].name, s_last_skin_switch_us,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

esp_err_t st7789_display_next_skin(void)
{
    return st7789_display_set_skin((uint8_t)((s_skin_index + 1U) % LVGL_SKIN_COUNT));
}

esp_err_t st7789_display_run_skin_benchmark(unsigned iterations)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (iterations == 0) {
        iterations = 20U;
    }
    uint64_t total_us = 0;
    for (unsigned i = 0; i < iterations; ++i) {
        const uint8_t next = (uint8_t)((s_skin_index + 1U) % LVGL_SKIN_COUNT);
        xSemaphoreTake(s_lvgl_mutex, portMAX_DELAY);
        apply_skin_locked(next);
        total_us += s_last_skin_switch_us;
        xSemaphoreGive(s_lvgl_mutex);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGI(TAG,
             "LVGL %u-skin benchmark: avg=%" PRIu64 " us, int_free=%u B, largest=%u B",
             iterations, total_us / iterations,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

void st7789_display_get_metrics(st7789_lvgl_metrics_t *metrics)
{
    if (metrics == NULL) {
        return;
    }
    memset(metrics, 0, sizeof(*metrics));
    metrics->fps = s_measured_fps;
    metrics->internal_free_bytes =
        (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    metrics->internal_largest_bytes =
        (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    metrics->psram_free_bytes =
        (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    metrics->skin_index = s_skin_index;
    snprintf(metrics->skin_name, sizeof(metrics->skin_name), "%s",
             LVGL_EMBEDDED_SKINS[s_skin_index].name);
    metrics->last_skin_switch_us = s_last_skin_switch_us;
    metrics->skin_switch_count = s_skin_switch_count;
}
