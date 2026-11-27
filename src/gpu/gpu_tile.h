/* Détuilage des textures (module pur, libc seulement, testable sur l'hôte).
 *
 * Seul mode géré : SW_MODE 27 (64KB_R_X) à 8 et 32 bits par texel. L'équation
 * d'adresse a été dérivée EMPIRIQUEMENT à partir d'un atlas de police réel
 * (PPSA99000) et validée visuellement (glyphes nets, jointures de blocs
 * continues). Elle n'a pas été vérifiée sur matériel ni pour d'autres
 * configurations de pipes ; les autres profondeurs ne sont pas gérées.
 *
 * Bloc de 64 Kio = 256x256 texels, blocs en ordre ligne avec un pas de
 * ceil(w/256) blocs. Bits d'offset dans le bloc (bit 0 en premier) :
 *   x0 x1 x2 y1 y0 y2 x3 y4 x3^y3 x4^y4 x6^y5 x5^y6 y6 x6 y7 x7
 *
 * 32 bpp : bloc de 64 Kio = 128x128 texels, pas de ceil(w/128) blocs.
 * Bits d'offset (octets ; bits 0-1 = octet dans le texel) :
 *   0 0 x0 x1 y0 y1 y2 x2 x3^y3 x4^y4 x6^y5 x5^y6 y3 x4 y6 x6
 * Cette équation n'a pas été dérivée empiriquement : elle a été comprise en
 * lisant la table de bits de SharpEmu (autorisation ponctuelle de
 * l'utilisateur), puis réécrite ici de zéro. Non vérifiée sur matériel. */
#ifndef PS5EMU_GPU_TILE_H
#define PS5EMU_GPU_TILE_H
#include <stdint.h>
#include <stddef.h>

/* Offset en octets du texel (x, y) dans une surface 64KB_R_X 8 bpp de largeur w. */
uint64_t gt_64kb_r_x_8bpp(uint32_t x, uint32_t y, uint32_t w);

/* Taille en octets de la surface tuilée (blocs entiers). */
size_t gt_64kb_size(uint32_t w, uint32_t h);

/* Détuile `src` (gt_64kb_size(w, h) octets) vers `dst` linéaire w*h octets. */
void gt_detile_64kb_r_x_8bpp(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h);

/* Variantes 32 bpp (texels de 4 octets). */
uint64_t gt_64kb_r_x_32bpp(uint32_t x, uint32_t y, uint32_t w);
size_t gt_64kb_size_32bpp(uint32_t w, uint32_t h);
void gt_detile_64kb_r_x_32bpp(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h);

/* Variantes 64 bpp (texels de 8 octets, blocs 128x64). */
size_t gt_64kb_size_64bpp(uint32_t w, uint32_t h);
void gt_detile_64kb_r_x_64bpp(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h);

/* GFX10 64KB_D (SW_MODE 24) 16 bpp (256x128) et 32 bpp (128x128) (SharpEmu Depth64KB16/32). */
size_t gt_64kb_size_16bpp(uint32_t w, uint32_t h);
void gt_detile_64kb_d_16bpp(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h);
void gt_detile_64kb_d_32bpp(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h);

/* SW_MODE 5 (4KB_S) : 2D (bpp in {1, 2, 4, 8, 16}) et 3D (bpp in {1, 2, 4}). */
size_t gt_4kb_s_size(uint32_t w, uint32_t h, uint32_t bpp);
void gt_detile_4kb_s(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h, uint32_t bpp);
size_t gt_4kb_s_3d_size(uint32_t w, uint32_t h, uint32_t d, uint32_t bpp);
void gt_detile_4kb_s_3d(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h, uint32_t d, uint32_t bpp);

#endif
