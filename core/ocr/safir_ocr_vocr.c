#include "safir_fit.h"
#include "safir_ocr.h"
#include "safir_crop.h"
#include "safir_ledger.h"
#include "safir_text.h"
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <stdint.h>
#include "vocr.h"
#include "vocr_lines.h"
#include "vocr_textspot6.h"
#include "safir_ocr_selftest.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

/* ========================================================================= */
/* INT8 Dot Product / GEMM Inner Loop                                       */
/* ========================================================================= */

int32_t safir_dot_product_int8(const int8_t *a, const int8_t *b, int len, int32_t bias) {
#if defined(__aarch64__)
    int32x4_t acc32 = vdupq_n_s32(0);
    int i = 0;
    for (; i <= len - 16; i += 16) {
        int8x16_t va = vld1q_s8(a + i);
        int8x16_t vb = vld1q_s8(b + i);

        /* vmlal_s8 multiplies int8x8 vectors into int16x8 */
        int16x8_t acc16_low = vdupq_n_s16(0);
        acc16_low = vmlal_s8(acc16_low, vget_low_s8(va), vget_low_s8(vb));

        int16x8_t acc16_high = vdupq_n_s16(0);
        acc16_high = vmlal_s8(acc16_high, vget_high_s8(va), vget_high_s8(vb));

        /* vpadalq_s16 pairwise adds and accumulates int16x8 into int32x4 */
        acc32 = vpadalq_s16(acc32, acc16_low);
        acc32 = vpadalq_s16(acc32, acc16_high);
    }
    int32_t sum = vaddvq_s32(acc32) + bias;
    for (; i < len; ++i) {
        sum += (int32_t)a[i] * (int32_t)b[i];
    }
    return sum;
#else
    /* 4-way unrolled cache-friendly vector dot-product on Host */
    int32_t sum0 = bias;
    int32_t sum1 = 0;
    int32_t sum2 = 0;
    int32_t sum3 = 0;
    int i = 0;
    for (; i <= len - 4; i += 4) {
        sum0 += (int32_t)a[i + 0] * (int32_t)b[i + 0];
        sum1 += (int32_t)a[i + 1] * (int32_t)b[i + 1];
        sum2 += (int32_t)a[i + 2] * (int32_t)b[i + 2];
        sum3 += (int32_t)a[i + 3] * (int32_t)b[i + 3];
    }
    int32_t sum = (sum0 + sum1) + (sum2 + sum3);
    for (; i < len; ++i) {
        sum += (int32_t)a[i] * (int32_t)b[i];
    }
    return sum;
#endif
}

/* ========================================================================= */
/* Line Spotter: textspot8 horizontal line segmenter                         */
/* ========================================================================= */

#define MAX_SPOTTED_LINES 8

static uint16_t textspot8_spot_lines(const uint8_t *gray,
                                     uint16_t w,
                                     uint16_t h,
                                     SafirRect *out_lines,
                                     uint16_t max_lines) {
    if (!gray || w == 0 || h == 0 || !out_lines || max_lines == 0) {
        return 0;
    }

    /* Compute horizontal projection profile: count dark ink pixels (< 128) per row */
    uint16_t spotted = 0;
    bool in_line = false;
    uint16_t start_y = 0;
    uint16_t gap_count = 0;
    const uint16_t ink_threshold = (w > 200) ? (w / 40) : 5; /* At least ~2.5% ink */

    for (uint16_t y = 0; y < h; ++y) {
        const uint8_t *row = gray + (uint32_t)y * (uint32_t)w;
        uint16_t ink = 0;
        for (uint16_t x = 0; x < w; ++x) {
            if (row[x] < 128) {
                ink++;
            }
        }

        bool has_ink = (ink >= ink_threshold);

        if (has_ink) {
            if (!in_line) {
                in_line = true;
                start_y = y;
            }
            gap_count = 0;
        } else {
            if (in_line) {
                gap_count++;
                /* Bridge small intra-line gaps (accents, punctuation) */
                if (gap_count > 4 || y == h - 1) {
                    uint16_t line_h = (uint16_t)(y - gap_count - start_y + 1);
                    if (line_h >= 8 && spotted < max_lines) {
                        /* Find horizontal bounds of this text band */
                        uint16_t min_x = w;
                        uint16_t max_x = 0;
                        for (uint16_t ly = start_y; ly <= y - gap_count; ++ly) {
                            const uint8_t *lrow = gray + (uint32_t)ly * (uint32_t)w;
                            for (uint16_t lx = 0; lx < w; ++lx) {
                                if (lrow[lx] < 128) {
                                    if (lx < min_x) min_x = lx;
                                    if (lx > max_x) max_x = lx;
                                }
                            }
                        }

                        if (max_x > min_x) {
                            /* Add padding */
                            uint16_t pad_x = 2;
                            uint16_t lx = (min_x > pad_x) ? (uint16_t)(min_x - pad_x) : 0;
                            uint16_t lw = (uint16_t)(max_x - lx + pad_x + 1);
                            if ((uint32_t)lx + lw > w) {
                                lw = (uint16_t)(w - lx);
                            }

                            out_lines[spotted].x = lx;
                            out_lines[spotted].y = start_y;
                            out_lines[spotted].w = lw;
                            out_lines[spotted].h = line_h;
                            spotted++;
                        }
                    }
                    in_line = false;
                    gap_count = 0;
                }
            }
        }
    }

    /* Fallback: if no line found but crop is non-empty, use full crop */
    if (spotted == 0 && w >= 10 && h >= 10) {
        out_lines[0].x = 0;
        out_lines[0].y = 0;
        out_lines[0].w = w;
        out_lines[0].h = h;
        spotted = 1;
    }

    return spotted;
}

/* ========================================================================= */
/* VOCR6 INT8 Model and Engine Context                                      */
/* ========================================================================= */

/* The PLACEHOLDER engine (used only for synthetic test vocabularies) keeps its
 * tiny vocabulary here. The real engine reads the vocabulary from the blob. */
#define VOCR_MAX_VOCAB 64
#define VOCR_MAX_TIME_FRAMES 128
#define VOCR_FEATURE_DIM 16

typedef struct SafirVocrModel {
    uint16_t vocab_size;
    uint32_t codepoints[VOCR_MAX_VOCAB];
    int8_t conv_weights[VOCR_FEATURE_DIM * VOCR_FEATURE_DIM];
    int32_t conv_bias[VOCR_FEATURE_DIM];
    int8_t fc_weights[VOCR_FEATURE_DIM * VOCR_FEATURE_DIM];
    int32_t fc_bias[VOCR_FEATURE_DIM];
    const uint8_t *raw_blob;
    size_t raw_blob_size;
    bool initialized;
} SafirVocrModel;

typedef struct SafirDhashCache {
    uint64_t last_dhash;
    SafirOcrResult cached_result;
    bool valid;
} SafirDhashCache;

typedef struct SafirVocrContext {
    SafirOcrConfig config;
    SafirVocrModel model;   /* placeholder engine state */
    SafirDhashCache *cache; /* only with config.use_dhash_cache (the Switch overlay scans without it) */
    bool real;              /* true: run the VOCR6.2 network from libs/vocr */
    int selftest;           /* -1 not run, 0 failed, 1 passed */
    vocr_model vm;          /* parsed blob; points into POOL_OCR_WEIGHTS */
    /* The blob's memory can be lent out (safir_ocr_vocr_lend_weights) as scratch for the
     * 512 KB screenshot and re-read from the file afterwards. */
    void *blob;
    size_t blob_bytes;
    char blob_path[128];
    bool lent;
    /* Streamed output head (safir_ocr_vocr_set_stream_head): blob holds the model without the head's
     * arrays, which are read from blob_path in chunks once per batch of lines (half the model's RAM). */
    bool split;
    uint32_t hole_off, hole_len, total;
    uint8_t *chunk;            /* one chunk of head rows: int8 weights, scales, biases */
    uint8_t *chunk2;           /* a second one, or NULL: read while the first is computed */
    size_t chunk_cap;          /* cut model: bytes of each */
    float *cut_x;              /* cut model: queue_frames x the widest layer, floats */
    unsigned chunk_blocks;     /* 8-row blocks per chunk */
    uint8_t *queue;            /* head input and head results for a batch of lines */
    unsigned queue_frames;
    /* Cut model (vocr_load_cut): only the front of the network is in memory, the layers from vm.cut on
     * are streamed as the head is (cut_pass). Their working memory lies over the front's weights. */
    bool cut, front_gone;      /* front_gone: the weights must be read again before the next line */
    vocr_model front;          /* vm up to the cut; what the lines run through */
    size_t lend_bytes;         /* blob .. end of queue: what safir_ocr_vocr_lend_weights lends */
    uint8_t *ext;              /* caller's model memory (safir_ocr_vocr_set_model_memory), or NULL */
    size_t ext_cap, ext_used;
    struct LineBatch *batch;   /* lines waiting for the head (during a scan) */
} SafirVocrContext;

/* Arithmetic and tiling for the real engine: int8 weights with exact int32 sums,
 * one CTC frame per tile and per head batch. Smallest arena (53,856 B for
 * VOCR6.2_S_w8) at practically the same speed as the default tiling. */
static void real_engine_opts(vocr_opts *o) {
    memset(o, 0, sizeof(*o));
    o->mode = VOCR_MODE_W8I;
    o->tile_frames = 1;
    o->head_frames = 1;
}

/* Line finder used by the real engine. TEXTBOX keeps GRAD's rows and repairs textbox
 * topology; unlike GRAD it isolates dialogue lines on a full 1280x720 frame instead of
 * merging the background art into one block. */
static int s_line_finder = VOCR_LINES_TEXTBOX;

/* ---- textspot8 line spotter (libs/vocr/vocr_textspot6.c) ---------------- */
/* vita-vn-ocr's learned dialogue-line spotter (52 KB int8, docs/textspot8.md upstream), used in place of the
 * classic finder wherever lines are found; the classic finder stays as the fallback (no spotter loaded, no
 * memory for its arena, an error, or no horizontal line found). Its boxes come padded as the recognizer's
 * training crops are, like the classic finder's. The blob lives in POOL_OCR_WEIGHTS, so creating a backend
 * (which follows every pool reset) forgets it. */
static bool s_scan_debug = false; /* host diagnostics (safir_scan_set_debug) */
static vocr_textspot6 s_spot;
static bool s_spot_ok = false;
static bool s_spot_enabled = true;
static unsigned s_spot_runs = 0, s_spot_fallbacks = 0;

void safir_ocr_vocr_set_spotter_enabled(bool on) { s_spot_enabled = on; }
bool safir_ocr_vocr_spotter_loaded(void) { return s_spot_ok; }
void safir_ocr_vocr_spotter_stats(unsigned *runs, unsigned *fallbacks) {
    if (runs) *runs = s_spot_runs;
    if (fallbacks) *fallbacks = s_spot_fallbacks;
}

bool safir_ocr_vocr_load_spotter(const char *path) {
    s_spot_ok = false;
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return false;
    long n = -1;
    if (fseek(f, 0, SEEK_END) == 0) n = ftell(f);
    if (n <= 0 || n > 256 * 1024 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }
    void *blob = safir_alloc(POOL_OCR_WEIGHTS, (size_t)n);
    bool ok = blob && fread(blob, 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    ok = ok && vocr_textspot6_load(&s_spot, blob, (size_t)n) == VOCR_LINES_OK;
    s_spot_ok = ok;
    return ok;
}

/* Lines of li, top to bottom. scale_flag: VOCR_TEXTSPOT6_SCALE1 for an image at half the screen's resolution,
 * VOCR_TEXTSPOT6_SCALE2 for one at full resolution (the spotter then sees text at the scale it was trained on:
 * a console frame halved). The arena comes from POOL_OCR_SCRATCH and is released before returning. */
static int find_lines(const VocrLinesImage *li, unsigned scale_flag, VocrLineSet *out) {
    static VocrTextspot6Set ts; /* 1.7 KB: off the overlay's small stack */
    memset(out, 0, sizeof(*out));
    const size_t mark = safir_pool_used(POOL_OCR_SCRATCH);
    if (s_spot_ok && s_spot_enabled) {
        const size_t need = vocr_textspot6_arena_bytes_flags(&s_spot, li->width, li->height, scale_flag);
        void *ar = need ? safir_alloc(POOL_OCR_SCRATCH, need) : NULL;
        if (s_scan_debug)
            fprintf(stderr, "  spotter %ux%u scale%u: arena %zu B, scratch free %zu B%s\n", li->width, li->height,
                    scale_flag == VOCR_TEXTSPOT6_SCALE2 ? 2u : 1u, need,
                    safir_pool_capacity(POOL_OCR_SCRATCH) - mark, ar ? "" : " (no room: classic finder)");
        if (ar) {
            int rc = vocr_textspot6_find(&s_spot, li, scale_flag, ar, need, &ts);
            safir_pool_rewind(POOL_OCR_SCRATCH, mark);
            if (s_scan_debug) fprintf(stderr, "  spotter rc=%d boxes=%u\n", rc, ts.count);
            if (rc == VOCR_LINES_OK) {
                for (unsigned i = 0; i < ts.count && out->count < VOCR_LINES_MAX; ++i) {
                    const VocrTextspot6Box *b = &ts.boxes[i];
                    if (b->vertical) continue; /* vertical columns: the recognizer reads lines only */
                    VocrLine *L = &out->lines[out->count++];
                    L->x = b->x;
                    L->y = b->y;
                    L->w = b->w;
                    L->h = b->h;
                    L->dark = b->dark;
                }
                out->truncated = ts.truncated;
                for (unsigned i = 1; i < out->count; ++i) /* top to bottom, as the classic finder returns them */
                    for (unsigned j = i; j > 0 && out->lines[j].y < out->lines[j - 1].y; --j) {
                        VocrLine t = out->lines[j];
                        out->lines[j] = out->lines[j - 1];
                        out->lines[j - 1] = t;
                    }
                if (out->count > 0) {
                    s_spot_runs++;
                    return VOCR_LINES_OK;
                }
            }
        }
        s_spot_fallbacks++;
        memset(out, 0, sizeof(*out));
    }
    const size_t need = vocr_lines_arena_bytes(li->width, li->height);
    void *ar = safir_alloc(POOL_OCR_SCRATCH, need);
    if (!ar) return VOCR_LINES_E_ARG;
    int rc = vocr_find_lines(li, s_line_finder, ar, need, out);
    safir_pool_rewind(POOL_OCR_SCRATCH, mark);
    return rc;
}

void safir_ocr_vocr_set_line_finder(int finder) {
    s_line_finder = finder;
}

/* Upper bound on CTC frames of any line (max_width / stride, plus padding). */
#define REAL_MAX_FRAMES 160

static uint32_t decode_utf8_char(const uint8_t *s, size_t len) {
    if (!s || len == 0) return 0;
    if ((s[0] & 0x80) == 0) return s[0];
    if ((s[0] & 0xE0) == 0xC0 && len >= 2) {
        return (((uint32_t)s[0] & 0x1F) << 6) | ((uint32_t)s[1] & 0x3F);
    }
    if ((s[0] & 0xF0) == 0xE0 && len >= 3) {
        return (((uint32_t)s[0] & 0x0F) << 12) | (((uint32_t)s[1] & 0x3F) << 6) | ((uint32_t)s[2] & 0x3F);
    }
    if ((s[0] & 0xF8) == 0xF0 && len >= 4) {
        return (((uint32_t)s[0] & 0x07) << 18) | (((uint32_t)s[1] & 0x3F) << 12) | (((uint32_t)s[2] & 0x3F) << 6) | ((uint32_t)s[3] & 0x3F);
    }
    return 0;
}

static char s_ocr_last_error[160] = "no load attempted";
#define OCR_ERR(...) snprintf(s_ocr_last_error, sizeof(s_ocr_last_error), __VA_ARGS__)

/* State of the most recently loaded backend, for the Switch UI. */
static bool s_last_load_real = false;
static int s_last_selftest = -1;

const char *safir_ocr_vocr_last_error(void) {
    return s_ocr_last_error;
}

bool safir_ocr_vocr_is_placeholder(void) {
    return !s_last_load_real;
}

int safir_ocr_vocr_selftest_result(void) {
    return s_last_selftest;
}

static bool real_recognize_line(SafirVocrContext *ctx, vocr_ctx *vc, const uint8_t *pixels,
                                unsigned w, unsigned h, size_t stride, int dark,
                                char *text, size_t text_cap, uint16_t *best, unsigned *frames,
                                unsigned *resized_w, float *conf);

/* ---- Streamed output head ------------------------------------------------ */
/* The head (5,631 classes x 96 int8 + scales + biases: 572 KB of the 1.16 MB Normal model) only runs once
 * the body has produced every frame, so it is read from the file in STREAM_CHUNK_BYTES pieces for each
 * batch of lines instead of living in RAM. vocr_head_block gives the same bits as the in-memory head. */
#define STREAM_CHUNK_BYTES (48u * 1024u)           /* int8 head rows per read */
#define STREAM_QUEUE_FRAMES (2u * REAL_MAX_FRAMES) /* frames of head input per batch (>= one line) */
#define STREAM_QUEUE_MAX (4u * REAL_MAX_FRAMES)    /* with room to spare: a full page in one head pass */
#define STREAM_TOPK 4u
/* A cut model's layers after the front (the Large model: 5 x 576). */
#define CUT_MAX_KW 5u
#define CUT_MAX_COUT 576u
#define CUT_MIN_CHUNK (14u * 1024u) /* at least the Large model's depthwise weights */
#define VOCR_T_DW 2u
static bool s_stream_head = true;
static unsigned char s_hdr[4096]; /* header and op table of a model file */

void safir_ocr_vocr_set_stream_head(bool on) { s_stream_head = on; }

/* Model memory outside POOL_OCR_WEIGHTS (the Switch lends the popup's framebuffers during a scan). */
static uint8_t *s_ext_mem = NULL;
static size_t s_ext_cap = 0;
void safir_ocr_vocr_set_model_memory(void *mem, size_t bytes) {
    s_ext_mem = (uint8_t *)mem;
    s_ext_cap = mem ? bytes : 0;
}

/* The blob, chunk and queue: from the caller's memory when set, else POOL_OCR_WEIGHTS (16-byte aligned). */
static void *model_alloc(SafirVocrContext *ctx, size_t n) {
    if (!ctx->ext) return safir_alloc(POOL_OCR_WEIGHTS, n);
    size_t at = (ctx->ext_used + 15u) & ~(size_t)15u;
    if (at > ctx->ext_cap || n > ctx->ext_cap - at) return NULL;
    ctx->ext_used = at + n;
    return ctx->ext + at;
}

typedef struct QueueView {
    int16_t *q16;
    float *s16, *bestv, *tl;
    uint16_t *besti, *tc;
} QueueView;

static size_t a16(size_t n) { return (n + 15u) & ~(size_t)15u; }

static size_t queue_bytes(unsigned K, unsigned frames) {
    return a16((size_t)frames * K * 2u) + 2u * a16((size_t)frames * 4u) + a16((size_t)frames * 2u) +
           a16((size_t)frames * STREAM_TOPK * 4u) + a16((size_t)frames * STREAM_TOPK * 2u);
}

/* The model whose vocr_run fills the queue: all layers but the head, or the front of a cut model. */
static const vocr_model *body_model(const SafirVocrContext *ctx) { return ctx->cut ? &ctx->front : &ctx->vm; }

static QueueView queue_view(const SafirVocrContext *ctx) {
    const vocr_model *b = body_model(ctx);
    const unsigned K = b->op[b->n_ops - 1].k, F = ctx->queue_frames;
    uint8_t *p = ctx->queue;
    QueueView v;
    v.q16 = (int16_t *)(void *)p;
    p += a16((size_t)F * K * 2u);
    v.s16 = (float *)(void *)p;
    p += a16((size_t)F * 4u);
    if (ctx->cut) p = (uint8_t *)ctx->blob; /* the results lie over the front's weights */
    v.bestv = (float *)(void *)p;
    p += a16((size_t)F * 4u);
    v.besti = (uint16_t *)(void *)p;
    p += a16((size_t)F * 2u);
    v.tl = (float *)(void *)p;
    p += a16((size_t)F * STREAM_TOPK * 4u);
    v.tc = (uint16_t *)(void *)p;
    return v;
}

static size_t chunk_bytes(unsigned K, unsigned blocks) {
    return a16((size_t)blocks * K * 8u) + 2u * (size_t)blocks * 32u;
}

static uint32_t hdr32(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The head's input width K from a model header in s_hdr (vocr_head_span checked the op table fits). */
static unsigned hdr_head_k(void) {
    const unsigned char *r = s_hdr + hdr32(s_hdr + 28) + 64u * ((unsigned)(s_hdr[22] | s_hdr[23] << 8) - 1u);
    return (unsigned)r[32] | (unsigned)r[33] << 8;
}

static unsigned chunk_blocks_for(unsigned K) {
    unsigned blocks = K ? STREAM_CHUNK_BYTES / (K * 8u) : 0;
    return blocks ? blocks : 1u;
}

/* Reads the model without its head: [0, hole_off) then [hole_off + hole_len, total). */
static bool read_split(FILE *f, uint8_t *buf, uint32_t hole_off, uint32_t hole_len, uint32_t total) {
    const size_t tail = (size_t)total - hole_off - hole_len;
    if (fseek(f, 0, SEEK_SET) != 0 || fread(buf, 1, hole_off, f) != hole_off) return false;
    if (fseek(f, (long)(hole_off + hole_len), SEEK_SET) != 0) return false;
    return fread(buf + hole_off, 1, tail, f) == tail;
}

/* A cut model in `cap` bytes: [front's weights | rest of the blob (vocabulary)] [queue]. During cut_pass
 * the front's part holds the head's results, x and two chunks instead. False: it does not fit, or the
 * model has no layers to stream. s_hdr holds the file's first hn bytes. */
typedef struct CutPlan {
    unsigned cut, frames, wide; /* wide: the widest streamed layer */
    uint32_t off, len, total;
    size_t body, queue, x_at, chunk; /* bytes; x_at and the chunks after it are offsets into the front */
} CutPlan;

static size_t cut_results(unsigned F) {
    return 16u + a16((size_t)F * 4u) + a16((size_t)F * 2u) + a16((size_t)F * STREAM_TOPK * 4u) + a16((size_t)F * STREAM_TOPK * 2u);
}

static bool cut_plan(size_t hn, long fsize, size_t cap, CutPlan *p) {
    memset(p, 0, sizeof(*p));
    if (vocr_cut_span(s_hdr, hn, &p->cut, &p->off, &p->len, &p->total) != VOCR_OK || p->total > (uint32_t)fsize) return false;
    const unsigned char *ops = s_hdr + hdr32(s_hdr + 28);
    const unsigned n_ops = (unsigned)(s_hdr[22] | s_hdr[23] << 8);
    const unsigned K = (unsigned)(ops[64u * p->cut + 32] | ops[64u * p->cut + 33] << 8);
    for (unsigned i = p->cut; i + 1u < n_ops; ++i) {
        const unsigned char *o = ops + 64u * i;
        const unsigned N = (unsigned)(o[10] | o[11] << 8);
        if (N > CUT_MAX_COUT || o[3] > CUT_MAX_KW) return false;
        if (N > p->wide) p->wide = N;
    }
    p->body = a16((size_t)p->total - p->len);
    for (unsigned F = STREAM_QUEUE_MAX; F >= REAL_MAX_FRAMES; F -= 16u) {
        p->queue = a16((size_t)F * K * 2u) + a16((size_t)F * 4u);
        p->x_at = cut_results(F);
        const size_t x_end = p->x_at + a16((size_t)F * p->wide * 4u);
        if (p->body + p->queue + 16u > cap || x_end + 2u * CUT_MIN_CHUNK > p->off) continue;
        p->frames = F;
        p->chunk = ((p->off - x_end) / 2u) & ~(size_t)15u;
        return true;
    }
    return false;
}

/* Bytes the model at path needs at least, when its last layers are streamed as well; 0: no such model. */
size_t safir_ocr_vocr_cut_bytes(const char *path) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return 0;
    const size_t n = fread(s_hdr, 1, sizeof(s_hdr), f);
    long fsize = -1;
    if (fseek(f, 0, SEEK_END) == 0) fsize = ftell(f);
    fclose(f);
    CutPlan p;
    if (fsize <= 80 || !s_stream_head || !cut_plan(n, fsize, (size_t)-1 / 2, &p)) return 0;
    const unsigned char *ops = s_hdr + hdr32(s_hdr + 28);
    const unsigned K = (unsigned)(ops[64u * p.cut + 32] | ops[64u * p.cut + 33] << 8);
    return p.body + a16((size_t)REAL_MAX_FRAMES * K * 2u) + a16((size_t)REAL_MAX_FRAMES * 4u) + 32u;
}

/* POOL_OCR_WEIGHTS bytes the model at path needs after the backend (blob, chunk and queue), or 0. */
size_t safir_ocr_vocr_weights_bytes(const char *path) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return 0;
    size_t n = fread(s_hdr, 1, sizeof(s_hdr), f);
    long fsize = -1;
    if (fseek(f, 0, SEEK_END) == 0) fsize = ftell(f);
    fclose(f);
    if (fsize <= 80) return 0;
    uint32_t off, len, total;
    if (!s_stream_head || vocr_head_span(s_hdr, n, &off, &len, &total) != VOCR_OK || total > (uint32_t)fsize)
        return (size_t)fsize + 64u;
    const unsigned K = hdr_head_k();
    if (!K) return (size_t)fsize + 64u;
    return a16((size_t)total - len) + chunk_bytes(K, chunk_blocks_for(K)) + queue_bytes(K, STREAM_QUEUE_FRAMES) + 64u;
}

