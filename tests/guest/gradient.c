#include "ps5.h"
#define W 640
#define H 360
int main(void)
{
    int h = sceVideoOutOpen(255, 0, 0, NULL);
    if (h < 0) { printf("gradient : open %x\n", h); return 1; }
    u32 *fb = memalign(4096, (size_t)W * H * 4);
    for (u32 y = 0; y < H; y++)
        for (u32 x = 0; x < W; x++)
            fb[y * W + x] = 0xFF000000u | (x * 255 / (W - 1)) << 16 | (y * 255 / (H - 1)) << 8 | 0x80;
    SceVideoOutBufferAttribute a;
    sceVideoOutSetBufferAttribute(&a, FMT_A8R8G8B8, 1, 0, W, H, W);
    void *bufs[1] = { fb };
    if (sceVideoOutRegisterBuffers(h, 0, bufs, 1, &a) < 0) { printf("gradient : register\n"); return 1; }
    for (int i = 0; i < 3; i++) { sceVideoOutSubmitFlip(h, 0, 1, i); sceKernelUsleep(20000); }
    sceVideoOutClose(h);
    printf("gradient ok\n");
    return 0;
}
