// The game's SZS (Yaz0) decompressors, natively (docs/notes/cutscenes-2026-12-11.md). Its loading threads unpack every
// archive with them; recompiled, they took a loading thread's whole time while a cutscene or a stage started, and on a
// PC with few cores that time came out of the game's own frame (frames of 50-90 ms on four slow cores). Same results
// as the game's: sead's SZSDecompressor (OdysseyDecomp lib/sead, seadSZSDecompressor.cpp), checked against Ghidra's
// reading of 1.0.0 (7000b732f0, 7000b63808). Guest addresses are host addresses (the guest window is mapped 1:1).
// tools/gen.py replaces the two bodies with these (runtime/hle/hle_symbols.txt).
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../rt.h"

// s32 decodeSZSNxAsm64_(void *dst, const void *src): a whole Yaz0 file (16-byte header: "Yaz0", size big-endian), no
// checks; returns the size
void hle__Z17decodeSZSNxAsm64_PvPKv(Cpu *c) {
    uint8_t *d = (uint8_t *)(uintptr_t)c->x[0];
    const uint8_t *s = (const uint8_t *)(uintptr_t)c->x[1];
    uint32_t size = (uint32_t)s[4] << 24 | (uint32_t)s[5] << 16 | (uint32_t)s[6] << 8 | s[7];
    uint32_t left = size;
    s += 16;
    unsigned mask = 0, flags = 0;
    while (left) {
        mask >>= 1;
        if (!mask) { flags = *s++; mask = 0x80; }
        if (flags & mask) {  // a literal byte
            *d++ = *s++;
            left--;
            continue;
        }
        uint32_t v = (uint32_t)s[0] << 8 | s[1];
        s += 2;
        uint32_t n = v >> 12, dist = (v & 0xFFF) + 1;
        n = n ? n + 2 : (uint32_t)*s++ + 0x12;
        left -= n;  // (as the game's: a stream that runs past its size isn't checked)
        const uint8_t *from = d - dist;
        if (dist >= n) { memcpy(d, from, n); d += n; }
        else while (n--) *d++ = *from++;  // (overlapping: a run)
    }
    c->x[0] = size;
}

// s32 sead::SZSDecompressor::streamDecomp(DecompContext *, const void *src, u32 srcSize): a piece of a file at a time
typedef struct {
    uint8_t *destp;
    int32_t destCount, forceDestCount;
    uint8_t flagMask, flags, packHigh, pad_;
    int32_t step;  // 0 normal, 1 short, 2 long
    uint16_t lzOffset;
    uint8_t headerSize;
} SzsContext;
_Static_assert(offsetof(SzsContext, step) == 0x14 && offsetof(SzsContext, lzOffset) == 0x18 &&
               offsetof(SzsContext, headerSize) == 0x1a, "sead::SZSDecompressor::DecompContext");

static int32_t read_header(SzsContext *x, const uint8_t *src, uint32_t n) {
    int32_t len = 0;
    while (x->headerSize != 0) {
        x->headerSize -= 1;
        if (x->headerSize == 0xF) { if (*src != 0x59) return -1; }
        else if (x->headerSize == 0xE) { if (*src != 0x61) return -1; }
        else if (x->headerSize == 0xD) { if (*src != 0x7A) return -1; }
        else if (x->headerSize == 0xC) { if (*src != 0x30) return -1; }
        else if (7 < x->headerSize) x->destCount |= (int32_t)((uint32_t)*src << (x->headerSize - 8) * 8);
        src++;
        len += 1;
        if (--n == 0 && x->headerSize != 0) return len;
    }
    if (x->forceDestCount < 1) return len;
    if (x->destCount <= x->forceDestCount) return len;
    x->destCount = x->forceDestCount;
    return len;
}

static int copy(SzsContext *x, uint32_t n) {
    if ((uint32_t)x->destCount < n) {
        if (x->forceDestCount == 0) return 0;
        n = (uint32_t)x->destCount & 0xFFFF;
    }
    x->destCount -= (int32_t)n;
    uint8_t *d = x->destp;
    const uint8_t *from = d - x->lzOffset;
    if (x->lzOffset >= n && n) { memcpy(d, from, n); d += n; }
    else do { *d++ = *from++; } while (--n != 0);
    x->destp = d;
    x->step = 0;
    return 1;
}

void hle__ZN4sead15SZSDecompressor12streamDecompEPNS0_13DecompContextEPKvj(Cpu *c) {
    SzsContext *x = (SzsContext *)(uintptr_t)c->x[0];
    const uint8_t *src = (const uint8_t *)(uintptr_t)c->x[1];
    uint32_t n = (uint32_t)c->x[2];
    if (x->headerSize != 0) {
        int32_t len = read_header(x, src, n);
        if (len < 0) { c->x[0] = (uint32_t)len; return; }
        n -= (uint32_t)len;
        src += len;
        if (n == 0) { c->x[0] = (uint32_t)(x->headerSize == 0 ? x->destCount : -1); return; }
    }
    while (x->destCount > 0) {
        if (x->step == 2) {
            if (!copy(x, (uint32_t)*src + 0x12)) { c->x[0] = (uint32_t)-2; return; }
        } else if (x->step == 1) {
            x->lzOffset = (uint16_t)(((((uint32_t)x->packHigh << 8) & 0xF00) | *src) + 1);
            uint32_t k = x->packHigh >> 4;
            if (k != 0) {
                if (!copy(x, k + 2)) { c->x[0] = (uint32_t)-2; return; }
            } else x->step = 2;
        } else {
            if (x->flagMask == 0) {
                x->flags = *src++;
                x->flagMask = 0x80;
                if (--n == 0) break;
            }
            if ((x->flags & x->flagMask) == 0) {
                x->packHigh = *src;
                x->step = 1;
            } else {
                *x->destp++ = *src;
                x->destCount -= 1;
            }
            x->flagMask >>= 1;
        }
        if (--n == 0) break;
        src++;
    }
    c->x[0] = (uint32_t)(x->destCount == 0 && x->forceDestCount == 0 && 0x20 < n ? -1 : x->destCount);
}
