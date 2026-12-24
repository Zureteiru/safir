/*
 * switch/screen_tap.c
 *
 * See screen_tap.h.
 */
#include "screen_tap.h"

#include <stdio.h>
#include <string.h>
#include <switch.h>
#include <arm_neon.h>

#include "vic40_config.h"

/* ---- Display controller (read only) ------------------------------------------------------ */
#define CAR_PA 0x60006000ul
#define DC_PA(head) (0x54200000ul + (head) * 0x40000ul)
#define CAR_RST_DEVICES_L (0x004 / 4)
#define CAR_CLK_OUT_ENB_L (0x010 / 4)
#define DC_CMD_DISPLAY_COMMAND 0x032
#define DC_DISP_DISP_ACTIVE 0x409
/* A window's registers (Linux: DC_WIN_* 0x700.., DC_WINBUF_* 0x800..) at its own aperture */
#define WIN(i, reg) (0xb80 + (i) * 0x200 + ((reg) - 0x700))
#define WINBUF(i, reg) (0xbc0 + (i) * 0x200 + ((reg) - 0x800))
#define DC_WIN_WIN_OPTIONS 0x700
#define DC_WIN_BYTE_SWAP 0x701
#define DC_WIN_COLOR_DEPTH 0x703
#define DC_WIN_SIZE 0x705
#define DC_WIN_PRESCALED_SIZE 0x706
#define DC_WIN_LINE_STRIDE 0x70a
#define DC_WIN_LAYER_CONTROL 0x716
#define DC_WINBUF_START_ADDR 0x800
#define DC_WINBUF_ADDR_H_OFFSET 0x806
#define DC_WINBUF_ADDR_V_OFFSET 0x808
#define DC_WINBUF_SURFACE_KIND 0x80b
#define DC_WINBUF_START_ADDR_HI 0x80d
#define DC_WINBUF_CDE_CONTROL 0x82f
#define WIN_ENABLE (1u << 30)
#define WIN_H_DIRECTION (1u << 0)
#define WIN_V_DIRECTION (1u << 2)
#define WIN_SCAN_COLUMN (1u << 4)
#define COLOR_B8G8R8A8 12
#define COLOR_R8G8B8A8 13

static const volatile u32 *s_car = NULL, *s_dc[2] = { NULL, NULL };
static bool s_mapped = false, s_map_tried = false;
static char s_status[160] = "not opened";

static const volatile u32 *map_io(u64 pa, u64 size) {
    u64 va = 0, got = 0;
    if (R_FAILED(svcQueryMemoryMapping(&va, &got, pa, size)) || !va || got < size) return NULL;
    return (const volatile u32 *)va;
}

static u32 le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

/* A system call that nx-ovlloader's NPDM does not allow ends the overlay, and the loader passes no
 * syscall hints. So its kernel capabilities are read from its own exefs.nsp: system calls 0x55
 * (QueryMemoryMapping) and 0x7F (CallSecureMonitor), and the display registers mapped. */
static bool loader_allows(void) {
    static u8 b[4096];
    FILE *f = fopen("sdmc:/atmosphere/contents/420000000007E51A/exefs.nsp", "rb");
    if (!f) return false;
    bool query = false, smc = false, display = false;
    size_t n = fread(b, 1, sizeof(b), f);
    const u32 files = n >= 16 && memcmp(b, "PFS0", 4) == 0 ? le32(b + 4) : 0;
    const u32 names = 16 + files * 24, data = names + (files ? le32(b + 8) : 0);
    u32 off = 0;
    for (u32 i = 0; files <= 8 && i < files && data < n; ++i)
        if (strncmp((const char *)b + names + le32(b + 16 + i * 24 + 16), "main.npdm", 10) == 0)
            off = data + le32(b + 16 + i * 24);
    n = off && fseek(f, (long)off, SEEK_SET) == 0 ? fread(b, 1, sizeof(b), f) : 0;
    fclose(f);
    const u32 aci = n >= 0x80 && memcmp(b, "META", 4) == 0 ? le32(b + 0x70) : 0;
    if (!aci || aci + 0x40 > n) return false;
    const u32 kac = aci + le32(b + aci + 0x30), len = le32(b + aci + 0x34);
    if (kac > n || len > n - kac) return false;
    for (u32 i = 0; i + 4 <= len; i += 4) {
        const u32 c = le32(b + kac + i);
        if ((c & 0x1f) == 0x0f) { /* system calls: 24 bits, group in the top 3 */
            if (c >> 29 == 0x55 / 24 && (c >> (5 + 0x55 % 24) & 1)) query = true;
            if (c >> 29 == 0x7F / 24 && (c >> (5 + 0x7F % 24) & 1)) smc = true;
        } else if ((c & 0x7f) == 0x3f && i + 8 <= len) { /* a mapped range: address, then size */
            const u64 pa = (u64)(c >> 7 & 0xffffff) << 12, size = (u64)(le32(b + kac + i + 4) >> 7 & 0xfffff) << 12;
            if (pa <= DC_PA(0) && pa + size >= DC_PA(1) + 0x4000) display = true;
            i += 4;
        }
    }
    return query && smc && display;
}

static bool map_registers(void) {
    if (s_map_tried) return s_mapped;
    s_map_tried = true;
    if (!hosversionAtLeast(10, 0, 0) || !loader_allows()) return false;
    s_car = map_io(CAR_PA, 0x1000);
    for (int h = 0; h < 2; ++h) s_dc[h] = map_io(DC_PA(h), 0x4000);
    s_mapped = s_car && (s_dc[0] || s_dc[1]);
    return s_mapped;
}

/* A head without a clock, or in reset, must not be read: the bus would hang. */
static bool head_runs(int h) {
    const u32 bit = 1u << (27 - h); /* DISP1 27, DISP2 26 */
    return s_dc[h] && (s_car[CAR_CLK_OUT_ENB_L] & bit) && !(s_car[CAR_RST_DEVICES_L] & bit) &&
           (s_dc[h][DC_CMD_DISPLAY_COMMAND] & 0x60);
}

