#include "gpu_tile.h"
#include <string.h>

#define B(v, i) (((v) >> (i)) & 1u)

static uint32_t in_block(uint32_t x, uint32_t y)
{
    return B(x, 0) | B(x, 1) << 1 | B(x, 2) << 2 | B(y, 1) << 3
         | B(y, 0) << 4 | B(y, 2) << 5 | B(x, 3) << 6 | B(y, 4) << 7
         | (B(x, 3) ^ B(y, 3)) << 8 | (B(x, 4) ^ B(y, 4)) << 9
         | (B(x, 6) ^ B(y, 5)) << 10 | (B(x, 5) ^ B(y, 6)) << 11
         | B(y, 6) << 12 | B(x, 6) << 13 | B(y, 7) << 14 | B(x, 7) << 15;
}

uint64_t gt_64kb_r_x_8bpp(uint32_t x, uint32_t y, uint32_t w)
{
    uint64_t pitch = (w + 255u) / 256u;
    return ((uint64_t)(y >> 8) * pitch + (x >> 8)) * 65536u + in_block(x & 255u, y & 255u);
}

size_t gt_64kb_size(uint32_t w, uint32_t h)
{
    return (size_t)((w + 255u) / 256u) * ((h + 255u) / 256u) * 65536u;
}

void gt_detile_64kb_r_x_8bpp(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h)
{
    /* x0..x2 sont les bits bas de l'offset : 8 texels consécutifs se suivent. */
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *d = dst + (size_t)y * w;
        uint32_t x = 0;
        for (; x + 8 <= w; x += 8) memcpy(d + x, src + gt_64kb_r_x_8bpp(x, y, w), 8);
        for (; x < w; x++) d[x] = src[gt_64kb_r_x_8bpp(x, y, w)];
    }
}

/* 32 bpp : un bloc de 64 Kio contient 128x128 texels de 4 octets. Les deux
 * bits bas de l'offset sont l'octet dans le texel ; viennent ensuite x0 x1,
 * y0 y1 y2, x2, puis les mêmes quatre bits XOR qu'en 8 bpp et y3 x4 y6 x6. */
static uint32_t in_block32(uint32_t x, uint32_t y)
{
    return B(x, 0) << 2 | B(x, 1) << 3 | B(y, 0) << 4 | B(y, 1) << 5
         | B(y, 2) << 6 | B(x, 2) << 7
         | (B(x, 3) ^ B(y, 3)) << 8 | (B(x, 4) ^ B(y, 4)) << 9
         | (B(x, 6) ^ B(y, 5)) << 10 | (B(x, 5) ^ B(y, 6)) << 11
         | B(y, 3) << 12 | B(x, 4) << 13 | B(y, 6) << 14 | B(x, 6) << 15;
}

uint64_t gt_64kb_r_x_32bpp(uint32_t x, uint32_t y, uint32_t w)
{
    uint64_t pitch = (w + 127u) / 128u;
    return ((uint64_t)(y >> 7) * pitch + (x >> 7)) * 65536u + in_block32(x & 127u, y & 127u);
}

size_t gt_64kb_size_32bpp(uint32_t w, uint32_t h)
{
    return (size_t)((w + 127u) / 128u) * ((h + 127u) / 128u) * 65536u;
}

void gt_detile_64kb_r_x_32bpp(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h)
{
    /* x0 x1 suivent l'octet dans l'offset : 4 texels (16 octets) consécutifs se suivent. */
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *d = dst + (size_t)y * w * 4;
        uint32_t x = 0;
        for (; x + 4 <= w; x += 4) memcpy(d + x * 4, src + gt_64kb_r_x_32bpp(x, y, w), 16);
        for (; x < w; x++) memcpy(d + x * 4, src + gt_64kb_r_x_32bpp(x, y, w), 4);
    }
}

static uint32_t in_block64(uint32_t x, uint32_t y)
{
    return B(x, 0) << 3 | B(y, 0) << 4 | B(x, 1) << 5 | B(x, 2) << 6 | B(y, 1) << 7
         | (B(x, 3) ^ B(y, 3)) << 8 | (B(x, 4) ^ B(y, 4)) << 9
         | (B(x, 6) ^ B(y, 5)) << 10 | (B(x, 5) ^ B(y, 6)) << 11
         | B(y, 2) << 12 | B(x, 3) << 13 | B(y, 4) << 14 | B(x, 6) << 15;
}

