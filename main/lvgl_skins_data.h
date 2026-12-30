#pragma once
#include <stddef.h>
#include <stdint.h>

#define LVGL_SKIN_WIDTH  275U
#define LVGL_SKIN_HEIGHT 116U
#define LVGL_SKIN_COUNT  7U

typedef struct {
    const char *name;
    uint32_t pl_normal;
    uint32_t pl_current;
    uint32_t pl_normal_bg;
    uint32_t pl_selected_bg;
    uint32_t spec_color;
    const uint8_t *player_rle;
    size_t player_rle_size;
    const uint8_t *pl_rle;
    size_t pl_rle_size;
} lvgl_embedded_skin_t;

extern const lvgl_embedded_skin_t LVGL_EMBEDDED_SKINS[LVGL_SKIN_COUNT];
void lvgl_skin_rle_decode(const uint8_t *src, size_t src_len, uint16_t *dst, size_t max_pixels);
