/* Gnm / PM4 : VS RDNA2 traduit + interpolation. Le VS fabrique un triangle
 * couvrant l'écran à partir de l'indice de sommet et exporte (u, v) en param0 ;
 * le PS interpole attr0.xy (v_interp_p1/p2) vers le rouge et le vert. Au
 * centre du pixel (x, y) on attend R = G·0 + (2x+1)/256, G = (2y+1)/256. */
#include "ps5.h"
#define T3(op, body) (0xC0000000u | (((u32)(body) - 1u) << 16) | ((u32)(op) << 8))
#define W 64
#define H 64

static const u32 vs[] __attribute__((aligned(256))) = {
    0x36020081, 0x2c040081, 0x7e020d01, 0x7e040d02, /* v1 = id & 1, v2 = id >> 1 (en float) */
    0x100602f6, 0x060606f3, 0x100804f6, 0x060808f3, /* v3, v4 = 4*t - 1 */
    0x7e0a0280, 0x7e0c02f2,                         /* v5 = 0, v6 = 1.0 */
    0xf80008cf, 0x06050403,                         /* exp pos0 v3, v4, v5, v6 done */
    0xf800020f, 0x06050201,                         /* exp param0 v1, v2, v5, v6 */
    0xbf810000,
};
static const u32 ps[] __attribute__((aligned(256))) = {
    0xc8080000, 0xc8090001, 0xc80c0100, 0xc80d0101, /* v2 = attr0.x, v3 = attr0.y */
    0x7e080280, 0x7e0a02f2,                         /* v4 = 0, v5 = 1.0 */
    0xf800180f, 0x05040302,                         /* exp mrt0 v2..v5 done vm */
    0xbf810000,
};
static u32 rt[W * H] __attribute__((aligned(256)));
static u32 dcb[64];
static volatile u64 fence;

static u32 lo(const volatile void *p) { return (u32)(u64)p; }
static u32 hi(const volatile void *p) { return (u32)((u64)p >> 32); }
static int near(int a, int b) { return a - b <= 2 && b - a <= 2; }

int main(void)
{
    u64 pa = (u64)ps, va = (u64)vs, ra = (u64)rt;
    int k = 0;
    dcb[k++] = T3(0x76, 3); dcb[k++] = 0x48; dcb[k++] = (u32)(va >> 8); dcb[k++] = (u32)(va >> 40); /* PGM_LO/HI_VS */
    dcb[k++] = T3(0x76, 2); dcb[k++] = 0x4B; dcb[k++] = 0;                                           /* RSRC2_VS */
    dcb[k++] = T3(0x76, 3); dcb[k++] = 0x08; dcb[k++] = (u32)(pa >> 8); dcb[k++] = (u32)(pa >> 40); /* PGM_LO/HI_PS */
    dcb[k++] = T3(0x76, 2); dcb[k++] = 0x0B; dcb[k++] = 0;                                           /* RSRC2_PS */
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x318; dcb[k++] = (u32)(ra >> 8);
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x31C; dcb[k++] = (0xAu << 2) | (1u << 11);
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x390; dcb[k++] = (u32)(ra >> 40) & 0xFF;
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x3B0; dcb[k++] = (W - 1) | ((H - 1) << 14);
    dcb[k++] = T3(0x2D, 2); dcb[k++] = 3; dcb[k++] = 0;                                              /* DRAW_INDEX_AUTO, 3 sommets */
    dcb[k++] = T3(0x49, 6); dcb[k++] = 0x14; dcb[k++] = 2u << 29;
    dcb[k++] = lo(&fence); dcb[k++] = hi(&fence); dcb[k++] = 1; dcb[k++] = 0;

    void *p = dcb; u32 sz = (u32)k * 4;
    if (sceGnmSubmitCommandBuffers(1, &p, &sz, NULL, NULL) != 0) { puts("tri : soumission refusée"); return 1; }
    for (int i = 0; i < 10000 && !fence; i++) sceKernelUsleep(1000);
    if (!fence) { puts("tri : barrière jamais écrite"); return 1; }
    sceGnmSubmitDone();

    u32 bad = 0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            u32 v = rt[y * W + x];
            int r = (v >> 16) & 0xFF, g = (v >> 8) & 0xFF;
            if ((v & 0xFF0000FFu) != 0xFF000000u || !near(r, (2 * x + 1) * 255 / 256) || !near(g, (2 * y + 1) * 255 / 256)) bad++;
        }
    printf("pixel[0]=0x%08x pixel[%d]=0x%08x, %u pixel(s) faux\n", rt[0], W * H - 1, rt[W * H - 1], bad);
    if (bad) return 1;
    puts("tri ok");
    return 0;
}