static bool read_scene(ScreenTapScene *out) {
    for (int h = 0; h < 2; ++h) {
        if (!head_runs(h)) continue;
        const volatile u32 *r = s_dc[h];
        const u32 act = r[DC_DISP_DISP_ACTIVE], dw = act & 0x1fff, dh = (act >> 16) & 0x1fff;
        if (dw < 640 || dh < 480) continue;
        int best = -1, large = 0;
        u32 best_depth = 0;
        ScreenTapScene sc;
        memset(&sc, 0, sizeof(sc));
        for (int i = 0; i < 3; ++i) {
            const u32 opt = r[WIN(i, DC_WIN_WIN_OPTIONS)];
            if (!(opt & WIN_ENABLE)) continue;
            const u32 pre = r[WIN(i, DC_WIN_PRESCALED_SIZE)], ext = r[WIN(i, DC_WIN_SIZE)];
            const u32 sw = (pre & 0x7fff) / 4, sh = (pre >> 16) & 0x1fff; /* buffer pixels, 4 bytes each */
            const u32 ew = ext & 0x1fff, eh = (ext >> 16) & 0x1fff;       /* on the screen */
            if (sw < 64 || sh < 64) continue;
            if (ew * eh * 2 >= dw * dh) large++;
            const u32 fmt = r[WIN(i, DC_WIN_COLOR_DEPTH)], kind = r[WINBUF(i, DC_WINBUF_SURFACE_KIND)];
            if (ew < dw - 8 || eh < dh - 8 || (fmt != COLOR_B8G8R8A8 && fmt != COLOR_R8G8B8A8)) continue;
            if (r[WIN(i, DC_WIN_BYTE_SWAP)] || (r[WINBUF(i, DC_WINBUF_CDE_CONTROL)] & 1) || (kind & 3) == 1 ||
                (kind & 3) == 3) continue; /* byte-swapped, compressed or tiled */
            const u32 depth = r[WIN(i, DC_WIN_LAYER_CONTROL)] & 0xff; /* larger: further back */
            if (best >= 0 && depth <= best_depth) continue;
            const u32 lo = r[WINBUF(i, DC_WINBUF_START_ADDR)], hi = r[WINBUF(i, DC_WINBUF_START_ADDR_HI)];
            const s32 ox = (s32)(r[WINBUF(i, DC_WINBUF_ADDR_H_OFFSET)] / 4),
                      oy = (s32)r[WINBUF(i, DC_WINBUF_ADDR_V_OFFSET)];
            /* The panel is portrait in handheld mode: one output line then runs down the buffer. */
            const bool col = (opt & WIN_SCAN_COLUMN) != 0;
            const s32 w = (s32)(col ? sh : sw), hh = (s32)(col ? sw : sh);
            sc.x0 = (opt & WIN_H_DIRECTION) ? ox - w + 1 : ox;
            sc.y0 = (opt & WIN_V_DIRECTION) ? oy - hh + 1 : oy;
            sc.w = w;
            sc.h = hh;
            /* Handheld turns the picture onto the portrait panel, which mirrors one of the two
             * directions by itself. What is left over is the game's own: OpenGL-style pictures
             * have their first row at the bottom. */
            sc.flip = (((opt & WIN_H_DIRECTION) != 0) != ((opt & WIN_V_DIRECTION) != 0)) != col;
            sc.addr = (u64)hi << 32 | lo;
            sc.pitch = r[WIN(i, DC_WIN_LINE_STRIDE)] & 0xffff;
            sc.fmt = (u8)fmt;
            sc.blk = (kind & 3) == 2 ? (u8)((kind >> 4) & 7) : 0xff;
            if (opt != r[WIN(i, DC_WIN_WIN_OPTIONS)] || pre != r[WIN(i, DC_WIN_PRESCALED_SIZE)] ||
                lo != r[WINBUF(i, DC_WINBUF_START_ADDR)]) return false; /* reprogrammed while read */
            best = i;
            best_depth = depth;
        }
        if (best < 0) continue;
        if (sc.x0 < 0 || sc.y0 < 0 || sc.w > sc.h * 2 || sc.h > sc.w || sc.pitch < (u32)(sc.x0 + sc.w) * 4 ||
            (sc.addr & 0xff)) return false; /* address 0 is valid: Kanon's swapchain starts there */
        sc.covered = large > 1;
        *out = sc;
        return true;
    }
    return false;
}

bool screen_tap_scene(ScreenTapScene *out) {
    if (!map_registers()) return false;
    for (int t = 0; t < 4; ++t) {
        if (read_scene(out)) return true;
        svcSleepThread(200000);
    }
    return false;
}

/* ---- VIC channel ------------------------------------------------------------------------- */
#define CFG_OFF 0x0000
#define CMD_OFF 0x1000
#define FILTER_OFF 0x2000 /* 16 KB of zeros: the filter coefficients the job may read */
#define STAGE_OFF 0x6000
#define STAGE_BYTES (SCREEN_TAP_BYTES - STAGE_OFF)
#define SET_FILTER_STRUCT_OFFSET 0x70C /* not in vic40_config.h */
#define VIC_FMT_L8 1
#define VIC_FMT_R8 4
#define VIC_FMT_A8B8G8R8 31 /* bytes R, G, B, A */
#define VIC_FMT_A8R8G8B8 32 /* bytes B, G, R, A */
#define VIC_CACHE_WIDTH_64BX4 2

static Mutex s_mx; /* held from a successful begin to its end */
static u8 *s_mem = NULL;
static NvMap s_map;
static u32 s_fd = ~0u, s_iova = 0, s_syncpt = 0;
static bool s_open = false, s_have_map = false, s_have_iova = false, s_nv = false, s_nvmap = false, s_nvfence = false;
static u8 s_fails = 0;
typedef struct { u32 handle, id, size, iova; } Pin; /* a buffer mapped in our channel */

/* The surface the job reads. */
typedef struct {
    u32 addr;      /* device address, 256-byte aligned */
    u32 pitch;     /* bytes per row */
    u32 rows;      /* rows of the surface */
    u8 vic_fmt, blk; /* blk: 0xff pitch linear */
} Surface;

/* MC_SMMU_*_ASID: whether the display and the VIC share an address space. Read through the
 * secure monitor (Atmosphère's register access call), mask 0: nothing is written. */
static bool mc_read(u32 reg, u32 *v) {
    SecmonArgs a;
    memset(&a, 0, sizeof(a));
    a.X[0] = 0xF0000002;
    a.X[1] = 0x70019000ul + reg;
    svcCallSecureMonitor(&a);
    *v = (u32)a.X[1];
    return a.X[0] == 0;
}
static bool same_address_space(u32 v[3]) {
    memset(v, 0, 3 * sizeof(u32));
    if (!s_mapped) return false; /* loader_allows() */
    if (!mc_read(0x284, &v[0]) || !mc_read(0x240, &v[1]) || !mc_read(0x244, &v[2])) return false;
    const u32 mask = 0x800000ffu; /* enabled, and the first address space id */
    return (v[0] & mask) == (v[1] & mask) || (v[0] & mask) == (v[2] & mask);
}

