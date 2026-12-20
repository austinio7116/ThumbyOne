/*
 * ThumbyOne lobby — system selector.
 *
 * For now this is a minimal version that only knows about the
 * NES slot (step C1: prove that a real subproject firmware can
 * be chained to). A full-featured system selector — the one
 * PLAN.md describes — comes later in step B.
 *
 * BOOT FLOW
 *   main() first line: thumbyone_handoff_consume_if_present.
 *   If a scratch handoff is waiting, the library chains into the
 *   target slot from a pristine chip state and never returns.
 *   Otherwise main() proceeds with normal lobby init (LCD, UI).
 */

#include "pico/stdlib.h"
#include "hardware/gpio.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "hardware/pwm.h"
#include <stdio.h>
#include <string.h>

#include "thumbyone_handoff.h"
#include "slot_layout.h"
#include "ff.h"
#include "thumbyone_fs.h"
#include "thumbyone_settings.h"
#include "thumbyone_backlight.h"
#include "thumbyone_rtc.h"
#include <time.h>

#include "lcd_gc9107.h"
#include "font.h"
#include "lobby_usb.h"
#include "lobby_icons.h"
#include "lobby_defrag.h"
#include "lobby_saver.h"
#include "pico/time.h"
#include "hardware/adc.h"
#include "thumbyone_disk.h"
#include "ff.h"

#define PIN_BL        7
#define PIN_BTN_LEFT  0
#define PIN_BTN_UP    1
#define PIN_BTN_RIGHT 2
#define PIN_BTN_DOWN  3
#define PIN_BTN_LB    6
#define PIN_BTN_A    21
#define PIN_BTN_RB   22
#define PIN_BTN_B    25
#define PIN_BTN_MENU 26

#define COL_BG     0x0000
#define COL_TEXT   0xFFFF
#define COL_TITLE  0x07FF
#define COL_ACTION 0xF81F

static uint16_t g_fb[128 * 128] __attribute__((aligned(4)));

/* 4 KiB aligned workarea — used by rom_load_partition_table
 * and rom_chain_image inside the handoff library. Reused as the
 * f_mkfs working buffer (needs at least FF_MAX_SS bytes). */
static __attribute__((aligned(4))) uint8_t g_workarea[4 * 1024];

/* Shared-FAT mount. Lives for the lifetime of the lobby process. */
static FATFS g_fs;

static bool btn_a_pressed(void)    { return !gpio_get(PIN_BTN_A); }
static bool btn_b_pressed(void)    { return !gpio_get(PIN_BTN_B); }
static bool btn_lb_pressed(void)   { return !gpio_get(PIN_BTN_LB); }
static bool btn_rb_pressed(void)   { return !gpio_get(PIN_BTN_RB); }
static bool btn_menu_pressed(void) { return !gpio_get(PIN_BTN_MENU); }
static bool btn_up_pressed(void)    { return !gpio_get(PIN_BTN_UP); }
static bool btn_down_pressed(void)  { return !gpio_get(PIN_BTN_DOWN); }
static bool btn_left_pressed(void)  { return !gpio_get(PIN_BTN_LEFT); }
static bool btn_right_pressed(void) { return !gpio_get(PIN_BTN_RIGHT); }

/* --- shared-FAT erase (LB+RB held at boot) -------------------------- */
/*
 * Clean recovery path. When NES/P8/MPY disagree about FAT layout on
 * the shared region at 0x660000..0x1000000, or when a filesystem gets
 * wedged such that a slot hangs reading it, the user holds LB+RB at
 * boot. We wipe the whole 9.6 MB region in chunks, drawing a progress
 * bar so it's clear the device isn't just hung, then reboot back to
 * the lobby home screen. Whichever slot boots first after that will
 * mkfs a fresh FS in its own format.
 *
 * Erasing is destructive — roms/carts/games are lost. The prompt
 * explicitly says so, and we require both buttons to STAY held for
 * the entire confirmation window so a single-button stuck-in-pocket
 * start doesn't wipe the device.
 */
static void draw_progress(const char *title, int done, int total) {
    for (int i = 0; i < 128 * 128; ++i) g_fb[i] = COL_BG;
    int w = nes_font_width_2x("THUMBY");
    nes_font_draw_2x(g_fb, "THUMBY", (128 - w) / 2, 8, COL_TITLE);
    w = nes_font_width_2x("ONE");
    nes_font_draw_2x(g_fb, "ONE", (128 - w) / 2, 22, COL_TITLE);
    nes_font_draw(g_fb, title, 2, 50, COL_ACTION);

    const int bx = 6, by = 70, bw = 116, bh = 10;
    for (int x = bx; x < bx + bw; ++x) {
        g_fb[by * 128 + x]           = COL_TEXT;
        g_fb[(by + bh) * 128 + x]    = COL_TEXT;
    }
    for (int y = by; y <= by + bh; ++y) {
        g_fb[y * 128 + bx]           = COL_TEXT;
        g_fb[y * 128 + bx + bw - 1]  = COL_TEXT;
    }
    int fill = (total > 0) ? ((bw - 2) * done) / total : 0;
    for (int y = by + 2; y < by + bh - 1; ++y)
        for (int x = bx + 1; x < bx + 1 + fill; ++x)
            g_fb[y * 128 + x] = COL_ACTION;

    char msg[32];
    int pct = (total > 0) ? (100 * done) / total : 0;
    snprintf(msg, sizeof(msg), "%d%%", pct);
    nes_font_draw(g_fb, msg, (128 - nes_font_width(msg)) / 2, 88, COL_TEXT);

    nes_font_draw(g_fb, "do not power off",  10, 110, COL_TEXT);
    nes_lcd_present(g_fb);
    nes_lcd_wait_idle();
}

static void draw_text_splash(const char *title_top, const char *title_bot,
                             const char *line1, const char *line2,
                             uint16_t title_col) {
    for (int i = 0; i < 128 * 128; ++i) g_fb[i] = COL_BG;
    if (title_top) {
        int w = nes_font_width_2x(title_top);
        nes_font_draw_2x(g_fb, title_top, (128 - w) / 2, 8, title_col);
    }
    if (title_bot) {
        int w = nes_font_width_2x(title_bot);
        nes_font_draw_2x(g_fb, title_bot, (128 - w) / 2, 22, title_col);
    }
    if (line1) nes_font_draw(g_fb, line1, (128 - nes_font_width(line1)) / 2, 60, COL_TEXT);
    if (line2) nes_font_draw(g_fb, line2, (128 - nes_font_width(line2)) / 2, 72, COL_TEXT);
    nes_lcd_present(g_fb);
    nes_lcd_wait_idle();
}

static void erase_shared_fat(void) {
    const uint32_t off   = THUMBYONE_FAT_OFFSET;
    const uint32_t size  = THUMBYONE_FAT_SIZE;
    /* Erase in 64 KB chunks so we can update the progress bar and
     * never spend >~1 s with interrupts off per call. The SDK's
     * flash_range_erase is itself chunked internally, but it
     * disables interrupts around the entire range and we don't
     * want a single interrupts-off window of ~2 minutes. */
    const uint32_t CHUNK = 64u * 1024u;
    uint32_t done = 0;
    draw_progress("erasing shared FAT", 0, (int)size);
    while (done < size) {
        uint32_t n = (size - done > CHUNK) ? CHUNK : (size - done);
        uint32_t ints = save_and_disable_interrupts();
        flash_range_erase(off + done, n);
        restore_interrupts(ints);
        done += n;
        draw_progress("erasing shared FAT", (int)done, (int)size);
    }

    /* Format the now-virgin region with the canonical shape so the
     * next slot launch finds a ready FAT. Reuses the lobby's boot
     * auto-format helper. */
    draw_text_splash("THUMBY", "ONE", "formatting", "shared FAT...", COL_TITLE);
    FRESULT r = thumbyone_fs_format(&g_fs, g_workarea, sizeof(g_workarea));
    if (r != FR_OK) {
        /* Formatting failed after a successful erase. Hard to
         * recover without user intervention — flash an error splash
         * and reboot; the auto-format path on the next boot will
         * try again. */
        draw_text_splash("WIPE", "FAIL", "format error", "rebooting...", COL_ACTION);
        sleep_ms(1500);
        watchdog_reboot(0, 0, 0);
        while (1) tight_loop_contents();
    }

    /* Success splash, then reboot so every peripheral state is
     * fresh for the lobby home screen. */
    draw_text_splash("DONE", NULL, "rebooting...", NULL, COL_ACTION);
    sleep_ms(800);
    watchdog_reboot(0, 0, 0);
    while (1) tight_loop_contents();
}

/* Confirm the chord: both buttons must be held together for ~1 s
 * after the initial detection. Draws a countdown so the user sees
 * what's about to happen. Aborts (returns false) if either is
 * released at any point. */
static bool confirm_erase_chord(void) {
    const int HOLD_MS   = 1200;
    const int STEP_MS   = 50;
    const int STEPS     = HOLD_MS / STEP_MS;
    for (int i = 0; i < STEPS; ++i) {
        if (!btn_lb_pressed() || !btn_rb_pressed()) return false;
        for (int k = 0; k < 128 * 128; ++k) g_fb[k] = COL_BG;
        int w = nes_font_width_2x("WIPE");
        nes_font_draw_2x(g_fb, "WIPE",  (128 - w) / 2, 8, COL_ACTION);
        w = nes_font_width_2x("FAT?");
        nes_font_draw_2x(g_fb, "FAT?",  (128 - w) / 2, 22, COL_ACTION);
        nes_font_draw(g_fb, "erases roms,",    14, 48, COL_TEXT);
        nes_font_draw(g_fb, "carts, games.",   10, 58, COL_TEXT);
        nes_font_draw(g_fb, "keep holding",    14, 78, COL_TEXT);
        nes_font_draw(g_fb, "LB + RB...",      22, 88, COL_TEXT);
        /* Countdown bar */
        int bw = ((128 - 20) * i) / STEPS;
        for (int y = 104; y < 110; ++y)
            for (int x = 10; x < 10 + bw; ++x)
                g_fb[y * 128 + x] = COL_ACTION;
        nes_lcd_present(g_fb);
        nes_lcd_wait_idle();
        sleep_ms(STEP_MS);
    }
    return btn_lb_pressed() && btn_rb_pressed();
}

static void show_defrag_result(int rc) {
    for (int k = 0; k < 128 * 128; ++k) g_fb[k] = COL_BG;
    const char *top = (rc < 0) ? "DEFRAG" : "DEFRAG";
    const char *bot = (rc < 0) ? "FAIL"   : "DONE";
    uint16_t col    = (rc < 0) ? COL_ACTION : COL_TITLE;
    int w = nes_font_width_2x(top);
    nes_font_draw_2x(g_fb, top, (128 - w) / 2, 8, col);
    w = nes_font_width_2x(bot);
    nes_font_draw_2x(g_fb, bot, (128 - w) / 2, 22, col);

    char line[24];
    if (rc < 0) {
        int last_err = lobby_defrag_last_error();
        snprintf(line, sizeof(line), "rc=%d err=%d", rc, last_err);
    } else {
        snprintf(line, sizeof(line), "%d clusters", rc);
    }
    nes_font_draw(g_fb, line, (128 - nes_font_width(line)) / 2, 60, COL_TEXT);
    nes_font_draw(g_fb, "moved", (128 - nes_font_width("moved")) / 2, 70, COL_TEXT);

    nes_font_draw(g_fb, "press any button",  6, 100, COL_TEXT);
    nes_font_draw(g_fb, "to return", 24, 110, COL_TEXT);
    nes_lcd_present(g_fb);
    nes_lcd_wait_idle();

    /* Wait until all input is released, then for any new press. */
    while (btn_a_pressed() || btn_b_pressed() || btn_menu_pressed() ||
           btn_lb_pressed() || btn_rb_pressed() ||
           btn_up_pressed() || btn_down_pressed() ||
           btn_left_pressed() || btn_right_pressed()) {
        lobby_usb_task();
        sleep_ms(10);
    }
    while (!(btn_a_pressed() || btn_b_pressed() || btn_menu_pressed() ||
             btn_lb_pressed() || btn_rb_pressed() ||
             btn_up_pressed() || btn_down_pressed() ||
             btn_left_pressed() || btn_right_pressed())) {
        lobby_usb_task();
        sleep_ms(10);
    }
    /* Drain the press so the home loop doesn't immediately re-act. */
    while (btn_a_pressed() || btn_b_pressed() || btn_menu_pressed() ||
           btn_lb_pressed() || btn_rb_pressed() ||
           btn_up_pressed() || btn_down_pressed() ||
           btn_left_pressed() || btn_right_pressed()) {
        lobby_usb_task();
        sleep_ms(10);
    }
}


