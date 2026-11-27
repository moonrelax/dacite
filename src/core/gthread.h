/* Threads invités : un pthread hôte par thread PS5, avec sa propre pile,
 * son bloc TLS invité et une pile de signal (diagnostic des plantages). */
#ifndef PS5EMU_GTHREAD_H
#define PS5EMU_GTHREAD_H
#include <stdint.h>
#include <stddef.h>
#include <pthread.h>

typedef struct gthread gthread;
typedef void *(*gthread_fn)(void *);

/* Appelle fn(a, b, c) (code invité) avec rbp = 0 : borne le chaînage rbp du
 * déroulage invité (libunwind de la libc) en bas de pile. */
uint64_t guest_call(const void *fn, uint64_t a, uint64_t b, uint64_t c);

int      gthread_create(gthread **out, size_t stack, gthread_fn fn, void *arg, const char *name);
int      gthread_join(gthread *t, void **ret);
int      gthread_detach(gthread *t);
gthread *gthread_self(void);          /* NULL hors thread invité */
_Noreturn void gthread_exit(void *ret);
pthread_t gthread_pthread(gthread *t);

#endif