size_t gt_64kb_size_64bpp(uint32_t w, uint32_t h)
{
    return (size_t)((w + 127u) / 128u) * ((h + 63u) / 64u) * 65536u;
}

void gt_detile_64kb_r_x_64bpp(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h)
{
    uint64_t pitch = (w + 127u) / 128u;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint64_t off = ((uint64_t)(y >> 6) * pitch + (x >> 7)) * 65536u + in_block64(x & 127u, y & 63u);
            memcpy(dst + ((size_t)y * w + x) * 8, src + off, 8);
        }
}

size_t gt_64kb_size_16bpp(uint32_t w, uint32_t h)
{
    return (size_t)((w + 255u) / 256u) * ((h + 127u) / 128u) * 65536u;
}

void gt_detile_64kb_d_16bpp(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h)
{
    uint64_t pitch = (w + 255u) / 256u;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t ly = y & 127u;
        uint32_t yb = ((ly << 2) & 0x0004u) ^ ((ly << 3) & 0x0010u) ^ ((ly << 4) & 0x0040u) ^ ((ly << 5) & 0x0f00u) ^ ((ly << 8) & 0x5000u);
        uint8_t *d = dst + (size_t)y * w * 2;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t lx = x & 255u;
            uint32_t xb = ((lx << 1) & 0x0002u) ^ ((lx << 2) & 0x0008u) ^ ((lx << 3) & 0x0020u) ^ ((lx << 4) & 0x0480u) ^ ((lx << 5) & 0x0300u) ^ ((lx << 6) & 0x0800u) ^ ((lx << 7) & 0x2000u) ^ ((lx << 8) & 0x8000u);
            uint64_t off = ((uint64_t)(y >> 7) * pitch + (x >> 8)) * 65536u + (xb ^ yb);
            memcpy(d + (size_t)x * 2, src + off, 2);
        }
    }
}

void gt_detile_64kb_d_32bpp(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h)
{
    uint64_t pitch = (w + 127u) / 128u;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t ly = y & 127u;
        uint32_t yb = ((ly << 3) & 0x0008u) ^ ((ly << 4) & 0x0020u) ^ ((ly << 5) & 0x0f80u) ^ ((ly << 9) & 0x1000u) ^ ((ly << 8) & 0x4000u);
        uint8_t *d = dst + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t lx = x & 127u;
            uint32_t xb = ((lx << 2) & 0x0004u) ^ ((lx << 3) & 0x0010u) ^ ((lx << 4) & 0x0440u) ^ ((lx << 5) & 0x0300u) ^ ((lx << 6) & 0x0800u) ^ ((lx << 9) & 0xa000u);
            uint64_t off = ((uint64_t)(y >> 7) * pitch + (x >> 7)) * 65536u + (xb ^ yb);
            memcpy(d + (size_t)x * 4, src + off, 4);
        }
    }
}

/* GFX10 4KB_S (SW_MODE 5) : dimensions de bloc et équations de bits (SharpEmu GnmTiling / TilerShaders). */
static void s4k_2d_dim(uint32_t bpp, uint32_t *bw, uint32_t *bh)
{
    *bw = bpp <= 2 ? 64u : bpp <= 8 ? 32u : 16u;
    *bh = 4096u / (*bw * bpp);
}