/* On-screen USB dot colours — matched to the physical LED primaries
 * that actually work on the hardware: idle=green, mounted=blue,
 * transferring=red. Using the same hues on screen + LED means the
 * tiny dot and the physical LED always tell the same story. */
#define COL_USB_OFF  0x07E0  /* green — idle */
#define COL_USB_ON   0x001F  /* blue  — host mounted */
#define COL_USB_BUSY 0xF800  /* red   — transferring */

/* --- physical RGB LED --------------------------------------------- *
 * The Thumby Color's status LED is a common-anode RGB tri-LED driven
 * from GPIOs 10/11/12. Pin map + PWM wrap match the engine's
 * engine_io_rp3.c so the lobby's LED behaviour feels the same as a
 * game's engine_io.indicator(color) call.
 *
 * Common-anode: a PWM level of 0 is fully on, 2047 is fully off. */
#define PIN_LED_G   10   /* PWM5 A */
#define PIN_LED_R   11   /* PWM5 B */
#define PIN_LED_B   12   /* PWM6 A */
#define LED_PWM_WRAP 2048

/* LED brightness curve: slider 0..255 linearly interpolates the
 * peak on-time between LED_MIN_DUTY and LED_MAX_DUTY. Channel
 * intensity (0..255) then scales that peak. Keeps every slider
 * position distinct and visible — the earlier "slider × MAX_PCT
 * with floor" left mid-slider values dim and low-slider invisible.
 * Keep in sync with common/lib/thumbyone_led.c and engine_io_rp3.c. */
#define LED_MIN_DUTY    400    /* slider=0,   channel=255  → ~19.5 % */
#define LED_MAX_DUTY   1638    /* slider=255, channel=255  → ~80 %   */

static inline uint16_t led_channel_offtime(int channel, uint8_t slider) {
    if (channel <= 0) return LED_PWM_WRAP;   /* fully off */
    uint32_t peak_on = LED_MIN_DUTY
                    + ((uint32_t)(LED_MAX_DUTY - LED_MIN_DUTY) * slider) / 255u;
    uint32_t on_time = (peak_on * (uint32_t)channel) / 255u;
    if (on_time > LED_PWM_WRAP) on_time = LED_PWM_WRAP;
    return (uint16_t)(LED_PWM_WRAP - on_time);
}

/* Set the LED to a normalised RGB triple (each 0..255). Each
 * channel is scaled by the LIVE system-wide brightness slider AND
 * clamped to LED_MAX_ON_PCT, so a low-brightness session dims the
 * LED to match the screen instead of leaving it on full blast.
 * Reads the live value from the backlight module (not from flash)
 * so menu-slider drags update the LED in real time, before the
 * user commits the change on menu close. */
static void led_set_rgb(int r, int g, int b) {
    uint8_t slider = 255;
#if PICO_ON_DEVICE
    slider = thumbyone_backlight_get();
#endif
    pwm_set_gpio_level(PIN_LED_R, led_channel_offtime(r, slider));
    pwm_set_gpio_level(PIN_LED_G, led_channel_offtime(g, slider));
    pwm_set_gpio_level(PIN_LED_B, led_channel_offtime(b, slider));
}

static void led_set_off(void)    { led_set_rgb(0, 0, 0); }
/* Pin-mapping confirmed on-hardware: GPIO 10 = green, 12 = blue,
 * 11 = red. Pure-primary drive works fine per channel; the previous
 * 'white' + 'cyan' + 'amber' mixes failed because the green die on
 * this LED is much dimmer than R/B at equal PWM drive — mixes with
 * moderate green never showed any green contribution.
 *
 * Instead of chasing a perceptual-white mix, commit to pure-primary
 * signalling: each USB state is a single dominant colour, matching
 * the on-screen USB dot. Reads immediately, works around the dim
 * green channel, and keeps LED + screen tied together. */
static void led_set_white(void)  { led_set_rgb(0, 255, 0); }   /* idle — green */
static void led_set_green(void)  { led_set_rgb(0, 0, 255); }   /* mounted — blue */
static void led_set_yellow(void) { led_set_rgb(255, 0, 0); }   /* xfer — red */

/* Per-pin PWM init — matches the engine's engine_io_rp3_pwm_setup()
 * pattern exactly. Calling pwm_init once per pin (rather than once
 * per slice) seems to be what actually lands the PWM channel
 * configuration reliably on the RP2350 — my previous 'init each
 * slice once' version left slice 5 channel A (green) silent. */
static void led_pwm_setup_pin(uint gpio) {
    gpio_set_function(gpio, GPIO_FUNC_PWM);
    uint slice = pwm_gpio_to_slice_num(gpio);
    pwm_config cfg = pwm_get_default_config();
    pwm_config_set_clkdiv_int(&cfg, 1);
    pwm_config_set_wrap(&cfg, LED_PWM_WRAP);
    pwm_init(slice, &cfg, true);
    pwm_set_gpio_level(gpio, 0);   /* full on — matches engine default */
}

static void led_setup(void) {
    led_pwm_setup_pin(PIN_LED_R);
    led_pwm_setup_pin(PIN_LED_G);
    led_pwm_setup_pin(PIN_LED_B);
    led_set_white();
}

/* Top-right USB indicator. A single-character-width "USB" label
 * followed by a 5x5 filled square acting as an LED. State changes
 * re-draw just the strip rather than the whole home screen.
 *
 * Earlier this lived as a two-row text strip at y=108, but that
 * strip clipped the lower row of 48x48 tiles (tile bottoms sit at
 * y=116). Pulling the indicator up into the header row lets the
 * full tiles be visible. */
typedef enum {
    USB_ROW_NONE = 0,    /* unplugged */
    USB_ROW_READY,       /* host has mounted the drive */
    USB_ROW_ACTIVE,      /* transfer in the last ~400 ms */
} usb_row_state_t;

static usb_row_state_t g_usb_row_state = USB_ROW_NONE;

/* Header strip extent (y=0..10). draw_usb_row only repaints the
 * right-hand portion so the "ThumbyOne" title on the left doesn't
 * flicker on every USB state change. */
#define USB_LED_X   119   /* 5x5 dot at the far right */
#define USB_LED_Y   3
#define USB_LED_S   5
#define USB_LABEL_X 103   /* "USB" text just left of the LED */

/* Mirror a USB row state onto the front RGB LED. Split out of
 * draw_usb_row so the screensaver can keep the LED in step (and
 * re-apply it after a backlight change, which scales LED duty)
 * without touching the screen. */
static void __attribute__((noinline)) usb_row_apply_led(usb_row_state_t st) {
    /* led_set_yellow / _green / _white for transferring / mounted /
     * idle. The LED is never "off" during normal use, just not
     * signalling USB. */
    if (st == USB_ROW_ACTIVE)     led_set_yellow();
    else if (st == USB_ROW_READY) led_set_green();
    else                          led_set_white();
}

static void draw_usb_row(usb_row_state_t st) {
    /* Repaint only the right-hand header strip. Fill with the navy
     * bar colour (COL_BAR_BG, defined later in the file — use the
     * literal here so this function doesn't need the forward decl).
     * 0x0008 matches COL_BAR_BG — keep in sync if the palette
     * changes. */
    for (int y = 0; y < 10; ++y)
        for (int x = 100; x < 128; ++x)
            g_fb[y * 128 + x] = 0x0008;
    /* Preserve the cyan accent line at y=10. */

    uint16_t led_col;
    uint16_t lbl_col;
    switch (st) {
    case USB_ROW_ACTIVE:
        led_col = COL_USB_BUSY;
        lbl_col = COL_USB_BUSY;
        break;
    case USB_ROW_READY:
        led_col = COL_USB_ON;
        lbl_col = COL_USB_ON;
        break;
    case USB_ROW_NONE:
    default:
        led_col = COL_USB_OFF;
        lbl_col = COL_USB_OFF;
        break;
    }
    usb_row_apply_led(st);

    nes_font_draw(g_fb, "USB", USB_LABEL_X, 2, lbl_col);
    /* LED body. */
    for (int j = 0; j < USB_LED_S; ++j)
        for (int i = 0; i < USB_LED_S; ++i)
            g_fb[(USB_LED_Y + j) * 128 + (USB_LED_X + i)] = led_col;

    nes_lcd_present(g_fb);
    nes_lcd_wait_idle();
}

/* --- system selector grid ---------------------------------------- *
 *
 * 2x2 grid of 48x48 system icons centred horizontally. Grid area
 * runs y=12..116 (the last tile's bottom row). The top 10 px hold
 * the "ThumbyOne" title + USB indicator strip; the USB indicator
 * LED mirrors the on-screen dot to the device's physical RGB LED.
 * Tiles are at:
 *
 *    (12, 12)   (68, 12)   — NES, P8
 *    (12, 68)   (68, 68)   — DOOM, MPY
 *
 * Selected tile gets a 2 px yellow border. D-pad moves, A launches.
 */

/* Slot order in the grid must match the lobby_icons[] indexing
 * emitted by pack_icons.py (NES, P8, DOOM, MPY, then page-1 tiles
 * starting at index 4: SCUMM, CRAFT + 2 reserved). */
static const thumbyone_slot_t g_grid_slot_order[10] = {
    THUMBYONE_SLOT_NES,
    THUMBYONE_SLOT_P8,
    THUMBYONE_SLOT_DOOM,
    THUMBYONE_SLOT_MPY,
    /* Page 1: SCUMM, CRAFT, POOL (rogue partition), ELITE. */
    THUMBYONE_SLOT_SCUMM,
    THUMBYONE_SLOT_CRAFT,
    THUMBYONE_SLOT_ROGUE,
    THUMBYONE_SLOT_ELITE,
    /* Page 2: optional ThumbyRogue 9th slot + MOTE — a SEPARATE slot of its own
     * (not a replacement for CRAFT); its tile hands off to the Mote LOBBY partition.
     * Default build: CRAFT/ROGUE/ELITE OFF, MOTE ON, so only the MOTE tile shows. */
    THUMBYONE_SLOT_ROGUE9,
    THUMBYONE_SLOT_MOTE_LOBBY,
};

/* Per-slot "is this slot actually compiled into this build" flags,
 * fed from the top-level CMake. Disabled tiles are drawn greyed
 * out and skipped over during D-pad navigation. Defaults to 1 so
 * an in-tree experiment that doesn't pass the definitions still
 * behaves like the full build. */
#ifndef THUMBYONE_LOBBY_HAS_NES
#define THUMBYONE_LOBBY_HAS_NES 1
#endif
#ifndef THUMBYONE_LOBBY_HAS_P8
#define THUMBYONE_LOBBY_HAS_P8 1
#endif
#ifndef THUMBYONE_LOBBY_HAS_DOOM
#define THUMBYONE_LOBBY_HAS_DOOM 1
#endif
#ifndef THUMBYONE_LOBBY_HAS_MPY
#define THUMBYONE_LOBBY_HAS_MPY 1
#endif
#ifndef THUMBYONE_LOBBY_HAS_SCUMM
#define THUMBYONE_LOBBY_HAS_SCUMM 1
#endif
#ifndef THUMBYONE_LOBBY_HAS_MOTE
#define THUMBYONE_LOBBY_HAS_MOTE 1
#endif
#ifndef THUMBYONE_LOBBY_HAS_CRAFT
#define THUMBYONE_LOBBY_HAS_CRAFT 1
#endif
#ifndef THUMBYONE_LOBBY_HAS_ROGUE
#define THUMBYONE_LOBBY_HAS_ROGUE 1
#endif
#ifndef THUMBYONE_LOBBY_HAS_ELITE
#define THUMBYONE_LOBBY_HAS_ELITE 1
#endif
#ifndef THUMBYONE_LOBBY_HAS_ROGUE9
#define THUMBYONE_LOBBY_HAS_ROGUE9 0
#endif

