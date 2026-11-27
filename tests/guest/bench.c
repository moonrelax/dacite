/* Micro-mesures : coût d'un appel HLE, d'une lecture fs:0, d'une paire
 * mutex, de l'horloge, d'un import inconnu ; FPS en 1280x720. */
#include "ps5.h"
#define N 10000000L
long sceBenchImportInconnu(void);
__attribute__((noinline)) static long local_fn(long x) { __asm__ volatile(""); return x + 1; }
extern size_t strlen(const char *);

static void report(const char *what, u64 t0, u64 t1, long n)
{
    u64 ps = (t1 - t0) * 1000 / (u64)n;   /* picosecondes par itération */
    printf("  %-34s %4lu.%03lu ns\n", what, ps / 1000, ps % 1000);
}
int main(void)
{
    volatile long sink = 0;
    u64 t0, t1;
    printf("bench (%ld itérations) :\n", N);

    t0 = sceKernelGetProcessTimeCounter();
    for (long i = 0; i < N; i++) sink += local_fn(i);
    t1 = sceKernelGetProcessTimeCounter(); report("appel local (référence)", t0, t1, N);

    t0 = sceKernelGetProcessTimeCounter();
    for (long i = 0; i < N; i++) sink += strlen("abc");
    t1 = sceKernelGetProcessTimeCounter(); report("appel HLE direct (strlen)", t0, t1, N);

    t0 = sceKernelGetProcessTimeCounter();
    for (long i = 0; i < N; i++) sink += sceKernelGetProcessTimeCounter();
    t1 = sceKernelGetProcessTimeCounter(); report("sceKernelGetProcessTimeCounter", t0, t1, N);

    t0 = sceKernelGetProcessTimeCounter();
    for (long i = 0; i < N; i++) sink += (long)read_fs0();
    t1 = sceKernelGetProcessTimeCounter(); report("lecture fs:[0]", t0, t1, N);

    ScePthreadMutex mx; scePthreadMutexInit(&mx, NULL, "b");
    t0 = sceKernelGetProcessTimeCounter();
    for (long i = 0; i < N; i++) { scePthreadMutexLock(&mx); scePthreadMutexUnlock(&mx); }
    t1 = sceKernelGetProcessTimeCounter(); report("paire mutex lock/unlock", t0, t1, N);

    long n2 = N / 100;   /* le stub journalise : moins d'itérations */
    t0 = sceKernelGetProcessTimeCounter();
    for (long i = 0; i < n2; i++) sink += sceBenchImportInconnu();
    t1 = sceKernelGetProcessTimeCounter(); report("import inconnu (stub)", t0, t1, n2);

    /* FPS : 2 tampons 1280x720, ~2 s */
    int h = sceVideoOutOpen(255, 0, 0, NULL);
    u32 *fb[2];
    for (int i = 0; i < 2; i++) fb[i] = memalign(4096, 1280 * 720 * 4);
    SceVideoOutBufferAttribute a;
    sceVideoOutSetBufferAttribute(&a, FMT_A8R8G8B8, 1, 0, 1280, 720, 1280);
    sceVideoOutRegisterBuffers(h, 0, (void *const *)fb, 2, &a);
    long frames = 0;
    t0 = sceKernelGetProcessTimeCounter();
    while ((t1 = sceKernelGetProcessTimeCounter()) - t0 < 2000000000ul) {
        u32 *p = fb[frames & 1];
        u32 c = 0xFF000000u | (u32)(frames * 3 & 255) << 16;
        for (int j = 0; j < 1280 * 720; j++) p[j] = c | (u32)j;
        sceVideoOutSubmitFlip(h, (int)(frames & 1), 1, frames);
        frames++;
    }
    printf("  invité : %ld images soumises en %.2f s = %.1f FPS\n", frames,
           (double)(t1 - t0) / 1e9, frames * 1e9 / (double)(t1 - t0));
    (void)sink;
    return 0;
}
