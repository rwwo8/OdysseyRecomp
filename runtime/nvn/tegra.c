// Tegra X1 block-linear layout. A GOB is 64 bytes x 8 rows; blocks stack GOBs vertically
// (block height) and in depth (block depth). Levels shrink their block height as they shrink.
#include "tegra.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static uint32_t div_up(uint32_t a, uint32_t b) { return (a + b - 1) / b; }
static uint64_t align_up(uint64_t a, uint64_t b) { return (a + b - 1) / b * b; }

uint32_t tegra_default_block_height_log2(uint32_t height_in_blocks) {
    uint32_t gobs = div_up(height_in_blocks, 8);
    uint32_t log2 = 0;
    while ((1u << log2) < gobs && log2 < 4) log2++;
    return log2;
}

static uint32_t block_depth_for(uint32_t depth) {
    uint32_t log2 = 0;
    while ((1u << log2) < depth && log2 < 5) log2++;
    return log2;
}

void tegra_layout_init(TexLayout *t) {
    uint32_t hb = div_up(t->height, t->fmt->bh);
    t->block_height_log2 = tegra_default_block_height_log2(hb);
    t->block_depth_log2 = t->depth > 1 ? block_depth_for(t->depth) : 0;
}

// Block height shrinks with the level so a block never exceeds the level height.
static uint32_t level_block_height(uint32_t bh_log2, uint32_t hb) {
    while (bh_log2 > 0 && (8u << (bh_log2 - 1)) >= hb) bh_log2--;
    return bh_log2;
}

static uint32_t level_block_depth(uint32_t bd_log2, uint32_t d) {
    while (bd_log2 > 0 && (1u << (bd_log2 - 1)) >= d) bd_log2--;
    return bd_log2;
}

static uint64_t level_size(const TexLayout *t, uint32_t level, LevelLayout *out) {
    uint32_t w = t->width >> level, h = t->height >> level, d = t->depth >> level;
    if (!w) w = 1;
    if (!h) h = 1;
    if (!d) d = 1;
    uint32_t wb = div_up(w, t->fmt->bw), hb = div_up(h, t->fmt->bh);
    uint32_t bh = level_block_height(t->block_height_log2, hb);
    uint32_t bd = level_block_depth(t->block_depth_log2, d);
    uint32_t gob_rows = 8u << bh, gob_depth = 1u << bd;
    uint64_t width_gobs = div_up(wb * t->fmt->bpb, 64);
    uint64_t size = width_gobs * 512 * (1u << bh) * (1u << bd) * div_up(hb, gob_rows) * div_up(d, gob_depth);
    if (out) {
        out->w = w; out->h = h; out->d = d;
        out->wb = wb; out->hb = hb;
        out->block_height_log2 = bh;
        out->block_depth_log2 = bd;
    }
    return size;
}

LevelLayout tegra_level(const TexLayout *t, uint32_t level) {
    LevelLayout l = {0};
    uint64_t off = 0;
    for (uint32_t i = 0; i < level; i++) off += level_size(t, i, NULL);
    level_size(t, level, &l);
    l.offset = off;
    return l;
}

uint64_t tegra_layer_size(const TexLayout *t) {
    uint64_t size = 0;
    for (uint32_t i = 0; i < t->levels; i++) size += level_size(t, i, NULL);
    if (t->layers > 1) {
        // layers are aligned to the level-0 block size
        uint32_t bh = t->block_height_log2;
        size = align_up(size, 512ull << bh);
    }
    return size;
}

uint64_t tegra_total_size(const TexLayout *t) {
    return tegra_layer_size(t) * (t->layers ? t->layers : 1);
}

// Offset of byte (x bytes, y rows, z slices) within a block-linear surface.
static inline uint64_t gob_offset(uint32_t xb, uint32_t y, uint32_t z, uint32_t width_gobs, uint32_t bh_log2,
                                  uint32_t bd_log2, uint64_t slice_blocks_rows) {
    uint32_t gob_x = xb >> 6, gob_y = y >> 3;
    uint32_t block_y = gob_y >> bh_log2, gob_in_block_y = gob_y & ((1u << bh_log2) - 1);
    uint32_t block_z = z >> bd_log2, z_in_block = z & ((1u << bd_log2) - 1);
    uint64_t block_size = 512ull << (bh_log2 + bd_log2);
    uint64_t off = ((uint64_t)block_z * slice_blocks_rows + block_y) * width_gobs * block_size;
    off += (uint64_t)gob_x * block_size;
    off += ((uint64_t)z_in_block << bh_log2 | gob_in_block_y) * 512;
    // within the GOB: 64x8 bytes arranged in 16-byte sectors
    uint32_t xi = xb & 63, yi = y & 7;
    off += ((xi >> 5) << 8) | ((yi >> 1) << 6) | (((xi >> 4) & 1) << 5) | ((yi & 1) << 4) | (xi & 0x0F);
    return off;
}

