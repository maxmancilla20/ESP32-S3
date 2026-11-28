#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_st7735.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "board_pins.h"
#include "st7735_display.h"

/* The 128x160 panel is used in landscape (MADCTL MV). If the image appears
 * upside down on your mounting, swap the two mirror flags. */
#define LCD_H_RES 160
#define LCD_V_RES 128
#define LCD_MIRROR_X true
#define LCD_MIRROR_Y false
#define LCD_SPI_HOST SPI2_HOST
#define LCD_GPIO_SCLK BOARD_PIN_TFT_SCLK
#define LCD_GPIO_MOSI BOARD_PIN_TFT_MOSI
#define LCD_GPIO_CS BOARD_PIN_TFT_CS
#define LCD_GPIO_DC BOARD_PIN_TFT_DC
#define LCD_GPIO_RST BOARD_PIN_TFT_RESET

#define LCD_TWO_PI 6.2831853f

#define CARD_Y 23
#define CARD_W 37
#define CARD_H 40
#define PANEL_Y 69
#define PANEL_H 43
#define TILE_W 39
#define TILE_ICON_Y 74
#define BANNER_Y 114
#define BANNER_H 13

static const char *TAG = "st7735_display";
static esp_lcd_panel_handle_t lcd_panel;
static uint16_t lcd_framebuffer[LCD_H_RES * LCD_V_RES];

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
} lcd_rgb_t;

static const lcd_rgb_t COLOR_BG = {3, 8, 20};
static const lcd_rgb_t COLOR_CARD = {9, 20, 38};
static const lcd_rgb_t COLOR_TEXT = {235, 242, 255};
static const lcd_rgb_t COLOR_LABEL = {200, 216, 238};
static const lcd_rgb_t COLOR_MUTED = {140, 160, 185};
static const lcd_rgb_t COLOR_LINE = {45, 120, 215};
static const lcd_rgb_t COLOR_DIVIDER = {25, 50, 85};
static const lcd_rgb_t COLOR_BAR_BG = {24, 38, 58};
static const lcd_rgb_t COLOR_BLUE = {30, 170, 255};
static const lcd_rgb_t COLOR_CYAN = {60, 200, 255};
static const lcd_rgb_t COLOR_GREEN = {60, 220, 90};
static const lcd_rgb_t COLOR_YELLOW = {255, 200, 30};
static const lcd_rgb_t COLOR_ORANGE = {255, 150, 40};
static const lcd_rgb_t COLOR_RED = {255, 65, 55};
static const lcd_rgb_t COLOR_OFF = {70, 80, 95};
static const lcd_rgb_t COLOR_OFF_TEXT = {170, 180, 195};
static const lcd_rgb_t COLOR_DARK_TEXT = {8, 16, 10};

static uint16_t lcd_rgb565(uint8_t red, uint8_t green, uint8_t blue)
{
    uint16_t color = ((uint16_t)(red & 0xF8) << 8)
                   | ((uint16_t)(green & 0xFC) << 3)
                   | (blue >> 3);
    /* The panel expects the RGB565 bytes in swapped order. */
    return (uint16_t)((color << 8) | (color >> 8));
}

static uint16_t lcd_color(lcd_rgb_t color)
{
    return lcd_rgb565(color.r, color.g, color.b);
}

static lcd_rgb_t lcd_mix(lcd_rgb_t from, lcd_rgb_t to, int percent_to)
{
    lcd_rgb_t mixed = {
        (uint8_t)((from.r * (100 - percent_to) + to.r * percent_to) / 100),
        (uint8_t)((from.g * (100 - percent_to) + to.g * percent_to) / 100),
        (uint8_t)((from.b * (100 - percent_to) + to.b * percent_to) / 100),
    };
    return mixed;
}

/* Blends a color toward the background; used for glows and dim fills. */
static uint16_t lcd_dim(lcd_rgb_t color, int percent)
{
    return lcd_color(lcd_mix(COLOR_BG, color, percent));
}

static void lcd_set_pixel(int x, int y, uint16_t color)
{
    if (x >= 0 && x < LCD_H_RES && y >= 0 && y < LCD_V_RES) {
        lcd_framebuffer[y * LCD_H_RES + x] = color;
    }
}

/* Clip rectangles to the framebuffer before writing their pixels. */
static void lcd_fill_rect(int x, int y, int width, int height, uint16_t color)
{
    for (int row = y; row < y + height; ++row) {
        for (int column = x; column < x + width; ++column) {
            lcd_set_pixel(column, row, color);
        }
    }
}

static void lcd_draw_line(int x0, int y0, int x1, int y1, uint16_t color)
{
    /* Bresenham's algorithm draws a line using integer pixel coordinates. */
    int dx = abs(x1 - x0);
    int sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0);
    int sy = y0 < y1 ? 1 : -1;
    int error = dx + dy;

    while (true) {
        lcd_set_pixel(x0, y0, color);
        if (x0 == x1 && y0 == y1) {
            break;
        }
        int twice_error = 2 * error;
        if (twice_error >= dy) {
            error += dy;
            x0 += sx;
        }
        if (twice_error <= dx) {
            error += dx;
            y0 += sy;
        }
    }
}

static void lcd_fill_circle(int center_x, int center_y, int radius,
                            uint16_t color)
{
    for (int y = -radius; y <= radius; ++y) {
        int extent = 0;
        while ((extent + 1) * (extent + 1) + y * y <= radius * radius) {
            ++extent;
        }
        lcd_fill_rect(center_x - extent, center_y + y, 2 * extent + 1, 1,
                      color);
    }
}

