/* Rendu Vulkan hors écran des draws PM4 (thread GPU uniquement).
 *
 * Tranche actuelle : DRAW_INDEX_AUTO avec le VS traduit (gs_translate_vs,
 * nombre de sommets du paquet) ou, à défaut, un triangle plein écran intégré,
 * et le pixel shader traduit (gs_translate_ps), dans la cible MRT0
 * (CB_COLOR0, linéaire, 8_8_8_8 UNORM), viewport ignoré. Si un shader lit la
 * mémoire, une fenêtre de 4 Mio de mémoire invitée (à partir du plus petit
 * pointeur trouvé dans les user SGPR, aligné page) est copiée dans un SSBO
 * à chaque draw ; ce qui est hors fenêtre se lit comme 0.
 * La cible reste résidente sur le GPU entre draws consécutifs ; elle n'est
 * recopiée en mémoire invitée que par vkr_flush (fin de soumission, flip,
 * changement de cible, ou quand un draw lit sa plage mémoire). Chaque draw
 * attend encore la fin de son exécution GPU. */
#pragma once
#include "gpu_pm4.h"

/* 0 = rendu, 1 = ignoré (pas de shader, cible absente ou non gérée,
 * traduction refusée), -1 = rendu Vulkan indisponible. */
int  vkr_draw(const pm4_state *s);
void vkr_shutdown(void);
/* Recopie la cible résidente dessinée vers la mémoire invitée (sinon rien). */
void vkr_flush(void);
/* Oublie les validations (textures, fenêtre mémoire) : la mémoire invitée a pu changer. */
void vkr_invalidate(void);
