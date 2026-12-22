/*

MIT License

Copyright (c) 2026 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

#pragma once

#include <stdint.h>

#include "common/hardware/dma.h"
#include "common/hardware/hwregs.h"
#include "common/hardware/spu.h"

static int spu_clamp16(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }

// What the hardware computes. Each feedback term keeps one bit more than the
// result, the sum is halved, and the history holds the clamped sample. Filters
// 5 to 15 have no feedback. Shifts 13 to 15 leave -128 or 0. Measured by
// tests/spu/adpcm-decode.
static void spu_adpcm_decode(const uint8_t *data, int blocks, int old, int older, int16_t *out) {
    static const int8_t kFilters[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
    for (int b = 0; b < blocks; b++, data += 16) {
        const int filter = data[0] >> 4;
        const int shift = data[0] & 15;
        const int f0 = filter < 5 ? kFilters[filter][0] : 0;
        const int f1 = filter < 5 ? kFilters[filter][1] : 0;
        for (int i = 0; i < 28; i++) {
            const int nibble = (data[2 + i / 2] >> ((i & 1) * 4)) & 15;
            const int16_t t = nibble << 12;
            const int s = shift < 13 ? t >> shift : t < 0 ? -128 : 0;
            const int v = spu_clamp16(s + (((old * f0 >> 5) + (older * f1 >> 5)) >> 1));
            older = old;
            old = v;
            *out++ = v;
        }
    }
}

// The interpolation at pitch counter fraction 0. `newest` points at the newest of the four.
static int spu_gauss0(const int16_t *newest) {
    const int s = (newest[-3] * 0x12c7 >> 14) + (newest[-2] * 0x59b3 >> 14) + (newest[-1] * 0x1307 >> 14) +
                  (-newest[0] >> 14);
    return s >> 1;
}

// Read half of a capture ring, 256 samples.
static void spu_read_ring(uint32_t addr, int16_t *dst) {
    const uint16_t tsa = addr >> 3;
    SPU_RAM_DTA = tsa;
    for (int i = 0; i < 0xF01 && SPU_RAM_DTA != tsa; i++);
    SPU_CTRL = (SPU_CTRL & ~0x0030) | 0x0030;
    for (int i = 0; i < 0xF01 && (SPU_STATUS & 0x0030) != 0x0030; i++);
    HW_U32(0x1f801014) = (HW_U32(0x1f801014) & 0xf0ffffff) | 0x22000000;
    DMA_CTRL[DMA_SPU].MADR = (uint32_t)dst & 0x1fffffff;
    DMA_CTRL[DMA_SPU].BCR = (8 << 16) | 0x10;
    DMA_CTRL[DMA_SPU].CHCR = 0x01000200;
    for (int i = 0; i < 0x100000 && (DMA_CTRL[DMA_SPU].CHCR & 0x01000000) != 0; i++);
    SPU_CTRL = SPU_CTRL & ~0x0030;
}

// Wait for the capture writer to be in the given half.
static int spu_wait_half(int half) {
    for (int i = 0; i < 4000000; i++) {
        if (((SPU_STATUS >> 11) & 1) == half) return 1;
    }
    return 0;
}