static void lcd_fill_round_rect(int x, int y, int width, int height,
                                int radius, uint16_t color)
{
    for (int row = 0; row < height; ++row) {
        int edge = -1;
        if (row < radius) {
            edge = row;
        } else if (row >= height - radius) {
            edge = height - 1 - row;
        }
        int inset = 0;
        if (edge >= 0) {
            float dy = (float)radius - (float)edge - 0.5f;
            float dx = sqrtf((float)(radius * radius) - dy * dy);
            inset = radius - (int)(dx + 0.5f);
        }
        lcd_fill_rect(x + inset, y + row, width - 2 * inset, 1, color);
    }
}

/* Rounded frame with a 1 px border and an optional neon-style outer glow. */
static void lcd_draw_frame(int x, int y, int width, int height, int radius,
                           lcd_rgb_t border, uint16_t fill, bool glow)
{
    if (glow) {
        lcd_fill_round_rect(x - 1, y - 1, width + 2, height + 2, radius + 1,
                            lcd_dim(border, 35));
    }
    lcd_fill_round_rect(x, y, width, height, radius, lcd_color(border));
    lcd_fill_round_rect(x + 1, y + 1, width - 2, height - 2, radius - 1, fill);
}

/* Three short glow strokes on each side of an icon. */
static void lcd_draw_side_rays(int center_x, int center_y, int distance,
                               uint16_t color)
{
    int left = center_x - distance;
    int right = center_x + distance;
    lcd_draw_line(left - 3, center_y - 5, left - 1, center_y - 4, color);
    lcd_draw_line(left - 3, center_y, left - 1, center_y, color);
    lcd_draw_line(left - 3, center_y + 5, left - 1, center_y + 4, color);
    lcd_draw_line(right + 1, center_y - 4, right + 3, center_y - 5, color);
    lcd_draw_line(right + 1, center_y, right + 3, center_y, color);
    lcd_draw_line(right + 1, center_y + 4, right + 3, center_y + 5, color);
}

/* ---------------------------------------------------------------- Font */

static uint64_t lcd_glyph(char character)
{
#define GLYPH(a, b, c, d, e) ((uint64_t)(a) | ((uint64_t)(b) << 8) | \
                              ((uint64_t)(c) << 16) | ((uint64_t)(d) << 24) | \
                              ((uint64_t)(e) << 32))
    switch (toupper((unsigned char)character)) {
    case 'A': return GLYPH(0x7E, 0x11, 0x11, 0x11, 0x7E);
    case 'B': return GLYPH(0x7F, 0x49, 0x49, 0x49, 0x36);
    case 'C': return GLYPH(0x3E, 0x41, 0x41, 0x41, 0x22);
    case 'D': return GLYPH(0x7F, 0x41, 0x41, 0x22, 0x1C);
    case 'E': return GLYPH(0x7F, 0x49, 0x49, 0x49, 0x41);
    case 'F': return GLYPH(0x7F, 0x09, 0x09, 0x09, 0x01);
    case 'G': return GLYPH(0x3E, 0x41, 0x49, 0x49, 0x7A);
    case 'H': return GLYPH(0x7F, 0x08, 0x08, 0x08, 0x7F);
    case 'I': return GLYPH(0x00, 0x41, 0x7F, 0x41, 0x00);
    case 'J': return GLYPH(0x20, 0x40, 0x41, 0x3F, 0x01);
    case 'K': return GLYPH(0x7F, 0x08, 0x14, 0x22, 0x41);
    case 'L': return GLYPH(0x7F, 0x40, 0x40, 0x40, 0x40);
    case 'M': return GLYPH(0x7F, 0x02, 0x0C, 0x02, 0x7F);
    case 'N': return GLYPH(0x7F, 0x04, 0x08, 0x10, 0x7F);
    case 'O': return GLYPH(0x3E, 0x41, 0x41, 0x41, 0x3E);
    case 'P': return GLYPH(0x7F, 0x09, 0x09, 0x09, 0x06);
    case 'Q': return GLYPH(0x3E, 0x41, 0x51, 0x21, 0x5E);
    case 'R': return GLYPH(0x7F, 0x09, 0x19, 0x29, 0x46);
    case 'S': return GLYPH(0x46, 0x49, 0x49, 0x49, 0x31);
    case 'T': return GLYPH(0x01, 0x01, 0x7F, 0x01, 0x01);
    case 'U': return GLYPH(0x3F, 0x40, 0x40, 0x40, 0x3F);
    case 'V': return GLYPH(0x1F, 0x20, 0x40, 0x20, 0x1F);
    case 'W': return GLYPH(0x3F, 0x40, 0x38, 0x40, 0x3F);
    case 'X': return GLYPH(0x63, 0x14, 0x08, 0x14, 0x63);
    case 'Y': return GLYPH(0x07, 0x08, 0x70, 0x08, 0x07);
    case 'Z': return GLYPH(0x61, 0x51, 0x49, 0x45, 0x43);
    case '0': return GLYPH(0x3E, 0x51, 0x49, 0x45, 0x3E);
    case '1': return GLYPH(0x00, 0x42, 0x7F, 0x40, 0x00);
    case '2': return GLYPH(0x42, 0x61, 0x51, 0x49, 0x46);
    case '3': return GLYPH(0x21, 0x41, 0x45, 0x4B, 0x31);
    case '4': return GLYPH(0x18, 0x14, 0x12, 0x7F, 0x10);
    case '5': return GLYPH(0x27, 0x45, 0x45, 0x45, 0x39);
    case '6': return GLYPH(0x3C, 0x4A, 0x49, 0x49, 0x30);
    case '7': return GLYPH(0x01, 0x71, 0x09, 0x05, 0x03);
    case '8': return GLYPH(0x36, 0x49, 0x49, 0x49, 0x36);
    case '9': return GLYPH(0x06, 0x49, 0x49, 0x29, 0x1E);
    case '.': return GLYPH(0x00, 0x60, 0x60, 0x00, 0x00);
    case ',': return GLYPH(0x00, 0x80, 0x60, 0x00, 0x00);
    case ':': return GLYPH(0x00, 0x00, 0x22, 0x00, 0x00);
    case '-': return GLYPH(0x08, 0x08, 0x08, 0x08, 0x08);
    case '%': return GLYPH(0x23, 0x13, 0x08, 0x64, 0x62);
    case '/': return GLYPH(0x20, 0x10, 0x08, 0x04, 0x02);
    case '!': return GLYPH(0x00, 0x00, 0x5F, 0x00, 0x00);
    case '?': return GLYPH(0x02, 0x01, 0x51, 0x09, 0x06);
    case '+': return GLYPH(0x08, 0x08, 0x3E, 0x08, 0x08);
    case '>': return GLYPH(0x41, 0x22, 0x14, 0x08, 0x00);
    /* '*' is rendered as a degree sign. */
    case '*': return GLYPH(0x06, 0x09, 0x09, 0x06, 0x00);
    default:  return 0;
    }