/* Maximum addressable grid positions — kept at 8 (= 2 reservoir
 * pages of 4) so the static arrays sized from this stay
 * forward-compatible if future slots fill in the page-1 reserved
 * spots.  The *visible* page count is computed at boot from the
 * actual enabled-slot count below. */
#define LOBBY_TILES_PER_PAGE 4
#define LOBBY_TOTAL_SLOTS    10

static const bool g_grid_slot_present[LOBBY_TOTAL_SLOTS] = {
    THUMBYONE_LOBBY_HAS_NES,
    THUMBYONE_LOBBY_HAS_P8,
    THUMBYONE_LOBBY_HAS_DOOM,
    THUMBYONE_LOBBY_HAS_MPY,
    THUMBYONE_LOBBY_HAS_SCUMM,
    THUMBYONE_LOBBY_HAS_CRAFT,
    THUMBYONE_LOBBY_HAS_ROGUE,
    THUMBYONE_LOBBY_HAS_ELITE,
    THUMBYONE_LOBBY_HAS_ROGUE9,
    THUMBYONE_LOBBY_HAS_MOTE,
};

/* Compact-visible model: instead of leaving disabled-slot positions
 * as dim 1/4-brightness placeholders, we squeeze the enabled slots
 * into the lowest grid positions and skip the empty trailing slots
 * entirely.  Pages adapt to the actual count — a 1-slot build
 * (scumm-only preset) renders a single centred tile with no page
 * pip, a 4-slot build (no-doom) renders one full page with no pip,
 * a 5-slot build (default) keeps the original two-page carousel.
 *
 * g_visible[i] holds the *original* g_grid_slot_order index for
 * the i-th enabled slot, so icon / label lookups continue to use
 * the static per-slot arrays.  g_grid_cursor + g_grid_page index
 * into this compact list (page * LOBBY_TILES_PER_PAGE + cursor =
 * visible-slot index).  Built once at boot from
 * g_grid_slot_present[]; immutable thereafter. */
static int g_visible[LOBBY_TOTAL_SLOTS];
static int g_visible_count = 0;
static int g_visible_pages = 1;

static void rebuild_visible_list(void) {
    g_visible_count = 0;
    for (int i = 0; i < LOBBY_TOTAL_SLOTS; ++i) {
        if (g_grid_slot_present[i]) {
            g_visible[g_visible_count++] = i;
        }
    }
    g_visible_pages = (g_visible_count + LOBBY_TILES_PER_PAGE - 1)
                    / LOBBY_TILES_PER_PAGE;
    if (g_visible_pages < 1) g_visible_pages = 1;
}

/* Tile count on a given visible page (0..g_visible_pages-1).
 * Last page may be partially filled (1..LOBBY_TILES_PER_PAGE). */
static int tiles_on_page(int page) {
    int base = page * LOBBY_TILES_PER_PAGE;
    int remaining = g_visible_count - base;
    if (remaining < 0) return 0;
    return remaining > LOBBY_TILES_PER_PAGE ? LOBBY_TILES_PER_PAGE : remaining;
}

/* Translate visible (page, cursor) → original-slot index.
 * Returns -1 if the visible position is past g_visible_count. */
static int visible_to_orig(int page, int cursor) {
    int vis = page * LOBBY_TILES_PER_PAGE + cursor;
    if (vis < 0 || vis >= g_visible_count) return -1;
    return g_visible[vis];
}

#define GRID_TILE_SIZE  48
#define GRID_ORIGIN_X   13
#define GRID_ORIGIN_Y   13
#define GRID_GUTTER      6

/* Cursor / page index into the *compact* g_visible[] list.  Cursor
 * is 0..tiles_on_page(g_grid_page)-1 — for full pages the standard
 * 2x2 cursor model applies (0=TL, 1=TR, 2=BL, 3=BR), for partial
 * pages it linearly addresses the rendered tiles. */
static int g_grid_cursor = 0;
static int g_grid_page   = 0;

/* Combined slot index → ORIGINAL g_grid_slot_order[] position
 * (used for icon, label, slot-enum lookups).  Returns -1 if the
 * compact list is empty (no enabled slots — build essentially
 * broken, but we don't want to crash). */
static inline int grid_slot_idx(void) {
    return visible_to_orig(g_grid_page, g_grid_cursor);
}

/* Compute the tile origin (x, y) for the i-th tile on a page.
 * Always uses the fixed 2x2 anchor (TL, TR, BL, BR) so partial pages
 * keep their tiles at the same screen positions as full pages. The
 * user finds layout-shift between pages disorienting — keeping the
 * grid stable makes the carousel feel like turning pages of one
 * fixed contact sheet. */
static void grid_tile_origin(int i, int n_on_page, int *ox, int *oy) {
    (void)n_on_page;
    int col = i & 1;
    int row = i >> 1;
    *ox = GRID_ORIGIN_X + col * (GRID_TILE_SIZE + GRID_GUTTER);
    *oy = GRID_ORIGIN_Y + row * (GRID_TILE_SIZE + GRID_GUTTER);
}

/* Darken the 48x48 region at (x, y) in place by `shift` bits per
 * channel:
 *    shift=1 → 1/2 brightness (non-selected tiles dim back)
 *    shift=2 → 1/4 brightness (disabled slots — "present but
 *              unavailable" read, almost fully greyed)
 * The per-channel right-shift keeps hue stable — the icon still
 * reads as itself, just quieter. */
static void dim_tile(int x, int y, int shift) {
    for (int j = 0; j < GRID_TILE_SIZE; ++j) {
        int yy = y + j;
        if ((unsigned)yy >= 128) continue;
        for (int i = 0; i < GRID_TILE_SIZE; ++i) {
            int xx = x + i;
            if ((unsigned)xx >= 128) continue;
            uint16_t p = g_fb[yy * 128 + xx];
            uint32_t r = (p >> 11) & 0x1F;
            uint32_t g = (p >>  5) & 0x3F;
            uint32_t b = (p      ) & 0x1F;
            r >>= shift; g >>= shift; b >>= shift;
            g_fb[yy * 128 + xx] = (uint16_t)((r << 11) | (g << 5) | b);
        }
    }
}

/* System labels — shown at the bottom of the screen under the
 * selected tile. Order matches the grid layout + lobby_icons[] /
 * g_grid_slot_order[]. The NES tile's label picks up /MD under
 * WITH_MD builds so the user sees at a glance that the slot also
 * runs Mega Drive / Genesis / PC Engine ROMs. */
static const char *const g_grid_labels[LOBBY_TOTAL_SLOTS] = {
#if defined(THUMBYONE_WITH_MD) && THUMBYONE_WITH_MD
    "NES / SMS / GG / GB / MD / PCE",
#else
    "NES / SMS / GG / GB / PCE",
#endif
    "PICO-8",
    "DOOM",
    "MICROPYTHON",
    "SCUMM (MI / Indy)",
    "CRAFT",
    "POOL / SNOOKER",
    "INDEMNITY RUN",
    "ROGUE",
    "MOTE",
};

/* ThumbyOne palette — dark navy header/footer bars with a cyan
 * accent stripe + cyan "ThumbyOne" title, echoing the tagline's
 * logo colours. */
#define COL_BAR_BG   0x0008    /* deep navy */
#define COL_BAR_LINE 0x07FF    /* cyan accent */
#define COL_BAR_FG   0x07FF    /* cyan text on the bar */
#define COL_SEL_CORN 0xFFE0    /* bright yellow selection accent */

/* Draw bright yellow 4-px corner brackets around (x, y) to
 * (x+GRID_TILE_SIZE, y+GRID_TILE_SIZE). Gives the selected tile a
 * visible accent beyond just 'brighter than the others' — hits
 * the eye even from an angle where dim/bright contrast alone is
 * harder to read. */
static void draw_selection_corners(int x, int y) {
    const int L = 5;   /* corner arm length */
    const int P = 1;   /* 1 px offset outside the tile */
    int right  = x + GRID_TILE_SIZE - 1;
    int bottom = y + GRID_TILE_SIZE - 1;
    /* Top-left */
    for (int i = 0; i < L; ++i) {
        if ((unsigned)(y - P) < 128 && (unsigned)(x + i) < 128) g_fb[(y - P) * 128 + (x + i)] = COL_SEL_CORN;
        if ((unsigned)(y + i) < 128 && (unsigned)(x - P) < 128) g_fb[(y + i) * 128 + (x - P)] = COL_SEL_CORN;
    }
    /* Top-right */
    for (int i = 0; i < L; ++i) {
        if ((unsigned)(y - P) < 128 && (unsigned)(right - i) < 128) g_fb[(y - P) * 128 + (right - i)] = COL_SEL_CORN;
        if ((unsigned)(y + i) < 128 && (unsigned)(right + P) < 128) g_fb[(y + i) * 128 + (right + P)] = COL_SEL_CORN;
    }
    /* Bottom-left */
    for (int i = 0; i < L; ++i) {
        if ((unsigned)(bottom + P) < 128 && (unsigned)(x + i) < 128) g_fb[(bottom + P) * 128 + (x + i)] = COL_SEL_CORN;
        if ((unsigned)(bottom - i) < 128 && (unsigned)(x - P) < 128) g_fb[(bottom - i) * 128 + (x - P)] = COL_SEL_CORN;
    }
    /* Bottom-right */
    for (int i = 0; i < L; ++i) {
        if ((unsigned)(bottom + P) < 128 && (unsigned)(right - i) < 128) g_fb[(bottom + P) * 128 + (right - i)] = COL_SEL_CORN;
        if ((unsigned)(bottom - i) < 128 && (unsigned)(right + P) < 128) g_fb[(bottom - i) * 128 + (right + P)] = COL_SEL_CORN;
    }
}

/* Last-displayed RTC minute, so the home-loop pump can detect when
 * the rendered clock has gone stale and trigger a re-render. -1 is
 * the "no value rendered yet" sentinel — first lobby_clock_tick()
 * call after boot always redraws so the clock reads its real
 * starting value. */
static int g_last_clock_minute = -1;

/* Forward decl — called by lobby_clock_tick() below, defined a bit
 * lower in this file. Keeps the clock helper near the rest of the
 * polled-loop housekeeping. */
static void render_home(void);

/* Called from the home-screen loop's USB_PUMP at ~1 Hz. Cheap: one
 * I2C read of 7 bytes. If the BM8563's reported minute differs from
 * what's currently on screen, repaint the home so the clock value
 * advances. The home-render itself is cheap (no SPI cost change vs
 * the cursor-move re-renders that already happen).
 *
 * Compromised flag and read failures are reflected by the displayed
 * "--:--" — we still advance the cached minute past whatever stale
 * value the chip reported so the next valid read triggers a refresh. */
static void lobby_clock_tick(void) {
    struct tm rtc;
    int now_minute;
    if (thumbyone_rtc_is_compromised() ||
        thumbyone_rtc_get(&rtc) != 0) {
        now_minute = -2;   /* sentinel: distinct from -1 (initial) */
    } else {
        now_minute = rtc.tm_min;
    }
    if (now_minute != g_last_clock_minute) {
        g_last_clock_minute = now_minute;
        render_home();
    }
}


