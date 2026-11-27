/* Présentation des tampons VideoOut par Vulkan (thread principal uniquement).
 * Sans en-têtes Vulkan à la compilation, vkp_init échoue toujours et
 * l'affichage retombe sur SDL_Renderer. */
#pragma once
#include <stdint.h>

typedef struct SDL_Window SDL_Window;

int  vkp_init(SDL_Window *w, int vsync);    /* 0 = prêt ; la fenêtre doit avoir SDL_WINDOW_VULKAN */
/* Copie le tampon invité (linéaire, 32 bits) vers la fenêtre, à l'échelle avec
 * bandes noires. rgba : octets R,G,B,A (sinon B,G,R,A). keep : garde une copie
 * GPU de l'image pour vkp_read_dump. 0 = ok (ou image sautée), -1 = erreur. */
int  vkp_present(const void *px, uint32_t w, uint32_t h, uint32_t pitch_px, int rgba, int keep);
int  vkp_read_dump(uint8_t *rgb, uint32_t w, uint32_t h);   /* dernière image gardée → RGB24 ; 0 = ok */
void vkp_resize(void);
void vkp_shutdown(void);