#undef GLYPH
}

/* Proportional font: each glyph only occupies its non-empty columns. */
static int lcd_glyph_span(uint64_t glyph, int *first_column)
{
    int first = -1;
    int last = -1;
    for (int column = 0; column < 5; ++column) {
        if (((glyph >> (column * 8)) & 0xFF) != 0) {
            if (first < 0) {
                first = column;
            }
            last = column;
        }
    }
    *first_column = first < 0 ? 0 : first;
    return first < 0 ? 2 : last - first + 1;
}

static int lcd_text_width(const char *text, int scale)
{
    int width = 0;
    for (; *text != '\0'; ++text) {
        int first_column;
        width += (lcd_glyph_span(lcd_glyph(*text), &first_column) + 1) * scale;
    }
    return width > 0 ? width - scale : 0;
}

static int lcd_draw_text(int x, int y, const char *text, uint16_t color,
                         int scale)
{
    for (; *text != '\0'; ++text) {
        uint64_t glyph = lcd_glyph(*text);
        int first_column;
        int span = lcd_glyph_span(glyph, &first_column);
        for (int column = 0; column < span; ++column) {
            uint8_t pixels = (uint8_t)(glyph >> ((first_column + column) * 8));
            for (int row = 0; row < 8; ++row) {
                if ((pixels & (1U << row)) != 0) {
                    lcd_fill_rect(x + column * scale, y + row * scale,
                                  scale, scale, color);
                }
            }
        }
        x += (span + 1) * scale;
    }
    return x;
}

static void lcd_draw_text_centered(int center_x, int y, const char *text,
                                   uint16_t color, int scale)
{
    lcd_draw_text(center_x - lcd_text_width(text, scale) / 2, y, text, color,
                  scale);
}

/* Bold: each glyph is drawn twice, one pixel apart, with an extra pixel of
 * spacing so neighbouring letters do not merge. */
static void lcd_draw_text_bold(int x, int y, const char *text, uint16_t color)
{
    char glyph[2] = {0};
    for (; *text != '\0'; ++text) {
        glyph[0] = *text;
        lcd_draw_text(x + 1, y, glyph, color, 1);
        x = lcd_draw_text(x, y, glyph, color, 1) + 1;
    }
}

/* ---------------------------------------------------------------- Icons */

/* Draws a character-map icon; each key in `keys` maps to the same index in
 * `colors`, and '.' is transparent. */
static void lcd_draw_char_icon(int x, int y, const char *const *rows,
                               int height, const char *keys,
                               const uint16_t *colors)
{
    for (int row = 0; row < height; ++row) {
        for (int column = 0; rows[row][column] != '\0'; ++column) {
            char pixel = rows[row][column];
            if (pixel == '.') {
                continue;
            }
            for (int index = 0; keys[index] != '\0'; ++index) {
                if (keys[index] == pixel) {
                    lcd_set_pixel(x + column, y + row, colors[index]);
                    break;
                }
            }
        }
    }
}

/* Soil moisture: water drop next to a sprout growing from the soil. */
static const char *const icon_soil[] = {
    "..#.......",
    "..#.....gg",
    ".###...ggg",
    ".###..ggg.",
    "#####.gg..",
    "#w###.s...",
    ".###..sgg.",
    "......sg..",
    ".bbbbbbbbb",
    "bbkbbbbkbb",
    "bbbbbkbbbb",
};

/* Air humidity: cloud with falling drops. */
static const char *const icon_humidity[] = {
    "...##.....",
    "..#ww#.##.",
    ".#w######.",
    "##########",
    "##########",
    ".########.",
    "..........",
    "..d....d..",
    ".ddd..ddd.",
    ".ddd..ddd.",
    "..d....d..",
};

