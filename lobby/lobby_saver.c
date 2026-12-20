/*
 * ThumbyOne lobby — screensaver. See lobby_saver.h.
 *
 * Draw model: every SAVER_STEP_MS the clock moves one pixel
 * diagonally and bounces off the screen edges, picking the next
 * colour from a small palette on each bounce. Everything else is
 * black, so no pixel shows the same lit content for more than a few
 * frames. The whole frame is rebuilt and presented each step
 * (~32 KB over SPI, a few ms) — cheap enough at this rate and it
 * keeps the code trivial.
 */
#include "lobby_saver.h"

#include <stdio.h>
#include <time.h>

#include "pico/stdlib.h"

#include "font.h"
#include "lcd_gc9107.h"
#include "thumbyone_rtc.h"

#define SAVER_W        128
#define SAVER_H        128
#define SAVER_STEP_MS   50      /* 20 px/s drift */
#define SAVER_RTC_MS  1000      /* clock re-read period */
#define SAVER_SCALE      3      /* clock glyph scale (3x5 font → 9x15) */
#define SAVER_TAG_GAP    3      /* gap between clock and "USB" tag */
/* "USB" label + 5x5 square, laid out like the home header's USB
 * indicator (lobby_main USB_LABEL_X / USB_LED_*): square 16 px right
 * of the label start and 1 px lower. */
#define SAVER_LED_DX    16
#define SAVER_LED_DY     1
#define SAVER_LED_S      5

#define COL_BLACK      0x0000
#define COL_CLOCK_DIM  0x8410   /* "--:--" when the RTC isn't set */
#define COL_USB_ON     0x001F   /* matches lobby_main COL_USB_ON */
#define COL_USB_BUSY   0xF800   /* matches lobby_main COL_USB_BUSY */

static const uint16_t k_palette[] = {
    0x07FF,  /* cyan (lobby accent) */
    0xFFE0,  /* yellow */
    0xF81F,  /* magenta */
    0x07E0,  /* green */
    0xFD20,  /* orange */
    0xDEFB,  /* soft white */
};
#define PALETTE_N ((int)(sizeof(k_palette) / sizeof(k_palette[0])))

/* Draw `text` at `scale`x into a black area of `fb`: render it at 1x
 * at (x, y), then expand it in place. Walking the source pixels from
 * the bottom-right corner backwards means each scaled block only
 * lands on source pixels that have already been read, so no scratch
 * buffer is needed. The caller keeps the scaled box on screen. */
static void draw_text_scaled(uint16_t *fb, const char *text,
                             int x, int y, int scale, uint16_t col) {
    nes_font_draw(fb, text, x, y, col);
    int w = nes_font_width(text);
    for (int sy = NES_FONT_CELL_H - 1; sy >= 0; --sy) {
        for (int sx = w - 1; sx >= 0; --sx) {
            uint16_t c = fb[(y + sy) * SAVER_W + x + sx];
            for (int j = 0; j < scale; ++j)
                for (int i = 0; i < scale; ++i)
                    fb[(y + sy * scale + j) * SAVER_W + x + sx * scale + i] = c;
        }
    }
}

static void read_clock(char *buf, size_t n, bool *valid) {
    struct tm rtc;
    if (thumbyone_rtc_is_compromised() || thumbyone_rtc_get(&rtc) != 0) {
        snprintf(buf, n, "--:--");
        *valid = false;
    } else {
        snprintf(buf, n, "%02d:%02d", rtc.tm_hour, rtc.tm_min);
        *valid = true;
    }
}

void lobby_saver_run(uint16_t *fb, const lobby_saver_hooks_t *h) {
    /* Buttons already down when we start (e.g. a stuck or resting
     * key) don't count as a wake press; only a change does. */
    const uint32_t held_at_entry = h->buttons();

    char clock[8];
    bool clock_ok;
    read_clock(clock, sizeof(clock), &clock_ok);

    /* Bounding box of the drifting object: the scaled clock plus a
     * reserved line for the "USB" tag, so the box doesn't change
     * size when the tag appears / disappears. */
    const int clock_w = nes_font_width(clock) * SAVER_SCALE;
    const int clock_h = NES_FONT_CELL_H * SAVER_SCALE;
    const int tag_w   = SAVER_LED_DX + SAVER_LED_S;
    const int obj_w   = clock_w > tag_w ? clock_w : tag_w;
    const int obj_h   = clock_h + SAVER_TAG_GAP + NES_FONT_CELL_H;
    const int max_x   = SAVER_W - obj_w;
    const int max_y   = SAVER_H - obj_h;

    /* Start somewhere different each time so repeated saver runs
     * don't trace an identical path. */
    uint32_t seed = (uint32_t)time_us_64();
    int x  = (int)(seed % (uint32_t)(max_x + 1));
    int y  = (int)((seed >> 8) % (uint32_t)(max_y + 1));
    int dx = (seed & 0x10000) ? 1 : -1;
    int dy = (seed & 0x20000) ? 1 : -1;
    int colour = (int)((seed >> 4) % PALETTE_N);

    absolute_time_t next_step = get_absolute_time();
    absolute_time_t next_rtc  = make_timeout_time_ms(SAVER_RTC_MS);

    for (;;) {
        h->service();

        if (h->buttons() & ~held_at_entry) break;

        if (absolute_time_diff_us(get_absolute_time(), next_rtc) <= 0) {
            read_clock(clock, sizeof(clock), &clock_ok);
            next_rtc = make_timeout_time_ms(SAVER_RTC_MS);
        }

        if (absolute_time_diff_us(get_absolute_time(), next_step) <= 0) {
            next_step = make_timeout_time_ms(SAVER_STEP_MS);

            for (int i = 0; i < SAVER_W * SAVER_H; ++i) fb[i] = COL_BLACK;

            uint16_t col = clock_ok ? k_palette[colour] : COL_CLOCK_DIM;
            draw_text_scaled(fb, clock, x + (obj_w - clock_w) / 2, y,
                             SAVER_SCALE, col);

            lobby_saver_usb_t usb = h->usb_state();
            if (usb != LOBBY_SAVER_USB_NONE) {
                uint16_t tc = (usb == LOBBY_SAVER_USB_ACTIVE)
                            ? COL_USB_BUSY : COL_USB_ON;
                int tx = x + (obj_w - tag_w) / 2;
                int ty = y + clock_h + SAVER_TAG_GAP;
                nes_font_draw(fb, "USB", tx, ty, tc);
                for (int j = 0; j < SAVER_LED_S; ++j)
                    for (int i = 0; i < SAVER_LED_S; ++i)
                        fb[(ty + SAVER_LED_DY + j) * SAVER_W
                           + tx + SAVER_LED_DX + i] = tc;
            }

            nes_lcd_present(fb);
            nes_lcd_wait_idle();

            /* Advance and bounce. */
            bool bounced = false;
            x += dx; y += dy;
            if (x <= 0)     { x = 0;     dx = 1;  bounced = true; }
            if (x >= max_x) { x = max_x; dx = -1; bounced = true; }
            if (y <= 0)     { y = 0;     dy = 1;  bounced = true; }
            if (y >= max_y) { y = max_y; dy = -1; bounced = true; }
            if (bounced) colour = (colour + 1) % PALETTE_N;
        }

        sleep_ms(5);
    }

    /* Swallow the wake press: wait until every button pressed since
     * entry has been released, so it can't move the cursor or
     * launch a slot. Keep USB serviced meanwhile. */
    while (h->buttons() & ~held_at_entry) {
        h->service();
        sleep_ms(5);
    }
}