// A GOB (64 bytes x 8 rows, 512 bytes) at a time: the GOB's address once, then its 8 rows of four 16-byte sectors.
// The per-sector gob_offset below cost ~1.4 GB/s - 42 ms for the 61 MB of textures at the opening's first frame on
// four cores; the same sectors are read and written (edges included), so the result is byte-identical.
typedef struct {
    const uint8_t *src;
    uint8_t *dst;
    uint32_t wb, hb, d, bpb, bh_log2, bd_log2;
    bool to_linear;
} Surf;

// GOB rows [r0, r1) of the surface: row r = slice r / rows_per_slice, pixel rows from (r % rows_per_slice) * 8
static void copy_gob_rows(const Surf *f, uint32_t r0, uint32_t r1) {
    uint32_t row_bytes = f->wb * f->bpb;
    uint32_t width_gobs = (row_bytes + 63) / 64;
    uint32_t gob_rows = 8u << f->bh_log2;
    uint64_t blocks_rows = (f->hb + gob_rows - 1) / gob_rows;
    uint64_t block_size = 512ull << (f->bh_log2 + f->bd_log2);
    uint32_t per_slice = (f->hb + 7) / 8;
    static const uint16_t sector[4] = {0, 32, 256, 288};  // (x 0 / 16 / 32 / 48 within the GOB)
    for (uint32_t r = r0; r < r1; r++) {
        uint32_t z = r / per_slice, y0 = (r % per_slice) * 8;
        uint32_t block_z = z >> f->bd_log2, z_in_block = z & ((1u << f->bd_log2) - 1);
        uint32_t gob_y = y0 >> 3, block_y = gob_y >> f->bh_log2, gob_in_block_y = gob_y & ((1u << f->bh_log2) - 1);
        uint64_t row_base = ((uint64_t)block_z * blocks_rows + block_y) * width_gobs * block_size +
                            ((uint64_t)z_in_block << f->bh_log2 | gob_in_block_y) * 512;
        uint32_t ny = f->hb - y0 < 8 ? f->hb - y0 : 8;
        uint8_t *lin0 = f->dst + ((uint64_t)z * f->hb + y0) * row_bytes;
        const uint8_t *lsrc0 = f->src + ((uint64_t)z * f->hb + y0) * row_bytes;
        for (uint32_t gx = 0; gx < width_gobs; gx++) {
            uint64_t gob = row_base + (uint64_t)gx * block_size;
            uint32_t x0 = gx * 64, nx = row_bytes - x0 < 64 ? row_bytes - x0 : 64;
            for (uint32_t yi = 0; yi < ny; yi++) {
                uint64_t g = gob + (((yi >> 1) << 6) | ((yi & 1) << 4));
                uint64_t l = (uint64_t)yi * row_bytes + x0;
                if (nx == 64) {
                    if (f->to_linear) {
                        memcpy(lin0 + l, f->src + g, 16);
                        memcpy(lin0 + l + 16, f->src + g + 32, 16);
                        memcpy(lin0 + l + 32, f->src + g + 256, 16);
                        memcpy(lin0 + l + 48, f->src + g + 288, 16);
                    } else {
                        memcpy(f->dst + g, lsrc0 + l, 16);
                        memcpy(f->dst + g + 32, lsrc0 + l + 16, 16);
                        memcpy(f->dst + g + 256, lsrc0 + l + 32, 16);
                        memcpy(f->dst + g + 288, lsrc0 + l + 48, 16);
                    }
                    continue;
                }
                for (uint32_t xs = 0; xs < nx; xs += 16) {
                    uint32_t n = nx - xs < 16 ? nx - xs : 16;
                    if (f->to_linear) memcpy(lin0 + l + xs, f->src + g + sector[xs >> 4], n);
                    else memcpy(f->dst + g + sector[xs >> 4], lsrc0 + l + xs, n);
                }
            }
        }
    }
}

// Large surfaces are shared out by GOB rows among a few worker threads (and the caller): a scene's first frame
// uploads tens of MB of new textures (61 MB at the opening's), while most cores wait. ODYSSEY_DESWIZZLE_THREADS=<n>
// (default: logical processors / 4, 1-3; 0: none).
#define DESW_CHUNK 8  // GOB rows a worker takes at a time
typedef struct {
    Surf f;
    uint32_t rows;
    _Atomic uint32_t next;  // the next GOB row to take (each job its own: a worker that wakes late finds the job gone)
} DwJob;
static pthread_mutex_t dw_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dw_cv = PTHREAD_COND_INITIALIZER, dw_done_cv = PTHREAD_COND_INITIALIZER;
static DwJob *dw_job;  // (on the caller's stack: workers join it only while it's set, and the caller waits for them)
static uint32_t dw_busy;
static uint64_t dw_gen;
static pthread_mutex_t dw_call = PTHREAD_MUTEX_INITIALIZER;  // (one parallel copy at a time)