static const char *const icon_thermometer[] = {
    ".###.",
    ".#.#.",
    ".#.#.",
    ".#r#.",
    ".#r#.",
    ".#r#.",
    ".#r#.",
    "#rrr#",
    "#rrr#",
    "#rrr#",
    ".###.",
};

static const char *const icon_gear[] = {
    "....#....",
    ".#.###.#.",
    "..#####..",
    ".##...##.",
    "###...###",
    ".##...##.",
    "..#####..",
    ".#.###.#.",
    "....#....",
};

static const char *const icon_bulb[] = {
    ".....######.....",
    "....#yyyyyy#....",
    "...#ywyyyyyy#...",
    "..#ywyyyyyyyy#..",
    "..#wyyyyyyyyy#..",
    "..#yyyfyyfyyy#..",
    "..#yyyfyyfyyy#..",
    "...#yyyffyyy#...",
    "....#yyffyy#....",
    ".....#yffy#.....",
    ".....#yffy#.....",
    ".....bbbbbb.....",
    ".....dddddd.....",
    ".....bbbbbb.....",
    "......dddd......",
};

static const char *const icon_pump[] = {
    ".......##.......",
    "......####......",
    ".....######.....",
    "....########....",
    "....#w######....",
    "....#w######....",
    "....##w#####....",
    ".....######.....",
    "......####......",
    "................",
    "##.....###.....#",
    "..#...#...#...#.",
    "...###.....###..",
    "##.....###.....#",
    "..#...#...#...#.",
    "...###.....###..",
};

static void lcd_draw_sun(int center_x, int center_y, lcd_rgb_t color)
{
    uint16_t sun = lcd_color(color);
    uint16_t core = lcd_color(lcd_mix(color, COLOR_TEXT, 45));
    lcd_fill_circle(center_x, center_y, 2, sun);
    lcd_set_pixel(center_x - 1, center_y - 1, core);
    for (int i = 0; i < 2; ++i) {
        int far = 4 + i;
        lcd_set_pixel(center_x, center_y - far, sun);
        lcd_set_pixel(center_x, center_y + far, sun);
        lcd_set_pixel(center_x - far, center_y, sun);
        lcd_set_pixel(center_x + far, center_y, sun);
    }
    lcd_set_pixel(center_x - 3, center_y - 3, sun);
    lcd_set_pixel(center_x + 3, center_y - 3, sun);
    lcd_set_pixel(center_x - 3, center_y + 3, sun);
    lcd_set_pixel(center_x + 3, center_y + 3, sun);
}

static void lcd_draw_warning(int x, int y, int height, uint16_t fill,
                             uint16_t mark)
{
    for (int row = 0; row < height; ++row) {
        int half = (row + 1) / 2;
        lcd_fill_rect(x + height / 2 - half, y + row, 2 * half + 1, 1, fill);
    }
    int center = x + height / 2;
    lcd_fill_rect(center, y + height * 3 / 10, 1, height * 6 / 10 - height * 3 / 10 + 1,
                  mark);
    lcd_set_pixel(center, y + height - 2, mark);
}

static void lcd_draw_check(int x, int y, uint16_t color)
{
    for (int thickness = 0; thickness < 2; ++thickness) {
        lcd_draw_line(x, y + 3 + thickness, x + 2, y + 5 + thickness, color);
        lcd_draw_line(x + 2, y + 5 + thickness, x + 7, y + thickness, color);
    }
}

static void lcd_draw_house(int x, int y)
{
    const uint16_t outline = lcd_color((lcd_rgb_t){190, 215, 245});
    const uint16_t inner = lcd_color(COLOR_LINE);
    const uint16_t leaf = lcd_color(COLOR_GREEN);
    const uint16_t stem = lcd_color((lcd_rgb_t){35, 150, 60});

    lcd_draw_line(x, y + 8, x + 8, y + 1, outline);
    lcd_draw_line(x + 8, y + 1, x + 16, y + 8, outline);
    lcd_draw_line(x + 3, y + 8, x + 8, y + 4, inner);
    lcd_draw_line(x + 8, y + 4, x + 13, y + 8, inner);
    lcd_draw_line(x + 2, y + 8, x + 2, y + 16, outline);
    lcd_draw_line(x + 14, y + 8, x + 14, y + 16, outline);
    lcd_draw_line(x, y + 16, x + 16, y + 16, outline);

    lcd_fill_rect(x + 8, y + 10, 1, 6, stem);
    lcd_fill_rect(x + 5, y + 10, 2, 1, leaf);
    lcd_fill_rect(x + 5, y + 11, 3, 1, leaf);
    lcd_fill_rect(x + 6, y + 12, 2, 1, leaf);
    lcd_fill_rect(x + 10, y + 9, 2, 1, leaf);
    lcd_fill_rect(x + 9, y + 10, 3, 1, leaf);
    lcd_fill_rect(x + 9, y + 11, 2, 1, leaf);

    lcd_draw_sun(x + 19, y + 4, COLOR_YELLOW);
}

