#if defined(__SWITCH__)
#define TESLA_INIT_IMPL
#include <tesla.hpp>
#include <switch.h>

/*
 * NOTE (audit 2026-11-04): nx-ovlloader hands the overlay its heap through the
 * homebrew ABI heap override, and libnx uses that override instead of
 * __nx_heap_size. The value below is therefore ignored under nx-ovlloader; it is
 * kept only so a stand-alone launch does not grab all remaining memory.
 */
extern "C" {
    size_t __nx_heap_size = 0x140000;
}

#include "mock_libnx.h"
#include "safir_dict.h"
#include "safir_ocr.h"
#include "safir_ledger.h"
#include "safir_crop.h"
#include "games_ini.h"
#include "safir_text.h"
#include "safir_prescan.h"
#include "safir_region_suggest.h"
#include "safir_anki.h"
#include "anki_net.h"
#include "safir_hook.h"
#include "safir_hook_layout.h"
#include "safir_pitch.h"
#include "fix_net.h"
#include "dict_update.h"
#include "safir_version.h"
#include "safir_js.h"
#include "text_hook.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <cstdarg>
#include <cctype>
#include <algorithm>
#include <climits>
#include <sys/stat.h>
#include <string>
#include <vector>
#include <atomic>

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

static SafirDict s_switch_dict;
static const char *kGamesIniPath = "sdmc:/config/safir/games.ini";
static u64 s_title_id = 0;      /* the running game, read again every time the overlay opens */
static bool s_region_known = false;
static SafirOcrBackend *s_switch_ocr = nullptr;
/* The model block choose_ocr_model attached to POOL_OCR_WEIGHTS (not with share_popup_memory). */
static uint8_t *s_ocr_block = nullptr;
static size_t s_ocr_block_cap = 0;

/* The model's memory for a screenshot JPEG. With the Small model the lent area (blob .. queue)
 * is only ~426 KB, and caps:sc refuses a JPEG buffer below 0x80000 bytes with 2206-0820
 * (console 2026-12-07). The block was sized for 512 KB, so when the lent area ends at the
 * pool's top, the free tail of the block is lent too. */
static void *lend_model_memory(size_t *bytes) {
    size_t n = 0;
    uint8_t *p = (uint8_t *)safir_ocr_vocr_lend_weights(s_switch_ocr, &n);
    if (p && s_ocr_block && p >= s_ocr_block && p + n == s_ocr_block + safir_pool_used(POOL_OCR_WEIGHTS) &&
        p + n <= s_ocr_block + s_ocr_block_cap)
        n = (size_t)(s_ocr_block + s_ocr_block_cap - p);
    if (bytes) *bytes = n;
    return p;
}
static bool s_dict_loaded = false;
static bool s_ocr_loaded = false;
static bool s_assets_probed = false;

/* What a scan captures: the full screen, or the games.ini region for this title. Owned
 * here (refresh_game_region). */
static SafirRect s_scan_rect = { 0, 0, 1280, 720 };
static Result s_rc_pminfo = 0;
/* Heap a scan needs: only the 640x360 grey crop (225 KB), allocated while the scan runs.
 * The caps:sc JPEG (up to ~500 KB) is written into the OCR model's own memory, which the
 * model lends out and re-reads from the SD card afterwards (safir_ocr_vocr_lend_weights).
 * Keeping a 742 KB screenshot block on the heap is what starved the popup's fonts under
 * the default 4 MB nx-ovlloader heap. */
static uint8_t *s_capture_block = nullptr;
static const size_t kFrameCropBytes = 640u * 360u;
static const size_t kCaptureBlockBytes = kFrameCropBytes;
static u32 s_ocr_load_ms = 0;   /* model read + self-test, for the status line */
static u32 s_last_scan_ms = 0;  /* capture + OCR + lookup of the last scan */
static u32 s_reload_ms = 0;     /* re-reading the OCR model after the capture borrowed its memory */

static char s_dict_status[160] = "Dict: not loaded yet";
static char s_region_status[160] = "";
static char s_ocr_status[160]  = "OCR: not loaded yet";
static char s_pill[192] = "";      /* status pill at the top of the screen */
static char s_detail[768] = "";    /* explanation box shown when a scan finds nothing */

/* Words of the last scan, segmented left to right by longest dictionary match (with
 * deinflection), with their screen boxes for touch and popup placement. Heap (std::vector)
 * is fine here: main_ovl.cpp is the heap owner. The full entry list of a word is looked up
 * only when it is selected (load_entries). */
struct ScanWord {
    std::string surface;   /* as it appears on screen, e.g. 食べさせられなかった */
    unsigned line;
    uint16_t char_start, char_count;
    s32 x0, y0, x1, y1;    /* union of the word's character boxes, screen pixels (1280x720) */
};
static std::vector<ScanWord> s_scan_words;
/* The recognized lines (codepoints), for the context strip and for lookups on selection. */
static std::vector<std::vector<uint32_t>> s_scan_lines;
/* Screen box of every recognized line (x0, y0, x1, y1), so the popup can avoid the text. */
static s32 s_line_box[SAFIR_MAX_LINES_PER_BOX][4];
static unsigned s_line_box_n = 0;
static const size_t kMaxScanWords = 96;

/* Frames left to draw a fully transparent layer before capturing. libtesla adds its
 * layer to the Screenshot layer stack, so a capture taken while the panel is drawn
 * contains the panel itself over the left 448 px of the game. */
static int s_capture_countdown = 0;
static const int kBlankFramesBeforeCapture = 4;
/* First scan after the overlay opens: was 8 frames (a capture during the focus change was
 * suspected for the failures right after opening), now 4 like a rescan. A failed capture is
 * retried after 4 more frames (kRetryFrames), the time it used to wait anyway, so only the
 * scans that work get faster (~67 ms). */
static const int kFramesBeforeFirstCapture = 2;
static int s_capture_failures = 0;
/* Testers (Persona 5) had to close and reopen the overlay many times before a scan worked.
 * Failed captures are now retried here instead, frame-counted in update(): 4, 8, 15, 30, 30, 30
 * frames (about 1.9 s in all). An on-open scan that finds no text is retried once as well. */
static const int kMaxAutoRetries = 6;
static const int kRetryFrames[kMaxAutoRetries] = {4, 8, 15, 30, 30, 30};
static bool s_no_text = false;        /* the last scan captured fine but read no text */
static bool s_scan_is_on_show = false; /* the running scan was started by opening the overlay */
static bool s_no_text_retried = false;

/* Result of the current scan (~16 KB, off the stack). */
static SafirOcrResult s_ocr_res;
/* The last OCR's screenshot (FNV-1a fingerprint, size, region): a scan of the same picture
 * reuses s_ocr_res instead of decoding and recognizing it again (console 2026-11-25: an
 * unchanged menu took 1.1 s twice). */
static bool s_prev_ocr_ok = false;
static uint32_t s_prev_ocr_fp = 0;
static size_t s_prev_ocr_size = 0;
static SafirRect s_prev_ocr_rect;
static unsigned s_prev_ocr_scan = 0;
static bool s_same_picture = false; /* the last scan's screenshot equalled the scan before's */
/* A foreground scan is split around one drawn frame: the screenshot, then (after a frame that
 * shows "Scanning...") decoding, OCR and the dictionary. Without it the overlay showed nothing
 * for the whole scan. */
static bool s_scan_mid = false;
/* The last scan's whole screen at 1/8 scale (160x90 grey), for the textbox editor's map. */
static uint8_t s_scan_thumb[160 * 90];
static bool s_scan_thumb_ok = false;
static bool s_region_saved = false; /* the running game has a games.ini textbox */

/* Search order: both data folders, every accepted file name. */
static const char *s_asset_dirs[] = { "sdmc:/switch/safir/", "sdmc:/safir/" };
static const char *s_dict_names[] = { "dict.bin", "safir_dict.bin", "jmdict.bin" };
static const char *s_ocr_names[]  = { "VOCR6.2_S_w8.vocr", "ocr.vocr", "ocr", "model.vocr" };
/* The Normal model: about half the Small model's character errors, 1.19 MB instead of 0.82 MB. */
static const char *s_ocr_normal_names[] = { "VOCR6.2_N_w8g2.vocr", "VOCR6.2_N_w8.vocr" };
/* config.ini ocr_model: auto (Normal when the heap has room for it, else Small), small, normal. */
enum { OCR_MODEL_AUTO = 0, OCR_MODEL_SMALL = 1, OCR_MODEL_NORMAL = 2, OCR_MODEL_LARGE = 3 };
static int s_ocr_model_pref = OCR_MODEL_AUTO;
/* config.ini save_scans=1: keep each scan's screenshot (scan_1..4.jpg in sdmc:/switch/safir/). */
static bool s_save_scans = false;
/* Chosen at start-up (choose_ocr_model): the file, and the heap block POOL_OCR_WEIGHTS lives in,
 * sized to that model. The Switch build has no static weights pool (SAFIR_OCR_WEIGHTS_EXTERNAL). */
static char s_ocr_model_path[96] = "";
static const char *s_ocr_model_label = "none";
static char s_ocr_model_note[192] = "";
/* Backend and context next to the blob in the pool: about 4 KB (no dHash cache on the Switch). */
static const size_t kOcrContextBytes = (16 + 56) * 1024; /* backend + context + the 52 KB textspot8 blob */
static const char *s_spotter_name = "textspot8_t64n8c16_w8.vtsp";
static bool s_use_spotter = true; /* config.ini line_finder=textspot8 (default) | classic */
/* config.ini share_popup_memory=1: no heap block for the model. During a scan the popup is hidden
 * and its two framebuffers (0.5-1.2 MB) hold the screenshot JPEG and then the model; afterwards
 * they are cleared and the popup is drawn again. Saves the whole model block. */
static bool s_share_fb = false;
static bool s_share_fb_cfg = false; /* as config.ini says (s_share_fb may fall back to off) */
/* config.ini scan_on_open=0 (test only): opening takes no screenshot and does not lend the
 * framebuffers, to test whether Capture-button shots then contain the overlay. */
static bool s_scan_on_open_cfg = true;
static bool s_instant = false;      /* instant scans (config.ini instant_scan, Settings) */
static const size_t kJpegLendBytes = 512 * 1024; /* the caps:sc JPEG goes into the lent model memory */

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