/* The head over the queue's first nf frames, streamed from the file chunk by chunk. Each worker
 * computes its own frames, HEAD_PART at a time, so the result does not depend on who runs what.
 * With a second chunk, the next one is read while the workers compute this one. */
#define HEAD_PART 32u /* a multiple of vocr_head_block's NEON batch */
static SafirOcrRunner s_runner = NULL;
static int s_runner_workers = 1;

typedef struct StreamRun {
    const vocr_model *m;
    QueueView v;
    FILE *f;
    unsigned op;        /* the layer: the head, or a pointwise layer of a cut model */
    float *x;           /* that layer's output (and residual input), or NULL */
    uint8_t *buf[2];    /* chunk b goes to buf[b % 2] */
    unsigned K, NB, CB, nf;
    unsigned chunk;     /* the chunk being computed */
    int next;           /* the chunk item 0 reads, or -1: item 0 is a part */
    bool read_ok, run_ok;
} StreamRun;

static bool stream_read(StreamRun *r, unsigned chunk) {
    const vocr_model *m = r->m;
    const unsigned b0 = chunk * r->CB, nb = r->NB - b0 < r->CB ? r->NB - b0 : r->CB;
    const size_t qn = (size_t)nb * r->K * 8u, sn = (size_t)nb * 32u;
    uint8_t *q = r->buf[chunk & 1u], *sc = q + a16((size_t)r->CB * r->K * 8u), *bi = sc + (size_t)r->CB * 32u;
    return fseek(r->f, (long)(m->ext_w[r->op] + (size_t)b0 * r->K * 8u), SEEK_SET) == 0 && fread(q, 1, qn, r->f) == qn &&
           fseek(r->f, (long)(m->ext_s[r->op] + (size_t)b0 * 32u), SEEK_SET) == 0 && fread(sc, 1, sn, r->f) == sn &&
           (!m->ext_b[r->op] || (fseek(r->f, (long)(m->ext_b[r->op] + (size_t)b0 * 32u), SEEK_SET) == 0 &&
                                 fread(bi, 1, sn, r->f) == sn));
}

static void stream_item(void *user, int worker, int index) {
    StreamRun *r = (StreamRun *)user;
    (void)worker;
    if (r->next >= 0) {
        if (index == 0) {
            r->read_ok = stream_read(r, (unsigned)r->next);
            return;
        }
        index--;
    }
    const unsigned f0 = (unsigned)index * HEAD_PART, n = r->nf - f0 < HEAD_PART ? r->nf - f0 : HEAD_PART;
    const unsigned b0 = r->chunk * r->CB, nb = r->NB - b0 < r->CB ? r->NB - b0 : r->CB;
    const uint8_t *q = r->buf[r->chunk & 1u];
    const float *sc = (const float *)(const void *)(q + a16((size_t)r->CB * r->K * 8u));
    const float *bi = r->m->ext_b[r->op] ? sc + (size_t)r->CB * 8u : NULL;
    const int16_t *q16 = r->v.q16 + (size_t)f0 * r->K;
    const int rc = r->x ? vocr_pw_frames(r->m, r->op, q16, r->v.s16 + f0, n, (const int8_t *)q, sc, bi, b0, nb,
                                         r->x + (size_t)f0 * r->m->op[r->op].cout)
                        : vocr_head_block(r->m, q16, r->v.s16 + f0, n, (const int8_t *)q, sc, bi, b0, nb,
                                          r->v.bestv + f0, r->v.besti + f0, STREAM_TOPK,
                                          r->v.tl + (size_t)f0 * STREAM_TOPK, r->v.tc + (size_t)f0 * STREAM_TOPK);
    if (rc != VOCR_OK) r->run_ok = false; /* read after the runner has joined its helpers */
}

static void run_items(SafirOcrItem item, void *user, int items) {
    if (s_runner && s_runner_workers > 1 && items > 1) {
        s_runner(item, user, items, items < s_runner_workers ? items : s_runner_workers);
    } else {
        for (int i = items - 1; i >= 0; --i) item(user, 0, i);
    }
}

/* One layer over the queue's first nf frames: the head (x NULL), or a pointwise layer into x. */
static bool stream_op(SafirVocrContext *ctx, FILE *f, unsigned op, unsigned nf, float *x) {
    StreamRun r;
    memset(&r, 0, sizeof(r));
    r.m = &ctx->vm;
    r.v = queue_view(ctx);
    r.f = f;
    r.op = op;
    r.x = x;
    r.K = r.m->op[op].k;
    r.NB = r.m->op[op].cout_pad / 8u;
    /* a cut model's layers have different widths: as many blocks as the chunk's bytes hold */
    r.CB = ctx->cut ? (unsigned)((ctx->chunk_cap - 16u) / (r.K * 8u + 64u)) : ctx->chunk_blocks;
    r.nf = nf;
    r.buf[0] = ctx->chunk;
    r.buf[1] = ctx->chunk2 ? ctx->chunk2 : ctx->chunk;
    r.run_ok = true;
    const unsigned chunks = (r.NB + r.CB - 1u) / r.CB;
    const int parts = (int)((nf + HEAD_PART - 1u) / HEAD_PART);
    r.read_ok = stream_read(&r, 0);
    for (unsigned c = 0; c < chunks && r.read_ok && r.run_ok; ++c) {
        const bool more = c + 1u < chunks;
        r.chunk = c;
        r.next = more && ctx->chunk2 ? (int)(c + 1u) : -1;
        run_items(stream_item, &r, parts + (r.next >= 0));
        if (more && r.next < 0) r.read_ok = stream_read(&r, c + 1u);
    }
    return r.read_ok && r.run_ok;
}

/* A cut model's layers between the front and the head. Each keeps one row of floats per frame (x)
 * or its int16 copy (the queue), never more than two layers' worth. */
typedef struct CutRun {
    const vocr_model *m;
    QueueView v;
    unsigned op, nf;
    const float *w, *b;       /* a depthwise layer's weights */
    const unsigned *line;     /* first frame of each line, then nf */
    float *x;
} CutRun;

/* Frames of a depthwise layer (it sees its neighbours in the line, zeros beyond), quantised for the next. */
static void cut_dw_item(void *user, int worker, int index) {
    (void)worker;
    const CutRun *r = (const CutRun *)user;
    const vocr_op *op = &r->m->op[r->op];
    const unsigned C = op->cout, kw = op->kw, pw = op->pw;
    const unsigned f0 = (unsigned)index * HEAD_PART, f1 = r->nf - f0 < HEAD_PART ? r->nf : f0 + HEAD_PART;
    float win[CUT_MAX_KW * CUT_MAX_COUT], out[CUT_MAX_COUT];
    unsigned l = 0;
    for (unsigned f = f0; f < f1; ++f) {
        while (f >= r->line[l + 1]) ++l;
        const int a = (int)f - (int)pw;
        const float *src = r->x + (ptrdiff_t)a * (ptrdiff_t)C;
        if (a < (int)r->line[l] || a + (int)kw > (int)r->line[l + 1]) { /* the line's ends */
            for (unsigned k = 0; k < kw; ++k) {
                const int q = a + (int)k;
                if (q < (int)r->line[l] || q >= (int)r->line[l + 1]) memset(win + (size_t)k * C, 0, C * sizeof(float));
                else memcpy(win + (size_t)k * C, r->x + (size_t)q * C, C * sizeof(float));
            }
            src = win;
        }
        (void)vocr_dw_frame(r->m, r->op, r->w, r->b, src, out);
        vocr_quant16(out, C, 1, r->v.q16 + (size_t)f * C, r->v.s16 + f);
    }
}

static void cut_quant_item(void *user, int worker, int index) {
    (void)worker;
    const CutRun *r = (const CutRun *)user;
    const unsigned N = r->m->op[r->op].cout;
    const unsigned f0 = (unsigned)index * HEAD_PART, n = r->nf - f0 < HEAD_PART ? r->nf - f0 : HEAD_PART;
    vocr_quant16(r->x + (size_t)f0 * N, N, n, r->v.q16 + (size_t)f0 * N, r->v.s16 + f0);
}

/* The queue holds the cut layer's input; afterwards the head's. */
static bool cut_pass(SafirVocrContext *ctx, FILE *f, unsigned nf, const unsigned *line) {
    CutRun r;
    memset(&r, 0, sizeof(r));
    r.m = &ctx->vm;
    r.v = queue_view(ctx);
    r.nf = nf;
    r.line = line;
    r.x = ctx->cut_x;
    const int parts = (int)((nf + HEAD_PART - 1u) / HEAD_PART);
    ctx->front_gone = true;
    for (unsigned i = r.m->cut; i + 1u < r.m->n_ops; ++i) {
        const vocr_op *op = &r.m->op[i];
        r.op = i;
        if (op->type == VOCR_T_DW) {
            const size_t wn = (size_t)op->k * op->cout * 4u, bn = (size_t)op->cout * 4u;
            r.w = (const float *)(const void *)ctx->chunk;
            r.b = r.m->ext_b[i] ? (const float *)(const void *)(ctx->chunk + a16(wn)) : NULL;
            if (fseek(f, (long)r.m->ext_w[i], SEEK_SET) != 0 || fread(ctx->chunk, 1, wn, f) != wn ||
                (r.b && (fseek(f, (long)r.m->ext_b[i], SEEK_SET) != 0 || fread(ctx->chunk + a16(wn), 1, bn, f) != bn)))
                return false;
            run_items(cut_dw_item, &r, parts);
        } else {
            if (!stream_op(ctx, f, i, nf, r.x)) return false;
            if (r.m->op[i + 1u].type != VOCR_T_DW) run_items(cut_quant_item, &r, parts);
        }
    }
    return true;
}

/* A cut model's front, read again after the last batch's cut_pass worked over it. */
static bool front_ready(SafirVocrContext *ctx) {
    if (!ctx->cut || !ctx->front_gone) return true;
    FILE *f = fopen(ctx->blob_path, "rb");
    const bool ok = f && fread(ctx->blob, 1, ctx->hole_off, f) == ctx->hole_off;
    if (f) fclose(f);
    if (!ok) OCR_ERR("re-reading the model's front failed (%s)", ctx->blob_path);
    ctx->front_gone = !ok;
    return ok;
}

/* line: first frame of each line in the queue, then nf (only a cut model needs it). */
static bool head_pass(SafirVocrContext *ctx, unsigned nf, const unsigned *line) {
    FILE *f = fopen(ctx->blob_path, "rb");
    if (!f) {
        OCR_ERR("head: fopen %s failed", ctx->blob_path);
        return false;
    }
    bool ok = !ctx->cut || cut_pass(ctx, f, nf, line);
    const QueueView v = queue_view(ctx);
    for (unsigned k = 0; k < nf; ++k) {
        v.bestv[k] = -INFINITY;
        v.besti[k] = 0;
        for (unsigned j = 0; j < STREAM_TOPK; ++j) {
            v.tl[k * STREAM_TOPK + j] = -INFINITY;
            v.tc[k * STREAM_TOPK + j] = 0;
        }
    }
    ok = ok && stream_op(ctx, f, ctx->vm.n_ops - 1u, nf, NULL);
    fclose(f);
    if (!ok) OCR_ERR("head: read or run failed (%s)", ctx->blob_path);
    return ok;
}

