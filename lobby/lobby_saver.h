/*
 * ThumbyOne lobby — screensaver.
 *
 * The lobby is where a docked Thumby Color spends its idle time
 * (USB mass storage only runs here), and the home grid is a fully
 * static image. Left up for hours it leaves visible image retention
 * on the LCD. After a configurable idle period the lobby hands the
 * screen to lobby_saver_run(): a black screen with a small clock
 * drifting around it, backlight dropped to its floor. Any button
 * wakes it; the waking press is swallowed.
 *
 * The saver only owns drawing. The caller supplies hooks to keep
 * USB MSC serviced (the drive must stay usable while the saver is
 * up) and to read the input / USB state, so this file has no
 * dependency on lobby_main.c internals.
 */
#ifndef LOBBY_SAVER_H
#define LOBBY_SAVER_H

#include <stdint.h>
#include <stdbool.h>

typedef enum {
    LOBBY_SAVER_USB_NONE = 0,   /* not mounted by a host */
    LOBBY_SAVER_USB_READY,      /* mounted, idle */
    LOBBY_SAVER_USB_ACTIVE,     /* transfer in progress */
} lobby_saver_usb_t;

typedef struct {
    /* Called every few ms while the saver runs. Must keep USB MSC
     * and the write-back cache drain going. */
    void (*service)(void);
    /* Bitmask of currently pressed buttons (any bit layout). */
    uint32_t (*buttons)(void);
    /* Current USB state, for the small "USB" tag under the clock. */
    lobby_saver_usb_t (*usb_state)(void);
} lobby_saver_hooks_t;

/* Run the screensaver until a button that was not already held at
 * entry is pressed, then wait for that press to be released and
 * return. Draws into `fb` (128x128 RGB565) and presents it; the
 * caller must redraw its own screen afterwards. Backlight changes
 * are the caller's job. */
void lobby_saver_run(uint16_t *fb, const lobby_saver_hooks_t *hooks);

#endif