/* Copy UTF-8 into dst without ever cutting a multi-byte character in half. */
static void copy_utf8_trunc(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && (((unsigned char)src[n]) & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Writes what the OCR actually saw, so a failed scan can be reproduced on a PC:
 *   sdmc:/switch/safir/debug_screen.jpg  the full caps:sc screenshot
 *   sdmc:/switch/safir/debug_crop.pgm    the 2x grey crop handed to the recognizer */
static void dump_debug_capture(const uint8_t *crop, uint16_t w, uint16_t h) {
    FILE *f = fopen("sdmc:/switch/safir/debug_crop.pgm", "wb");
    if (f) {
        fprintf(f, "P5\n%u %u\n255\n", (unsigned)w, (unsigned)h);
        fwrite(crop, 1, (size_t)w * h, f);
        fclose(f);
    }
    /* No debug_screen.jpg any more: the JPEG lives in the OCR model's memory during a
     * scan and is overwritten when the model is re-read. */
}

/* What the two-pass scan looked at, for bug reports: sdmc:/switch/safir/debug_scan.txt. */
static void write_scan_log(const SafirScanPlan *plan, unsigned lines_read) {
    FILE *f = fopen("sdmc:/switch/safir/debug_scan.txt", "w");
    if (!f) return;
    fprintf(f, "pass 1: %u candidate lines; pass 2: %u bands; %u Japanese lines read\n",
            (unsigned)plan->pass1_lines, (unsigned)plan->count, lines_read);
    for (unsigned j = 0; j < plan->count; ++j) {
        const SafirScanBlock *b = &plan->blocks[j];
        fprintf(f, "band %u: %ux%u at %u,%u, line %u px, scale %u, %s text\n", j, b->screen.w, b->screen.h,
                b->screen.x, b->screen.y, b->line_h, b->scale, b->dark ? "dark" : "light");
    }
    fprintf(f, "%s\n", safir_ocr_vocr_last_error());
    fclose(f);
}

/* Event log for bug reports: sdmc:/switch/safir/events.log, rewritten each time the overlay
 * loads. Records opens, closes, scan requests and what each scan read, to find why reopening
 * with the scan combo could show the previous scan (2026-11-05). At kMaxEvents lines the file
 * becomes events.prev.log and a new one starts, so a long session keeps its latest scans.
 * Main thread only; onHide() (which libtesla may call from its input thread) just counts. */
static unsigned s_event_lines = 0;
static const unsigned kMaxEvents = 400;
static bool s_event_started = false;
static u64 s_event_t0 = 0;
static u32 s_scan_no = 0;
static u32 s_hide_count = 0;
static int s_overlay_visible = 0; /* 1 while shown (set in onShow, cleared in onHide on input/main thread) */
static u32 s_hide_logged = 0;
static const char *kEventsPath = "sdmc:/switch/safir/events.log";
static const char *kEventsPrevPath = "sdmc:/switch/safir/events.prev.log";
/* Held open for the length of a scan (evlog_hold), so a scan's 10-20 lines cost one open.
 * Never left open between scans: a FILE still open when sdmc is unmounted crashes exit(). */
static FILE *s_event_file = nullptr;
static bool s_event_hold = false;
static void evlog_hold(bool hold) {
    s_event_hold = hold;
    if (!hold && s_event_file) {
        fclose(s_event_file);
        s_event_file = nullptr;
    }
}
static void evlog(const char *fmt, ...) {
    if (s_event_t0 == 0) s_event_t0 = armGetSystemTick();
    if (s_event_lines >= kMaxEvents) {
        if (s_event_file) { fclose(s_event_file); s_event_file = nullptr; }
        remove(kEventsPrevPath);
        rename(kEventsPath, kEventsPrevPath);
        s_event_lines = 0;
        s_event_started = false;
    }
    if (!s_event_started && s_event_lines == 0 && !s_event_file) {
        /* First line of this load: the last load's log (e.g. up to "restart") becomes events.prev.log. */
        remove(kEventsPrevPath);
        rename(kEventsPath, kEventsPrevPath);
    }
    FILE *f = s_event_file;
    if (!f) f = fopen(kEventsPath, s_event_started ? "a" : "w");
    if (!f) return;
    s_event_started = true;
    fprintf(f, "%8llu ms  ", (unsigned long long)(armTicksToNs(armGetSystemTick() - s_event_t0) / 1000000ULL));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    if (s_event_hold) s_event_file = f;
    else fclose(f);
    s_event_lines++;
}

/* Reads only the 64-byte header. Returns entry count, or -1 with *why set. */
static long probe_dict_header(const char *path, const char **why, uint16_t *flags = nullptr) {
    FILE *f = fopen(path, "rb");
    if (!f) { *why = "cannot open"; return -1; }
    SafirDictHeader hdr;
    size_t rd = fread(&hdr, sizeof(hdr), 1, f);
    fclose(f);
    if (rd != 1) { *why = "shorter than header"; return -1; }
    if (hdr.magic != SAFIR_DICT_MAGIC) { *why = "not a VNPD file"; return -1; }
    if (hdr.version != SAFIR_DICT_VERSION) { *why = "old VNPD version, repack"; return -1; }
    *why = nullptr;
    if (flags) *flags = hdr.flags;
    return (long)hdr.entry_count;
}

static bool file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

/* Which dictionary to use. A ranked pack (SAFIR_DICT_FLAG_RANKED, written by the current
 * tools/dict_packer.py) always wins over an older file, then the search order
 * (sdmc:/switch/safir/dict.bin first). The old rule, "most entries wins", picked a stale
 * unranked 896k-entry pack over the new 554k-entry one: は -> 破, が -> 駕. Files under
 * 1000 entries (test fixtures) are used only when nothing else is there. */
static void *s_page_cache = nullptr; /* allocated in initServices, before the framebuffers */
static const size_t kPageCacheBytes = 2 * SAFIR_L2_PAGE_SIZE; /* 64 KB: ~8x fewer SD reads per scan */

static void load_dictionary(void) {
    char best_path[96] = "";
    long best_score = -1;
    long best_entries = 0;
    uint16_t best_flags = 0;
    int valid = 0;
    char first_bad[160] = "";

    int order = 0;
    if (dict_update_version()) {
        const char *why = nullptr;
        best_entries = probe_dict_header(dict_update_path(false), &why, &best_flags);
        if (best_entries > 0) {
            snprintf(best_path, sizeof(best_path), "%s", dict_update_path(false));
            best_score = 10000;
            ++valid;
        }
    }
    for (size_t d = 0; d < ARRAY_LEN(s_asset_dirs); ++d) {
        for (size_t n = 0; n < ARRAY_LEN(s_dict_names); ++n, ++order) {
            char path[96];
            snprintf(path, sizeof(path), "%s%s", s_asset_dirs[d], s_dict_names[n]);
            if (!file_exists(path)) continue;
            const char *why = nullptr;
            uint16_t flags = 0;
            long entries = probe_dict_header(path, &why, &flags);
            if (entries < 0) {
                if (!first_bad[0]) snprintf(first_bad, sizeof(first_bad), "%s: %s", path, why);
                continue;
            }
            valid++;
            long score = (entries >= 1000 ? 2000 : 0) + ((flags & SAFIR_DICT_FLAG_RANKED) ? 1000 : 0) + (100 - order);
            if (score > best_score) {
                best_score = score;
                best_entries = entries;
                best_flags = flags;
                snprintf(best_path, sizeof(best_path), "%s", path);
            }
        }
    }

    if (best_score < 0) {
        if (first_bad[0]) {
            snprintf(s_dict_status, sizeof(s_dict_status), "Dict ERR %s", first_bad);
        } else {
            snprintf(s_dict_status, sizeof(s_dict_status),
                     "Dict ERR: no dict.bin in sdmc:/switch/safir/ or sdmc:/safir/");
        }
        return;
    }

    /* POOL_DICT_INDEX and POOL_UI_STATE belong to the dictionary alone; start clean. */
    safir_pool_reset(POOL_DICT_INDEX);
    safir_pool_reset(POOL_UI_STATE);
    if (!safir_dict_load_file(&s_switch_dict, best_path)) {
        snprintf(s_dict_status, sizeof(s_dict_status), "Dict ERR %s: %s", best_path, safir_dict_last_error());
        return;
    }
    s_dict_loaded = true;
    safir_dict_set_page_cache(&s_switch_dict, s_page_cache, s_page_cache ? kPageCacheBytes : 0);

    const char *extra = valid > 1 ? ", other dict files ignored" : "";
    if (best_entries < 1000) {
        snprintf(s_dict_status, sizeof(s_dict_status),
                 "Dict WARN: %s has only %ld entries (test fixture?)", best_path, best_entries);
    } else if (!(best_flags & SAFIR_DICT_FLAG_RANKED)) {
        snprintf(s_dict_status, sizeof(s_dict_status),
                 "Dict WARN: %s is an old unranked pack (%ld entries): copy the new dict.bin%s", best_path,
                 best_entries, extra);
    } else {
        snprintf(s_dict_status, sizeof(s_dict_status), "Dict OK: %s (%ld entries%s)", best_path, best_entries, extra);
    }
}

static void load_ocr_model(void) {
    const char *path = s_ocr_model_path;
    if (!path[0]) {
        snprintf(s_ocr_status, sizeof(s_ocr_status), "OCR ERR: %s",
                 s_ocr_model_note[0] ? s_ocr_model_note : "no OCR model in sdmc:/switch/safir/ or sdmc:/safir/");
        return;
    }

    /* POOL_OCR_WEIGHTS belongs to the local OCR backend alone; a failed earlier
     * attempt may have left partial allocations behind, so rebuild from scratch. */
    safir_pool_reset(POOL_OCR_WEIGHTS);
    safir_pool_reset(POOL_OCR_SCRATCH); /* the load-time self-test borrows scratch */
    /* No dHash cache: it fingerprints the scanned area at 9x8, and for a full-screen scan a
     * new dialogue line barely changes that, so every rescan returned the first result. */
    SafirOcrConfig ocr_cfg = {SAFIR_DECODER_GREEDY, 1, 0.5f, false};
    s_switch_ocr = safir_ocr_vocr_create(&ocr_cfg);
    if (!s_switch_ocr) {
        snprintf(s_ocr_status, sizeof(s_ocr_status), "OCR ERR: POOL_OCR_WEIGHTS OOM creating backend (cap %zu B)",
                 safir_pool_capacity(POOL_OCR_WEIGHTS));
        return;
    }
    /* The textspot8 line spotter (52 KB, next to the backend); without it the classic finder runs. */
    bool spot_ok = false;
    if (s_use_spotter) {
        char sp[96];
        for (size_t d = 0; d < ARRAY_LEN(s_asset_dirs) && !spot_ok; ++d) {
            snprintf(sp, sizeof(sp), "%s%s", s_asset_dirs[d], s_spotter_name);
            spot_ok = safir_ocr_vocr_load_spotter(sp);
        }
    }
    u64 t0 = armGetSystemTick();
    bool model_ok = safir_ocr_vocr_load_file(s_switch_ocr, path);
    s_ocr_load_ms = (u32)(armTicksToNs(armGetSystemTick() - t0) / 1000000ULL);
    if (!model_ok) {
        snprintf(s_ocr_status, sizeof(s_ocr_status), "OCR ERR %s: %s", path, safir_ocr_vocr_last_error());
        return;
    }
    s_ocr_loaded = true;
    if (safir_ocr_vocr_is_placeholder()) {
        snprintf(s_ocr_status, sizeof(s_ocr_status), "OCR WARN: %s is a synthetic test model (PLACEHOLDER)", path);
    } else if (safir_ocr_vocr_selftest_result() != 1) {
        /* The network ran but misread the built-in test line: likely a miscompiled
         * NEON path. Rebuild with -DVOCR_NO_NEON (see AUDIT) and report it. */
        snprintf(s_ocr_status, sizeof(s_ocr_status), "OCR WARN: self-test FAILED, results unreliable");
    } else {
        snprintf(s_ocr_status, sizeof(s_ocr_status), "OCR OK: VOCR6.2 %s, self-test pass, %u ms, lines: %s",
                 s_ocr_model_label, (unsigned)s_ocr_load_ms,
                 spot_ok ? "textspot8" : s_use_spotter ? "classic (textspot8 file missing)" : "classic");
    }
}

/* Allocated on the first frame, after libtesla has its framebuffers, so a tight
 * heap fails here (reported in the scan result) instead of crashing at startup. */
/* Largest block malloc can give right now (64 KB steps), for out-of-memory reports. */
/* Called through volatile pointers: GCC deletes a malloc() immediately followed by
 * free() and assumes it succeeded, which made this report "4096 KB free" on every console
 * and the popup always pick its largest size. */
static void *(*volatile s_probe_malloc)(size_t) = malloc;
static void (*volatile s_probe_free)(void *) = free;

static size_t largest_free_block(void) {
    size_t lo = 0, hi = 16u << 20; /* binary search, 16 KB resolution */
    while (hi - lo > 0x4000) {
        size_t mid = lo + (hi - lo) / 2;
        void *p = s_probe_malloc(mid);
        if (p) { s_probe_free(p); lo = mid; }
        else hi = mid;
    }
    return lo;
}

static char s_heap_note[160] = "";
static char s_res_note[96] = "";

/* Two RGBA4444 framebuffers, heights rounded up to 128 rows as libnx does. */
static size_t framebuffer_cost(unsigned w, unsigned h) {
    size_t row = ((size_t)w * 2 + 63) & ~(size_t)63;
    size_t rows = ((size_t)h + 127) & ~(size_t)127;
    return 2 * row * rows;
}

/* Runs in initServices, BEFORE libtesla allocates its framebuffers.
 *
 * The overlay no longer draws a whole-screen framebuffer that vi scales up (that was the
 * blur: 768x432 stretched to 1280x720). It draws a popup-sized layer at exactly one
 * framebuffer pixel per screen pixel and moves it next to the selected word. The popup
 * itself is small; a whole-screen layer at native resolution would need 3.9 MB, which is
 * what made the old approach trade sharpness for memory. 640x384: 0.98 MB, 768x384: 1.18 MB. */
static int s_forced_popup_width = 0; /* popup_width from config.ini; 0 = automatic */

static char s_mem_head[256] = "";
static size_t s_free_at_start = 0; /* largest free block before the framebuffers (KB in the notes) */

/* nv transfer memory for the framebuffers (256 KB, allocated after the popup is chosen) plus
 * libtesla's and our own small allocations, plus ~150 KB of margin: with 416 KB a 768 px popup
 * left only 16 KB free at a scan's peak on the console (2026-12-07; 576 KB: 640 px, 224 KB). */
static const size_t kPopupReserve = 576 * 1024;

static void choose_popup_size(void) {
    /* At the peak of a scan the heap holds the framebuffers, the 742 KB capture block and
     * the C++ state; between scans, the framebuffers and the glyph cache (256 KB budget).
     * The first size whose peak still leaves kPopupReserve free wins. With the default 4 MB
     * nx-ovlloader heap about 2 MB is left for the overlay: 640x384. */
    static const unsigned sizes[][2] = { { 768, 384 }, { 704, 384 }, { 640, 384 }, { 576, 384 }, { 576, 256 }, { 512, 256 } };
    s_free_at_start = largest_free_block();
    unsigned pw = 512, ph = 256;
    if (s_forced_popup_width) {
        pw = (unsigned)s_forced_popup_width;
        ph = 384;
    } else {
        for (const auto &sz : sizes) {
            if (framebuffer_cost(sz[0], sz[1]) + kCaptureBlockBytes + kPopupReserve <= s_free_at_start) {
                pw = sz[0];
                ph = sz[1];
                break;
            }
        }
    }
    tsl::cfg::FloatingLayer = true;
    tsl::cfg::FullScreenFbWidth = (u16)pw;
    tsl::cfg::FullScreenFbHeight = (u16)ph;
    snprintf(s_res_note, sizeof(s_res_note), "Popup %ux%u (%s), heap %zu KB free at start", pw, ph,
             s_forced_popup_width ? "config" : "auto", s_free_at_start / 1024);
}

/* For bug reports: what the overlay had to work with on this console. Written after
 * choose_shared_model, so the model line is there in shared mode too. */
static void write_memory_log_head(void) {
    snprintf(s_mem_head, sizeof(s_mem_head), "%s\n%s\ncapture block %zu KB, framebuffers %zu KB, reserve %zu KB\n",
             s_res_note, s_ocr_model_note, kCaptureBlockBytes / 1024,
             framebuffer_cost(tsl::cfg::FullScreenFbWidth, tsl::cfg::FullScreenFbHeight) / 1024, kPopupReserve / 1024);
    FILE *f = fopen("sdmc:/switch/safir/memory.log", "w");
    if (f) {
        fputs(s_mem_head, f);
        fclose(f);
    }
}

/* First model file found under any data folder; size in *bytes. */
static bool find_model_file(const char *const *names, size_t n_names, char *path, size_t cap, size_t *bytes) {
    for (size_t d = 0; d < ARRAY_LEN(s_asset_dirs); ++d) {
        for (size_t n = 0; n < n_names; ++n) {
            snprintf(path, cap, "%s%s", s_asset_dirs[d], names[n]);
            struct stat st;
            if (stat(path, &st) == 0 && st.st_size > 80) {
                *bytes = (size_t)st.st_size;
                return true;
            }
        }
    }
    path[0] = '\0';
    return false;
}

/* share_popup_memory=1, after choose_popup_size: Normal when the framebuffers hold it (and the
 * JPEG), else Small. */
static void choose_shared_model(void) {
    if (!s_share_fb) return;
    const size_t fb = framebuffer_cost(tsl::cfg::FullScreenFbWidth, tsl::cfg::FullScreenFbHeight);
    char npath[96], spath[96];
    size_t nbytes = 0, sbytes = 0;
    bool have_n = s_ocr_model_pref != OCR_MODEL_SMALL &&
                  find_model_file(s_ocr_normal_names, ARRAY_LEN(s_ocr_normal_names), npath, sizeof(npath), &nbytes);
    bool have_s = find_model_file(s_ocr_names, ARRAY_LEN(s_ocr_names), spath, sizeof(spath), &sbytes);
    size_t need_n = have_n ? safir_ocr_vocr_weights_bytes(npath) : 0;
    size_t need_s = have_s ? safir_ocr_vocr_weights_bytes(spath) : 0;
    if (need_n && need_n < kJpegLendBytes) need_n = kJpegLendBytes;
    if (need_s && need_s < kJpegLendBytes) need_s = kJpegLendBytes;
    const char *path = nullptr, *label = "none";
    size_t need = 0;
    if (need_n && (s_ocr_model_pref == OCR_MODEL_NORMAL || need_n <= fb)) {
        path = npath; label = "Normal"; need = need_n;
    } else if (need_s && need_s <= fb) {
        path = spath; label = "Small"; need = need_s;
    }
    if (!path) {
        s_ocr_model_path[0] = '\0';
        snprintf(s_ocr_model_note, sizeof(s_ocr_model_note),
                 "no OCR model fits the popup's %zu KB (share_popup_memory=1: use a wider popup)", fb / 1024);
        return;
    }
    copy_utf8_trunc(s_ocr_model_path, sizeof(s_ocr_model_path), path);
    s_ocr_model_label = label;
    snprintf(s_ocr_model_note, sizeof(s_ocr_model_note),
             "OCR model %s (%zu KB during scans, in the popup's %zu KB; %s)", label, need / 1024, fb / 1024,
             s_share_fb_cfg ? "share_popup_memory=1" : "auto: no room for a model block");
}

/* Runs in initServices FIRST, before every other long-lived block and the framebuffers:
 * takes one heap block sized to the chosen model and hands it to POOL_OCR_WEIGHTS, so the
 * model never fragments the heap and .bss holds no model memory at all.
 * auto takes Normal only when, after it, the heap still has room for the page cache, the
 * glyph cache, a 640x384 popup, the capture block and the reserve (as choose_popup_size
 * counts them); otherwise Small. normal takes Normal whenever it can be allocated (the
 * popup then shrinks to what is left). */
static void choose_ocr_model(size_t later_blocks) {
    // Large requires its own block. Keep room for capture, later allocations and the chosen popup.
    if (s_ocr_model_pref == OCR_MODEL_LARGE && !s_share_fb && !s_instant) {
        static const char *names[] = { "VOCR6.2_L_w8_2l.vocr" };
        char path[96];
        size_t bytes = 0;
        if (find_model_file(names, ARRAY_LEN(names), path, sizeof(path), &bytes) && bytes == 2475680) {
            const size_t weights = safir_ocr_vocr_weights_bytes(path);
            const size_t cap = (weights + kOcrContextBytes + 15) & ~(size_t)15;
            const size_t room = later_blocks + kCaptureBlockBytes + kPopupReserve +
                                framebuffer_cost(s_forced_popup_width ? s_forced_popup_width : 640, 384);
            if (weights && cap + room <= largest_free_block()) {
                void *mem = aligned_alloc(16, cap);
                if (mem && safir_pool_attach(POOL_OCR_WEIGHTS, mem, cap)) {
                    s_ocr_block = (uint8_t *)mem;
                    s_ocr_block_cap = cap;
                    copy_utf8_trunc(s_ocr_model_path, sizeof(s_ocr_model_path), path);
                    s_ocr_model_label = "Large";
                    snprintf(s_ocr_model_note, sizeof(s_ocr_model_note), "OCR model Large (%zu KB)", weights / 1024);
                    return;
                }
                free(mem);
            }
        }
    }
    if (s_share_fb) {
        /* The model goes into the framebuffers during scans (choose_shared_model picks it once the
         * popup size is known); only the backend and its context need heap. */
        void *mem = aligned_alloc(16, kOcrContextBytes);
        if (mem && safir_pool_attach(POOL_OCR_WEIGHTS, mem, kOcrContextBytes)) return;
        free(mem);
        s_share_fb = false; /* fall back to a model block on the heap */
    }
    char npath[96], spath[96];
    size_t nbytes = 0, sbytes = 0;
    bool have_n = s_ocr_model_pref != OCR_MODEL_SMALL &&
                  find_model_file(s_ocr_normal_names, ARRAY_LEN(s_ocr_normal_names), npath, sizeof(npath), &nbytes);
    bool have_s = find_model_file(s_ocr_names, ARRAY_LEN(s_ocr_names), spath, sizeof(spath), &sbytes);
    /* What the model really takes: without its output head (streamed from the SD card, about half
     * the file), but at least the screenshot JPEG that is written into the same memory. */
    if (have_n) {
        size_t w = safir_ocr_vocr_weights_bytes(npath);
        if (w) nbytes = w < kJpegLendBytes ? kJpegLendBytes : w;
    }
    if (have_s) {
        size_t w = safir_ocr_vocr_weights_bytes(spath);
        if (w) sbytes = w < kJpegLendBytes ? kJpegLendBytes : w;
    }
    const size_t free0 = largest_free_block();
    /* auto: Normal in its own block when a scan still fits beside it with the smallest popup
     * (512x256), plus 128 KB (console 2026-12-06: 1216 KB free at start with Normal and the
     * hooks, and every scan after the first found no capture block). */
    const size_t after = later_blocks + framebuffer_cost(512, 256) + kCaptureBlockBytes + (416 + 128) * 1024;
    /* Else Normal shared: no model block, the model goes into a popup of at least 576x384
     * (884 KB of framebuffers) during scans. The model is re-read after every scan either way,
     * so this costs no time; it rules out instant scans. */
    const size_t shared_after = later_blocks + framebuffer_cost(576, 384) + kCaptureBlockBytes + 416 * 1024;
    const char *why = "";
    struct Cand { const char *path; size_t bytes; const char *label; } cands[2];
    int nc = 0;
    if (have_n) {
        if (s_ocr_model_pref == OCR_MODEL_NORMAL || nbytes + kOcrContextBytes + after <= free0) {
            cands[nc++] = { npath, nbytes, "Normal" };
        } else if (!s_instant && kOcrContextBytes + shared_after <= free0) {
            void *mem = aligned_alloc(16, kOcrContextBytes);
            if (mem && safir_pool_attach(POOL_OCR_WEIGHTS, mem, kOcrContextBytes)) {
                s_share_fb = true; /* choose_shared_model picks Normal (or Small) once the popup is known */
                return;
            }
            free(mem);
            why = ", Normal skipped: not enough memory (Small is used)";
        } else {
            why = s_instant ? ", Normal skipped: not enough memory with instant scan on (Small is used)"
                            : ", Normal skipped: not enough memory (Small is used)";
        }
    } else if (s_ocr_model_pref != OCR_MODEL_SMALL) {
        why = ", no VOCR6.2_N_w8g2.vocr found";
    }
    if (have_s) cands[nc++] = { spath, sbytes, "Small" };
    for (int i = 0; i < nc; ++i) {
        size_t cap = (cands[i].bytes + kOcrContextBytes + 15) & ~(size_t)15;
        void *mem = aligned_alloc(16, cap);
        if (!mem) continue;
        if (!safir_pool_attach(POOL_OCR_WEIGHTS, mem, cap)) { free(mem); continue; }
        s_ocr_block = (uint8_t *)mem;
        s_ocr_block_cap = cap;
        copy_utf8_trunc(s_ocr_model_path, sizeof(s_ocr_model_path), cands[i].path);
        s_ocr_model_label = cands[i].label;
        snprintf(s_ocr_model_note, sizeof(s_ocr_model_note), "OCR model %s (%zu KB, ocr_model=%s)%s", cands[i].label,
                 cands[i].bytes / 1024,
                 s_ocr_model_pref == OCR_MODEL_SMALL ? "small" : s_ocr_model_pref == OCR_MODEL_NORMAL ? "normal" : s_ocr_model_pref == OCR_MODEL_LARGE ? "large" : "auto",
                 (i > 0 && have_n && s_ocr_model_pref != OCR_MODEL_SMALL && !why[0])
                     ? ", Normal did not fit in memory" : why);
        return;
    }
    snprintf(s_ocr_model_note, sizeof(s_ocr_model_note), nc ? "no memory for the OCR model (%zu KB free)"
                                                             : "no OCR model in sdmc:/switch/safir/ (%zu KB free)",
             free0 / 1024);
}

/* Lowest "largest free block" seen at a scan's peak, written to memory.log when it drops,
 * so a report shows how close the overlay came to running out (not just the start). */
static size_t s_low_free = 0;
static void note_heap_low(const char *when) {
    size_t f = largest_free_block();
    if (s_low_free != 0 && f >= s_low_free) return;
    s_low_free = f;
    FILE *fp = fopen("sdmc:/switch/safir/memory.log", "w");
    if (fp) {
        fprintf(fp, "%slowest free during scans: %zu KB (scan #%u, %s)\n", s_mem_head, f / 1024, (unsigned)s_scan_no,
                when);
        fclose(fp);
    }
}

/* Instant scans (config.ini instant_scan=1, Settings "Instant scan"): a background thread
 * polls the screen while the overlay is hidden and runs the scan when new text has settled
 * (include/safir_prescan.h). It has no screenshot buffer of its own (the 4 MB heap has no
 * room for one): while Safir is hidden nothing reads the OCR model, so each poll captures into
 * the model's memory (safir_ocr_vocr_lend_weights), and the model is re-read from the SD card
 * only when new text is scanned. Off by default. */
static const size_t kPrescanStackBytes = 0x10000;
static Mutex s_engine_mx;                        /* scan state: UI thread vs. the prescan thread */
static volatile bool s_pre_fg = true;            /* overlay shown (it starts shown): the thread stands down */
static volatile bool s_pre_quit = false;
static bool s_pre_started = false;
static Thread s_pre_thread;
static UEvent s_pre_wake;
/* Heap, only while instant scans are on (.bss is paid for even when they are off). */
struct PrescanState {
    SafirPrescan det;
    uint8_t thumb[SAFIR_THUMB_MAX];
};
static PrescanState *s_pre_state = nullptr;
#define s_pre (s_pre_state->det)
#define s_pre_thumb (s_pre_state->thumb)
static volatile bool s_pre_ready = false;        /* s_scan_words hold a pre-scan of the screen */
static u64 s_pre_title = 0;
static u32 s_pre_polls = 0, s_pre_fails = 0;

static u64 now_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000ULL; }

/* The capture block exists only between acquire and release, inside run_scan_now(). */
static bool acquire_capture_buffers(void) {
    if (!s_capture_block) s_capture_block = (uint8_t *)malloc(kCaptureBlockBytes);
    if (!s_capture_block) {
        snprintf(s_heap_note, sizeof(s_heap_note), "Out of memory: a scan needs %zu KB, largest free block %zu KB (%s)",
                 kCaptureBlockBytes / 1024, largest_free_block() / 1024, s_res_note);
        return false;
    }
    s_heap_note[0] = '\0';
    return true;
}

static void release_capture_buffers(void) {
    safir_capture_set_jpeg_buffer(nullptr, 0);
    free(s_capture_block);
    s_capture_block = nullptr;
}

static void load_assets_if_needed(void) {
    if (!s_dict_loaded) load_dictionary();
    if (!s_ocr_loaded && !s_share_fb) load_ocr_model(); /* shared: only inside a scan */
    s_assets_probed = true;
}

static void set_pill(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_pill(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_pill, sizeof(s_pill), fmt, ap);
    va_end(ap);
}

/* Frees everything the previous scan and popup held, so the capture block (742 KB) finds
 * one contiguous free region: glyph bitmaps, word list, lines. */
static void release_scan_state(void);

/* Recognized lines -> s_scan_lines, line boxes and dictionary words.
 * Returns the number of characters. */
static unsigned collect_scan_words(const SafirOcrResult &ocr_res, unsigned nlines) {
    unsigned total_chars = 0;
    s_scan_lines.clear();
    for (unsigned l = 0; l < nlines; ++l) {
        const SafirTextLine *tl = &ocr_res.lines[l];
        total_chars += tl->char_count;
        {
            char txt[SAFIR_MAX_CHARS_PER_LINE * 4 + 1];
            safir_text_line_to_utf8(tl, txt, sizeof(txt));
            evlog("scan #%u: line %u \"%s\"", (unsigned)s_scan_no, l, txt);
        }
        std::vector<uint32_t> cps(tl->char_count);
        s32 lb[4] = { INT32_MAX, INT32_MAX, 0, 0 };
        for (uint16_t k = 0; k < tl->char_count; ++k) {
            cps[k] = tl->chars[k].codepoint;
            const SafirRect &b = tl->chars[k].screen_box;
            lb[0] = std::min<s32>(lb[0], b.x);
            lb[1] = std::min<s32>(lb[1], b.y);
            lb[2] = std::max<s32>(lb[2], b.x + b.w);
            lb[3] = std::max<s32>(lb[3], b.y + b.h);
        }
        s_scan_lines.push_back(std::move(cps));
        if (s_line_box_n < SAFIR_MAX_LINES_PER_BOX) { /* indexed like the lines (ScanWord::line) */
            if (tl->char_count == 0) lb[0] = lb[1] = lb[2] = lb[3] = 0;
            memcpy(s_line_box[s_line_box_n++], lb, sizeof(lb));
        }
        if (!s_dict_loaded) continue;
        /* Frequency-cost word split of the whole line (safir_dict_segment_line): kana grammar
         * splits into its common words (な|の|か) instead of a rare long reading match (七日).
         * Characters no word covers (punctuation, names, OCR noise) are skipped. Index only:
         * the entry itself is read when a word is selected (load_entries). */
        static uint16_t seg_start[SAFIR_MAX_CHARS_PER_LINE], seg_len[SAFIR_MAX_CHARS_PER_LINE];
        const size_t nseg = safir_dict_segment_line(&s_switch_dict, tl, seg_start, seg_len, SAFIR_MAX_CHARS_PER_LINE);
        for (size_t s = 0; s < nseg && s_scan_words.size() < kMaxScanWords; ++s) {
            const uint16_t i = seg_start[s];
            uint16_t m = seg_len[s];
            if (i >= tl->char_count || m == 0) continue;
            if (m > tl->char_count - i) m = (uint16_t)(tl->char_count - i);
            SafirTextLine piece;
            memset(&piece, 0, sizeof(piece));
            memcpy(piece.chars, &tl->chars[i], (size_t)m * sizeof(SafirCharBox));
            piece.char_count = m;
            char surface[SAFIR_MAX_CHARS_PER_LINE * 4 + 1];
            safir_text_line_to_utf8(&piece, surface, sizeof(surface));
            ScanWord w{ surface, l, i, m, INT32_MAX, INT32_MAX, 0, 0 };
            for (uint16_t k = 0; k < m; ++k) {
                const SafirRect &b = tl->chars[i + k].screen_box;
                w.x0 = std::min<s32>(w.x0, b.x);
                w.y0 = std::min<s32>(w.y0, b.y);
                w.x1 = std::max<s32>(w.x1, b.x + b.w);
                w.y1 = std::max<s32>(w.y1, b.y + b.h);
            }
            s_scan_words.push_back(std::move(w));
        }
    }

    return total_chars;
}

/* Status pill for a scan that found text. */
static void set_result_pill(unsigned nlines, const char *prefix, const char *timing) {
    if (!s_dict_loaded) {
        set_pill("%s%u lines, dictionary not loaded", prefix, nlines);
        copy_utf8_trunc(s_detail, sizeof(s_detail), s_dict_status);
        return;
    }
    set_pill("%s%u lines · %zu words · %s", prefix, nlines, s_scan_words.size(), timing);
    if (s_scan_words.empty()) {
        copy_utf8_trunc(s_detail, sizeof(s_detail), "Text found, but no dictionary words in it.");
    }
}


static void start_scan_after(int frames);
static void start_scan(void);

static bool run_scan_now_body(bool split);
static void run_scan_finish(void);
static void hook_calibrate(void);

/* Runs on the UI thread after the layer has been transparent for a few frames. With
 * share_popup_memory=1 the popup's framebuffers are the model memory for the scan's length.
 * Returns true when the scan stopped after the screenshot (s_scan_mid): the next update()
 * finishes it with run_scan_finish(), after one frame showing "Scanning...". */
static bool run_scan_now(void) {
    if (!s_share_fb) return run_scan_now_body(true);
    size_t fb_bytes = 0;
    void *fb = tsl::gfx::Renderer::lendFramebuffers(&fb_bytes);
    if (!fb) {
        set_pill("Could not borrow the popup memory for the scan");
        snprintf(s_detail, sizeof(s_detail), "Set share_popup_memory=0 in sdmc:/config/safir/config.ini.");
        return false;
    }
    safir_ocr_vocr_set_model_memory(fb, fb_bytes);
    run_scan_now_body(false);
    /* The drawing about to reuse this memory must not be read as a model: mark it lent; the
     * next scan re-reads the model from the SD card, as after every screenshot. */
    if (s_switch_ocr && s_ocr_loaded) {
        size_t dummy = 0;
        (void)safir_ocr_vocr_lend_weights(s_switch_ocr, &dummy);
    }
    tsl::gfx::Renderer::returnFramebuffers();
    return false;
}

static bool s_hook_check = false;     /* the next scan: try the hooked text on the saved grids first */
static bool s_hook_check_now = false; /* this scan's copy of s_hook_check */
static bool scan_capture(void);
static void scan_process(void);

static void finish_scan_body(void) {
    release_capture_buffers();
    evlog("scan #%u: done, %zu words, pill \"%s\"", (unsigned)s_scan_no, s_scan_words.size(), s_pill);
    evlog_hold(false);
}

static void run_scan_finish(void) {
    s_scan_mid = false;
    scan_process();
    finish_scan_body();
}

static bool run_scan_now_body(bool split) {
    load_assets_if_needed();
    release_scan_state();
    s_detail[0] = '\0';
    s_no_text = false;
    ++s_scan_no;
    s_hook_check_now = s_hook_check; /* on open with hooked text: the saved grids first */
    s_hook_check = false;
    evlog_hold(true);
    evlog("scan #%u: capture starts (local)", (unsigned)s_scan_no);
    if (!s_ocr_loaded) { /* a failed earlier load is retried */
        load_ocr_model();
    }
    if (!acquire_capture_buffers()) {
        set_pill("Not enough memory to scan");
        snprintf(s_detail, sizeof(s_detail), "%s\nIn Settings (\uE0A2), switch the OCR model to Small or turn off instant scans.", s_heap_note);
        evlog("scan #%u: no memory for the capture block", (unsigned)s_scan_no);
        evlog_hold(false);
        return false;
    }
    note_heap_low("local OCR, capture buffers held");
    if (!scan_capture()) {
        finish_scan_body();
        return false;
    }
    if (split) {
        s_scan_mid = true;
        set_pill("Scanning\u2026");
        return true;
    }
    scan_process();
    finish_scan_body();
    return false;
}

static u32 ms_since(u64 t0) {
    return (u32)(armTicksToNs(armGetSystemTick() - t0) / 1000000ULL);
}

/* Between scan_capture() and scan_process() (possibly one frame apart). */
struct ScanCtx {
    SafirRect rect;
    uint16_t crop_w, crop_h;
    size_t num_pixels;
    u64 scan_t0;
    uint8_t *crop_gray;
    void *jpeg_buf;
    size_t lent_bytes;
    Result rc;
    u32 capture_ms;
};
static ScanCtx s_sc;

/* The screenshot, into the model's memory. False: no screenshot was attempted (pill set). */
static bool scan_capture(void) {
    if (!s_ocr_loaded) {
        set_pill("OCR model not loaded");
        snprintf(s_detail, sizeof(s_detail), "%s\n%s", s_ocr_status, s_dict_status);
        return false;
    }

    SafirRect rect = s_scan_rect;
    uint16_t crop_w = (uint16_t)((rect.w + 1) / 2);
    uint16_t crop_h = (uint16_t)((rect.h + 1) / 2);
    size_t num_pixels = (size_t)crop_w * crop_h;

    u64 scan_t0 = armGetSystemTick();

    uint8_t *crop_gray = num_pixels <= kFrameCropBytes ? s_capture_block : nullptr;
    if (!crop_gray) {
        set_pill("No memory for the screen crop");
        snprintf(s_detail, sizeof(s_detail),
                 "A %ux%u crop needs %zu B: heap buffer %s, scratch cap %zu B. "
                 "Set a smaller region in sdmc:/config/safir/games.ini.",
                 crop_w, crop_h, num_pixels, "too small",
                 safir_pool_capacity(POOL_OCR_SCRATCH));
        return false;
    }

    /* The JPEG goes into the model's memory, which is re-read right after decoding. */
    size_t lent_bytes = 0;
    void *jpeg_buf = lend_model_memory(&lent_bytes);
    static size_t s_logged_lent = 0;
    if (lent_bytes != s_logged_lent) {
        s_logged_lent = lent_bytes;
        evlog("JPEG buffer %zu KB (model memory, %s)", lent_bytes / 1024, s_ocr_model_label);
    }
    safir_capture_set_jpeg_buffer(jpeg_buf, lent_bytes);
    safir_capture_set_decode(false); /* decoded below: once, when the textbox fits the spare memory */
    Result rc = safir_capture_crop_grayscale(crop_gray, rect, 100000000ULL);
    safir_capture_set_decode(true);
    const u32 capture_ms = ms_since(scan_t0); /* screenshot (+ stale retake) */
    s_sc = ScanCtx{ rect, crop_w, crop_h, num_pixels, scan_t0, crop_gray, jpeg_buf, lent_bytes, rc, capture_ms };
    return true;
}

static bool hook_try_grids(const uint8_t *jpeg, size_t jpeg_size, uint8_t *work, size_t work_cap);

/* Decode, OCR and dictionary for the screenshot scan_capture() took. */
static void scan_process(void) {
    const SafirRect rect = s_sc.rect;
    const uint16_t crop_w = s_sc.crop_w, crop_h = s_sc.crop_h;
    const size_t num_pixels = s_sc.num_pixels;
    const u64 scan_t0 = s_sc.scan_t0;
    uint8_t *const crop_gray = s_sc.crop_gray;
    void *const jpeg_buf = s_sc.jpeg_buf;
    const size_t lent_bytes = s_sc.lent_bytes;
    Result rc = s_sc.rc;
    const u32 capture_ms = s_sc.capture_ms;
    bool one_pass = false;
    u32 plan_ms = 0;

    /* Two-pass scan while the JPEG still sits in the model's memory: lines are found on the
     * half-resolution frame just decoded, then each line is decoded again from the JPEG at
     * full resolution into the same buffer. Small game text (18 px) used to be read at 9 px. */
    SafirScanPlan plan;
    memset(&plan, 0, sizeof(plan));
    int plan_rc = -100;
    const uint8_t *jpeg = nullptr;
    size_t jpeg_size = 0;
    bool reuse = false;
    bool have_fp = false;
    uint32_t pic_fp = 0;
    s_same_picture = false;
    if (R_SUCCEEDED(rc) && safir_capture_last_jpeg(&jpeg, &jpeg_size)) {
        /* Which picture this scan read: a fingerprint in events.log on every scan (the same
         * value twice in a row = the same screenshot), and with save_scans=1 the file itself
         * for the last 4 scans (scan_1.jpg .. scan_4.jpg). Investigates "reopening with
         * ZL+ZR shows the previous line": a stale capture, or a stale popup. */
        uint32_t fp = 2166136261u; /* FNV-1a */
        for (size_t i = 0; i < jpeg_size; ++i) fp = (fp ^ jpeg[i]) * 16777619u;
        if (s_save_scans) {
            char path[64];
            snprintf(path, sizeof(path), "sdmc:/switch/safir/scan_%u.jpg", (unsigned)((s_scan_no - 1) % 4 + 1));
            FILE *jf = fopen(path, "wb");
            if (jf) {
                fwrite(jpeg, 1, jpeg_size, jf);
                fclose(jf);
            }
            evlog("scan #%u: screenshot %zu B, fingerprint %08x, saved as %s", (unsigned)s_scan_no, jpeg_size,
                  (unsigned)fp, path);
        } else {
            evlog("scan #%u: screenshot %zu B, fingerprint %08x", (unsigned)s_scan_no, jpeg_size, (unsigned)fp);
        }
        if (safir_capture_stale_note()[0]) evlog("scan #%u: screenshot %s", (unsigned)s_scan_no, safir_capture_stale_note());
        static uint32_t s_last_pic_fp = 0;
        static size_t s_last_pic_size = 0;
        s_same_picture = fp == s_last_pic_fp && jpeg_size == s_last_pic_size;
        s_last_pic_fp = fp;
        s_last_pic_size = jpeg_size;
        have_fp = true;
        pic_fp = fp;
        if (s_same_picture && s_scan_is_on_show)
            evlog("scan #%u: same screenshot as the last scan, on open (layer at %u,%u)", (unsigned)s_scan_no,
                  (unsigned)tsl::cfg::LayerPosX, (unsigned)tsl::cfg::LayerPosY);
        /* Not on open: reopening sometimes returns the previous screenshot although the screen
         * changed (album, menus; console 2026-11-25), and that one must not be served faster. */
        reuse = !s_scan_is_on_show && s_prev_ocr_ok && fp == s_prev_ocr_fp && jpeg_size == s_prev_ocr_size && rect.x == s_prev_ocr_rect.x &&
                rect.y == s_prev_ocr_rect.y && rect.w == s_prev_ocr_rect.w && rect.h == s_prev_ocr_rect.h;
        if (reuse) evlog("scan #%u: same screenshot as scan #%u: its OCR result is reused", (unsigned)s_scan_no,
                         s_prev_ocr_scan);
    }
    if (R_SUCCEEDED(rc) && jpeg && s_hook_check_now) {
        s_hook_check_now = false;
        /* Text hooks: the hooked text on a saved grid, when the screenshot shows it there. */
        if (crop_gray == s_capture_block && hook_try_grids(jpeg, jpeg_size, crop_gray, kFrameCropBytes)) {
            safir_capture_set_jpeg_buffer(nullptr, 0);
            if (jpeg_buf && !s_share_fb && !safir_ocr_vocr_restore_weights(s_switch_ocr)) {
                set_pill("OCR model could not be re-read");
                snprintf(s_detail, sizeof(s_detail), "%s", safir_ocr_vocr_last_error());
            }
            s_capture_failures = 0;
            s_last_scan_ms = ms_since(scan_t0);
            evlog("scan #%u: game text shown after %u ms (capture %u)", (unsigned)s_scan_no, (unsigned)s_last_scan_ms,
                  (unsigned)capture_ms);
            return;
        }
    }
    if (R_SUCCEEDED(rc) && jpeg && !reuse) {
        size_t cap = (crop_gray == s_capture_block) ? kFrameCropBytes : num_pixels;
        const u64 plan_t0 = armGetSystemTick();
        /* Caps:sc JPEGs have no restart markers, so every decode reads the file from the top.
         * When the textbox fits in the lent memory after the JPEG, it is decoded once at full
         * resolution and the line finder's half-size frame and the lines are cut from it (the
         * same bytes as decoding each). Else: half-size decode, then the lines again. */
        const size_t full_off = (jpeg_size + 63) & ~(size_t)63;
        const size_t spare = lent_bytes > full_off ? lent_bytes - full_off : 0;
        if ((size_t)rect.w * rect.h <= spare) {
            one_pass = true;
            plan_rc = safir_scan_prepare_full(jpeg, jpeg_size, rect, crop_gray, cap, (uint8_t *)jpeg_buf + full_off,
                                              spare, &plan);
        } else if (safir_jpeg_crop_gray(jpeg, jpeg_size, rect, crop_gray, nullptr, nullptr) != 0) {
            rc = MAKERESULT(0x1FF, 11); /* JPEG decode failed */
        }
        /* The textbox editor's map, from the full-screen half-resolution frame just decoded (no
         * extra decode: a JPEG pass costs ~80 ms). Scans of a saved textbox skip it. */
        if (R_SUCCEEDED(rc) && !one_pass && rect.x == 0 && rect.y == 0 && rect.w == 1280 && rect.h == 720 &&
            crop_w == 640 && crop_h == 360) {
            for (int y = 0; y < 90; ++y)
                for (int x = 0; x < 160; ++x) {
                    unsigned sum = 0;
                    for (int dy = 0; dy < 4; ++dy) {
                        const uint8_t *row = crop_gray + (size_t)(y * 4 + dy) * 640 + x * 4;
                        sum += row[0] + row[1] + row[2] + row[3];
                    }
                    s_scan_thumb[y * 160 + x] = (uint8_t)(sum / 16);
                }
            s_scan_thumb_ok = true;
        }
        if (R_SUCCEEDED(rc) && !one_pass) plan_rc = safir_scan_prepare(jpeg, jpeg_size, rect, crop_gray, cap, true, &plan);
        plan_ms = ms_since(plan_t0); /* decodes + line finding */
        /* A plan that failed part-way may have overwritten the half-resolution frame:
         * decode it again now, while the JPEG still exists, for the single-pass fallback. */
        if (R_SUCCEEDED(rc) && plan_rc != 0 &&
            safir_jpeg_crop_gray(jpeg, jpeg_size, rect, crop_gray, nullptr, nullptr) != 0)
            rc = MAKERESULT(0x1FF, 11);
    }
    safir_capture_set_jpeg_buffer(nullptr, 0);
    u64 reload_t0 = armGetSystemTick();
    if (jpeg_buf && !safir_ocr_vocr_restore_weights(s_switch_ocr)) {
        set_pill("OCR model could not be re-read");
        snprintf(s_detail, sizeof(s_detail), "%s", safir_ocr_vocr_last_error());
        return;
    }
    s_reload_ms = (u32)(armTicksToNs(armGetSystemTick() - reload_t0) / 1000000ULL);
    if (R_FAILED(rc)) {
        s_capture_failures++;
        evlog("scan #%u: capture failed (try %d) after %u ms: %s", (unsigned)s_scan_no, s_capture_failures,
              (unsigned)capture_ms, safir_capture_last_diag());
        /* Every attempt's code (JPEG on two layer stacks, then raw), not just the last. */
        set_pill("Capture failed: %s", safir_capture_last_diag());
        snprintf(s_detail, sizeof(s_detail), "Capture failed (try %d): %s\n%s\n%s\n%s\nY retries.", s_capture_failures,
                 safir_capture_last_diag(), s_heap_note, s_res_note, s_region_status);
        return;
    }
    evlog("scan #%u: capture %s after %d failed tries", (unsigned)s_scan_no, safir_capture_last_diag(), s_capture_failures);
    s_capture_failures = 0;

    SafirOcrResult &ocr_res = s_ocr_res; /* one 16 KB buffer in .bss */
    bool recognized = false;
    const u64 ocr_t0 = armGetSystemTick();
    if (reuse) {
        recognized = true; /* s_ocr_res still holds that scan's lines */
        plan_rc = 0;
    } else if (memset(&ocr_res, 0, sizeof(ocr_res)), plan_rc == 0) {
        recognized = safir_ocr_vocr_recognize_plan(s_switch_ocr, crop_gray, &plan, &ocr_res);
        write_scan_log(&plan, recognized ? ocr_res.line_count : 0u);
    } else {
        /* Raw-capture fallback (no JPEG) or a failed plan: the single half-resolution pass. */
        safir_crop_auto_invert(crop_gray, crop_w, crop_h);
        recognized = s_switch_ocr && s_switch_ocr->recognize &&
                     s_switch_ocr->recognize(s_switch_ocr, crop_gray, crop_w, crop_h, rect, &ocr_res);
    }

    const u32 ocr_ms = ms_since(ocr_t0);
    if (!reuse) {
        s_prev_ocr_ok = recognized && have_fp;
        s_prev_ocr_fp = pic_fp;
        s_prev_ocr_size = jpeg_size;
        s_prev_ocr_rect = rect;
        s_prev_ocr_scan = s_scan_no;
    }
    unsigned nlines = recognized ? ocr_res.line_count : 0;
    const u64 dict_t0 = armGetSystemTick();
    const uint32_t pages0 = safir_dict_page_reads(&s_switch_dict);
    unsigned total_chars = collect_scan_words(ocr_res, nlines);
    const u32 dict_ms = ms_since(dict_t0);
    const uint32_t pages = safir_dict_page_reads(&s_switch_dict) - pages0;
    s_last_scan_ms = (u32)(armTicksToNs(armGetSystemTick() - scan_t0) / 1000000ULL);
    u32 caps_ms = 0, decode_ms = 0;
    safir_capture_last_times(&caps_ms, &decode_ms);
    evlog("scan #%u: times ms: capture %u (system screenshot %u, decode %u), %s %u, model reload %u, ocr %u, "
          "dictionary %u (%u page reads), total %u",
          (unsigned)s_scan_no, (unsigned)capture_ms, (unsigned)caps_ms, (unsigned)decode_ms,
          one_pass ? "one decode + lines" : "decodes + lines", (unsigned)plan_ms, (unsigned)s_reload_ms, (unsigned)ocr_ms,
          (unsigned)dict_ms, (unsigned)pages, (unsigned)s_last_scan_ms);

    evlog("scan #%u: %u lines, %u characters (plan %d)", (unsigned)s_scan_no, nlines, total_chars, plan_rc);
    if (total_chars == 0) {
        s_no_text = true;
        if (plan_rc != 0) dump_debug_capture(crop_gray, crop_w, crop_h); /* else see debug_scan.txt */
        set_pill("No text found (%u ms)", (unsigned)s_last_scan_ms);
        snprintf(s_detail, sizeof(s_detail), "%s\n%s\nSaved %s in sdmc:/switch/safir/", safir_ocr_vocr_last_error(),
                 s_region_status, plan_rc != 0 ? "debug_crop.pgm" : "debug_scan.txt");
        return;
    }
    hook_calibrate(); /* the textbox grid for hooked text, when this screen shows it */
    char timing[48];
    snprintf(timing, sizeof(timing), "%u ms (model %u)", (unsigned)s_last_scan_ms, (unsigned)s_reload_ms);
    set_result_pill(nlines, safir_ocr_vocr_is_placeholder() ? "[FAKE OCR] " : "", timing);
}

/* ------------------------------------------------------------------------- */
/* Instant scans: the background thread                                       */
/* ------------------------------------------------------------------------- */
static void refresh_game_region(void);

/* One poll, with s_engine_mx held. Returns the wait before the next poll, in ms. */
static u32 prescan_poll(void) {
    u64 pid = 0;
    if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || pid == 0) return 2000; /* no game running */
    refresh_game_region();
    size_t jpeg_size = 0, lent = 0;
    void *buf = lend_model_memory(&lent); /* a no-op when already lent */
    if (!buf) return 2000;
    Result rc = safir_capture_jpeg_only(buf, lent, &jpeg_size);
    if (R_FAILED(rc)) {
        if (s_pre_fails++ < 3 || s_pre_fails % 100 == 0)
            evlog("instant scan: capture failed %04u-%04u (%u times)", 2000u + R_MODULE(rc), R_DESCRIPTION(rc),
                  (unsigned)s_pre_fails);
        return 1500;
    }
    uint16_t tw = 0, th = 0;
    int trc = safir_jpeg_thumb8((const uint8_t *)buf, jpeg_size, s_scan_rect, s_pre_thumb, sizeof(s_pre_thumb),
                                &tw, &th);
    if (trc != 0) {
        evlog("instant scan: thumbnail failed (%d)", trc);
        return 1500;
    }
    ++s_pre_polls;
    const u64 t = now_ms();
    if (s_pre_title != s_title_id) { /* another game: the cached scan is not for this screen */
        safir_prescan_reset(&s_pre);
        s_pre_ready = false;
        s_pre_title = s_title_id;
    }
    /* Text on screen: watch it closely. No text yet (perhaps an animated screen): try rarely,
     * each try re-reads the model from the SD card. */
    const u32 gap = s_pre.have_mask ? 600 : s_pre_ready ? 1200 : 5000;
    if (safir_prescan_step(&s_pre, s_pre_thumb, tw, th, t, gap) == SAFIR_PRESCAN_RUN_OCR) {
        s_pre_ready = false;
        if (s_pre.last_diff_to_ocr == 0xFFFFFFFFu)
            evlog("instant scan: first picture (poll %u): scanning", (unsigned)s_pre_polls);
        else
            evlog("instant scan: new text (%u cells changed, poll %u): scanning", (unsigned)s_pre.last_diff_to_ocr,
                  (unsigned)s_pre_polls);
        run_scan_now_body(false); /* captures again and re-reads the model before the OCR */
        evlog("instant scan: %zu words, model re-read in %u ms", s_scan_words.size(), (unsigned)s_reload_ms);
        safir_prescan_mark_ocr(&s_pre, now_ms()); /* also when no text: do not rescan the same picture */
        s_pre_ready = !s_scan_words.empty();
        safir_prescan_note_result(&s_pre, s_pre_ready); /* scans that find nothing back off */
        /* Watch only where the text is (plus two cells), so animation beside it is ignored. */
        int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
        bool any_box = false;
        for (unsigned k = 0; k < s_line_box_n; ++k) {
            if (s_line_box[k][2] == 0) continue; /* a line with no characters */
            any_box = true;
            x0 = std::min<int>(x0, s_line_box[k][0]);
            y0 = std::min<int>(y0, s_line_box[k][1]);
            x1 = std::max<int>(x1, s_line_box[k][2]);
            y1 = std::max<int>(y1, s_line_box[k][3]);
        }
        if (s_pre_ready && any_box) {
            const int cx0 = std::max(0, (x0 - (int)s_scan_rect.x) / 8 - 2);
            const int cy0 = std::max(0, (y0 - (int)s_scan_rect.y) / 8 - 2);
            const int cx1 = std::min<int>(tw, (x1 - (int)s_scan_rect.x + 7) / 8 + 2);
            const int cy1 = std::min<int>(th, (y1 - (int)s_scan_rect.y + 7) / 8 + 2);
            safir_prescan_set_text_area(&s_pre, (uint16_t)cx0, (uint16_t)cy0, (uint16_t)cx1, (uint16_t)cy1);
        } else {
            safir_prescan_set_text_area(&s_pre, 0, 0, 0, 0);
        }
    }
    return safir_prescan_interval_ms(&s_pre, now_ms());
}

