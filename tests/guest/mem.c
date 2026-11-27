/* Gnm / PM4 : lectures mémoire des shaders. Le VS lit sa composante w (1.0)
 * en mémoire (s_load_dword, user SGPR VS s[0:1]) ; le PS lit R, G par
 * s_load_dwordx2 (s[0:1]), B par s_buffer_load_dword et A par
 * buffer_load_dword (V# s[4:7]), plus une lecture hors num_records qui doit
 * donner 0. Attendu partout : A=255, R=255, G≈128, B≈64. */
#include "ps5.h"
#define T3(op, body) (0xC0000000u | (((u32)(body) - 1u) << 16) | ((u32)(op) << 8))
#define W 32
#define H 32

static const u32 vs[] __attribute__((aligned(256))) = {
    0x36020081, 0x2c040081, 0x7e020d01, 0x7e040d02, /* v1 = id & 1, v2 = id >> 1 (en float) */
    0x100602f6, 0x060606f3, 0x100804f6, 0x060808f3, /* v3, v4 = 4*t - 1 */
    0x7e0a0280,                                     /* v5 = 0 */
    0xf4000080, 0xfa000000, 0xbf8cc07f,             /* s_load_dword s2, s[0:1], 0 ; s_waitcnt */
    0x7e0c0202,                                     /* v6 = s2 (1.0 lu en mémoire) */
    0xf80008cf, 0x06050403,                         /* exp pos0 v3, v4, v5, v6 done */
    0xbf810000,
};
static const u32 ps[] __attribute__((aligned(256))) = {
    0xf4040200, 0xfa000000,                         /* s_load_dwordx2 s[8:9], s[0:1], 0 */
    0xf4200302, 0xfa000010,                         /* s_buffer_load_dword s12, s[4:7], 0x10 */
    0xe0300014, 0x80010000,                         /* buffer_load_dword v0, off, s[4:7], 0 offset:20 */
    0xe0300fa0, 0x80010400,                         /* buffer_load_dword v4, ... offset:4000 (hors limites) */
    0xbf8c0070,                                     /* s_waitcnt */
    0x7e020208, 0x7e040209, 0x06060c0c,             /* v1 = s8, v2 = s9, v3 = s12 + v4 */
    0xf800180f, 0x00030201,                         /* exp mrt0 v1, v2, v3, v0 done vm */
    0xbf810000,
};
/* data[0..1] = R, G ; data[4] = B ; data[5] = A ; data[1000] = piège à 1.0
 * (au-delà de num_records = 24 octets : doit se lire 0). */
static u32 data[1024] __attribute__((aligned(256))) = {
    0x3f800000, 0x3f000000, 0, 0, 0x3e800000, 0x3f800000, [1000] = 0x3f800000,
};
static const u32 one = 0x3f800000;
static u32 rt[W * H] __attribute__((aligned(256)));
static u32 dcb[96];
static volatile u64 fence;

static u32 lo(const volatile void *p) { return (u32)(u64)p; }
static u32 hi(const volatile void *p) { return (u32)((u64)p >> 32); }
static int near(int a, int b) { return a - b <= 2 && b - a <= 2; }

int main(void)
{
    u64 pa = (u64)ps, va = (u64)vs, ra = (u64)rt;
    int k = 0;
    dcb[k++] = T3(0x76, 3); dcb[k++] = 0x48; dcb[k++] = (u32)(va >> 8); dcb[k++] = (u32)(va >> 40); /* PGM_LO/HI_VS */
    dcb[k++] = T3(0x76, 2); dcb[k++] = 0x4B; dcb[k++] = 2u << 1;                                     /* RSRC2_VS : 2 user SGPR */
    dcb[k++] = T3(0x76, 3); dcb[k++] = 0x4C; dcb[k++] = lo(&one); dcb[k++] = hi(&one);               /* USER_DATA_VS s[0:1] */
    dcb[k++] = T3(0x76, 3); dcb[k++] = 0x08; dcb[k++] = (u32)(pa >> 8); dcb[k++] = (u32)(pa >> 40); /* PGM_LO/HI_PS */
    dcb[k++] = T3(0x76, 2); dcb[k++] = 0x0B; dcb[k++] = 8u << 1;                                     /* RSRC2_PS : 8 user SGPR */
    dcb[k++] = T3(0x76, 9); dcb[k++] = 0x0C;                                                         /* USER_DATA_PS s0..s7 */
    dcb[k++] = lo(data); dcb[k++] = hi(data); dcb[k++] = 0; dcb[k++] = 0;                           /* s[0:1] pointeur */
    dcb[k++] = lo(data); dcb[k++] = hi(data) & 0xFFFF; dcb[k++] = 24; dcb[k++] = 0;                 /* s[4:7] V#, 24 octets */
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x318; dcb[k++] = (u32)(ra >> 8);
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x31C; dcb[k++] = (0xAu << 2) | (1u << 11);
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x390; dcb[k++] = (u32)(ra >> 40) & 0xFF;
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x3B0; dcb[k++] = (W - 1) | ((H - 1) << 14);
    dcb[k++] = T3(0x2D, 2); dcb[k++] = 3; dcb[k++] = 0;                                              /* DRAW_INDEX_AUTO, 3 sommets */
    dcb[k++] = T3(0x49, 6); dcb[k++] = 0x14; dcb[k++] = 2u << 29;
    dcb[k++] = lo(&fence); dcb[k++] = hi(&fence); dcb[k++] = 1; dcb[k++] = 0;

    void *p = dcb; u32 sz = (u32)k * 4;
    if (sceGnmSubmitCommandBuffers(1, &p, &sz, NULL, NULL) != 0) { puts("mem : soumission refusée"); return 1; }
    for (int i = 0; i < 10000 && !fence; i++) sceKernelUsleep(1000);
    if (!fence) { puts("mem : barrière jamais écrite"); return 1; }
    sceGnmSubmitDone();

    u32 bad = 0;
    for (int i = 0; i < W * H; i++) {
        u32 v = rt[i];
        if (v >> 24 != 0xFF || ((v >> 16) & 0xFF) != 0xFF || !near((v >> 8) & 0xFF, 128) || !near(v & 0xFF, 64)) bad++;
    }
    printf("pixel[0]=0x%08x pixel[%d]=0x%08x, %u pixel(s) faux\n", rt[0], W * H - 1, rt[W * H - 1], bad);
    if (bad) return 1;
    puts("mem ok");
    return 0;
}