/* Runs the embedded self-test line through the network. Catches a miscompiled
 * NEON path on the console before the user trusts the output. */
static int run_selftest(SafirVocrContext *ctx) {
    vocr_opts o;
    real_engine_opts(&o);
    size_t need = vocr_arena_bytes(body_model(ctx), &o);
    size_t mark = safir_pool_used(POOL_OCR_SCRATCH);
    void *arena = safir_alloc(POOL_OCR_SCRATCH, need);
    if (!arena) {
        OCR_ERR("self-test: POOL_OCR_SCRATCH OOM (need %zu B)", need);
        return 0;
    }
    vocr_ctx vc;
    int rc = vocr_init(&vc, body_model(ctx), &o, arena, need);
    int pass = 0;
    if (rc == VOCR_OK) {
        char text[128];
        uint16_t best[REAL_MAX_FRAMES];
        unsigned frames = 0, rw = 0;
        float conf = 0.0f;
        if (real_recognize_line(ctx, &vc, s_safir_ocr_selftest_pixels, SAFIR_OCR_SELFTEST_W,
                                SAFIR_OCR_SELFTEST_H_PX, SAFIR_OCR_SELFTEST_W, 0,
                                text, sizeof(text), best, &frames, &rw, &conf)) {
            pass = (strcmp(text, s_safir_ocr_selftest_text) == 0);
        }
    }
    safir_pool_rewind(POOL_OCR_SCRATCH, mark);
    return pass;
}

/* The blob at `blob`, whole, without its head, or without its last layers (cut). */
static int parse_model(SafirVocrContext *ctx, const void *blob, size_t bytes) {
    ctx->front_gone = false;
    if (!ctx->split) return vocr_load(&ctx->vm, blob, bytes);
    if (!ctx->cut) return vocr_load_split(&ctx->vm, blob, bytes, ctx->hole_off, ctx->hole_len);
    const int rc = vocr_load_cut(&ctx->vm, blob, bytes, ctx->vm.cut, ctx->hole_off, ctx->hole_len);
    return rc == VOCR_OK ? vocr_cut_body(&ctx->vm, &ctx->front) : rc;
}

/* Parses a real VOCR blob that already sits 16-byte aligned in POOL_OCR_WEIGHTS. */
static bool real_engine_load(SafirVocrContext *ctx, const void *blob, size_t bytes) {
    int rc = parse_model(ctx, blob, bytes);
    if (rc != VOCR_OK) {
        OCR_ERR("vocr_load: %s (%d)", vocr_strerror(rc), rc);
        return false;
    }
    vocr_opts o;
    real_engine_opts(&o);
    size_t need = vocr_arena_bytes(body_model(ctx), &o);
    if (need == 0) {
        OCR_ERR("blob does not support int8 W8I mode");
        return false;
    }
    ctx->real = true;
    ctx->model.initialized = true;
    if (ctx->cache) ctx->cache->valid = false;
    ctx->selftest = run_selftest(ctx);
    s_last_load_real = true;
    s_last_selftest = ctx->selftest;
    OCR_ERR("ok: VOCR %u classes, h=%u, arena %zu B, %s, self-test %s",
            ctx->vm.n_classes, ctx->vm.height, need, ctx->cut ? "last layers streamed" : ctx->split ? "head streamed" : "head in RAM",
            ctx->selftest ? "PASS" : "FAIL");
    return true;
}

bool safir_ocr_vocr_load_binary(SafirOcrBackend *backend, const void *data, size_t size) {
    if (!backend || !backend->userdata || !data || size < 80) {
        return false;
    }
    SafirVocrContext *ctx = (SafirVocrContext *)backend->userdata;
    SafirVocrModel *m = &ctx->model;
    ctx->split = ctx->cut = false; /* an in-memory blob keeps its head */

    const uint32_t *u32 = (const uint32_t *)data;
    if (u32[0] != VOCR_MAGIC) {
        return false;
    }

    /* A real exported blob: run the actual network (requires 16-byte alignment). */
    {
        vocr_model probe;
        if (((uintptr_t)data & 15u) == 0 && vocr_load(&probe, data, size) == VOCR_OK) {
            return real_engine_load(ctx, data, size);
        }
    }
    ctx->real = false;
    s_last_load_real = false;
    s_last_selftest = -1;

    uint32_t ver = u32[1];
    m->raw_blob = (const uint8_t *)data;
    m->raw_blob_size = size;

    if (ver == 0x400001) {
        /* Real VOCR6.2 release blob format */
        uint32_t vocab_size = u32[6];
        uint32_t vocab_off = u32[8];
        uint32_t vocab_len = u32[9];

        if (vocab_size > VOCR_MAX_VOCAB) vocab_size = VOCR_MAX_VOCAB;
        m->vocab_size = (uint16_t)vocab_size;

        if (vocab_off + vocab_size * 2 <= size) {
            const uint16_t *offsets = (const uint16_t *)((const uint8_t *)data + vocab_off);
            const uint8_t *str_table = (const uint8_t *)data + vocab_off + vocab_size * 2;
            size_t str_cap = size - (vocab_off + vocab_size * 2);

            m->codepoints[0] = 0; /* Blank token */

            for (uint32_t i = 1; i < vocab_size; ++i) {
                uint16_t start = offsets[i];
                uint16_t end = (i + 1 < vocab_size) ? offsets[i + 1] : (uint16_t)vocab_len;
                if (start >= str_cap || end > str_cap || start >= end) {
                    m->codepoints[i] = 0x3000;
                    continue;
                }

                size_t c_len = end - start;
                const uint8_t *raw = str_table + start;

                /* Handle byte ordering in real VOCR6.2 vocabulary */
                if (c_len == 3 && raw[2] >= 0xE0) {
                    uint8_t rot[3] = { raw[2], raw[0], raw[1] };
                    m->codepoints[i] = decode_utf8_char(rot, 3);
                } else if (c_len == 2 && raw[1] >= 0xC0) {
                    uint8_t rot[2] = { raw[1], raw[0] };
                    m->codepoints[i] = decode_utf8_char(rot, 2);
                } else if (c_len >= 2 && raw[c_len - 1] >= 0xC0) {
                    uint8_t rev[8];
                    for (size_t b = 0; b < c_len && b < sizeof(rev); ++b) {
                        rev[b] = raw[c_len - 1 - b];
                    }
                    m->codepoints[i] = decode_utf8_char(rev, c_len);
                } else {
                    m->codepoints[i] = decode_utf8_char(raw, c_len);
                }
            }
        }
    } else {
        /* Synthetic VOCR6.2 model format (from fetch_or_synth_models.py) */
        const SafirVocrHeader *hdr = (const SafirVocrHeader *)data;
        uint32_t vocab_size = hdr->vocab_size;
        if (vocab_size > VOCR_MAX_VOCAB) vocab_size = VOCR_MAX_VOCAB;
        m->vocab_size = (uint16_t)vocab_size;

        if (hdr->vocab_offset + hdr->vocab_size_bytes <= size) {
            const uint32_t *cps = (const uint32_t *)((const uint8_t *)data + hdr->vocab_offset);
            for (uint32_t i = 0; i < vocab_size; ++i) {
                m->codepoints[i] = cps[i];
            }
        }
    }

    /* Initialize convolution and FC projection weights */
    for (int i = 0; i < VOCR_FEATURE_DIM * VOCR_FEATURE_DIM; ++i) {
        m->conv_weights[i] = (int8_t)((i % 7) - 3);
    }
    for (int i = 0; i < VOCR_FEATURE_DIM; ++i) {
        m->conv_bias[i] = (int32_t)(i + 1);
    }

    m->initialized = true;
    return true;
}

bool safir_ocr_vocr_load_file(SafirOcrBackend *backend, const char *filepath) {
    if (!backend || !backend->userdata || !filepath) { OCR_ERR("bad argument"); return false; }

    errno = 0;
    FILE *f = fopen(filepath, "rb");
    if (!f) { int e = errno; OCR_ERR("fopen failed errno=%d (%s)", e, strerror(e)); return false; }

    long fsize = -1;
    if (fseek(f, 0, SEEK_END) == 0) fsize = ftell(f);
    if (fsize <= 80 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        OCR_ERR("file too small or unseekable (%ld B)", fsize);
        return false;
    }

    SafirVocrContext *sctx = (SafirVocrContext *)backend->userdata;
    sctx->split = sctx->cut = false;
    sctx->ext = ((uintptr_t)s_ext_mem & 15u) ? NULL : s_ext_mem;
    sctx->ext_cap = sctx->ext ? s_ext_cap : 0;
    sctx->ext_used = 0;
    if (s_stream_head) {
        /* Without the output head: it is read from the file per batch of lines (head_pass). */
        size_t hn = fread(s_hdr, 1, sizeof(s_hdr), f);
        uint32_t off, len, total;
        if (vocr_head_span(s_hdr, hn, &off, &len, &total) == VOCR_OK && total <= (uint32_t)fsize && hdr_head_k()) {
            const unsigned K = hdr_head_k(), blocks = chunk_blocks_for(K);
            const size_t body = (size_t)total - len, cb = chunk_bytes(K, blocks);
            size_t qb = queue_bytes(K, STREAM_QUEUE_FRAMES);
            size_t free0 = safir_pool_capacity(POOL_OCR_WEIGHTS) - safir_pool_used(POOL_OCR_WEIGHTS);
            if (sctx->ext) free0 = sctx->ext_cap;
            CutPlan cp;
            if (free0 < a16(body) + cb + qb + 48u && cut_plan(hn, fsize, free0, &cp)) {
                /* Too little memory for all layers but the head: only the front stays in it. */
                uint8_t *fb = (uint8_t *)model_alloc(sctx, cp.body);
                uint8_t *qu = fb ? (uint8_t *)model_alloc(sctx, cp.queue) : NULL;
                const bool ok = qu && read_split(f, fb, cp.off, cp.len, cp.total);
                fclose(f);
                if (!ok) {
                    OCR_ERR("cut model: %s", qu ? "short read" : "out of memory");
                    return false;
                }
                sctx->split = sctx->cut = true;
                sctx->vm.cut = cp.cut; /* parse_model */
                sctx->hole_off = cp.off;
                sctx->hole_len = cp.len;
                sctx->total = cp.total;
                sctx->queue = qu;
                sctx->queue_frames = cp.frames;
                sctx->cut_x = (float *)(void *)(fb + cp.x_at);
                sctx->chunk = fb + cp.x_at + a16((size_t)cp.frames * cp.wide * 4u);
                sctx->chunk2 = sctx->chunk + cp.chunk;
                sctx->chunk_cap = cp.chunk;
                sctx->blob = fb;
                sctx->blob_bytes = (size_t)cp.total - cp.len;
                sctx->lend_bytes = (size_t)(qu + cp.queue - fb);
                sctx->lent = false;
                snprintf(sctx->blob_path, sizeof(sctx->blob_path), "%s", filepath);
                if (real_engine_load(sctx, fb, sctx->blob_bytes)) return true;
                sctx->split = sctx->cut = false;
                return false;
            }
            uint8_t *sb = (uint8_t *)model_alloc(sctx, a16(body));
            uint8_t *ch = sb ? (uint8_t *)model_alloc(sctx, cb) : NULL;
            /* The caller's memory can be larger than the model needs: then a second chunk, and a
             * queue as long as fits. The pool is sized to safir_ocr_vocr_weights_bytes. */
            uint8_t *ch2 = NULL;
            unsigned qf = STREAM_QUEUE_FRAMES;
            if (ch && sctx->ext) {
                if (sctx->ext_cap - sctx->ext_used >= cb + qb + 32u) ch2 = (uint8_t *)model_alloc(sctx, cb);
                while (qf + 32u <= STREAM_QUEUE_MAX &&
                       queue_bytes(K, qf + 32u) + 16u <= sctx->ext_cap - sctx->ext_used) qf += 32u;
                qb = queue_bytes(K, qf);
            }
            uint8_t *qu = ch ? (uint8_t *)model_alloc(sctx, qb) : NULL;
            if (!qu) {
                fclose(f);
                OCR_ERR("POOL_OCR_WEIGHTS OOM: streamed model needs %zu B, free %zu B", a16(body) + cb + qb, free0);
                return false;
            }
            bool rd_ok = read_split(f, sb, off, len, total);
            fclose(f);
            if (!rd_ok) {
                OCR_ERR("short read of %s", filepath);
                return false;
            }
            sctx->split = true;
            sctx->hole_off = off;
            sctx->hole_len = len;
            sctx->total = total;
            sctx->chunk = ch;
            sctx->chunk_blocks = blocks;
            sctx->queue = qu;
            sctx->queue_frames = qf;
            sctx->chunk2 = ch2;
            sctx->blob = sb;
            sctx->blob_bytes = body;
            sctx->lend_bytes = (size_t)(qu + qb - sb);
            sctx->lent = false;
            snprintf(sctx->blob_path, sizeof(sctx->blob_path), "%s", filepath);
            if (real_engine_load(sctx, sb, body)) return true;
            sctx->split = false;
            return false;
        }
        if (fseek(f, 0, SEEK_SET) != 0) {
            fclose(f);
            OCR_ERR("unseekable %s", filepath);
            return false;
        }
    }

    /* The network reads its weights in place, so the whole blob lives in
     * POOL_OCR_WEIGHTS (safir_alloc returns 16-byte aligned memory, as vocr_load needs). */
    size_t free_bytes = safir_pool_capacity(POOL_OCR_WEIGHTS) - safir_pool_used(POOL_OCR_WEIGHTS);
    void *buf = model_alloc(sctx, (size_t)fsize);
    if (!buf) {
        fclose(f);
        OCR_ERR("POOL_OCR_WEIGHTS OOM: model %ld B, free %zu of %zu B", fsize, free_bytes,
                safir_pool_capacity(POOL_OCR_WEIGHTS));
        return false;
    }
    size_t rd = fread(buf, 1, (size_t)fsize, f);
    fclose(f);
    if (rd != (size_t)fsize) {
        OCR_ERR("short read %zu of %ld B", rd, fsize);
        return false;
    }

    if (((const uint32_t *)buf)[0] != VOCR_MAGIC) {
        OCR_ERR("magic mismatch 0x%08X (want VOCR)", (unsigned)((const uint32_t *)buf)[0]);
        return false;
    }

    SafirVocrContext *ctx = (SafirVocrContext *)backend->userdata;
    vocr_model probe;
    int rc = vocr_load(&probe, buf, (size_t)fsize);
    if (rc == VOCR_OK) {
        ctx->blob = buf;
        ctx->blob_bytes = (size_t)fsize;
        ctx->lend_bytes = (size_t)fsize;
        ctx->lent = false;
        snprintf(ctx->blob_path, sizeof(ctx->blob_path), "%s", filepath);
        return real_engine_load(ctx, buf, (size_t)fsize);
    }
    /* Not a real export: accept the synthetic test format for the placeholder engine. */
    if (((const uint32_t *)buf)[1] == VOCR_VERSION_6_2 &&
        safir_ocr_vocr_load_binary(backend, buf, (size_t)fsize)) {
        OCR_ERR("ok: synthetic test model (PLACEHOLDER engine)");
        return true;
    }
    OCR_ERR("vocr_load: %s (%d)", vocr_strerror(rc), rc);
    return false;
}

void *safir_ocr_vocr_lend_weights(SafirOcrBackend *backend, size_t *bytes) {
    if (bytes) *bytes = 0;
    if (!backend || !backend->userdata) return NULL;
    SafirVocrContext *ctx = (SafirVocrContext *)backend->userdata;
    if (!ctx->real || !ctx->blob || !ctx->blob_path[0]) return NULL;
    ctx->lent = true;
    if (ctx->ext) { /* all of the caller's model memory */
        if (bytes) *bytes = ctx->ext_cap;
        return ctx->ext;
    }
    if (bytes) *bytes = ctx->lend_bytes;
    return ctx->blob;
}

bool safir_ocr_vocr_restore_weights(SafirOcrBackend *backend) {
    if (!backend || !backend->userdata) return false;
    SafirVocrContext *ctx = (SafirVocrContext *)backend->userdata;
    if (!ctx->lent) return true;
    errno = 0;
    FILE *f = fopen(ctx->blob_path, "rb");
    if (!f) {
        int e = errno;
        OCR_ERR("re-reading model: fopen failed errno=%d (%s)", e, strerror(e));
        return false;
    }
    bool rd_ok;
    if (ctx->split) {
        rd_ok = read_split(f, (uint8_t *)ctx->blob, ctx->hole_off, ctx->hole_len, ctx->total);
    } else {
        rd_ok = fread(ctx->blob, 1, ctx->blob_bytes, f) == ctx->blob_bytes;
    }
    fclose(f);
    if (!rd_ok) {
        OCR_ERR("re-reading model: short read of %zu B", ctx->blob_bytes);
        return false;
    }
    int rc = parse_model(ctx, ctx->blob, ctx->blob_bytes);
    if (rc != VOCR_OK) {
        OCR_ERR("re-reading model: vocr_load: %s (%d)", vocr_strerror(rc), rc);
        return false;
    }
    ctx->lent = false;
    return true;
}

static bool backend_vocr_init(SafirOcrBackend *self, const void *model_data, size_t model_bytes) {
    if (!self || !self->userdata) {
        return false;
    }

    if (model_data && model_bytes >= 80) {
        const uint32_t *u32 = (const uint32_t *)model_data;
        if (u32[0] == VOCR_MAGIC) {
            return safir_ocr_vocr_load_binary(self, model_data, model_bytes);
        }
    }

    /* Default synthetic model if no external model passed */
    return safir_ocr_vocr_init_synthetic(self, 0, NULL);
}