static void prescan_thread(void *) {
    while (!s_pre_quit) {
        u32 wait_ms = 500;
        if (s_instant && s_pre_state && !s_pre_fg && !s_share_fb && s_ocr_loaded && s_dict_loaded && !s_scan_mid) {
            mutexLock(&s_engine_mx);
            if (!s_pre_fg && !s_pre_quit && !s_scan_mid) wait_ms = prescan_poll();
            mutexUnlock(&s_engine_mx);
        }
        waitSingle(waiterForUEvent(&s_pre_wake), (u64)wait_ms * 1000000ULL);
    }
}

/* Allocates the JPEG buffer and starts the thread. False (with a note) when memory is short. */
static bool prescan_enable(char *note, size_t note_cap) {
    if (s_share_fb) {
        snprintf(note, note_cap, s_share_fb_cfg ? "Not available with share_popup_memory=1."
                                                : "Not available: Normal shares the popup's memory (OCR model Small allows it).");
        return false;
    }
    if (!s_pre_state) {
        /* State + thread stack, and still room for a scan's crop block. */
        const size_t need = sizeof(PrescanState) + kPrescanStackBytes + kCaptureBlockBytes + 32 * 1024;
        if (largest_free_block() < need) {
            snprintf(note, note_cap, "Not enough memory (%zu KB free, needs %zu KB). Try a smaller popup.",
                     largest_free_block() / 1024, need / 1024);
            return false;
        }
        s_pre_state = (PrescanState *)malloc(sizeof(PrescanState));
        if (!s_pre_state) {
            snprintf(note, note_cap, "Not enough memory for instant scans.");
            return false;
        }
    }
    if (!s_pre_started) {
        ueventCreate(&s_pre_wake, true);
        s_pre_quit = false;
        /* 64 KB stack from libnx (stack_mem NULL: it allocates and frees it). */
        Result rc = threadCreate(&s_pre_thread, prescan_thread, nullptr, nullptr, kPrescanStackBytes, 0x3B, -2);
        if (R_SUCCEEDED(rc)) rc = threadStart(&s_pre_thread);
        if (R_FAILED(rc)) {
            snprintf(note, note_cap, "Could not start the background thread (%x).", (unsigned)rc);
            return false;
        }
        s_pre_started = true;
    }
    safir_prescan_reset(&s_pre);
    s_pre_ready = false;
    note[0] = '\0';
    return true;
}

static void prescan_stop_thread(void) {
    if (!s_pre_started) return;
    s_pre_quit = true;
    ueventSignal(&s_pre_wake);
    threadWaitForExit(&s_pre_thread);
    threadClose(&s_pre_thread);
    s_pre_started = false;
}

/* ---- Anki (AnkiConnect on a PC): one job at a time on its own thread, because sockets
 * block for seconds. Buffers are static (about 25 KB); the sockets are opened per job. */
static SafirAnkiSettings s_anki;
static bool s_card_preview = false;
static char s_card_result[160] = {};
static bool s_card_sentence = true;
static char s_anki_front[512], s_anki_back[4096];
static char s_anki_req[6144], s_anki_http[8192], s_anki_resp[4096];
static char s_anki_found[8][16];
static int s_anki_found_n = 0;
enum AnkiJob { ANKI_IDLE, ANKI_SEND, ANKI_SCAN, ANKI_LISTS, ANKI_FIELDS };
/* Decks, note types and the note type's fields from AnkiConnect, for the Settings rows (there
 * is no keyboard in the overlay). Written by the Anki thread, read when no job runs. -1: not
 * loaded. */
static char s_anki_decks[16][64];
static int s_anki_decks_n = -1;
static char s_anki_models[16][64];
static int s_anki_models_n = -1;
static char s_anki_fields[8][64];
static int s_anki_fields_n = -1;
static char s_anki_job_model[64];
static AnkiJob s_anki_job = ANKI_IDLE;
static Thread s_anki_thread;
static bool s_anki_thread_live = false;
static std::atomic<bool> s_anki_done{ false };
static char s_anki_msg[160];
static char s_anki_job_host[48];
static char s_anki_log[160]; /* written by the Anki thread, logged by anki_poll (main thread) */
static void save_config(const char *combo);
static char s_scan_combo_name[96] = "ZL+ZR";

/* One POST; HTTP status (0: no connection) and the body. */
static int anki_post(const char *host, const char *json, const char **body, size_t *body_len, int timeout_ms) {
    *body = "";
    *body_len = 0;
    const size_t n = safir_anki_http_post(host, SAFIR_ANKI_PORT, json, s_anki_http, sizeof(s_anki_http));
    if (n == 0) return 0;
    const int got = safir_net_post(host, SAFIR_ANKI_PORT, s_anki_http, n, s_anki_resp, sizeof(s_anki_resp), timeout_ms);
    if (got <= 0) return 0;
    return safir_anki_http_status(s_anki_resp, (size_t)got, body, body_len);
}

static void anki_thread(void *) {
    if (safir_net_wifi() == 0) {
        snprintf(s_anki_msg, sizeof(s_anki_msg), "Anki: no network. Connect the Switch to Wi-Fi.");
        s_anki_done = true;
        return;
    }
    char diag[96];
    const size_t free_kb = largest_free_block() / 1024;
    const uint32_t nrc = safir_net_open(diag, sizeof(diag));
    if (nrc != 0) {
        snprintf(s_anki_msg, sizeof(s_anki_msg), "Anki: network did not start (%04u-%04u)", 2000u + R_MODULE(nrc),
                 R_DESCRIPTION(nrc));
        snprintf(s_anki_log, sizeof(s_anki_log), "anki: socketInitialize failed, %zu KB free: %s", free_kb, diag);
        s_anki_done = true;
        return;
    }
    const char *body;
    size_t blen;
    if (s_anki_job == ANKI_SEND) {
        const int st = anki_post(s_anki_job_host, s_anki_req, &body, &blen, 4000);
        safir_anki_reply_message(st, body, blen, s_anki_msg, sizeof(s_anki_msg));
    } else if (s_anki_job == ANKI_LISTS || s_anki_job == ANKI_FIELDS) {
        static char req[256];
        int st = 0;
        if (s_anki_job == ANKI_LISTS) {
            s_anki_decks_n = s_anki_models_n = -1;
            if (safir_anki_list_request(&s_anki, "deckNames", nullptr, req, sizeof(req))) {
                st = anki_post(s_anki_job_host, req, &body, &blen, 3000);
                s_anki_decks_n = safir_anki_parse_names(st, body, blen, s_anki_decks, 16);
            }
            if (s_anki_decks_n >= 0 && safir_anki_list_request(&s_anki, "modelNames", nullptr, req, sizeof(req))) {
                st = anki_post(s_anki_job_host, req, &body, &blen, 3000);
                s_anki_models_n = safir_anki_parse_names(st, body, blen, s_anki_models, 16);
            }
        }
        s_anki_fields_n = -1;
        if ((s_anki_job == ANKI_FIELDS || s_anki_models_n >= 0) &&
            safir_anki_list_request(&s_anki, "modelFieldNames", s_anki_job_model, req, sizeof(req))) {
            st = anki_post(s_anki_job_host, req, &body, &blen, 3000);
            s_anki_fields_n = safir_anki_parse_names(st, body, blen, s_anki_fields, 8);
        }
        if (st == 0)
            snprintf(s_anki_msg, sizeof(s_anki_msg), "No answer from Anki at %s. Is Anki open?", s_anki_job_host);
        else if (s_anki_job == ANKI_LISTS && (s_anki_decks_n < 0 || s_anki_models_n < 0))
            snprintf(s_anki_msg, sizeof(s_anki_msg), "Anki did not list its decks (HTTP %d). Wrong key?", st);
        else if (s_anki_fields_n < 2)
            snprintf(s_anki_msg, sizeof(s_anki_msg), "Note type \"%s\" needs two fields.", s_anki_job_model);
        else if (s_anki_job == ANKI_LISTS)
            snprintf(s_anki_msg, sizeof(s_anki_msg), "Anki: %d decks, %d note types. \uE07B\uE07C picks.", s_anki_decks_n,
                     s_anki_models_n);
        else
            snprintf(s_anki_msg, sizeof(s_anki_msg), "Fields: %s / %s", s_anki_fields[0], s_anki_fields[1]);
        snprintf(s_anki_log, sizeof(s_anki_log), "anki lists: decks %d, note types %d, fields of \"%s\" %d (HTTP %d)",
                 s_anki_decks_n, s_anki_models_n, s_anki_job_model, s_anki_fields_n, st);
    } else {
        static char open[16][16];
        uint32_t me = 0;
        int checked = 0;
        const int k = safir_net_scan(SAFIR_ANKI_PORT, open, 16, &me, &checked);
        int needs_key = 0;
        s_anki_found_n = 0;
        for (int i = 0; i < k && s_anki_found_n < 8; ++i) {
            const int st = anki_post(open[i], safir_anki_version_request(), &body, &blen, 2000);
            const int v = safir_anki_version_of(st, body, blen);
            if (v == -2) ++needs_key;
            if (v >= 0 || v == -2) snprintf(s_anki_found[s_anki_found_n++], 16, "%s", open[i]);
        }
        char mine[16];
        safir_ip_text(me, mine, sizeof(mine));
        if (me == 0)
            snprintf(s_anki_msg, sizeof(s_anki_msg), "No network: connect the Switch to Wi-Fi.");
        else if (s_anki_found_n == 0)
            snprintf(s_anki_msg, sizeof(s_anki_msg),
                     "No Anki near %s. AnkiConnect config: \"webBindAddress\": \"0.0.0.0\"", mine);
        else
            snprintf(s_anki_msg, sizeof(s_anki_msg), "Found Anki on %s%s%s", s_anki_found[0],
                     s_anki_found_n > 1 ? " (\uE07B\uE07C picks another)" : "", needs_key ? " (needs a key)" : "");
        snprintf(s_anki_log, sizeof(s_anki_log), "anki scan from %s: %d hosts checked, %d with the port open, %d AnkiConnect",
                 mine, checked, k, s_anki_found_n);
    }
    safir_net_close();
    s_anki_done = true;
}

static void anki_join(void) {
    if (!s_anki_thread_live) return;
    threadWaitForExit(&s_anki_thread);
    threadClose(&s_anki_thread);
    s_anki_thread_live = false;
}

static bool anki_start(AnkiJob job) {
    if (s_anki_job != ANKI_IDLE) return false;
    anki_join();
    s_anki_job = job;
    s_anki_done = false;
    s_anki_log[0] = '\0';
    snprintf(s_anki_job_host, sizeof(s_anki_job_host), "%s", s_anki.host);
    snprintf(s_anki_job_model, sizeof(s_anki_job_model), "%s", s_anki.model);
    Result rc = threadCreate(&s_anki_thread, anki_thread, nullptr, nullptr, 0x8000, 0x3B, -2);
    if (R_FAILED(rc)) {
        s_anki_job = ANKI_IDLE;
        return false;
    }
    rc = threadStart(&s_anki_thread);
    if (R_FAILED(rc)) {
        threadClose(&s_anki_thread);
        s_anki_job = ANKI_IDLE;
        return false;
    }
    s_anki_thread_live = true;
    return true;
}

/* Main thread, every frame: hands a finished job's message to the screen. */
static bool anki_poll(char *note, size_t note_cap) {
    if (s_anki_job == ANKI_IDLE || !s_anki_done) return false;
    anki_join();
    const AnkiJob job = s_anki_job;
    s_anki_job = ANKI_IDLE;
    if (job == ANKI_SEND) snprintf(s_card_result, sizeof(s_card_result), "%s", s_anki_msg);
    if (s_anki_log[0]) evlog("%s", s_anki_log);
    evlog("anki: %s", s_anki_msg);
    if ((job == ANKI_LISTS || job == ANKI_FIELDS) && s_anki_fields_n >= 2 &&
        strcmp(s_anki_job_model, s_anki.model) == 0) {
        bool front = false, back = false;
        for (int i = 0; i < s_anki_fields_n; ++i) {
            front |= !strcmp(s_anki_fields[i], s_anki.front);
            back |= !strcmp(s_anki_fields[i], s_anki.back);
        }
        if (!front || !back || !strcmp(s_anki.front, s_anki.back)) {
            if (strlen(s_anki_fields[0]) >= sizeof(s_anki.front) || strlen(s_anki_fields[1]) >= sizeof(s_anki.back)) {
                snprintf(note, note_cap, "Choose shorter Anki field names.");
                return true;
            }
            copy_utf8_trunc(s_anki.front, sizeof(s_anki.front), s_anki_fields[0]);
            copy_utf8_trunc(s_anki.back, sizeof(s_anki.back), s_anki_fields[1]);
        }
        snprintf(s_anki_msg, sizeof(s_anki_msg), "Word: %s   Answer: %s", s_anki.front, s_anki.back);
        save_config(s_scan_combo_name);
    }
    if (job == ANKI_SCAN && s_anki_found_n > 0) {
        bool keep = false;
        for (int i = 0; i < s_anki_found_n; ++i) keep |= strcmp(s_anki_found[i], s_anki.host) == 0;
        if (!keep) snprintf(s_anki.host, sizeof(s_anki.host), "%s", s_anki_found[0]);
        save_config(s_scan_combo_name);
    }
    snprintf(note, note_cap, "%s", s_anki_msg);
    return true;
}

/* sdmc:/config/safir/config.ini, [safir] scan_combo=ZL+ZR (libtesla key names: L R ZL ZR
 * LS RS DUP DDOWN DLEFT DRIGHT A B X Y MINUS PLUS). The combo opens the overlay, which
 * scans at once, and hides it again. Written with the default on first start. */
static const char *kConfigPath = "sdmc:/config/safir/config.ini";
static const char *kDefaultScanCombo = "ZL+ZR";

/* Writes config.ini with the current values. The Settings screen calls it on every change, so
 * nobody has to edit the file; unknown keys a user added by hand are not kept. */
/* Text hooks (switch/text_hook.c): config text_hook, on by default. */
static bool s_hook_on = true;
static bool s_hook_panel_cfg = false;
static bool s_pitch = false;
static bool s_hook_any_version = false; /* config text_hook_any_version */
static bool s_fix_download = false;     /* config fix_download: hook fixes from the fix server */
static bool s_fix_report = false;       /* config fix_report: debug reports to the fix server */
static bool s_hook_started = false;
static bool s_hook_low_mem = false; /* on, but not enough memory at start */
static void *s_hook_arena = nullptr;

static void save_config(const char *combo) {
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/safir", 0777);
    FILE *f = fopen(kConfigPath, "w");
    if (!f) return;
    char width[16];
    if (s_forced_popup_width > 0) snprintf(width, sizeof(width), "%d", s_forced_popup_width);
    else snprintf(width, sizeof(width), "auto");
    fprintf(f, "[safir]\n; Written by Safir's Settings screen (X in the overlay). Editing by hand also works.\n"
               "; Buttons pressed together to scan the screen (opens/closes safir).\n"
               "; Names: L R ZL ZR LS RS DUP DDOWN DLEFT DRIGHT A B X Y MINUS PLUS\n"
               "scan_combo=%s\n"
               "; Popup width in screen pixels: auto (widest that fits in memory) or 480-1024.\n"
               "; The popup is drawn 1:1 (sharp); 384 px tall. 640 = 0.98 MB, 768 = 1.18 MB.\n"
               "popup_width=%s\n"
               "; OCR model: auto (Normal when the overlay memory has room, else Small), small, normal or large.\n"
               "; Normal (VOCR6.2_N_w8g2.vocr) makes about half the mistakes and needs ~220 KB more memory.\n"
               "ocr_model=%s\n"
               "; 1: the OCR model borrows the popup's memory during a scan instead of its own (saves\n"
               "; ~0.6-1.2 MB; the popup is hidden while scanning). Experimental.\n"
               "share_popup_memory=%d\n"
               "; Line finder: textspot8 (learned spotter, reads small two-line panels) or classic.\n"
               "line_finder=%s\n"
               "; 1: touching the screen with two fingers also opens Safir and scans (for games that use ZL+ZR).\n"
               "touch_scan=%d\n"
               "; 1: keep each scan's screenshot as scan_1..4.jpg in sdmc:/switch/safir/ (for bug reports).\n"
               "save_scans=%d\n"
               "; 1: instant scans. While Safir is hidden it watches the textbox and reads new text in the\n"
               "; background, so opening it shows the words at once. Uses ~110 KB and some battery.\n"
               "instant_scan=%d\n"
               "; 1: text hooks. For games with a script in sdmc:/switch/safir/hooks/ Safir reads the text\n"
               "; from the game itself, so opening it shows the words at once. Uses ~230 KB. Off with cheats.\n"
               "text_hook=%d\n"
               "; 1: when a game's script has no addresses for the installed version, try the script's own\n"
               "; version anyway (they often still fit after a small update). 0: no hooks then.\n"
               "text_hook_any_version=%d\n"
               "; Direct hook textbox skips capture. Pitch lines follow the kana reading.\n"
               "hook_panel=%d\npitch_accent=%d\n"
               "; Fix server (" SAFIR_FIX_HOST "), both off unless set to 1. fix_download: at game start,\n"
               "; download the game's hook fix (signed; for hooks that broke after a game update).\n"
               "; fix_report: when a game's hooks fail, send its title, version and hook status (with a\n"
               "; few characters of game text) so a fix can be made. Nothing else is sent.\n"
               "fix_download=%d\nfix_report=%d\n",
            combo, width,
            s_ocr_model_pref == OCR_MODEL_SMALL ? "small" : s_ocr_model_pref == OCR_MODEL_NORMAL ? "normal" : s_ocr_model_pref == OCR_MODEL_LARGE ? "large" : "auto",
            s_share_fb_cfg ? 1 : 0, s_use_spotter ? "textspot8" : "classic", tsl::cfg::twoFingerLaunch ? 1 : 0,
            s_save_scans ? 1 : 0, s_instant ? 1 : 0, s_hook_on ? 1 : 0, s_hook_any_version ? 1 : 0,
            s_hook_panel_cfg ? 1 : 0, s_pitch ? 1 : 0, s_fix_download ? 1 : 0, s_fix_report ? 1 : 0);
    fprintf(f, "; Anki (AnkiConnect add-on on a PC; Settings > Anki PC finds it). In AnkiConnect's config\n"
               "; set \"webBindAddress\": \"0.0.0.0\" so the Switch can reach it. - in the popup previews a card.\n"
               "anki_host=%s\nanki_deck=%s\nanki_model=%s\nanki_front=%s\nanki_back=%s\nanki_key=%s\n",
            s_anki.host, s_anki.deck, s_anki.model, s_anki.front, s_anki.back, s_anki.key);
    fclose(f);
}