static void unpin_all(void);
static void close_channel(void) {
    if (s_open) unpin_all();
    s_open = false;
    if (s_have_iova) {
        const nvioctl_command_buffer_map m = { s_map.handle, s_iova };
        nvioctlChannel_UnmapCommandBuffer(s_fd, &m, 1, false);
        s_have_iova = false;
    }
    if (s_fd != ~0u) nvClose(s_fd);
    s_fd = ~0u;
    if (s_have_map) nvMapClose(&s_map);
    s_have_map = false;
    if (s_nvfence) nvFenceExit();
    if (s_nvmap) nvMapExit();
    if (s_nv) nvExit();
    s_nvfence = s_nvmap = s_nv = false;
}

void screen_tap_close(void) {
    mutexLock(&s_mx);
    close_channel();
    mutexUnlock(&s_mx);
}

bool screen_tap_open(void *mem, size_t bytes) {
    if (s_open) return true;
    if (!mem || ((uintptr_t)mem & 0xfff) || bytes < SCREEN_TAP_BYTES) return false;
    if (!map_registers()) {
        snprintf(s_status, sizeof(s_status), "display registers not mapped (needs nx-ovlloader 2.0.4)");
        return false;
    }
    u32 as[3];
    if (!same_address_space(as)) {
        snprintf(s_status, sizeof(s_status), "VIC and display do not share memory (%08x %08x %08x)", as[0], as[1], as[2]);
        return false;
    }
    s_mem = (u8 *)mem;
    memset(s_mem, 0, SCREEN_TAP_BYTES);
    /* Only this kind of session may open another process' buffer by its id (HOS 23.5.0: the kind for
     * applets gets 2348-0001). It is the overlay's only nv session, its popup is drawn through it. */
    extern NvServiceType __nx_nv_service_type;
    const NvServiceType keep = __nx_nv_service_type;
    __nx_nv_service_type = NvServiceType_Factory;
    const char *step = "nv";
    Result rc = nvInitialize();
    s_nv = R_SUCCEEDED(rc);
    if (s_nv) { step = "nvmap"; rc = nvMapInit(); s_nvmap = R_SUCCEEDED(rc); }
    if (R_SUCCEEDED(rc)) { step = "fence"; rc = nvFenceInit(); s_nvfence = R_SUCCEEDED(rc); }
    if (R_SUCCEEDED(rc)) { step = "nvhost-vic"; rc = nvOpen(&s_fd, "/dev/nvhost-vic"); if (R_FAILED(rc)) s_fd = ~0u; }
    if (R_SUCCEEDED(rc)) { step = "SetNvmapFd"; rc = nvioctlChannel_SetNvmapFd(s_fd, nvMapGetFd()); }
    if (R_SUCCEEDED(rc)) { step = "GetSyncpt"; rc = nvioctlChannel_GetSyncpt(s_fd, 0, &s_syncpt); }
    if (R_SUCCEEDED(rc)) {
        step = "block";
        rc = nvMapCreate(&s_map, s_mem, SCREEN_TAP_BYTES, 0x1000, NvKind_Pitch, true);
        s_have_map = R_SUCCEEDED(rc);
    }
    if (R_SUCCEEDED(rc)) {
        step = "map";
        nvioctl_command_buffer_map m = { s_map.handle, 0 };
        rc = nvioctlChannel_MapCommandBuffer(s_fd, &m, 1, false);
        s_iova = m.iova;
        s_have_iova = R_SUCCEEDED(rc);
    }
    if (R_FAILED(rc)) {
        snprintf(s_status, sizeof(s_status), "%s failed: %04u-%04u", step, 2000u + R_MODULE(rc), R_DESCRIPTION(rc));
        close_channel();
        __nx_nv_service_type = keep;
        return false;
    }
    s_fails = 0;
    s_open = true;
    snprintf(s_status, sizeof(s_status), "open (syncpoint %u, block at %08x)", s_syncpt, s_iova);
    return true;
}

const char *screen_tap_status(void) { return s_status; }

/* Waits until the last job is done, so that its memory can be used or let go. */
static bool wait_fence(u32 value, s32 us) {
    NvFence f = { s_syncpt, value };
    return R_SUCCEEDED(nvFenceWait(&f, us));
}

static u32 *push_method(u32 *p, u32 method, u32 value) {
    *p++ = 1u << 28 | 0x10u << 16 | 2u; /* host1x: METHOD_OFFSET, METHOD_DATA */
    *p++ = method >> 2;
    *p++ = value;
    return p;
}

/* Fields that a test varies. */
typedef struct {
    u8 out_fmt;
    s32 coef[3]; /* luma weights of R, G, B */
    u8 shift;
    bool matrix;
} Tone;
static Tone s_tone = { VIC_FMT_L8, { 78381, 153616, 29884 }, 10, true }; /* the JPEG's luma (console, colour bars) */

static const Tone kColour = { VIC_FMT_A8B8G8R8, { 0, 0, 0 }, 0, false };