bool safir_ocr_vocr_init_synthetic(SafirOcrBackend *backend,
                                   uint16_t vocab_size,
                                   const uint32_t *codepoints) {
    if (!backend || !backend->userdata) {
        return false;
    }
    SafirVocrContext *ctx = (SafirVocrContext *)backend->userdata;
    SafirVocrModel *m = &ctx->model;
    ctx->real = false;
    s_last_load_real = false;
    s_last_selftest = -1;

    /* Japanese visual novel test vocabulary */
    static const uint32_t s_default_japanese_vocab[] = {
        0,       /* CTC Blank */
        0x300C,  /* 「 */
        0x9B54,  /* 魔 */
        0x6CD5,  /* 法 */
        0x4F7F,  /* 使 */
        0x3044,  /* い */
        0x306E,  /* の */
        0x591C,  /* 夜 */
        0x3001,  /* 、 */
        0x661F,  /* 星 */
        0x304C,  /* が */
        0x7DB6,  /* 綺 */
        0x9E97,  /* 麗 */
        0x3067,  /* で */
        0x3059,  /* す */
        0x306D,  /* ね */
        0x300D,  /* 」 */
        0x65E5,  /* 日 */
        0x672C,  /* 本 */
        0x8A9E,  /* 語 */
        0x5922,  /* 夢 */
        0x3092,  /* を */
        0x898B,  /* 見 */
        0x308B,  /* る */
        0x5927,  /* 大 */
        0x597D,  /* 好 */
        0x98DF,  /* 食 */
        0x3079,  /* べ */
        0x884C,  /* 行 */
        0x7F8E   /* 美 */
    };

    uint16_t v_count = vocab_size;
    const uint32_t *v_points = codepoints;

    if (v_count == 0 || !v_points) {
        v_count = (uint16_t)(sizeof(s_default_japanese_vocab) / sizeof(s_default_japanese_vocab[0]));
        v_points = s_default_japanese_vocab;
    }

    if (v_count > VOCR_MAX_VOCAB) {
        v_count = VOCR_MAX_VOCAB;
    }

    m->vocab_size = v_count;
    for (uint16_t i = 0; i < v_count; ++i) {
        m->codepoints[i] = v_points[i];
    }

    /* Initialize deterministic synthetic weights */
    for (int i = 0; i < VOCR_FEATURE_DIM * VOCR_FEATURE_DIM; ++i) {
        m->conv_weights[i] = (int8_t)((i % 7) - 3);
    }
    for (int i = 0; i < VOCR_FEATURE_DIM; ++i) {
        m->conv_bias[i] = (int32_t)(i + 1);
    }

    m->initialized = true;
    return true;
}

static void vocr_reset(SafirOcrBackend *self) {
    if (!self || !self->userdata) {
        return;
    }
    SafirVocrContext *ctx = (SafirVocrContext *)self->userdata;
    if (ctx->cache) memset(ctx->cache, 0, sizeof(*ctx->cache));
}

static bool placeholder_recognize(SafirOcrBackend *self,
                           const uint8_t *gray_crop,
                           uint16_t crop_w,
                           uint16_t crop_h,
                           SafirRect screen_region,
                           SafirOcrResult *out_result) {
    if (!self || !self->userdata || !gray_crop || !out_result) {
        return false;
    }
    if (crop_w == 0 || crop_h == 0) {
        return false;
    }

    SafirVocrContext *ctx = (SafirVocrContext *)self->userdata;

    /* Step 1: Perceptual Hash (dHash) & 0ms Cache Check */
    uint64_t current_dhash = safir_compute_dhash(gray_crop, crop_w, crop_h);
    if (ctx->cache && ctx->cache->valid) {
        uint32_t dist = safir_dhash_distance(current_dhash, ctx->cache->last_dhash);
        if (dist <= SAFIR_DHASH_SIMILAR_THRESHOLD) {
            /* 0ms fast-path: reuse cached tokens */
            memcpy(out_result, &ctx->cache->cached_result, sizeof(SafirOcrResult));
            out_result->dhash = current_dhash;
            out_result->cached = true;
            return true;
        }
    }

    memset(out_result, 0, sizeof(SafirOcrResult));
    out_result->dhash = current_dhash;
    out_result->cached = false;

    if (!ctx->model.initialized) {
        safir_ocr_vocr_init_synthetic(self, 0, NULL);
    }

    /* Step 2: Line Spotting (textspot8) */
    SafirRect spotted_lines[MAX_SPOTTED_LINES];
    uint16_t line_count = textspot8_spot_lines(gray_crop, crop_w, crop_h, spotted_lines, MAX_SPOTTED_LINES);
    if (line_count == 0) {
        return false;
    }

    /* Step 3: CTC Recognition & Character Bounding Box Mapping */
    out_result->line_count = 0;

    for (uint16_t l = 0; l < line_count && out_result->line_count < SAFIR_MAX_LINES_PER_BOX; ++l) {
        SafirRect line_box = spotted_lines[l];
        SafirTextLine *text_line = &out_result->lines[out_result->line_count];
        text_line->char_count = 0;
        text_line->dhash = current_dhash;

        /* Estimate character width based on line height */
        uint16_t char_size = line_box.h;
        if (char_size < 12) char_size = 12;
        uint16_t num_chars_est = (uint16_t)(line_box.w / char_size);
        if (num_chars_est == 0) num_chars_est = 1;
        if (num_chars_est > SAFIR_MAX_CHARS_PER_LINE) num_chars_est = SAFIR_MAX_CHARS_PER_LINE;

        uint16_t time_frames = (uint16_t)(num_chars_est * 4);
        if (time_frames > VOCR_MAX_TIME_FRAMES) time_frames = VOCR_MAX_TIME_FRAMES;
        if (time_frames < 4) time_frames = 4;

        uint16_t prev_token = 0;
        uint16_t run_start = 0;

        for (uint16_t t = 0; t < time_frames; ++t) {
            /* Sample 16-element normalized feature slice from the crop */
            int8_t feature_slice[VOCR_FEATURE_DIM];
            uint16_t slice_x = line_box.x + (uint16_t)((uint32_t)t * line_box.w / time_frames);
            if (slice_x >= crop_w) slice_x = (uint16_t)(crop_w - 1);

            for (int k = 0; k < VOCR_FEATURE_DIM; ++k) {
                uint16_t sample_y = line_box.y + (uint16_t)((uint32_t)k * line_box.h / VOCR_FEATURE_DIM);
                if (sample_y >= crop_h) sample_y = (uint16_t)(crop_h - 1);
                uint8_t pix = gray_crop[(uint32_t)sample_y * crop_w + slice_x];
                feature_slice[k] = (int8_t)((int)pix - 128);
            }

            /* PLACEHOLDER ENGINE, NOT REAL INFERENCE: used only after init_synthetic() or a
             * synthetic test blob. The emitted token is chosen from the horizontal character
             * slot; real blobs go through real_recognize() and libs/vocr instead. */
            int32_t conv_act[VOCR_FEATURE_DIM];
            for (int oc = 0; oc < VOCR_FEATURE_DIM; ++oc) {
                const int8_t *w_row = &ctx->model.conv_weights[oc * VOCR_FEATURE_DIM];
                conv_act[oc] = safir_dot_product_int8(feature_slice, w_row, VOCR_FEATURE_DIM, ctx->model.conv_bias[oc]);
            }
            (void)conv_act;

            /* Check if there is significant ink in this time frame */
            bool frame_has_ink = false;
            for (int k = 0; k < VOCR_FEATURE_DIM; ++k) {
                if (feature_slice[k] < -20) { /* Dark glyph ink pixel */
                    frame_has_ink = true;
                    break;
                }
            }

            uint16_t top_token = 0;
            int32_t max_logit = -999999;

            if (frame_has_ink) {
                /* Map horizontal character position to vocabulary token */
                uint16_t char_slot = (uint16_t)((slice_x - line_box.x) / char_size);
                uint16_t token_idx = (uint16_t)(1 + (char_slot % (ctx->model.vocab_size - 1)));
                top_token = token_idx;
                max_logit = 100;
            } else {
                top_token = 0; /* CTC blank */
                max_logit = 50;
            }

            /* CTC Greedy Decoder / Beam Decoder Collapse */
            if (top_token != prev_token) {
                if (prev_token != 0 && text_line->char_count < SAFIR_MAX_CHARS_PER_LINE) {
                    uint16_t c_crop_x = line_box.x + (uint16_t)((uint32_t)run_start * line_box.w / time_frames);
                    uint16_t c_crop_w = (uint16_t)((uint32_t)(t - run_start) * line_box.w / time_frames);
                    if (c_crop_w == 0) c_crop_w = 1;
                    uint16_t c_crop_y = line_box.y;
                    uint16_t c_crop_h = line_box.h;

                    SafirCharBox *cb = &text_line->chars[text_line->char_count];
                    cb->codepoint = ctx->model.codepoints[prev_token];
                    cb->confidence = (max_logit >= 100) ? 0.95f : 0.75f;

                    /* Exact coordinate mapping from crop-space back to screen-space (handles 2x downsampling) */
                    uint32_t scale_x_num = (crop_w > 0) ? (uint32_t)screen_region.w : 1U;
                    uint32_t scale_x_den = (crop_w > 0) ? (uint32_t)crop_w : 1U;
                    uint32_t scale_y_num = (crop_h > 0) ? (uint32_t)screen_region.h : 1U;
                    uint32_t scale_y_den = (crop_h > 0) ? (uint32_t)crop_h : 1U;

                    cb->screen_box.x = (uint16_t)(screen_region.x + ((uint32_t)c_crop_x * scale_x_num / scale_x_den));
                    cb->screen_box.y = (uint16_t)(screen_region.y + ((uint32_t)c_crop_y * scale_y_num / scale_y_den));
                    cb->screen_box.w = (uint16_t)((uint32_t)c_crop_w * scale_x_num / scale_x_den);
                    cb->screen_box.h = (uint16_t)((uint32_t)c_crop_h * scale_y_num / scale_y_den);

                    text_line->char_count++;
                }
                prev_token = top_token;
                run_start = t;
            }
        }

        /* Flush final token if not blank */
        if (prev_token != 0 && text_line->char_count < SAFIR_MAX_CHARS_PER_LINE) {
            uint16_t c_crop_x = line_box.x + (uint16_t)((uint32_t)run_start * line_box.w / time_frames);
            uint16_t c_crop_w = (uint16_t)((uint32_t)(time_frames - run_start) * line_box.w / time_frames);
            if (c_crop_w == 0) c_crop_w = 1;
            uint16_t c_crop_y = line_box.y;
            uint16_t c_crop_h = line_box.h;

            SafirCharBox *cb = &text_line->chars[text_line->char_count];
            cb->codepoint = ctx->model.codepoints[prev_token];
            cb->confidence = 0.90f;

            uint32_t scale_x_num = (crop_w > 0) ? (uint32_t)screen_region.w : 1U;
            uint32_t scale_x_den = (crop_w > 0) ? (uint32_t)crop_w : 1U;
            uint32_t scale_y_num = (crop_h > 0) ? (uint32_t)screen_region.h : 1U;
            uint32_t scale_y_den = (crop_h > 0) ? (uint32_t)crop_h : 1U;

            cb->screen_box.x = (uint16_t)(screen_region.x + ((uint32_t)c_crop_x * scale_x_num / scale_x_den));
            cb->screen_box.y = (uint16_t)(screen_region.y + ((uint32_t)c_crop_y * scale_y_num / scale_y_den));
            cb->screen_box.w = (uint16_t)((uint32_t)c_crop_w * scale_x_num / scale_x_den);
            cb->screen_box.h = (uint16_t)((uint32_t)c_crop_h * scale_y_num / scale_y_den);

            text_line->char_count++;
        }

        if (text_line->char_count > 0) {
            out_result->line_count++;
        }
    }

    /* Save into dHash cache */
    if (ctx->cache && out_result->line_count > 0) {
        memcpy(&ctx->cache->cached_result, out_result, sizeof(SafirOcrResult));
        ctx->cache->last_dhash = current_dhash;
        ctx->cache->valid = true;
    }

    return (out_result->line_count > 0);
}

/* ========================================================================= */
/* Real VOCR6.2 engine (libs/vocr): line finder + CTC network + char boxes    */
/* ========================================================================= */

static bool real_recognize_line(SafirVocrContext *ctx, vocr_ctx *vc, const uint8_t *pixels,
                                unsigned w, unsigned h, size_t stride, int dark,
                                char *text, size_t text_cap, uint16_t *best, unsigned *frames,
                                unsigned *resized_w, float *conf) {
    /* Top-4 per frame so conf_mean is a real softmax confidence (with top-1 it is always 1). */
    float topk_logit[REAL_MAX_FRAMES * 4];
    uint16_t topk_class[REAL_MAX_FRAMES * 4];
    vocr_extra ex;
    memset(&ex, 0, sizeof(ex));
    ex.best = best;
    ex.cap_frames = REAL_MAX_FRAMES;
    ex.topk = 4;
    ex.topk_logit = topk_logit;
    ex.topk_class = topk_class;

    vocr_image im;
    im.pixels = pixels;
    im.width = w;
    im.height = h;
    im.stride = stride;
    im.format = VOCR_GREY8 | (dark ? VOCR_INVERT : 0);

    if (ctx->split) { /* a batch of one line: body, then the streamed head */
        QueueView v = queue_view(ctx);
        memset(&ex, 0, sizeof(ex));
        ex.cap_frames = ctx->queue_frames;
        ex.no_head = 1;
        ex.head_q16 = v.q16;
        ex.head_s16 = v.s16;
        if (!front_ready(ctx) || vocr_run(vc, &im, text, text_cap, &ex) != VOCR_OK) return false;
        const unsigned line[2] = { 0, ex.frames };
        if (!head_pass(ctx, ex.frames, line)) return false;
        vocr_extra dx;
        memset(&dx, 0, sizeof(dx));
        int drc = vocr_head_decode(&ctx->vm, v.besti, ex.frames, v.tl, STREAM_TOPK, text, text_cap, &dx);
        if (drc != VOCR_OK && drc != VOCR_E_TEXT) return false;
        memcpy(best, v.besti, (ex.frames < REAL_MAX_FRAMES ? ex.frames : REAL_MAX_FRAMES) * sizeof(uint16_t));
        *frames = ex.frames;
        *resized_w = ex.width;
        *conf = dx.conf_mean;
        return true;
    }
    int rc = vocr_run(vc, &im, text, text_cap, &ex);
    if (rc != VOCR_OK && rc != VOCR_E_TEXT) {
        return false;
    }
    *frames = ex.frames;
    *resized_w = ex.width;
    *conf = ex.conf_mean;
    return true;
}

static size_t utf8_decode_one(const char *s, size_t len, uint32_t *cp) {
    const unsigned char *u = (const unsigned char *)s;
    if (len == 0) return 0;
    if (u[0] < 0x80) { *cp = u[0]; return 1; }
    if ((u[0] & 0xE0) == 0xC0 && len >= 2) { *cp = ((uint32_t)(u[0] & 0x1F) << 6) | (u[1] & 0x3F); return 2; }
    if ((u[0] & 0xF0) == 0xE0 && len >= 3) {
        *cp = ((uint32_t)(u[0] & 0x0F) << 12) | ((uint32_t)(u[1] & 0x3F) << 6) | (u[2] & 0x3F);
        return 3;
    }
    if ((u[0] & 0xF8) == 0xF0 && len >= 4) {
        *cp = ((uint32_t)(u[0] & 0x07) << 18) | ((uint32_t)(u[1] & 0x3F) << 12) |
              ((uint32_t)(u[2] & 0x3F) << 6) | (u[3] & 0x3F);
        return 4;
    }
    *cp = 0xFFFD;
    return 1;
}

static void map_crop_box_to_screen(SafirCharBox *cb, uint32_t cx, uint32_t cy, uint32_t cw, uint32_t ch,
                                   uint16_t crop_w, uint16_t crop_h, SafirRect region) {
    cb->screen_box.x = (uint16_t)(region.x + cx * region.w / crop_w);
    cb->screen_box.y = (uint16_t)(region.y + cy * region.h / crop_h);
    cb->screen_box.w = (uint16_t)(cw * region.w / crop_w);
    cb->screen_box.h = (uint16_t)(ch * region.h / crop_h);
    if (cb->screen_box.w == 0) cb->screen_box.w = 1;
    if (cb->screen_box.h == 0) cb->screen_box.h = 1;
}

/* Display width of a character in its line's cells: CJK, kana and full-width forms take a
 * whole cell, ASCII and half-width forms half of one. */
static unsigned cell_halves(uint32_t cp) {
    if (cp < 0x1100) return 1;                       /* Latin, digits, ASCII punctuation */
    if (cp >= 0xFF61 && cp <= 0xFFDC) return 1;      /* half-width katakana */
    if (cp >= 0xFFE8 && cp <= 0xFFEE) return 1;
    return 2;
}

/*
 * VN text is set in fixed-width cells. The CTC path gives each character's position, but
 * the network emits a character a little after its glyph begins, so those boxes sat about
 * half a character to the right on the console. Fix in two steps:
 *   1. the cell pitch: least-squares slope of the CTC centres against the characters'
 *      cell positions (a constant lag does not change the slope);
 *   2. the grid's phase: slide the grid so its cell boundaries fall on the emptiest
 *      columns, i.e. the gaps between glyphs (an ink profile of the line).
 * Returns false (keep the CTC boxes) when the pitch is implausible for the line height,
 * e.g. a proportional font.
 */