static void load_scan_combo(void) {
    std::string combo = kDefaultScanCombo;
    s_scan_on_open_cfg = true;
    safir_anki_settings_default(&s_anki);
    FILE *f = fopen(kConfigPath, "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq = '\0';
            std::string key = line, val = eq + 1;
            auto trim = [](std::string &t) {
                while (!t.empty() && isspace((unsigned char)t.back())) t.pop_back();
                while (!t.empty() && isspace((unsigned char)t.front())) t.erase(t.begin());
            };
            trim(key);
            trim(val);
            if (key == "scan_combo" && !val.empty()) combo = val;
            if (key == "save_scans") s_save_scans = (val == "1" || val == "on" || val == "true");
            if (key == "instant_scan") s_instant = (val == "1" || val == "on" || val == "true");
            if (key == "text_hook") s_hook_on = !(val == "0" || val == "off" || val == "false");
            if (key == "text_hook_any_version") s_hook_any_version = (val == "1" || val == "on" || val == "true");
            if (key == "fix_download") s_fix_download = (val == "1" || val == "on" || val == "true");
            if (key == "fix_report") s_fix_report = (val == "1" || val == "on" || val == "true");
            if (key == "anki_host") snprintf(s_anki.host, sizeof(s_anki.host), "%s", val.c_str());
            if (key == "anki_deck" && !val.empty()) snprintf(s_anki.deck, sizeof(s_anki.deck), "%s", val.c_str());
            if (key == "anki_model" && !val.empty()) snprintf(s_anki.model, sizeof(s_anki.model), "%s", val.c_str());
            if (key == "anki_front" && !val.empty()) snprintf(s_anki.front, sizeof(s_anki.front), "%s", val.c_str());
            if (key == "anki_back" && !val.empty()) snprintf(s_anki.back, sizeof(s_anki.back), "%s", val.c_str());
            if (key == "anki_key") snprintf(s_anki.key, sizeof(s_anki.key), "%s", val.c_str());
            if (key == "ocr_model") {
                s_ocr_model_pref = val == "small" ? OCR_MODEL_SMALL : val == "normal" ? OCR_MODEL_NORMAL : val == "large" ? OCR_MODEL_LARGE : OCR_MODEL_AUTO;
            }
            if (key == "share_popup_memory") s_share_fb = s_share_fb_cfg = (val == "1" || val == "on" || val == "true");
            if (key == "line_finder") s_use_spotter = (val != "classic");
            if (key == "pitch_accent") s_pitch = (val == "1" || val == "true" || val == "on");
            if (key == "hook_panel") s_hook_panel_cfg = (val == "1" || val == "on" || val == "true");
            if (key == "scan_on_open") s_scan_on_open_cfg = !(val == "0" || val == "off" || val == "false");
            if (key == "touch_scan") tsl::cfg::twoFingerLaunch = !(val == "0" || val == "off" || val == "false");
            if (key == "popup_width") {
                int wpx = atoi(val.c_str());
                if (wpx >= 480 && wpx <= 1024) s_forced_popup_width = wpx & ~15;
            }
        }
        fclose(f);
    } else {
        save_config(combo.c_str()); /* first start: write the defaults */
    }
    u64 keys = tsl::hlp::comboStringToKeys(combo);
    if (keys == 0) { /* unknown names: fall back rather than lose the shortcut */
        combo = kDefaultScanCombo;
        keys = tsl::hlp::comboStringToKeys(combo);
    }
    __atomic_store_n(&tsl::cfg::extraLaunchCombo, keys, __ATOMIC_RELEASE);
    copy_utf8_trunc(s_scan_combo_name, sizeof(s_scan_combo_name), combo.c_str());
}

/* First-start tutorial. It shows until the user finishes or skips it; then a marker file
 * keeps it off. Delete the file to see the tutorial again. */
static const char *kTutorialDonePath = "sdmc:/config/safir/tutorial_done";
static const int kTutorialPages = 4;
static int s_tutorial_page = -1; /* -1 = off */
static bool s_dictionary_menu = false;
static bool s_update_app = false; /* s_dictionary_menu shows the software update instead */
/* The update states belong to the job that ran last; the other menu shows idle. */
static int update_menu_state(unsigned *percent) {
    int state = dict_update_state(percent);
    return update_job() == (s_update_app ? UPDATE_APP : UPDATE_DICT) ? state : DICT_IDLE;
}
static bool update_busy(void) {
    int state = dict_update_state(nullptr);
    return state == DICT_CHECKING || state == DICT_FETCHING;
}

static void load_tutorial_state(void) {
    FILE *f = fopen(kTutorialDonePath, "r");
    if (f) fclose(f);
    s_tutorial_page = f ? -1 : 0;
}

static void finish_tutorial(void) {
    s_tutorial_page = -1;
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/safir", 0777);
    FILE *f = fopen(kTutorialDonePath, "w");
    if (f) {
        fputs("Delete this file to see the Safir tutorial again.\n", f);
        fclose(f);
    }
}

static const char *tutorial_title(int page) {
    static const char *kTitles[kTutorialPages] = { "Welcome to Safir", "Pick a word", "Read the popup",
                                                   "More controls" };
    return kTitles[page];
}

static std::string tutorial_body(int page) {
    char buf[512];
    switch (page) {
    case 0:
        snprintf(buf, sizeof(buf),
                 "Safir reads the Japanese text on the game screen and shows dictionary entries for its words. "
                 "Each time Safir opens, it scans the screen.\n"
                 "In a game, press %s to open Safir and scan. Press %s again to go back to the game.",
                 s_scan_combo_name, s_scan_combo_name);
        break;
    case 1:
        snprintf(buf, sizeof(buf),
                 ": previous/next word.\n"
                 ": previous/next line.\n"
                 "Touch a word to select it.\n"
                 ": open or close the dictionary popup.");
        break;
    case 2:
        snprintf(buf, sizeof(buf),
                 " or right stick left/right: previous/next dictionary entry.\n"
                 " or right stick up/down: scroll the meanings.\n"
                 "Tap the popup: next entry.\n"
                 ": preview an Anki card.");
        break;
    default:
        snprintf(buf, sizeof(buf),
                 ": scan the screen again.\n"
                 ": settings (OCR model, textbox region, Anki PC).\n"
                 ": close the popup, or go back to the game.\n"
                 ": unload Safir.");
        break;
    }
    return buf;
}

/* ------------------------------------------------------------------------- */
/* Popup UI                                                                  */
/* ------------------------------------------------------------------------- */
/*
 * libtesla's layer is popup-sized (tsl::cfg::FloatingLayer) and drawn at one framebuffer
 * pixel per screen pixel, then moved next to the selected word with setLayerPos(). Every
 * size below is in screen pixels. Outside the drawn popup the layer is transparent.
 *
 * Controls: D-pad left/right word, up/down line, L/R previous/next dictionary entry,
 * ZL/ZR or right stick scroll, A show/hide, Y rescan, B close, + exit to the Tesla menu.
 */
static const tsl::Color kBg      = { 0x1, 0x1, 0x2, 0xE };
static const tsl::Color kStrip   = { 0x0, 0x0, 0x1, 0xF };
static const tsl::Color kAccent  = { 0x3, 0x9, 0xF, 0xF };
static const tsl::Color kText    = { 0xF, 0xF, 0xF, 0xF };
static const tsl::Color kGloss   = { 0xE, 0xE, 0xE, 0xF };
static const tsl::Color kDim     = { 0x9, 0x9, 0xA, 0xF };
static const tsl::Color kReading = { 0xA, 0xD, 0xF, 0xF };
static const tsl::Color kRule    = { 0x9, 0xD, 0x9, 0xF };
static const tsl::Color kNone    = { 0x0, 0x0, 0x0, 0x0 };

/* Three sizes only: every (character, size) pair is a separate cached bitmap. */
static const float kHeadFont = 26.0f, kBodyFont = 17.0f, kSmallFont = 14.0f;
static const float kStripFont = kBodyFont, kReadFont = kBodyFont, kGlossFont = kBodyFont, kRuleFont = kSmallFont;
static const s32 kGlossLine = 23, kPad = 12;

static int s_sel = -1;            /* selected word, -1 = none */
static bool s_popup = false;      /* popup visible */
static int s_scroll = 0;          /* first glossary line shown */
static bool s_scan_on_show = true;

/* Every dictionary entry for the selected word (safir_dict_lookup_all), read on selection. */
struct EntryView {
    std::string headword, reading, rule, gloss, surface;
};
static std::vector<EntryView> s_entries;
static int s_entry = 0;           /* entry shown */
static int s_entries_for = -1;    /* word index s_entries belongs to */
static const size_t kMaxEntries = 24;

static void load_entries(int word) {
    s_entries.clear();
    s_entry = 0;
    s_scroll = 0;
    s_entries_for = word;
    if (word < 0 || word >= (int)s_scan_words.size() || !s_dict_loaded) return;
    const ScanWord &w = s_scan_words[word];
    if (w.line >= s_scan_lines.size()) return;
    const std::vector<uint32_t> &cps = s_scan_lines[w.line];

    static SafirTextLine line; /* large: keep it off the stack */
    memset(&line, 0, sizeof(line));
    line.char_count = (uint16_t)std::min<size_t>(cps.size(), SAFIR_MAX_CHARS_PER_LINE);
    for (uint16_t k = 0; k < line.char_count; ++k) line.chars[k].codepoint = cps[k];

    static SafirDictMatch matches[kMaxEntries];
    static char gloss[1536];
    size_t n = safir_dict_lookup_all(&s_switch_dict, &line, w.char_start, matches, kMaxEntries);
    /* Entries as long as the word the line split chose come first (stable: their own order
     * is by cost), so the top entry is the word that is highlighted. */
    std::stable_partition(matches, matches + n,
                          [&](const SafirDictMatch &m) { return m.matched_chars == w.char_count; });
    for (size_t i = 0; i < n; ++i) {
        char hw[64], rd[64];
        if (!safir_dict_read_entry(&s_switch_dict, &matches[i], hw, sizeof(hw), rd, sizeof(rd), gloss, sizeof(gloss)))
            continue;
        SafirTextLine piece;
        memset(&piece, 0, sizeof(piece));
        piece.char_count = std::min<uint16_t>(matches[i].matched_chars, (uint16_t)(line.char_count - w.char_start));
        memcpy(piece.chars, &line.chars[w.char_start], piece.char_count * sizeof(SafirCharBox));
        char surface[SAFIR_MAX_CHARS_PER_LINE * 4 + 1];
        safir_text_line_to_utf8(&piece, surface, sizeof(surface));
        s_entries.push_back({ hw, strcmp(rd, hw) == 0 ? std::string() : std::string(rd), matches[i].rule, gloss, surface });
    }
}

static void select_word(int idx) {
    if (s_scan_words.empty()) { s_sel = -1; s_popup = false; return; }
    int n = (int)s_scan_words.size();
    s_sel = ((idx % n) + n) % n;
    s_popup = true;
    if (s_entries_for != s_sel) load_entries(s_sel);
    s_scroll = 0;
}

/* Nearest word on the previous (dir -1) / next (dir +1) line, by horizontal centre. */
static void select_line(int dir) {
    if (s_sel < 0) { select_word(0); return; }
    const ScanWord &cur = s_scan_words[s_sel];
    int target_line = -1;
    for (const ScanWord &w : s_scan_words) {
        int l = (int)w.line;
        if (dir > 0 && l > (int)cur.line && (target_line < 0 || l < target_line)) target_line = l;
        if (dir < 0 && l < (int)cur.line && (target_line < 0 || l > target_line)) target_line = l;
    }
    if (target_line < 0) return;
    s32 cx = (cur.x0 + cur.x1) / 2;
    int best = -1;
    s32 best_d = INT32_MAX;
    for (size_t i = 0; i < s_scan_words.size(); ++i) {
        const ScanWord &w = s_scan_words[i];
        if ((int)w.line != target_line) continue;
        s32 d = std::abs((w.x0 + w.x1) / 2 - cx);
        if (d < best_d) { best_d = d; best = (int)i; }
    }
    if (best >= 0) select_word(best);
}

/* Minus in the popup: the shown entry as a card, sent on the Anki thread. */
static void add_to_anki(void) {
    if (!s_anki.host[0]) {
        set_pill("Anki: no PC yet.  settings > Anki PC");
        return;
    }
    if (s_anki_job != ANKI_IDLE) {
        set_pill("Anki: busy...");
        return;
    }
    const ScanWord &w = s_scan_words[s_sel];
    const EntryView &e = s_entries[s_entry];
    const std::vector<uint32_t> *line = w.line < s_scan_lines.size() ? &s_scan_lines[w.line] : nullptr;
    char source[32];
    snprintf(source, sizeof(source), "%016llX", (unsigned long long)s_title_id);
    if (!safir_anki_card(e.headword.c_str(), e.reading.c_str(), e.gloss.c_str(), s_card_sentence && line ? line->data() : nullptr,
                    line ? line->size() : 0, w.char_start, w.char_count, s_title_id ? source : "", s_anki_front,
                    sizeof(s_anki_front), s_anki_back, sizeof(s_anki_back)) ||
        safir_anki_add_note_request(&s_anki, s_anki_front, s_anki_back, s_anki_req, sizeof(s_anki_req)) == 0) {
        snprintf(s_card_result, sizeof(s_card_result), "Card too long. Try without context.");
        return;
    }
    if (!anki_start(ANKI_SEND)) snprintf(s_card_result, sizeof(s_card_result), "Unable to start Anki. Try again.");
}

static void step_entry(int dir) {
    if (s_entries.empty()) return;
    int n = (int)s_entries.size();
    s_entry = ((s_entry + dir) % n + n) % n;
    s_scroll = 0;
}

static size_t utf8_len(unsigned char c) {
    return (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : 4;
}

/* Real advance of a string with libtesla's fonts (transparent colour = measure only). */
static s32 text_w(tsl::gfx::Renderer *r, const char *t, float size) {
    if (!t || !*t) return 0;
    return (s32)r->drawString(t, false, 0, 0, size, kNone).first;
}

/* t cut to max_w pixels with a trailing "…" (whole UTF-8 characters only). */
static std::string fit_text(tsl::gfx::Renderer *r, const char *t, float size, s32 max_w) {
    std::string s = t ? t : "";
    if (max_w <= 0) return {};
    if (text_w(r, s.c_str(), size) <= max_w) return s;
    const s32 ell = text_w(r, "…", size);
    if (ell > max_w) return {};
    while (!s.empty()) {
        size_t cut = s.size() - 1;
        while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) --cut;
        s.erase(cut);
        if (text_w(r, s.c_str(), size) + ell <= max_w) break;
    }
    return s + "…";
}

/* "1) a; b 2) c" -> one sense per line. */
static std::string senses_on_lines(const std::string &gloss) {
    std::string out;
    out.reserve(gloss.size() + 16);
    for (size_t i = 0; i < gloss.size(); ++i) {
        if (gloss[i] == ' ' && i + 2 < gloss.size() && gloss[i + 1] >= '2' && gloss[i + 1] <= '9' &&
            (gloss[i + 2] == ')' || (i + 3 < gloss.size() && isdigit((unsigned char)gloss[i + 2]) && gloss[i + 3] == ')'))) {
            out += '\n';
            continue;
        }
        out += gloss[i];
    }
    return out;
}

/* Word wrap with measured widths: English breaks at spaces, CJK anywhere. Continuation
 * lines of a numbered sense are indented. */
static std::vector<std::string> wrap_measured(tsl::gfx::Renderer *r, const std::string &text, float size, s32 max_w) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string para = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? text.size() + 1 : nl + 1;
        std::string cur;
        s32 cur_w = 0;
        size_t last_space = std::string::npos; /* byte index in cur */
        bool first = true;
        const s32 indent_w = text_w(r, "    ", size);
        for (size_t i = 0; i < para.size();) {
            size_t n = utf8_len((unsigned char)para[i]);
            std::string ch = para.substr(i, n);
            s32 cw = text_w(r, ch.c_str(), size);
            s32 limit = first ? max_w : max_w - indent_w;
            if (cur_w + cw > limit && !cur.empty()) {
                std::string rest;
                if (ch != " " && last_space != std::string::npos && last_space > 0) {
                    rest = cur.substr(last_space + 1);
                    cur.erase(last_space);
                }
                out.push_back(first ? cur : "    " + cur);
                first = false;
                cur = rest;
                cur_w = text_w(r, cur.c_str(), size);
                last_space = std::string::npos;
                if (ch == " ") { i += n; continue; }
                // Retry a long carried word at the narrower continuation width.
                if (cur_w + cw > max_w - indent_w && !cur.empty()) {
                    i -= cur.size();
                    cur.clear();
                    cur_w = 0;
                    continue;
                }
            }
            if (ch == " ") last_space = cur.size();
            cur += ch;
            cur_w += cw;
            i += n;
        }
        if (!cur.empty() || first) out.push_back(first ? cur : "    " + cur);
    }
    return out;
}

/* Popup layout, recomputed only when the word, entry or popup width changes. */
struct PopupLayout {
    int word = -2, entry = -2, width = 0;
    std::vector<std::string> gloss;
    char pitch[64] = {};
    int accent = 0, accents = 0;
    bool has_rule = false;
};
static PopupLayout s_layout;

/* Screen-space rectangle of the popup this frame (for touch). */
static s32 s_pop_x = 0, s_pop_y = 0, s_pop_w = 0, s_pop_h = 0;

/* Moving the layer takes effect at once, while the frame on screen is still the one drawn
 * for the old position: for one frame the old popup showed at the new place (the doubled
 * popup in the console video). So a move first presents one transparent frame, then moves
 * the layer, then draws. Returns false for the frame that must stay empty. */
static bool s_move_pending = false;

static bool move_layer(tsl::gfx::Renderer *r, s32 x, s32 y) {
    const s32 W = tsl::cfg::FramebufferWidth, H = tsl::cfg::FramebufferHeight;
    x = std::clamp<s32>(x, 0, 1280 - W);
    y = std::clamp<s32>(y, 0, 720 - H);
    const u16 vx = (u16)(x * 3 / 2), vy = (u16)(y * 3 / 2);
    if (vx == tsl::cfg::LayerPosX && vy == tsl::cfg::LayerPosY) {
        s_move_pending = false;
        return true;
    }
    if (!s_move_pending) {
        s_move_pending = true; /* this frame: empty */
        return false;
    }
    s_move_pending = false;    /* the empty frame is on screen now: safe to move */
    r->setLayerPos(vx, vy);
    return true;
}

/* The text block a word belongs to: its line plus the lines directly above and below it
 * (overlapping horizontally, at most about one line apart). The popup goes outside it. */
static void word_text_block(const ScanWord &w, s32 *bx0, s32 *by0, s32 *bx1, s32 *by1) {
    *bx0 = w.x0; *by0 = w.y0; *bx1 = w.x1; *by1 = w.y1;
    if (w.line < s_line_box_n) {
        const s32 *l = s_line_box[w.line];
        *bx0 = std::min(*bx0, l[0]); *by0 = std::min(*by0, l[1]);
        *bx1 = std::max(*bx1, l[2]); *by1 = std::max(*by1, l[3]);
    }
    bool grew = true;
    while (grew) {
        grew = false;
        for (unsigned k = 0; k < s_line_box_n; ++k) {
            const s32 *l = s_line_box[k];
            if (l[2] == 0) continue;                                                      /* empty line */
            if (l[0] >= *bx0 && l[1] >= *by0 && l[2] <= *bx1 && l[3] <= *by1) continue; /* inside */
            const s32 lh = std::max<s32>(8, l[3] - l[1]);
            bool over_x = l[0] < *bx1 && l[2] > *bx0;
            bool near_y = l[1] <= *by1 + lh && l[3] >= *by0 - lh;
            if (over_x && near_y) {
                *bx0 = std::min(*bx0, l[0]); *by0 = std::min(*by0, l[1]);
                *bx1 = std::max(*bx1, l[2]); *by1 = std::max(*by1, l[3]);
                grew = true;
            }
        }
    }
}

static s32 layer_x(void) { return (s32)tsl::cfg::LayerPosX * 2 / 3; }
static s32 layer_y(void) { return (s32)tsl::cfg::LayerPosY * 2 / 3; }

/* ------------------------------------------------------------------------- */
/* Settings screen (X): everything config.ini and games.ini hold, changed in   */
/* the overlay itself. Up/down picks a row, A or left/right changes it, B/X    */
/* closes. Every change is written at once.                                    */
/* ------------------------------------------------------------------------- */
static void refresh_game_region(void);
static bool s_settings = false;
static int s_set_row = 0;
static bool s_combo_edit = false;
static int s_combo_cursor = 0;
static u64 s_combo_mask = 0;
static constexpr u64 kComboKeys[] = {
    HidNpadButton_L, HidNpadButton_R, HidNpadButton_ZL, HidNpadButton_ZR,
    HidNpadButton_StickL, HidNpadButton_StickR, HidNpadButton_Left, HidNpadButton_Right,
    HidNpadButton_Up, HidNpadButton_Down, HidNpadButton_A, HidNpadButton_B,
    HidNpadButton_X, HidNpadButton_Y, HidNpadButton_Minus, HidNpadButton_Plus
};
static char s_set_note[96] = "";

/* cmd file "restart" (hook thread): nx-ovlloader loads safir.ovl again when this one exits,
 * so a new build runs without buttons or a reboot. Started hidden (no --skipCombo). */
static volatile bool s_restarting = false;
static volatile bool s_unloading = false;
static void restart_self(void) {
    s_restarting = true;
    envSetNextLoad("sdmc:/switch/.overlays/safir.ovl", "safir.ovl");
    tsl::impl::requestCloseFromThread();
}
static void cmd_show_self(void) { tsl::impl::requestShowFromThread(); }
static void cmd_unload_self(void) {
    s_unloading = true;
    tsl::impl::requestCloseFromThread();
}
static int cmd_is_open(void) { return tsl::impl::isOverlayOpen() ? 1 : 0; }
static void write_state_file(void);

/* cmd file "reload": config.ini again, but what only a start can change stays as it is. */
static void reload_config_live(void) {
    const bool instant = s_instant, share = s_share_fb, share_cfg = s_share_fb_cfg, hook = s_hook_on,
               spot = s_use_spotter;
    const int width = s_forced_popup_width, model = s_ocr_model_pref;
    load_scan_combo();
    s_instant = instant;
    s_share_fb = share;
    s_share_fb_cfg = share_cfg;
    s_hook_on = hook;
    s_use_spotter = spot;
    s_forced_popup_width = width;
    s_ocr_model_pref = model;
    text_hook_set_online(s_fix_download, s_fix_report);
    evlog("config.ini read again (cmd file)");
}

enum SettingRow {
    SET_GAME,        /* this game's textbox: info */
    SET_AUTO_BOX,    /* find the textbox on this screen */
    SET_EDIT_BOX,    /* draw it by hand */
    SET_GAME_RESET,  /* forget this game's textbox */
    SET_INSTANT,
    SET_TEXT_HOOK,
    SET_HOOK_PANEL,
    SET_COMBO,
    SET_PITCH,
    SET_DICTIONARIES,
    SET_APP_UPDATE,  /* download a newer safir.ovl */
    SET_FIX_DOWNLOAD, /* fix server: download hook fixes */
    SET_FIX_REPORT,   /* fix server: send hook reports */
    SET_OCR_MODEL,
    SET_TOUCH_SCAN,
    SET_SAVE_SCANS,
    SET_ANKI,        /* the PC with AnkiConnect */
    SET_ANKI_DECK,   /* picked from Anki's own list */
    SET_ANKI_MODEL,
    SET_ANKI_WORD,
    SET_ANKI_ANSWER,
    SET_ROWS
};

static bool game_has_region(void) { return s_title_id != 0 && s_region_saved; }

/* Textbox editor: a map of the last screenshot with the box on it. */
static bool s_edit = false;
static SafirRect s_edit_rect;
static SafirRect s_edit_start; /* Y goes back to this */
static bool s_suggest_after_scan = false; /* "Find the textbox": scan the full screen, then suggest */
static u64 s_offered_title = 0;           /* the "textbox found" tip is shown once per game */

/* The editor's map when the last scan was not of the full screen: a fresh screenshot at 1/8
 * scale, captured into the model's memory like a scan. */
static void refresh_editor_thumb(void) {
    if (!s_ocr_loaded) return;
    size_t lent = 0, jpeg_size = 0;
    void *buf = lend_model_memory(&lent);
    if (!buf) return;
    const u64 t0 = armGetSystemTick();
    const Result rc = safir_capture_jpeg_only(buf, lent, &jpeg_size);
    if (R_SUCCEEDED(rc)) {
        uint16_t tw = 0, th = 0;
        s_scan_thumb_ok = safir_jpeg_thumb8((const uint8_t *)buf, jpeg_size, safir_rect_make(0, 0, 1280, 720),
                                            s_scan_thumb, sizeof(s_scan_thumb), &tw, &th) == 0 && tw == 160 && th == 90;
    }
    if (!safir_ocr_vocr_restore_weights(s_switch_ocr)) evlog("editor: OCR model could not be re-read");
    evlog("editor: map screenshot %04u-%04u in %u ms", 2000u + R_MODULE(rc), R_DESCRIPTION(rc), (unsigned)ms_since(t0));
}

static void open_editor(SafirRect r) {
    s_edit = true;
    s_edit_rect = r;
    s_edit_start = r;
}

static void editor_nudge(int dx, int dy, int dw, int dh) {
    int x = s_edit_rect.x + dx, y = s_edit_rect.y + dy, w = s_edit_rect.w + dw, h = s_edit_rect.h + dh;
    w = std::clamp(w, 64, 1280);
    h = std::clamp(h, 32, 720);
    x = std::clamp(x, 0, 1280 - w);
    y = std::clamp(y, 0, 720 - h);
    s_edit_rect = safir_rect_make((uint16_t)(x & ~1), (uint16_t)(y & ~1), (uint16_t)(w & ~1), (uint16_t)(h & ~1));
}

