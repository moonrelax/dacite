#include "ps5.h"
static __thread int tv = 1234;
static __thread long tz;
static void *worker(void *p)
{
    (void)p;
    long ok = tv == 1234 && tz == 0;
    tv = 99; tz = 5;
    u64 tp = read_fs0();
    ok = ok && tp && *(u64 *)tp == tp && (u64)&tv != 0;
    return (void *)ok;
}
int main(void)
{
    u64 tp = read_fs0();
    if (!tp || *(u64 *)tp != tp) { printf("tls : fs:0 invalide %lx\n", tp); return 1; }
    if (tv != 1234 || tz != 0) { printf("tls : valeurs initiales fausses\n"); return 1; }
    tv = 7; tz = 8;
    ScePthread t; void *r = 0;
    if (scePthreadCreate(&t, NULL, worker, NULL, "tls") || scePthreadJoin(t, &r) || !r) {
        printf("tls : le thread ne voit pas l'image initiale\n"); return 1;
    }
    if (tv != 7 || tz != 8) { printf("tls : valeurs du thread principal écrasées\n"); return 1; }
    printf("tls ok tp=%lx\n", tp);
    return 0;
}