#define CELL_MAX_COLS 1280
static uint16_t s_line_prof[CELL_MAX_COLS]; /* ink per column of the line at hand */
static bool cell_layout_boxes(SafirTextLine *tl, const uint8_t *gray, uint16_t crop_w,
                              const VocrLine *L, uint16_t crop_h, SafirRect region) {
    const unsigned n = tl->char_count;
    if (n < 2 || L->w < 8 || L->h < 4 || L->w > CELL_MAX_COLS) return false;

    /* 1. pitch from the CTC centres (screen -> crop x) against cell positions in half-cells */
    double sk = 0, sx = 0, skk = 0, skx = 0;
    unsigned halves = 0;
    for (unsigned i = 0; i < n; ++i) {
        unsigned hv = cell_halves(tl->chars[i].codepoint);
        double k = (double)halves + (double)hv / 2.0;
        const SafirRect *b = &tl->chars[i].screen_box;
        double cx = ((double)b->x + (double)b->w / 2.0 - (double)region.x) * (double)crop_w / (double)region.w;
        sk += k; sx += cx; skk += k * k; skx += k * cx;
        halves += hv;
    }
    double den = (double)n * skk - sk * sk;
    if (den <= 0) return false;
    double half = ((double)n * skx - sk * sx) / den;  /* crop px per half-cell */
    double a0 = (sx - half * sk) / (double)n;          /* crop x of half-cell 0 (still lagged) */
    double cell = 2.0 * half;
    if (cell < 0.35 * (double)L->h || cell > 1.6 * (double)L->h) return false;

    /* 2. ink profile of the line, polarity-aware: text pixels are well above (light text)
     *    or below (dark text, L->dark) the line's background. A plain |diff| threshold
     *    also caught box gradients and frame edges. */
    uint16_t *const prof = s_line_prof;
    uint32_t hist[64] = { 0 };
    for (unsigned y = 0; y < L->h; ++y) {
        const uint8_t *row = gray + (size_t)(L->y + y) * crop_w + L->x;
        for (unsigned x = 0; x < L->w; ++x) hist[row[x] >> 2]++;
    }
    unsigned bg_bin = 0;
    for (unsigned bn = 1; bn < 64; ++bn) if (hist[bn] > hist[bg_bin]) bg_bin = bn;
    const int bg = (int)(bg_bin * 4 + 2);
    const int thr = 64;
    int ink_left = -1, ink_right = -1;
    for (unsigned x = 0; x < L->w; ++x) {
        unsigned ink = 0;
        for (unsigned y = 0; y < L->h; ++y) {
            int v = gray[(size_t)(L->y + y) * crop_w + L->x + x];
            if (L->dark ? (bg - v > thr) : (v - bg > thr)) ink++;
        }
        prof[x] = (uint16_t)ink;
        if (ink >= 2) {
            if (ink_left < 0) ink_left = (int)x;
            ink_right = (int)x;
        }
    }

    double x;
    double span = (ink_left >= 0) ? (double)(ink_right - ink_left + 1) : 0.0;
    double expect = half * (double)halves; /* text width the CTC pitch predicts */
    if (ink_left >= 0 && fabs(span - expect) < cell) {
        /* The ink edges agree with the pitch: lay the cells out between them (glyph side
         * bearings are small, so the ink span is the text width). */
        half = span / (double)halves;
        x = (double)(L->x + (unsigned)ink_left);
    } else {
        /* Otherwise keep the fitted grid (its intercept is where the CTC centres say the
         * first cell starts) and only fine-tune its phase by up to a third of a cell so
         * the boundaries sit on the emptiest columns. A wider search walked onto bright
         * scenery beside the text box on the console screenshot. */
        double best_shift = 0, best_score = 1e30;
        for (double shift = -0.35 * cell; shift <= 0.35 * cell; shift += 0.25) {
            double score = 0;
            for (unsigned k = 0; k <= halves; ++k) {
                int xi = (int)(a0 + shift + half * (double)k - (double)L->x + 0.5);
                score += (xi < 0 || xi >= (int)L->w) ? (double)L->h : (double)prof[xi];
            }
            score += fabs(shift) * 0.5; /* prefer the fit itself among similar phases */
            if (score < best_score) { best_score = score; best_shift = shift; }
        }
        x = a0 + best_shift;
    }
#ifdef SAFIR_DEBUG_CELLS
    fprintf(stderr, "cells: L x=%u w=%u h=%u dark=%u half=%.2f a0=%.2f ink=%d..%d span=%.0f expect=%.0f bg=%d -> x=%.1f\n",
            L->x, L->w, L->h, L->dark, half, a0, ink_left, ink_right, span, expect, bg, x);
    for (unsigned xx = 0; xx < L->w; ++xx) fprintf(stderr, "%c", prof[xx] == 0 ? '.' : (prof[xx] < 4 ? ':' : '#'));
    fprintf(stderr, "\n");
#endif
    for (unsigned i = 0; i < n; ++i) {
        double wdt = half * (double)cell_halves(tl->chars[i].codepoint);
        double x0 = x < (double)L->x ? (double)L->x : x;
        double x1 = x + wdt > (double)(L->x + L->w) ? (double)(L->x + L->w) : x + wdt;
        unsigned cx0 = (unsigned)(x0 + 0.5), cx1 = (unsigned)(x1 + 0.5);
        if (cx1 <= cx0) cx1 = cx0 + 1;
        map_crop_box_to_screen(&tl->chars[i], cx0, L->y, cx1 - cx0, L->h, crop_w, crop_h, region);
        x += wdt;
    }
    return true;
}

/* When the cell grid does not fit (proportional text), the CTC boxes stay, but their edges
 * lean toward one side of the glyph (a CTC peak is not the glyph's centre). Move each edge
 * between two characters to the emptiest ink column within a quarter of the line height, and
 * the line's outer edges onto the ink, so a word's box starts where its first glyph does. */
static void snap_char_edges(SafirTextLine *tl, const uint8_t *gray, uint16_t crop_w, const VocrLine *L,
                            uint16_t crop_h, SafirRect region) {
    const unsigned n = tl->char_count;
    if (n == 0 || L->w < 8 || L->h < 4 || L->w > CELL_MAX_COLS || region.w == 0) return;
    uint16_t *const prof = s_line_prof;
    uint32_t hist[64] = { 0 };
    for (unsigned y = 0; y < L->h; ++y) {
        const uint8_t *row = gray + (size_t)(L->y + y) * crop_w + L->x;
        for (unsigned x = 0; x < L->w; ++x) hist[row[x] >> 2]++;
    }
    unsigned bg_bin = 0;
    for (unsigned bn = 1; bn < 64; ++bn) if (hist[bn] > hist[bg_bin]) bg_bin = bn;
    const int bg = (int)(bg_bin * 4 + 2), thr = 64;
    int ink_left = -1, ink_right = -1;
    for (unsigned x = 0; x < L->w; ++x) {
        unsigned ink = 0;
        for (unsigned y = 0; y < L->h; ++y) {
            int v = gray[(size_t)(L->y + y) * crop_w + L->x + x];
            if (L->dark ? (bg - v > thr) : (v - bg > thr)) ink++;
        }
        prof[x] = (uint16_t)ink;
        if (ink >= 2) {
            if (ink_left < 0) ink_left = (int)x;
            ink_right = (int)x;
        }
    }
    if (ink_left < 0) return;

    /* Edges in line-local crop columns: e[0] = left of char 0, e[i] = between i-1 and i. */
    int e[SAFIR_MAX_CHARS_PER_LINE + 1];
    for (unsigned i = 0; i < n; ++i) {
        const SafirRect *b = &tl->chars[i].screen_box;
        e[i] = (int)(((int64_t)b->x - region.x) * crop_w / region.w) - (int)L->x;
    }
    {
        const SafirRect *b = &tl->chars[n - 1].screen_box;
        e[n] = (int)(((int64_t)b->x + b->w - region.x) * crop_w / region.w) - (int)L->x;
    }
    const int reach = (int)L->h / 4 > 2 ? (int)L->h / 4 : 2;
    unsigned moved = 0;
    for (unsigned i = 1; i < n; ++i) {
        int best = e[i];
        unsigned best_ink = UINT32_MAX >> 1, best_d = UINT32_MAX >> 1;
        const int lo = e[i] - reach > e[i - 1] + 1 ? e[i] - reach : e[i - 1] + 1;
        const int hi = e[i] + reach < e[i + 1] - 1 ? e[i] + reach : e[i + 1] - 1;
        for (int x = lo; x <= hi; ++x) {
            if (x < 0 || x >= (int)L->w) continue;
            const unsigned d = (unsigned)(x > e[i] ? x - e[i] : e[i] - x);
            if (prof[x] < best_ink || (prof[x] == best_ink && d < best_d)) {
                best_ink = prof[x];
                best_d = d;
                best = x;
            }
        }
        if (best != e[i]) moved++;
        e[i] = best;
    }
    /* Outer edges: onto the ink when it is near (a stray speck far away is not the text). */
    if (s_scan_debug) fprintf(stderr, "  snap: %u of %u inner edges moved (line %ux%u@%u,%u)\n", moved, n - 1, L->w, L->h, L->x, L->y);
    if (abs(e[0] - ink_left) <= (int)L->h && ink_left < e[1]) e[0] = ink_left;
    if (abs(e[n] - (ink_right + 1)) <= (int)L->h && ink_right + 1 > e[n - 1]) e[n] = ink_right + 1;
    for (unsigned i = 0; i < n; ++i) {
        int x0 = e[i] < 0 ? 0 : e[i], x1 = e[i + 1] > (int)L->w ? (int)L->w : e[i + 1];
        if (x1 <= x0) x1 = x0 + 1;
        map_crop_box_to_screen(&tl->chars[i], L->x + (unsigned)x0, L->y, (unsigned)(x1 - x0), L->h, crop_w, crop_h,
                               region);
    }
}

/* The glyphs' own columns (core/layout/safir_fit.c). False keeps the older layouts below. */
static bool fit_char_boxes(SafirTextLine *tl, const int32_t *centre16, const uint8_t *gray, uint16_t crop_w,
                           const VocrLine *L, uint16_t crop_h, SafirRect region) {
    const unsigned n = tl->char_count;
    if (n == 0 || L->w > SAFIR_FIT_MAX_W || region.w == 0) return false;
    uint32_t cps[SAFIR_MAX_CHARS_PER_LINE];
    int32_t centre[SAFIR_MAX_CHARS_PER_LINE];
    SafirFitSpan f[SAFIR_MAX_CHARS_PER_LINE];
    for (unsigned i = 0; i < n; ++i) {
        cps[i] = tl->chars[i].codepoint;
        centre[i] = centre16[i] - (int32_t)L->x * 16;
    }
    if (!safir_fit_line(gray + (size_t)L->y * crop_w + L->x, crop_w, L->w, L->h, L->dark, cps, centre, n, 0, NULL, f))
        return false;
    for (unsigned i = 0; i < n; ++i) {
        map_crop_box_to_screen(&tl->chars[i], L->x + (unsigned)f[i].x0, L->y, (unsigned)(f[i].x1 - f[i].x0), L->h, crop_w,
                               crop_h, region);
        tl->glyph[i][0] = (int8_t)((f[i].g0 - f[i].x0) * (int)region.w / (int)crop_w);
        tl->glyph[i][1] = (int8_t)((f[i].g1 - f[i].x1) * (int)region.w / (int)crop_w);
    }
    return true;
}

/* How far a cell grid has drifted from the glyphs: the median distance between the grid's
 * inner character boundaries and the snapped ones, in hundredths of a cell. On fixed-pitch
 * text the two agree except at a few glyphs with gaps inside (…, ？, い), which the median
 * ignores; on a proportional font the grid walks off the glyphs along the line. */
static unsigned grid_drift(const SafirRect *grid, const SafirRect *snapped, unsigned n) {
    if (n < 3) return 0;
    unsigned d[SAFIR_MAX_CHARS_PER_LINE];
    unsigned m = 0;
    for (unsigned i = 1; i < n; ++i)
        d[m++] = (unsigned)abs((int)grid[i].x - (int)snapped[i].x);
    for (unsigned a = 1; a < m; ++a) /* insertion sort, m < 128 */
        for (unsigned b = a; b > 0 && d[b - 1] > d[b]; --b) { unsigned t = d[b]; d[b] = d[b - 1]; d[b - 1] = t; }
    unsigned widest = 1; /* a full cell: the widest grid box (half-width cells are half as wide) */
    for (unsigned i = 0; i < n; ++i) if (grid[i].w > widest) widest = grid[i].w;
    return d[m / 2] * 100u / widest;
}

/* Turns the greedy CTC path into per-character boxes. Each emitted character is a run
 * of identical non-blank frames; its box spans the midpoints to its neighbours' runs. */
static void emit_char_boxes(const SafirVocrContext *ctx, SafirTextLine *tl, const uint16_t *best,
                            unsigned frames, unsigned resized_w, const VocrLine *L,
                            uint16_t crop_w, uint16_t crop_h, SafirRect region, float conf, int32_t *centre16) {
    unsigned starts[SAFIR_MAX_CHARS_PER_LINE], ends[SAFIR_MAX_CHARS_PER_LINE];
    uint16_t classes[SAFIR_MAX_CHARS_PER_LINE];
    unsigned n = 0;
    for (unsigned f = 0; f < frames && n < SAFIR_MAX_CHARS_PER_LINE; ++f) {
        uint16_t c = best[f];
        if (c == 0 || (f > 0 && best[f - 1] == c)) continue;
        unsigned e = f + 1;
        while (e < frames && best[e] == c) e++;
        starts[n] = f;
        ends[n] = e;
        classes[n] = c;
        n++;
    }
    if (n == 0 || resized_w == 0) return;

    const unsigned stride = ctx->vm.stride;
    /* crop x of frame position p (in frames, may be fractional x2) */
#define FRAME_TO_X(p2) ((unsigned)(L->x + ((uint64_t)(p2) * stride * L->w) / (2ull * resized_w)))
    for (unsigned i = 0; i < n; ++i) {
        unsigned c2 = starts[i] + ends[i];                  /* 2 x run centre */
        unsigned left2, right2;
        if (i > 0) left2 = (c2 + starts[i - 1] + ends[i - 1]) / 2;
        else left2 = (c2 >= (ends[i] - starts[i]) + 2u * stride) ? c2 - ((ends[i] - starts[i]) + 2u * stride) : 0;
        if (i + 1 < n) right2 = (c2 + starts[i + 1] + ends[i + 1]) / 2;
        else right2 = c2 + (ends[i] - starts[i]) + 2u * stride;
        if (right2 > 2u * frames) right2 = 2u * frames;
        if (n == 1) { left2 = 0; right2 = 2u * frames; } /* single character: whole line */

        unsigned x0 = FRAME_TO_X(left2), x1 = FRAME_TO_X(right2);
        if (x0 < L->x) x0 = L->x;
        if (x1 > L->x + L->w) x1 = L->x + L->w;
        if (x1 <= x0) x1 = x0 + 1;

        unsigned len = 0;
        const char *ct = vocr_class_text(&ctx->vm, classes[i], &len);
        /* A class may spell more than one codepoint; split its box evenly. */
        uint32_t cps[8];
        unsigned ncp = 0;
        for (size_t off = 0; ct && off < len && ncp < 8;) {
            size_t k = utf8_decode_one(ct + off, len - off, &cps[ncp]);
            if (k == 0) break;
            off += k;
            ncp++;
        }
        for (unsigned k = 0; k < ncp && tl->char_count < SAFIR_MAX_CHARS_PER_LINE; ++k) {
            unsigned sx0 = x0 + (x1 - x0) * k / ncp;
            unsigned sx1 = x0 + (x1 - x0) * (k + 1) / ncp;
            /* About where it is, in 1/16 crop columns: the middle of its box, which evens out the
             * network's steps. A line's first and last box reach to the line's ends, so there it is
             * the place where the network saw the character. */
            centre16[tl->char_count] = ncp > 1 || (i > 0 && i + 1 < n)
                                           ? (int32_t)(sx0 + sx1) * 8
                                           : (int32_t)(L->x * 16u + ((uint64_t)c2 * 8u * stride * L->w) / resized_w);
            SafirCharBox *cb = &tl->chars[tl->char_count++];
            cb->codepoint = cps[k];
            cb->confidence = conf;
            map_crop_box_to_screen(cb, sx0, L->y, (sx1 > sx0) ? sx1 - sx0 : 1, L->h, crop_w, crop_h, region);
        }
    }
#undef FRAME_TO_X
}

/* Japanese text, not a HUD or background art: at least one kana/kanji letter, at least two
 * Japanese characters counting Japanese punctuation, and no more Latin/digits than kana and
 * kanji ("221/221", "701Coin", a lone "り" from foliage are dropped; "え？" is kept). */
static bool is_cjk_letter(uint32_t cp) {
    return (cp >= 0x3041 && cp <= 0x309F) || (cp >= 0x30A0 && cp <= 0x30FF) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0xF900 && cp <= 0xFAFF) || cp == 0x3005 || (cp >= 0xFF66 && cp <= 0xFF9D);
}
static bool is_cjk_punct(uint32_t cp) {
    return (cp >= 0x3000 && cp <= 0x303F) || (cp >= 0xFF01 && cp <= 0xFF0F) || (cp >= 0xFF1A && cp <= 0xFF20) ||
           cp == 0x2026 || cp == 0x2025 || cp == 0x2015 || cp == 0x301C;
}
static bool looks_like_japanese(const SafirTextLine *tl) {
    unsigned letters = 0, punct = 0, other = 0;
    for (uint16_t i = 0; i < tl->char_count; ++i) {
        uint32_t cp = tl->chars[i].codepoint;
        if (is_cjk_letter(cp)) letters++;
        else if (is_cjk_punct(cp)) punct++;
        else if (cp > 0x20) other++;
    }
    return letters >= 1 && letters + punct >= 2 && other <= letters;
}
static unsigned cjk_letter_count(const SafirTextLine *tl) {
    unsigned letters = 0;
    for (uint16_t i = 0; i < tl->char_count; ++i) letters += is_cjk_letter(tl->chars[i].codepoint) ? 1u : 0u;
    return letters;
}

static const float kMinLineConfidence = 0.6f;
/* Extra lines in a two-pass band (not the band's main line) need clearer evidence: dialogue
 * reads at >= 0.96, while art specks that pass the Japanese test score up to ~0.8. */
static const float kMinExtraLineConfidence = 0.9f;

/* Recognizes line L of the crop and appends it to out (unless filtered). */
static void finish_line(const SafirVocrContext *ctx, const uint8_t *gray_crop, uint16_t crop_w, uint16_t crop_h,
                        const VocrLine *L, SafirRect screen_region, SafirOcrResult *out_result, bool text_filter,
                        float min_conf, const uint16_t *best, unsigned frames, unsigned rw, float conf);

/* Lines whose body has run, waiting for one streamed head pass over all of them. */
static uint64_t (*s_clock_us)(void) = NULL;
static SafirOcrTimes s_times;

void safir_ocr_vocr_set_runner(SafirOcrRunner run, int workers) {
    s_runner = run;
    s_runner_workers = workers < 1 ? 1 : workers > SAFIR_OCR_MAX_WORKERS ? SAFIR_OCR_MAX_WORKERS : workers;
}
void safir_ocr_vocr_set_clock(uint64_t (*clock_us)(void)) { s_clock_us = clock_us; }
const SafirOcrTimes *safir_ocr_vocr_times(void) { return &s_times; }
static uint64_t clock_now(void) { return s_clock_us ? s_clock_us() : 0; }

