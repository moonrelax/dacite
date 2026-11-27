/* AudioOut : une seconde de la4 (440 Hz), S16 stéréo, 48 kHz, grains de 256.
 * La sortie cadence l'invité : ≈ 1 s doit s'écouler (0,35 à 3 s tolérés). */
#include "ps5.h"
#define LEN 256
static short buf[LEN * 2];
int main(void)
{
    if (sceAudioOutInit() < 0) { puts("audio : init"); return 1; }
    int h = sceAudioOutOpen(0xFF, 0, 0, LEN, 48000, 1 /* S16 stéréo */);
    if (h < 0) { printf("audio : open %x\n", h); return 1; }
    int vol[2] = { 16384, 16384 };
    if (sceAudioOutSetVolume(h, 3, vol) < 0) { puts("audio : volume"); return 1; }
    if (sceAudioOutOpen(0xFF, 0, 0, 100, 48000, 1) >= 0) { puts("audio : taille invalide acceptée"); return 1; }
    u64 t0 = sceKernelGetProcessTimeCounter();
    u32 phase = 0;                            /* onde triangulaire, sans libm */
    for (int g = 0; g < 48000 / LEN; g++) {
        for (int i = 0; i < LEN; i++) {
            phase += 440u * 65536u / 48000u;
            int t = (int)(phase & 0xFFFF);
            short v = (short)((t < 32768 ? t : 65535 - t) - 16384);
            buf[2 * i] = buf[2 * i + 1] = v;
        }
        if (sceAudioOutOutput(h, buf) < 0) { puts("audio : output"); return 1; }
    }
    sceAudioOutOutput(h, NULL);               /* attendre la fin */
    u64 ms = (sceKernelGetProcessTimeCounter() - t0) / 1000000; /* compteur en ns */
    sceAudioOutClose(h);
    printf("audio : %u ms\n", (u32)ms);
    if (ms < 350 || ms > 3000) return 1;
    puts("audio ok");
    return 0;
}