/* One job: the source rectangle (16.16 pixels) into w x h pixels at the stage, `stride` bytes a row. */
static int vic_job(const Surface *src, u32 x16, u32 y16, u32 w16, u32 h16, u32 w, u32 h, u32 stride, bool flip,
                   const Tone *tone) {
    if (s_fails >= 3) return -10;
    ConfigStruct *c = (ConfigStruct *)(void *)(s_mem + CFG_OFF);
    memset(c, 0, sizeof(*c));
    OutputConfig *o = &c->outputConfig;
    o->BackgroundAlpha = 1023;
    o->TargetRectRight = w - 1;
    o->TargetRectBottom = h - 1;
    o->OutputFlipY = flip;
    OutputSurfaceConfig *os = &c->outputSurfaceConfig;
    os->OutPixelFormat = tone->out_fmt;
    os->OutSurfaceWidth = w - 1;
    os->OutSurfaceHeight = h - 1;
    os->OutLumaWidth = stride / (tone->out_fmt == VIC_FMT_L8 || tone->out_fmt == VIC_FMT_R8 ? 1 : 4) - 1;
    os->OutLumaHeight = h - 1;
    os->OutChromaWidth = os->OutChromaHeight = 16383;
    SlotConfig *s = &c->slotStruct[0].slotConfig;
    s->SlotEnable = 1;
    s->CurrentFieldEnable = 1;
    s->FilterLengthX = s->FilterLengthY = 1; /* 2 taps: at 2:1 the mean of 2x2 pixels */
    s->SoftClampHigh = 1023;
    s->PlanarAlpha = 1023;
    s->ConstantAlpha = 1;
    s->SourceRectLeft = x16;
    s->SourceRectRight = x16 + w16 - 0x10000;
    s->SourceRectTop = y16;
    s->SourceRectBottom = y16 + h16 - 0x10000;
    s->DestRectRight = w - 1;
    s->DestRectBottom = h - 1;
    SlotSurfaceConfig *ss = &c->slotStruct[0].slotSurfaceConfig;
    ss->SlotPixelFormat = src->vic_fmt;
    ss->SlotBlkKind = src->blk == 0xff ? 0 : 1;
    ss->SlotBlkHeight = src->blk == 0xff ? 0 : src->blk;
    ss->SlotCacheWidth = VIC_CACHE_WIDTH_64BX4;
    ss->SlotSurfaceWidth = ss->SlotLumaWidth = src->pitch / 4 - 1;
    ss->SlotSurfaceHeight = ss->SlotLumaHeight = src->rows - 1;
    ss->SlotChromaWidth = ss->SlotChromaHeight = 16383;
    if (tone->matrix) { /* every output channel is the luma, so the one that is stored is too */
        MatrixStruct *m = &c->slotStruct[0].colorMatrixStruct;
        m->matrix_enable = 1;
        m->matrix_r_shift = tone->shift;
        m->matrix_coeff00 = m->matrix_coeff10 = m->matrix_coeff20 = (u32)tone->coef[0];
        m->matrix_coeff01 = m->matrix_coeff11 = m->matrix_coeff21 = (u32)tone->coef[1];
        m->matrix_coeff02 = m->matrix_coeff12 = m->matrix_coeff22 = (u32)tone->coef[2];
    }

    u32 *p0 = (u32 *)(void *)(s_mem + CMD_OFF), *p = p0;
    *p++ = 0x5du << 6; /* SETCL: VIC */
    p = push_method(p, NVB0B6_VIDEO_COMPOSITOR_SET_APPLICATION_ID, 1);
    p = push_method(p, NVB0B6_VIDEO_COMPOSITOR_SET_CONTROL_PARAMS, (u32)(sizeof(ConfigStruct) / 16) << 16);
    p = push_method(p, NVB0B6_VIDEO_COMPOSITOR_SET_CONFIG_STRUCT_OFFSET, (s_iova + CFG_OFF) >> 8);
    p = push_method(p, SET_FILTER_STRUCT_OFFSET, (s_iova + FILTER_OFF) >> 8);
    p = push_method(p, NVB0B6_VIDEO_COMPOSITOR_SET_OUTPUT_SURFACE_LUMA_OFFSET, (s_iova + STAGE_OFF) >> 8);
    p = push_method(p, NVB0B6_VIDEO_COMPOSITOR_SET_SURFACE0_SLOT0_LUMA_OFFSET, src->addr >> 8);
    p = push_method(p, NVB0B6_VIDEO_COMPOSITOR_EXECUTE, 1u << 8);
    *p++ = 2u << 28 | 0u << 16 | 1u; /* NONINCR INCR_SYNCPT, when the operation is done */
    *p++ = 1u << 8 | s_syncpt;
    armDCacheFlush(s_mem, STAGE_OFF);
    armDCacheFlush(s_mem + STAGE_OFF, (size_t)stride * h); /* no dirty line may land over the output */

    const nvioctl_cmdbuf cb = { s_map.handle, CMD_OFF, (u32)(p - p0) };
    const nvioctl_syncpt_incr inc = { s_syncpt, 1, ~0u, ~0u, ~0u };
    nvioctl_fence fence = { 0, 0 };
    const Result rc = nvioctlChannel_Submit(s_fd, &cb, 1, NULL, NULL, 0, &inc, 1, &fence, 1);
    if (R_FAILED(rc)) {
        s_fails++;
        snprintf(s_status, sizeof(s_status), "submit failed: %04u-%04u", 2000u + R_MODULE(rc), R_DESCRIPTION(rc));
        return -11;
    }
    /* libnx copies the fences in the order {id, value}; the driver fills in the threshold only */
    const u32 value = fence.value ? fence.value : fence.id;
    if (!wait_fence(value, 100000)) {
        s_fails = 3; /* it may still write the stage: no more jobs */
        snprintf(s_status, sizeof(s_status), "job not done after 100 ms (fence %u)", value);
        return -12;
    }
    armDCacheFlush(s_mem + STAGE_OFF, (size_t)stride * h); /* drops what the cache read ahead */
    s_fails = 0;
    return 0;
}

/* ---- The scene's buffer ------------------------------------------------------------------ */
/* A buffer stays mapped only between begin and end of a read: a mapping of ours would keep a
 * game's memory in use after the game has let it go. What is remembered is each buffer's id, size
 * and address; the address does not change, because the display's own mapping is the same one. */
#define IOVMM_HEAP 0x40000000u
#define MAX_KNOWN 8
#define MAX_CAND 40
/* HOME and the system's applets draw into vi's shared buffer: 7 pictures of 1280x720, made when
 * the console starts and never freed, so mapping it is always safe. It is among the first ids. */
#define VI_BYTES (7u * 1280u * 4u * 768u)
#define VI_LAST_ID 1024u
static Pin s_known[MAX_KNOWN]; /* handle != 0: mapped now */
static unsigned s_known_n = 0;
static u64 s_layout = 0;
/* The search walks over the buffers' ids. It begins one second after the frame's buffer was first missed,
 * and when it does not find it, again after 4 s, 8 s ... 64 s: HOME and a game can have the same layout,
 * and a game can make its buffers again. An id costs about 29 us and ids are never used twice, so there
 * are more of them the longer the console is on (150,000 after a day of games: over a second). So each
 * call does one step, and a game's buffers are only looked for above the ids from before its start. */
#define WALK_STEP 1500u
static u64 s_miss_since = 0, s_search_after = 0;
static u32 s_search_wait = 4000;
static struct { u32 id, size, score; } s_cand[MAX_CAND];
static unsigned s_cand_n = 0, s_walk_open = 0;
static u32 s_walk = 0;  /* the next id; 0: no walk */
static u32 s_floor = 0; /* the newest id at the last moment without a game; 0: not known */
#ifdef SAFIR_DEV
bool s_vi_only = false; /* "tap findvi": no buffer of a game is touched */
#else
enum { s_vi_only = 0 };
#endif

static bool holds(const Pin *p, u64 addr, u64 need) {
    return p->size && addr >= p->iova && addr - p->iova < p->size && addr - p->iova + need <= p->size;
}

