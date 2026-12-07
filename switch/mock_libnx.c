#include "mock_libnx.h"
#include "safir_crop.h"
#include <stdio.h>

#if !defined(__SWITCH__)

bool g_mock_fast_time = true;
u64 g_mock_buttons_held = 0;
u64 g_mock_buttons_down = 0;
HidTouchScreenState g_mock_touch;
u64 g_mock_title_id = 0x0100ABCD12340000ULL;
bool g_mock_foreground = false;
u64 g_mock_capture_count = 0;
int g_mock_last_thread_cpuid = -1;
uint8_t g_mock_screen_frame[1280 * 720 * 4];

void mock_libnx_reset(void) {
    g_mock_buttons_held = 0;
    g_mock_buttons_down = 0;
    memset(&g_mock_touch, 0, sizeof(g_mock_touch));
    g_mock_title_id = 0x0100ABCD12340000ULL;
    g_mock_foreground = false;
    g_mock_capture_count = 0;
    g_mock_last_thread_cpuid = -1;
    memset(g_mock_screen_frame, 0, sizeof(g_mock_screen_frame));
}

void mock_libnx_set_buttons_down(u64 buttons) {
    g_mock_buttons_down = buttons;
}

void mock_libnx_set_buttons_held(u64 buttons) {
    g_mock_buttons_held = buttons;
}

void mock_libnx_set_touch(s32 count, u32 x, u32 y) {
    g_mock_touch.count = count;
    if (count > 0) {
        g_mock_touch.touches[0].x = x;
        g_mock_touch.touches[0].y = y;
        g_mock_touch.touches[0].finger_id = 1;
    }
}

void mock_libnx_set_screen_frame(const uint8_t *rgba_1280x720) {
    if (rgba_1280x720) {
        memcpy(g_mock_screen_frame, rgba_1280x720, sizeof(g_mock_screen_frame));
    } else {
        memset(g_mock_screen_frame, 0, sizeof(g_mock_screen_frame));
    }
}

void mock_libnx_set_title_id(u64 title_id) {
    g_mock_title_id = title_id;
}

u64 mock_libnx_get_capture_count(void) {
    return g_mock_capture_count;
}

void mock_libnx_reset_capture_count(void) {
    g_mock_capture_count = 0;
}

int mock_libnx_get_last_thread_cpuid(void) {
    return g_mock_last_thread_cpuid;
}

#else

#include "mock_libnx.h"

static bool s_switch_foreground = false;

bool isForeground(void) {
    return s_switch_foreground;
}

void requestForeground(bool active) {
    s_switch_foreground = active;
}

Result safir_switch_capture_crop(void *out_buf, size_t out_buf_size, u64 timeout_ns) {
    (void)out_buf;
    (void)out_buf_size;
    (void)timeout_ns;
    u64 out_size = 0, out_w = 0, out_h = 0;
    Result rc = capsscOpenRawScreenShotReadStream(&out_size, &out_w, &out_h, ViLayerStack_Default, (s64)timeout_ns);
    if (R_SUCCEEDED(rc)) {
        u64 bytes_read = 0;
        capsscReadRawScreenShotReadStream(&bytes_read, out_buf, out_buf_size, 0);
        capsscCloseRawScreenShotReadStream();
        return 0;
    }
    return rc;
}