static void setting_text(int row, char *label, size_t lcap, char *value, size_t vcap) {
    value[0] = '\0';
    switch (row) {
    case SET_GAME:
        if (s_title_id == 0) {
            snprintf(label, lcap, "No game running");
            snprintf(value, vcap, "full screen");
        } else {
            snprintf(label, lcap, "Game %016llX textbox", (unsigned long long)s_title_id);
            if (game_has_region())
                snprintf(value, vcap, "%u,%u %ux%u", s_scan_rect.x, s_scan_rect.y, s_scan_rect.w, s_scan_rect.h);
            else snprintf(value, vcap, "full screen");
        }
        break;
    case SET_AUTO_BOX:
        snprintf(label, lcap, "Find the textbox on this screen");
        snprintf(value, vcap, "A");
        break;
    case SET_EDIT_BOX:
        snprintf(label, lcap, "Set the textbox by hand");
        snprintf(value, vcap, "A");
        break;
    case SET_GAME_RESET:
        snprintf(label, lcap, "Reset this game (full screen again)");
        snprintf(value, vcap, "%s", game_has_region() ? "A" : "-");
        break;
    case SET_INSTANT:
        snprintf(label, lcap, "Instant scan (reads new text in the background)");
        snprintf(value, vcap, "%s", s_instant ? "On" : "Off");
        break;
    case SET_TEXT_HOOK:
        snprintf(label, lcap, "Text hooks: game text without OCR (after restart)");
        snprintf(value, vcap, "%s", !s_hook_on ? "Off" : s_hook_started ? "On" : s_hook_low_mem ? "Off: memory" : "On (restart)");
        break;
    case SET_HOOK_PANEL:
        snprintf(label, lcap, "Instant hook textbox");
        snprintf(value, vcap, "%s", s_hook_panel_cfg ? "Safir" : "Game");
        break;
    case SET_COMBO:
        snprintf(label, lcap, "Scan buttons");
        snprintf(value, vcap, "%s", s_scan_combo_name);
        break;
    case SET_DICTIONARIES:
        snprintf(label, lcap, "Dictionaries");
        snprintf(value, vcap, "Download / update");
        break;
    case SET_APP_UPDATE:
        snprintf(label, lcap, "Safir software update");
        snprintf(value, vcap, "v%u", (unsigned)SAFIR_APP_VERSION);
        break;
    case SET_PITCH:
        snprintf(label, lcap, "Pitch accent");
        snprintf(value, vcap, "%s", s_pitch ? "On" : "Off");
        break;
    case SET_FIX_DOWNLOAD:
        snprintf(label, lcap, "Download hook fixes (fix server)");
        snprintf(value, vcap, "%s", s_fix_download ? "On" : "Off");
        break;
    case SET_FIX_REPORT:
        snprintf(label, lcap, "Send hook reports (fix server)");
        snprintf(value, vcap, "%s", s_fix_report ? "On" : "Off");
        break;
    case SET_OCR_MODEL:
        snprintf(label, lcap, "OCR model (active: %s)", s_ocr_model_label);
        snprintf(value, vcap, "%s", s_ocr_model_pref == OCR_MODEL_SMALL ? "Small" : s_ocr_model_pref == OCR_MODEL_NORMAL ? "Normal" : s_ocr_model_pref == OCR_MODEL_LARGE ? "Large" : "Auto");
        break;
    case SET_TOUCH_SCAN:
        snprintf(label, lcap, "Two-finger touch scans");
        snprintf(value, vcap, "%s", tsl::cfg::twoFingerLaunch ? "On" : "Off");
        break;
    case SET_SAVE_SCANS:
        snprintf(label, lcap, "Keep screenshots (bug reports)");
        snprintf(value, vcap, "%s", s_save_scans ? "On" : "Off");
        break;
    case SET_ANKI:
        snprintf(label, lcap, "Anki PC (A: find)");
        snprintf(value, vcap, "%s", s_anki_job == ANKI_SCAN ? "searching..." : s_anki.host[0] ? s_anki.host : "not set");
        break;
    case SET_ANKI_DECK:
        snprintf(label, lcap, "%s", s_anki_decks_n > 0 ? "Anki deck (\uE07B\uE07C)" : "Anki deck (A: load list)");
        snprintf(value, vcap, "%s", s_anki_job == ANKI_LISTS ? "loading..." : s_anki.deck);
        break;
    case SET_ANKI_WORD:
    case SET_ANKI_ANSWER:
        snprintf(label, lcap, "%s", row == SET_ANKI_WORD ? "Word field" : "Answer field");
        snprintf(value, vcap, "%s", row == SET_ANKI_WORD ? s_anki.front : s_anki.back);
        break;
    case SET_ANKI_MODEL:
        snprintf(label, lcap, "%s", s_anki_models_n > 0 ? "Note type (\uE07B\uE07C)" : "Note type (A: load list)");
        if (s_anki_job == ANKI_LISTS || s_anki_job == ANKI_FIELDS) snprintf(value, vcap, "loading...");
        else snprintf(value, vcap, "%s: %s / %s", s_anki.model, s_anki.front, s_anki.back);
        break;
    default:
        label[0] = '\0';
    }
}

/* dir: +1 / -1 (left/right), 0 = A. */
static void setting_change(int row, int dir) {
    const int step = dir == 0 ? 1 : dir;
    s_set_note[0] = '\0';
    switch (row) {
    case SET_DICTIONARIES:
    case SET_APP_UPDATE:
        if (!dir) {
            s_update_app = row == SET_APP_UPDATE;
            s_dictionary_menu = true;
        }
        return;
    case SET_AUTO_BOX:
        if (dir != 0) return;
        if (s_title_id == 0) { snprintf(s_set_note, sizeof(s_set_note), "No game running."); return; }
        /* A full-screen scan first (the saved box would hide the rest of the screen). */
        s_suggest_after_scan = true;
        s_scan_rect = safir_rect_make(0, 0, SAFIR_SCREEN_WIDTH, SAFIR_SCREEN_HEIGHT);
        s_capture_failures = 0;
        start_scan();
        return;
    case SET_EDIT_BOX:
        if (dir != 0) return;
        if (s_title_id == 0) { snprintf(s_set_note, sizeof(s_set_note), "No game running."); return; }
        refresh_editor_thumb();
        open_editor(game_has_region() ? s_scan_rect : safir_default_dialogue_rect());
        return;
    case SET_GAME_RESET:
        if (dir != 0) return;
        if (s_title_id != 0 && game_has_region() && safir_games_ini_remove(kGamesIniPath, s_title_id)) {
            s_region_known = false;
            refresh_game_region();
            snprintf(s_set_note, sizeof(s_set_note), "This game scans the full screen again.");
        }
        return;
    case SET_TEXT_HOOK: {
        s_hook_on = !s_hook_on;
        char st[96];
        text_hook_status(st, sizeof(st), nullptr);
        snprintf(s_set_note, sizeof(s_set_note), "Takes effect the next time Safir starts. Now: %s", st);
        break;
    }
    case SET_HOOK_PANEL:
        s_hook_panel_cfg = !s_hook_panel_cfg;
        snprintf(s_set_note, sizeof(s_set_note), "%s", s_hook_panel_cfg
                     ? "Next open uses hooked text directly. Y forces OCR."
                     : "Match text to the game screen on open.");
        break;
    case SET_COMBO:
        s_combo_edit = true;
        s_combo_cursor = 0;
        s_combo_mask = tsl::hlp::comboStringToKeys(s_scan_combo_name);
        return;
    case SET_PITCH: {
        s_pitch = !s_pitch;
        s_layout.word = -2;
        FILE *pf = s_pitch ? fopen(dict_update_path(true), "rb") : nullptr;
        snprintf(s_set_note, sizeof(s_set_note), "%s", !s_pitch ? "Pitch hidden." : pf ?
                 "Line above = high, below = low. A final step marks a drop." : "Missing switch/safir/pitch.bin");
        if (pf) fclose(pf);
        break;
    }
    case SET_FIX_DOWNLOAD:
    case SET_FIX_REPORT:
        if (row == SET_FIX_DOWNLOAD) s_fix_download = !s_fix_download;
        else s_fix_report = !s_fix_report;
        text_hook_set_online(s_fix_download, s_fix_report);
        snprintf(s_set_note, sizeof(s_set_note), "%s", row == SET_FIX_DOWNLOAD
                     ? "Fixes for hooks that broke after a game update, signed. From the next game start."
                     : "Sends title, version and hook status (a few characters of game text) to the fix server.");
        break;
    case SET_OCR_MODEL:
        s_ocr_model_pref = (s_ocr_model_pref + 4 + step) % 4;
        snprintf(s_set_note, sizeof(s_set_note), "%s", s_ocr_model_pref == OCR_MODEL_LARGE ?
                 "Large needs extra memory. Falls back to Auto." : "Restart Safir to apply.");
        break;
    case SET_INSTANT:
        if (!s_instant) {
            if (!prescan_enable(s_set_note, sizeof(s_set_note))) return; /* the note says why */
            s_instant = true;
            snprintf(s_set_note, sizeof(s_set_note), "On: close Safir, advance the text, open it again.");
        } else {
            s_instant = false;
            s_pre_ready = false;
        }
        break;
    case SET_TOUCH_SCAN: tsl::cfg::twoFingerLaunch = !tsl::cfg::twoFingerLaunch; break;
    case SET_SAVE_SCANS: s_save_scans = !s_save_scans; break;
    case SET_ANKI:
        if (dir == 0) {
            if (anki_start(ANKI_SCAN)) snprintf(s_set_note, sizeof(s_set_note), "Looking for Anki on the network...");
            return;
        }
        if (s_anki_job != ANKI_IDLE || s_anki_found_n < 2) return;
        {
            int cur = 0;
            for (int i = 0; i < s_anki_found_n; ++i)
                if (strcmp(s_anki_found[i], s_anki.host) == 0) cur = i;
            cur = (cur + dir + s_anki_found_n) % s_anki_found_n;
            snprintf(s_anki.host, sizeof(s_anki.host), "%s", s_anki_found[cur]);
        }
        break;
    case SET_ANKI_WORD:
    case SET_ANKI_ANSWER: {
        if (s_anki_job != ANKI_IDLE) return;
        if (!s_anki.host[0]) { snprintf(s_set_note, sizeof(s_set_note), "Find your Anki PC first."); return; }
        if (s_anki_fields_n < 2 || strcmp(s_anki_job_model, s_anki.model)) {
            if (anki_start(ANKI_FIELDS)) snprintf(s_set_note, sizeof(s_set_note), "Reading note fields...");
            return;
        }
        char *dst = row == SET_ANKI_WORD ? s_anki.front : s_anki.back;
        char *other = row == SET_ANKI_WORD ? s_anki.back : s_anki.front;
        int at = 0;
        for (int i = 0; i < s_anki_fields_n; ++i) if (!strcmp(dst, s_anki_fields[i])) at = i;
        for (int k = 0; k < s_anki_fields_n; ++k) {
            at = (at + (dir < 0 ? -1 : 1) + s_anki_fields_n) % s_anki_fields_n;
            const char *next = s_anki_fields[at];
            if (strlen(next) >= sizeof(s_anki.front)) continue;
            if (!strcmp(next, other)) copy_utf8_trunc(other, sizeof(s_anki.front), dst);
            copy_utf8_trunc(dst, sizeof(s_anki.front), next);
            break;
        }
        break;
    }
    case SET_ANKI_DECK:
    case SET_ANKI_MODEL: {
        if (s_anki_job != ANKI_IDLE) return;
        if (!s_anki.host[0]) { snprintf(s_set_note, sizeof(s_set_note), "Find the Anki PC first (row above)."); return; }
        const bool deck = row == SET_ANKI_DECK;
        const int n = deck ? s_anki_decks_n : s_anki_models_n;
        if (dir == 0 || n <= 0) { /* load (or reload) the lists */
            if (anki_start(ANKI_LISTS)) snprintf(s_set_note, sizeof(s_set_note), "Asking Anki for its decks...");
            return;
        }
        char (*list)[64] = deck ? s_anki_decks : s_anki_models;
        char *cur = deck ? s_anki.deck : s_anki.model;
        const size_t cap = deck ? sizeof(s_anki.deck) : sizeof(s_anki.model);
        int at = -1;
        for (int i = 0; i < n; ++i)
            if (strcmp(list[i], cur) == 0) at = i;
        /* Next name that fits the setting (a name too long for it is skipped). */
        for (int k = 0; k < n; ++k) {
            at = at < 0 ? (dir > 0 ? 0 : n - 1) : (at + dir + n) % n;
            if (strlen(list[at]) < cap) break;
        }
        if (strlen(list[at]) >= cap) return;
        snprintf(cur, cap, "%s", list[at]);
        if (!deck && anki_start(ANKI_FIELDS)) snprintf(s_set_note, sizeof(s_set_note), "Reading the fields of %s...", cur);
        break;
    }
    default: return;
    }
    save_config(s_scan_combo_name);
    evlog("settings: row %d changed", row);
}

/* ---- Text hooks: the game's own text, on the game's own glyphs ----
 * When the hook thread has text for the running game, opening Safir puts that text on a
 * textbox grid measured for the game (safir_hook_layout.h): every character gets the screen
 * box of the game's glyph, with no panel, so words, touch and the popup work as after a scan.
 * A game can draw text in more than one place (CROSS+CHANNEL: a textbox, and full-screen
 * prologue pages), so up to SAFIR_HOOK_GEO_MAX grids are kept per game. Each open takes a
 * screenshot and checks which grid shows the hooked text (safir_hook_geo_score, ~one JPEG
 * pass); when none does (a new place, or a line the hook missed) the open runs OCR, and that
 * scan measures the grid it saw and saves it in hook_layout.ini. */
static bool s_hook_view = false; /* the scan words come from the hooked text */
static SafirRect s_hv;           /* the hooked rows, screen pixels */
static bool s_hook_panel = false; /* this view draws the hooked text in Safir's own panel */
static SafirRect s_hp;            /* that panel, screen pixels (layer-wide) */
static u32 s_hook_gen_logged = 0;
static const char *kHookGeoPath = "sdmc:/config/safir/hook_layout.ini";
static SafirHookGeo s_hook_geos[SAFIR_HOOK_GEO_MAX]; /* newest first */
static bool s_hook_geo_unverified[SAFIR_HOOK_GEO_MAX];
static bool s_hook_geo_disk[SAFIR_HOOK_GEO_MAX];
static int s_hook_geo_n = 0;
static u64 s_hook_geo_title = 0; /* the title s_hook_geos were loaded for */
static bool s_hook_verified_ok = false;
static u64 s_hook_verified_title = 0;
static u32 s_hook_verified_session = 0;
static SafirHookGeo s_hook_verified_geo = {};
static unsigned s_hook_verified_rows = 0;
static unsigned s_hook_direct_streak = 0;
static u64 s_hook_last_title = 0;
static u32 s_hook_last_session = 0;
static u32 s_hook_last_seq = 0;

static void hook_trust_clear(void) {
    s_hook_verified_ok = false;
    s_hook_verified_title = 0;
    s_hook_verified_session = 0;
    s_hook_verified_rows = 0;
    s_hook_direct_streak = 0;
    memset(&s_hook_verified_geo, 0, sizeof(s_hook_verified_geo));
}

static void *hook_alloc(size_t n) { return malloc(n); }
static void hook_release(void *p) { free(p); }

static void hook_log_status(void) {
    if (!s_hook_started) return;
    char b[384];
    u32 gen = 0;
    text_hook_status(b, sizeof(b), &gen);
    if (gen == s_hook_gen_logged) return;
    s_hook_gen_logged = gen;
    evlog("%s", b);
}

static void write_state_file(void) {
    FILE *f = fopen("sdmc:/switch/safir/state.txt", "w");
    if (!f) return;
    char hst[256] = "text hooks off";
    if (s_hook_started) {
        u32 gen = 0;
        text_hook_status(hst, sizeof(hst), &gen);
    }
    const bool has_sel = s_sel >= 0 && s_sel < (int)s_scan_words.size();
    const ScanWord *sw = has_sel ? &s_scan_words[s_sel] : nullptr;
    fprintf(f,
            "build=%s %s\n"
            "title_id=%016llX\n"
            "overlay_open=%d\n"
            "layer_pos_vi=%u,%u\n"
            "layer_pos=%d,%d\n"
            "layer_size_vi=%u,%u\n"
            "fb_size=%u,%u\n"
            "hook_view=%d\n"
            "hook_panel=%d\n"
            "hook_panel_cfg=%d\n"
            "scan_on_open_cfg=%d\n"
            "popup=%d\n"
            "settings=%d\n"
            "scan_no=%u\n"
            "sel=%d\n"
            "word_count=%zu\n"
            "last_scan_ms=%u\n"
            "capture_diag=%s\n"
            "free_heap=%zu\n"
            "pill=%s\n"
            "hook_status=%s\n"
            "sel_word=%s\n"
            "sel_box=%d,%d,%d,%d\n",
            __DATE__, __TIME__, (unsigned long long)s_title_id, tsl::impl::isOverlayOpen() ? 1 : 0,
            (unsigned)tsl::cfg::LayerPosX, (unsigned)tsl::cfg::LayerPosY, layer_x(), layer_y(),
            (unsigned)tsl::cfg::LayerWidth, (unsigned)tsl::cfg::LayerHeight,
            (unsigned)tsl::cfg::FramebufferWidth, (unsigned)tsl::cfg::FramebufferHeight,
            s_hook_view ? 1 : 0, s_hook_panel ? 1 : 0, s_hook_panel_cfg ? 1 : 0,
            s_scan_on_open_cfg ? 1 : 0, s_popup ? 1 : 0, s_settings ? 1 : 0,
            (unsigned)s_scan_no, s_sel, s_scan_words.size(), (unsigned)s_last_scan_ms,
            safir_capture_last_diag(), largest_free_block(), s_pill, hst,
            sw ? sw->surface.c_str() : "",
            sw ? (int)sw->x0 : 0, sw ? (int)sw->y0 : 0, sw ? (int)sw->x1 : 0, sw ? (int)sw->y1 : 0);
    fclose(f);
}

static bool hook_geo_eq(const SafirHookGeo &a, const SafirHookGeo &b) {
    return a.x0 == b.x0 && a.y0 == b.y0 && a.pitch16 == b.pitch16 && a.line_h == b.line_h &&
           a.char_h == b.char_h && a.cols == b.cols && a.wrap_w == b.wrap_w;
}

static bool hook_geo_save(void);

static void hook_geo_load(void) {
    if (s_hook_geo_title == s_title_id) return;
    s_hook_geo_title = s_title_id;
    s_hook_geo_n = 0;
    memset(s_hook_geo_unverified, 0, sizeof(s_hook_geo_unverified));
    memset(s_hook_geo_disk, 0, sizeof(s_hook_geo_disk));
    hook_trust_clear();
    FILE *f = fopen(kHookGeoPath, "r");
    if (!f) return;
    bool had_dups = false;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        SafirHookGeo g = {};
        int is_legacy = 0;
        if (line[0] == '#' || !safir_hook_geo_parse_ex(line, s_title_id, &g, &is_legacy)) continue;
        int dup_idx = -1;
        for (int i = 0; i < s_hook_geo_n; ++i)
            if (safir_hook_geo_same(&g, &s_hook_geos[i])) { dup_idx = i; break; }
        if (dup_idx >= 0) {
            had_dups = true;
            if (s_hook_geos[dup_idx].wrap_w == 0 && g.wrap_w > 0) {
                s_hook_geos[dup_idx] = g;
                s_hook_geo_disk[dup_idx] = true;
                s_hook_geo_unverified[dup_idx] = false;
            }
            continue;
        }
        if (s_hook_geo_n < SAFIR_HOOK_GEO_MAX) {
            s_hook_geos[s_hook_geo_n] = g;
            s_hook_geo_disk[s_hook_geo_n] = true;
            s_hook_geo_unverified[s_hook_geo_n] = (is_legacy != 0 && g.wrap_w == 0);
            s_hook_geo_n++;
        } else {
            had_dups = true;
        }
    }
    fclose(f);
    if (had_dups) hook_geo_save();
}

/* The file keeps up to SAFIR_HOOK_GEO_MAX lines per title, newest first: rewrite it with this
 * title's lines replaced (older files had one line per title or omit wrap_w; they read the same). */
static bool hook_geo_save(void) {
    static char keep[4096];
    size_t used = 0;
    char tid[17];
    snprintf(tid, sizeof(tid), "%016llX", (unsigned long long)s_title_id);
    if (FILE *in = fopen(kHookGeoPath, "r")) {
        char line[128];
        while (fgets(line, sizeof(line), in)) {
            if (line[0] == '#' || strncmp(line, tid, 16) == 0) continue;
            const size_t n = strlen(line);
            if (used + n + 1 < sizeof(keep)) { memcpy(keep + used, line, n); used += n; }
        }
        fclose(in);
    }
    FILE *f = fopen(kHookGeoPath, "w");
    if (!f) return false;
    fprintf(f, "# Safir: where each game draws its text (title x0 y0 pitch*16 line_h char_h cols [wrap_w]).\n"
               "# Measured from an OCR scan of hooked text, up to %d places per game (newest first);\n"
               "# delete a line to measure that place again.\n", SAFIR_HOOK_GEO_MAX);
    fwrite(keep, 1, used, f);
    for (int i = 0; i < s_hook_geo_n; ++i) {
        if (!s_hook_geo_disk[i]) continue;
        char line[96];
        safir_hook_geo_format(s_title_id, &s_hook_geos[i], line, sizeof(line));
        fprintf(f, "%s\n", line);
    }
    fclose(f);
    return true;
}

/* After an OCR scan: when the screen shows the hooked text, measure the textbox grid. */
static void hook_calibrate(void) {
    if (!s_hook_started || s_title_id == 0) return;
    static uint32_t cps[SAFIR_HOOK_TEXT_MAX];
    TextHookMeta meta = {};
    const size_t n = text_hook_snapshot_meta(cps, SAFIR_HOOK_TEXT_MAX, &meta);
    if (!meta.attached || n == 0 || meta.title != s_title_id) return;
    hook_geo_load();
    SafirHookGeo g = {};
    if (!safir_hook_geo_fit(&s_ocr_res, cps, n, s_scan_rect, &g)) {
        evlog("hook layout: this scan does not show the hooked text (text #%u)", (unsigned)meta.seq);
        return;
    }
    const bool prov = safir_hook_geo_is_provisional(&g, cps, n) != 0;
    /* Kanon lower dialogue box: uniform narration lines omit bracket variance in VOCR; promote to
     * its calibrated proportional font geometry while keeping measured vertical metrics. */
    if (s_title_id == 0x0100FB7019ADE000ULL && g.wrap_w == 0 && !prov &&
        g.x0 >= 100 && g.x0 <= 165 && g.y0 >= 530 && g.y0 <= 600 &&
        g.pitch16 >= 480 && g.pitch16 <= 660 && g.line_h >= 44 && g.line_h <= 66) {
        g.x0 = 137;
        g.pitch16 = 592;
        g.wrap_w = 1006;
    }
    for (int i = 0; i < s_hook_geo_n; ++i) {
        if (!safir_hook_geo_same(&g, &s_hook_geos[i])) continue;
        if (g.wrap_w == 0 && s_hook_geos[i].wrap_w > 0) {
            evlog("hook layout: keeping proportional grid over mono fit (text #%u)", (unsigned)meta.seq);
            return;
        }
        if (prov && !s_hook_geo_unverified[i]) {
            evlog("hook layout: keeping established grid over provisional fit (text #%u)", (unsigned)meta.seq);
            return;
        }
    }
    /* Replace all older measurements of the same place, newest first, capping at SAFIR_HOOK_GEO_MAX. */
    const bool unchanged_top = s_hook_geo_n > 0 && hook_geo_eq(g, s_hook_geos[0]) && s_hook_geo_disk[0] &&
                               !s_hook_geo_unverified[0];
    bool seen_before = false;
    int kept = 0, removed = 0;
    SafirHookGeo next[SAFIR_HOOK_GEO_MAX] = {};
    bool next_unv[SAFIR_HOOK_GEO_MAX] = {};
    bool next_disk[SAFIR_HOOK_GEO_MAX] = {};
    next[kept] = g;
    next_unv[kept] = prov;
    next_disk[kept++] = !prov;
    for (int i = 0; i < s_hook_geo_n; ++i) {
        if (safir_hook_geo_same(&g, &s_hook_geos[i])) { seen_before = true; removed++; continue; }
        if (kept < SAFIR_HOOK_GEO_MAX) {
            next[kept] = s_hook_geos[i];
            next_unv[kept] = s_hook_geo_unverified[i];
            next_disk[kept++] = s_hook_geo_disk[i];
        }
    }
    for (int i = 0; i < kept; ++i) {
        s_hook_geos[i] = next[i];
        s_hook_geo_unverified[i] = next_unv[i];
        s_hook_geo_disk[i] = next_disk[i];
    }
    s_hook_geo_n = kept;
    if (prov || !unchanged_top) hook_trust_clear();
    const bool skip_save = prov || (unchanged_top && removed <= 1);
    const bool saved = skip_save || hook_geo_save();
    evlog("hook layout: x0 %d y0 %d pitch %d/16 line %d char %d cols %d wrap %d, %s, %d place%s for this game%s",
          g.x0, g.y0, g.pitch16, g.line_h, g.char_h, g.cols, g.wrap_w,
          seen_before ? "a place seen before" : "a new place", s_hook_geo_n, s_hook_geo_n == 1 ? "" : "s",
          prov ? " (provisional, RAM only)" : skip_save ? " (unchanged)" : saved ? " (saved)" : " (could not save)");
}

/* Hooked text of the running game; 0 when detached or none for this title. */
static size_t hook_text_meta(uint32_t *cps, TextHookMeta *meta) {
    if (!s_hook_started || s_title_id == 0) {
        if (meta) memset(meta, 0, sizeof(*meta));
        return 0;
    }
    TextHookMeta local = {};
    const size_t n = text_hook_snapshot_meta(cps, SAFIR_HOOK_TEXT_MAX, &local);
    if (!local.attached || local.title != s_title_id || local.session_gen == 0) {
        if (meta) *meta = local;
        return 0;
    }
    if (meta) *meta = local;
    return n;
}

/* On open: the scan should check the saved grids before OCR (hooked text and a grid or panel exist). */
static bool hook_check_wanted(void) {
    static uint32_t cps[SAFIR_HOOK_TEXT_MAX];
    TextHookMeta meta = {};
    if (hook_text_meta(cps, &meta) == 0) {
        hook_trust_clear();
        return false;
    }
    hook_geo_load();
    return s_hook_geo_n > 0;
}

static bool hook_layout_complete(const SafirOcrResult &res, unsigned shown, const uint32_t *cps, size_t n) {
    size_t expect = 0, laid = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint32_t cp = cps[i];
        if (cp != '\r' && cp != '\n' && cp != ' ' && cp != '\t' && cp != 0x3000) expect++;
    }
    for (unsigned r = 0; r < shown && r < res.line_count; ++r) {
        for (u16 k = 0; k < res.lines[r].char_count; ++k) {
            const uint32_t cp = res.lines[r].chars[k].codepoint;
            if (cp != '\r' && cp != '\n' && cp != ' ' && cp != '\t' && cp != 0x3000) laid++;
        }
    }
    return expect > 0 && laid >= expect;
}

/* Turns already laid-out rows in s_ocr_res[0..shown) into scan words and the hooked view. */
static bool hook_finish_layout(u32 seq, unsigned shown) {
    release_scan_state();
    s_prev_ocr_ok = false; /* s_ocr_res holds no OCR now: the next scan must not reuse it */
    const SafirOcrResult &res = s_ocr_res;
    if (shown == 0) return false;
    s32 x0 = 1280, y0 = 720, x1 = 0, y1 = 0;
    for (unsigned r = 0; r < shown; ++r)
        for (u16 k = 0; k < res.lines[r].char_count; ++k) {
            const SafirRect &b = res.lines[r].chars[k].screen_box;
            x0 = std::min<s32>(x0, b.x);
            y0 = std::min<s32>(y0, b.y);
            x1 = std::max<s32>(x1, b.x + b.w);
            y1 = std::max<s32>(y1, b.y + b.h);
        }
    if (x1 <= x0 || y1 <= y0) return false;
    s_hv = safir_rect_make((uint16_t)x0, (uint16_t)y0, (uint16_t)(x1 - x0), (uint16_t)(y1 - y0));
    const unsigned chars = collect_scan_words(res, shown);
    s_hook_view = true;
    s_no_text = false;
    s_detail[0] = '\0';
    evlog("scan #%u: hooked text, %u rows, %u characters, %zu words (text #%u)", (unsigned)s_scan_no, shown, chars,
          s_scan_words.size(), (unsigned)seq);
    if (!s_dict_loaded) set_pill("Game text, dictionary not loaded");
    else set_pill("Game text \xC2\xB7 %zu word%s", s_scan_words.size(), s_scan_words.size() == 1 ? "" : "s");
    s_entries_for = -1;
    if (!s_scan_words.empty()) select_word(0);
    return true;
}

