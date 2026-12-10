#ifndef THUMBYONE_PANEL_H
#define THUMBYONE_PANEL_H
/*
 * Display panel selection, shared by every slot's LCD driver.
 *
 * ThumbyOne ships one copy of the LCD driver per slot (each slot is an
 * independent bare-metal image), so a panel swap would otherwise mean
 * editing eight near-identical files by hand. This header holds the
 * panel-specific parts — controller init sequence, pixel window offsets
 * and MADCTL — so a rebuild for different hardware is one CMake flag.
 *
 * Select with the THUMBYONE_PANEL CMake option:
 *
 *   -DTHUMBYONE_PANEL=GC9107   (default) the stock 0.85" IPS panel
 *   -DTHUMBYONE_PANEL=ST7735S  a 1.44" 128x128 IPS module
 *
 * GC9107 is the default and is untouched by this header: each driver
 * keeps its own original register block under `#if !THUMBYONE_PANEL_ST7735S`,
 * and every offset here is 0, so a stock build compiles exactly the code
 * it always did.
 *
 * ---- Bring-up notes for a non-stock panel -------------------------------
 *
 * If the screen stays blank, that's wiring or reset, not this file. If an
 * image appears but is wrong, the fix is one number:
 *
 *   shifted, stripe along an edge -> THUMBYONE_PANEL_ROW/COL_OFFSET
 *   upside down or mirrored       -> THUMBYONE_PANEL_MADCTL (0xC0/0x60/0xA0)
 *   red and blue swapped          -> toggle the 0x08 BGR bit in MADCTL
 *   photo-negative colours        -> THUMBYONE_PANEL_INVERT
 *
 * All four are overridable from the build (e.g. -DTHUMBYONE_PANEL_ROW_OFFSET=1)
 * so they can be tuned without editing source.
 */

#include <stdint.h>
#include <stddef.h>
#include "pico/time.h"

#ifndef THUMBYONE_PANEL_ST7735S
#define THUMBYONE_PANEL_ST7735S 0
#endif

/* ---- Panel geometry ----------------------------------------------------
 * The framebuffer is always 128x128. What varies is where that sits inside
 * the controller's RAM. GC9107 has 128x160 of RAM and the stock glass is
 * wired to row 0, so no offset. ST7735S has 132x162 and the 1.44" glass is
 * inset within it, so the visible area starts at column 2 / row 3 (the
 * values Adafruit's library uses for this panel; some units want row 1). */
#if THUMBYONE_PANEL_ST7735S
  #ifndef THUMBYONE_PANEL_COL_OFFSET
  #define THUMBYONE_PANEL_COL_OFFSET 2
  #endif
  #ifndef THUMBYONE_PANEL_ROW_OFFSET
  #define THUMBYONE_PANEL_ROW_OFFSET 3
  #endif
  /* Most ST7735 panels are wired BGR, so the 0x08 bit is set by default.
   * Clear it to 0x00 if red and blue come out swapped. */
  #ifndef THUMBYONE_PANEL_MADCTL
  #define THUMBYONE_PANEL_MADCTL 0x08
  #endif
  #ifndef THUMBYONE_PANEL_INVERT
  #define THUMBYONE_PANEL_INVERT 0
  #endif
#else
  #define THUMBYONE_PANEL_COL_OFFSET 0
  #define THUMBYONE_PANEL_ROW_OFFSET 0
  #ifndef THUMBYONE_PANEL_MADCTL
  #define THUMBYONE_PANEL_MADCTL 0x00
  #endif
  #ifndef THUMBYONE_PANEL_INVERT
  #define THUMBYONE_PANEL_INVERT 0
  #endif
#endif

/* Window bounds for a full-screen 128x128 update. Written as explicit
 * macros rather than derived from each driver's own LCD_W/LCD_H, because
 * those are spelled differently across the eight copies. */
#define THUMBYONE_PANEL_X0 (THUMBYONE_PANEL_COL_OFFSET)
#define THUMBYONE_PANEL_X1 (THUMBYONE_PANEL_COL_OFFSET + 127)
#define THUMBYONE_PANEL_Y0 (THUMBYONE_PANEL_ROW_OFFSET)
#define THUMBYONE_PANEL_Y1 (THUMBYONE_PANEL_ROW_OFFSET + 127)