static bool pin(Pin *p) {
    if (p->handle) return true;
    u32 h = 0, size = 0;
    if (R_FAILED(nvioctlNvmap_FromId(nvMapGetFd(), p->id, &h))) return false;
    nvioctl_command_buffer_map m = { h, 0 };
    if (R_FAILED(nvioctlNvmap_Param(nvMapGetFd(), h, NvMapParam_Size, &size)) || size != p->size ||
        R_FAILED(nvioctlChannel_MapCommandBuffer(s_fd, &m, 1, false))) {
        nvioctlNvmap_Free(nvMapGetFd(), h);
        return false;
    }
    p->handle = h;
    p->iova = m.iova;
    return true;
}

static void unpin(Pin *p) {
    if (!p->handle) return;
    const nvioctl_command_buffer_map m = { p->handle, p->iova };
    nvioctlChannel_UnmapCommandBuffer(s_fd, &m, 1, false);
    nvioctlNvmap_Free(nvMapGetFd(), p->handle);
    p->handle = 0;
}

static void unpin_all(void) {
    for (unsigned i = 0; i < s_known_n; ++i) unpin(&s_known[i]);
}

void screen_tap_end(void) {
    unpin_all();
    mutexUnlock(&s_mx);
}

static void forget(void) {
    unpin_all();
    s_known_n = 0;
    s_layout = 0;
    s_miss_since = s_search_after = 0;
    s_search_wait = 4000;
    s_walk = 0;
}

void screen_tap_forget(void) {
    mutexLock(&s_mx);
    forget();
    mutexUnlock(&s_mx);
}

/* nvmap ids count up in steps of 4 from the start of the console: a fresh one is the newest. */
static u32 newest_id(void) {
    u32 h = 0, id = 0;
    if (R_FAILED(nvioctlNvmap_Create(nvMapGetFd(), 0x1000, &h))) return 0;
    if (R_FAILED(nvioctlNvmap_GetId(nvMapGetFd(), h, &id))) id = 0;
    nvioctlNvmap_Free(nvMapGetFd(), h);
    return id;
}

void screen_tap_no_game(void) {
    if (!mutexTryLock(&s_mx)) return;
    if (s_open) s_floor = newest_id();
    mutexUnlock(&s_mx);
}

static u64 scene_bytes(const ScreenTapScene *sc) {
    u64 rows = (u64)(sc->y0 + sc->h);
    if (sc->blk != 0xff) {
        const u64 b = 8ull << sc->blk;
        rows = (rows + b - 1) / b * b;
    }
    return rows * sc->pitch;
}

static u64 ms_now(void) { return armTicksToNs(armGetSystemTick()) / 1000000ull; }

static void remember(const Pin *p) {
    for (unsigned i = 0; i < s_known_n; ++i)
        if (s_known[i].id == p->id && !s_known[i].handle) {
            s_known[i] = *p;
            return;
        }
    if (s_known_n == MAX_KNOWN) { /* the oldest goes; vi's buffer is found again when it is needed */
        unpin(&s_known[0]);
        memmove(&s_known[0], &s_known[1], sizeof(s_known) - sizeof(s_known[0]));
        s_known_n--;
    }
    s_known[s_known_n++] = *p;
}

/* One to four pictures, to the byte or rounded up to the 128 KB page: a swapchain. ASTLIBRA has its
 * three in one buffer, each 1920x1080 also when the console shows 1280x720 of it. */
static bool whole_pictures(u32 size, u64 need, u8 blk) {
    const u64 b = blk != 0xff ? 8ull << blk : 1, full = (1080 + b - 1) / b * b * 7680;
    for (unsigned k = 1; k <= 4; ++k)
        if (size - k * need < 0x20000 || size - k * full < 0x20000) return true; /* too small wraps round */
    return false;
}

/* One id of the walk: notes the buffer when it can hold the frame. Looks at sizes only. */
static void consider(const ScreenTapScene *sc, u32 id) {
    const u32 fd = nvMapGetFd();
    const u64 need = scene_bytes(sc);
    u32 h = 0, size = 0, heap = 0, align = 0;
    if (R_FAILED(nvioctlNvmap_FromId(fd, id, &h))) return;
    s_walk_open++;
    const bool ok = R_SUCCEEDED(nvioctlNvmap_Param(fd, h, NvMapParam_Size, &size)) && size >= need &&
                    R_SUCCEEDED(nvioctlNvmap_Param(fd, h, NvMapParam_Heap, &heap)) && heap == IOVMM_HEAP &&
                    R_SUCCEEDED(nvioctlNvmap_Param(fd, h, NvMapParam_Alignment, &align));
    nvioctlNvmap_Free(fd, h);
    if (!ok) return;
    if (size == VI_BYTES && id <= VI_LAST_ID) {
        Pin p = { 0, id, size, 0 };
        if (pin(&p)) {
            unpin(&p);
            remember(&p);
        }
        return;
    }
    if (s_vi_only) return;
    const u32 score = (align >= 0x20000 ? 0u : 2u) +
                      (whole_pictures(size, need, sc->blk) ? 0u : size < need * 2 ? 1u : size <= 0x4000000u ? 4u : 8u);
    unsigned i = s_cand_n < MAX_CAND ? s_cand_n++ : MAX_CAND;
    if (i == MAX_CAND && s_cand[MAX_CAND - 1].score <= score) return;
    if (i == MAX_CAND) i--;
    for (; i > 0 && s_cand[i - 1].score > score; --i) s_cand[i] = s_cand[i - 1];
    s_cand[i].id = id;
    s_cand[i].size = size;
    s_cand[i].score = score;
}

/* One step of the walk over the ids: from 1024 down (vi's buffer), then from the newest down to those
 * from before the game. True when it is through. */
static bool walk(const ScreenTapScene *sc) {
    const u32 floor = s_floor > VI_LAST_ID ? s_floor : VI_LAST_ID;
    if (!s_walk) {
        s_cand_n = s_walk_open = 0;
        s_walk = VI_LAST_ID;
    }
    for (unsigned step = 0; step < WALK_STEP; ++step) {
        const u32 id = s_walk;
        consider(sc, id);
        s_walk = id > 4 ? id - 4 : newest_id() & ~3u;
        if ((id > VI_LAST_ID || id <= 4) && (s_vi_only || s_walk <= floor)) {
            s_walk = 0;
            return true;
        }
    }
    return false;
}

