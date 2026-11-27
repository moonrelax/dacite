/* Gnm / PM4 : un vrai draw. Un pixel shader RDNA2 minimal (couleur prise dans
 * les user SGPR s0..s3) est rendu hors écran par Vulkan dans une cible 64x64
 * B8G8R8A8 en mémoire invitée, puis relu par le CPU. */
#include "ps5.h"
#define T3(op, body) (0xC0000000u | (((u32)(body) - 1u) << 16) | ((u32)(op) << 8))
#define W 64
#define H 64

/* v_mov_b32 v0..v3, s0..s3 ; exp mrt0 v0, v1, v2, v3 done vm ; s_endpgm */
static const u32 ps[] __attribute__((aligned(256))) = {
    0x7e000200, 0x7e020201, 0x7e040202, 0x7e060203,
    0xf800180f, 0x03020100,
    0xbf810000,
};
static u32 rt[W * H] __attribute__((aligned(256)));
static u32 dcb[64];
static volatile u64 fence;

static u32 lo(const volatile void *p) { return (u32)(u64)p; }
static u32 hi(const volatile void *p) { return (u32)((u64)p >> 32); }

int main(void)
{
    u64 pa = (u64)ps, ra = (u64)rt;
    int k = 0;
    dcb[k++] = T3(0x76, 3); dcb[k++] = 0x08; dcb[k++] = (u32)(pa >> 8); dcb[k++] = (u32)(pa >> 40); /* PGM_LO/HI_PS */
    dcb[k++] = T3(0x76, 2); dcb[k++] = 0x0B; dcb[k++] = 4u << 1;                                     /* RSRC2_PS : 4 user SGPR */
    dcb[k++] = T3(0x76, 5); dcb[k++] = 0x0C;                                                         /* USER_DATA_PS_0..3 */
    dcb[k++] = 0x3F800000; dcb[k++] = 0x3F000000; dcb[k++] = 0; dcb[k++] = 0x3F800000;               /* 1, 0.5, 0, 1 */
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x318; dcb[k++] = (u32)(ra >> 8);                              /* CB_COLOR0_BASE */
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x31C; dcb[k++] = (0xAu << 2) | (1u << 11);                    /* INFO : 8_8_8_8, BGRA */
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x390; dcb[k++] = (u32)(ra >> 40) & 0xFF;                      /* BASE_EXT */
    dcb[k++] = T3(0x69, 2); dcb[k++] = 0x3B0; dcb[k++] = (W - 1) | ((H - 1) << 14);                   /* ATTRIB2 */
    dcb[k++] = T3(0x2D, 2); dcb[k++] = 3; dcb[k++] = 0;                                              /* DRAW_INDEX_AUTO */
    dcb[k++] = T3(0x49, 6); dcb[k++] = 0x14; dcb[k++] = 2u << 29;                                    /* RELEASE_MEM */
    dcb[k++] = lo(&fence); dcb[k++] = hi(&fence); dcb[k++] = 1; dcb[k++] = 0;

    void *p = dcb; u32 sz = (u32)k * 4;
    if (sceGnmSubmitCommandBuffers(1, &p, &sz, NULL, NULL) != 0) { puts("draw : soumission refusée"); return 1; }
    for (int i = 0; i < 10000 && !fence; i++) sceKernelUsleep(1000);
    if (!fence) { puts("draw : barrière jamais écrite"); return 1; }
    sceGnmSubmitDone();

    u32 bad = 0;
    for (int i = 0; i < W * H; i++) {
        u32 v = rt[i], g = (v >> 8) & 0xFF;
        if ((v & 0xFFFF00FFu) != 0xFFFF0000u || g < 0x7F || g > 0x80) bad++;
    }
    printf("pixel[0]=0x%08x pixel[%d]=0x%08x, %u pixel(s) faux\n", rt[0], W * H - 1, rt[W * H - 1], bad);
    if (bad) return 1;
    puts("draw ok");
    return 0;
}