/* One capture attempt on one layer stack. */
static Result capture_once(uint8_t *out_gray, SafirRect rect, ViLayerStack stack, u64 timeout_ns) {
    u64 out_size = 0, out_w = 0, out_h = 0;
    Result rc = capsscOpenRawScreenShotReadStream(&out_size, &out_w, &out_h, stack, (s64)timeout_ns);
    if (R_FAILED(rc)) {
        return rc;
    }
    if (out_w != 1280 || out_h != 720 || out_size < 1280ULL * 720ULL * 4ULL) {
        capsscCloseRawScreenShotReadStream();
        return MAKERESULT(0x1FF, 3); /* unexpected raw screenshot geometry */
    }

    uint16_t dw = (uint16_t)((rect.w + 1) / 2);
    uint16_t dh = (uint16_t)((rect.h + 1) / 2);

    static uint8_t row_rgba[1280 * 4]; /* static: keeps 5 KB off the overlay's small stack */
    for (uint16_t y = 0; y < dh; ++y) {
        u32 src_y = (u32)rect.y + (u32)y * 2u;
        if (src_y >= 720) src_y = 719;
        size_t offset = ((size_t)src_y * 1280 + rect.x) * 4;
        size_t row_bytes = (size_t)rect.w * 4;
        u64 bytes_read = 0;
        rc = capsscReadRawScreenShotReadStream(&bytes_read, row_rgba, row_bytes, offset);
        if (R_FAILED(rc) || bytes_read < row_bytes) {
            capsscCloseRawScreenShotReadStream();
            return R_FAILED(rc) ? rc : MAKERESULT(0x1FF, 4);
        }

        uint8_t *dst_row = out_gray + (size_t)y * dw;
        for (uint16_t x = 0; x < dw; ++x) {
            size_t sx = (size_t)x * 2u;
            if (sx >= rect.w) sx = (size_t)rect.w - 1;
            uint8_t r = row_rgba[sx * 4 + 0];
            uint8_t g = row_rgba[sx * 4 + 1];
            uint8_t b = row_rgba[sx * 4 + 2];
            dst_row[x] = (uint8_t)((77 * (uint32_t)r + 150 * (uint32_t)g + 29 * (uint32_t)b) >> 8);
        }
    }
    capsscCloseRawScreenShotReadStream();
    return 0;
}

/* caps:sc JPEG screenshot (10.0.0+, no debug mode needed), then region-only decode.
 * The JPEG buffer is owned by main_ovl.cpp (the only file allowed to use the heap,
 * see tools/check_memory_ledger.py) and registered with safir_capture_set_jpeg_buffer(). */
static uint8_t *s_jpeg_buf = NULL;
static size_t s_jpeg_buf_size = 0;
static size_t s_jpeg_last_size = 0; /* bytes of the last successful JPEG capture */

bool safir_capture_last_jpeg(const uint8_t **data, size_t *size) {
    if (!s_jpeg_buf || s_jpeg_last_size == 0) return false;
    *data = s_jpeg_buf;
    *size = s_jpeg_last_size;
    return true;
}

void safir_capture_set_jpeg_buffer(void *buf, size_t size) {
    s_jpeg_buf = (uint8_t *)buf;
    s_jpeg_buf_size = size;
}

static u64 s_caps_ticks = 0, s_decode_ticks = 0;
static bool s_decode = true;

void safir_capture_set_decode(bool on) { s_decode = on; }

void safir_capture_last_times(u32 *caps_ms, u32 *decode_ms) {
    if (caps_ms) *caps_ms = (u32)(armTicksToNs(s_caps_ticks) / 1000000ULL);
    if (decode_ms) *decode_ms = (u32)(armTicksToNs(s_decode_ticks) / 1000000ULL);
}

static Result capture_jpeg(uint8_t *out_gray, SafirRect rect, ViLayerStack stack, u64 timeout_ns) {
    if (hosversionBefore(10, 0, 0)) return MAKERESULT(0x1FF, 12);
    if (!s_jpeg_buf || s_jpeg_buf_size == 0) return MAKERESULT(0x1FF, 10); /* no JPEG buffer */
    u64 jpeg_size = 0;
    s_jpeg_last_size = 0;
    const u64 t0 = armGetSystemTick();
    Result rc = capsscCaptureJpegScreenShot(&jpeg_size, s_jpeg_buf, s_jpeg_buf_size, stack, (s64)timeout_ns);
    const u64 t1 = armGetSystemTick();
    s_caps_ticks += t1 - t0;
    if (R_SUCCEEDED(rc)) {
        bool size_ok = jpeg_size > 0 && jpeg_size <= s_jpeg_buf_size;
        int d = !size_ok ? SAFIR_JPEG_E_ARG
                : out_gray && s_decode ? safir_jpeg_crop_gray(s_jpeg_buf, (size_t)jpeg_size, rect, out_gray, NULL, NULL)
                           : 0; /* JPEG only (cloud OCR): no decode */
        s_decode_ticks += armGetSystemTick() - t1;
        if (d != 0) rc = MAKERESULT(0x1FF, 11); /* JPEG decode failed */
        else s_jpeg_last_size = (size_t)jpeg_size;
    }
    return rc;
}

/* Instant scans: a JPEG screenshot into buf, no decode and no stale-retake bookkeeping (the
 * foreground scan's "same as last" check must not see the background polls). Screenshot
 * layer stack first, then Default. */