/* The likely buffers are mapped, best first, until one holds the frame: whole pictures with a
 * swapchain's alignment (128 KB), textures of about that size, other buffers up to 64 MB, then larger
 * memory pools (BLUE REFLECTION has one of 1.45 GB, with its frames in it). */
static void search(const ScreenTapScene *sc) {
    const u64 need = scene_bytes(sc), t0 = ms_now();
    unsigned maps = 0;
    u32 swap_size = 0, hit_id = 0;
    for (unsigned i = 0; i < s_cand_n && !swap_size; ++i) {
        Pin p = { 0, s_cand[i].id, s_cand[i].size, 0 };
        maps++;
        if (!pin(&p)) continue;
        const bool hit = holds(&p, sc->addr, need);
        unpin(&p);
        if (hit) {
            swap_size = p.size;
            hit_id = p.id;
        }
        if (hit) remember(&p);
    }
    /* The swapchain's other frames have the same size and were made with it: the nearest ids. */
    for (int k = 0; k < 4 && swap_size; ++k) {
        unsigned best = MAX_CAND;
        u32 best_d = ~0u;
        for (unsigned i = 0; i < s_cand_n; ++i) {
            const u32 d = s_cand[i].id > hit_id ? s_cand[i].id - hit_id : hit_id - s_cand[i].id;
            if (s_cand[i].size == swap_size && d && d < best_d) {
                best = i;
                best_d = d;
            }
        }
        if (best == MAX_CAND) break;
        Pin p = { 0, s_cand[best].id, swap_size, 0 };
        s_cand[best].size = 0; /* taken */
        maps++;
        if (!pin(&p)) continue;
        unpin(&p);
        remember(&p);
    }
    snprintf(s_status, sizeof(s_status), "%dx%d frame %s: %u buffers seen, %u likely, %u mapped, %u ms", sc->w, sc->h,
             swap_size ? "found" : "NOT found", s_walk_open, s_cand_n, maps, (unsigned)(ms_now() - t0));
}

static Pin *known_for(const ScreenTapScene *sc) {
    for (unsigned i = 0; i < s_known_n; ++i)
        if (holds(&s_known[i], sc->addr, scene_bytes(sc))) return &s_known[i];
    return NULL;
}

static bool begin_locked(bool search_now) {
    ScreenTapScene sc;
    if (!s_open || s_fails >= 3 || !screen_tap_scene(&sc) || sc.covered) return false;
    Pin *p = known_for(&sc);
    if (!p) {
        /* A game that rebuilds its graphics frees and makes buffers: nothing is looked for until
         * the picture's layout has been the same for a second. */
        const u64 layout = (u64)sc.pitch << 32 | (u32)(sc.w << 16 | sc.h), now = ms_now();
        if (layout != s_layout) {
            s_layout = layout;
            s_miss_since = s_search_after = 0;
            s_search_wait = 4000;
            s_walk = 0;
        }
        if (!s_miss_since || now - s_miss_since > 10000) s_miss_since = now;
        if (!search_now || now - s_miss_since < 1000 || now < s_search_after) return false;
        const bool through = walk(&sc);
        p = known_for(&sc); /* vi's buffer */
        if (!p && !through) return false;
        if (!p) search(&sc);
        p = known_for(&sc);
        s_search_after = ms_now() + (p ? 4000 : s_search_wait);
        s_search_wait = p ? 4000 : s_search_wait < 64000 ? s_search_wait * 2 : s_search_wait;
        if (!screen_tap_scene(&sc) || sc.covered) return false;
        p = known_for(&sc);
        if (!p) return false;
    }
    const u32 iova = p->iova;
    if (pin(p) && p->iova == iova) return true;
    forget(); /* that id is another buffer now */
    return false;
}

bool screen_tap_begin(bool search_now) {
    mutexLock(&s_mx);
    if (begin_locked(search_now)) return true;
    unpin_all();
    mutexUnlock(&s_mx);
    return false;
}

static bool scene_surface(const ScreenTapScene *sc, Surface *src) {
    Pin *p = known_for(sc);
    if (!p) return false;
    const u32 iova = p->iova;
    if (!pin(p) || p->iova != iova) return false; /* another frame of the swapchain: mapped on its first use */
    src->addr = (u32)sc->addr;
    src->pitch = sc->pitch;
    src->rows = (u32)(scene_bytes(sc) / sc->pitch);
    src->vic_fmt = sc->fmt == COLOR_B8G8R8A8 ? VIC_FMT_A8R8G8B8 : VIC_FMT_A8B8G8R8;
    src->blk = sc->blk;
    return true;
}

/* n rows of w bytes at the stage: the picture's rectangle that starts at (x, y) of 1280x720 and has
 * `scale` screen pixels per byte. */
static int stage_rect(const ScreenTapScene *sc, const Surface *src, u32 x, u32 y, u32 w, u32 n, u32 stride, u32 scale) {
    const u32 sw = (u32)sc->w << 16, sh = (u32)sc->h << 16; /* 16.16; a frame is at most 1920x1080 */
    const u32 left = (u32)((u64)sw * x / 1280u), top = (u32)((u64)sh * y / 720u);
    u32 w16 = (u32)((u64)sw * scale / 1280u) * w, h16 = (u32)((u64)sh * scale / 720u) * n;
    if (left + w16 > sw) w16 = sw - left; /* an odd size at half resolution: the last pixel has half the source */
    if (top + h16 > sh) h16 = sh - top;
    const u32 row = sc->flip ? sh - top - h16 : top;
    return vic_job(src, ((u32)sc->x0 << 16) + left, ((u32)sc->y0 << 16) + row, w16, h16, w, n, stride, sc->flip,
                   &s_tone);
}

static int crop_scene(const ScreenTapScene *sc, const SafirJpegTarget *targets, size_t count) {
    Surface src;
    if (!scene_surface(sc, &src)) return -3;
    for (size_t k = 0; k < count; ++k) {
        const SafirRect r = targets[k].rect;
        const u32 sc2 = targets[k].scale == 2 ? 2 : 1;
        const u32 w = (r.w + sc2 - 1u) / sc2, h = (r.h + sc2 - 1u) / sc2;
        const u32 stride = (w + 255u) & ~255u, band = STAGE_BYTES / stride;
        for (u32 y = 0; y < h; y += band) {
            const u32 n = h - y < band ? h - y : band;
            const int rc = stage_rect(sc, &src, r.x, r.y + y * sc2, w, n, stride, sc2);
            if (rc) return rc;
            for (u32 j = 0; j < n; ++j)
                memcpy(targets[k].out + (size_t)(y + j) * w, s_mem + STAGE_OFF + (size_t)j * stride, w);
        }
    }
    return 0;
}