static void lcd_draw_wifi(int x, int y, bool connected)
{
    const uint16_t color = lcd_color(connected ? COLOR_CYAN : COLOR_OFF);
    const float radii[] = {3.0f, 6.0f, 9.0f};

    for (int dy = -10; dy <= 0; ++dy) {
        for (int dx = -7; dx <= 7; ++dx) {
            if (abs(dx) > -dy + 1) {
                continue;
            }
            float distance = sqrtf((float)(dx * dx + dy * dy));
            bool on = distance <= 1.0f;
            for (size_t i = 0; i < sizeof(radii) / sizeof(radii[0]); ++i) {
                if (fabsf(distance - radii[i]) < 0.65f && dy < -1) {
                    on = true;
                }
            }
            if (on) {
                lcd_set_pixel(x + 7 + dx, y + 10 + dy, color);
            }
        }
    }
    if (!connected) {
        const uint16_t slash = lcd_color(COLOR_RED);
        lcd_draw_line(x + 2, y, x + 12, y + 10, slash);
        lcd_draw_line(x + 3, y, x + 13, y + 10, slash);
    }
}

static void lcd_draw_fan(int center_x, int center_y, bool on)
{
    const lcd_rgb_t blade = on ? COLOR_GREEN : COLOR_OFF;
    const uint16_t blade_light = lcd_color(blade);
    const uint16_t blade_dark = lcd_dim(blade, 55);
    const uint16_t hub = lcd_color(lcd_mix(blade, COLOR_TEXT, 60));

    for (int dy = -7; dy <= 7; ++dy) {
        for (int dx = -7; dx <= 7; ++dx) {
            float radius = sqrtf((float)(dx * dx + dy * dy));
            uint16_t color;
            if (radius > 7.3f) {
                continue;
            } else if (radius < 1.2f) {
                color = hub;
            } else if (radius < 2.5f) {
                color = blade_dark;
            } else {
                float phase = atan2f((float)dy, (float)dx) * (4.0f / LCD_TWO_PI)
                            + radius * 0.07f;
                phase -= floorf(phase);
                if (phase >= 0.55f) {
                    continue;
                }
                color = phase < 0.15f ? blade_dark : blade_light;
            }
            lcd_set_pixel(center_x + dx, center_y + dy, color);
        }
    }
    if (on) {
        lcd_draw_side_rays(center_x, center_y, 9, blade_light);
    }
}

static void lcd_draw_bulb(int x, int y, bool on)
{
    const uint16_t colors[] = {
        lcd_color(on ? COLOR_ORANGE : COLOR_OFF),
        lcd_color(on ? COLOR_YELLOW : (lcd_rgb_t){40, 46, 58}),
        lcd_color(on ? (lcd_rgb_t){255, 250, 215} : COLOR_OFF),
        lcd_color(on ? COLOR_ORANGE : COLOR_OFF),
        lcd_color((lcd_rgb_t){170, 175, 185}),
        lcd_color((lcd_rgb_t){105, 110, 120}),
    };
    lcd_draw_char_icon(x, y, icon_bulb, 15, "#ywfbd", colors);
    if (on) {
        lcd_draw_side_rays(x + 8, y + 5, 8, colors[1]);
        lcd_draw_line(x + 8, y - 3, x + 8, y - 2, colors[1]);
    }
}

static void lcd_draw_pump(int x, int y, bool on)
{
    const lcd_rgb_t water = on ? COLOR_BLUE : COLOR_OFF;
    const uint16_t colors[] = {
        lcd_color(water),
        lcd_color(lcd_mix(water, COLOR_TEXT, 70)),
    };
    lcd_draw_char_icon(x, y, icon_pump, 16, "#w", colors);
}

static void lcd_draw_tank(int x, int y, st7735_water_level_t level)
{
    const uint16_t outline = lcd_color((lcd_rgb_t){190, 215, 245});
    const uint16_t water = lcd_color(COLOR_BLUE);
    const uint16_t surface = lcd_color(lcd_mix(COLOR_BLUE, COLOR_TEXT, 55));

    lcd_fill_rect(x + 1, y + 2, 2, 1, outline);
    lcd_fill_rect(x + 13, y + 2, 2, 1, outline);
    lcd_fill_rect(x + 2, y + 2, 1, 13, outline);
    lcd_fill_rect(x + 13, y + 2, 1, 13, outline);
    lcd_fill_rect(x + 2, y + 14, 12, 1, outline);

    if (level == ST7735_WATER_LEVEL_UNKNOWN) {
        lcd_draw_text(x + 6, y + 5, "?", lcd_color(COLOR_OFF_TEXT), 1);
        return;
    }
    int top = level == ST7735_WATER_LEVEL_LOW ? y + 11 : y + 5;
    lcd_fill_rect(x + 3, top, 10, y + 14 - top, water);
    lcd_fill_rect(x + 3, top, 10, 1, surface);
    if (level == ST7735_WATER_LEVEL_LOW) {
        lcd_draw_warning(x + 9, y + 7, 9, lcd_color(COLOR_RED),
                         lcd_color(COLOR_TEXT));
        lcd_draw_side_rays(x + 8, y + 8, 10, lcd_color(COLOR_RED));
    }
}

/* ------------------------------------------------------------- Widgets */