/* Hooked text cps[0..n) on grid g -> the game's glyph boxes -> scan words (this scan's
 * number, s_scan_no). False: nothing could be laid out. */
static bool hook_show(const SafirHookGeo &g, const uint32_t *cps, size_t n, u32 seq,
                      const uint8_t *band_gray = nullptr, SafirRect band = { 0, 0, 0, 0 }, int band_sc = 1,
                      int *refine_max_dx = nullptr) {
    if (refine_max_dx) *refine_max_dx = 0;
    s_prev_ocr_ok = false;
    const unsigned shown = safir_hook_geo_layout(&g, cps, n, &s_ocr_res);
    if (shown == 0) return false;
    if (band_gray && g.wrap_w > 0)
        (void)safir_hook_geo_refine_ex(&g, band_gray, band, band_sc, &s_ocr_res, refine_max_dx);
    return hook_finish_layout(seq, shown);
}

/* Lay out the complete hook once. The visible rows follow the selection. */
static int s_panel_offset = 0;
static const s32 kPanelPitch = 28, kPanelLine = 34, kPanelChar = 28, kPanelFont = 26;
static bool hook_show_panel(const uint32_t *cps, size_t n, u32 seq) {
    const s32 W = tsl::cfg::FramebufferWidth, H = tsl::cfg::FramebufferHeight;
    const s32 px = (1280 - W) / 2;
    SafirHookGeo g = {};
    g.x0 = (int16_t)(px + kPad);
    g.pitch16 = (int16_t)(kPanelPitch * 16);
    g.line_h = (int16_t)kPanelLine;
    g.char_h = (int16_t)kPanelChar;
    g.cols = (int16_t)std::max<s32>(1, (W - 2 * kPad) / kPanelPitch - 1); /* leave 1 col for hanging punct */
    g.wrap_w = 0;
    /* Measure row count from a safe top margin first so long text isn't clipped below 720. */
    g.y0 = (int16_t)(kPad + kPanelLine / 2);
    s_prev_ocr_ok = false;
    const unsigned total_rows = safir_hook_geo_layout(&g, cps, n, &s_ocr_res);
    if (!total_rows || !hook_layout_complete(s_ocr_res, total_rows, cps, n)) return false;
    const int max_rows = std::max(1, (H - 180 - 2 * kPad) / kPanelLine);
    const int shown_rows = std::min<int>(total_rows, max_rows);
    const int ph = shown_rows * kPanelLine + 2 * kPad;
    const int top = 708 - ph;
    if (!hook_finish_layout(seq, total_rows)) return false;
    s_panel_offset = top;
    s_hook_panel = true;
    s_hp = safir_rect_make((uint16_t)px, (uint16_t)top, (uint16_t)W, (uint16_t)ph);
    evlog("scan #%u: hooked text #%u in Safir's panel (hook_panel=1), %u/%u rows", (unsigned)s_scan_no,
          (unsigned)seq, (unsigned)shown_rows, total_rows);
    return true;
}

/* In a scan, before OCR: the screenshot jpeg against every saved grid for the hooked text.
 * The bands go into the crop block (OCR has not used it yet). True: a grid showed the text
 * and the hooked text is on screen now (no OCR needed). */
static bool hook_try_grids(const uint8_t *jpeg, size_t jpeg_size, uint8_t *work, size_t work_cap) {
    static uint32_t cps[SAFIR_HOOK_TEXT_MAX];
    TextHookMeta meta = {};
    const size_t n = hook_text_meta(cps, &meta);
    if (n == 0) {
        hook_trust_clear();
        return false;
    }
    hook_geo_load();
    if (s_hook_geo_n == 0) {
        hook_trust_clear();
        return false;
    }
    const SafirHookGeo mono_probe = {};
    const bool short_text = safir_hook_geo_is_provisional(&mono_probe, cps, n) != 0;
    const u64 t0 = armGetSystemTick();
    SafirJpegTarget tg[SAFIR_HOOK_GEO_MAX];
    int which[SAFIR_HOOK_GEO_MAX], nt = 0;
    size_t used = 0;
    bool skipped_unverified = false;
    for (int i = 0; i < s_hook_geo_n; ++i) {
        if (s_hook_geo_unverified[i] && !short_text) {
            skipped_unverified = true;
            continue;
        }
        const SafirRect band = safir_hook_geo_band(&s_hook_geos[i], cps, n, &s_ocr_res);
        if (band.w == 0) continue;
        const int sc = safir_hook_geo_scale(&s_hook_geos[i]);
        const size_t bytes = (size_t)((band.w + sc - 1) / sc) * ((band.h + sc - 1) / sc);
        if (used + bytes > work_cap) continue;
        /* one JPEG pass decodes every band (outputs must not overlap) */
        tg[nt] = SafirJpegTarget{ band, (uint8_t)sc, work + used };
        which[nt++] = i;
        used += (bytes + 15) & ~(size_t)15;
    }
    if (nt == 0) {
        hook_trust_clear();
        if (skipped_unverified) {
            evlog("scan #%u: forcing OCR calibration on informative text #%u", (unsigned)s_scan_no,
                  (unsigned)meta.seq);
        }
        return false;
    }
    const int rc = safir_jpeg_crop_multi(jpeg, jpeg_size, tg, (size_t)nt);
    int best = -1, best_k = -1, best_score = -1000;
    char note[96];
    size_t nl = 0;
    note[0] = '\0';
    for (int k = 0; rc == 0 && k < nt; ++k) {
        const int sc = safir_hook_geo_score(&s_hook_geos[which[k]], cps, n, tg[k].out, tg[k].rect, &s_ocr_res, nullptr);
        if (nl < sizeof(note)) nl += (size_t)snprintf(note + nl, sizeof(note) - nl, "%s%d", k ? ", " : "", sc);
        if (sc > best_score) { best_score = sc; best = which[k]; best_k = k; }
    }
    const u32 ms = ms_since(t0);
    if (rc != 0 || best < 0 || best_score < SAFIR_HOOK_SCORE_PASS) {
        hook_trust_clear();
        evlog("scan #%u: hooked text #%u not on any of %d saved place%s (scores %s; decode %d, %u ms): %s",
              (unsigned)s_scan_no, (unsigned)meta.seq, s_hook_geo_n, s_hook_geo_n == 1 ? "" : "s", note, rc, (unsigned)ms,
              skipped_unverified ? "OCR (upgrade provisional)" : "OCR");
        return false;
    }
    evlog("scan #%u: hooked text #%u on place %d (scores %s; %u ms)", (unsigned)s_scan_no, (unsigned)meta.seq, best + 1,
          note, (unsigned)ms);
    if (best > 0) { /* most recently seen first: the next open checks it first */
        const SafirHookGeo g = s_hook_geos[best];
        const bool unv = s_hook_geo_unverified[best];
        const bool dsk = s_hook_geo_disk[best];
        for (int i = best; i > 0; --i) {
            s_hook_geos[i] = s_hook_geos[i - 1];
            s_hook_geo_unverified[i] = s_hook_geo_unverified[i - 1];
            s_hook_geo_disk[i] = s_hook_geo_disk[i - 1];
        }
        s_hook_geos[0] = g;
        s_hook_geo_unverified[0] = unv;
        s_hook_geo_disk[0] = dsk;
    }
    int refine_dx = 0;
    if (!hook_show(s_hook_geos[0], cps, n, meta.seq, tg[best_k].out, tg[best_k].rect, tg[best_k].scale, &refine_dx)) {
        hook_trust_clear();
        return false;
    }
    s_hook_last_title = meta.title;
    s_hook_last_session = meta.session_gen;
    s_hook_last_seq = meta.seq;
    if (!s_hook_geo_unverified[0] && !s_scan_words.empty() && refine_dx <= 12 &&
        hook_layout_complete(s_ocr_res, s_ocr_res.line_count, cps, n)) {
        s_hook_verified_ok = true;
        s_hook_verified_title = meta.title;
        s_hook_verified_session = meta.session_gen;
        s_hook_verified_geo = s_hook_geos[0];
        if ((unsigned)s_ocr_res.line_count > s_hook_verified_rows)
            s_hook_verified_rows = (unsigned)s_ocr_res.line_count;
        s_hook_direct_streak = 0;
    } else {
        if (refine_dx > 12)
            evlog("scan #%u: direct-open trust withheld (refine_dx %d > 12)", (unsigned)s_scan_no, refine_dx);
        hook_trust_clear();
    }
    return true;
}

static bool hook_try_direct_open(void) {
    if (!s_scan_on_show || !s_hook_started || s_suggest_after_scan) return false;
    if (s_restarting || s_unloading || !tsl::impl::isOverlayOpen()) return false;
    // The dictionary loads lazily inside an OCR scan; the first hooked open must not need one.
    if (!s_dict_loaded) load_dictionary();
    if (!s_dict_loaded) return false;
    if (!__atomic_load_n(&s_overlay_visible, __ATOMIC_ACQUIRE)) return false;
    if (__atomic_load_n(&s_hide_count, __ATOMIC_ACQUIRE) != s_hide_logged) return false;
    const bool panel = s_hook_panel_cfg;
    // A variable-width game font needs the same pixel refinement on every open.
    if (!panel && (!s_hook_verified_ok || s_hook_verified_geo.wrap_w || s_hook_direct_streak >= 12)) return false;
    if (!s_title_id) return false;
    const u64 t0 = armGetSystemTick();
    static uint32_t cps[SAFIR_HOOK_TEXT_MAX];
    TextHookMeta meta = {};
    const size_t n = hook_text_meta(cps, &meta);
    if (!n || !meta.attached || meta.title != s_title_id || !meta.session_gen) {
        if (panel) evlog("hook open: no hooked line yet (attached %d, %u chars), using OCR", meta.attached ? 1 : 0, (unsigned)n);
        return false;
    }
    unsigned shown = 0;
    if (!panel) {
        if (meta.title != s_hook_verified_title || meta.session_gen != s_hook_verified_session ||
            s_hook_geo_n <= 0 || s_hook_geo_unverified[0] || !hook_geo_eq(s_hook_verified_geo, s_hook_geos[0]))
            return false;
        if (meta.title == s_hook_last_title && meta.session_gen == s_hook_last_session && meta.seq == s_hook_last_seq)
            return false;
        if (!meta.last_ms || meta.now_ms < meta.last_ms) return false;
        const u64 age = meta.now_ms - meta.last_ms;
        if (age < 220 || age > 60000) return false;
        s_prev_ocr_ok = false;
        shown = safir_hook_geo_layout(&s_hook_verified_geo, cps, n, &s_ocr_res);
        if (!shown || shown > s_hook_verified_rows || !hook_layout_complete(s_ocr_res, shown, cps, n)) return false;
    }
    ++s_scan_no;
    evlog_hold(true);
    const bool reuse = panel && s_hook_panel && s_hook_view && !s_pre_ready &&
                       meta.title == s_hook_last_title && meta.session_gen == s_hook_last_session &&
                       meta.seq == s_hook_last_seq && !s_scan_words.empty();
    if (reuse) select_word(s_sel < 0 ? 0 : s_sel);
    const bool ready = reuse || (panel ? hook_show_panel(cps, n, meta.seq) : hook_finish_layout(meta.seq, shown));
    if (!ready || (!panel && s_scan_words.empty())) {
        release_scan_state();
        evlog_hold(false);
        return false;
    }
    TextHookMeta meta2 = {};
    (void)text_hook_snapshot_meta(nullptr, 0, &meta2);
    if (!meta2.attached || meta2.title != meta.title || meta2.session_gen != meta.session_gen ||
        meta2.seq != meta.seq || s_restarting || s_unloading || !tsl::impl::isOverlayOpen() ||
        !__atomic_load_n(&s_overlay_visible, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&s_hide_count, __ATOMIC_ACQUIRE) != s_hide_logged) {
        release_scan_state();
        if (!meta2.attached || meta2.title != meta.title || meta2.session_gen != meta.session_gen) hook_trust_clear();
        evlog_hold(false);
        return false;
    }
    s_scan_on_show = false;
    s_scan_is_on_show = false;
    s_hook_check = false;
    s_hook_check_now = false;
    s_capture_countdown = 0;
    s_capture_failures = 0;
    s_no_text_retried = false;
    s_pre_ready = false;
    s_hook_last_title = meta.title;
    s_hook_last_session = meta.session_gen;
    s_hook_last_seq = meta.seq;
    if (!panel) s_hook_direct_streak++;
    s_last_scan_ms = ms_since(t0);
    evlog("scan #%u: direct %s shown after %u ms (text #%u, gen %u, streak %u)", (unsigned)s_scan_no,
          reuse ? "cached panel" : panel ? "hook panel" : "game text",
          (unsigned)s_last_scan_ms, (unsigned)meta.seq, (unsigned)meta.session_gen, (unsigned)s_hook_direct_streak);
    evlog_hold(false);
    /* The state command can request a snapshot without delaying the first frame. */
    return true;
}

class PopupScreen : public tsl::elm::Element {
public:
    virtual void draw(tsl::gfx::Renderer *r) override {
        mutexLock(&s_engine_mx); /* the instant-scan thread may be writing the scan state */
        draw_locked(r);
        mutexUnlock(&s_engine_mx);
    }

    /* cmd file "shot": the frame just drawn, as it is in memory, for tools/compose_shot.py.
     * Header (16 B, little-endian): "SFB1", fb width, fb height, layer x, y, w, h (vi units,
     * 1920x1080), then fb width * height * 2 bytes of block-linear RGBA4444. */
    static void save_shot(void) {
        const void *fb = tsl::gfx::Renderer::drawingFramebuffer();
        if (!fb) return;
        FILE *f = fopen("sdmc:/switch/safir/shot.fb", "wb");
        if (!f) return;
        const u16 hd[6] = { tsl::cfg::FramebufferWidth, tsl::cfg::FramebufferHeight, tsl::cfg::LayerPosX,
                            tsl::cfg::LayerPosY, tsl::cfg::LayerWidth, tsl::cfg::LayerHeight };
        fwrite("SFB1", 1, 4, f);
        fwrite(hd, sizeof(hd), 1, f);
        fwrite(fb, 2, (size_t)tsl::cfg::FramebufferWidth * tsl::cfg::FramebufferHeight, f);
        fclose(f);
        evlog("shot: framebuffer %ux%u at %u,%u saved", hd[0], hd[1], hd[2], hd[3]);
    }

    void draw_locked(tsl::gfx::Renderer *r) {
        draw_frame(r);
        /* Not while a scan is pending: then the layer is kept empty for the screenshot. */
        static bool shot_pending = false;
        if (text_hook_take_shot()) shot_pending = true;
        if (shot_pending && s_capture_countdown == 0 && !s_scan_mid) {
            shot_pending = false;
            save_shot();
        }
    }

    void draw_frame(tsl::gfx::Renderer *r) {
        r->clearScreen();
        s_pop_w = s_pop_h = 0;
        if (s_capture_countdown > 0) {
            /* Keep the layer empty (it is in the screenshot) and park it where the status pill
             * goes, so the "Scanning..." frame after the screenshot needs no move. */
            move_layer(r, (1280 - tsl::cfg::FramebufferWidth) / 2, 6);
            return;
        }

        if (s_dictionary_menu) {
            draw_dictionary_menu(r);
        } else if (s_tutorial_page >= 0) {
            draw_tutorial(r);
        } else if (s_edit) {
            draw_editor(r);
        } else if (s_settings) {
            draw_settings(r);
        } else if (s_card_preview && s_entry >= 0 && s_entry < (int)s_entries.size() &&
                   s_sel >= 0 && s_sel < (int)s_scan_words.size()) {
            draw_card(r);
        } else if (s_hook_view || (s_popup && s_sel >= 0 && s_sel < (int)s_scan_words.size())) {
            /* Hooked text and OCR alike: the word marked on the game's glyphs, the popup
             * beside its row (draw_popup, the older placement away from the text, is unused). */
            draw_hook_view(r);
        } else {
            draw_status(r);
        }
    }

    virtual void layout(u16 parentX, u16 parentY, u16 parentWidth, u16 parentHeight) override {
        this->setBoundaries(parentX, parentY, parentWidth, parentHeight);
    }

    virtual bool onTouch(tsl::elm::TouchEvent event, s32 currX, s32 currY, s32 prevX, s32 prevY, s32 initialX,
                         s32 initialY) override {
        (void)prevX; (void)prevY; (void)initialX; (void)initialY;
        if (event != tsl::elm::TouchEvent::Touch || s_capture_countdown > 0 || s_settings || s_card_preview) return true;
        if (s_dictionary_menu) return true;
        if (s_tutorial_page >= 0) { /* tap: next page */
            if (++s_tutorial_page >= kTutorialPages) finish_tutorial();
            return true;
        }
        /* Touch coordinates are screen pixels, like the word boxes. */
        if (s_pop_w > 0 && currX >= s_pop_x && currX < s_pop_x + s_pop_w && currY >= s_pop_y &&
            currY < s_pop_y + s_pop_h) {
            step_entry(+1); /* tap the popup: next entry */
            return true;
        }
        const s32 pad = 10;
        int hit = -1;
        for (size_t i = 0; i < s_scan_words.size(); ++i) {
            const ScanWord &w = s_scan_words[i];
            const int dy = s_hook_panel ? s_panel_offset : 0;
            if (s_hook_panel && (w.y0 + dy < s_hp.y || w.y1 + dy > s_hp.y + s_hp.h)) continue;
            if (currX >= w.x0 - pad && currX <= w.x1 + pad && currY >= w.y0 + dy - pad && currY <= w.y1 + dy + pad) {
                hit = (int)i;
                if (currX >= w.x0 && currX <= w.x1) break; /* prefer the box the finger is really in */
            }
        }
        if (hit >= 0) select_word(hit);
        else s_popup = false;
        return true;
    }

private:
    /* Textbox editor: the last screenshot at 1/4 scale with the box drawn on it. */
    void draw_editor(tsl::gfx::Renderer *r) {
        const s32 W = tsl::cfg::FramebufferWidth, H = tsl::cfg::FramebufferHeight;
        if (!move_layer(r, (1280 - W) / 2, 6)) return;
        r->drawRect(0, 0, W, H, a(kBg));
        r->drawString("Textbox", false, kPad, 26, kBodyFont, a(kAccent));
        const s32 mx = (W - 320) / 2, my = 38; /* map: 320x180 = the screen / 4 */
        if (s_scan_thumb_ok) {
            for (s32 y = 0; y < 90; ++y)
                for (s32 x = 0; x < 160; ++x) {
                    const u8 g = s_scan_thumb[y * 160 + x] >> 4;
                    r->drawRect(mx + x * 2, my + y * 2, 2, 2, tsl::Color{ g, g, g, 0xF });
                }
        } else {
            r->drawRect(mx, my, 320, 180, a(kStrip));
        }
        const s32 bx = mx + s_edit_rect.x / 4, by = my + s_edit_rect.y / 4;
        const s32 bw = std::max<s32>(2, s_edit_rect.w / 4), bh = std::max<s32>(2, s_edit_rect.h / 4);
        r->drawRect(bx, by, bw, 2, a(kAccent));
        r->drawRect(bx, by + bh - 2, bw, 2, a(kAccent));
        r->drawRect(bx, by, 2, bh, a(kAccent));
        r->drawRect(bx + bw - 2, by, 2, bh, a(kAccent));
        char info[96];
        snprintf(info, sizeof(info), "%u,%u  %ux%u", s_edit_rect.x, s_edit_rect.y, s_edit_rect.w, s_edit_rect.h);
        r->drawString(info, false, W - kPad - text_w(r, info, kSmallFont), 26, kSmallFont, a(kReading));
        s32 y = my + 180 + 22;
        r->drawString("Left stick / \uE07B\uE07C\uE079\uE07A move    Right stick size", false, kPad, y, kSmallFont, a(kGloss));
        r->drawString("\uE0A0 save    \uE0A3 undo    \uE0A2 full width    \uE0A1 cancel", false, kPad, y + 22, kSmallFont, a(kDim));
    }

    /* Settings list, top centre: one row per setting, the picked row highlighted. */
    void draw_card(tsl::gfx::Renderer *r) {
        const int W = tsl::cfg::FramebufferWidth, H = tsl::cfg::FramebufferHeight;
        if (!move_layer(r, (1280 - W) / 2, (720 - H) / 2)) return;
        const auto &e = s_entries[s_entry];
        r->drawRect(0, 0, W, H, a(kBg));
        auto line = [&](const std::string &str, int y, float size, tsl::Color color) {
            const auto label = fit_text(r, str.c_str(), size, W - 2 * kPad);
            r->drawString(label.c_str(), false, kPad, y, size, a(color));
        };
        line(std::string("Anki    ") + s_anki.deck + "  /  " + s_anki.model, 25, kBodyFont, kReading);
        line(std::string(s_anki.front) + "    " + e.headword, 57, kHeadFont, kText);
        line(std::string(s_anki.back) + "    " + e.reading, 83, kBodyFont, kReading);
        const auto &gloss = s_layout.gloss;
        for (int i = 0; i < (int)gloss.size() && 110 + i * kGlossLine <= H - 115; ++i)
            line(gloss[i], 110 + i * kGlossLine, kGlossFont, kGloss);
        if (s_card_sentence) draw_context(r, s_scan_words[s_sel], 0, H - 101, W);
        else line("Sentence excluded", H - 78, kSmallFont, kDim);
        const char *status = s_anki_job == ANKI_SEND ? "Sending..." : s_card_result[0] ? s_card_result :
                             !s_anki.host[0] ? "X  Set up AnkiConnect on your PC" : "Ready to add";
        line(status, H - 46, kSmallFont, kRule);
        line("A add    Y sentence    X setup    B back", H - 14, kSmallFont, kText);
    }

    void draw_settings(tsl::gfx::Renderer *r) {
        const s32 W = tsl::cfg::FramebufferWidth, H = tsl::cfg::FramebufferHeight;
        if (!move_layer(r, (1280 - W) / 2, 6)) return;
        const s32 row_h = 30;
        s32 y = 0;
        r->drawRect(0, 0, W, H, a(kBg));
        r->drawString("Safir settings", false, kPad, y + 26, kBodyFont, a(kAccent));
        if (s_combo_edit) {
            const auto combo = tsl::hlp::keysToComboString(s_combo_mask);
            r->drawString(combo.empty() ? "Select at least one button" : combo.c_str(), false, kPad, 53,
                          kSmallFont, a(kReading), W - 2 * kPad);
            const int cell = (W - 2 * kPad) / 4;
            for (int i = 0; i < 16; ++i) {
                const int cx = kPad + i % 4 * cell, cy = 66 + i / 4 * 34;
                if (s_combo_mask & kComboKeys[i]) r->drawRect(cx, cy, cell - 4, 31, a(kStrip));
                if (i == s_combo_cursor) r->drawRect(cx, cy, 4, 31, a(kAccent));
                std::string name = (s_combo_mask & kComboKeys[i] ? "+ " : "  ") + tsl::hlp::keysToComboString(kComboKeys[i]);
                r->drawString(name.c_str(), false, cx + 8, cy + 22, kSmallFont, a(i == s_combo_cursor ? kReading : kText));
            }
            r->drawString("D-pad move   A toggle   X save   B cancel", false, kPad, H - 14, kSmallFont, a(kText));
            return;
        }
        /* The list scrolls: 14 rows do not fit in a 384 (or 256) px high popup. */
        const int shown = std::clamp((int)((H - 38 - 8 - 24 - 24) / row_h), 1, (int)SET_ROWS);
        const int first = std::clamp(s_set_row - shown / 2, 0, (int)SET_ROWS - shown);
        if (shown < SET_ROWS) {
            char pos[24];
            snprintf(pos, sizeof(pos), "%d / %d", s_set_row + 1, (int)SET_ROWS);
            r->drawString(pos, false, W - kPad - text_w(r, pos, kSmallFont), y + 26, kSmallFont, a(kDim));
        }
        y += 38;
        for (int i = first; i < first + shown; ++i) {
            char label[96], value[200];
            setting_text(i, label, sizeof(label), value, sizeof(value));
            if (i == s_set_row) r->drawRect(0, y, W, row_h, a(kStrip));
            if (i == s_set_row) r->drawRect(0, y, 4, row_h, a(kAccent));
            /* Value: right-aligned, at most half the row; the label gets what is left. */
            const std::string v = fit_text(r, value, kSmallFont, (W - 2 * kPad) / 2);
            const s32 vw = text_w(r, v.c_str(), kSmallFont);
            const std::string l = fit_text(r, label, kSmallFont, W - 2 * kPad - vw - 12);
            r->drawString(l.c_str(), false, kPad, y + 21, kSmallFont, a(i == s_set_row ? kText : kGloss));
            r->drawString(v.c_str(), false, W - kPad - vw, y + 21, kSmallFont, a(kReading));
            y += row_h;
        }
        y += 8;
        if (s_set_note[0]) {
            r->drawString(s_set_note, false, kPad, y + 16, kSmallFont, a(kRule), W - 2 * kPad);
            y += 24;
        }
        r->drawString(" pick    change    back", false, kPad, std::min<s32>(H - 10, y + 16), kSmallFont, a(kDim));
    }

    void draw_app_update(tsl::gfx::Renderer *r, int state, unsigned percent, bool busy) {
        const int W = tsl::cfg::FramebufferWidth;
        char source[96], message[96];
        snprintf(source, sizeof(source), "Installed version %u", (unsigned)SAFIR_APP_VERSION);
        const char *note = "Check for a newer Safir?";
        if (state == DICT_CHECKING) note = "Checking for updates...";
        if (state == DICT_FETCHING) {
            snprintf(message, sizeof(message), "Downloading and verifying... %u%%", percent);
            note = message;
        }
        if (state == DICT_FAILED) note = "Update failed. Check Wi-Fi and free space.";
        if (state == DICT_CURRENT) note = "Safir is up to date.";
        if (state == DICT_CANCELLED) note = "Cancelled. Safir is unchanged.";
        if (state == DICT_READY) {
            snprintf(message, sizeof(message), "Version %u verified. Restart Safir to use it.",
                     (unsigned)app_update_latest());
            note = message;
        }
        r->drawRect(0, 0, W, 232, a(kBg));
        r->drawRect(0, 0, W, 3, a(kAccent));
        r->drawString("Safir software update", false, kPad, 36, kHeadFont, a(kText));
        r->drawString(source, false, kPad, 65, kBodyFont, a(kDim));
        r->drawString("Signed releases from GitHub", false, kPad, 94, kBodyFont, a(kReading));
        r->drawString("About 1 MB. The old version is kept as switch/safir/safir.ovl.bak.", false, kPad, 118,
                      kSmallFont, a(kGloss));
        r->drawString(note, false, kPad, 151, kBodyFont, a(kText));
        if (busy) r->drawRect(kPad, 166, (W-2*kPad)*percent/100, 3, a(kAccent));
        r->drawString(busy ? "B  Cancel" : state == DICT_READY ? "A  Restart Safir" :
                      "A  Check / update      B  Back", false, kPad, 215, kBodyFont, a(kReading));
    }