int screen_tap_thumb8(SafirRect rect, uint8_t *out, size_t out_cap, uint16_t *out_w, uint16_t *out_h) {
    if (!s_open || s_fails >= 3) return -1;
    const u32 bx0 = rect.x / 8u, by0 = rect.y / 8u;
    const u32 bx1 = (rect.x + rect.w + 7u) / 8u, by1 = (rect.y + rect.h + 7u) / 8u;
    if (bx1 > 160 || by1 > 90 || bx1 <= bx0 || by1 <= by0) return -5;
    const u32 tw = bx1 - bx0, th = by1 - by0;
    if ((size_t)tw * th > out_cap) return -6;
    ScreenTapScene sc;
    Surface src;
    if (!screen_tap_scene(&sc) || sc.covered) return -2;
    if (!scene_surface(&sc, &src)) return -3;
    /* Half size at the stage, then the mean of 4x4: the picture's own mean of 8x8 pixels. */
    const u32 stride = (tw * 4 + 255u) & ~255u, band = STAGE_BYTES / stride / 4;
    for (u32 y = 0; y < th; y += band) {
        const u32 n = th - y < band ? th - y : band;
        const int rc = stage_rect(&sc, &src, bx0 * 8, (by0 + y) * 8, tw * 4, n * 4, stride, 2);
        if (rc) return rc;
        for (u32 j = 0; j < n; ++j) {
            const u8 *p = s_mem + STAGE_OFF + (size_t)j * 4 * stride;
            for (u32 x = 0; x < tw; ++x) {
                u32 sum = 0;
                for (u32 k = 0; k < 4; ++k) {
                    const u8 *q = p + k * stride + x * 4;
                    sum += (u32)q[0] + q[1] + q[2] + q[3];
                }
                out[(size_t)(y + j) * tw + x] = (u8)((sum + 8) / 16);
            }
        }
    }
    *out_w = (uint16_t)tw;
    *out_h = (uint16_t)th;
    return 0;
}

int screen_tap_crop(const SafirJpegTarget *targets, size_t count) {
    if (!s_open || s_fails >= 3) return -1;
    ScreenTapScene sc, now;
    int rc = -2;
    /* When the display turns to the next frame during the read, the game may already draw over the
     * one that was read: it is read again, a few times at most. */
    for (int t = 0; t < 3; ++t) {
        if (!screen_tap_scene(&sc) || sc.covered) return -2;
        rc = crop_scene(&sc, targets, count);
        if (rc || (screen_tap_scene(&now) && now.addr == sc.addr)) break;
    }
    return rc;
}

int screen_tap_strip(uint32_t w, uint32_t h, uint32_t y, uint8_t *out, uint32_t stride) {
    const u32 n = h - y < 8 ? h - y : 8;
    if (!w || y >= h || stride < w * 4 || (stride & 255u) || stride * 8 > STAGE_BYTES) return -6;
    if (!screen_tap_begin(false)) return -4;
    int rc = -2;
    for (int t = 0; t < 3; ++t) { /* as screen_tap_crop() */
        ScreenTapScene sc, now;
        Surface src;
        rc = !screen_tap_scene(&sc) || sc.covered ? -2 : !scene_surface(&sc, &src) ? -3 : 0;
        if (rc) break;
        const u32 sh = (u32)sc.h << 16, top = (u32)((u64)sh * y / h), h16 = (u32)((u64)sh * n / h);
        rc = vic_job(&src, (u32)sc.x0 << 16, ((u32)sc.y0 << 16) + (sc.flip ? sh - top - h16 : top), (u32)sc.w << 16, h16, w, n,
                     stride, sc.flip, &kColour);
        if (rc || (screen_tap_scene(&now) && now.addr == sc.addr)) break;
    }
    if (rc == 0) memcpy(out, s_mem + STAGE_OFF, (size_t)stride * n);
    screen_tap_end();
    return rc;
}

#ifdef SAFIR_DEV
void screen_tap_probe(void (*log)(const char *line)) {
    char b[240];
    const bool ok = map_registers();
    u32 as[3];
    const bool same = same_address_space(as);
    snprintf(b, sizeof(b), "tap: registers %s (car %p, heads %p %p); address spaces VIC %08x, display %08x %08x: %s",
             ok ? "mapped" : "NOT mapped", (void *)s_car, (void *)s_dc[0], (void *)s_dc[1], as[0], as[1], as[2],
             same ? "shared" : "NOT shared");
    log(b);
    u64 va = 0, got = 0;
    const Result qrc = loader_allows() ? svcQueryMemoryMapping(&va, &got, CAR_PA, 0x1000) : 0xffff;
    snprintf(b, sizeof(b), "tap: hos %08x, loader allows %d, query car: rc %x va %llx size %llx", hosversionGet(),
             loader_allows(), qrc, (unsigned long long)va, (unsigned long long)got);
    log(b);
    for (int h = 0; ok && h < 2; ++h) {
        if (!head_runs(h)) {
            snprintf(b, sizeof(b), "tap: head %d off", h);
            log(b);
            continue;
        }
        const volatile u32 *r = s_dc[h];
        const u32 act = r[DC_DISP_DISP_ACTIVE];
        snprintf(b, sizeof(b), "tap: head %d on, %ux%u", h, act & 0x1fff, (act >> 16) & 0x1fff);
        log(b);
        for (int i = 0; i < 3; ++i) {
            const u32 pre = r[WIN(i, DC_WIN_PRESCALED_SIZE)], ext = r[WIN(i, DC_WIN_SIZE)];
            snprintf(b, sizeof(b), "tap:   window %d opt %08x fmt %u src %ux%u dst %ux%u stride %u kind %x cde %x depth %u "
                     "addr %x:%08x (%08x) off %u,%u", i, r[WIN(i, DC_WIN_WIN_OPTIONS)], r[WIN(i, DC_WIN_COLOR_DEPTH)],
                     pre & 0x7fff, (pre >> 16) & 0x1fff, ext & 0x1fff, (ext >> 16) & 0x1fff,
                     r[WIN(i, DC_WIN_LINE_STRIDE)], r[WINBUF(i, DC_WINBUF_SURFACE_KIND)],
                     r[WINBUF(i, DC_WINBUF_CDE_CONTROL)], r[WIN(i, DC_WIN_LAYER_CONTROL)] & 0xff,
                     r[WINBUF(i, DC_WINBUF_START_ADDR_HI)], r[WINBUF(i, DC_WINBUF_START_ADDR)],
                     r[WINBUF(i, 0x801)], r[WINBUF(i, DC_WINBUF_ADDR_H_OFFSET)], r[WINBUF(i, DC_WINBUF_ADDR_V_OFFSET)]);
            log(b);
        }
    }
    ScreenTapScene sc;
    if (screen_tap_scene(&sc))
        snprintf(b, sizeof(b), "tap: scene %dx%d at %d,%d, pitch %u, fmt %u, blk %u, addr %llx%s%s", sc.w, sc.h, sc.x0, sc.y0,
                 sc.pitch, sc.fmt, sc.blk, (unsigned long long)sc.addr, sc.flip ? ", upside down" : "",
                 sc.covered ? ", covered" : "");
    else
        snprintf(b, sizeof(b), "tap: no scene");
    log(b);
    snprintf(b, sizeof(b), "tap: channel: %s", s_status);
    log(b);
}

