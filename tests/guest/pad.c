/* Manette : PS5EMU_PAD_TEST="K,Up,W" tient Croix, Haut et le stick gauche en haut. */
#include "ps5.h"
int main(void)
{
    if (scePadInit() < 0) { puts("pad : init"); return 1; }
    int h = scePadOpen(1, 0, 0, NULL);
    if (h < 0) { printf("pad : open %x\n", h); return 1; }
    static const unsigned char blue[3] = { 0, 0, 255 };
    if (scePadSetLightBar(h, blue) < 0) { puts("pad : lightbar"); return 1; }
    ScePadData d;
    if (scePadReadState(h, &d) < 0) { puts("pad : read"); return 1; }
    printf("pad : boutons=%x lx=%u ly=%u\n", d.buttons, d.lx, d.ly);
    if ((d.buttons & (PAD_CROSS | PAD_UP)) != (PAD_CROSS | PAD_UP) || d.ly != 0 || d.lx != 128) return 1;
    scePadClose(h);
    puts("pad ok");
    return 0;
}