static void render_home(void) {
    for (int i = 0; i < 128 * 128; ++i) g_fb[i] = COL_BG;

    /* Header bar: navy background (y=0..9, 10px), cyan underline at
     * y=10. Grid content starts at y=12 so the selected-tile corner
     * brackets at y=12 don't get covered by the bar. */
    for (int y = 0; y < 10; ++y)
        for (int x = 0; x < 128; ++x)
            g_fb[y * 128 + x] = COL_BAR_BG;
    for (int x = 0; x < 128; ++x) g_fb[10 * 128 + x] = COL_BAR_LINE;
    nes_font_draw(g_fb, "ThumbyOne", 2, 2, COL_BAR_FG);

    /* Grid tiles.  Render *only* the enabled slots on the current
     * page (the compact g_visible[] list).  The cursor tile gets
     * full brightness + yellow corner brackets; the others dim to
     * 1/2 brightness.  Disabled-slot positions are skipped
     * entirely — no greyed placeholders.  Single-tile pages
     * (scumm-only preset) are centred via grid_tile_origin().*/
    {
        int n = tiles_on_page(g_grid_page);
        for (int i = 0; i < n; ++i) {
            int orig = visible_to_orig(g_grid_page, i);
            if (orig < 0 || orig >= (int)lobby_icons_count) break;
            int ox, oy;
            grid_tile_origin(i, n, &ox, &oy);
            lobby_icon_draw(g_fb, &lobby_icons[orig], ox, oy);
            if (i != g_grid_cursor) {
                dim_tile(ox, oy, 1);        /* gentle dim — not selected */
            } else {
                draw_selection_corners(ox, oy);
            }
        }
    }

    /* Page indicator — small dots between the bottom of the grid
     * and the footer bar.  Only drawn when the compact layout
     * actually spans more than one page.  Current page: filled in
     * the bar-accent cyan.  Other pages: hollow ring in ~50%
     * brightness cyan — the colour shift does the heavy lifting
     * since a 3-px square can't show a hollow / filled outline
     * difference clearly. */
    if (g_visible_pages > 1) {
        const int dot_y    = 113;            /* just above footer line at y=118 */
        const int dot_w    = 3;
        const int dot_gap  = 3;
        const uint16_t COL_PIP_DIM = 0x040F;  /* ~50% brightness cyan (G=32/63, B=15/31) */
        int total_w = g_visible_pages * dot_w + (g_visible_pages - 1) * dot_gap;
        int dot_x   = (128 - total_w) / 2;
        for (int p = 0; p < g_visible_pages; ++p) {
            bool filled = (p == g_grid_page);
            uint16_t col = filled ? COL_BAR_LINE : COL_PIP_DIM;
            for (int j = 0; j < dot_w; ++j) {
                for (int i = 0; i < dot_w; ++i) {
                    bool on_edge = (j == 0 || j == dot_w - 1 ||
                                    i == 0 || i == dot_w - 1);
                    if (filled || on_edge) {
                        g_fb[(dot_y + j) * 128 + (dot_x + i)] = col;
                    }
                }
            }
            dot_x += dot_w + dot_gap;
        }
    }

    /* Footer bar: navy background (y=119..127, 9px), cyan underline
     * at y=118. Grid content ends at y=117 so the selected-tile
     * corner brackets at y=115 don't get covered. */
    for (int y = 119; y < 128; ++y)
        for (int x = 0; x < 128; ++x)
            g_fb[y * 128 + x] = COL_BAR_BG;
    for (int x = 0; x < 128; ++x) g_fb[118 * 128 + x] = COL_BAR_LINE;
    {
        int sidx = grid_slot_idx();
        if (sidx >= 0) {
            const char *label = g_grid_labels[sidx];
            int lw = nes_font_width(label);
            nes_font_draw(g_fb, label, (128 - lw) / 2, 121, COL_BAR_FG);
        }
    }

    /* Tiny clock: HH:MM in the header bar between the "ThumbyOne"
     * title and the USB label. Drawn dim ("--:--") if the BM8563
     * is uninitialised / has its low-voltage flag set, so the
     * user gets a visual cue to set the time via the menu. The
     * clock value comes from a single I2C read; no caching — the
     * home screen only re-renders on cursor moves and after slot
     * returns, so the cost is bounded. */
    {
        struct tm rtc;
        char buf[8];
        uint16_t col = COL_BAR_FG;
        if (thumbyone_rtc_is_compromised() ||
            thumbyone_rtc_get(&rtc) != 0) {
            snprintf(buf, sizeof(buf), "--:--");
            col = COL_USB_OFF;   /* dim — same colour as inactive USB */
        } else {
            snprintf(buf, sizeof(buf), "%02d:%02d",
                     rtc.tm_hour, rtc.tm_min);
        }
        /* Right-align the clock just left of the USB label so we
         * don't overlap. The font is fixed-pitch enough that
         * nes_font_width gives a tight bound. */
        int cw = nes_font_width(buf);
        int cx = USB_LABEL_X - cw - 4;
        if (cx < 60) cx = 60;   /* keep clear of "ThumbyOne" */
        nes_font_draw(g_fb, buf, cx, 2, col);
    }

    /* Paint the USB indicator into the top-right strip. The header
     * bar is already drawn underneath, so we just place the label +
     * LED on top of it — no need to re-fill the background. */
    {
        usb_row_state_t st = g_usb_row_state;
        uint16_t indicator =
            st == USB_ROW_ACTIVE ? COL_USB_BUSY :
            st == USB_ROW_READY  ? COL_USB_ON   :
                                   COL_USB_OFF;
        nes_font_draw(g_fb, "USB", USB_LABEL_X, 2, indicator);
        for (int j = 0; j < USB_LED_S; ++j)
            for (int i = 0; i < USB_LED_S; ++i)
                g_fb[(USB_LED_Y + j) * 128 + (USB_LED_X + i)] = indicator;
    }

    nes_lcd_present(g_fb);
    nes_lcd_wait_idle();
}

static void redraw_home_if_cursor_moved(int prev_cursor) {
    if (prev_cursor == g_grid_cursor) return;
    render_home();
}

/* Compute which state the USB row should be in right now. */
static usb_row_state_t usb_current_row_state(void) {
    if (!lobby_usb_mounted()) return USB_ROW_NONE;
    uint64_t last = lobby_usb_last_op_us();
    if (last == 0) return USB_ROW_READY;
    uint64_t delta = (uint64_t)time_us_64() - last;
    return (delta < 400000) ? USB_ROW_ACTIVE : USB_ROW_READY;
}

/* =======================================================================
 * Screensaver
 *
 * The home grid (and the MENU overlay) are static images, and the
 * lobby is where a docked device sits for hours (USB MSC only runs
 * here) — long enough to leave visible image retention on the LCD.
 * After the MENU-selected timeout (default 2 min) with no button
 * activity, the polled loops call saver_check(), which dims the backlight to its floor
 * and runs lobby_saver_run() (a small drifting clock on black)
 * until a button is pressed. USB MSC keeps running throughout.
 * ===================================================================== */

static const uint8_t g_saver_minutes[] = THUMBYONE_SCREENSAVER_MINUTES;
static int      g_saver_idx        = THUMBYONE_SCREENSAVER_DEFAULT;
static uint64_t g_saver_last_input = 0;   /* time_us_64 of last change */
static uint32_t g_saver_last_mask  = 0;

/* Pressed buttons as a bitmask of their GPIO numbers (active low,
 * so invert), read from one register. */
#define BUTTON_PINS_MASK ((1u << PIN_BTN_A)    | (1u << PIN_BTN_B)     | \
                          (1u << PIN_BTN_MENU) | (1u << PIN_BTN_LB)    | \
                          (1u << PIN_BTN_RB)   | (1u << PIN_BTN_UP)    | \
                          (1u << PIN_BTN_DOWN) | (1u << PIN_BTN_LEFT)  | \
                          (1u << PIN_BTN_RIGHT))
static uint32_t buttons_mask(void) {
    return ~gpio_get_all() & BUTTON_PINS_MASK;
}

/* Commit the MSC write-back cache once the host has been quiet for
 * >300 ms. Shared by the home loop's USB_PUMP and the screensaver. */
static void __attribute__((noinline)) usb_drain_if_quiet(void) {
    if (lobby_usb_cache_dirty()) {
        uint64_t last = lobby_usb_last_op_us();
        uint64_t now_us = (uint64_t)time_us_64();
        if (last == 0 || (now_us - last) > 300000) lobby_usb_drain();
    }
}

/* USB upkeep without any drawing: MSC task, cache drain, and the
 * front LED following the USB state. */
static void saver_service(void) {
    lobby_usb_task();
    usb_row_state_t st = usb_current_row_state();
    if (st != g_usb_row_state) {
        g_usb_row_state = st;
        usb_row_apply_led(st);
    }
    usb_drain_if_quiet();
}

static lobby_saver_usb_t saver_usb_state(void) {
    switch (g_usb_row_state) {
    case USB_ROW_ACTIVE: return LOBBY_SAVER_USB_ACTIVE;
    case USB_ROW_READY:  return LOBBY_SAVER_USB_READY;
    default:             return LOBBY_SAVER_USB_NONE;
    }
}

static void saver_note_input(void) {
    g_saver_last_mask  = buttons_mask();
    g_saver_last_input = time_us_64();
}

/* Call once per iteration of a polled UI loop. Any change in the
 * button state counts as activity (so a key that is stuck down, or
 * resting on something, doesn't hold the screen on forever). Returns
 * true if the saver ran: the screen has been overwritten, so the
 * caller must redraw. Callers' button edge state needs no resync:
 * the saver only starts after the buttons have been unchanged for
 * the whole timeout, and it returns only once every button pressed
 * to wake it is released again, so nothing reads as a new press. */
static bool __attribute__((noinline)) saver_check(void) {
    uint32_t mask = buttons_mask();
    uint64_t now  = time_us_64();
    if (mask != g_saver_last_mask) {
        g_saver_last_mask  = mask;
        g_saver_last_input = now;
        return false;
    }
    uint32_t minutes = g_saver_minutes[g_saver_idx];
    if (minutes == 0) return false;
    if (now - g_saver_last_input < (uint64_t)minutes * 60u * 1000000u)
        return false;

    static const lobby_saver_hooks_t hooks = {
        .service   = saver_service,
        .buttons   = buttons_mask,
        .usb_state = saver_usb_state,
    };
    uint8_t bright = thumbyone_backlight_get();
    thumbyone_backlight_set(0);              /* clamps to the floor */
    usb_row_apply_led(g_usb_row_state);      /* LED duty follows it */
    lobby_saver_run(g_fb, &hooks);
    thumbyone_backlight_set(bright);
    usb_row_apply_led(g_usb_row_state);
    saver_note_input();
    return true;
}

/* =======================================================================
 * Lobby MENU overlay
 *
 * MENU used to just reboot the lobby, which was pointless — you're
 * already in the lobby. Now it opens a status panel with battery,
 * disk, USB state, and a Reboot action tucked inside. Same NES-
 * style look as the MPY-slot picker menu.
 * ===================================================================== */

/* --- battery ----------------------------------------------------- *
 * Delegates to common/lib/thumbyone_battery so the lobby's reading
 * matches every slot (NES, P8, DOOM, MPY picker) to the percentage
 * point. Previously the lobby's 8-sample average could disagree by
 * a percent or two with NES's single-sample read on the same pack. */
#include "thumbyone_battery.h"

static int   battery_percent(void)  { int   p = 0;     thumbyone_battery_read(&p,   NULL, NULL); return p; }
static float battery_voltage(void)  { float v = 0.0f;  thumbyone_battery_read(NULL, NULL, &v); return v; }
static bool  battery_charging(void) { bool  c = false; thumbyone_battery_read(NULL, &c,   NULL); return c; }

/* Disk-usage querying + formatting lives in
 * common/lib/thumbyone_fs_stats so every place that shows the
 * shared-FAT figures ("X.XM/Y.YM" + progress bar) agrees on the
 * numbers and on bar direction (fill = used). */
#include "thumbyone_fs_stats.h"

/* Global-settings + backlight — the lobby is the primary place
 * the user controls these, but NES/P8/MPY also read them and
 * apply on boot so "set in lobby" = "applies everywhere". */
#include "thumbyone_settings.h"
#include "thumbyone_backlight.h"

/* --- menu palette (NES-style) --- */
#define L_COL_BG       0x0000
#define L_COL_PANEL    0x10A2
#define L_COL_FG       0xFFFF
#define L_COL_TEXT     0xDEFB
#define L_COL_DIM      0x8410
#define L_COL_HIGHLT   0x07E0    /* green cursor row */
#define L_COL_MENU_TITLE 0xFD20  /* orange title bar */
#define L_COL_HL_BG    0x0220    /* dim green cursor bg */
#define L_COL_BAR_BG   0x39E7
#define L_COL_ACCENT   0xFFE0