static uint32_t s4k_2d_in_block(uint32_t x, uint32_t y, uint32_t bpp)
{
    switch (bpp) {
    case 1:  return (x & 15u) | (y & 15u) << 4 | B(y, 4) << 8 | B(x, 4) << 9 | B(y, 5) << 10 | B(x, 5) << 11;
    case 2:  return (x & 7u) << 1 | (y & 7u) << 4 | B(x, 3) << 7 | B(y, 3) << 8 | B(x, 4) << 9 | B(y, 4) << 10 | B(x, 5) << 11;
    case 4:  return (x & 3u) << 2 | (y & 7u) << 4 | B(x, 2) << 7 | B(y, 3) << 8 | B(x, 3) << 9 | B(y, 4) << 10 | B(x, 4) << 11;
    case 8:  return B(x, 0) << 3 | (y & 3u) << 4 | (x >> 1 & 3u) << 6 | B(y, 2) << 8 | B(x, 3) << 9 | B(y, 3) << 10 | B(x, 4) << 11;
    default: return (y & 3u) << 4 | (x & 3u) << 6 | B(y, 2) << 8 | B(x, 2) << 9 | B(y, 3) << 10 | B(x, 3) << 11;
    }
}

size_t gt_4kb_s_size(uint32_t w, uint32_t h, uint32_t bpp)
{
    uint32_t bw, bh;
    s4k_2d_dim(bpp, &bw, &bh);
    return (size_t)((w + bw - 1u) / bw) * ((h + bh - 1u) / bh) * 4096u;
}

void gt_detile_4kb_s(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h, uint32_t bpp)
{
    uint32_t bw, bh;
    s4k_2d_dim(bpp, &bw, &bh);
    uint64_t pitch = (w + bw - 1u) / bw;
    uint32_t xm = bw - 1u, ym = bh - 1u;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint64_t off = ((uint64_t)(y / bh) * pitch + (x / bw)) * 4096u + s4k_2d_in_block(x & xm, y & ym, bpp);
            memcpy(dst + ((size_t)y * w + x) * bpp, src + off, bpp);
        }
}

static void s4k_3d_dim(uint32_t bpp, uint32_t *bw, uint32_t *bh, uint32_t *bd)
{
    *bw = bpp == 1 ? 16u : 8u;
    *bh = 16u;
    *bd = bpp <= 2 ? 16u : 8u;
}

static uint32_t s4k_3d_in_block(uint32_t x, uint32_t y, uint32_t z, uint32_t bpp)
{
    if (bpp == 1)
        return (x & 3u) | B(z, 0) << 2 | B(y, 0) << 3 | B(z, 1) << 4 | B(y, 1) << 5
             | B(x, 2) << 6 | B(z, 2) << 7 | B(y, 2) << 8 | B(x, 3) << 9 | B(z, 3) << 10 | B(y, 3) << 11;
    if (bpp == 2)
        return B(x, 0) << 1 | B(z, 0) << 2 | B(y, 0) << 3 | B(z, 1) << 4 | B(y, 1) << 5
             | B(x, 1) << 6 | B(z, 2) << 7 | B(y, 2) << 8 | B(x, 2) << 9 | B(z, 3) << 10 | B(y, 3) << 11;
    return B(x, 0) << 2 | B(y, 0) << 3 | B(z, 0) << 4 | B(y, 1) << 5 | B(x, 1) << 6
         | B(z, 1) << 7 | B(y, 2) << 8 | B(x, 2) << 9 | B(z, 2) << 10 | B(y, 3) << 11;
}

size_t gt_4kb_s_3d_size(uint32_t w, uint32_t h, uint32_t d, uint32_t bpp)
{
    uint32_t bw, bh, bd;
    s4k_3d_dim(bpp, &bw, &bh, &bd);
    return (size_t)((w + bw - 1u) / bw) * ((h + bh - 1u) / bh) * ((d + bd - 1u) / bd) * 4096u;
}

void gt_detile_4kb_s_3d(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h, uint32_t d, uint32_t bpp)
{
    uint32_t bw, bh, bd;
    s4k_3d_dim(bpp, &bw, &bh, &bd);
    uint64_t px = (w + bw - 1u) / bw, py = (h + bh - 1u) / bh;
    uint32_t xm = bw - 1u, ym = bh - 1u, zm = bd - 1u;
    for (uint32_t z = 0; z < d; z++)
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint64_t blk = ((uint64_t)(z / bd) * py + (y / bh)) * px + (x / bw);
                uint64_t off = blk * 4096u + s4k_3d_in_block(x & xm, y & ym, z & zm, bpp);
                memcpy(dst + (((size_t)z * h + y) * w + x) * bpp, src + off, bpp);
            }
}