    void draw_dictionary_menu(tsl::gfx::Renderer *r) {
        const int W = tsl::cfg::FramebufferWidth, H = tsl::cfg::FramebufferHeight;
        if (!move_layer(r, (1280-W)/2, (720-H)/2)) return;
        unsigned percent = 0;
        int state = update_menu_state(&percent);
        static int s_logged_state = DICT_IDLE;
        if (state != s_logged_state) {
            s_logged_state = state;
            const char *what = s_update_app ? "software" : "dictionary";
            if (state == DICT_FAILED) evlog("%s update failed: %s", what, dict_update_error());
            else if (state == DICT_CURRENT || state == DICT_READY || state == DICT_CANCELLED)
                evlog("%s update: state %d (latest %u)", what, state, (unsigned)app_update_latest());
        }
        bool busy = state == DICT_CHECKING || state == DICT_FETCHING;
        if (s_update_app) {
            draw_app_update(r, state, percent, busy);
            return;
        }
        char source[96], message[96];
        if (dict_update_version()) snprintf(source, sizeof(source), "Installed version %u", dict_update_version());
        else snprintf(source, sizeof(source), "%s", file_exists(dict_update_path(false)) ?
                      "Using the dictionary on your SD card" : "No dictionary installed in switch/safir");
        const char *note = "Download the latest Safir dictionary pack?";
        if (state == DICT_CHECKING) note = "Checking for updates...";
        if (state == DICT_FETCHING) {
            snprintf(message, sizeof(message), "Downloading and verifying... %u%%", percent);
            note = message;
        }
        if (state == DICT_FAILED) note = "Update failed. Check Wi-Fi and free space.";
        if (state == DICT_CURRENT) note = "Your dictionaries are up to date.";
        if (state == DICT_CANCELLED) note = "Cancelled. Your dictionary is unchanged.";
        if (state == DICT_READY) note = "Verified. Restart Safir to use the new files.";
        r->drawRect(0, 0, W, 232, a(kBg));
        r->drawRect(0, 0, W, 3, a(kAccent));
        r->drawString("Dictionaries", false, kPad, 36, kHeadFont, a(kText));
        r->drawString(source, false, kPad, 65, kBodyFont, a(kDim));
        r->drawString("Jitendex   /   Jiten ranks   /   Pitch accents", false, kPad, 94, kBodyFont, a(kReading));
        r->drawString("About 32 MB. The original files stay on your SD card.", false, kPad, 118, kSmallFont, a(kGloss));
        r->drawString(note, false, kPad, 151, kBodyFont, a(kText));
        if (busy) r->drawRect(kPad, 166, (W-2*kPad)*percent/100, 3, a(kAccent));
        else if (dict_update_version() && state != DICT_READY)
            r->drawString("Y  Use original SD files and restart", false, kPad, 180, kSmallFont, a(kDim));
        r->drawString(busy ? "B  Cancel" : state == DICT_READY ? "A  Restart Safir" :
                      "A  Download / update      B  Continue offline", false, kPad, 215, kBodyFont, a(kReading));
    }

    /* First-start tutorial page, centred on the screen. */
    void draw_tutorial(tsl::gfx::Renderer *r) {
        const s32 W = tsl::cfg::FramebufferWidth, H = tsl::cfg::FramebufferHeight;
        if (!move_layer(r, (1280 - W) / 2, (720 - H) / 2)) return;
        const int page = std::clamp(s_tutorial_page, 0, kTutorialPages - 1);
        std::vector<std::string> lines = wrap_measured(r, tutorial_body(page), kBodyFont, W - 2 * kPad);
        const s32 line_h = 24;
        const s32 max_lines = (H - kPad - 36 - 30) / line_h;
        const s32 shown = std::min<s32>((s32)lines.size(), max_lines);
        const s32 ph = kPad + 36 + shown * line_h + 30;
        r->drawRect(0, 0, W, ph, a(kBg));
        r->drawRect(0, 0, W, 3, a(kAccent));
        s32 cy = kPad + 24;
        r->drawString(tutorial_title(page), false, kPad, cy, kHeadFont, a(kText));
        cy += 12;
        for (s32 i = 0; i < shown; ++i) {
            cy += line_h;
            r->drawString(lines[i].c_str(), false, kPad, cy, kBodyFont, a(kGloss));
        }
        const s32 fy = ph - 10;
        const char *hint = page + 1 < kTutorialPages ? " back     next     skip"
                                                     : " back     done";
        r->drawString(hint, false, kPad, fy, kSmallFont, a(kDim));
        char pos[16];
        snprintf(pos, sizeof(pos), "%d/%d", page + 1, kTutorialPages);
        r->drawString(pos, false, W - kPad - text_w(r, pos, kSmallFont), fy, kSmallFont, a(kDim));
    }

    /* Status pill (and the explanation box when a scan found nothing), top centre. */
    void draw_status(tsl::gfx::Renderer *r) {
        const s32 W = tsl::cfg::FramebufferWidth;
        if (!move_layer(r, (1280 - W) / 2, 6)) return;
        s32 y = 0;
        if (s_pill[0]) {
            s32 pw = std::min<s32>(W, text_w(r, s_pill, kSmallFont) + 2 * kPad);
            s32 x = (W - pw) / 2;
            r->drawRect(x, y, pw, 30, a(kBg));
            r->drawString(s_pill, false, x + kPad, y + 21, kSmallFont, a(kText), W - 2 * kPad);
            y += 34;
        }
        if (s_scan_words.empty() && s_detail[0]) {
            std::vector<std::string> lines = wrap_measured(r, s_detail, kSmallFont, W - 2 * kPad);
            const s32 H = tsl::cfg::FramebufferHeight;
            s32 max_lines = (H - y - 2 * kPad) / 20;
            s32 shown = std::min<s32>((s32)lines.size(), max_lines);
            r->drawRect(0, y, W, shown * 20 + 2 * kPad - 4, a(kBg));
            for (s32 i = 0; i < shown; ++i)
                r->drawString(lines[i].c_str(), false, kPad, y + kPad + 14 + i * 20, kSmallFont, a(kGloss));
            y += shown * 20 + 2 * kPad;
        }
        char hint[160];
        snprintf(hint, sizeof(hint), " rescan    word    settings    back to game    %s scan    exit",
                 s_scan_combo_name);
        s32 hw = std::min<s32>(W, text_w(r, hint, kSmallFont) + 2 * kPad);
        r->drawRect((W - hw) / 2, y, hw, 24, a(kBg));
        r->drawString(hint, false, (W - hw) / 2 + kPad, y + 17, kSmallFont, a(kDim));
    }

