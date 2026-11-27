/* TLS invité. Le code PS5 lit le pointeur de thread par `mov reg, fs:[0]`.
 * L'hôte (glibc) utilise déjà fs pour son propre TLS ; deux stratégies :
 *  - TLS_GS (défaut) : le préfixe 0x64 (fs) devient 0x65 (gs) et chaque
 *    thread invité reçoit sa base gs via arch_prctl. Coût : nul.
 *  - TLS_CALL : l'instruction est remplacée par un saut vers un thunk qui
 *    appelle ps5_tls_get() (lit une variable __thread hôte). Coût : un call. */
#ifndef PS5EMU_TLS_H
#define PS5EMU_TLS_H
#include "loader.h"

enum { TLS_GS = 0, TLS_CALL = 1 };

/* Patche les accès fs:[disp32] des segments exécutables ; renvoie le
 * nombre de sites patchés ou -1. */
int   tls_patch_module(module *m, int mode);
/* Alloue et initialise le bloc TLS du thread courant, installe le pointeur
 * de thread ; renvoie le bloc (à libérer avec tls_thread_free). */
void *tls_thread_init(module *m, int mode);
void  tls_thread_free(void *block);
uint64_t ps5_tls_get(void);
/* TLS dynamique (modules .prx) : attribue un identifiant (>= 2) au module
 * s'il a un segment PT_TLS ; à appeler avant link_module. 0 sans TLS, -1 si
 * plus de place. */
int   tls_register_module(module *m);
typedef struct { uint64_t mod, off; } tls_index;
void *ps5_tls_get_addr(const tls_index *ti);   /* __tls_get_addr invité */

#endif