/* Safe SPI clock for the panel. The stock panel is driven at 80 MHz over
 * the Thumby's own short flex. A module wired with jumper leads will not
 * hold that; ST7735S is rated far lower, so default to 32 MHz. A full
 * 128x128x16bpp frame is 32 KB, so this costs ~8 ms per frame instead of
 * ~3 ms — still comfortably inside a 30 or 60 fps budget. */
#if THUMBYONE_PANEL_ST7735S
  #ifndef THUMBYONE_PANEL_SPI_HZ
  #define THUMBYONE_PANEL_SPI_HZ (32 * 1000 * 1000)
  #endif
#endif

/* Command sink: every driver has a static function with exactly this
 * signature (`lcd_cmd`, or `gc9107_write_cmd` in the engine's copy) that
 * pushes one command byte plus an optional payload. */
typedef void (*thumbyone_panel_cmd_fn)(uint8_t cmd, const uint8_t *data, size_t len);

#if THUMBYONE_PANEL_ST7735S
/*
 * ST7735S init. Called after the caller has done its hardware reset pulse
 * and SWRESET, and replaces the GC9107 register block from the
 * inter-register enable (0xFE/0xEF) through DISPON.
 *
 * These frame-rate, power and gamma values are the widely used Adafruit
 * ST7735R/S set for 1.44" 128x128 panels, not values from any specific
 * vendor's datasheet. They bring the panel up correctly; if the module
 * ships with its own reference init, prefer its gamma tables (0xE0/0xE1).
 */
static inline void thumbyone_panel_init_seq(thumbyone_panel_cmd_fn c) {
    c(0x11, NULL, 0);                                    /* SLPOUT */
    busy_wait_ms(120);

    /* Frame rate control: normal / idle / partial-full */
    c(0xB1, (const uint8_t[]){0x01, 0x2C, 0x2D}, 3);
    c(0xB2, (const uint8_t[]){0x01, 0x2C, 0x2D}, 3);
    c(0xB3, (const uint8_t[]){0x01, 0x2C, 0x2D,
                              0x01, 0x2C, 0x2D}, 6);

    c(0xB4, (const uint8_t[]){0x07}, 1);                 /* INVCTR */

    /* Power control */
    c(0xC0, (const uint8_t[]){0xA2, 0x02, 0x84}, 3);     /* PWCTR1 */
    c(0xC1, (const uint8_t[]){0xC5}, 1);                 /* PWCTR2 */
    c(0xC2, (const uint8_t[]){0x0A, 0x00}, 2);           /* PWCTR3 */
    c(0xC3, (const uint8_t[]){0x8A, 0x2A}, 2);           /* PWCTR4 */
    c(0xC4, (const uint8_t[]){0x8A, 0xEE}, 2);           /* PWCTR5 */
    c(0xC5, (const uint8_t[]){0x0E}, 1);                 /* VMCTR1 */

    /* Inversion off (or on, for a normally-inverted panel) */
    c(THUMBYONE_PANEL_INVERT ? 0x21 : 0x20, NULL, 0);

    c(0x3A, (const uint8_t[]){0x05}, 1);                 /* COLMOD 16bpp */
    c(0x36, (const uint8_t[]){THUMBYONE_PANEL_MADCTL}, 1);

    /* Gamma */
    c(0xE0, (const uint8_t[]){
        0x02, 0x1C, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2D,
        0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10
    }, 16);
    c(0xE1, (const uint8_t[]){
        0x03, 0x1D, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D,
        0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10
    }, 16);

    c(0x13, NULL, 0);                                    /* NORON */
    busy_wait_ms(10);
    c(0x29, NULL, 0);                                    /* DISPON */
    busy_wait_ms(100);
}
#endif  /* THUMBYONE_PANEL_ST7735S */