typedef enum {
    LMI_BATT = 0,
    LMI_DISK,
    LMI_USB,
    LMI_FW,
    LMI_TIME,       /* shows current RTC value; A opens set-time submenu */
    LMI_VOL,        /* adjustable: LEFT/RIGHT to change */
    LMI_BRIGHT,     /* adjustable: LEFT/RIGHT to change, live-applied */
    LMI_SAVER,      /* adjustable: LEFT/RIGHT cycles off/1/2/5/10 min */
    LMI_DEFRAG,     /* A opens the cluster-level FAT defragmenter */
    LMI_CLOSE,
    LMI_COUNT,
} lobby_menu_item_t;

static bool lobby_menu_item_selectable(lobby_menu_item_t it) {
    return it == LMI_TIME || it == LMI_VOL || it == LMI_BRIGHT
        || it == LMI_SAVER || it == LMI_DEFRAG || it == LMI_CLOSE;
}

/* Scratch backdrop used while the menu is up — captured at open,
 * redrawn each menu frame. */
static uint16_t g_menu_backdrop[128 * 128] __attribute__((aligned(4)));

/* Live settings values while the menu is open. Loaded from
 * /.volume + /.brightness on menu-open; slider input mutates these
 * in place; brightness apply happens live via the PWM backlight on
 * every change; persisting to FAT happens once on menu close if
 * the values actually moved. */
static int  g_menu_volume     = THUMBYONE_VOLUME_DEFAULT;
static int  g_menu_brightness = THUMBYONE_BRIGHTNESS_DEFAULT;

static void darken_fb_full(uint16_t *fb) {
    for (int i = 0; i < 128 * 128; ++i) {
        uint16_t p = fb[i];
        uint32_t r = (p >> 11) & 0x1F;
        uint32_t g = (p >>  5) & 0x3F;
        uint32_t b = (p      ) & 0x1F;
        r >>= 2; g >>= 2; b >>= 2;
        fb[i] = (uint16_t)((r << 11) | (g << 5) | b);
    }
}

/* Fill a menu-row-height rectangle in the highlight colour so the
 * selected row reads as a proper band (matches the NES menu + MPY
 * picker's pattern — they use fill_rect / fb_rect with ROW_H
 * height). Previously the lobby was only filling a single scanline
 * at y-1 which showed as a thin green hairline — very hard to see
 * which row the cursor was on. */
static void fill_row_hl(int y, int row_h) {
    int y0 = y - 1;
    int y1 = y0 + row_h;
    if (y0 < 0) y0 = 0;
    if (y1 > 128) y1 = 128;
    for (int yy = y0; yy < y1; ++yy)
        for (int xx = 0; xx < 128; ++xx)
            g_fb[yy * 128 + xx] = L_COL_HL_BG;
}

/* Draw an outlined, filled slider bar — matches the NES/P8 slot
 * menu slider style so the lobby widgets look identical to what
 * the user sees inside a running slot. */
static void draw_thick_slider(int x, int y, int w, int h,
                               int value, int vmax,
                               uint16_t fg, uint16_t bg) {
    /* Background */
    for (int yy = y; yy < y + h; ++yy)
        for (int xx = x; xx < x + w; ++xx)
            g_fb[yy * 128 + xx] = bg;
    /* Outline */
    for (int i = 0; i < w; ++i) {
        g_fb[y * 128 + x + i] = fg;
        g_fb[(y + h - 1) * 128 + x + i] = fg;
    }
    for (int j = 0; j < h; ++j) {
        g_fb[(y + j) * 128 + x] = fg;
        g_fb[(y + j) * 128 + x + w - 1] = fg;
    }
    /* Fill */
    if (vmax <= 0) return;
    int v = value < 0 ? 0 : (value > vmax ? vmax : value);
    int fill_w = ((w - 2) * v) / vmax;
    for (int j = 0; j < h - 2; ++j)
        for (int i = 0; i < fill_w; ++i)
            g_fb[(y + 1 + j) * 128 + (x + 1 + i)] = fg;
}

static void draw_thin_bar(int x, int y, int w, int h,
                          int value, int vmax, uint16_t fg, uint16_t bg) {
    for (int yy = y; yy < y + h; ++yy)
        for (int xx = x; xx < x + w; ++xx)
            g_fb[yy * 128 + xx] = bg;
    if (vmax <= 0) return;
    int v = value < 0 ? 0 : (value > vmax ? vmax : value);
    int fill_w = (w * v) / vmax;
    for (int yy = y; yy < y + h; ++yy)
        for (int xx = x; xx < x + fill_w; ++xx)
            g_fb[yy * 128 + xx] = fg;
}

/* Single source of truth is THUMBYONE_FW_VERSION in the parent
 * ThumbyOne CMakeLists.txt; the inline fallback below is only used
 * when the lobby is built outside the unified ThumbyOne build (rare
 * but lets standalone-lobby compiles still produce a sensible
 * About-row string). */
#ifndef THUMBYONE_FW_VERSION
#define THUMBYONE_FW_VERSION "1.20"
#endif

/* --- SET TIME submenu --------------------------------------------------
 *
 * Modal sub-window that lets the user set the BM8563 RTC. Opened by
 * pressing A on the LMI_TIME row of the main menu. UI is a 5-field
 * picker (year, month, day, hour, minute) — UP/DOWN moves between
 * fields, LEFT/RIGHT adjusts the active field with autorepeat, A
 * commits to the chip and exits, B cancels and exits without writing.
 *
 * Design choice: edit a struct tm in-memory, only flush on A. That
 * way the user can dial through values without each LEFT/RIGHT
 * triggering an I2C write — the chip's seconds register would also
 * keep ticking under us mid-edit and produce odd display.
 *
 * Bounds are deliberately permissive (year 2024..2099, mday clamped
 * to 31 — not month-aware). The BM8563 stores BCD with a century
 * bit, so any year in our range round-trips cleanly. If the user
 * picks an impossible date (Feb 30) the chip stores it literally
 * and Pokemon's RTC math will tolerate it (it only cares about
 * elapsed wall-clock time).
 */
typedef enum {
    STF_YEAR = 0,
    STF_MONTH,
    STF_DAY,
    STF_HOUR,
    STF_MINUTE,
    STF_COUNT,
} set_time_field_t;

static const char *const set_time_field_label[STF_COUNT] = {
    "YEAR", "MONTH", "DAY", "HOUR", "MIN",
};

static int set_time_field_min(set_time_field_t f) {
    switch (f) {
        case STF_YEAR:   return 2024;
        case STF_MONTH:  return 1;
        case STF_DAY:    return 1;
        case STF_HOUR:   return 0;
        case STF_MINUTE: return 0;
        default: return 0;
    }
}
static int set_time_field_max(set_time_field_t f) {
    switch (f) {
        case STF_YEAR:   return 2099;
        case STF_MONTH:  return 12;
        case STF_DAY:    return 31;
        case STF_HOUR:   return 23;
        case STF_MINUTE: return 59;
        default: return 0;
    }
}

static int *set_time_field_ptr(struct tm *t, set_time_field_t f) {
    switch (f) {
        case STF_YEAR:   return &t->tm_year;
        case STF_MONTH:  return &t->tm_mon;
        case STF_DAY:    return &t->tm_mday;
        case STF_HOUR:   return &t->tm_hour;
        case STF_MINUTE: return &t->tm_min;
        default: return NULL;
    }
}

/* Render the set-time submenu over the menu backdrop. cursor is the
 * currently-edited field; t is the working struct tm. */
static void render_set_time(struct tm *t, set_time_field_t cursor) {
    memcpy(g_fb, g_menu_backdrop, sizeof(g_fb));

    /* Title bar */
    for (int y = 0; y < 10; ++y)
        for (int x = 0; x < 128; ++x)
            g_fb[y * 128 + x] = L_COL_BG;
    for (int x = 0; x < 128; ++x) g_fb[10 * 128 + x] = L_COL_MENU_TITLE;
    nes_font_draw(g_fb, "SET TIME", 2, 2, L_COL_MENU_TITLE);

    /* 5 field rows. Each: "LABEL    VALUE" with an arrow indicator
     * on the left when the cursor is on this row. */
    int y = 18;
    const int row_h = 12;
    char val[16];
    for (int f = 0; f < STF_COUNT; ++f) {
        bool here = (cursor == f);
        if (here) fill_row_hl(y, row_h);
        if (here) nes_font_draw(g_fb, ">", 2, y + 2, L_COL_HIGHLT);
        nes_font_draw(g_fb, set_time_field_label[f], 10, y + 2,
                      here ? L_COL_HIGHLT : L_COL_DIM);
        switch (f) {
            case STF_YEAR:
                snprintf(val, sizeof(val), "%4d", t->tm_year + 1900);
                break;
            case STF_MONTH:
                snprintf(val, sizeof(val), "%02d", t->tm_mon + 1);
                break;
            case STF_DAY:
                snprintf(val, sizeof(val), "%02d", t->tm_mday);
                break;
            case STF_HOUR:
                snprintf(val, sizeof(val), "%02d", t->tm_hour);
                break;
            case STF_MINUTE:
                snprintf(val, sizeof(val), "%02d", t->tm_min);
                break;
            default:
                val[0] = 0;
                break;
        }
        int vw = nes_font_width(val);
        nes_font_draw(g_fb, val, 128 - vw - 8, y + 2,
                      here ? L_COL_HIGHLT : L_COL_TEXT);
        y += row_h;
    }

    /* Footer */
    for (int xx = 0; xx < 128; ++xx) g_fb[120 * 128 + xx] = L_COL_MENU_TITLE;
    const char *hint = "A: save  B: cancel";
    int hw = nes_font_width(hint);
    nes_font_draw(g_fb, hint, (128 - hw) / 2, 122, L_COL_DIM);

    nes_lcd_present(g_fb);
    nes_lcd_wait_idle();
}

/* Open the set-time submenu. Returns true if the user committed a
 * new time (caller may want to redraw / reload). The backdrop is
 * the already-darkened g_menu_backdrop the parent menu uses. */
static bool lobby_set_time_open(void) {
    struct tm t;
    /* Seed from the current chip value if possible; else from a
     * sane default. tm_sec is preserved at zero on commit so we
     * don't fight the chip's ticking second. */
    if (thumbyone_rtc_get(&t) != 0) {
        memset(&t, 0, sizeof(t));
        t.tm_year = 2026 - 1900;
        t.tm_mon  = 0;
        t.tm_mday = 1;
        t.tm_hour = 12;
        t.tm_min  = 0;
    }
    /* Clamp into our editable range so the cursor doesn't start out
     * at e.g. tm_year=120 (= 2020) which our YEAR_MIN excludes. */
    if (t.tm_year + 1900 < 2024) t.tm_year = 2024 - 1900;
    if (t.tm_year + 1900 > 2099) t.tm_year = 2099 - 1900;
    if (t.tm_mon < 0)   t.tm_mon = 0;
    if (t.tm_mon > 11)  t.tm_mon = 11;
    if (t.tm_mday < 1)  t.tm_mday = 1;
    if (t.tm_mday > 31) t.tm_mday = 31;

    set_time_field_t cursor = STF_HOUR;  /* most-frequently-changed first */

    bool prev_up = btn_up_pressed(), prev_down = btn_down_pressed();
    bool prev_left = btn_left_pressed(), prev_right = btn_right_pressed();
    bool prev_a = btn_a_pressed(), prev_b = btn_b_pressed();

    const uint32_t AR_DELAY_US = 300u * 1000u;
    const uint32_t AR_STEP_US  =  60u * 1000u;
    uint32_t ar_left_next_us  = 0;
    uint32_t ar_right_next_us = 0;

    render_set_time(&t, cursor);

    while (1) {
        lobby_usb_task();   /* keep MSC responsive */

        bool up = btn_up_pressed();
        bool down = btn_down_pressed();
        bool left = btn_left_pressed();
        bool right = btn_right_pressed();
        bool a = btn_a_pressed();
        bool b = btn_b_pressed();

        bool dirty = false;

        if (up && !prev_up) {
            cursor = (set_time_field_t)((cursor + STF_COUNT - 1) % STF_COUNT);
            dirty = true;
        }
        if (down && !prev_down) {
            cursor = (set_time_field_t)((cursor + 1) % STF_COUNT);
            dirty = true;
        }

        uint32_t now_us = (uint32_t)time_us_64();
        int *fp = set_time_field_ptr(&t, cursor);
        int lo = set_time_field_min(cursor);
        int hi = set_time_field_max(cursor);
        int store_offset = (cursor == STF_YEAR) ? 1900
                          : (cursor == STF_MONTH) ? 1
                                                  : 0;

        /* LEFT — decrement with wrap-around on edge tap, autorepeat
         * while held. We map the working tm fields to the
         * user-visible range via store_offset (year stored as -1900,
         * month as 0-indexed) and clamp into [lo, hi] before writing
         * back. */
        if (fp) {
            int visible = *fp + store_offset;
            if (left && !prev_left) {
                ar_left_next_us = now_us + AR_DELAY_US;
                visible = (visible <= lo) ? hi : visible - 1;
                *fp = visible - store_offset;
                dirty = true;
            } else if (left && (int32_t)(now_us - ar_left_next_us) >= 0) {
                ar_left_next_us = now_us + AR_STEP_US;
                visible = (visible <= lo) ? hi : visible - 1;
                *fp = visible - store_offset;
                dirty = true;
            }
            if (right && !prev_right) {
                ar_right_next_us = now_us + AR_DELAY_US;
                visible = (visible >= hi) ? lo : visible + 1;
                *fp = visible - store_offset;
                dirty = true;
            } else if (right && (int32_t)(now_us - ar_right_next_us) >= 0) {
                ar_right_next_us = now_us + AR_STEP_US;
                visible = (visible >= hi) ? lo : visible + 1;
                *fp = visible - store_offset;
                dirty = true;
            }
        }

        if (a && !prev_a) {
            /* Commit: zero out seconds + weekday, write to chip.
             * weekday is rederived from date by the chip / users
             * generally don't care; bm8563 stores it as-given but
             * Pokemon doesn't use it. */
            t.tm_sec = 0;
            t.tm_wday = 0;
            (void)thumbyone_rtc_set(&t);
            return true;
        }
        if (b && !prev_b) {
            return false;
        }

        if (dirty) render_set_time(&t, cursor);

        prev_up = up; prev_down = down;
        prev_left = left; prev_right = right;
        prev_a = a; prev_b = b;

        sleep_ms(8);
    }
}