static void lcd_draw_header(const st7735_dashboard_t *dashboard)
{
    const uint16_t white = lcd_color(COLOR_TEXT);
    const uint16_t line = lcd_color(COLOR_LINE);
    static const char *const months[] = {
        "JAN", "FEB", "MAR", "APR", "MAY", "JUN",
        "JUL", "AUG", "SEP", "OCT", "NOV", "DEC",
    };
    char date[16];
    char time_text[16];

    lcd_draw_house(2, 1);
    lcd_draw_text_bold(26, 6, "GREENHOUSE", white);
    lcd_draw_wifi(98, 4, dashboard->wifi_connected);
    lcd_fill_rect(114, 3, 1, 14, line);

    if (dashboard->clock_valid) {
        const struct tm *clock = &dashboard->clock;
        int hour12 = clock->tm_hour % 12 == 0 ? 12 : clock->tm_hour % 12;
        snprintf(date, sizeof(date), "%s %d",
                 months[(unsigned)clock->tm_mon % 12], clock->tm_mday);
        snprintf(time_text, sizeof(time_text), "%02d:%02d %s", hour12,
                 clock->tm_min, clock->tm_hour < 12 ? "AM" : "PM");
        lcd_draw_text(117, 2, date, white, 1);
    } else {
        int64_t elapsed_seconds = esp_timer_get_time() / 1000000;
        snprintf(time_text, sizeof(time_text), "%02lld:%02lld",
                 (long long)((elapsed_seconds / 3600) % 100),
                 (long long)((elapsed_seconds / 60) % 60));
        lcd_draw_text(117, 2, "UPTIME", lcd_color(COLOR_MUTED), 1);
    }
    lcd_draw_text(117, 11, time_text, white, 1);
    lcd_fill_rect(26, 19, 132, 1, line);
}

typedef enum {
    SENSOR_ICON_MOISTURE,
    SENSOR_ICON_HUMIDITY,
    SENSOR_ICON_LUX,
    SENSOR_ICON_TEMPERATURE,
} sensor_icon_t;

static void lcd_draw_sensor_card(int x, sensor_icon_t icon, const char *label,
                                 lcd_rgb_t accent, lcd_rgb_t bar_end,
                                 const char *value, const char *suffix,
                                 const char *superscript, int bar_percent)
{
    const int y = CARD_Y;
    const uint16_t white = lcd_color(COLOR_TEXT);

    lcd_draw_frame(x, y, CARD_W, CARD_H, 4, accent, lcd_color(COLOR_CARD),
                   true);
    int label_x = x + 13;

    switch (icon) {
    case SENSOR_ICON_MOISTURE: {
        const lcd_rgb_t soil = {150, 95, 45};
        const uint16_t colors[] = {
            lcd_color(COLOR_CYAN), lcd_color(lcd_mix(COLOR_CYAN, COLOR_TEXT, 70)),
            lcd_color(COLOR_GREEN), lcd_dim(COLOR_GREEN, 60),
            lcd_color(soil), lcd_dim(soil, 60),
        };
        lcd_draw_char_icon(x + 1, y + 3, icon_soil, 11, "#wgsbk", colors);
        break;
    }
    case SENSOR_ICON_HUMIDITY: {
        const lcd_rgb_t cloud = {190, 200, 215};
        const uint16_t colors[] = {
            lcd_color(cloud), lcd_color(COLOR_TEXT), lcd_color(COLOR_CYAN),
        };
        lcd_draw_char_icon(x + 1, y + 3, icon_humidity, 11, "#wd", colors);
        break;
    }
    case SENSOR_ICON_LUX:
        lcd_draw_sun(x + 6, y + 8, accent);
        break;
    case SENSOR_ICON_TEMPERATURE: {
        const uint16_t colors[] = {
            lcd_color((lcd_rgb_t){220, 225, 235}), lcd_color(accent),
        };
        lcd_draw_char_icon(x + 4, y + 3, icon_thermometer, 11, "#r", colors);
        label_x = x + 11;
        break;
    }
    }
    lcd_draw_text(label_x, y + 4, label, lcd_color(COLOR_LABEL), 1);

    /* Big value with a small unit suffix and an optional superscript above
     * it; falls back to the small font when the value would not fit inside
     * the card. */
    const int available = CARD_W - 4;
    int scale = 2;
    int suffix_width = suffix[0] != '\0' ? lcd_text_width(suffix, 1) + 1 : 0;
    int superscript_width = superscript[0] != '\0'
                          ? lcd_text_width(superscript, 1) + 1 : 0;
    if (superscript_width > suffix_width) {
        suffix_width = superscript_width;
    }
    int total = lcd_text_width(value, scale) + suffix_width;
    if (total > available) {
        scale = 1;
        total = lcd_text_width(value, scale) + suffix_width;
    }
    int value_x = x + (CARD_W - total) / 2;
    int value_y = y + 16 + (scale == 1 ? 7 : 0);
    int end_x = lcd_draw_text(value_x, value_y, value, white, scale);
    if (suffix[0] != '\0') {
        lcd_draw_text(end_x, y + 23, suffix, white, 1);
    }
    if (superscript[0] != '\0') {
        lcd_draw_text(end_x, y + 15, superscript, lcd_color(accent), 1);
    }

    const int bar_x = x + 4;
    const int bar_y = y + 33;
    const int bar_width = CARD_W - 8;
    lcd_fill_round_rect(bar_x, bar_y, bar_width, 4, 2, lcd_color(COLOR_BAR_BG));
    if (bar_percent < 0) {
        bar_percent = 0;
    } else if (bar_percent > 100) {
        bar_percent = 100;
    }
    int fill_width = bar_width * bar_percent / 100;
    for (int column = 0; column < fill_width; ++column) {
        uint16_t color = lcd_color(lcd_mix(accent, bar_end,
                                           column * 100 / (bar_width - 1)));
        bool rounded_end = column == 0 || column == fill_width - 1;
        lcd_fill_rect(bar_x + column, bar_y + (rounded_end ? 1 : 0), 1,
                      rounded_end ? 2 : 4, color);
    }
}