/* ---- Runtime detection: stock GC9107 vs the newer ST7735 panel ----------
 *
 * Newer Thumby Color units ship with an ST7735 panel instead of the
 * GC9107. One firmware drives both: at init, each driver reads the
 * controller's ID registers and picks the matching init sequence and
 * window. Mirrors TinyCircuits' own engine change (Tiny-Game-Engine
 * 64b5f0d "Add support for ST7735 display"): read RDID2 (0xDB) and RDID3
 * (0xDC) by bit-banging the 3-wire SPI line; 0x91 / 0x07 is a GC9107,
 * anything else is treated as the ST7735.
 *
 * The forced THUMBYONE_PANEL=ST7735S build (community 1.44" module) skips
 * detection entirely and keeps its compile-time path above.
 *
 * The result is kept in one weak global so every driver copy linked into
 * the same image (the MPY slot has both the C picker and the engine) sees
 * the same answer. Slots switch by reboot, so each boot re-detects. */
#define THUMBYONE_PANEL_KIND_UNKNOWN 0xFF
#define THUMBYONE_PANEL_KIND_GC9107  0
#define THUMBYONE_PANEL_KIND_ST7735  1

__attribute__((weak)) uint8_t thumbyone_panel_kind = THUMBYONE_PANEL_KIND_UNKNOWN;

#include "hardware/gpio.h"

/* Bit-bang helpers. Upstream toggles with no delay on writes and 1 ms per
 * bit on reads; a short settle is added to writes here because ThumbyOne
 * slots run the core much faster than the stock engine at this point. */
static inline void thumbyone_panel__bb_write(uint sck, uint sda, uint8_t v) {
    gpio_init(sda);
    gpio_set_dir(sda, GPIO_OUT);
    for (int i = 7; i >= 0; i--) {
        gpio_put(sck, 0);
        gpio_put(sda, (v >> i) & 1);
        busy_wait_us(1);
        gpio_put(sck, 1);
        busy_wait_us(1);
    }
}

static inline uint8_t thumbyone_panel__bb_read(uint sck, uint sda) {
    gpio_init(sda);
    gpio_set_dir(sda, GPIO_IN);
    uint8_t v = 0;
    for (int i = 7; i >= 0; i--) {
        gpio_put(sck, 0);
        busy_wait_us(1000);
        gpio_put(sck, 1);
        if (gpio_get(sda)) v |= (uint8_t)(1u << i);
    }
    return v;
}

static inline uint8_t thumbyone_panel__read_reg(uint sck, uint sda, uint cs,
                                                uint dc, uint8_t reg) {
    gpio_put(cs, 0);
    gpio_put(dc, 0);                 /* command phase */
    thumbyone_panel__bb_write(sck, sda, reg);
    gpio_put(dc, 1);                 /* data / read phase */
    uint8_t v = thumbyone_panel__bb_read(sck, sda);
    gpio_put(cs, 1);
    busy_wait_us(20 * 1000);
    return v;
}

/* Identify the panel. Call after the driver's hardware reset pulse (panel
 * awake and idle), with CS and DC already set up as GPIO outputs. SCK and
 * SDA are borrowed as plain GPIO for the read and handed back to SPI0
 * afterwards, so the driver's SPI setup can come before or after. */
__attribute__((noinline, unused))
static uint8_t thumbyone_panel_detect(uint sck, uint sda, uint cs, uint dc) {
#if THUMBYONE_PANEL_ST7735S
    (void)sck; (void)sda; (void)cs; (void)dc;
    return THUMBYONE_PANEL_KIND_ST7735;   /* unused on the forced path */
#else
    gpio_put(cs, 1);
    gpio_init(sck);
    gpio_set_dir(sck, GPIO_OUT);
    gpio_put(sck, 0);

    uint8_t id2 = thumbyone_panel__read_reg(sck, sda, cs, dc, 0xDB);
    uint8_t id3 = thumbyone_panel__read_reg(sck, sda, cs, dc, 0xDC);

    gpio_set_function(sck, GPIO_FUNC_SPI);
    gpio_set_function(sda, GPIO_FUNC_SPI);

    thumbyone_panel_kind = (id2 == 0x91 && id3 == 0x07)
                         ? THUMBYONE_PANEL_KIND_GC9107
                         : THUMBYONE_PANEL_KIND_ST7735;
    return thumbyone_panel_kind;
#endif
}

