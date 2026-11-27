/* Démo interactive (pas un test automatique) : image + manette + son.
 *   stick gauche / croix directionnelle : déplace le carré
 *   Croix (K) : son à 440 Hz, Rond (L) : 660 Hz, Carré (J) / Triangle (I) : couleur
 *   Options (Entrée) : quitter.
 * Le son cadence la boucle : 3 grains de 256 échantillons ≈ 16 ms par image. */
#include "ps5.h"
#define W 640
#define H 360
#define LEN 256
#define SQ 40

enum { B_OPTIONS = 0x8, B_UP = 0x10, B_RIGHT = 0x20, B_DOWN = 0x40, B_LEFT = 0x80,
       B_TRIANGLE = 0x1000, B_CIRCLE = 0x2000, B_CROSS = 0x4000, B_SQUARE = 0x8000 };

static short snd[LEN * 2];

static void rect(u32 *fb, int x0, int y0, int w, int h, u32 c)
{
    for (int y = y0; y < y0 + h; y++)
        if (y >= 0 && y < H)
            for (int x = x0; x < x0 + w; x++)
                if (x >= 0 && x < W) fb[y * W + x] = c;
}

int main(void)
{
    int v = sceVideoOutOpen(255, 0, 0, NULL);
    if (v < 0) { printf("demo : videoout %x\n", v); return 1; }
    u32 *fb[2] = { memalign(4096, W * H * 4), memalign(4096, W * H * 4) };
    SceVideoOutBufferAttribute a;
    sceVideoOutSetBufferAttribute(&a, FMT_A8R8G8B8, 1, 0, W, H, W);
    if (sceVideoOutRegisterBuffers(v, 0, (void *const *)fb, 2, &a) < 0) { puts("demo : register"); return 1; }

    if (scePadInit() < 0) { puts("demo : pad"); return 1; }
    int p = scePadOpen(1, 0, 0, NULL);
    if (p < 0) { printf("demo : pad open %x\n", p); return 1; }

    sceAudioOutInit();
    int s = sceAudioOutOpen(0xFF, 0, 0, LEN, 48000, 1 /* S16 stéréo */);
    if (s < 0) { printf("demo : audio %x\n", s); return 1; }

    puts("demo : stick/flèches = bouger, K/L = son, J/I = couleur, Entrée = quitter");
    int x = W / 2 - SQ / 2, y = H / 2 - SQ / 2, cur = 0;
    u32 phase = 0, last = 0, colors[3] = { 0xFFFFFFFFu, 0xFFFF4060u, 0xFF40E080u }, col = 0;
    ScePadData d;
    for (u32 frame = 0;; frame++) {
        if (scePadReadState(p, &d) < 0) { puts("demo : read"); return 1; }
        u32 b = d.buttons;
        if (b & B_OPTIONS) break;
        if (b != last) { printf("demo : boutons=%x lx=%u ly=%u\n", b, d.lx, d.ly); }
        if ((b & ~last) & B_SQUARE)   col = (col + 1) % 3;
        if ((b & ~last) & B_TRIANGLE) col = (col + 2) % 3;
        last = b;

        int dx = ((int)d.lx - 128) / 16, dy = ((int)d.ly - 128) / 16;
        if (b & B_LEFT) dx = -6;
        if (b & B_RIGHT) dx = 6;
        if (b & B_UP) dy = -6;
        if (b & B_DOWN) dy = 6;
        x += dx; y += dy;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x > W - SQ) x = W - SQ;
        if (y > H - SQ) y = H - SQ;

        u32 *f = fb[cur];
        for (u32 i = 0; i < W * H; i++) f[i] = 0xFF101828u;
        rect(f, 0, H - 4, (int)(frame % 120) * W / 120, 4, 0xFF3060C0u);  /* l'image avance */
        rect(f, x, y, SQ, SQ, colors[col]);
        if (b & B_CROSS)  rect(f, 10, 10, 20, 20, 0xFF4080FFu);
        if (b & B_CIRCLE) rect(f, 40, 10, 20, 20, 0xFFFF4040u);
        sceVideoOutSubmitFlip(v, cur, 1, frame);
        cur ^= 1;

        u32 step = (b & B_CROSS) ? 440u * 65536u / 48000u : (b & B_CIRCLE) ? 660u * 65536u / 48000u : 0;
        for (int g = 0; g < 3; g++) {
            for (int i = 0; i < LEN; i++) {
                short o = 0;
                if (step) {
                    phase += step;
                    int t = (int)(phase & 0xFFFF);
                    o = (short)(((t < 32768 ? t : 65535 - t) - 16384) / 2);
                }
                snd[2 * i] = snd[2 * i + 1] = o;
            }
            sceAudioOutOutput(s, snd);
        }
    }
    sceAudioOutClose(s);
    scePadClose(p);
    sceVideoOutClose(v);
    puts("demo : fin");
    return 0;
}