static void lcd_draw_badge(int center_x, int y, const char *text,
                           lcd_rgb_t fill, lcd_rgb_t text_color)
{
    int text_width = lcd_text_width(text, 1);
    int width = text_width + 10;
    if (width < 24) {
        width = 24;
    }
    int x = center_x - width / 2;
    lcd_fill_round_rect(x - 1, y - 1, width + 2, 11, 5, lcd_dim(fill, 35));
    lcd_fill_round_rect(x, y, width, 9, 4, lcd_color(fill));
    lcd_draw_text(x + (width - text_width) / 2, y + 1, text,
                  lcd_color(text_color), 1);
}

static void lcd_draw_switch_badge(int center_x, bool on, lcd_rgb_t on_color)
{
    if (on) {
        lcd_draw_badge(center_x, 101, "ON", on_color, COLOR_DARK_TEXT);
    } else {
        lcd_draw_badge(center_x, 101, "OFF", COLOR_OFF, COLOR_OFF_TEXT);
    }
}

static void lcd_draw_actuators(const st7735_dashboard_t *dashboard)
{
    const uint16_t background = lcd_color(COLOR_BG);
    const uint16_t label = lcd_color((lcd_rgb_t){220, 230, 245});
    const uint16_t divider = lcd_color(COLOR_DIVIDER);

    lcd_draw_frame(1, PANEL_Y, LCD_H_RES - 2, PANEL_H, 4, COLOR_LINE,
                   background, false);
    lcd_fill_rect(2, 64, 77, 10, background);
    const uint16_t gear[] = {lcd_color((lcd_rgb_t){180, 200, 225})};
    lcd_draw_char_icon(4, 64, icon_gear, 9, "#", gear);
    lcd_draw_text(16, 65, "ACTUADORES", lcd_color(COLOR_TEXT), 1);

    for (int i = 1; i < 4; ++i) {
        lcd_fill_rect(2 + i * TILE_W, 76, 1, 31, divider);
    }

    int center = 2 + TILE_W / 2;
    lcd_draw_fan(center, TILE_ICON_Y + 7, dashboard->fan_on);
    lcd_draw_text_centered(center, 92, "VENT", label, 1);
    lcd_draw_switch_badge(center, dashboard->fan_on, COLOR_GREEN);

    center += TILE_W;
    uint8_t light_percent = dashboard->light_percent > 100
                          ? 100 : dashboard->light_percent;
    lcd_draw_bulb(center - 8, TILE_ICON_Y, light_percent > 0);
    lcd_draw_text_centered(center, 92, "LUZ", label, 1);
    if (light_percent > 0 && light_percent < 100) {
        char percent_text[5];
        snprintf(percent_text, sizeof(percent_text), "%u%%",
                 (unsigned int)light_percent);
        lcd_draw_badge(center, 101, percent_text, COLOR_YELLOW,
                       COLOR_DARK_TEXT);
    } else {
        lcd_draw_switch_badge(center, light_percent > 0, COLOR_YELLOW);
    }

    center += TILE_W;
    lcd_draw_pump(center - 8, TILE_ICON_Y, dashboard->pump_on);
    lcd_draw_text_centered(center, 92, "BOMBA", label, 1);
    if (dashboard->pump_locked) {
        lcd_draw_badge(center, 101, "BLOQ", COLOR_ORANGE, COLOR_DARK_TEXT);
    } else {
        lcd_draw_switch_badge(center, dashboard->pump_on, COLOR_BLUE);
    }

    center += TILE_W;
    lcd_draw_tank(center - 8, TILE_ICON_Y, dashboard->water_level);
    lcd_draw_text_centered(center, 92, "AGUA", label, 1);
    switch (dashboard->water_level) {
    case ST7735_WATER_LEVEL_OK:
        lcd_draw_badge(center, 101, "OK", COLOR_GREEN, COLOR_DARK_TEXT);
        break;
    case ST7735_WATER_LEVEL_LOW:
        lcd_draw_badge(center, 101, "BAJO", COLOR_RED, COLOR_TEXT);
        break;
    default:
        lcd_draw_badge(center, 101, "N/D", COLOR_OFF, COLOR_OFF_TEXT);
        break;
    }
}

static void lcd_draw_status_banner(st7735_status_level_t level,
                                   const char *text)
{
    lcd_rgb_t accent = COLOR_GREEN;
    if (level == ST7735_STATUS_WARNING) {
        accent = COLOR_ORANGE;
    } else if (level == ST7735_STATUS_ALARM) {
        accent = COLOR_RED;
    }
    if (text == NULL) {
        text = "";
    }

    lcd_draw_frame(7, BANNER_Y, LCD_H_RES - 14, BANNER_H, 4, accent,
                   lcd_dim(accent, 18), true);
    if (level == ST7735_STATUS_ALARM) {
        lcd_draw_side_rays(LCD_H_RES / 2, BANNER_Y + BANNER_H / 2,
                           LCD_H_RES / 2 - 5, lcd_color(accent));
    }

    const int icon_width = level == ST7735_STATUS_OK ? 8 : 9;
    int text_width = lcd_text_width(text, 1);
    int x = (LCD_H_RES - (icon_width + 4 + text_width)) / 2;
    uint16_t text_color = lcd_color(lcd_mix(accent, COLOR_TEXT, 35));
    if (level == ST7735_STATUS_OK) {
        lcd_draw_check(x, BANNER_Y + 3, text_color);
    } else {
        lcd_draw_warning(x, BANNER_Y + 2, 9, lcd_color(accent),
                         lcd_dim(accent, 18));
    }
    lcd_draw_text(x + icon_width + 4, BANNER_Y + 3, text, text_color, 1);
}

