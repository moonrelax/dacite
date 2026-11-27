#ifndef PS5EMU_LINKER_H
#define PS5EMU_LINKER_H
#include "loader.h"

/* Lit la table dynamique SCE, résout les imports (HLE ou stub) et applique
 * toutes les relocations. 0 si succès. */
int link_module(module *m);
/* Enregistre les symboles définis (GLOBAL/WEAK) de m comme exports, pour que
 * les imports des autres modules s'y résolvent. À appeler avant link_module. */
int link_register_exports(module *m);

/* Adresse du symbole défini `sym` (nom ou NID encodé) dans m, 0 si absent. */
uint64_t link_module_symbol(module *m, const char *sym);

#endif