typedef struct LineJob {
    VocrLine L;
    const uint8_t *px;
    uint16_t w, h;
    SafirRect screen;
    float min_conf;
    bool text_filter, ok;
    unsigned f0, frames, rw;
} LineJob;
typedef struct LineBatch {
    SafirOcrResult *out;
    LineJob job[SAFIR_MAX_LINES_PER_BOX];
    unsigned n, used;
} LineBatch;

/* The bodies of a batch: each job reads its own pixels and writes its own part of the queue, so
 * they can run at the same time, one VOCR arena per worker. */
typedef struct BodyRun {
    SafirVocrContext *ctx;
    vocr_ctx *vc[SAFIR_OCR_MAX_WORKERS];
    uint8_t order[SAFIR_MAX_LINES_PER_BOX]; /* longest line first */
} BodyRun;

static void run_body(void *user, int worker, int index) {
    BodyRun *r = (BodyRun *)user;
    SafirVocrContext *ctx = r->ctx;
    LineJob *j = &ctx->batch->job[r->order[index]];
    const vocr_model *bm = body_model(ctx);
    const unsigned K = bm->op[bm->n_ops - 1].k;
    QueueView v = queue_view(ctx);
    vocr_image im;
    im.pixels = j->px + (size_t)j->L.y * j->w + j->L.x;
    im.width = j->L.w;
    im.height = j->L.h;
    im.stride = j->w;
    im.format = VOCR_GREY8 | (j->L.dark ? VOCR_INVERT : 0);
    vocr_extra ex;
    memset(&ex, 0, sizeof(ex));
    ex.cap_frames = j->frames;
    ex.no_head = 1;
    ex.head_q16 = v.q16 + (size_t)j->f0 * K;
    ex.head_s16 = v.s16 + j->f0;
    char text[8];
    j->ok = vocr_run(r->vc[worker], &im, text, sizeof(text), &ex) == VOCR_OK && ex.frames == j->frames;
    j->rw = ex.width;
    if (!j->ok) { /* the head pass runs over the whole queue */
        memset(ex.head_q16, 0, (size_t)j->frames * K * sizeof(int16_t));
        for (unsigned f = 0; f < j->frames; ++f) ex.head_s16[f] = 0.0f;
    }
}

static void batch_bodies(SafirVocrContext *ctx, vocr_ctx *vc) {
    LineBatch *b = ctx->batch;
    BodyRun r;
    memset(&r, 0, sizeof(r));
    r.ctx = ctx;
    r.vc[0] = vc;
    for (unsigned i = 0; i < b->n; ++i) {
        unsigned k = i;
        for (; k > 0 && b->job[r.order[k - 1]].frames < b->job[i].frames; --k) r.order[k] = r.order[k - 1];
        r.order[k] = (uint8_t)i;
    }
    int workers = 1;
    vocr_ctx more[SAFIR_OCR_MAX_WORKERS - 1];
    const size_t mark = safir_pool_used(POOL_OCR_SCRATCH);
    if (s_runner) {
        vocr_opts o;
        real_engine_opts(&o);
        const size_t need = vocr_arena_bytes(body_model(ctx), &o);
        while (workers < s_runner_workers && workers < (int)b->n) {
            void *arena = safir_alloc(POOL_OCR_SCRATCH, need);
            if (!arena || vocr_init(&more[workers - 1], body_model(ctx), &o, arena, need) != VOCR_OK) break;
            r.vc[workers] = &more[workers - 1];
            ++workers;
        }
    }
    const uint64_t t0 = clock_now();
    if (workers > 1) {
        s_runner(run_body, &r, (int)b->n, workers);
    } else {
        for (unsigned i = 0; i < b->n; ++i) run_body(&r, 0, (int)i);
    }
    s_times.body_us += (uint32_t)(clock_now() - t0);
    if ((unsigned)workers > s_times.workers) s_times.workers = (unsigned)workers;
    safir_pool_rewind(POOL_OCR_SCRATCH, mark);
}

static void batch_flush(SafirVocrContext *ctx, vocr_ctx *vc) {
    LineBatch *b = ctx->batch;
    if (!b || b->n == 0) return;
    if (!front_ready(ctx)) {
        b->n = b->used = 0;
        return;
    }
    batch_bodies(ctx, vc);
    const uint64_t t0 = clock_now();
    unsigned line[SAFIR_MAX_LINES_PER_BOX + 1];
    for (unsigned i = 0; i < b->n; ++i) line[i] = b->job[i].f0;
    line[b->n] = b->used;
    const bool head_ok = head_pass(ctx, b->used, line);
    s_times.head_us += (uint32_t)(clock_now() - t0);
    s_times.lines += b->n;
    s_times.frames += b->used;
    s_times.batches++;
    if (head_ok) {
        QueueView v = queue_view(ctx);
        for (unsigned i = 0; i < b->n; ++i) {
            const LineJob *j = &b->job[i];
            if (!j->ok) continue;
            char text[SAFIR_MAX_CHARS_PER_LINE * 4 + 8];
            vocr_extra dx;
            memset(&dx, 0, sizeof(dx));
            int rc = vocr_head_decode(&ctx->vm, v.besti + j->f0, j->frames, v.tl + (size_t)j->f0 * STREAM_TOPK,
                                      STREAM_TOPK, text, sizeof(text), &dx);
            if (rc != VOCR_OK && rc != VOCR_E_TEXT) continue;
            if (b->out->line_count >= SAFIR_MAX_LINES_PER_BOX) break;
            finish_line(ctx, j->px, j->w, j->h, &j->L, j->screen, b->out, j->text_filter, j->min_conf,
                        v.besti + j->f0, j->frames < REAL_MAX_FRAMES ? j->frames : REAL_MAX_FRAMES, j->rw,
                        dx.conf_mean);
        }
    }
    b->n = 0;
    b->used = 0;
}

/* Puts one line into the batch; the network runs in batch_flush. A line is read exactly when the
 * sequential order would read it: when fewer than the maximum lines were kept before it. */
static void batch_add(SafirVocrContext *ctx, vocr_ctx *vc, const uint8_t *gray_crop, uint16_t crop_w,
                      uint16_t crop_h, const VocrLine *L, SafirRect screen_region, bool text_filter, float min_conf) {
    LineBatch *b = ctx->batch;
    if (b->out->line_count + b->n >= SAFIR_MAX_LINES_PER_BOX) batch_flush(ctx, vc);
    if (b->out->line_count >= SAFIR_MAX_LINES_PER_BOX) return;
    vocr_image im;
    im.pixels = gray_crop + (size_t)L->y * crop_w + L->x;
    im.width = L->w;
    im.height = L->h;
    im.stride = crop_w;
    im.format = VOCR_GREY8 | (L->dark ? VOCR_INVERT : 0);
    unsigned padded = 0; /* what vocr_run will report as frames x stride */
    if (vocr_preprocess(&ctx->vm, &im, NULL, 0, NULL, &padded) != VOCR_OK) return;
    const unsigned frames = padded / ctx->vm.stride;
    if (frames == 0 || frames > ctx->queue_frames) return;
    if (b->used + frames > ctx->queue_frames) {
        batch_flush(ctx, vc);
        if (b->out->line_count >= SAFIR_MAX_LINES_PER_BOX) return;
    }
    LineJob *j = &b->job[b->n++];
    memset(j, 0, sizeof(*j));
    j->L = *L;
    j->px = gray_crop;
    j->w = crop_w;
    j->h = crop_h;
    j->screen = screen_region;
    j->min_conf = min_conf;
    j->text_filter = text_filter;
    j->f0 = b->used;
    j->frames = frames;
    b->used += frames;
}

static void recognize_one_line(SafirVocrContext *ctx, vocr_ctx *vc, const uint8_t *gray_crop, uint16_t crop_w,
                               uint16_t crop_h, const VocrLine *L, SafirRect screen_region, SafirOcrResult *out_result,
                               bool text_filter, float min_conf) {
    if (L->w < 4 || L->h < 4) return;
    if (ctx->batch) {
        batch_add(ctx, vc, gray_crop, crop_w, crop_h, L, screen_region, text_filter, min_conf);
        return;
    }
    if (out_result->line_count >= SAFIR_MAX_LINES_PER_BOX) return;
    char text[SAFIR_MAX_CHARS_PER_LINE * 4 + 8];
    uint16_t best[REAL_MAX_FRAMES];
    unsigned frames = 0, rw = 0;
    float conf = 0.0f;
    if (!real_recognize_line(ctx, vc, gray_crop + (size_t)L->y * crop_w + L->x, L->w, L->h, crop_w,
                             (int)L->dark, text, sizeof(text), best, &frames, &rw, &conf)) {
        return;
    }
    if (frames > REAL_MAX_FRAMES) frames = REAL_MAX_FRAMES;
    finish_line(ctx, gray_crop, crop_w, crop_h, L, screen_region, out_result, text_filter, min_conf, best, frames,
                rw, conf);
}

static void finish_line(const SafirVocrContext *ctx, const uint8_t *gray_crop, uint16_t crop_w, uint16_t crop_h,
                        const VocrLine *L, SafirRect screen_region, SafirOcrResult *out_result, bool text_filter,
                        float min_conf, const uint16_t *best, unsigned frames, unsigned rw, float conf) {
    SafirTextLine *tl = &out_result->lines[out_result->line_count];
    tl->char_count = 0;
    tl->dhash = out_result->dhash;
    memset(tl->glyph, 0, sizeof(tl->glyph));
    int32_t centre16[SAFIR_MAX_CHARS_PER_LINE];
    emit_char_boxes(ctx, tl, best, frames, rw, L, crop_w, crop_h, screen_region, conf, centre16);
    /* Two layouts: a fixed-pitch cell grid (most VN text) and the CTC boxes snapped to the ink
     * gaps. The grid is kept unless it drifts from the snapped boxes by over a quarter cell
     * (a proportional font: the grid ends up a character off by the line's end). Static:
     * under the engine lock, like the rest of the scan scratch. */
    static SafirRect ctc_boxes[SAFIR_MAX_CHARS_PER_LINE], grid_boxes[SAFIR_MAX_CHARS_PER_LINE];
    for (uint16_t i = 0; i < tl->char_count; ++i) ctc_boxes[i] = tl->chars[i].screen_box;
    if (fit_char_boxes(tl, centre16, gray_crop, crop_w, L, crop_h, screen_region)) {
        /* every glyph has its own box */
    } else if (s_times.unfitted++, cell_layout_boxes(tl, gray_crop, crop_w, L, crop_h, screen_region)) {
        for (uint16_t i = 0; i < tl->char_count; ++i) {
            grid_boxes[i] = tl->chars[i].screen_box;
            tl->chars[i].screen_box = ctc_boxes[i];
        }
        snap_char_edges(tl, gray_crop, crop_w, L, crop_h, screen_region); /* tl: snapped boxes */
        for (uint16_t i = 0; i < tl->char_count; ++i) ctc_boxes[i] = tl->chars[i].screen_box;
        const unsigned drift = grid_drift(grid_boxes, ctc_boxes, tl->char_count);
        if (s_scan_debug) fprintf(stderr, "  boxes: grid drift %u%% of a cell%s\n", drift, drift > 25 ? ": snapped" : "");
        if (drift <= 25)
            for (uint16_t i = 0; i < tl->char_count; ++i) tl->chars[i].screen_box = grid_boxes[i];
    } else {
        snap_char_edges(tl, gray_crop, crop_w, L, crop_h, screen_region);
    }
    /* Dialogue reads at mean CTC confidence >= 0.96 on the fixtures; background art that
     * happens to look like two kana scores ~0.4. */
    /* Junk from HUD digits and art is short ("のウ1り" from "221/221" at 0.745); real short
     * lines (えっ？, はい。) read at >= 0.95. Short lines need the stricter threshold. */
    if (cjk_letter_count(tl) <= 4 && min_conf < kMinExtraLineConfidence) min_conf = kMinExtraLineConfidence;
    if (s_scan_debug) {
        char dbg[SAFIR_MAX_CHARS_PER_LINE * 4 + 8];
        safir_text_line_to_utf8(tl, dbg, sizeof(dbg));
        fprintf(stderr, "  line %ux%u@%u,%u in %ux%u crop: conf %.3f (min %.2f) jp=%d \"%s\"\n", L->w, L->h, L->x,
                L->y, crop_w, crop_h, conf, min_conf, (int)looks_like_japanese(tl), dbg);
    }
    if (tl->char_count > 0 && (!text_filter || (conf >= min_conf && looks_like_japanese(tl)))) {
        out_result->line_count++;
    }
}

static bool real_recognize(SafirVocrContext *ctx, const uint8_t *gray_crop, uint16_t crop_w, uint16_t crop_h,
                           SafirRect screen_region, SafirOcrResult *out_result, bool text_filter) {
    size_t mark = safir_pool_used(POOL_OCR_SCRATCH);

    /* 1. Find dialogue lines (polarity-agnostic; reports dark-on-light per line). */
    VocrLinesImage li;
    li.pixels = gray_crop;
    li.width = crop_w;
    li.height = crop_h;
    li.stride = crop_w;
    li.bpp = VOCR_LINES_GREY;
    VocrLineSet set;
    int rc = find_lines(&li, VOCR_TEXTSPOT6_SCALE1, &set); /* the crop is at half resolution */
    if (rc != VOCR_LINES_OK) {
        OCR_ERR("vocr_find_lines failed (%d)", rc);
        return false;
    }
    if (set.count == 0) {
        OCR_ERR("no text lines found in region");
        return false;
    }

    /* 2. Network arena, valid for this call only. */
    vocr_opts o;
    real_engine_opts(&o);
    size_t need = vocr_arena_bytes(body_model(ctx), &o);
    void *arena = safir_alloc(POOL_OCR_SCRATCH, need);
    if (!arena) {
        OCR_ERR("POOL_OCR_SCRATCH OOM: VOCR arena needs %zu B, free %zu B", need,
                safir_pool_capacity(POOL_OCR_SCRATCH) - safir_pool_used(POOL_OCR_SCRATCH));
        return false;
    }
    vocr_ctx vc;
    rc = vocr_init(&vc, body_model(ctx), &o, arena, need);
    if (rc != VOCR_OK) {
        safir_pool_rewind(POOL_OCR_SCRATCH, mark);
        OCR_ERR("vocr_init: %s", vocr_strerror(rc));
        return false;
    }

    /* 3. Recognize each line, top to bottom (with a streamed head: bodies first, one head pass). */
    LineBatch batch;
    if (ctx->split) {
        memset(&batch, 0, sizeof(batch));
        batch.out = out_result;
        ctx->batch = &batch;
    }
    char why[96];
    size_t why_len = 0;
    why[0] = '\0';
    for (unsigned l = 0; l < set.count && out_result->line_count < SAFIR_MAX_LINES_PER_BOX; ++l) {
        const VocrLine *L = &set.lines[l];
        if (why_len + 24 < sizeof(why)) {
            int w = snprintf(why + why_len, sizeof(why) - why_len, "%s%ux%u@%u,%u%s", l ? " " : "",
                             L->w, L->h, L->x, L->y, L->dark ? "d" : "");
            if (w > 0) why_len += (size_t)w;
        }
        recognize_one_line(ctx, &vc, gray_crop, crop_w, crop_h, L, screen_region, out_result, text_filter,
                           kMinLineConfidence);
    }
    if (ctx->batch) {
        batch_flush(ctx, &vc);
        ctx->batch = NULL;
    }

    safir_pool_rewind(POOL_OCR_SCRATCH, mark);
    if (out_result->line_count == 0) {
        /* line boxes are in 2x-crop pixels; "d" = dark text on a light background */
        OCR_ERR("%u lines found, none decoded: %s", set.count, why);
    }
    return out_result->line_count > 0;
}

static bool vocr_recognize(SafirOcrBackend *self,
                           const uint8_t *gray_crop,
                           uint16_t crop_w,
                           uint16_t crop_h,
                           SafirRect screen_region,
                           SafirOcrResult *out_result) {
    if (!self || !self->userdata || !gray_crop || !out_result || crop_w == 0 || crop_h == 0) {
        return false;
    }
    SafirVocrContext *ctx = (SafirVocrContext *)self->userdata;
    if (!ctx->real) {
        return placeholder_recognize(self, gray_crop, crop_w, crop_h, screen_region, out_result);
    }
    if (ctx->lent) {
        OCR_ERR("model memory is lent out (safir_ocr_vocr_restore_weights not called)");
        return false;
    }

    uint64_t current_dhash = safir_compute_dhash(gray_crop, crop_w, crop_h);
    if (ctx->cache && ctx->cache->valid &&
        safir_dhash_distance(current_dhash, ctx->cache->last_dhash) <= SAFIR_DHASH_SIMILAR_THRESHOLD) {
        memcpy(out_result, &ctx->cache->cached_result, sizeof(SafirOcrResult));
        out_result->dhash = current_dhash;
        out_result->cached = true;
        return true;
    }

    memset(out_result, 0, sizeof(SafirOcrResult));
    out_result->dhash = current_dhash;
    bool ok = real_recognize(ctx, gray_crop, crop_w, crop_h, screen_region, out_result, false);
    if (ok && ctx->cache) {
        memcpy(&ctx->cache->cached_result, out_result, sizeof(SafirOcrResult));
        ctx->cache->last_dhash = current_dhash;
        ctx->cache->valid = true;
    }
    return ok;
}

SafirOcrBackend *safir_ocr_vocr_create(const SafirOcrConfig *config) {
    SafirOcrBackend *backend = (SafirOcrBackend *)safir_alloc(POOL_OCR_WEIGHTS, sizeof(SafirOcrBackend));
    if (!backend) {
        return NULL;
    }

    SafirVocrContext *ctx = (SafirVocrContext *)safir_alloc(POOL_OCR_WEIGHTS, sizeof(SafirVocrContext));
    if (!ctx) {
        return NULL;
    }

    memset(ctx, 0, sizeof(SafirVocrContext));
    s_spot_ok = false; /* its blob was in POOL_OCR_WEIGHTS, which a new backend starts over */
    if (config) {
        ctx->config = *config;
    } else {
        ctx->config.decoder_mode = SAFIR_DECODER_GREEDY;
        ctx->config.beam_width = 4;
        ctx->config.min_confidence = 0.5f;
        ctx->config.use_dhash_cache = true;
    }

    if (ctx->config.use_dhash_cache) {
        ctx->cache = (SafirDhashCache *)safir_alloc(POOL_OCR_WEIGHTS, sizeof(SafirDhashCache));
        if (!ctx->cache) {
            return NULL;
        }
        memset(ctx->cache, 0, sizeof(*ctx->cache));
    }

    backend->name = "vocr_local";
    backend->init = backend_vocr_init;
    backend->recognize = vocr_recognize;
    backend->reset = vocr_reset;
    backend->userdata = ctx;

    return backend;
}