/* ----------------------------------------------------------- Public API */

static esp_err_t lcd_render(void)
{
    return esp_lcd_panel_draw_bitmap(lcd_panel, 0, 0, LCD_H_RES, LCD_V_RES,
                                     lcd_framebuffer);
}

esp_err_t st7735_display_init(void)
{
    const spi_bus_config_t bus_config = {
        .sclk_io_num = LCD_GPIO_SCLK,
        .mosi_io_num = LCD_GPIO_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = sizeof(lcd_framebuffer),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_SPI_HOST, &bus_config, SPI_DMA_CH_AUTO),
                        TAG, "SPI bus initialization failed");

    const esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = LCD_GPIO_DC,
        .cs_gpio_num = LCD_GPIO_CS,
        .pclk_hz = 20 * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    esp_lcd_panel_io_handle_t panel_io = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST,
                                                 &io_config, &panel_io),
                        TAG, "LCD SPI IO initialization failed");

    /* This module shows red and blue swapped when the MADCTL BGR bit is set,
     * so RGB order is used and all colors in this file are true RGB. */
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = LCD_GPIO_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7735(panel_io, &panel_config, &lcd_panel),
                        TAG, "ST7735 driver initialization failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(lcd_panel), TAG, "LCD reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(lcd_panel), TAG, "LCD initialization failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(lcd_panel, true), TAG,
                        "LCD landscape rotation failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(lcd_panel, LCD_MIRROR_X, LCD_MIRROR_Y),
                        TAG, "LCD mirror setup failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(lcd_panel, true), TAG, "LCD display enable failed");

    ESP_LOGI(TAG, "ST7735 initialized (%dx%d landscape)", LCD_H_RES, LCD_V_RES);
    return ESP_OK;
}

esp_err_t st7735_display_fill_color(uint8_t red, uint8_t green, uint8_t blue)
{
    lcd_fill_rect(0, 0, LCD_H_RES, LCD_V_RES, lcd_rgb565(red, green, blue));
    return lcd_render();
}

esp_err_t st7735_display_show_dashboard(const st7735_dashboard_t *dashboard)
{
    if (dashboard == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    char value[12];
    char suffix[8];

    lcd_fill_rect(0, 0, LCD_H_RES, LCD_V_RES, lcd_color(COLOR_BG));
    lcd_draw_header(dashboard);

    int soil = dashboard->soil_percent;
    snprintf(value, sizeof(value), "%d", soil);
    lcd_draw_sensor_card(2, SENSOR_ICON_MOISTURE, "SOIL", COLOR_BLUE,
                         COLOR_CYAN, dashboard->soil_valid ? value : "--",
                         dashboard->soil_valid ? "%" : "", "",
                         dashboard->soil_valid ? soil : 0);

    int humidity = (int)(dashboard->humidity + 0.5f);
    snprintf(value, sizeof(value), "%d", humidity);
    lcd_draw_sensor_card(42, SENSOR_ICON_HUMIDITY, "HUM", COLOR_GREEN,
                         (lcd_rgb_t){120, 240, 140},
                         dashboard->dht_valid ? value : "--",
                         dashboard->dht_valid ? "%" : "", "",
                         dashboard->dht_valid ? humidity : 0);

    int lux = dashboard->light_lux < 0 ? 0 : dashboard->light_lux;
    suffix[0] = '\0';
    if (lux < 1000) {
        snprintf(value, sizeof(value), "%d", lux);
    } else if (lux < 10000) {
        snprintf(value, sizeof(value), "%d", lux / 1000);
        snprintf(suffix, sizeof(suffix), ".%dK", (lux % 1000) / 100);
    } else {
        snprintf(value, sizeof(value), "%d", lux / 1000);
        snprintf(suffix, sizeof(suffix), "K");
    }
    /* Logarithmic bar: 1 lux .. 100 klux (full sun); full when the sensor is
     * beyond its calibrated range. */
    int lux_percent = dashboard->light_over_range
                    ? 100 : (int)(log10f((float)lux + 1.0f) * 20.0f);
    lcd_draw_sensor_card(82, SENSOR_ICON_LUX, "LUX", COLOR_YELLOW,
                         (lcd_rgb_t){255, 230, 120},
                         dashboard->light_valid ? value : "--",
                         dashboard->light_valid ? suffix : "",
                         dashboard->light_valid && dashboard->light_over_range
                             ? "+" : "",
                         dashboard->light_valid ? lux_percent : 0);

    int tenths = (int)lroundf(dashboard->temperature_c * 10.0f);
    snprintf(value, sizeof(value), "%s%d", tenths < 0 ? "-" : "",
             abs(tenths) / 10);
    snprintf(suffix, sizeof(suffix), ".%d", abs(tenths) % 10);
    /* Temperature bar spans 0..50 C (DHT11 range). */
    lcd_draw_sensor_card(122, SENSOR_ICON_TEMPERATURE, "TEMP", COLOR_RED,
                         COLOR_ORANGE, dashboard->dht_valid ? value : "--",
                         dashboard->dht_valid ? suffix : "", "",
                         dashboard->dht_valid ? tenths / 5 : 0);

    lcd_draw_actuators(dashboard);
    lcd_draw_status_banner(dashboard->status_level, dashboard->status_text);

    return lcd_render();
}