/* caps:sc: one session for the overlay's life. A session opened per capture failed every
 * capture with 2206-0820 (console 2026-12-07), so it is held as before. safir_caps_hold() runs in
 * initServices and again before a capture if that failed (2021-0003 = sys-botbase had the only
 * free session at that moment). libtesla closes its sm session after initServices(), so a later
 * open takes sm itself (else 2001-0114, invalid handle). */
static bool s_caps_held = false;
/* In initServices, inside libtesla's sm session: a plain open, exactly as v0.31 did. */
Result safir_caps_hold(void) {
    if (s_caps_held) return 0;
    Result rc = capsscInitialize();
    s_caps_held = R_SUCCEEDED(rc);
    return rc;
}
/* Later (the open at start failed): sm is closed by then, so take it for the open. */
static Result caps_hold_late(void) {
    if (s_caps_held) return 0;
    Result rc = smInitialize();
    if (R_FAILED(rc)) return rc;
    rc = capsscInitialize();
    smExit();
    s_caps_held = R_SUCCEEDED(rc);
    return rc;
}
void safir_caps_release(void) {
    if (s_caps_held) capsscExit();
    s_caps_held = false;
}
static Result caps_open(void) { return caps_hold_late(); }
static void caps_close(void) {}

static Result capture_jpeg_only_body(void *buf, size_t cap, size_t *out_size);
Result safir_capture_jpeg_only(void *buf, size_t cap, size_t *out_size) {
    if (out_size) *out_size = 0;
    Result rc = caps_open();
    if (R_FAILED(rc)) return rc;
    rc = capture_jpeg_only_body(buf, cap, out_size);
    caps_close();
    return rc;
}

static Result capture_jpeg_only_body(void *buf, size_t cap, size_t *out_size) {
    if (out_size) *out_size = 0;
    if (!buf || cap == 0) return MAKERESULT(0x1FF, 10);
    if (hosversionBefore(10, 0, 0)) return MAKERESULT(0x1FF, 12);
    u64 size = 0;
    Result rc = capsscCaptureJpegScreenShot(&size, buf, cap, ViLayerStack_Screenshot, 1000000000LL);
    if (R_FAILED(rc)) rc = capsscCaptureJpegScreenShot(&size, buf, cap, ViLayerStack_Default, 1000000000LL);
    if (R_SUCCEEDED(rc) && (size == 0 || size > cap)) rc = MAKERESULT(0x1FF, 11);
    if (R_SUCCEEDED(rc) && out_size) *out_size = (size_t)size;
    return rc;
}

static char s_capture_diag[192] = "";
static int s_good_attempt = -1; /* attempt that last succeeded; tried first next time */

/* Stale screenshots (console 2026-11-08, events.log): after switching games, the first caps:sc JPEG was
 * byte-identical to the previous scan's, taken five minutes earlier in the other game. A capture equal
 * to the previous one is therefore taken again from the other layer stack after two frames. */
static uint32_t s_prev_fp = 0;
static size_t s_prev_size = 0;
static char s_stale_note[96] = "";

const char *safir_capture_stale_note(void) { return s_stale_note; }

static uint32_t jpeg_fp(void) {
    uint32_t fp = 2166136261u; /* FNV-1a, as main_ovl.cpp logs it */
    for (size_t i = 0; i < s_jpeg_last_size; ++i) fp = (fp ^ s_jpeg_buf[i]) * 16777619u;
    return fp;
}

/* After a successful JPEG capture on `stack`: retake an identical one from the other stack. */
static void recapture_if_stale(uint8_t *out_gray, SafirRect rect, ViLayerStack stack) {
    s_stale_note[0] = '\0';
    if (!s_jpeg_last_size) return;
    uint32_t fp = jpeg_fp();
    size_t size = s_jpeg_last_size;
    if (size == s_prev_size && fp == s_prev_fp) {
        const ViLayerStack other = stack == ViLayerStack_Screenshot ? ViLayerStack_Default : ViLayerStack_Screenshot;
        svcSleepThread(33000000LL); /* two frames */
        Result rc = capture_jpeg(out_gray, rect, other, 1000000000ULL);
        uint32_t fp2 = R_SUCCEEDED(rc) ? jpeg_fp() : 0;
        if (R_SUCCEEDED(rc) && (s_jpeg_last_size != size || fp2 != fp)) {
            snprintf(s_stale_note, sizeof(s_stale_note), "same as last (%08x): retaken from the %s stack, %08x",
                     (unsigned)fp, other == ViLayerStack_Default ? "Default" : "Screenshot", (unsigned)fp2);
            fp = fp2;
            size = s_jpeg_last_size;
        } else {
            if (R_FAILED(rc)) (void)capture_jpeg(out_gray, rect, stack, 1000000000ULL); /* the buffer was overwritten */
            snprintf(s_stale_note, sizeof(s_stale_note), "same as last (%08x): %s stack %s", (unsigned)fp,
                     other == ViLayerStack_Default ? "Default" : "Screenshot",
                     R_SUCCEEDED(rc) ? "gave the same picture (screen unchanged)" : "failed");
            fp = s_jpeg_last_size ? jpeg_fp() : fp;
            size = s_jpeg_last_size;
        }
    }
    s_prev_fp = fp;
    s_prev_size = size;
}