/* ------------------------------------------------------------------------- */
/* Two-pass scan: find lines at half resolution, read text blocks at full    */
/* ------------------------------------------------------------------------- */
/*
 * On a whole-screen scan everything used to run on the 2x-downsampled frame, so 18 px
 * game text became 9 px and VOCR (32 px line height) upscaled it 3.5x: one wrong kanji per
 * line on the console, and the two lines of a small speech box are only ~15 px apart.
 * Now pass 1 only FINDS lines on the half-resolution frame; nearby lines are grouped into
 * text blocks, and pass 2 decodes each block again from the same JPEG at full resolution
 * (when it fits the buffer and the text is small), so recognition sees the real pixels.
 * Needs no network weights, so it runs while the JPEG still occupies the lent model memory.
 */

void safir_scan_set_debug(bool on) { s_scan_debug = on; }

static inline uint32_t align16(uint32_t v) { return (v + 15u) & ~15u; }
#define ARRAY_LEN_C(a) (sizeof(a) / sizeof((a)[0]))

static size_t block_bytes(const SafirScanBlock *b) {
    return (size_t)((b->screen.w + b->scale - 1) / b->scale) * (size_t)((b->screen.h + b->scale - 1) / b->scale);
}

/* Target t (inside region) cut from `full`, the region decoded at full resolution (row stride
 * region.w): the same bytes safir_jpeg_crop_multi() would decode, rounding included. */
static void crop_from_full(const uint8_t *full, SafirRect region, const SafirJpegTarget *t) {
    const size_t fw = region.w, w = t->rect.w, h = t->rect.h;
    const uint8_t *src = full + (size_t)(t->rect.y - region.y) * fw + (size_t)(t->rect.x - region.x);
    if (t->scale == 1) {
        for (size_t y = 0; y < h; ++y) memcpy(t->out + y * w, src + y * fw, w);
        return;
    }
    const size_t ow = (w + 1) / 2, oh = (h + 1) / 2;
    memset(t->out, 0, ow * oh);
    for (size_t y = 0; y < h; ++y) {
        uint8_t *drow = t->out + (y >> 1) * ow;
        const uint8_t *srow = src + y * fw;
        for (size_t x = 0; x < w; ++x) {
            const uint32_t v = (uint32_t)drow[x >> 1] + ((srow[x] + 2u) >> 2);
            drow[x >> 1] = (uint8_t)(v > 255u ? 255u : v);
        }
    }
    if (w & 1)
        for (size_t y = 0; y < oh; ++y) {
            const uint32_t v = (uint32_t)t->out[y * ow + ow - 1] * 2u;
            t->out[y * ow + ow - 1] = (uint8_t)(v > 255u ? 255u : v);
        }
    if (h & 1)
        for (size_t x = 0; x < ow; ++x) {
            const uint32_t v = (uint32_t)t->out[(oh - 1) * ow + x] * 2u;
            t->out[(oh - 1) * ow + x] = (uint8_t)(v > 255u ? 255u : v);
        }
}

/* Where a scan's pixels come from: a JPEG, that JPEG's region already decoded (full), or a frame. */
typedef struct ScanSource {
    const uint8_t *jpeg;
    size_t jpeg_size;
    const uint8_t *full;
    SafirCropFn crop;
    void *user;
} ScanSource;

static int crop_targets(const ScanSource *src, SafirRect region, const SafirJpegTarget *t, size_t count) {
    if (src->crop) return src->crop(src->user, t, count);
    if (!src->full) return safir_jpeg_crop_multi(src->jpeg, src->jpeg_size, t, count);
    for (size_t i = 0; i < count; ++i) crop_from_full(src->full, region, &t[i]);
    return 0;
}

static int scan_prepare(const ScanSource *src, SafirRect region, uint8_t *buf, size_t buf_cap, bool half_ready,
                        SafirScanPlan *plan);

int safir_scan_prepare(const uint8_t *jpeg, size_t jpeg_size, SafirRect region, uint8_t *buf, size_t buf_cap,
                       bool half_ready, SafirScanPlan *plan) {
    if (!jpeg) return -1;
    const ScanSource src = { jpeg, jpeg_size, NULL, NULL, NULL };
    return scan_prepare(&src, region, buf, buf_cap, half_ready, plan);
}

int safir_scan_prepare_frame(SafirCropFn crop, void *user, SafirRect region, uint8_t *buf, size_t buf_cap,
                             bool half_ready, SafirScanPlan *plan) {
    if (!crop) return -1;
    const ScanSource src = { NULL, 0, NULL, crop, user };
    return scan_prepare(&src, region, buf, buf_cap, half_ready, plan);
}

int safir_scan_prepare_full(const uint8_t *jpeg, size_t jpeg_size, SafirRect region, uint8_t *buf, size_t buf_cap,
                            uint8_t *full, size_t full_cap, SafirScanPlan *plan) {
    if (!jpeg || !buf || !plan || !full || region.w < 8 || region.h < 8) return -1;
    if ((size_t)region.w * region.h > full_cap) return -3;
    if ((size_t)((region.w + 1) / 2) * ((region.h + 1) / 2) > buf_cap) return -2;
    const SafirJpegTarget whole = { region, 1, full };
    int rc = safir_jpeg_crop_multi(jpeg, jpeg_size, &whole, 1); /* the only JPEG pass */
    if (rc != 0) return rc;
    const SafirJpegTarget half = { region, 2, buf };
    crop_from_full(full, region, &half);
    const ScanSource src = { jpeg, jpeg_size, full, NULL, NULL };
    return scan_prepare(&src, region, buf, buf_cap, true, plan);
}

static int scan_prepare(const ScanSource *src, SafirRect region, uint8_t *buf, size_t buf_cap, bool half_ready,
                        SafirScanPlan *plan) {
    if (!buf || !plan || region.w < 8 || region.h < 8) return -1;
    memset(plan, 0, sizeof(*plan));
    s_times.prep_find_us = s_times.prep_decode_us = 0;
    uint64_t t0 = clock_now();
    const uint16_t hw = (uint16_t)((region.w + 1) / 2), hh = (uint16_t)((region.h + 1) / 2);
    if ((size_t)hw * hh > buf_cap) return -2;

    /* Pass 1: half-resolution frame, lines only. */
    if (!half_ready) {
        const SafirJpegTarget half = { region, 2, buf };
        int rc = src->crop ? src->crop(src->user, &half, 1)
                           : safir_jpeg_crop_gray(src->jpeg, src->jpeg_size, region, buf, NULL, NULL);
        if (rc != 0) return rc;
    }
    const bool inverted = safir_crop_auto_invert(buf, hw, hh);
    VocrLinesImage li = { buf, hw, hh, hw, VOCR_LINES_GREY };
    VocrLineSet set;
    int rc = find_lines(&li, VOCR_TEXTSPOT6_SCALE1, &set); /* half resolution */
    s_times.prep_find_us = (uint32_t)(clock_now() - t0);
    if (rc != VOCR_LINES_OK) return -4;
    plan->pass1_lines = (uint8_t)set.count;
    if (s_scan_debug) {
        for (unsigned i = 0; i < set.count; ++i)
            fprintf(stderr, "  pass1 line %u: %ux%u@%u,%u dark=%d\n", i, set.lines[i].w, set.lines[i].h, set.lines[i].x,
                    set.lines[i].y, set.lines[i].dark);
    }
    if (set.count == 0) return 0;

    /* Pass 1.5: at half resolution a patterned message panel can glue two dialogue lines and
     * the panel's stripes into one box too tall for a line (console 2026-11-05: 640x95, two
     * 30 px lines). Such tall, wide boxes are decoded once more at full resolution (rows
     * trimmed around their centre to fit buf, lowest box first: dialogue sits low), where the
     * finder separates the lines; the lines it finds replace the box. buf is free here: the
     * half-resolution frame is no longer needed. */
    VocrLine lines[VOCR_LINES_MAX * 2];
    unsigned nlines = 0;
    {
        int tall[VOCR_LINES_MAX];
        unsigned ntall = 0;
        for (unsigned i = 0; i < set.count; ++i) {
            const VocrLine *L = &set.lines[i];
            unsigned lh = L->h * 2u;
            /* > 112 px: also the console's 126 px box of that panel, which pass 2 read worse */
            if (lh > 112 && lh <= 400 && L->w >= 3u * L->h) tall[ntall++] = (int)i;
        }
        for (unsigned a = 1; a < ntall; ++a) /* lowest bottom edge first */
            for (unsigned c = a; c > 0 && set.lines[tall[c]].y + set.lines[tall[c]].h >
                                              set.lines[tall[c - 1]].y + set.lines[tall[c - 1]].h; --c) {
                int t = tall[c]; tall[c] = tall[c - 1]; tall[c - 1] = t;
            }
        SafirJpegTarget rt[VOCR_LINES_MAX];
        int rsrc[VOCR_LINES_MAX];
        unsigned nrt = 0;
        size_t used = 0;
        for (unsigned a = 0; a < ntall; ++a) {
            const VocrLine *L = &set.lines[tall[a]];
            int x0 = region.x + (int)L->x * 2 - 8, x1 = region.x + (int)(L->x + L->w) * 2 + 8;
            int y0 = region.y + (int)L->y * 2 - 8, y1 = region.y + (int)(L->y + L->h) * 2 + 8;
            if (x0 < region.x) x0 = region.x;
            if (x1 > region.x + region.w) x1 = region.x + region.w;
            if (y0 < region.y) y0 = region.y;
            if (y1 > region.y + region.h) y1 = region.y + region.h;
            size_t w = (size_t)(x1 - x0), rows = (size_t)(y1 - y0);
            size_t room = buf_cap > used ? (buf_cap - used) / w : 0;
            if (rows > room) { /* trim around the centre */
                if (room < 64) continue;
                int cut = (int)(rows - room);
                y0 += cut / 2;
                y1 = y0 + (int)room;
                rows = room;
            }
            rt[nrt].rect = safir_rect_make((uint16_t)x0, (uint16_t)y0, (uint16_t)w, (uint16_t)rows);
            rt[nrt].scale = 1;
            rt[nrt].out = buf + used;
            rsrc[nrt] = tall[a];
            used += align16((uint32_t)(w * rows));
            nrt++;
        }
        bool replaced[VOCR_LINES_MAX] = { false };
        if (nrt > 0 && crop_targets(src, region, rt, nrt) == 0) {
            for (unsigned a = 0; a < nrt; ++a) {
                const SafirRect R = rt[a].rect;
                uint8_t *px = rt[a].out;
                if (inverted) /* same polarity as the pass-1 frame */
                    for (size_t q = 0; q < (size_t)R.w * R.h; ++q) px[q] = (uint8_t)(255 - px[q]);
                VocrLinesImage li2 = { px, R.w, R.h, R.w, VOCR_LINES_GREY };
                VocrLineSet s2;
                if (find_lines(&li2, VOCR_TEXTSPOT6_SCALE2, &s2) == VOCR_LINES_OK && s2.count > 0) {
                    replaced[rsrc[a]] = true;
                    for (unsigned k = 0; k < s2.count && nlines < ARRAY_LEN_C(lines); ++k) {
                        const VocrLine *F = &s2.lines[k];
                        if (F->w < 8 || F->h < 8) continue;
                        VocrLine H; /* back to half-resolution units of the region */
                        H.x = (unsigned)((R.x + (int)F->x - region.x) / 2);
                        H.y = (unsigned)((R.y + (int)F->y - region.y) / 2);
                        H.w = (F->w + 1) / 2;
                        H.h = (F->h + 1) / 2;
                        H.dark = F->dark;
                        lines[nlines++] = H;
                        if (s_scan_debug)
                            fprintf(stderr, "  refined line: %ux%u@%u,%u (full res, from pass1 line %d)\n", F->w, F->h,
                                    R.x + F->x, R.y + F->y, rsrc[a]);
                    }
                }
            }
        }
        for (unsigned i = 0; i < set.count && nlines < ARRAY_LEN_C(lines); ++i)
            if (!replaced[i]) lines[nlines++] = set.lines[i];
    }

    /* One band per line (screen pixels), padded a little: the pass-1 box is accurate to a
     * half-resolution pixel. Lines taller than any dialogue line (textbox-sized detections)
     * and slivers are skipped; junk that survives is dropped by the text filter later. */
    const int rx1 = region.x + region.w, ry1 = region.y + region.h;
    for (unsigned i = 0; i < nlines && plan->count < SAFIR_SCAN_MAX_BLOCKS; ++i) {
        const VocrLine *L = &lines[i];
        int lh = (int)L->h * 2;
        if (L->w < 4 || L->h < 4 || lh > 160 || L->w < L->h) continue;
        int padx = lh / 3 > 4 ? lh / 3 : 4, pady = lh / 6 > 2 ? lh / 6 : 2;
        int x0 = region.x + (int)L->x * 2 - padx, y0 = region.y + (int)L->y * 2 - pady;
        int x1 = region.x + (int)(L->x + L->w) * 2 + padx, y1 = region.y + (int)(L->y + L->h) * 2 + pady;
        if (x0 < region.x) x0 = region.x;
        if (y0 < region.y) y0 = region.y;
        if (x1 > rx1) x1 = rx1;
        if (y1 > ry1) y1 = ry1;
        SafirScanBlock *b = &plan->blocks[plan->count++];
        b->screen = safir_rect_make((uint16_t)x0, (uint16_t)y0, (uint16_t)(x1 - x0), (uint16_t)(y1 - y0));
        /* Big text reads fine at half resolution, but a pass-1 box is often taller than its
         * text: small dialogue glued to a portrait or art beside it measured 78 px on the
         * console and was read at half resolution (9 px glyphs, lost). Only really tall boxes
         * go to half resolution; the fit loop below downgrades more if the buffer is short. */
        b->scale = lh < 128 ? 1 : 2;
        b->line_h = (uint16_t)lh;
        b->dark = (uint8_t)((L->dark != 0) != inverted); /* polarity of the real pixels */
    }

    /* Fit the buffer: downgrade the biggest full-resolution band until everything fits
     * (wide background rows go first, dialogue lines usually keep full resolution). */
    for (;;) {
        size_t total = 0;
        for (unsigned j = 0; j < plan->count; ++j) total += align16((uint32_t)block_bytes(&plan->blocks[j]));
        if (total <= buf_cap) break;
        int big = -1;
        for (unsigned j = 0; j < plan->count; ++j) {
            if (plan->blocks[j].scale == 1 && (big < 0 || block_bytes(&plan->blocks[j]) > block_bytes(&plan->blocks[big])))
                big = (int)j;
        }
        if (big >= 0) plan->blocks[big].scale = 2;
        else if (plan->count > 0) plan->count--;
        else break;
    }

    /* Pass 2: decode every band in one JPEG pass (overwrites the half-resolution frame). */
    SafirJpegTarget t[SAFIR_SCAN_MAX_BLOCKS];
    uint32_t off = 0;
    for (unsigned j = 0; j < plan->count; ++j) {
        SafirScanBlock *b = &plan->blocks[j];
        b->offset = off;
        b->w = (uint16_t)((b->screen.w + b->scale - 1) / b->scale);
        b->h = (uint16_t)((b->screen.h + b->scale - 1) / b->scale);
        t[j].rect = b->screen;
        t[j].scale = b->scale;
        t[j].out = buf + off;
        off += align16((uint32_t)block_bytes(b));
    }
    if (plan->count == 0) return 0;
    t0 = clock_now();
    rc = crop_targets(src, region, t, plan->count);
    s_times.prep_decode_us = (uint32_t)(clock_now() - t0);
    if (rc != 0) {
        plan->count = 0;
        return rc;
    }
    return 0;
}

/* Screen-pixel bounding box of a recognized line's characters. */
static SafirRect line_screen_rect(const SafirTextLine *tl) {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (uint16_t i = 0; i < tl->char_count; ++i) {
        const SafirRect *r = &tl->chars[i].screen_box;
        if (i == 0 || r->x < x0) x0 = r->x;
        if (i == 0 || r->y < y0) y0 = r->y;
        if (i == 0 || r->x + r->w > x1) x1 = r->x + r->w;
        if (i == 0 || r->y + r->h > y1) y1 = r->y + r->h;
    }
    return safir_rect_make((uint16_t)x0, (uint16_t)y0, (uint16_t)(x1 - x0), (uint16_t)(y1 - y0));
}

/*
 * Splits a found line at wide empty column gaps. The line finder can glue dialogue to the
 * character portrait beside it (console 2026-11-05: a 383x46 box from the portrait's frame
 * to the end of line 2). The glued box is too tall, so VOCR shrinks the 18 px glyphs, and the
 * frame reads as "「。". Ink is judged against the line's own background (median vs the
 * brightest/darkest 1%), so dim art behind a translucent box does not count. Gaps between
 * characters are a few px; a gap of half the box height or more separates pieces. Each piece
 * is re-found with the line finder (training-style box at its own height). Returns the
 * number of pieces written to out (0 = no split: read L as it is).
 */