/* True when the runtime-detected panel is the ST7735. Unknown (no driver
 * in this image has run init yet) is treated as the stock GC9107. */
static inline int thumbyone_panel_is_st7735(void) {
#if THUMBYONE_PANEL_ST7735S
    return 0;   /* forced build uses its own compile-time path */
#else
    return thumbyone_panel_kind == THUMBYONE_PANEL_KIND_ST7735;
#endif
}

/* ST7735 init, register-for-register from the upstream engine commit.
 * Called after the hardware reset (and SWRESET, where a driver sends it);
 * replaces the GC9107 block from 0xFE/0xEF through DISPON.
 *
 * Kept as one byte table walked by a non-inlined loop rather than a call
 * per register: every slot carries a copy, and some (ThumbyCraft) sit
 * within a few hundred bytes of their flash partition's end.
 * Table format: cmd, n, n data bytes; n == 0xFF means "no data, then wait
 * 120 ms" (SLPOUT). Ends at cmd 0x00. */
__attribute__((unused))
static const uint8_t thumbyone_panel__st7735_seq[] = {
    0x11, 0xFF,                                               /* SLPOUT */
    0xB1, 3, 0x05, 0x3C, 0x3C,                                /* FRMCTR1 */
    0xB2, 3, 0x05, 0x3C, 0x3C,                                /* FRMCTR2 */
    0xB3, 6, 0x05, 0x3C, 0x3C, 0x05, 0x3C, 0x3C,              /* FRMCTR3 */
    0xB4, 1, 0x03,                                            /* dot inversion */
    0xC0, 3, 0xA4, 0x04, 0x84,                                /* PWCTR1 */
    0xC1, 1, 0xC8,                                            /* PWCTR2 */
    0xC2, 2, 0x0D, 0x00,                                      /* PWCTR3 */
    0xC3, 2, 0x8D, 0x2A,                                      /* PWCTR4 */
    0xC4, 2, 0x8D, 0xEE,                                      /* PWCTR5 */
    0xC5, 1, 0x1D,                                            /* VMCTR1 */
    0xE0, 16, 0x0C, 0x0A, 0x06, 0x00, 0x1A, 0x11, 0x0B, 0x0A, /* gamma + */
              0x0B, 0x0C, 0x19, 0x33, 0x00, 0x06, 0x02, 0x10,
    0xE1, 16, 0x0D, 0x0F, 0x03, 0x00, 0x11, 0x0A, 0x06, 0x08, /* gamma - */
              0x09, 0x0D, 0x1C, 0x3A, 0x00, 0x09, 0x07, 0x10,
    0x35, 1, 0x00,                                            /* TE line on */
    0x3A, 1, 0x05,                                            /* 16bpp */
    0x21, 0,                                                  /* INVON */
    0x29, 0,                                                  /* DISPON */
    0x00
};

__attribute__((noinline, unused))
static void thumbyone_panel_st7735_init(thumbyone_panel_cmd_fn c) {
    const uint8_t *p = thumbyone_panel__st7735_seq;
    while (p[0]) {
        uint8_t cmd = p[0], n = p[1];
        if (n == 0xFF) {
            c(cmd, NULL, 0);
            busy_wait_us(120 * 1000);
            p += 2;
        } else {
            c(cmd, n ? &p[2] : NULL, n);
            p += 2 + n;
        }
    }
}

/* Full-screen window for the ST7735: the 128x128 glass sits at column 2,
 * row 3 of the controller RAM, and MADCTL 0xC8 (MY|MX|BGR) gives the same
 * orientation and colour order as the GC9107 at 0x00. Caller sends RAMWR. */
static inline void thumbyone_panel_st7735_window(thumbyone_panel_cmd_fn c) {
    c(0x36, (const uint8_t[]){0xC8}, 1);
    c(0x2a, (const uint8_t[]){0x00, 2, 0x00, 2 + 127}, 4);
    c(0x2b, (const uint8_t[]){0x00, 3, 0x00, 3 + 127}, 4);
}

#endif  /* THUMBYONE_PANEL_H */