const char *safir_capture_last_diag(void) {
    return s_capture_diag;
}

/*
 * The raw-screenshot stream needs debug mode: on retail units it fails with 2206-0820
 * (seen on HOS 22.5.0). The JPEG screenshot call works without it, so it goes first;
 * the raw stream stays as a last resort. The attempt that works is remembered, and
 * every result code is recorded for the UI. In the diag, 2511-xxxx codes are safir's
 * own: 0010 no JPEG buffer (heap OOM), 0011 JPEG decode error, 0012 firmware < 10.0.0.
 */
static Result capture_crop_body(uint8_t *out_gray, SafirRect rect, u64 timeout_ns);
Result safir_capture_crop_grayscale(uint8_t *out_gray, SafirRect rect, u64 timeout_ns) {
    Result rc = caps_open();
    if (R_FAILED(rc)) {
        snprintf(s_capture_diag, sizeof(s_capture_diag), "caps:sc=%04u-%04u%s", 2000u + R_MODULE(rc), R_DESCRIPTION(rc),
                 rc == MAKERESULT(21, 3) ? " (busy: another program holds the screenshot service, e.g. sys-botbase)" : "");
        return rc;
    }
    rc = capture_crop_body(out_gray, rect, timeout_ns);
    caps_close();
    return rc;
}

static Result capture_crop_body(uint8_t *out_gray, SafirRect rect, u64 timeout_ns) {
    if (!out_gray || rect.w == 0 || rect.h == 0) return MAKERESULT(0x1FF, 1);
    if ((u32)rect.x + rect.w > 1280 || (u32)rect.y + rect.h > 720) return MAKERESULT(0x1FF, 2);

    static const struct { bool jpeg; ViLayerStack stack; const char *name; u64 timeout_ns; } attempts[] = {
        { true,  ViLayerStack_Screenshot, "JpgShot", 1000000000ULL },
        { true,  ViLayerStack_Default,    "JpgDef",  1000000000ULL },
        { false, ViLayerStack_Default,    "Raw",     0 },            /* debug-mode units only */
    };
    const int n = (int)(sizeof(attempts) / sizeof(attempts[0]));

    size_t used = 0;
    s_capture_diag[0] = '\0';
    s_caps_ticks = s_decode_ticks = 0;
    Result last = MAKERESULT(0x1FF, 5);
    for (int k = -1; k < n; ++k) {
        int i = (k < 0) ? s_good_attempt : k;
        if (i < 0 || (k >= 0 && i == s_good_attempt)) continue;
        u64 t = attempts[i].timeout_ns ? attempts[i].timeout_ns : timeout_ns;
        Result rc = attempts[i].jpeg ? capture_jpeg(out_gray, rect, attempts[i].stack, t)
                                     : capture_once(out_gray, rect, attempts[i].stack, t);
        if (R_SUCCEEDED(rc)) {
            s_good_attempt = i;
            if (attempts[i].jpeg) recapture_if_stale(out_gray, rect, attempts[i].stack);
            if (used < sizeof(s_capture_diag)) {
                snprintf(s_capture_diag + used, sizeof(s_capture_diag) - used, "ok:%s", attempts[i].name);
            }
            return 0;
        }
        last = rc;
        if (used < sizeof(s_capture_diag)) {
            int w = snprintf(s_capture_diag + used, sizeof(s_capture_diag) - used, "%s=%04u-%04u ",
                             attempts[i].name, 2000u + R_MODULE(rc), R_DESCRIPTION(rc));
            if (w > 0) used += (size_t)w;
        }
    }
    s_good_attempt = -1;
    return last;
}

#endif