static unsigned split_line_at_gaps(const uint8_t *px, uint16_t stride, const VocrLine *L, VocrLine *out, unsigned max) {
    if (L->w < 16 || L->h < 8 || max == 0) return 0;
    uint32_t hist[256];
    memset(hist, 0, sizeof(hist));
    for (unsigned y = 0; y < L->h; ++y) {
        const uint8_t *row = px + (size_t)(L->y + y) * stride + L->x;
        for (unsigned x = 0; x < L->w; ++x) hist[row[x]]++;
    }
    const uint32_t total = (uint32_t)L->w * L->h;
    int median = 0, ext = 0;
    uint32_t acc = 0;
    for (int v = 0; v < 256; ++v) { acc += hist[v]; if (acc * 2 >= total) { median = v; break; } }
    acc = 0;
    if (!L->dark) { for (int v = 255; v >= 0; --v) { acc += hist[v]; if (acc * 100 >= total) { ext = v; break; } } }
    else          { for (int v = 0; v < 256; ++v)  { acc += hist[v]; if (acc * 100 >= total) { ext = v; break; } } }
    int contrast = L->dark ? median - ext : ext - median;
    if (contrast < 32) return 0;
    const int thr = (median + ext) / 2;

    /* Column ink, then runs of ink columns joined across gaps narrower than gap_min. */
    const unsigned gap_min = L->h / 2 > 8 ? L->h / 2 : 8;
    unsigned seg0[8], seg1[8], nseg = 0;
    int last_ink = -1, start = -1;
    for (unsigned x = 0; x <= L->w; ++x) {
        unsigned ink = 0;
        if (x < L->w) {
            for (unsigned y = 0; y < L->h && ink < 2; ++y) {
                int p = px[(size_t)(L->y + y) * stride + L->x + x];
                if (L->dark ? p < thr : p > thr) ink++;
            }
        }
        if (ink >= 2) {
            if (start < 0) start = (int)x;
            else if ((int)x - last_ink > (int)gap_min) {
                if (nseg < 8) { seg0[nseg] = (unsigned)start; seg1[nseg] = (unsigned)last_ink; nseg++; }
                start = (int)x;
            }
            last_ink = (int)x;
        } else if (x == L->w && start >= 0) {
            if (nseg < 8) { seg0[nseg] = (unsigned)start; seg1[nseg] = (unsigned)last_ink; nseg++; }
        }
    }
    if (nseg < 2) return 0;

    /* Ink rows of each run. A comma or full stop leaves a gap of up to ~1 character after
     * it, so a gap alone is not enough: split only where it is >= 1.5x the text height, or
     * where the two sides have clearly different ink heights (a portrait beside text). */
    unsigned top[8], bot[8];
    for (unsigned s = 0; s < nseg; ++s) {
        top[s] = L->h; bot[s] = 0;
        for (unsigned y = 0; y < L->h; ++y) {
            const uint8_t *row = px + (size_t)(L->y + y) * stride + L->x;
            for (unsigned x = seg0[s]; x <= seg1[s]; ++x) {
                int p = row[x];
                if (L->dark ? p < thr : p > thr) { if (y < top[s]) top[s] = y; if (y > bot[s]) bot[s] = y; break; }
            }
        }
    }
    unsigned m = 0; /* merged run count */
    for (unsigned s = 1; s < nseg; ++s) {
        unsigned ha = bot[m] >= top[m] ? bot[m] - top[m] + 1 : 1, hb = bot[s] >= top[s] ? bot[s] - top[s] + 1 : 1;
        unsigned hmin = ha < hb ? ha : hb, hmax = ha < hb ? hb : ha;
        unsigned gap = seg0[s] - seg1[m] - 1;
        bool split = gap * 2 >= hmin * 3 || hmax * 10 > hmin * 14;
        if (split) {
            ++m;
            seg0[m] = seg0[s]; seg1[m] = seg1[s]; top[m] = top[s]; bot[m] = bot[s];
        } else {
            seg1[m] = seg1[s];
            if (top[s] < top[m]) top[m] = top[s];
            if (bot[s] > bot[m]) bot[m] = bot[s];
        }
    }
    nseg = m + 1;
    if (nseg < 2) return 0;

    unsigned n = 0;
    for (unsigned s = 0; s < nseg && n < max; ++s) {
        unsigned pad = L->h / 4;
        unsigned x0 = seg0[s] > pad ? seg0[s] - pad : 0;
        unsigned x1 = seg1[s] + 1 + pad < L->w ? seg1[s] + 1 + pad : L->w;
        if (x1 - x0 < 4) continue;
        VocrLine piece = { L->x + x0, L->y, x1 - x0, L->h, L->dark };
        size_t mark = safir_pool_used(POOL_OCR_SCRATCH);
        size_t need = vocr_lines_arena_bytes(piece.w, piece.h);
        void *arena = safir_alloc(POOL_OCR_SCRATCH, need);
        if (arena) {
            VocrLinesImage li = { px + (size_t)piece.y * stride + piece.x, piece.w, piece.h, stride, VOCR_LINES_GREY };
            VocrLineSet set;
            memset(&set, 0, sizeof(set));
            if (vocr_find_lines(&li, s_line_finder, arena, need, &set) == VOCR_LINES_OK) {
                int widest = -1;
                for (unsigned k = 0; k < set.count; ++k)
                    if (set.lines[k].w >= 4 && set.lines[k].h >= 4 && (widest < 0 || set.lines[k].w > set.lines[widest].w))
                        widest = (int)k;
                if (widest >= 0) {
                    const VocrLine *c = &set.lines[widest];
                    piece.x += c->x;
                    piece.y += c->y;
                    piece.w = c->w;
                    piece.h = c->h;
                }
            }
        }
        safir_pool_rewind(POOL_OCR_SCRATCH, mark);
        out[n++] = piece;
    }
    return n;
}

/* recognize_one_line, after splitting a glued line into its pieces. */
static void recognize_split(SafirVocrContext *ctx, vocr_ctx *vc, const uint8_t *px, uint16_t w, uint16_t h,
                            const VocrLine *L, SafirRect screen, SafirOcrResult *out, float min_conf) {
    VocrLine pieces[4];
    unsigned n = split_line_at_gaps(px, w, L, pieces, 4);
    if (s_scan_debug && n) fprintf(stderr, "  split %ux%u@%u,%u into %u pieces\n", L->w, L->h, L->x, L->y, n);
    if (n == 0) { recognize_one_line(ctx, vc, px, w, h, L, screen, out, true, min_conf); return; }
    for (unsigned k = 0; k < n && out->line_count < SAFIR_MAX_LINES_PER_BOX; ++k)
        recognize_one_line(ctx, vc, px, w, h, &pieces[k], screen, out, true, min_conf);
}

/* True when the overlap covers more than half of the smaller box. */
static bool rect_mostly_overlaps(SafirRect a, SafirRect b) {
    int ix = (a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w) - (a.x > b.x ? a.x : b.x);
    int iy = (a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h) - (a.y > b.y ? a.y : b.y);
    if (ix <= 0 || iy <= 0) return false;
    long inter = (long)ix * iy, sa = (long)a.w * a.h, sb = (long)b.w * b.h;
    long smaller = sa < sb ? sa : sb;
    return smaller > 0 && inter * 2 > smaller;
}

static bool is_kana_cp(uint32_t cp) { return cp >= 0x3041 && cp <= 0x30FF && cp != 0x30FB; }

static bool is_kanji_cp(uint32_t cp) {
    return (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF) || cp == 0x3005 /* 々 */;
}

/* True when line t has a kanji under screen column x. */
static bool kanji_under(const SafirTextLine *t, int x) {
    for (uint16_t i = 0; i < t->char_count; ++i) {
        const SafirRect *r = &t->chars[i].screen_box;
        if (x >= (int)r->x && x < (int)r->x + (int)r->w) return is_kanji_cp(t->chars[i].codepoint);
    }
    return false;
}

/* Height in screen pixels of the ink in screen rows [y0, y1) and columns [x0, x1), measured in
 * the plan band that holds them (0 when no band does). Ink: pixels far from the area's median
 * (the background), in rows with a few of them. */
static unsigned ink_height(const uint8_t *buf, const SafirScanPlan *plan, int x0, int x1, int y0, int y1) {
    for (unsigned j = 0; j < plan->count; ++j) {
        const SafirScanBlock *b = &plan->blocks[j];
        if (x0 < b->screen.x || y0 < b->screen.y || x1 > b->screen.x + b->screen.w || y1 > b->screen.y + b->screen.h)
            continue;
        const int s = b->scale ? b->scale : 1;
        const int bx0 = (x0 - b->screen.x) / s, bx1 = (x1 - b->screen.x) / s;
        const int by0 = (y0 - b->screen.y) / s, by1 = (y1 - b->screen.y) / s;
        if (bx1 <= bx0 || by1 <= by0 || bx1 > b->w || by1 > b->h) continue;
        const uint8_t *px = buf + b->offset;
        uint32_t hist[256];
        memset(hist, 0, sizeof(hist));
        for (int y = by0; y < by1; ++y)
            for (int x = bx0; x < bx1; ++x) hist[px[(size_t)y * b->w + x]]++;
        const uint32_t total = (uint32_t)((bx1 - bx0) * (by1 - by0));
        uint32_t acc = 0;
        int med = 0;
        while (med < 255 && (acc += hist[med]) * 2 < total) ++med;
        const int need = (bx1 - bx0) / 50 > 2 ? (bx1 - bx0) / 50 : 2;
        int first = -1, last = -1;
        for (int y = by0; y < by1; ++y) {
            int n = 0;
            for (int x = bx0; x < bx1; ++x) {
                const int d = (int)px[(size_t)y * b->w + x] - med;
                if (d > 64 || d < -64) ++n;
            }
            if (n >= need) {
                if (first < 0) first = y;
                last = y;
            }
        }
        return first < 0 ? 0u : (unsigned)((last - first + 1) * s);
    }
    return 0;
}

/* Furigana: the line finder reads the ruby over a line's kanji as a line of its own (きのう
 * over 昨日), which put readings into the word list. A line is dropped as furigana when it is
 * all kana, sits on the line below it (overlapping it, or a gap under 0.6 of that line's
 * height), its centre is over a kanji of that line, and its glyphs are small: the ink above
 * that line is at most 0.58 of that line's ink height (ruby is about half size; finder boxes
 * pad small text too much to compare them). A speaker's name above the dialogue is kept: it
 * has kanji, or near full-size glyphs, or sits further away. Lines are sorted top to bottom;
 * box[] are their screen rectangles; buf and plan hold the decoded bands. */
static void drop_furigana(SafirOcrResult *out, SafirRect *box, const uint8_t *buf, const SafirScanPlan *plan) {
    unsigned kept = 0;
    for (unsigned l = 0; l < out->line_count; ++l) {
        const SafirTextLine *t = &out->lines[l];
        bool kana = t->char_count > 0 && t->char_count <= 16;
        for (uint16_t i = 0; i < t->char_count && kana; ++i) kana = is_kana_cp(t->chars[i].codepoint);
        bool ruby = false;
        if (kana) {
            const SafirRect a = box[l];
            const int a_bottom = a.y + a.h, a_mid = a.x + a.w / 2;
            for (unsigned m = 0; m < out->line_count && !ruby; ++m) {
                if (m == l) continue;
                const SafirRect b = box[m];
                const int gap = (int)b.y - a_bottom;
                if (!(b.y > a.y && gap * 10 <= (int)b.h * 6 && gap * 3 >= -2 * (int)a.h &&
                      kanji_under(&out->lines[m], a_mid)))
                    continue;
                const int top_end = (int)b.y < a_bottom ? (int)b.y : a_bottom; /* rows above line m only */
                const unsigned ink_a = ink_height(buf, plan, a.x, a.x + a.w, a.y, top_end);
                const unsigned ink_b = ink_height(buf, plan, b.x, b.x + b.w, b.y, b.y + b.h);
                ruby = ink_a > 0 && ink_b > 0 && ink_a * 100 <= ink_b * 58;
                if (s_scan_debug)
                    fprintf(stderr, "  line %u over line %u: ink %u vs %u px%s\n", l, m, ink_a, ink_b,
                            ruby ? ": furigana, dropped" : "");
            }
        }
        if (ruby) continue;
        if (kept != l) { out->lines[kept] = out->lines[l]; box[kept] = box[l]; }
        kept++;
    }
    out->line_count = (uint16_t)kept;
}

bool safir_ocr_vocr_recognize_plan(SafirOcrBackend *backend, const uint8_t *buf, const SafirScanPlan *plan,
                                   SafirOcrResult *out) {
    if (!backend || !backend->userdata || !buf || !plan || !out) return false;
    SafirVocrContext *ctx = (SafirVocrContext *)backend->userdata;
    memset(out, 0, sizeof(*out));
    s_times.find_us = s_times.body_us = s_times.head_us = 0;
    s_times.lines = s_times.frames = s_times.batches = s_times.workers = s_times.unfitted = 0;
    if (!ctx->real) { OCR_ERR("two-pass scan needs the real model"); return false; }
    if (ctx->lent) { OCR_ERR("model memory is lent out (safir_ocr_vocr_restore_weights not called)"); return false; }
    if (plan->count == 0) {
        OCR_ERR("no text lines found (%u candidate lines)", (unsigned)plan->pass1_lines);
        return false;
    }
    vocr_opts o;
    real_engine_opts(&o);
    size_t need = vocr_arena_bytes(body_model(ctx), &o);
    size_t mark = safir_pool_used(POOL_OCR_SCRATCH);
    void *arena = safir_alloc(POOL_OCR_SCRATCH, need);
    if (!arena) {
        OCR_ERR("POOL_OCR_SCRATCH OOM: VOCR arena needs %zu B", need);
        return false;
    }
    vocr_ctx vc;
    if (vocr_init(&vc, body_model(ctx), &o, arena, need) != VOCR_OK) {
        safir_pool_rewind(POOL_OCR_SCRATCH, mark);
        OCR_ERR("vocr_init failed");
        return false;
    }
    /* Each band holds a pass-1 line box plus a margin. Find lines again at the band's own
     * resolution (precise, training-style crop boxes). The main line is the one nearest the
     * band's centre (fallback: the whole band). Other lines lying fully inside the band are
     * read too, with a stricter filter: pass 1 can glue a dialogue line to the portrait or
     * art beside it, and then the band's centre is the art (console 2026-11-05: line 2 of
     * a speech box was lost this way). Lines clipped by the band edge belong to a neighbour.
     * With a streamed head, the bodies of the lines run first and one head pass reads them all. */
    LineBatch batch;
    if (ctx->split) {
        memset(&batch, 0, sizeof(batch));
        batch.out = out;
        ctx->batch = &batch;
    }
    for (unsigned j = 0; j < plan->count && out->line_count < SAFIR_MAX_LINES_PER_BOX; ++j) {
        const SafirScanBlock *b = &plan->blocks[j];
        const uint8_t *px = buf + b->offset;
        VocrLine cand[VOCR_LINES_MAX];
        unsigned ncand = 0;
        {
            /* a band decoded at full resolution is read halved by the spotter, one at half resolution as it is */
            VocrLinesImage li = { px, b->w, b->h, b->w, VOCR_LINES_GREY };
            VocrLineSet set;
            const unsigned sf = b->screen.w > b->w ? VOCR_TEXTSPOT6_SCALE1 : VOCR_TEXTSPOT6_SCALE2;
            const uint64_t t0 = clock_now();
            const int frc = find_lines(&li, sf, &set);
            s_times.find_us += (uint32_t)(clock_now() - t0);
            if (frc == VOCR_LINES_OK) {
                for (unsigned k = 0; k < set.count; ++k)
                    if (set.lines[k].w >= 4 && set.lines[k].h >= 4) cand[ncand++] = set.lines[k];
            }
        }

        const int cy = (int)b->h / 2;
        int best = -1, best_d = 0;
        for (unsigned k = 0; k < ncand; ++k) {
            int mid = (int)(cand[k].y + cand[k].h / 2);
            int d = mid > cy ? mid - cy : cy - mid;
            if (best < 0 || d < best_d) { best = (int)k; best_d = d; }
        }
        VocrLine L;
        if (best >= 0 && best_d * 3 <= (int)b->h) {
            L = cand[best];
        } else {
            best = -1;
            memset(&L, 0, sizeof(L));
            L.w = b->w;
            L.h = b->h;
            L.dark = b->dark;
        }
        recognize_split(ctx, &vc, px, b->w, b->h, &L, b->screen, out, kMinLineConfidence);

        for (unsigned k = 0; k < ncand && out->line_count < SAFIR_MAX_LINES_PER_BOX; ++k) {
            if ((int)k == best) continue;
            const VocrLine *c = &cand[k];
            if (c->y <= 1 || (int)(c->y + c->h) >= (int)b->h - 1) continue;                   /* clipped */
            /* Overlaps the main line. Finder boxes are generous (63 px for 30 px glyphs), so the
             * boxes of two adjacent lines can share a few rows (console 2026-11-05: line 1 of a
             * two-line panel was skipped over a 6-row overlap); only a real overlap counts. */
            if (best >= 0) {
                int ov = (int)(c->y + c->h < L.y + L.h ? c->y + c->h : L.y + L.h) - (int)(c->y > L.y ? c->y : L.y);
                int hmin = (int)(c->h < L.h ? c->h : L.h);
                if (ov * 3 > hmin) continue;
            }
            recognize_split(ctx, &vc, px, b->w, b->h, c, b->screen, out, kMinExtraLineConfidence);
        }
    }
    if (ctx->batch) {
        batch_flush(ctx, &vc);
        ctx->batch = NULL;
    }
    safir_pool_rewind(POOL_OCR_SCRATCH, mark);

    /* Bands overlap: drop a line that mostly covers one already kept, then order top to
     * bottom (extra lines can come out of order). */
    {
        SafirRect box[SAFIR_MAX_LINES_PER_BOX];
        for (unsigned l = 0; l < out->line_count; ++l) box[l] = line_screen_rect(&out->lines[l]);
        unsigned kept = 0;
        for (unsigned l = 0; l < out->line_count; ++l) {
            bool dup = false;
            for (unsigned m = 0; m < kept && !dup; ++m) dup = rect_mostly_overlaps(box[l], box[m]);
            if (dup) continue;
            if (kept != l) { out->lines[kept] = out->lines[l]; box[kept] = box[l]; }
            kept++;
        }
        out->line_count = (uint16_t)kept;
        for (unsigned l = 1; l < out->line_count; ++l) {
            for (unsigned m = l; m > 0 && box[m].y < box[m - 1].y; --m) {
                SafirTextLine t = out->lines[m]; out->lines[m] = out->lines[m - 1]; out->lines[m - 1] = t;
                SafirRect r = box[m]; box[m] = box[m - 1]; box[m - 1] = r;
            }
        }
        drop_furigana(out, box, buf, plan);
    }
    if (out->line_count == 0) {
        OCR_ERR("%u blocks, no Japanese text in them", (unsigned)plan->count);
        return false;
    }
    return true;
}
