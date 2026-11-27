/* Compare une capture PPM (P6) au dégradé attendu, tolérance ±2. */
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage : checkppm capture.ppm\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    int w, h, mx;
    if (!f || fscanf(f, "P6 %d %d %d", &w, &h, &mx) != 3 || mx != 255) { fprintf(stderr, "PPM illisible\n"); return 1; }
    fgetc(f);
    if (w != 640 || h != 360) { fprintf(stderr, "taille %dx%d, attendu 640x360\n", w, h); return 1; }
    unsigned char *p = malloc((size_t)w * h * 3);
    if (fread(p, 3, (size_t)w * h, f) != (size_t)w * h) { fprintf(stderr, "PPM tronqué\n"); return 1; }
    long bad = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const unsigned char *q = p + 3 * ((size_t)y * w + x);
            int e[3] = { x * 255 / (w - 1), y * 255 / (h - 1), 0x80 };
            for (int k = 0; k < 3; k++)
                if (abs(q[k] - e[k]) > 2) {
                    if (!bad) fprintf(stderr, "pixel (%d,%d) = %d,%d,%d attendu %d,%d,%d\n",
                                      x, y, q[0], q[1], q[2], e[0], e[1], e[2]);
                    bad++; break;
                }
        }
    if (bad) fprintf(stderr, "%ld pixels faux\n", bad);
    return bad != 0;
}