    /* The OCR line with the selected word highlighted, cut to fit around it. */
    void draw_context(tsl::gfx::Renderer *r, const ScanWord &w, s32 x, s32 y, s32 width) {
        r->drawRect(x, y, width, 32, a(kStrip));
        if (w.line >= s_scan_lines.size()) return;
        const std::vector<uint32_t> &cps = s_scan_lines[w.line];
        auto cp_str = [](uint32_t cp) {
            char b[5] = { 0 };
            if (cp < 0x80) { b[0] = (char)cp; }
            else if (cp < 0x800) { b[0] = (char)(0xC0 | (cp >> 6)); b[1] = (char)(0x80 | (cp & 0x3F)); }
            else if (cp < 0x10000) { b[0] = (char)(0xE0 | (cp >> 12)); b[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[2] = (char)(0x80 | (cp & 0x3F)); }
            else { b[0] = (char)(0xF0 | (cp >> 18)); b[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); b[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[3] = (char)(0x80 | (cp & 0x3F)); }
            return std::string(b);
        };
        const s32 avail = width - 2 * kPad;
        static std::vector<s32> cw; /* reused: no allocation per frame */
        cw.assign(cps.size(), 0);
        for (size_t i = 0; i < cps.size(); ++i) cw[i] = text_w(r, cp_str(cps[i]).c_str(), kStripFont);
        size_t a0 = w.char_start, a1 = std::min<size_t>(w.char_start + w.char_count, cps.size());
        s32 used = 0;
        for (size_t i = a0; i < a1; ++i) used += cw[i];
        size_t b = a0, e = a1; /* grow around the word, a little more to the right */
        bool grew = true;
        while (grew) {
            grew = false;
            if (e < cps.size() && used + cw[e] <= avail) { used += cw[e++]; grew = true; }
            if (e < cps.size() && used + cw[e] <= avail) { used += cw[e++]; grew = true; }
            if (b > 0 && used + cw[b - 1] <= avail) { used += cw[--b]; grew = true; }
        }
        s32 cx = x + kPad;
        for (size_t i = b; i < e; ++i) {
            if (cx + cw[i] > x + width - kPad) break;
            bool in_word = i >= a0 && i < a1;
            if (in_word) {
                r->drawRect(cx, y + 3, cw[i], 26, a(kAccent));
            }
            r->drawString(cp_str(cps[i]).c_str(), false, cx, y + 23, kStripFont, a(in_word ? kText : kDim));
            cx += cw[i];
        }
    }

    /* Hooked text: no panel, the game's own glyphs show through. Only the selected word is
     * marked, on the game's glyphs, with the popup beside its row in one layer (the layer is
     * narrower than the textbox, so it follows the word). */
    void draw_hook_view(tsl::gfx::Renderer *r) {
        const s32 W = tsl::cfg::FramebufferWidth, H = tsl::cfg::FramebufferHeight;
        const bool sel = s_sel >= 0 && s_sel < (int)s_scan_words.size();
        /* The anchor: the selected word's box, else the first hooked row. */
        s32 ax0 = s_hv.x, ax1 = s_hv.x + s_hv.w, ay0 = s_hv.y, ay1 = s_hv.y + std::min<s32>(s_hv.h, 48);
        if (s_hook_panel) { /* the layer stays on the whole panel */
            const int visible = (s_hp.h - 2 * kPad) / kPanelLine;
            const int first = sel ? std::clamp<int>((int)s_scan_words[s_sel].line - visible / 2, 0,
                                                    std::max(0, (int)s_ocr_res.line_count - visible)) : 0;
            s_panel_offset = (int)s_hp.y - first * kPanelLine;
            ay0 = s_hp.y;
            ay1 = s_hp.y + s_hp.h;
        } else if (sel) {
            const ScanWord &w = s_scan_words[s_sel];
            ax0 = w.x0; ax1 = w.x1; ay0 = w.y0; ay1 = w.y1;
        }
        const bool above = (ay0 + ay1) / 2 > 360; /* popup and hints above the word */
        const s32 my_pad = (!s_hook_panel && sel) ? std::max<s32>(4, (ay1 - ay0) / 8) : 4;
        const s32 pad_top = my_pad + 2;
        const s32 pad_bot = my_pad + 6;
        const s32 lx_want = s_hook_panel ? (s32)s_hp.x : std::clamp<s32>((ax0 + ax1) / 2 - W / 2, 0, 1280 - W);
        const s32 ly = s_hook_panel ? std::clamp<s32>(above ? s_hp.y + s_hp.h - H : s_hp.y, 0, 720 - H)
                                    : std::clamp<s32>(above ? ay1 + pad_bot - H : ay0 - pad_top, 0, 720 - H);
        if (!move_layer(r, lx_want, ly)) return;
        const s32 lx = layer_x(), lyy = layer_y();
        if (s_hook_panel) { /* Safir's own panel over the textbox, the hooked text on its grid */
            r->drawRect(s_hp.x - lx, s_hp.y - lyy, s_hp.w, s_hp.h, a(kBg));
            if (sel) {
                const auto &w = s_scan_words[s_sel];
                r->drawRect(w.x0 - lx, w.y0 + s_panel_offset - lyy - 1, w.x1 - w.x0, w.y1 - w.y0 + 2, a(kAccent));
            }
            for (unsigned li = 0; li < s_ocr_res.line_count; ++li)
                for (u16 k = 0; k < s_ocr_res.lines[li].char_count; ++k) {
                    const SafirCharBox &c = s_ocr_res.lines[li].chars[k];
                    const int yy = c.screen_box.y + s_panel_offset;
                    if (yy < s_hp.y || yy + c.screen_box.h > s_hp.y + s_hp.h) continue;
                    char u8[5] = {};
                    const u32 cp = c.codepoint;
                    if (cp < 0x80) u8[0] = (char)cp;
                    else if (cp < 0x800) { u8[0] = (char)(0xC0 | (cp >> 6)); u8[1] = (char)(0x80 | (cp & 0x3F)); }
                    else if (cp < 0x10000) { u8[0] = (char)(0xE0 | (cp >> 12)); u8[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); u8[2] = (char)(0x80 | (cp & 0x3F)); }
                    else { u8[0] = (char)(0xF0 | (cp >> 18)); u8[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); u8[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); u8[3] = (char)(0x80 | (cp & 0x3F)); }
                    r->drawString(u8, false, c.screen_box.x - lx, yy - lyy + c.screen_box.h - 4, kPanelFont, a(kText));
                }
        }
        const s32 py = ay0 - lyy, ph_anchor = ay1 - ay0;
        if (sel && !s_hook_panel) {
            const ScanWord &w = s_scan_words[s_sel];
            const s32 mx = 1, my = 1;
            const s32 bx0 = std::clamp<s32>(w.x0 - lx - mx, 0, W - 2);
            const s32 bx1 = std::clamp<s32>(w.x1 - lx + mx, bx0 + 2, W);
            const s32 by0 = std::clamp<s32>(w.y0 - lyy - my, 0, H - 6);
            const s32 by1 = std::clamp<s32>(w.y1 - lyy + my, by0 + 2, H - 4);
            const s32 bx = bx0, by = by0, bw = bx1 - bx0, bh = by1 - by0;
            r->drawRect(bx, by, bw, 2, a(kAccent));
            r->drawRect(bx, by + bh - 2, bw, 2, a(kAccent));
            r->drawRect(bx, by, 2, bh, a(kAccent));
            r->drawRect(bx + bw - 2, by, 2, bh, a(kAccent));
        }
        /* Where the popup may start, in layer pixels: clear of all hooked rows and the textbox
         * frame around them (margin m), else beside the word's own row. Console 2026-12-07: 6 px
         * from the word's row covered the rows above it and Kanon's frame by about 8 px. */
        const s32 m = s_hook_panel ? 12 : std::max<s32>(16, ph_anchor / 2);
        const s32 far_edge = s_hook_panel ? ay0 - lyy - 4 : above ? std::min<s32>(ay0, s_hv.y) - m - lyy : std::max<s32>(ay1, s_hv.y + s_hv.h) + m - lyy;
        const s32 near_edge = above ? py - pad_top : py + ph_anchor + pad_bot;
        const s32 far_room = above ? far_edge : H - far_edge;
        s32 fixed = 0, total = 0, max_lines = 0;
        const EntryView *e = (s_popup && sel) ? popup_prepare(r, &fixed, &total, &max_lines) : nullptr;
        const s32 need = (s_popup && sel) ? fixed + kGlossLine + 4 : 28;
        const s32 edge = far_room >= need ? far_edge : near_edge;
        const s32 room = above ? edge : H - edge;
        if (s_popup && sel) {
            s32 lines = std::min<s32>(total, std::max<s32>(1, (room - 4 - fixed) / kGlossLine));
            s32 ph = fixed + lines * kGlossLine;
            s32 y = above ? edge - ph : edge;
            if (ph + 4 > room) { /* no room beside the word: over it */
                lines = std::min<s32>(total, max_lines);
                ph = std::min<s32>(H, fixed + lines * kGlossLine);
                y = above ? 0 : H - ph;
            }
            if (s_scroll > total - lines) s_scroll = std::max<s32>(0, total - lines);
            s_pop_x = lx; s_pop_y = lyy + y; s_pop_w = W; s_pop_h = ph;
            draw_popup_box(r, s_scan_words[s_sel], e, 0, y, ph, lines, total);
        } else {
            /* Button icons like the OCR view's hint (console 2026-12-08: plain words without
             * icons read as a stray settings bar). With no room beside the text it goes over
             * it, never missing. */
            static const char kCtrls[] = "\uE07B\uE07C word  \uE0A3 OCR  \uE0A2 settings  \uE0A1 back to game";
            static const char kCtrlsShort[] = "\uE07B\uE07C word  \uE0A3 OCR  \uE0A2 set  \uE0A1 back";
            const s32 avail = W - 2 * kPad;
            char hint[256];
            snprintf(hint, sizeof(hint), "%s    %s", s_pill, kCtrls);
            if (text_w(r, hint, kSmallFont) > avail) {
                char prefix[sizeof(s_pill)];
                snprintf(prefix, sizeof(prefix), "%s", s_pill);
                if (char *sep = strstr(prefix, "  |  ")) *sep = '\0';
                snprintf(hint, sizeof(hint), "%s   %s", prefix, kCtrls);
                if (text_w(r, hint, kSmallFont) > avail) {
                    snprintf(hint, sizeof(hint), "%s", kCtrls);
                    if (text_w(r, hint, kSmallFont) > avail) snprintf(hint, sizeof(hint), "%s", kCtrlsShort);
                }
            }
            const s32 hy = room >= 28 ? (above ? edge - 24 : edge) : (above ? 0 : H - 24);
            r->drawRect(0, hy, W, 24, a(kBg));
            r->drawString(hint, false, kPad, hy + 17, kSmallFont, a(kDim), avail);
        }
    }

    /* The selected word's entry and its glossary wrapped to the popup width (cached). */
    const EntryView *popup_prepare(tsl::gfx::Renderer *r, s32 *fixed, s32 *total, s32 *max_lines) {
        const s32 W = tsl::cfg::FramebufferWidth, H = tsl::cfg::FramebufferHeight;
        if (s_entries_for != s_sel) load_entries(s_sel);
        const EntryView *e = s_entries.empty() ? nullptr : &s_entries[std::clamp(s_entry, 0, (int)s_entries.size() - 1)];

        if (s_layout.word != s_sel || s_layout.entry != s_entry || s_layout.width != W) {
            s_layout.word = s_sel;
            s_layout.entry = s_entry;
            s_layout.width = W;
            s_layout.pitch[0] = 0;
            s_layout.accent = s_layout.accents = 0;
            if (s_pitch && e) {
                FILE *pf = fopen(dict_update_path(true), "rb");
                if (pf) {
                    safir_pitch_lookup(pf, e->headword.c_str(), e->reading.c_str(), s_layout.pitch, sizeof(s_layout.pitch));
                    s_layout.accents = safir_pitch_filter(e->reading.empty() ? e->headword.c_str() : e->reading.c_str(),
                                                         s_layout.pitch);
                    fclose(pf);
                }
            }
            s_layout.gloss = e ? wrap_measured(r, senses_on_lines(e->gloss), kGlossFont, W - 2 * kPad - 6)
                               : std::vector<std::string>{ "No dictionary entry." };
            s_layout.has_rule = e && (!e->rule.empty() || e->surface != e->headword);
        }

        /* Heights: strip, header, rule line, glossary, footer. */
        *fixed = 32 + 8 + 34 + (s_layout.has_rule ? 22 : 0) + 8 + 10 + 26;
        *total = (s32)s_layout.gloss.size();
        *max_lines = std::max<s32>(1, (H - *fixed) / kGlossLine);
        return e;
    }

    void draw_popup(tsl::gfx::Renderer *r, const ScanWord &w) {
        const s32 W = tsl::cfg::FramebufferWidth, H = tsl::cfg::FramebufferHeight;
        s32 fixed = 0, total = 0, max_lines = 0;
        const EntryView *e = popup_prepare(r, &fixed, &total, &max_lines);

        /* Outside the word's whole text block, so the rest of the dialogue stays readable:
         * below it when the block is in the top half, above it otherwise, whichever side has
         * room for the header and a few glossary lines. Only when neither side has room does
         * the popup sit next to the word itself (covering other lines of the block). */
        s32 bx0, by0, bx1, by1;
        word_text_block(w, &bx0, &by0, &bx1, &by1);
        const s32 want = fixed + std::min<s32>(total, 3) * kGlossLine;
        s32 anchor_top = by0, anchor_bottom = by1;
        /* A tall block (a full-screen scan of a menu or a page of text) would push the popup
         * far from the word: then only the word's own line is kept clear. */
        const s32 line_h = std::max<s32>(16, w.y1 - w.y0);
        if (by1 - by0 > 4 * line_h) {
            anchor_top = w.y0; anchor_bottom = w.y1;
            if (w.line < s_line_box_n) {
                anchor_top = std::min<s32>(anchor_top, s_line_box[w.line][1]);
                anchor_bottom = std::max<s32>(anchor_bottom, s_line_box[w.line][3]);
            }
        }
        if (std::max(720 - (anchor_bottom + 8), anchor_top - 8) < want) { anchor_top = w.y0; anchor_bottom = w.y1; }
        s32 room_below = 720 - (anchor_bottom + 8), room_above = anchor_top - 8;
        bool prefer_above = (anchor_top + anchor_bottom) / 2 > 360;
        bool above = prefer_above ? (room_above >= want || room_above > room_below)
                                  : !(room_below >= want || room_below >= room_above);
        s32 room = std::min<s32>(H, above ? room_above : room_below);
        s32 lines = std::min<s32>(total, std::min<s32>(max_lines, std::max<s32>(1, (room - fixed) / kGlossLine)));
        if (s_scroll > total - lines) s_scroll = std::max<s32>(0, total - lines);
        const s32 ph = fixed + lines * kGlossLine;

        s32 sx = std::clamp<s32>(w.x0 - 24, 0, 1280 - W);
        s32 sy = above ? anchor_top - 8 - ph : anchor_bottom + 8;
        sy = std::clamp<s32>(sy, 0, 720 - ph);
        /* Layer: popup at its top when it hangs below the word, at its bottom when above. */
        s32 ly = std::clamp<s32>(above ? sy + ph - H : sy, 0, 720 - H);
        if (!move_layer(r, sx, ly)) return;
        const s32 x = sx - layer_x();
        const s32 y = sy - layer_y();
        s_pop_x = sx; s_pop_y = sy; s_pop_w = W; s_pop_h = ph;
        draw_popup_box(r, w, e, x, y, ph, lines, total);
    }

    /* Leave space between runs for the vertical stroke. Never draw a partial contour. */
    bool draw_pitch(tsl::gfx::Renderer *r, const char *kana, s32 x, s32 cy, float font, int room) {
        SafirPitchContour contour{};
        const char *position = s_layout.pitch;
        for (int i = 0; i < s_layout.accent; ++i) position = strchr(position, ',') + 1;
        if (!safir_pitch_contour(kana, position, &contour)) return false;
        const int width = text_w(r, kana, font) + 4 * contour.count;
        if (width > room) return false;
        const auto ink = a(kAccent);
        const auto text = a(font == kHeadFont ? kText : kReading);
        const int top = cy - (int)font - 2, bottom = cy + 4;
        char run[256];
        unsigned start = 0;
        bool high = contour.first_high;
        for (unsigned i = 0; i < contour.count; ++i) {
            unsigned end = contour.end[i];
            memcpy(run, kana + start, end - start);
            run[end - start] = 0;
            int advance = (int)r->drawString(run, false, x + 2, cy, font, text).first + 4;
            r->drawRect(x, high ? top : bottom, advance, 2, ink);
            x += advance;
            if (i + 1 < contour.count || contour.final_drop || contour.final_rise)
                r->drawRect(x - 2, top, 2, bottom - top + 2, ink);
            start = end;
            high = !high;
        }
        return true;
    }

    /* The popup itself at layer position x, y: context strip, headword, glossary, footer. */
    void draw_popup_box(tsl::gfx::Renderer *r, const ScanWord &w, const EntryView *e, s32 x, s32 y, s32 ph, s32 lines,
                        s32 total) {
        const s32 W = tsl::cfg::FramebufferWidth;
        r->drawRect(x, y, W, ph, a(kBg));
        draw_context(r, w, x, y, W);
        r->drawRect(x, y + 32, W, 2, a(kAccent));

        s32 cy = y + 32 + 8 + 28;
        const char *head = e ? e->headword.c_str() : w.surface.c_str();
        char idx[24];
        snprintf(idx, sizeof(idx), "%d/%zu", e ? s_entry + 1 : 0, s_entries.size());
        const int right = x + W - kPad - text_w(r, idx, kSmallFont);
        r->drawString(idx, false, right, cy - 8, kSmallFont, a(kDim));
        int avail = right - x - kPad - 12;
        if (s_layout.accents > 1) {
            char hint[32];
            snprintf(hint, sizeof(hint), "R3 pitch %d/%d", s_layout.accent + 1, s_layout.accents);
            avail -= text_w(r, hint, kSmallFont) + 8;
            r->drawString(hint, false, x + kPad + avail + 8, cy - 8, kSmallFont, a(kReading));
        }
        const bool reading = e && !e->reading.empty() && e->reading != head;
        const auto title = fit_text(r, head, kHeadFont, reading ? avail * 3 / 5 : avail);
        if (reading || !draw_pitch(r, head, x + kPad, cy, kHeadFont, avail))
            r->drawString(title.c_str(), false, x + kPad, cy, kHeadFont, a(kText));
        if (reading) {
            int used = text_w(r, title.c_str(), kHeadFont) + 10;
            if (!draw_pitch(r, e->reading.c_str(), x + kPad + used, cy, kReadFont, avail - used)) {
                const auto rd = fit_text(r, e->reading.c_str(), kReadFont, avail - used);
                r->drawString(rd.c_str(), false, x + kPad + used, cy, kReadFont, a(kReading));
            }
        }
        cy += 6;
        if (s_layout.has_rule) {
            std::string line = e->surface;
            if (!e->rule.empty()) {
                std::string rule = e->rule;
                for (size_t p = 0; (p = rule.find('+', p)) != std::string::npos; p += 3) rule.replace(p, 1, " › ");
                line += "   ← " + rule;
            }
            cy += 20;
            r->drawString(line.c_str(), false, x + kPad, cy, kRuleFont, a(kRule), W - 2 * kPad);
        }
        cy += 8;
        r->drawRect(x + kPad, cy, W - 2 * kPad, 1, a(tsl::Color{ 0x4, 0x4, 0x5, 0xF }));
        cy += 6;
        const s32 gl_top = cy;
        cy += 17;
        for (s32 i = 0; i < lines; ++i) {
            r->drawString(s_layout.gloss[s_scroll + i].c_str(), false, x + kPad, cy, kGlossFont, a(kGloss));
            cy += kGlossLine;
        }
        if (total > lines) { /* scroll bar */
            s32 track = lines * kGlossLine;
            s32 bar = std::max<s32>(10, track * lines / total);
            s32 off = (track - bar) * s_scroll / std::max<s32>(1, total - lines);
            r->drawRect(x + W - 5, gl_top + off, 3, bar, a(kDim));
        }
        /* Footer: controls, and which word of the scan this is. */
        s32 fy = y + ph - 9;
        char hint[160];
        snprintf(hint, sizeof(hint), " entry    word    scroll    rescan    close    Anki");
        char pos[24];
        snprintf(pos, sizeof(pos), "word %d/%zu", s_sel + 1, s_scan_words.size());
        const int pos_w = text_w(r, pos, kSmallFont);
        if (text_w(r, hint, kSmallFont) > W - 2 * kPad - pos_w - 8)
            snprintf(hint, sizeof(hint), "L/R entry   D-pad word   B close   - Anki");
        r->drawString(hint, false, x + kPad, fy, kSmallFont, a(kDim), W - 2 * kPad - pos_w - 8);
        r->drawString(pos, false, x + W - kPad - pos_w, fy, kSmallFont, a(kDim));
    }
};

static void release_scan_state(void) {
    s_card_preview = false;
    s_hook_view = false;
    s_hook_panel = false;
    s_line_box_n = 0;
    std::vector<ScanWord>().swap(s_scan_words);
    std::vector<std::vector<uint32_t>>().swap(s_scan_lines);
    std::vector<EntryView>().swap(s_entries);
    s_entries_for = -1;
    s_entry = 0;
    s_sel = -1;
    s_popup = false;
    s_layout = PopupLayout();
    tsl::gfx::Renderer::flushGlyphCache();
}

/* Which game is in front, and its games.ini region. The overlay is loaded once and stays
 * resident while games are switched, so this runs every time it opens, not only at load
 * (where the ID was the wrong game's, or none: games.ini regions never applied). */
static void refresh_game_region(void) {
    u64 pid = 0, tid = 0;
    if (R_SUCCEEDED(s_rc_pminfo) && R_SUCCEEDED(pmdmntGetApplicationProcessId(&pid)) && pid != 0) {
        if (R_FAILED(pminfoGetProgramId(&tid, pid))) tid = 0;
    }
    if (s_region_known && tid == s_title_id) return;
    s_title_id = tid;
    s_region_known = true;
    SafirRect r;
    bool from_ini = tid != 0 && safir_games_ini_load(kGamesIniPath, tid, &r);
    s_region_saved = from_ini;
    if (!from_ini) {
        /* Default: scan the whole screen (any text box layout, NVL pages). */
        r = safir_rect_make(0, 0, SAFIR_SCREEN_WIDTH, SAFIR_SCREEN_HEIGHT);
    }
    s_scan_rect = r;
    if (tid != 0) {
        snprintf(s_region_status, sizeof(s_region_status), "Game %016llX: %s %u,%u %ux%u", (unsigned long long)tid,
                 from_ini ? "region from games.ini" : "full screen", r.x, r.y, r.w, r.h);
    } else {
        snprintf(s_region_status, sizeof(s_region_status), "No game detected: full screen");
    }
    evlog("%s", s_region_status);
}

static void start_scan_after(int frames) {
    if (s_capture_countdown > 0) {
        evlog("scan request (%d frames) ignored: countdown already %d", frames, s_capture_countdown);
        return;
    }
    evlog("scan request: capture in %d frames (popup was %s, word %d)", frames, s_popup ? "open" : "closed", s_sel);
    s_capture_countdown = frames;
    s_popup = false;
    s_sel = -1;
    s_entries.clear();
    s_entries_for = -1;
    s_layout.word = -2;
    set_pill("Scanning…");
}

static void start_scan(void) {
    start_scan_after(kBlankFramesBeforeCapture);
}

static u64 s_last_update_end = 0; /* update()'s end tick, for reopen detection */

class PopupGui : public tsl::Gui {
public:
    virtual tsl::elm::Element* createUI() override {
        return new PopupScreen();
    }

    virtual void update() override {
        mutexLock(&s_engine_mx);
        update_locked();
        mutexUnlock(&s_engine_mx);
    }

    void update_locked() {
        if (!s_hook_started) text_hook_poll_cmd(restart_self, cmd_unload_self);
        if (text_hook_take_reload()) reload_config_live();
        if (text_hook_take_state()) write_state_file();
        static u64 s_deferred_key = 0;
        s_deferred_key |= text_hook_take_key();
        if (!tsl::Overlay::get()->fadeAnimationPlaying()) {
            if (text_hook_take_hide()) {
                s_deferred_key = 0;
                tsl::Overlay::get()->hide();
                return;
            }
            if (s_deferred_key != 0 && ((s_deferred_key & HidNpadButton_B) || (s_capture_countdown == 0 && !s_scan_mid))) {
                tsl::impl::injectKeyFromThread(s_deferred_key);
                s_deferred_key = 0;
            }
        }
        if (s_scan_mid) { /* the "Scanning..." frame is on screen: decode, OCR, dictionary */
            run_scan_finish();
            after_scan();
            return; /* after_scan() took the end tick: a long scan is not a reopen */
        }
        {
            char m[160];
            if (anki_poll(m, sizeof(m))) {
                snprintf(s_set_note, sizeof(s_set_note), "%s", m);
                set_pill("%s", m);
            }
        }
        if (s_dictionary_menu) return;
        /* Reopen detection that does not depend on how the overlay was closed. While it is
         * hidden, libtesla's main thread sleeps in eventWait, so update() stops running; a
         * gap of more than 0.5 s between two updates means it was closed and opened again.
         * onShow() alone was not enough: after closing with the scan combo (libtesla hides
         * from its input thread, mid-frame) while a popup was open, reopening showed the
         * old popup instead of rescanning; closing with B first worked (console 2026-11-05).
         * The tick is taken at the END of update(), so a 400 ms scan inside it never counts.
         * A gap alone could also be one slow frame (a cold dictionary read on a slow card), so
         * it counts from 100 ms only after an onHide; without one it must be 2 s. */
        static bool s_hidden_since_scan = false;
        const u64 now = armGetSystemTick();
        const u32 hide_now = __atomic_load_n(&s_hide_count, __ATOMIC_ACQUIRE);
        if (hide_now != s_hide_logged) {
            s_hide_logged = hide_now;
            s_hidden_since_scan = true;
            evlog("onHide #%u seen by update()", (unsigned)s_hide_logged);
        }
        const u64 gap_ms = s_last_update_end ? armTicksToNs(now - s_last_update_end) / 1000000ULL : 0;
        if (gap_ms > 2000 || (s_hidden_since_scan && gap_ms > 100)) {
            evlog("update gap %llu ms%s: treated as reopen", (unsigned long long)gap_ms,
                  s_hidden_since_scan ? " after onHide" : "");
            s_scan_on_show = true;
        }
        if (s_scan_on_show) s_hidden_since_scan = false;

        if (!s_assets_probed) {
            load_assets_if_needed();
        }
        hook_log_status();
        if (s_scan_on_show && !s_scan_on_open_cfg) {
            evlog("scan on show: off (scan_on_open=0)");
            s_scan_on_show = false;
        }
        if (s_scan_on_show && s_hook_started) {
            /* Text hooks: the scan below checks the saved grids before it runs OCR. */
            refresh_game_region();
            s_hook_check = !s_hook_panel_cfg && hook_check_wanted();
            if (hook_try_direct_open()) {
                s_last_update_end = armGetSystemTick();
                return;
            }
        }
        if (s_scan_on_show && s_instant && s_pre_ready && !s_scan_words.empty()) {
            /* Instant scan: the background thread already read this screen. */
            refresh_game_region();
            const u64 t = now_ms();
            const u32 max_age = safir_prescan_interval_ms(&s_pre, t) + 500;
            if (s_pre_title == s_title_id && safir_prescan_cache_valid(&s_pre, t, max_age)) {
                evlog("scan on show: instant result of scan #%u (poll %llu ms old)", (unsigned)s_scan_no,
                      (unsigned long long)(t - s_pre.last_poll_ms));
                s_scan_on_show = false;
                s_scan_is_on_show = false;
                s_hook_check = false;
                s_hook_check_now = false;
                s_capture_countdown = 0;
                s_entries.clear();
                s_entries_for = -1;
                s_layout.word = -2;
                select_word(0);
                set_pill("Instant (pre-scanned)");
            } else {
                evlog("scan on show: instant result is stale, scanning again");
            }
        }
        if (s_scan_on_show) {
            evlog("scan on show: countdown was %d", s_capture_countdown);
            refresh_game_region();
            s_scan_on_show = false;
            s_capture_failures = 0;
            s_capture_countdown = 0; /* a countdown left from before the close must not block it */
            s_scan_is_on_show = true;
            s_no_text_retried = false;
            start_scan_after(kFramesBeforeFirstCapture);
        }
        if (s_capture_countdown > 0) {
            s_capture_countdown--;
            if (s_capture_countdown == 0) {
                /* The previous frames presented a transparent layer, so the capture
                 * contains only the game. */
                if (!run_scan_now()) after_scan();
            }
        }
        s_last_update_end = armGetSystemTick();
    }

    /* After a scan (whole, or finished by run_scan_finish): selection, textbox suggestion,
     * retries. */
    void after_scan() {
        {
            {
                s_entries_for = -1;
                if (!s_scan_words.empty()) select_word(0);
                if (s_suggest_after_scan && s_capture_failures == 0) {
                    s_suggest_after_scan = false;
                    SafirRect sb;
                    s_settings = true;
                    s_popup = false;
                    if (safir_region_suggest(&s_ocr_res, &sb)) {
                        evlog("textbox found: %u,%u %ux%u", sb.x, sb.y, sb.w, sb.h);
                        open_editor(sb);
                        snprintf(s_set_note, sizeof(s_set_note), "Textbox found: A saves it.");
                    } else {
                        snprintf(s_set_note, sizeof(s_set_note), "No textbox found here: set it by hand.");
                    }
                    s_region_known = false;
                    refresh_game_region(); /* back to the saved box until A */
                    s_pre_ready = false;   /* an instant result from the full screen is not this box's */
                } else if (!s_region_saved && s_title_id != 0 && s_offered_title != s_title_id && !s_scan_words.empty()) {
                    SafirRect sb;
                    if (safir_region_suggest(&s_ocr_res, &sb)) {
                        s_offered_title = s_title_id;
                        char prev[sizeof(s_pill)];
                        snprintf(prev, sizeof(prev), "%s", s_pill);
                        set_pill("%s  |  Tip: \uE0A2 > Find the textbox", prev);
                    }
                }
                if (s_suggest_after_scan && s_capture_failures > kMaxAutoRetries) {
                    s_suggest_after_scan = false;
                    s_region_known = false;
                    refresh_game_region();
                    snprintf(s_set_note, sizeof(s_set_note), "The screenshot failed: try again.");
                }
                if (s_capture_failures > 0 && s_capture_failures <= kMaxAutoRetries) {
                    char keep[sizeof(s_pill)];
                    copy_utf8_trunc(keep, sizeof(keep), s_pill);
                    const int wait = kRetryFrames[s_capture_failures - 1];
                    evlog("capture retry %d of %d in %d frames", s_capture_failures, kMaxAutoRetries, wait);
                    start_scan_after(wait);
                    copy_utf8_trunc(s_pill, sizeof(s_pill), keep); /* keep the codes visible */
                } else if (s_no_text && s_scan_is_on_show && !s_no_text_retried) {
                    /* Opening during a screen transition can catch a frame with no text yet. */
                    s_no_text_retried = true;
                    char keep[sizeof(s_pill)];
                    copy_utf8_trunc(keep, sizeof(keep), s_pill);
                    evlog("no text on open: one retry in 15 frames");
                    start_scan_after(15);
                    copy_utf8_trunc(s_pill, sizeof(s_pill), keep);
                } else {
                    s_scan_is_on_show = false;
                }
            }
        }
        write_state_file();
        s_last_update_end = armGetSystemTick();
    }

    virtual bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState &touchPos, HidAnalogStickState joyStickPosLeft,
                             HidAnalogStickState joyStickPosRight) override {
        mutexLock(&s_engine_mx);
        bool handled = input_locked(keysDown, keysHeld, touchPos, joyStickPosLeft, joyStickPosRight);
        mutexUnlock(&s_engine_mx);
        return handled;
    }

    bool input_locked(u64 keysDown, u64 keysHeld, const HidTouchState &touchPos, HidAnalogStickState joyStickPosLeft,
                      HidAnalogStickState joyStickPosRight) {
        (void)touchPos;
        (void)joyStickPosLeft;
        if (keysDown & (HidNpadButton_B | HidNpadButton_ZL | HidNpadButton_ZR | HidNpadButton_Y))
            evlog("keys %s%s%s%s (popup %s, countdown %d)", (keysDown & HidNpadButton_B) ? "B " : "",
                  (keysDown & HidNpadButton_ZL) ? "ZL " : "", (keysDown & HidNpadButton_ZR) ? "ZR " : "",
                  (keysDown & HidNpadButton_Y) ? "Y " : "", s_popup ? "open" : "closed", s_capture_countdown);
        if (s_capture_countdown > 0 || s_scan_mid) {
            /* B still hides; hide() rather than goBack(): goBack() unloads to the Tesla menu. */
            if (keysDown & HidNpadButton_B) tsl::Overlay::get()->hide();
            return true;
        }

        if (s_dictionary_menu) {
            int state = update_menu_state(nullptr);
            if (state == DICT_CHECKING || state == DICT_FETCHING) {
                if (keysDown & HidNpadButton_B) dict_update_cancel();
            } else if (state == DICT_READY) {
                if (keysDown & HidNpadButton_A) restart_self();
            } else if (keysDown & HidNpadButton_B) s_dictionary_menu = false;
            else if (update_busy()) { /* the other update is still running */ }
            else if (keysDown & HidNpadButton_A) s_update_app ? app_update_start() : dict_update_start();
            else if (!s_update_app && (keysDown & HidNpadButton_Y) && dict_update_version() && dict_use_bundled())
                restart_self();
            return true;
        }
        if (s_tutorial_page >= 0) {
            if (keysDown & HidNpadButton_B) { finish_tutorial(); return true; } /* skip */
            if (keysDown & (HidNpadButton_A | HidNpadButton_AnyRight)) {
                if (++s_tutorial_page >= kTutorialPages) finish_tutorial();
            } else if ((keysDown & HidNpadButton_AnyLeft) && s_tutorial_page > 0) {
                s_tutorial_page--;
            }
            return true;
        }
        if (s_edit) {
            if (keysDown & HidNpadButton_B) { s_edit = false; return true; }
            if (keysDown & HidNpadButton_A) {
                /* The same box again (A pressed fast many times): nothing to write. */
                const bool same = game_has_region() && s_scan_rect.x == s_edit_rect.x && s_scan_rect.y == s_edit_rect.y &&
                                  s_scan_rect.w == s_edit_rect.w && s_scan_rect.h == s_edit_rect.h;
                if (same) {
                    snprintf(s_set_note, sizeof(s_set_note), "This textbox is already saved.");
                } else if (s_title_id != 0 && safir_games_ini_save(kGamesIniPath, s_title_id, s_edit_rect)) {
                    s_region_known = false;
                    refresh_game_region();
                    s_pre_ready = false;
                    snprintf(s_set_note, sizeof(s_set_note), "Saved: this game now scans only the textbox.");
                } else {
                    snprintf(s_set_note, sizeof(s_set_note), "Could not write games.ini.");
                }
                evlog("textbox editor: %s %u,%u %ux%u", s_set_note, s_edit_rect.x, s_edit_rect.y, s_edit_rect.w, s_edit_rect.h);
                s_edit = false;
                return true;
            }
            if (keysDown & HidNpadButton_Y) s_edit_rect = s_edit_start;
            if (keysDown & HidNpadButton_X) editor_nudge(-s_edit_rect.x + 16, 0, 1248 - s_edit_rect.w, 0);
            /* D-pad: 8 px steps. Sticks: proportional, every frame. */
            int dx = 0, dy = 0;
            if (keysDown & HidNpadButton_Left) dx -= 8;
            if (keysDown & HidNpadButton_Right) dx += 8;
            if (keysDown & HidNpadButton_Up) dy -= 8;
            if (keysDown & HidNpadButton_Down) dy += 8;
            dx += joyStickPosLeft.x / 8192 * 2; /* even steps: the box is kept on even pixels */
            dy -= joyStickPosLeft.y / 8192 * 2;
            const int dw = joyStickPosRight.x / 8192 * 2, dh = -joyStickPosRight.y / 8192 * 2;
            if (dx || dy || dw || dh) editor_nudge(dx, dy, dw, dh);
            return true;
        }
        if (s_card_preview) {
            if (keysDown & HidNpadButton_B) s_card_preview = false;
            else if (s_anki_job == ANKI_IDLE) {
                if ((keysDown & HidNpadButton_X) || ((keysDown & HidNpadButton_A) && !s_anki.host[0])) {
                    s_card_preview = false;
                    s_settings = true;
                    s_set_row = s_anki.host[0] ? SET_ANKI_DECK : SET_ANKI;
                    snprintf(s_set_note, sizeof(s_set_note), "A loads options. Left/right selects. Minus previews.");
                } else if (keysDown & HidNpadButton_Y) s_card_sentence = !s_card_sentence;
                else if ((keysDown & HidNpadButton_A) && s_entry >= 0 && s_entry < (int)s_entries.size() &&
                         s_sel >= 0 && s_sel < (int)s_scan_words.size()) add_to_anki();
            }
            return true;
        }
        if (s_settings && s_combo_edit) {
            if (keysDown & HidNpadButton_B) s_combo_edit = false;
            else if (keysDown & HidNpadButton_A) s_combo_mask ^= kComboKeys[s_combo_cursor];
            else if ((keysDown & HidNpadButton_X) && s_combo_mask) {
                auto combo = tsl::hlp::keysToComboString(s_combo_mask);
                if (combo.size() < sizeof(s_scan_combo_name)) {
                    copy_utf8_trunc(s_scan_combo_name, sizeof(s_scan_combo_name), combo.c_str());
                    __atomic_store_n(&tsl::cfg::extraLaunchCombo, s_combo_mask, __ATOMIC_RELEASE);
                    save_config(s_scan_combo_name);
                    s_combo_edit = false;
                    snprintf(s_set_note, sizeof(s_set_note), "Scan buttons saved.");
                }
            } else if (keysDown & HidNpadButton_AnyRight) s_combo_cursor = (s_combo_cursor + 1) % 16;
            else if (keysDown & HidNpadButton_AnyLeft) s_combo_cursor = (s_combo_cursor + 15) % 16;
            else if (keysDown & HidNpadButton_AnyUp) s_combo_cursor = (s_combo_cursor + 12) % 16;
            else if (keysDown & HidNpadButton_AnyDown) s_combo_cursor = (s_combo_cursor + 4) % 16;
            return true;
        }
        if (s_settings) {
            if (keysDown & (HidNpadButton_B | HidNpadButton_X)) { s_settings = false; return true; }
            if (keysDown & HidNpadButton_AnyDown) s_set_row = (s_set_row + 1) % SET_ROWS;
            if (keysDown & HidNpadButton_AnyUp) s_set_row = (s_set_row + SET_ROWS - 1) % SET_ROWS;
            if (keysDown & HidNpadButton_A) setting_change(s_set_row, 0);
            if (keysDown & HidNpadButton_AnyRight) setting_change(s_set_row, +1);
            if (keysDown & HidNpadButton_AnyLeft) setting_change(s_set_row, -1);
            return true;
        }
        if (keysDown & HidNpadButton_X) {
            s_settings = true;
            s_set_note[0] = '\0';
            return true;
        }

        if (keysDown & HidNpadButton_B) {
            if (s_popup) { s_popup = false; return true; }
            /* Hide, back to the game. Returning false would make libtesla call goBack(),
             * which unloads safir to the Tesla menu when Tesla launched it. */
            tsl::Overlay::get()->hide();
            return true;
        }
        if (keysDown & HidNpadButton_Y) { s_hook_check = false; s_capture_failures = 0; start_scan(); return true; }
        if ((keysDown & HidNpadButton_Minus) && s_popup && s_sel >= 0 && s_sel < (int)s_scan_words.size() &&
            s_entry >= 0 && s_entry < (int)s_entries.size()) {
            s_card_preview = true;
            s_card_result[0] = 0;
            return true;
        }
        if (keysDown & HidNpadButton_Plus) {
            /* Unload safir: nx-ovlloader goes back to the Tesla menu. */
            tsl::Overlay::get()->close();
            return true;
        }
        if (keysDown & HidNpadButton_A) {
            if (s_sel < 0) select_word(0);
            else s_popup = !s_popup;
            return true;
        }
        if ((keysDown & HidNpadButton_StickR) && s_popup && s_layout.accents > 1) {
            s_layout.accent = (s_layout.accent + 1) % s_layout.accents;
            return true;
        }
        if (keysDown & HidNpadButton_R) { if (s_popup) step_entry(+1); return true; }
        if (keysDown & HidNpadButton_L) { if (s_popup) step_entry(-1); return true; }
        if (keysDown & HidNpadButton_AnyRight && !(keysDown & HidNpadButton_StickRRight)) { select_word(s_sel < 0 ? 0 : s_sel + 1); return true; }
        if (keysDown & HidNpadButton_AnyLeft && !(keysDown & HidNpadButton_StickRLeft))   { select_word(s_sel < 0 ? 0 : s_sel - 1); return true; }
        if (keysDown & HidNpadButton_AnyDown && !(keysDown & HidNpadButton_StickRDown)) { select_line(+1); return true; }
        if (keysDown & HidNpadButton_AnyUp && !(keysDown & HidNpadButton_StickRUp))     { select_line(-1); return true; }

        /* Scroll the glossary: ZL/ZR, or the right stick (repeats while held). */
        static u32 repeat = 0;
        int dir = 0;
        if ((keysDown & HidNpadButton_ZR) || joyStickPosRight.y < -16000) dir = +1;
        if ((keysDown & HidNpadButton_ZL) || joyStickPosRight.y > 16000) dir = -1;
        if (dir != 0 && s_popup) {
            bool stick = (keysDown & (HidNpadButton_ZL | HidNpadButton_ZR)) == 0;
            if (!stick || (repeat++ % 6) == 0) s_scroll = std::max(0, s_scroll + dir);
            return true;
        }
        /* Right stick left/right: entries (repeats while held). */
        static u32 repeat_x = 0;
        int dx = joyStickPosRight.x > 16000 ? +1 : joyStickPosRight.x < -16000 ? -1 : 0;
        if (dx != 0 && s_popup) {
            if ((repeat_x++ % 12) == 0) step_entry(dx);
            return true;
        }
        repeat = 0;
        repeat_x = 0;
        (void)keysHeld;
        return true;
    }
};

class SafirOverlay : public tsl::Overlay {
public:
    virtual void initServices() override {
        /* tsl::loop() already wraps initServices() in an sm session. */
        tsl::cfg::FullScreen = true; /* popup over the game: initScreen() runs after this */
        const Result caps_rc = safir_caps_hold(); /* retried before each capture if it failed (sys-botbase busy) */
        s_rc_pminfo = pminfoInitialize();

        fsdevMountSdmc();
        load_scan_combo();
        load_tutorial_state();
        dict_update_init();
        s_dictionary_menu = !dict_update_version() && (s_tutorial_page >= 0 || !file_exists(dict_update_path(false)));
        /* Long-lived buffers before the framebuffers, so they never split the heap later.
         * Glyph cache storage, fixed for the overlay's life: 1024 slots + 160 KB of bitmaps
         * (three font sizes x a few hundred characters on screen at once). */
        static const u32 kGlyphSlots = 1024;
        static const size_t kGlyphArena = 160 * 1024;
        /* Text hooks: the script arena and the hook thread's stack (switch/text_hook.c). */
        const size_t kHookBytes = SAFIR_JS_ARENA_BYTES + 64 * 1024;
        choose_ocr_model(kPageCacheBytes + kGlyphSlots * sizeof(SafirGlyph) + kGlyphArena +
                         (s_hook_on ? kHookBytes : 0)); /* the biggest one first */
        s_page_cache = malloc(kPageCacheBytes);
        {
            SafirGlyph *slots = (SafirGlyph *)malloc(kGlyphSlots * sizeof(SafirGlyph));
            u8 *arena = (u8 *)malloc(kGlyphArena);
            if (slots && arena) tsl::gfx::Renderer::setGlyphCacheStorage(slots, kGlyphSlots, arena, kGlyphArena);
            else { free(slots); free(arena); } /* the small built-in storage stays */
        }
        mutexInit(&s_engine_mx);
        /* Text hooks only when a scan still fits after them: the smallest popup, the capture
         * block, the reserve and 128 KB more (console 2026-12-06: with 1216 KB free at start and
         * the hooks on, every scan after the first found no capture block). */
        const size_t hook_need = kHookBytes + framebuffer_cost(512, 256) + kCaptureBlockBytes + (416 + 128) * 1024;
        if (s_hook_on && largest_free_block() < hook_need) {
            s_hook_low_mem = true;
            evlog("text hooks off: memory (%zu KB free, needs %zu KB; ocr_model=small or auto frees some)",
                  largest_free_block() / 1024, hook_need / 1024);
        } else if (s_hook_on) { /* the script engine's arena and the thread's stack, before the popup */
            s_hook_arena = malloc(SAFIR_JS_ARENA_BYTES);
            TextHookCfg hc = { s_hook_arena, SAFIR_JS_ARENA_BYTES, "sdmc:/switch/safir/hooks/", hook_alloc, hook_release,
                               s_hook_any_version ? 1 : 0, s_fix_download ? 1 : 0, s_fix_report ? 1 : 0,
                               restart_self, cmd_show_self, cmd_unload_self, cmd_is_open };
            if (s_hook_arena && text_hook_start(&hc) == 0) {
                s_hook_started = true;
            } else {
                free(s_hook_arena);
                s_hook_arena = nullptr;
            }
        }
        if (s_instant) { /* the instant-scan buffer before the popup takes the rest */
            char note[96];
            if (!prescan_enable(note, sizeof(note))) {
                s_instant = false;
                evlog("instant scan off: %s", note);
            }
        }
        choose_popup_size();          /* then the widest popup layer that still fits */
        choose_shared_model();        /* share_popup_memory=1: the model that fits in it */
        write_memory_log_head();

        safir_ledger_init();

        refresh_game_region();
        evlog("overlay loaded (build " __DATE__ " " __TIME__ "); scan combo %s", s_scan_combo_name);
        evlog("%s", app_update_tag());
        evlog("%s", s_ocr_model_note);
        evlog("caps:sc at start: %s (rc=0x%x)", R_SUCCEEDED(caps_rc) ? "open" : "failed", (unsigned)caps_rc);
        evlog("text hooks %s", s_hook_started ? "started" : !s_hook_on ? "off (config)" : s_hook_low_mem ? "off: memory" : "off: could not start");
        write_state_file();
    }

    virtual void exitServices() override {
        dict_update_cancel();
        dict_update_join();
        /* Order matters. The 2168-0002 crash in ovlloader (Data Abort at 0x30 inside
         * _lseek_r <- _fclose_r <- exit) came from unmounting sdmc while the
         * dictionary's FILE* was still open: libc's exit() then flushed that stream
         * through a NULL devoptab entry. Stop the worker, close every file, THEN unmount. */
        evlog_hold(false);
        if (s_restarting) evlog("cmd file: restart, safir.ovl loads again");
        else if (s_unloading) evlog("cmd file: unload, exiting");
        text_hook_stop();             /* the game's instructions back, detached, joined */
        free(s_hook_arena);
        s_hook_arena = nullptr;
        s_hook_started = false;
        prescan_stop_thread();        /* joined before anything it uses is closed */
        safir_net_cancel();
        anki_join();
        free(s_pre_state);
        s_pre_state = nullptr;

        safir_dict_close(&s_switch_dict);
        s_dict_loaded = false;

        safir_dict_set_page_cache(&s_switch_dict, nullptr, 0);
        free(s_page_cache);
        s_page_cache = nullptr;

        release_capture_buffers();

        fsdevUnmountDevice("sdmc");
        safir_caps_release();
        if (R_SUCCEEDED(s_rc_pminfo)) pminfoExit();
    }

    virtual void onShow() override {
        if (s_restarting || s_unloading) return; /* shown for one frame only, to exit */
        ::requestForeground(true);
        __atomic_store_n(&s_overlay_visible, 1, __ATOMIC_RELEASE);
        s_pre_fg = true;            /* the instant-scan thread stands down */
        s_scan_on_show = true;      /* every time the overlay opens: scan what is on screen */
        s_settings = false;
        s_card_preview = false;
        s_combo_edit = false;
        if (s_suggest_after_scan) { /* "Find the textbox" did not finish: back to the saved box */
            s_suggest_after_scan = false;
            s_region_known = false;
        }
        evlog("onShow (popup %s, word %d, countdown %d, scans so far %u)", s_popup ? "open" : "closed", s_sel,
              s_capture_countdown, (unsigned)s_scan_no);
    }

    virtual void onHide() override {
        __atomic_store_n(&s_overlay_visible, 0, __ATOMIC_RELEASE);
        ::requestForeground(false);
        s_pre_fg = false;
        __atomic_add_fetch(&s_hide_count, 1, __ATOMIC_SEQ_CST); /* may run on libtesla's input thread: no file I/O here */
    }

    virtual std::unique_ptr<tsl::Gui> loadInitialGui() override {
        return initially<PopupGui>();
    }
};

int main(int argc, char **argv) {
    return tsl::loop<SafirOverlay>(argc, argv);
}
#else
/* Host stub entrypoint */
int main(void) {
    return 0;
}
#endif