static void dw_work(DwJob *j) {
    for (;;) {
        uint32_t r = atomic_fetch_add(&j->next, DESW_CHUNK);
        if (r >= j->rows) break;
        copy_gob_rows(&j->f, r, r + DESW_CHUNK < j->rows ? r + DESW_CHUNK : j->rows);
    }
}
static void *dw_thread(void *arg) {
    (void)arg;
    uint64_t seen = 0;
    pthread_mutex_lock(&dw_mx);
    for (;;) {
        while (dw_gen == seen) pthread_cond_wait(&dw_cv, &dw_mx);
        seen = dw_gen;
        DwJob *j = dw_job;
        if (!j) continue;  // (finished before this worker woke)
        dw_busy++;
        pthread_mutex_unlock(&dw_mx);
        dw_work(j);
        pthread_mutex_lock(&dw_mx);
        if (--dw_busy == 0) pthread_cond_broadcast(&dw_done_cv);
    }
    return NULL;
}
static int dw_threads(void) {
    static int n = -1;
    if (n < 0) {
        const char *e = getenv("ODYSSEY_DESWIZZLE_THREADS");
        extern int SDL_GetNumLogicalCPUCores(void);
        long cpus = SDL_GetNumLogicalCPUCores();
        n = e ? atoi(e) : (int)(cpus / 4);
        if (n > 3) n = 3;
        if (n < 0) n = 0;
        for (int i = 0; i < n; i++) {
            pthread_t t;
            if (pthread_create(&t, NULL, dw_thread, NULL) == 0) pthread_detach(t);
        }
    }
    return n;
}

static void copy_surface_gobs(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                              uint32_t bh_log2, uint32_t bd_log2, bool to_linear) {
    Surf f = {src, dst, wb, hb, d, bpb, bh_log2, bd_log2, to_linear};
    uint32_t rows = ((hb + 7) / 8) * d;
    if ((uint64_t)wb * bpb * hb * d < (256u << 10) || rows < 2 * DESW_CHUNK || !dw_threads() || pthread_mutex_trylock(&dw_call)) {
        copy_gob_rows(&f, 0, rows);
        return;
    }
    DwJob j = {.f = f, .rows = rows};
    pthread_mutex_lock(&dw_mx);
    dw_job = &j, dw_gen++;
    pthread_cond_broadcast(&dw_cv);
    pthread_mutex_unlock(&dw_mx);
    dw_work(&j);
    pthread_mutex_lock(&dw_mx);
    dw_job = NULL;  // (no one joins any more; those who did are counted in dw_busy)
    while (dw_busy) pthread_cond_wait(&dw_done_cv, &dw_mx);
    pthread_mutex_unlock(&dw_mx);
    pthread_mutex_unlock(&dw_call);
}

static void copy_surface(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                         uint32_t bh_log2, uint32_t bd_log2, bool to_linear) {
    static int old = -1;
    if (old < 0) old = getenv("ODYSSEY_OLD_DESWIZZLE") != NULL;
    if (!old) {
        copy_surface_gobs(src, dst, wb, hb, d, bpb, bh_log2, bd_log2, to_linear);
        return;
    }
    uint32_t row_bytes = wb * bpb;
    uint32_t width_gobs = (row_bytes + 63) / 64;
    uint32_t gob_rows = 8u << bh_log2;
    uint64_t blocks_rows = (hb + gob_rows - 1) / gob_rows;
    for (uint32_t z = 0; z < d; z++) {
        for (uint32_t y = 0; y < hb; y++) {
            uint8_t *lin = dst + ((uint64_t)z * hb + y) * row_bytes;
            const uint8_t *lin_src = src + ((uint64_t)z * hb + y) * row_bytes;
            // 16-byte runs are contiguous in both layouts
            for (uint32_t x = 0; x < row_bytes; x += 16) {
                uint32_t n = row_bytes - x < 16 ? row_bytes - x : 16;
                uint64_t o = gob_offset(x, y, z, width_gobs, bh_log2, bd_log2, blocks_rows);
                if (to_linear) memcpy(lin + x, src + o, n);
                else memcpy(dst + o, lin_src + x, n);
            }
        }
    }
}

void tegra_deswizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                     uint32_t bh_log2, uint32_t bd_log2) {
    copy_surface(src, dst, wb, hb, d, bpb, bh_log2, bd_log2, true);
}

void tegra_swizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                   uint32_t bh_log2, uint32_t bd_log2) {
    copy_surface(src, dst, wb, hb, d, bpb, bh_log2, bd_log2, false);
}
