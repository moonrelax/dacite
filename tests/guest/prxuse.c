/* eboot qui importe des fonctions d'un module sce_module/libprx.sprx. */
#include "ps5.h"
int prx_add(int, int);
int prx_started(void);
int main(void)
{
    int s = prx_add(2, 3), st = prx_started();
    printf("prx_add(2,3)=%d started=%d\n", s, st);
    if (s == 5 && st == 1) printf("prx ok\n");
    return 0;
}
