#include "ps5.h"
#define N 4
#define ITER 100000
static ScePthreadMutex mx;
static volatile long counter;
static void *worker(void *p)
{
    (void)p;
    for (int i = 0; i < ITER; i++) {
        scePthreadMutexLock(&mx);
        counter = counter + 1;
        scePthreadMutexUnlock(&mx);
    }
    return NULL;
}
int main(void)
{
    if (scePthreadMutexInit(&mx, NULL, "mx")) { printf("threads : init mutex\n"); return 1; }
    ScePthread t[N];
    for (int i = 0; i < N; i++)
        if (scePthreadCreate(&t[i], NULL, worker, NULL, "w")) { printf("threads : create\n"); return 1; }
    for (int i = 0; i < N; i++) scePthreadJoin(t[i], NULL);
    printf("threads compteur=%ld\n", counter);
    return counter == (long)N * ITER ? 0 : 1;
}
