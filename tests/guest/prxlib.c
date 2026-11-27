/* Module de test (.sprx) : exporte des fonctions par NID et a ses propres
 * imports (printf), résolus par le HLE. module_start est son point d'entrée. */
#include "ps5.h"
static int g_started;

int module_start(size_t argc, const void *argp)
{
    (void)argc; (void)argp;
    g_started = 1;
    printf("prxlib : module_start\n");
    return 0;
}
int prx_add(int a, int b) { return a + b; }
int prx_started(void) { return g_started; }