/* Sizes of the large buffers, by id. Nothing is mapped. */
/* The buffers that are remembered, and the frames the display shows in half a second. */
void screen_tap_known(void (*log)(const char *line)) {
    char b[160];
    struct { u64 addr; unsigned n; } seen[12];
    unsigned k = 0;
    mutexLock(&s_mx);
    for (unsigned i = 0; i < s_known_n; ++i) {
        snprintf(b, sizeof(b), "tap known: id %u, %u B, at %08x", s_known[i].id, s_known[i].size, s_known[i].iova);
        log(b);
    }
    for (int t = 0; t < 60; ++t) {
        ScreenTapScene sc;
        const u64 a = screen_tap_scene(&sc) ? sc.covered ? 1 : sc.addr : 2;
        unsigned i = 0;
        while (i < k && seen[i].addr != a) i++;
        if (i == k && k < 12) { seen[k].addr = a; seen[k++].n = 0; }
        if (i < 12) seen[i].n++;
        svcSleepThread(8000000);
    }
    mutexUnlock(&s_mx);
    for (unsigned i = 0; i < k; ++i) {
        snprintf(b, sizeof(b), "tap frames: %08x, %u of 60 looks%s", (u32)seen[i].addr, seen[i].n,
                 seen[i].addr == 2 ? " (no picture)" : seen[i].addr == 1 ? " (covered)" : "");
        log(b);
    }
}

void screen_tap_list(void (*log)(const char *line)) {
    if (!s_open) return;
    char b[240];
    const u32 fd = nvMapGetFd(), top = newest_id();
    unsigned open = 0;
    const u64 t0 = armGetSystemTick();
    for (u32 id = top & ~3u; id >= 4; id -= 4) { /* the newest first, as search() does */
        u32 h = 0, v[4] = { 0 };
        if (R_FAILED(nvioctlNvmap_FromId(fd, id, &h))) continue;
        open++;
        nvioctlNvmap_Param(fd, h, NvMapParam_Size, &v[0]);
        nvioctlNvmap_Param(fd, h, NvMapParam_Alignment, &v[1]);
        nvioctlNvmap_Param(fd, h, NvMapParam_Heap, &v[2]);
        nvioctlNvmap_Param(fd, h, NvMapParam_Kind, &v[3]);
        nvioctlNvmap_Free(fd, h);
        if (v[0] < 0x300000) continue;
        Pin p = { 0, id, v[0], 0 };
        const bool in = v[2] == IOVMM_HEAP && pin(&p);
        unpin(&p);
        snprintf(b, sizeof(b), "tap ids: %u: %u B (%.2f pictures) align %x heap %x kind %x at %x%s", id, v[0],
                 v[0] / 3932160.0, v[1], v[2], v[3], p.iova, in ? "" : " (not mapped)");
        log(b);
    }
    snprintf(b, sizeof(b), "tap ids: newest %u, %u open, %u ms", top, open, (unsigned)(armTicksToNs(armGetSystemTick() - t0) / 1000000u));
    log(b);
}

/* Colour bars in the upper half of the stage, read back through a job into the lower half. */
void screen_tap_selftest(void (*log)(const char *line)) {
    char b[240];
    if (!s_open) { log("tap self: not open"); return; }
    static const u8 rgb[8][3] = { { 255, 255, 255 }, { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 },
                                  { 128, 128, 128 }, { 0, 0, 0 }, { 200, 100, 50 }, { 16, 235, 64 } };
    const u32 half = STAGE_BYTES / 2;
    u8 *in = s_mem + STAGE_OFF + half;
    for (u32 y = 0; y < 32; ++y)
        for (u32 x = 0; x < 64; ++x) {
            u8 *p = in + y * 256 + x * 4;
            const u8 *c = rgb[x / 8];
            p[0] = c[0]; p[1] = c[1]; p[2] = c[2]; p[3] = 255;
        }
    armDCacheFlush(in, half);
    const Surface src = { s_iova + STAGE_OFF + half, 256, 32, VIC_FMT_A8B8G8R8, 0xff };
    static const Tone tones[] = {
        { VIC_FMT_L8, { 0, 0, 0 }, 0, false },          { VIC_FMT_R8, { 0, 0, 0 }, 0, false },
        { VIC_FMT_L8, { 306, 601, 117 }, 10, true },    { VIC_FMT_R8, { 306, 601, 117 }, 10, true },
        { VIC_FMT_L8, { 306, 601, 117 }, 2, true },     { VIC_FMT_R8, { 306, 601, 117 }, 2, true },
        { VIC_FMT_R8, { 78381, 153616, 29884 }, 10, true }, { VIC_FMT_L8, { 78381, 153616, 29884 }, 10, true },
    };
    const Tone keep = s_tone;
    for (unsigned t = 0; t < sizeof(tones) / sizeof(tones[0]); ++t) {
        s_tone = tones[t];
        const u64 t0 = armGetSystemTick();
        const int rc = vic_job(&src, 0, 0, 64u << 16, 32u << 16, 32, 16, 256, false, &s_tone);
        const u32 us = (u32)(armTicksToNs(armGetSystemTick() - t0) / 1000u);
        const u8 *o = s_mem + STAGE_OFF + 8 * 256;
        snprintf(b, sizeof(b), "tap self: fmt %u matrix %d shift %u coef %d: rc %d, %u us, W%u R%u G%u B%u g%u k%u a%u b%u  %s",
                 s_tone.out_fmt, s_tone.matrix, s_tone.shift, (int)s_tone.coef[0], rc, us, o[2], o[6], o[10], o[14], o[18],
                 o[22], o[26], o[30], rc ? s_status : "");
        log(b);
        if (rc) break;
    }
    s_tone = keep;
}
#endif
