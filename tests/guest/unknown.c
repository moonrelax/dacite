#include "ps5.h"
long sceFonctionQuiNExistePas(int, int);
int main(void)
{
    long r = sceFonctionQuiNExistePas(1, 2);
    printf("unknown renvoie %ld\n", r);
    return r == 0 ? 0 : 1;
}
