/* Gnm / PM4 : soumet des tampons de commandes et vérifie leurs effets visibles
 * par le CPU (écritures mémoire, IB imbriqué, barrière de fin, attente).
 * Aucun rendu : les draws sont seulement comptés par l'émulateur. */
#include "ps5.h"
#define T3(op, body) (0xC0000000u | (((u32)(body) - 1u) << 16) | ((u32)(op) << 8))

static u32 ib[8], dcb[64], dcb2[16];
static volatile u32 mem[4], label, done;
static volatile u64 fence;

static u32 lo(const volatile void *p) { return (u32)(u64)p; }
static u32 hi(const volatile void *p) { return (u32)((u64)p >> 32); }

static int poll(volatile u32 *a, volatile u64 *b)
{
    for (int i = 0; i < 2000; i++) {
        if (a ? *a : (*b != 0)) return 1;
        sceKernelUsleep(1000);
    }
    return 0;
}

int main(void)
{
    int k = 0;
    /* IB : écrit mem[2] puis un draw */
    ib[k++] = T3(0x37, 4); ib[k++] = 5u << 8; ib[k++] = lo(&mem[2]); ib[k++] = hi(&mem[2]); ib[k++] = 0xC3;
    ib[k++] = T3(0x2D, 2); ib[k++] = 3; ib[k++] = 0;
    u32 nib = (u32)k;

    k = 0;
    dcb[k++] = T3(0x69, 3); dcb[k++] = 0x10; dcb[k++] = 1; dcb[k++] = 2;      /* SET_CONTEXT_REG */
    dcb[k++] = T3(0x10, 2); dcb[k++] = 0; dcb[k++] = 0;                       /* NOP */
    dcb[k++] = T3(0x37, 5); dcb[k++] = 5u << 8;                               /* WRITE_DATA x2 */
    dcb[k++] = lo(&mem[0]); dcb[k++] = hi(&mem[0]); dcb[k++] = 0xA1; dcb[k++] = 0xB2;
    dcb[k++] = T3(0x3F, 3); dcb[k++] = lo(ib); dcb[k++] = hi(ib); dcb[k++] = nib; /* INDIRECT_BUFFER */
    dcb[k++] = T3(0x2D, 2); dcb[k++] = 3; dcb[k++] = 0;                       /* DRAW_INDEX_AUTO */
    dcb[k++] = T3(0xEE, 1); dcb[k++] = 0;                                     /* opcode inconnu */
    dcb[k++] = T3(0x49, 6); dcb[k++] = 0x14; dcb[k++] = 2u << 29;             /* RELEASE_MEM 64 bits */
    dcb[k++] = lo(&fence); dcb[k++] = hi(&fence); dcb[k++] = 0x55667788; dcb[k++] = 0x11223344;

    void *p = dcb; u32 sz = (u32)k * 4;
    if (sceGnmSubmitCommandBuffers(1, &p, &sz, NULL, NULL) != 0) { puts("gpu : soumission refusée"); return 1; }
    if (!poll(NULL, &fence)) { puts("gpu : barrière jamais écrite"); return 1; }
    if (fence != 0x1122334455667788ull) { puts("gpu : valeur de barrière fausse"); return 1; }
    if (mem[0] != 0xA1 || mem[1] != 0xB2) { puts("gpu : WRITE_DATA"); return 1; }
    if (mem[2] != 0xC3) { puts("gpu : INDIRECT_BUFFER"); return 1; }

    /* Attente : le GPU bloque jusqu'à ce que le CPU écrive label = 1. */
    k = 0;
    dcb2[k++] = T3(0x3C, 6); dcb2[k++] = 3u | (1u << 4);                      /* WAIT_REG_MEM == */
    dcb2[k++] = lo(&label); dcb2[k++] = hi(&label); dcb2[k++] = 1; dcb2[k++] = 0xFFFFFFFFu; dcb2[k++] = 10;
    dcb2[k++] = T3(0x37, 4); dcb2[k++] = 5u << 8; dcb2[k++] = lo(&done); dcb2[k++] = hi(&done); dcb2[k++] = 1;
    p = dcb2; sz = (u32)k * 4;
    if (sceGnmSubmitCommandBuffers(1, &p, &sz, NULL, NULL) != 0) { puts("gpu : soumission 2 refusée"); return 1; }
    sceKernelUsleep(20000);
    if (done) { puts("gpu : WAIT_REG_MEM n'a pas attendu"); return 1; }
    label = 1;
    if (!poll(&done, NULL)) { puts("gpu : WAIT_REG_MEM jamais libéré"); return 1; }
    sceGnmSubmitDone();
    puts("gpu ok");
    return 0;
}
