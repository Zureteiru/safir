/*
 * switch/screen_tap.h
 *
 * Reads the game's current frame straight from the buffer that the display shows, without a
 * system screenshot: no JPEG, no wait, and Safir's own popup is not in the picture.
 *
 * - The display controller's registers (mapped by nx-ovlloader 2.0.4 and later) name the buffer
 *   that is on screen. They are only read, never written.
 * - The VIC, the console's 2D engine, crops, scales and converts that buffer into memory of ours.
 *   It shares the display's address space, so the buffer keeps its address once it is mapped in
 *   our own VIC channel. Buffers are opened by their system-wide nvmap id.
 *
 * Everything here can be refused (older loader, other firmware, an applet over the game, HOME):
 * the caller then takes a screenshot as before.
 *
 * Register names: Linux drivers/gpu/drm/tegra/dc.h and the Tegra X1 TRM, chapter 24. The VIC job:
 * vic40_config.h (NVIDIA, MIT).
 */
#ifndef SAFIR_SCREEN_TAP_H
#define SAFIR_SCREEN_TAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "safir_crop.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ScreenTapScene {
    uint64_t addr;       /* device address of the frame */
    uint32_t pitch;      /* bytes per row */
    int x0, y0, w, h;    /* the part of the buffer that is shown */
    uint8_t fmt;         /* 12: B8G8R8A8, 13: R8G8B8A8 */
    uint8_t blk;         /* log2 of the block height in GOBs; 0xff: rows (pitch linear) */
    bool flip;           /* the first row is the bottom of the picture */
    bool covered;        /* another large window lies over it */
} ScreenTapScene;

/* Page-aligned memory that screen_tap_open() needs for as long as the tap is open. */
#define SCREEN_TAP_BYTES (0x6000 + 0xA000)

/* Opens a VIC channel over `mem`. Call it while sm is open (initServices). */
bool screen_tap_open(void *mem, size_t bytes);
void screen_tap_close(void);

/* The full-screen buffer on the display right now. False: none that can be read. */
bool screen_tap_scene(ScreenTapScene *out);

/* Maps the buffer on screen for the reads that follow. `search`: when it is not known yet, look
 * for it: one step of the search (~45 ms at most) at each call. False: take a screenshot instead. True: this thread
 * has the tap until its screen_tap_end(); keep that time short (see s_known in screen_tap.c). */
bool screen_tap_begin(bool search);
/* Lets go of the game's buffers; they stay known. Only after a begin that returned true. */
void screen_tap_end(void);
/* Also forgets them (another game). */
void screen_tap_forget(void);
/* No game is running: buffers made from now on are the next game's. Cheap; call it now and then. */
void screen_tap_no_game(void);

/* Rectangles of the frame on screen, in 1280x720 coordinates, as grayscale: the contract of
 * safir_jpeg_crop_multi(). 0 or a negative error. */
int screen_tap_crop(const SafirJpegTarget *targets, size_t count);

/* The region at 1/8 scale: the same grid and size as safir_jpeg_thumb8(). About 1 ms. */
int screen_tap_thumb8(SafirRect rect, uint8_t *out, size_t out_cap, uint16_t *out_w, uint16_t *out_h);

/* 8 rows, from y on, of the frame on screen in colour, the frame scaled to w x h: 4 bytes a pixel, R, G, B
 * first; stride: a multiple of 256, at most 5120. It begins and ends by itself (the frame must be known, see
 * screen_tap_begin), so that a slow reader never holds the game's buffers. */
int screen_tap_strip(uint32_t w, uint32_t h, uint32_t y, uint8_t *out, uint32_t stride);

/* One line about the state, for the log. */
const char *screen_tap_status(void);

#ifdef SAFIR_DEV
/* Test build: registers and permissions; a VIC job on memory of ours only. `log` takes lines. */
void screen_tap_probe(void (*log)(const char *line));
void screen_tap_selftest(void (*log)(const char *line));
void screen_tap_known(void (*log)(const char *line));
void screen_tap_list(void (*log)(const char *line));
#endif

#ifdef __cplusplus
}
#endif
#endif