static void render_lobby_menu(int cursor) {
    memcpy(g_fb, g_menu_backdrop, sizeof(g_fb));

    /* Orange title bar. */
    for (int y = 0; y < 10; ++y)
        for (int x = 0; x < 128; ++x)
            g_fb[y * 128 + x] = L_COL_BG;
    for (int x = 0; x < 128; ++x) g_fb[10 * 128 + x] = L_COL_MENU_TITLE;
    nes_font_draw(g_fb, "MENU", 2, 2, L_COL_MENU_TITLE);

    /* Info rows. */
    int y = 14;
    const int row_h = 10;
    const int bar_w = 112;

    /* Battery */
    {
        int pct = battery_percent();
        bool chg = battery_charging();
        float v = battery_voltage();
        char val[20];
        if (chg) {
            snprintf(val, sizeof(val), "CHRG %d.%02dV",
                     (int)v, (int)((v - (int)v) * 100.0f + 0.5f));
        } else {
            snprintf(val, sizeof(val), "%d%% %d.%02dV", pct,
                     (int)v, (int)((v - (int)v) * 100.0f + 0.5f));
        }
        uint16_t col = chg ? L_COL_HIGHLT
                           : (pct < 15 ? 0xF800 : L_COL_TEXT);
        int cursor_here = (cursor == LMI_BATT);
        if (cursor_here) fill_row_hl(y, row_h);
        nes_font_draw(g_fb, "batt", 4, y, L_COL_DIM);
        int vw = nes_font_width(val);
        nes_font_draw(g_fb, val, 128 - vw - 4, y, col);
        draw_thin_bar(8, y + 7, bar_w, 2, pct, 100,
                      L_COL_HIGHLT, L_COL_BAR_BG);
        y += row_h;
    }

    /* Disk — "USED / TOTAL" text, bar fills with used. */
    {
        uint64_t used_b = 0, total_b = 0;
        thumbyone_fs_get_usage(&used_b, NULL, &total_b);
        char val[24];
        thumbyone_fs_fmt_used_total(used_b, total_b, val, sizeof(val));
        int cursor_here = (cursor == LMI_DISK);
        if (cursor_here) fill_row_hl(y, row_h);
        nes_font_draw(g_fb, "disk", 4, y, L_COL_DIM);
        int vw = nes_font_width(val);
        nes_font_draw(g_fb, val, 128 - vw - 4, y, L_COL_TEXT);
        /* Bar range is KB (fits in int for our 9.6 MB volume). */
        int used_kb  = (int)(used_b  / 1024);
        int total_kb = (int)(total_b / 1024);
        draw_thin_bar(8, y + 7, bar_w, 2,
                      used_kb,
                      total_kb > 0 ? total_kb : 1,
                      L_COL_HIGHLT, L_COL_BAR_BG);
        y += row_h;
    }

    /* USB — verbose state */
    {
        const char *val;
        uint16_t col = L_COL_TEXT;
        switch (g_usb_row_state) {
        case USB_ROW_ACTIVE: val = "transferring"; col = L_COL_ACCENT; break;
        case USB_ROW_READY:  val = "mounted";      col = 0x07FF;        break;
        case USB_ROW_NONE:
        default:             val = "unplugged";   col = L_COL_DIM;      break;
        }
        int cursor_here = (cursor == LMI_USB);
        if (cursor_here) fill_row_hl(y, row_h);
        nes_font_draw(g_fb, "USB", 4, y, L_COL_DIM);
        int vw = nes_font_width(val);
        nes_font_draw(g_fb, val, 128 - vw - 4, y, col);
        y += row_h;
    }

    /* Firmware */
    {
        const char *val = "ONE " THUMBYONE_FW_VERSION;
        int cursor_here = (cursor == LMI_FW);
        if (cursor_here) fill_row_hl(y, row_h);
        nes_font_draw(g_fb, "fw", 4, y, L_COL_DIM);
        int vw = nes_font_width(val);
        nes_font_draw(g_fb, val, 128 - vw - 4, y, L_COL_TEXT);
        y += row_h;
    }

    /* RTC (BM8563) — shows current date / time and opens the set-
     * time submenu on A. If the chip's low-voltage flag is set the
     * value is rendered dim with "??:??" so the user knows it's
     * stale and prompted to set it. */
    {
        struct tm rtc;
        char val[16];
        uint16_t col = L_COL_TEXT;
        if (thumbyone_rtc_is_compromised() ||
            thumbyone_rtc_get(&rtc) != 0) {
            snprintf(val, sizeof(val), "??:?? SET");
            col = L_COL_DIM;
        } else {
            snprintf(val, sizeof(val), "%02d:%02d %02d/%02d",
                     rtc.tm_hour, rtc.tm_min,
                     rtc.tm_mday, rtc.tm_mon + 1);
        }
        int cursor_here = (cursor == LMI_TIME);
        if (cursor_here) fill_row_hl(y, row_h);
        nes_font_draw(g_fb, "time", 4, y, L_COL_DIM);
        int vw = nes_font_width(val);
        nes_font_draw(g_fb, val, 128 - vw - 4, y,
                      cursor_here ? L_COL_HIGHLT : col);
        y += row_h;
    }

    /* Volume + Brightness — label on the left, thick right-aligned
     * outlined bar matching the NES/P8 slot menu slider style so
     * the lobby widgets look identical to what the user sees
     * inside a running slot. LEFT/RIGHT adjust when cursor here. */
    {
        int cursor_here = (cursor == LMI_VOL);
        if (cursor_here) fill_row_hl(y, row_h);
        uint16_t fg = cursor_here ? L_COL_HIGHLT : L_COL_TEXT;
        nes_font_draw(g_fb, "VOLUME", 4, y, L_COL_DIM);
        draw_thick_slider(128 - 32, y + 1, 28, row_h - 2,
                          g_menu_volume, THUMBYONE_VOLUME_MAX,
                          fg, L_COL_BAR_BG);
        y += row_h;
    }

    {
        int cursor_here = (cursor == LMI_BRIGHT);
        if (cursor_here) fill_row_hl(y, row_h);
        uint16_t fg = cursor_here ? L_COL_HIGHLT : L_COL_TEXT;
        nes_font_draw(g_fb, "BRIGHTNESS", 4, y, L_COL_DIM);
        draw_thick_slider(128 - 32, y + 1, 28, row_h - 2,
                          g_menu_brightness, THUMBYONE_BRIGHTNESS_MAX,
                          fg, L_COL_BAR_BG);
        y += row_h;
    }

    /* Screensaver idle timeout. Value text on the right; arrows
     * show which way LEFT/RIGHT can still move it. */
    {
        int cursor_here = (cursor == LMI_SAVER);
        if (cursor_here) fill_row_hl(y, row_h);
        uint16_t fg = cursor_here ? L_COL_HIGHLT : L_COL_TEXT;
        nes_font_draw(g_fb, "SCREENSAVER", 4, y, L_COL_DIM);
        /* Labels for THUMBYONE_SCREENSAVER_MINUTES, padded so the
         * value stays right-aligned with room for the arrows. */
        static const char *const labels[] = {
            "OFF", "1 MIN", "2 MIN", "5 MIN", "10 MIN" };
        int vx = 128 - 12 - nes_font_width(labels[g_saver_idx]);
        nes_font_draw(g_fb, labels[g_saver_idx], vx, y, fg);
        if (cursor_here) {
            if (g_saver_idx > 0)
                nes_font_draw(g_fb, "<", vx - 8, y, fg);
            if (g_saver_idx < THUMBYONE_SCREENSAVER_MAX)
                nes_font_draw(g_fb, ">", 128 - 8, y, fg);
        }
        y += row_h;
    }

    /* divider */
    for (int xx = 8; xx < 120; ++xx) g_fb[y * 128 + xx] = L_COL_DIM;
    y += 4;

    /* Action rows. */
    {
        int cursor_here = (cursor == LMI_DEFRAG);
        if (cursor_here) fill_row_hl(y, row_h);
        uint16_t fg = cursor_here ? L_COL_HIGHLT : L_COL_FG;
        if (cursor_here) nes_font_draw(g_fb, ">", 1, y, fg);
        nes_font_draw(g_fb, "defrag fat", 8, y, fg);
        y += row_h;
    }
    {
        int cursor_here = (cursor == LMI_CLOSE);
        if (cursor_here) fill_row_hl(y, row_h);
        uint16_t fg = cursor_here ? L_COL_HIGHLT : L_COL_FG;
        if (cursor_here) nes_font_draw(g_fb, ">", 1, y, fg);
        nes_font_draw(g_fb, "close", 8, y, fg);
        y += row_h;
    }

    /* Footer. */
    for (int xx = 0; xx < 128; ++xx) g_fb[120 * 128 + xx] = L_COL_MENU_TITLE;
    const char *hint =
        (cursor == LMI_CLOSE) ? "A: close"
                               : "A: select  B: close";
    int hw = nes_font_width(hint);
    nes_font_draw(g_fb, hint, (128 - hw) / 2, 122, L_COL_DIM);

    nes_lcd_present(g_fb);
    nes_lcd_wait_idle();
}

static void lobby_menu_seek(int *cursor, int dir) {
    int start = *cursor;
    for (int tries = 0; tries < LMI_COUNT; ++tries) {
        *cursor = (*cursor + dir + LMI_COUNT) % LMI_COUNT;
        if (lobby_menu_item_selectable(*cursor)) return;
    }
    *cursor = start;
}

/* Run the menu. Returns false (compat: no action paths left besides
 * close). Loads volume + brightness from /.volume + /.brightness on
 * open, lets the user nudge them with LEFT/RIGHT when the cursor is
 * on the VOL / BRIGHT rows, applies brightness live via PWM on every
 * change, and persists both back to FAT on close ONLY if they moved. */
static bool lobby_menu_open(void) {
    memcpy(g_menu_backdrop, g_fb, sizeof(g_fb));
    darken_fb_full(g_menu_backdrop);

    /* Snapshot current settings. */
    g_menu_volume     = thumbyone_settings_load_volume();
    g_menu_brightness = thumbyone_settings_load_brightness();
    int initial_vol   = g_menu_volume;
    int initial_bri   = g_menu_brightness;
    int initial_saver = g_saver_idx;
    /* Apply the loaded brightness now — should already match what the
     * LCD driver set at boot, but be defensive in case anything else
     * has touched the PWM level since. */
    thumbyone_backlight_set((uint8_t)g_menu_brightness);

    int cursor = LMI_VOL;   /* land on the first adjustable row */
    bool prev_up    = btn_up_pressed();
    bool prev_down  = btn_down_pressed();
    bool prev_left  = btn_left_pressed();
    bool prev_right = btn_right_pressed();
    bool prev_a    = btn_a_pressed();
    bool prev_b    = btn_b_pressed();
    bool prev_menu = btn_menu_pressed();

    /* Autorepeat for slider hold-LEFT / hold-RIGHT: wait 300 ms then
     * fire every 60 ms. Per memory notes from prior menu work. */
    const uint32_t AR_DELAY_US = 300u * 1000u;
    const uint32_t AR_STEP_US  =  60u * 1000u;
    uint32_t ar_left_next_us  = 0;
    uint32_t ar_right_next_us = 0;

    render_lobby_menu(cursor);

    while (1) {
        lobby_usb_task();   /* keep MSC responsive even with menu up */

        if (saver_check()) {
            render_lobby_menu(cursor);
            continue;
        }

        bool up = btn_up_pressed();
        bool down = btn_down_pressed();
        bool left  = btn_left_pressed();
        bool right = btn_right_pressed();
        bool a = btn_a_pressed();
        bool b = btn_b_pressed();
        bool mb = btn_menu_pressed();

        bool dirty = false;
        if (up && !prev_up) {
            int newc = cursor;
            lobby_menu_seek(&newc, -1);
            if (newc != cursor) { cursor = newc; dirty = true; }
        }
        if (down && !prev_down) {
            int newc = cursor;
            lobby_menu_seek(&newc, +1);
            if (newc != cursor) { cursor = newc; dirty = true; }
        }

        /* Slider adjustment: LEFT/RIGHT with autorepeat while the
         * cursor is on an adjustable row. Each adjustment step is
         * per-row-appropriate (volume: 1, brightness: 12 ≈ 5 %). */
        uint32_t now_us = (uint32_t)time_us_64();
        {
            int step = 0;
            if (cursor == LMI_VOL)    step = 1;
            if (cursor == LMI_BRIGHT) step = 12;
            if (step > 0) {
                if (left && !prev_left) {
                    ar_left_next_us = now_us + AR_DELAY_US;
                    int *v = (cursor == LMI_VOL) ? &g_menu_volume : &g_menu_brightness;
                    int lo = (cursor == LMI_VOL) ? THUMBYONE_VOLUME_MIN
                                                 : THUMBYONE_BRIGHTNESS_MIN;
                    if (*v > lo) { *v -= step; if (*v < lo) *v = lo; dirty = true; }
                } else if (left && (int32_t)(now_us - ar_left_next_us) >= 0) {
                    ar_left_next_us = now_us + AR_STEP_US;
                    int *v = (cursor == LMI_VOL) ? &g_menu_volume : &g_menu_brightness;
                    int lo = (cursor == LMI_VOL) ? THUMBYONE_VOLUME_MIN
                                                 : THUMBYONE_BRIGHTNESS_MIN;
                    if (*v > lo) { *v -= step; if (*v < lo) *v = lo; dirty = true; }
                }
            }
        }
        {
            int step = 0;
            if (cursor == LMI_VOL)    step = 1;
            if (cursor == LMI_BRIGHT) step = 12;
            if (step > 0) {
                if (right && !prev_right) {
                    ar_right_next_us = now_us + AR_DELAY_US;
                    int *v  = (cursor == LMI_VOL) ? &g_menu_volume : &g_menu_brightness;
                    int hi  = (cursor == LMI_VOL) ? THUMBYONE_VOLUME_MAX
                                                  : THUMBYONE_BRIGHTNESS_MAX;
                    if (*v < hi) { *v += step; if (*v > hi) *v = hi; dirty = true; }
                } else if (right && (int32_t)(now_us - ar_right_next_us) >= 0) {
                    ar_right_next_us = now_us + AR_STEP_US;
                    int *v  = (cursor == LMI_VOL) ? &g_menu_volume : &g_menu_brightness;
                    int hi  = (cursor == LMI_VOL) ? THUMBYONE_VOLUME_MAX
                                                  : THUMBYONE_BRIGHTNESS_MAX;
                    if (*v < hi) { *v += step; if (*v > hi) *v = hi; dirty = true; }
                }
            }
        }
        if (cursor == LMI_SAVER) {
            if (left && !prev_left && g_saver_idx > 0) {
                g_saver_idx--; dirty = true;
            }
            if (right && !prev_right &&
                g_saver_idx < THUMBYONE_SCREENSAVER_MAX) {
                g_saver_idx++; dirty = true;
            }
        }
        /* Brightness live-apply (no FAT write per click — that would
         * starve the audio path with f_write latency and also make
         * the slider feel laggy). FAT write happens once at close.
         * Re-paint the USB row so its LED picks up the new slider
         * value too; without this the front LED only tracks the
         * slider on the next USB state change (plug/unplug etc) or
         * after a reboot. draw_usb_row is cheap — a 28×10 blit
         * plus three PWM level writes. */
        if (dirty && cursor == LMI_BRIGHT) {
            thumbyone_backlight_set((uint8_t)g_menu_brightness);
            draw_usb_row(g_usb_row_state);
        }
        bool close_menu = false;
        if (a && !prev_a && cursor == LMI_CLOSE) close_menu = true;
        if (a && !prev_a && cursor == LMI_TIME) {
            /* Open the SET-TIME submenu. It draws over g_fb, so on
             * return we re-render the parent menu and update the
             * "prev" button states from current values to swallow
             * any d-pad / A presses still held from inside the
             * submenu (otherwise an A held during the commit would
             * immediately re-trigger this handler). */
            (void)lobby_set_time_open();
            render_lobby_menu(cursor);
            prev_up = btn_up_pressed();
            prev_down = btn_down_pressed();
            prev_left = btn_left_pressed();
            prev_right = btn_right_pressed();
            prev_a = btn_a_pressed();
            prev_b = btn_b_pressed();
            prev_menu = btn_menu_pressed();
            continue;
        }
        if (a && !prev_a && cursor == LMI_DEFRAG) {
            /* Hand off to the cluster-level defragmenter — it owns
             * the screen for the duration (its own preview UI:
             * LEFT/RIGHT tune K, A applies, B cancels) and returns
             * the cluster-move count or a negative error code. */
            int rc = lobby_defrag_compact(g_fb);
            show_defrag_result(rc);
            /* Re-render the parent menu and resync prev-states so a
             * still-held button from the defragger UI doesn't fire
             * the menu handler on the next iteration. */
            render_lobby_menu(cursor);
            prev_up = btn_up_pressed();
            prev_down = btn_down_pressed();
            prev_left = btn_left_pressed();
            prev_right = btn_right_pressed();
            prev_a = btn_a_pressed();
            prev_b = btn_b_pressed();
            prev_menu = btn_menu_pressed();
            continue;
        }
        if ((b && !prev_b) || (mb && !prev_menu)) close_menu = true;

        if (close_menu) {
            /* Persist only if something changed — avoids hammering
             * flash on every menu-open/close. */
            if (g_menu_volume != initial_vol)
                thumbyone_settings_save_volume((uint8_t)g_menu_volume);
            if (g_menu_brightness != initial_bri)
                thumbyone_settings_save_brightness((uint8_t)g_menu_brightness);
            if (g_saver_idx != initial_saver)
                thumbyone_settings_save_screensaver((uint8_t)g_saver_idx);
            return false;
        }

        prev_up = up; prev_down = down; prev_left = left; prev_right = right;
        prev_a = a; prev_b = b; prev_menu = mb;

        if (dirty) render_lobby_menu(cursor);
        sleep_ms(16);
    }
}

int main(void) {
    /* Boot-time escape hatch: init the MENU button FIRST so we can
     * check it before the handoff. Holding MENU at power-on bypasses
     * consume_if_present and forces the lobby to come up, even if
     * a stale watchdog scratch from a previous broken slot would
     * otherwise chain us straight into that slot.
     *
     * Why this matters: BOOTSEL-reflash on RP2350 does NOT reliably
     * clear the watchdog scratch. A slot that requested a chain,
     * then crashed, can leave scratch[0..1] set. On next boot (even
     * after the user reflashes a "fix"), the lobby sees the stale
     * request and chains into the slot — if that slot hangs or
     * drops to a non-LCD REPL, the device looks bricked.
     *
     * MENU-held-at-boot is the documented recovery. It always
     * lands you in the lobby. From there LB+RB wipes the FAT and
     * every slot agrees on a clean canonical format. */
    gpio_init(PIN_BTN_MENU); gpio_set_dir(PIN_BTN_MENU, GPIO_IN); gpio_pull_up(PIN_BTN_MENU);

    /* Give the GPIO pull-up a couple of microseconds to settle
     * before reading — cold boot the line hasn't fully risen yet. */
    for (volatile int i = 0; i < 1000; ++i) { __asm__ volatile("nop"); }

    if (!btn_menu_pressed()) {
        /* Handoff check BEFORE any peripheral init — required for
         * rom_chain_image to work reliably on RP2350. If the scratch
         * magic is set, the library chains into the target slot's
         * partition and never returns. */
        thumbyone_handoff_consume_if_present(g_workarea, sizeof(g_workarea));
    } else {
        /* User wants to escape to lobby. Clear any stale handoff
         * so the NEXT boot isn't still trying to chain somewhere. */
        thumbyone_handoff_clear();
    }

    /* Normal lobby flow — no handoff pending. */
    gpio_init(PIN_BTN_A);    gpio_set_dir(PIN_BTN_A, GPIO_IN);    gpio_pull_up(PIN_BTN_A);
    gpio_init(PIN_BTN_B);    gpio_set_dir(PIN_BTN_B, GPIO_IN);    gpio_pull_up(PIN_BTN_B);
    gpio_init(PIN_BTN_LB);   gpio_set_dir(PIN_BTN_LB, GPIO_IN);   gpio_pull_up(PIN_BTN_LB);
    gpio_init(PIN_BTN_RB);   gpio_set_dir(PIN_BTN_RB, GPIO_IN);   gpio_pull_up(PIN_BTN_RB);
    gpio_init(PIN_BTN_UP);    gpio_set_dir(PIN_BTN_UP, GPIO_IN);    gpio_pull_up(PIN_BTN_UP);
    gpio_init(PIN_BTN_DOWN);  gpio_set_dir(PIN_BTN_DOWN, GPIO_IN);  gpio_pull_up(PIN_BTN_DOWN);
    gpio_init(PIN_BTN_LEFT);  gpio_set_dir(PIN_BTN_LEFT, GPIO_IN);  gpio_pull_up(PIN_BTN_LEFT);
    gpio_init(PIN_BTN_RIGHT); gpio_set_dir(PIN_BTN_RIGHT, GPIO_IN); gpio_pull_up(PIN_BTN_RIGHT);

    nes_lcd_init();
    nes_lcd_backlight(1);
    led_setup();

    /* Recovery chord: LB+RB held at boot → wipe shared FAT. Runs
     * BEFORE home-screen render so there's no ambiguity about what
     * triggered the prompt. confirm_erase_chord requires continuous
     * hold; aborts silently and falls through to the home screen
     * if the user releases either button. */
    if (btn_lb_pressed() && btn_rb_pressed()) {
        if (confirm_erase_chord()) {
            erase_shared_fat();   /* reboots — never returns */
        }
    }

    /* Mount the shared FAT. Lobby owns the canonical shape — slots
     * only ever mount.
     *
     * Auto-format ONLY if the user explicitly requested it via the
     * LB+RB wipe chord (which already runs erase_shared_fat() above
     * and reboots; on re-entry the recovery_wipe_pending flag is
     * cleared so we don't loop). For a NORMAL boot that finds a
     * corrupt FAT, we now SHOW A PROMPT instead of silently wiping
     * — power-loss-during-write can leave the BPB inconsistent and
     * silently formatting deletes the user's games. The prompt
     * surfaces the loss as a recoverable choice. */
    {
        FRESULT r = thumbyone_fs_mount(&g_fs);
        if (r == FR_NO_FILESYSTEM) {
            /* Could be (a) virgin flash on first boot — needs format;
             * (b) corruption from power-loss — user should be told.
             * Without a way to distinguish them with certainty, ask. */
            draw_text_splash("FS", "BAD", "no filesystem", "A=FORMAT  B=ABORT", COL_ACTION);
            /* Wait for A or B. Watchdog'd MENU long-hold still
             * returns to the wipe path if user wants to fully reset. */
            for (;;) {
                if (btn_a_pressed()) {
                    /* Hold A for 1 s to confirm. */
                    absolute_time_t until = make_timeout_time_ms(1000);
                    bool held = true;
                    while (held && !time_reached(until)) {
                        if (!btn_a_pressed()) { held = false; break; }
                        sleep_ms(10);
                    }
                    if (held) {
                        draw_text_splash("THUMBY", "ONE", "formatting",
                                         "shared FAT...", COL_TITLE);
                        r = thumbyone_fs_format(&g_fs, g_workarea, sizeof(g_workarea));
                        break;
                    }
                }
                if (btn_b_pressed()) {
                    /* Abort: leave r as FR_NO_FILESYSTEM and fall
                     * through to the error splash + extended wait so
                     * the user can power-cycle and try recovery
                     * (e.g. read flash via picotool). */
                    break;
                }
                sleep_ms(20);
            }
        }
        if (r != FR_OK) {
            /* Fatal: can't mount, format declined or failed. Show
             * something user-actionable rather than a blank screen —
             * they can still use DOOM which doesn't need the shared
             * FS, and LB+RB wipe is always available. */
            draw_text_splash("FS", "ERR", "mount failed",
                             "LB+RB to wipe", COL_ACTION);
            sleep_ms(5000);
        }
    }

    /* Apply the saved global brightness (/.brightness) now that the
     * FAT is mounted. The LCD driver came up at full brightness
     * during init; this is what takes it to the user-set level. */
    thumbyone_backlight_set(thumbyone_settings_load_brightness());
    g_saver_idx = thumbyone_settings_load_screensaver();

    /* The cluster-level defragmenter needs access to the lobby's
     * FATFS so it can walk fatbase/database/csize/etc. Hand it the
     * pointer now that the mount has succeeded. The defrag itself is
     * triggered later by the LB+MENU hidden combo from the main loop. */
    lobby_defrag_set_fs(&g_fs);

    /* Bring up USB MSC — single place in the firmware that exposes
     * the shared FAT to a host. Slots never enumerate USB, so this
     * is the one-and-only drive Windows/macOS/Linux ever sees from
     * this device. */
    lobby_usb_init();

    /* Build the compact visible-slot list ONCE at boot from the
     * compile-time WITH_<X> flags.  Everything downstream reads
     * g_visible[] / g_visible_count / g_visible_pages — there's no
     * runtime state involved, so no need to rebuild. */
    rebuild_visible_list();
    g_grid_cursor = 0;
    g_grid_page   = 0;
    render_home();

    /* Slot-launch intent: set by a button press, consumed after the
     * button is released AND USB has been quiet for a moment. This
     * avoids yanking a slot out mid-transfer when the user fumbles
     * the D-pad while Windows is still copying a file. */
    int pending_slot = -1;   /* -1 = none */
    uint64_t pending_since_us = 0;

    /* Small helper to pump USB + refresh the UI + drive the write-
     * back cache drain. Called from the tight button-wait loops too
     * so we never stall USB.
     *
     * The drain fires when MSC has been quiet for >300 ms AND the
     * cache holds dirty data. That interval is long enough that the
     * host's inter-command gap won't cause a spurious drain (then
     * stall the next command), but short enough that an unplug or
     * sudden power loss won't strand much data. Each drain commits
     * the entire 4 KB block in one shot (~70 ms with IRQs off per
     * erase + page programs); there's at most one dirty block in
     * flight, so one drain fully empties the cache. */
    absolute_time_t next_row_check = make_timeout_time_ms(0);
    /* Clock check fires once per second — minute-resolution display,
     * so this is plenty responsive without thrashing the I2C bus. */
    absolute_time_t next_clock_check = make_timeout_time_ms(0);
    #define USB_PUMP() do {                                              \
        lobby_usb_task();                                                \
        if (absolute_time_diff_us(get_absolute_time(), next_row_check)   \
                <= 0) {                                                  \
            usb_row_state_t st = usb_current_row_state();                \
            if (st != g_usb_row_state) {                                 \
                g_usb_row_state = st;                                    \
                draw_usb_row(st);                                        \
            }                                                            \
            next_row_check = make_timeout_time_ms(100);                  \
        }                                                                \
        if (absolute_time_diff_us(get_absolute_time(), next_clock_check) \
                <= 0) {                                                  \
            lobby_clock_tick();                                          \
            next_clock_check = make_timeout_time_ms(1000);               \
        }                                                                \
        usb_drain_if_quiet();                                            \
    } while (0)

    /* Edge-detection state for the D-pad. We only act on a
     * transition from not-pressed → pressed so holding a direction
     * doesn't sweep the cursor uncontrollably across tiles. */
    bool prev_up = false, prev_down = false;
    bool prev_left = false, prev_right = false;
    bool prev_lb = false, prev_rb = false;

    saver_note_input();   /* idle timer starts when the home appears */

    while (1) {
        USB_PUMP();

        if (saver_check()) {
            render_home();   /* also redraws the clock and USB row */
            continue;
        }

        int prev_cursor = g_grid_cursor;
        int prev_page   = g_grid_page;

        /* D-pad navigation. UP/DOWN flip the row (cursor ^= 2);
         * LEFT/RIGHT flip the column (cursor ^= 1). With four tiles
         * any axis press always moves to a valid cell — but if the
         * landed cell is a disabled slot, toggle the OTHER axis too
         * so the cursor lands on a present tile. That effectively
         * routes through to the diagonally-opposite cell, which is
         * the "next" enabled tile in the build-flag matrices we
         * actually ship (usually at least three of four are ON). */
        bool now_up    = btn_up_pressed();
        bool now_down  = btn_down_pressed();
        bool now_left  = btn_left_pressed();
        bool now_right = btn_right_pressed();
        bool now_lb    = btn_lb_pressed();
        bool now_rb    = btn_rb_pressed();

        /* LB / RB swap pages (only meaningful when the compact list
         * actually spans more than one page).  Each tap advances by
         * one page in either direction, with wrap-around.  After
         * switching, clamp the cursor to the new page's tile count
         * so a partial last page doesn't leave the cursor pointing
         * past the rendered tiles. */
        if (g_visible_pages > 1) {
            int dpage = 0;
            if (now_lb && !prev_lb) dpage -= 1;
            if (now_rb && !prev_rb) dpage += 1;
            if (dpage != 0) {
                g_grid_page = (g_grid_page + dpage + g_visible_pages)
                            % g_visible_pages;
                int n = tiles_on_page(g_grid_page);
                if (g_grid_cursor >= n) g_grid_cursor = n - 1;
                if (g_grid_cursor < 0)  g_grid_cursor = 0;
            }
        }

        /* LEFT / RIGHT at the page edge spill into the previous /
         * next page (wrap-around), matching LB/RB.  Off-page
         * stepping triggers when the cursor is in the leftmost
         * column for LEFT or rightmost column for RIGHT — i.e.
         * pressing LEFT-LEFT scrolls a page left, etc.  Only
         * meaningful with multiple visible pages. */
        bool left_edge_press  = now_left  && !prev_left
                              && (g_grid_cursor & 1) == 0;
        bool right_edge_press = now_right && !prev_right
                              && (g_grid_cursor & 1) == 1;
        if (g_visible_pages > 1 && (left_edge_press || right_edge_press)) {
            int dpage = right_edge_press ? +1 : -1;
            g_grid_page = (g_grid_page + dpage + g_visible_pages)
                        % g_visible_pages;
            /* Land on the opposite column at the same row so the
             * carousel feels like a single continuous strip. */
            int row = g_grid_cursor >> 1;
            int col = right_edge_press ? 0 : 1;
            int candidate = (row << 1) | col;
            int n = tiles_on_page(g_grid_page);
            if (candidate >= n) candidate = n - 1;
            if (candidate < 0)  candidate = 0;
            g_grid_cursor = candidate;
        } else {
            int  axis_mask = 0;
            if (now_up    && !prev_up)    axis_mask ^= 2;
            if (now_down  && !prev_down)  axis_mask ^= 2;
            if (now_left  && !prev_left)  axis_mask ^= 1;
            if (now_right && !prev_right) axis_mask ^= 1;
            if (axis_mask) {
                int candidate = g_grid_cursor ^ axis_mask;
                int n = tiles_on_page(g_grid_page);
                /* If the XOR-toggled cell isn't actually rendered
                 * (partial last page), try flipping the other axis;
                 * if that's also off-grid, snap back to the first
                 * rendered tile.  Keeps every key press resolving
                 * to a real cursor target. */
                if (candidate >= n || candidate < 0) {
                    candidate ^= (axis_mask ^ 3);
                }
                if (candidate >= n || candidate < 0) candidate = 0;
                g_grid_cursor = candidate;
            }
        }

        prev_up    = now_up;
        prev_down  = now_down;
        prev_left  = now_left;
        prev_right = now_right;
        prev_lb    = now_lb;
        prev_rb    = now_rb;

        if (prev_page != g_grid_page) {
            render_home();
        } else {
            redraw_home_if_cursor_moved(prev_cursor);
        }

        /* Debounce: record intent on press, but defer the actual
         * handoff until the button is released AND no MSC activity
         * has happened in the last 500 ms. A launches the cursor
         * tile; MENU opens the info overlay (battery / disk /
         * USB / fw + reboot + close). */
        if (pending_slot < 0) {
            int sidx = grid_slot_idx();
            if (btn_a_pressed() && sidx >= 0) {
                pending_slot = (int)g_grid_slot_order[sidx];
                pending_since_us = (uint64_t)time_us_64();
            } else if (btn_menu_pressed()) {
                /* Wait for release so MENU-press is distinct from
                 * a MENU-held-at-boot recovery. */
                while (btn_menu_pressed()) { lobby_usb_task(); sleep_ms(5); }
                (void)lobby_menu_open();
                /* Menu closed via MENU/B/close. Wait for ALL
                 * input buttons to be released so the same press
                 * that closed the menu doesn't get re-read by the
                 * outer loop (MENU would immediately re-open it,
                 * A-on-close would then launch the cursor tile). */
                while (btn_menu_pressed() || btn_a_pressed() ||
                       btn_b_pressed()) {
                    lobby_usb_task(); sleep_ms(5);
                }
                render_home();
            }
        }

        if (pending_slot != -1) {
            /* Wait for release. Pump USB while we wait. MENU-initiated
             * reboot (-2) goes through the menu now, so by the time
             * we reach here the MENU button is already released —
             * just wait for quiet + stable. */
            bool still_held = (pending_slot != -2 && btn_a_pressed());
            if (!still_held) {
                /* Wait for USB to go quiet (500 ms since last op) so
                 * any in-flight host write has completed before we
                 * hand the FAT to a slot. ALSO flush the write-back
                 * cache: the drain in USB_PUMP will normally have
                 * done this already, but a race where the button
                 * press arrives inside the 300 ms quiet window
                 * before the drain fires would otherwise strand
                 * dirty data. The explicit flush here is the safety
                 * net. */
                uint64_t last = lobby_usb_last_op_us();
                uint64_t now  = (uint64_t)time_us_64();
                bool quiet = (last == 0) || ((now - last) > 500000);
                /* Also require at least 50 ms since the press itself
                 * to debounce finger-bounce. */
                bool stable = (now - pending_since_us) > 50000;
                if (quiet && stable) {
                    if (lobby_usb_cache_dirty()) lobby_usb_drain();
                    nes_lcd_wait_idle();
                    if (pending_slot == -2) thumbyone_handoff_request_lobby();
                    else thumbyone_handoff_request_slot(pending_slot);
                    /* does not return */
                }
            }
        }

        sleep_ms(5);   /* shorter than before — keeps USB responsive */
    }
    #undef USB_PUMP
}
