/* HLE de libkernel : threads, mutex, variables de condition, mémoire,
 * temps, fichiers, files d'événements, sortie du processus.
 * Toutes les fonctions suivent l'ABI SysV : l'invité les appelle
 * directement, sans couche intermédiaire. */
#include "hle.h"
#include "hle_int.h"
#include "gthread.h"
#include "../core/tls.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#define SCE_OK 0
#define EINVAL_SCE SCE_KERNEL_ERR(EINVAL)

/* ======================================================================
 * Temps
 * ==================================================================== */

uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static uint64_t sceKernelGetProcessTime(void) { return (now_ns() - g_emu.t_start_ns) / 1000; }
static uint64_t sceKernelGetProcessTimeCounter(void) { return now_ns() - g_emu.t_start_ns; }
static uint64_t sceKernelGetProcessTimeCounterFrequency(void) { return 1000000000ull; }
static uint64_t sceKernelReadTsc(void) { return __rdtsc(); }

static _Atomic uint64_t g_tsc_freq;
static uint64_t sceKernelGetTscFrequency(void)
{
    uint64_t f = atomic_load_explicit(&g_tsc_freq, memory_order_relaxed);
    if (f) return f;
    /* étalonnage paresseux (5 ms) : n'alourdit pas le chargement */
    uint64_t t0 = now_ns(), c0 = __rdtsc();
    struct timespec d = { 0, 5000000 };
    nanosleep(&d, NULL);
    uint64_t t1 = now_ns(), c1 = __rdtsc();
    f = (uint64_t)((double)(c1 - c0) * 1e9 / (double)(t1 - t0));
    atomic_store_explicit(&g_tsc_freq, f, memory_order_relaxed);
    return f;
}

static int sceKernelUsleep(uint32_t us)
{
    struct timespec d = { us / 1000000, (long)(us % 1000000) * 1000 };
    while (nanosleep(&d, &d) && errno == EINTR) {}
    return SCE_OK;
}
static int sceKernelSleep(uint32_t s) { return sceKernelUsleep(s * 1000000u); }
static int sceKernelNanosleep(const struct timespec *req, struct timespec *rem)
{
    if (!req) return EINVAL_SCE;
    return nanosleep(req, rem) ? sce_err(errno) : SCE_OK;
}

static clockid_t map_clock(int c)
{
    switch (c) {
    case 0:  return CLOCK_REALTIME;
    case 2:  return CLOCK_PROCESS_CPUTIME_ID;  /* VIRTUAL/PROF : approximation */
    case 14: return CLOCK_THREAD_CPUTIME_ID;
    case 15: return CLOCK_PROCESS_CPUTIME_ID;
    default: return CLOCK_MONOTONIC;            /* 4 = MONOTONIC et variantes */
    }
}
static int sceKernelClockGettime(int clk, struct timespec *tp)
{
    if (!tp) return EINVAL_SCE;
    return clock_gettime(map_clock(clk), tp) ? sce_err(errno) : SCE_OK;
}
static int posix_clock_gettime(int clk, struct timespec *tp)
{
    return clock_gettime(map_clock(clk), tp);
}
static int sceKernelGettimeofday(struct timeval *tv)
{
    if (!tv) return EINVAL_SCE;
    gettimeofday(tv, NULL);
    return SCE_OK;
}

/* ======================================================================
 * Threads
 * ==================================================================== */

typedef struct { size_t stack; int detach; int prio; void *stackaddr; } pattr;
#define DEFAULT_STACK (1u << 20)

static int scePthreadAttrInit(pattr **a)
{
    if (!a) return EINVAL_SCE;
    *a = calloc(1, sizeof **a);
    if (!*a) return SCE_KERNEL_ERR(ENOMEM);
    (*a)->stack = DEFAULT_STACK;
    (*a)->prio = 700;
    return SCE_OK;
}
static int scePthreadAttrDestroy(pattr **a)
{
    if (!a) return EINVAL_SCE;
    free(*a); *a = NULL;
    return SCE_OK;
}
static int scePthreadAttrSetstacksize(pattr **a, size_t s)
{
    if (!a || !*a || s < 16384) return EINVAL_SCE;
    (*a)->stack = s;
    return SCE_OK;
}
static int posix_attr_setstacksize(pattr **a, size_t s)
{
    if (!a || !*a || s < 16384) return EINVAL;
    (*a)->stack = s;
    return 0;
}
/* Politique d'ordonnancement : validée (FIFO=1, OTHER=2, RR=3) ; l'hôte
 * garde son ordonnanceur, comme pour la priorité. */
static int scePthreadAttrSetschedpolicy(pattr **a, int pol)
{
    if (!a || !*a || pol < 1 || pol > 3) return EINVAL_SCE;
    return SCE_OK;
}
static int scePthreadAttrGetstacksize(pattr **a, size_t *s)
{
    if (!a || !*a || !s) return EINVAL_SCE;
    *s = (*a)->stack;
    return SCE_OK;
}
/* AttrGet : attributs réels du thread (bornes de pile lues sur le thread
 * hôte qui l'exécute) ; le GC d'il2cpp s'en sert pour scanner la pile. */
static int scePthreadAttrGet(gthread *t, pattr **a)
{
    if (!a) return EINVAL_SCE;
    if (!*a) { int r = scePthreadAttrInit(a); if (r) return r; }
    pthread_attr_t ha;
    int e = pthread_getattr_np(t ? gthread_pthread(t) : pthread_self(), &ha);
    if (e) return SCE_KERNEL_ERR(e);
    void *addr; size_t size; int det;
    e = pthread_attr_getstack(&ha, &addr, &size);
    if (!e) e = pthread_attr_getdetachstate(&ha, &det);
    pthread_attr_destroy(&ha);
    if (e) return SCE_KERNEL_ERR(e);
    (*a)->stackaddr = addr; (*a)->stack = size;
    (*a)->detach = det == PTHREAD_CREATE_DETACHED;
    return SCE_OK;
}
static int scePthreadAttrGetstackaddr(pattr **a, void **addr)
{
    if (!a || !*a || !addr) return EINVAL_SCE;
    *addr = (*a)->stackaddr;
    return SCE_OK;
}
static int scePthreadAttrGetstack(pattr **a, void **addr, size_t *size)
{
    if (!a || !*a || !addr || !size) return EINVAL_SCE;
    *addr = (*a)->stackaddr; *size = (*a)->stack;
    return SCE_OK;
}
static int scePthreadAttrGetdetachstate(pattr **a, int *st)
{
    if (!a || !*a || !st) return EINVAL_SCE;
    *st = (*a)->detach;
    return SCE_OK;
}
static int scePthreadAttrSetdetachstate(pattr **a, int st)
{
    if (!a || !*a || (st != 0 && st != 1)) return EINVAL_SCE;
    (*a)->detach = st;
    return SCE_OK;
}
static int scePthreadAttrSetschedparam(pattr **a, const int *prio)
{
    if (!a || !*a) return EINVAL_SCE;
    if (prio) (*a)->prio = *prio;
    return SCE_OK;
}
static int sce_noop_ok(void) { return SCE_OK; }

static int thread_create(gthread **thr, pattr **attr, gthread_fn fn, void *arg, const char *name)
{
    if (!thr || !fn) return EINVAL;
    const pattr *a = attr ? *attr : NULL;
    int rc = gthread_create(thr, a ? a->stack : DEFAULT_STACK, fn, arg, name);
    if (rc) return rc;
    if (a && a->detach) gthread_detach(*thr);
    return 0;
}
static int scePthreadCreate(gthread **thr, pattr **attr, gthread_fn fn, void *arg, const char *name)
{
    return sce_err(thread_create(thr, attr, fn, arg, name));
}
static int posix_pthread_create(gthread **thr, pattr **attr, gthread_fn fn, void *arg)
{
    return bsd_errno(thread_create(thr, attr, fn, arg, "pthread"));
}
static int scePthreadJoin(gthread *t, void **ret)
{
    if (!t) return SCE_KERNEL_ERR(ESRCH);
    if (t == gthread_self()) return SCE_KERNEL_ERR(11);   /* EDEADLK FreeBSD */
    return sce_err(gthread_join(t, ret));
}
static int posix_pthread_join(gthread *t, void **ret)
{
    if (!t) return ESRCH;
    if (t == gthread_self()) return 11;
    return bsd_errno(gthread_join(t, ret));
}
static int scePthreadDetach(gthread *t) { return t ? sce_err(gthread_detach(t)) : SCE_KERNEL_ERR(ESRCH); }
static gthread *scePthreadSelf(void) { return gthread_self(); }
static int scePthreadEqual(gthread *a, gthread *b) { return a == b; }
static _Noreturn void scePthreadExit(void *ret) { gthread_exit(ret); }
static void scePthreadYield(void) { sched_yield(); }
static int scePthreadGetprio(gthread *t, int *p) { (void)t; if (p) *p = 700; return SCE_OK; }

/* pthread_once FreeBSD : { int state; pthread_mutex_t mutex; } */
static int scePthreadOnce(atomic_int *once, void (*fn)(void))
{
    if (!once || !fn) return EINVAL_SCE;
    if (atomic_load_explicit(once, memory_order_acquire) == 2) return SCE_OK;
    int exp = 0;
    if (atomic_compare_exchange_strong(once, &exp, 1)) {
        fn();
        atomic_store_explicit(once, 2, memory_order_release);
    } else {
        while (atomic_load_explicit(once, memory_order_acquire) != 2) sched_yield();
    }
    return SCE_OK;
}
static int posix_pthread_once(atomic_int *once, void (*fn)(void))
{
    return scePthreadOnce(once, fn) ? EINVAL : 0;
}

/* ======================================================================
 * Mutex : l'objet invité (8 octets) contient un pointeur vers un
 * pthread_mutex_t hôte, créé paresseusement (initialiseur statique = 0).
 * ==================================================================== */

typedef struct { int type, protocol; } mattr;
typedef _Atomic(pthread_mutex_t *) gmutex;

static pthread_mutex_t *mutex_new(int type, int protocol)
{
    pthread_mutex_t *m = malloc(sizeof *m);
    if (!m) return NULL;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    switch (type) {
    case 2:  pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); break;
    case 3:  pthread_mutexattr_settype(&a, PTHREAD_MUTEX_NORMAL); break;
    case 4:  pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ADAPTIVE_NP); break;
    default: pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK); break;  /* défaut FreeBSD */
    }
    if (protocol == 1) pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
    return m;
}

/* Valeurs < 16 : initialiseurs statiques (NULL, ou 1 = adaptatif FreeBSD). */
#define IS_STATIC_INIT(p) ((uintptr_t)(p) < 16)

static pthread_mutex_t *mutex_slow(gmutex *gm, pthread_mutex_t *cur)
{
    pthread_mutex_t *m = mutex_new((uintptr_t)cur == 1 ? 4 : 0, 0);
    if (!m) return NULL;
    if (!atomic_compare_exchange_strong(gm, &cur, m)) {    /* course : un autre a gagné */
        pthread_mutex_destroy(m);
        free(m);
        return cur;
    }
    return m;
}
static inline pthread_mutex_t *mutex_get(gmutex *gm)
{
    pthread_mutex_t *m = atomic_load_explicit(gm, memory_order_acquire);
    if (__builtin_expect(!IS_STATIC_INIT(m), 1)) return m;
    return mutex_slow(gm, m);
}

static int mutex_init(gmutex *gm, mattr **attr)
{
    if (!gm) return EINVAL;
    pthread_mutex_t *m = mutex_new(attr && *attr ? (*attr)->type : 0, attr && *attr ? (*attr)->protocol : 0);
    if (!m) return ENOMEM;
    atomic_store(gm, m);
    return 0;
}
static int mutex_destroy(gmutex *gm)
{
    if (!gm) return EINVAL;
    pthread_mutex_t *m = atomic_exchange(gm, NULL);
    if (IS_STATIC_INIT(m)) return 0;
    int rc = pthread_mutex_destroy(m);
    free(m);
    return rc;
}
static int mutex_lock(gmutex *gm)
{
    pthread_mutex_t *m;
    if (__builtin_expect(!gm || !(m = mutex_get(gm)), 0)) return EINVAL;
    return pthread_mutex_lock(m);
}
static int mutex_trylock(gmutex *gm)
{
    pthread_mutex_t *m;
    if (!gm || !(m = mutex_get(gm))) return EINVAL;
    return pthread_mutex_trylock(m);
}
static int mutex_unlock(gmutex *gm)
{
    pthread_mutex_t *m;
    if (__builtin_expect(!gm || !(m = mutex_get(gm)), 0)) return EINVAL;
    return pthread_mutex_unlock(m);
}

static int scePthreadMutexInit(gmutex *m, mattr **a, const char *name) { (void)name; return sce_err(mutex_init(m, a)); }
static int scePthreadMutexDestroy(gmutex *m) { return sce_err(mutex_destroy(m)); }
static int scePthreadMutexLock(gmutex *m)    { return sce_err(mutex_lock(m)); }
static int scePthreadMutexTrylock(gmutex *m) { return sce_err(mutex_trylock(m)); }
static int scePthreadMutexUnlock(gmutex *m)  { return sce_err(mutex_unlock(m)); }
static int posix_mutex_init(gmutex *m, mattr **a) { return bsd_errno(mutex_init(m, a)); }
static int posix_mutex_destroy(gmutex *m)         { return bsd_errno(mutex_destroy(m)); }
static int posix_mutex_lock(gmutex *m)            { return bsd_errno(mutex_lock(m)); }
static int posix_mutex_trylock(gmutex *m)         { return bsd_errno(mutex_trylock(m)); }
static int posix_mutex_unlock(gmutex *m)          { return bsd_errno(mutex_unlock(m)); }

static int mattr_init(mattr **a)
{
    if (!a) return EINVAL;
    *a = calloc(1, sizeof **a);
    if (!*a) return ENOMEM;
    (*a)->type = 1;
    return 0;
}
static int mattr_destroy(mattr **a) { if (!a) return EINVAL; free(*a); *a = NULL; return 0; }
static int mattr_settype(mattr **a, int t)
{
    if (!a || !*a || t < 1 || t > 4) return EINVAL;
    (*a)->type = t;
    return 0;
}
/* 0 = aucun, 1 = héritage de priorité, 2 = plafond (non pris en charge). */
static int mattr_setprotocol(mattr **a, int p)
{
    if (!a || !*a || p < 0 || p > 2) return EINVAL;
    if (p == 2) return ENOTSUP;
    (*a)->protocol = p;
    return 0;
}
static int scePthreadMutexattrSetprotocol(mattr **a, int p) { return sce_err(mattr_setprotocol(a, p)); }
static int scePthreadMutexattrInit(mattr **a)           { return sce_err(mattr_init(a)); }
static int scePthreadMutexattrDestroy(mattr **a)        { return sce_err(mattr_destroy(a)); }
static int scePthreadMutexattrSettype(mattr **a, int t) { return sce_err(mattr_settype(a, t)); }
static int posix_mattr_init(mattr **a)                  { return mattr_init(a); }
static int posix_mattr_destroy(mattr **a)               { return mattr_destroy(a); }
static int posix_mattr_settype(mattr **a, int t)        { return mattr_settype(a, t); }


/* ======================================================================
 * Verrous lecteurs/rédacteur : l'objet invité contient un pointeur vers un
 * pthread_rwlock_t hôte, créé à la première utilisation (initialiseur NULL).
 * ==================================================================== */

typedef _Atomic(pthread_rwlock_t *) grwlock;

static pthread_rwlock_t *rwlock_slow(grwlock *g, pthread_rwlock_t *cur)
{
    pthread_rwlock_t *r = malloc(sizeof *r);
    if (!r) return NULL;
    pthread_rwlock_init(r, NULL);
    if (!atomic_compare_exchange_strong(g, &cur, r)) {
        pthread_rwlock_destroy(r);
        free(r);
        return cur;
    }
    return r;
}
static inline pthread_rwlock_t *rwlock_get(grwlock *g)
{
    pthread_rwlock_t *r = atomic_load_explicit(g, memory_order_acquire);
    if (__builtin_expect(!IS_STATIC_INIT(r), 1)) return r;
    return rwlock_slow(g, r);
}
static int rwlock_init(grwlock *g, const void *attr)
{
    (void)attr;                         /* seul attribut : pshared, sans effet ici */
    if (!g) return EINVAL;
    atomic_store(g, NULL);
    return rwlock_get(g) ? 0 : ENOMEM;
}
static int rwlock_destroy(grwlock *g)
{
    if (!g) return EINVAL;
    pthread_rwlock_t *r = atomic_exchange(g, NULL);
    if (IS_STATIC_INIT(r)) return 0;
    int rc = pthread_rwlock_destroy(r);
    free(r);
    return rc;
}
#define RW_OP(name, call) static int name(grwlock *g) \
    { pthread_rwlock_t *r; if (!g || !(r = rwlock_get(g))) return EINVAL; return call(r); }
RW_OP(rwlock_rdlock, pthread_rwlock_rdlock)
RW_OP(rwlock_wrlock, pthread_rwlock_wrlock)
RW_OP(rwlock_tryrdlock, pthread_rwlock_tryrdlock)
RW_OP(rwlock_trywrlock, pthread_rwlock_trywrlock)
RW_OP(rwlock_unlock, pthread_rwlock_unlock)

static int scePthreadRwlockInit(grwlock *g, const void *a, const char *n) { (void)n; return sce_err(rwlock_init(g, a)); }
static int scePthreadRwlockDestroy(grwlock *g)   { return sce_err(rwlock_destroy(g)); }
static int scePthreadRwlockRdlock(grwlock *g)    { return sce_err(rwlock_rdlock(g)); }
static int scePthreadRwlockWrlock(grwlock *g)    { return sce_err(rwlock_wrlock(g)); }
static int scePthreadRwlockTryrdlock(grwlock *g) { return sce_err(rwlock_tryrdlock(g)); }
static int scePthreadRwlockTrywrlock(grwlock *g) { return sce_err(rwlock_trywrlock(g)); }
static int scePthreadRwlockUnlock(grwlock *g)    { return sce_err(rwlock_unlock(g)); }
static int posix_rwlock_init(grwlock *g, const void *a) { return bsd_errno(rwlock_init(g, a)); }
static int posix_rwlock_destroy(grwlock *g)   { return bsd_errno(rwlock_destroy(g)); }
static int posix_rwlock_rdlock(grwlock *g)    { return bsd_errno(rwlock_rdlock(g)); }
static int posix_rwlock_wrlock(grwlock *g)    { return bsd_errno(rwlock_wrlock(g)); }
static int posix_rwlock_tryrdlock(grwlock *g) { return bsd_errno(rwlock_tryrdlock(g)); }
static int posix_rwlock_trywrlock(grwlock *g) { return bsd_errno(rwlock_trywrlock(g)); }
static int posix_rwlock_unlock(grwlock *g)    { return bsd_errno(rwlock_unlock(g)); }

/* ======================================================================
 * Variables de condition (horloge monotone)
 * ==================================================================== */

typedef _Atomic(pthread_cond_t *) gcond;

static pthread_cond_t *cond_new(void)
{
    pthread_cond_t *c = malloc(sizeof *c);
    if (!c) return NULL;
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
    return c;
}
static pthread_cond_t *cond_get(gcond *gc)
{
    pthread_cond_t *c = atomic_load_explicit(gc, memory_order_acquire);
    if (__builtin_expect(c != NULL, 1)) return c;
    pthread_cond_t *n = cond_new();
    if (!n) return NULL;
    if (!atomic_compare_exchange_strong(gc, &c, n)) { pthread_cond_destroy(n); free(n); return c; }
    return n;
}
static int cond_init(gcond *gc)
{
    if (!gc) return EINVAL;
    pthread_cond_t *c = cond_new();
    if (!c) return ENOMEM;
    atomic_store(gc, c);
    return 0;
}
static int cond_destroy(gcond *gc)
{
    if (!gc) return EINVAL;
    pthread_cond_t *c = atomic_exchange(gc, NULL);
    if (!c) return 0;
    int rc = pthread_cond_destroy(c);
    free(c);
    return rc;
}
static int cond_wait(gcond *gc, gmutex *gm)
{
    pthread_cond_t *c; pthread_mutex_t *m;
    if (!gc || !gm || !(c = cond_get(gc)) || !(m = mutex_get(gm))) return EINVAL;
    return pthread_cond_wait(c, m);
}
static int cond_timedwait_ns(gcond *gc, gmutex *gm, uint64_t ns)
{
    pthread_cond_t *c; pthread_mutex_t *m;
    if (!gc || !gm || !(c = cond_get(gc)) || !(m = mutex_get(gm))) return EINVAL;
    uint64_t t = now_ns() + ns;
    struct timespec ts = { (time_t)(t / 1000000000ull), (long)(t % 1000000000ull) };
    return pthread_cond_timedwait(c, m, &ts);
}
static int cond_signal(gcond *gc)    { pthread_cond_t *c; return gc && (c = cond_get(gc)) ? pthread_cond_signal(c) : EINVAL; }
static int cond_broadcast(gcond *gc) { pthread_cond_t *c; return gc && (c = cond_get(gc)) ? pthread_cond_broadcast(c) : EINVAL; }

static int scePthreadCondInit(gcond *c, void *attr, const char *name) { (void)attr; (void)name; return sce_err(cond_init(c)); }
static int scePthreadCondDestroy(gcond *c)            { return sce_err(cond_destroy(c)); }
static int scePthreadCondWait(gcond *c, gmutex *m)    { return sce_err(cond_wait(c, m)); }
static int scePthreadCondTimedwait(gcond *c, gmutex *m, uint32_t usec)
{
    return sce_err(cond_timedwait_ns(c, m, (uint64_t)usec * 1000));
}
static int scePthreadCondSignal(gcond *c)             { return sce_err(cond_signal(c)); }
static int scePthreadCondBroadcast(gcond *c)          { return sce_err(cond_broadcast(c)); }
static int posix_cond_init(gcond *c, void *attr)      { (void)attr; return bsd_errno(cond_init(c)); }
static int posix_cond_destroy(gcond *c)               { return bsd_errno(cond_destroy(c)); }
static int posix_cond_wait(gcond *c, gmutex *m)       { return bsd_errno(cond_wait(c, m)); }
static int posix_cond_signal(gcond *c)                { return bsd_errno(cond_signal(c)); }
static int posix_cond_broadcast(gcond *c)             { return bsd_errno(cond_broadcast(c)); }

/* ======================================================================
 * Mémoire : directe (memfd creux, offsets « physiques ») et flexible.
 * ==================================================================== */

#define DIRECT_MEM_SIZE (5ull << 30)
static int             g_dmem_fd = -1;
static uint64_t        g_dmem_next;
static pthread_mutex_t g_dmem_lock = PTHREAD_MUTEX_INITIALIZER;

static int host_prot(int p)
{
    int r = 0;
    if (p & (0x01 | 0x10)) r |= PROT_READ;                 /* CPU/GPU lecture */
    if (p & (0x02 | 0x20)) r |= PROT_READ | PROT_WRITE;    /* CPU/GPU écriture */
    if (p & 0x04)          r |= PROT_READ | PROT_EXEC;
    return r;
}

/* Zone d'adresses des mappages d'application PS5 : le code invité (ex.
 * sceLibcMspaceCreate de libc.prx) rejette les zones situées hors de
 * [0x400000, 0xFC00000000). Un mappage sans adresse imposée est donc placé
 * ici (page PS5 = 16 Kio), jamais dans le haut de l'espace hôte. */
#define APP_MAP_START 0x1000000000ull
#define APP_MAP_END   0xFC00000000ull
#define PS5_PAGE      16384u
static uint64_t        g_vnext = APP_MAP_START;
static pthread_mutex_t g_vlock = PTHREAD_MUTEX_INITIALIZER;

/* mmap avec alignement (puissance de 2, min. 16 Kio) dans la zone PS5. */
static void *map_aligned(void *hint, size_t len, int prot, int flags, int fd, uint64_t off, size_t align)
{
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) return mmap(hint, len, prot, flags, fd, (off_t)off);
    if (align < PS5_PAGE) align = PS5_PAGE;
    len = (len + PS5_PAGE - 1) & ~(size_t)(PS5_PAGE - 1);
    uint64_t a = hint ? (uint64_t)(uintptr_t)hint : 0;
    pthread_mutex_lock(&g_vlock);
    if (a < APP_MAP_START || a >= APP_MAP_END) a = g_vnext;
    void *p = MAP_FAILED;
    for (;;) {
        a = (a + align - 1) & ~(uint64_t)(align - 1);
        if (a + len > APP_MAP_END) { errno = ENOMEM; break; }
        p = mmap((void *)(uintptr_t)a, len, prot, flags | MAP_FIXED_NOREPLACE, fd, (off_t)off);
        if (p != MAP_FAILED) break;
        if (errno != EEXIST) break;
        a += align > PS5_PAGE ? align : PS5_PAGE;     /* occupé : on avance */
    }
    if (p != MAP_FAILED && a + len > g_vnext) g_vnext = a + len;
    pthread_mutex_unlock(&g_vlock);
    return p;
}

static int sceKernelAllocateDirectMemory(int64_t start, int64_t end, size_t len, size_t align, int type, int64_t *out)
{
    (void)type;
    if (!out || !len || (len & 4095) || (align & (align - 1))) return EINVAL_SCE;
    if (align < 4096) align = 4096;
    pthread_mutex_lock(&g_dmem_lock);
    uint64_t a = (g_dmem_next + align - 1) & ~(uint64_t)(align - 1);
    if ((uint64_t)start > a) a = ((uint64_t)start + align - 1) & ~(uint64_t)(align - 1);
    int ok = a + len <= DIRECT_MEM_SIZE && (end <= 0 || a + len <= (uint64_t)end);
    if (ok) g_dmem_next = a + len;
    pthread_mutex_unlock(&g_dmem_lock);
    if (!ok) return SCE_KERNEL_ERR(ENOMEM);
    *out = (int64_t)a;
    return SCE_OK;
}
static int sceKernelAllocateMainDirectMemory(size_t len, size_t align, int type, int64_t *out)
{
    return sceKernelAllocateDirectMemory(0, (int64_t)DIRECT_MEM_SIZE, len, align, type, out);
}
static int sceKernelReleaseDirectMemory(int64_t start, size_t len)
{
    /* rend les pages à l'hôte ; l'espace d'offsets n'est pas réutilisé */
    if (g_dmem_fd >= 0) fallocate(g_dmem_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, start, (off_t)len);
    return SCE_OK;
}
static size_t sceKernelGetDirectMemorySize(void) { return DIRECT_MEM_SIZE; }
static int sceKernelAvailableDirectMemorySize(int64_t start, int64_t end, size_t align, int64_t *ostart, size_t *osize)
{
    (void)end; (void)align;
    pthread_mutex_lock(&g_dmem_lock);
    uint64_t s = g_dmem_next > (uint64_t)start ? g_dmem_next : (uint64_t)start;
    pthread_mutex_unlock(&g_dmem_lock);
    if (ostart) *ostart = (int64_t)s;
    if (osize) *osize = s < DIRECT_MEM_SIZE ? DIRECT_MEM_SIZE - s : 0;
    return SCE_OK;
}

#define SCE_MAP_FIXED 0x10
static int sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, int64_t dstart, size_t align)
{
    if (!addr || !len || g_dmem_fd < 0) return EINVAL_SCE;
    int f = MAP_SHARED | ((flags & SCE_MAP_FIXED) ? MAP_FIXED : 0);
    void *p = map_aligned(*addr, len, host_prot(prot), f, g_dmem_fd, (uint64_t)dstart, align);
    if (p == MAP_FAILED) return sce_err(errno);
    *addr = p;
    return SCE_OK;
}
static int sceKernelMapNamedDirectMemory(void **addr, size_t len, int prot, int flags, int64_t dstart,
                                         size_t align, const char *name)
{
    (void)name;
    return sceKernelMapDirectMemory(addr, len, prot, flags, dstart, align);
}
static int sceKernelMapFlexibleMemory(void **addr, size_t len, int prot, int flags)
{
    if (!addr || !len) return EINVAL_SCE;
    int f = MAP_PRIVATE | MAP_ANONYMOUS | ((flags & SCE_MAP_FIXED) ? MAP_FIXED : 0);
    void *p = map_aligned(*addr, len, host_prot(prot), f, -1, 0, PS5_PAGE);
    if (p == MAP_FAILED) return sce_err(errno);
    *addr = p;
    return SCE_OK;
}
static int sceKernelMapNamedFlexibleMemory(void **addr, size_t len, int prot, int flags, const char *name)
{
    (void)name;
    return sceKernelMapFlexibleMemory(addr, len, prot, flags);
}
/* NID 4h6F1LLbTiw (nom inconnu) : le tas interne de la libc l'appelle sous
 * la forme (void **addr, len, prot=3, flags=0x8000, arg5) pour obtenir ses
 * segments, exactement comme MapNamedFlexibleMemory ; le 5e argument n'est
 * pas interprété. Mémoire hôte réelle, ou erreur explicite. */
static int kernel_libc_heap_map(void **addr, size_t len, int prot, int flags, const void *arg5)
{
    (void)arg5;
    return sceKernelMapFlexibleMemory(addr, len, prot, flags);
}
/* ======================================================================
 * Sémaphores noyau (sceKernel*Sema). Le descripteur invité est un
 * pointeur vers l'objet hôte. Erreurs : ETIMEDOUT (60), EBUSY (16),
 * ECANCELED (85) après Cancel, EACCES (13) si supprimé pendant l'attente.
 * ==================================================================== */

typedef struct {
    pthread_mutex_t mx;
    pthread_cond_t cv;
    int count, max, nwait;
    unsigned gen;           /* incrémenté par Cancel */
    int deleted;
} ksema;

static int sceKernelCreateSema(ksema **out, const char *name, uint32_t attr, int init, int max, void *opt)
{
    (void)name; (void)attr; (void)opt;
    if (!out || init < 0 || max <= 0 || init > max) return EINVAL_SCE;
    ksema *k = calloc(1, sizeof *k);
    if (!k) return SCE_KERNEL_ERR(ENOMEM);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&k->cv, &ca);
    pthread_condattr_destroy(&ca);
    pthread_mutex_init(&k->mx, NULL);
    k->count = init; k->max = max;
    *out = k;
    return SCE_OK;
}

static int sceKernelWaitSema(ksema *k, int need, uint32_t *timeout_us)
{
    if (!k || need <= 0 || need > k->max) return EINVAL_SCE;
    uint64_t deadline = timeout_us ? now_ns() + (uint64_t)*timeout_us * 1000 : 0;
    int rc = SCE_OK;
    pthread_mutex_lock(&k->mx);
    unsigned gen = k->gen;
    k->nwait++;
    while (k->count < need) {
        if (k->deleted)    { rc = SCE_KERNEL_ERR(13); break; }
        if (k->gen != gen) { rc = SCE_KERNEL_ERR(85); break; }
        if (timeout_us) {
            struct timespec ts = { (time_t)(deadline / 1000000000ull), (long)(deadline % 1000000000ull) };
            if (pthread_cond_timedwait(&k->cv, &k->mx, &ts) == ETIMEDOUT && k->count < need) {
                rc = SCE_KERNEL_ERR(60); break;
            }
        } else {
            pthread_cond_wait(&k->cv, &k->mx);
        }
    }
    if (rc == SCE_OK) k->count -= need;
    k->nwait--;
    if (k->deleted) pthread_cond_broadcast(&k->cv);   /* réveille Delete */
    pthread_mutex_unlock(&k->mx);
    if (timeout_us) {
        uint64_t t = now_ns();
        *timeout_us = t >= deadline ? 0 : (uint32_t)((deadline - t) / 1000);
    }
    return rc;
}

static int sceKernelPollSema(ksema *k, int need)
{
    if (!k || need <= 0 || need > k->max) return EINVAL_SCE;
    pthread_mutex_lock(&k->mx);
    int ok = k->count >= need;
    if (ok) k->count -= need;
    pthread_mutex_unlock(&k->mx);
    return ok ? SCE_OK : SCE_KERNEL_ERR(16);
}

static int sceKernelSignalSema(ksema *k, int n)
{
    if (!k || n <= 0) return EINVAL_SCE;
    pthread_mutex_lock(&k->mx);
    int ok = k->count <= k->max - n;
    if (ok) { k->count += n; pthread_cond_broadcast(&k->cv); }
    pthread_mutex_unlock(&k->mx);
    return ok ? SCE_OK : EINVAL_SCE;
}

/* n >= 0 devient le nouveau compteur ; n < 0 le laisse inchangé. */
static int sceKernelCancelSema(ksema *k, int n, int *waiters)
{
    if (!k || n > k->max) return EINVAL_SCE;
    pthread_mutex_lock(&k->mx);
    if (waiters) *waiters = k->nwait;
    if (n >= 0) k->count = n;
    k->gen++;
    pthread_cond_broadcast(&k->cv);
    pthread_mutex_unlock(&k->mx);
    return SCE_OK;
}

static int sceKernelDeleteSema(ksema *k)
{
    if (!k) return EINVAL_SCE;
    pthread_mutex_lock(&k->mx);
    k->deleted = 1;
    pthread_cond_broadcast(&k->cv);
    while (k->nwait) pthread_cond_wait(&k->cv, &k->mx);
    pthread_mutex_unlock(&k->mx);
    pthread_cond_destroy(&k->cv);
    pthread_mutex_destroy(&k->mx);
    free(k);
    return SCE_OK;
}

/* ======================================================================
 * Event flags (sceKernel*EventFlag) : motif 64 bits protégé par mutex.
 * Modes : AND 1, OR 2, CLEAR_ALL 0x10, CLEAR_PAT 0x20. Attr 0x10 = un seul
 * attendant (EPERM sinon). Mêmes codes d'erreur que les sémaphores.
 * ==================================================================== */
#define EF_AND 1
#define EF_OR 2
#define EF_CLEAR_ALL 0x10
#define EF_CLEAR_PAT 0x20
#define EF_ATTR_SINGLE 0x10

typedef struct {
    pthread_mutex_t mx;
    pthread_cond_t cv;
    uint64_t bits;
    uint32_t attr;
    int nwait, deleted;
    unsigned gen;
} keflag;

static int ef_mode_ok(uint32_t m)
{
    uint32_t w = m & 3, c = m & 0x30;
    return (w == EF_AND || w == EF_OR) && c != 0x30 && !(m & ~0x33u);
}
static int ef_match(keflag *f, uint64_t pat, uint32_t m)
{
    return (m & EF_AND) ? (f->bits & pat) == pat : (f->bits & pat) != 0;
}
static void ef_consume(keflag *f, uint64_t pat, uint32_t m, uint64_t *res)
{
    if (res) *res = f->bits;
    if (m & EF_CLEAR_ALL) f->bits = 0;
    else if (m & EF_CLEAR_PAT) f->bits &= ~pat;
}

static int sceKernelCreateEventFlag(keflag **out, const char *name, uint32_t attr, uint64_t init, void *opt)
{
    (void)name; (void)opt;
    if (!out) return EINVAL_SCE;
    keflag *f = calloc(1, sizeof *f);
    if (!f) return SCE_KERNEL_ERR(ENOMEM);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&f->cv, &ca);
    pthread_condattr_destroy(&ca);
    pthread_mutex_init(&f->mx, NULL);
    f->bits = init; f->attr = attr;
    *out = f;
    return SCE_OK;
}

static int sceKernelWaitEventFlag(keflag *f, uint64_t pat, uint32_t mode, uint64_t *res, uint32_t *timeout_us)
{
    if (!f || !pat || !ef_mode_ok(mode)) return EINVAL_SCE;
    uint64_t deadline = timeout_us ? now_ns() + (uint64_t)*timeout_us * 1000 : 0;
    int rc = SCE_OK;
    pthread_mutex_lock(&f->mx);
    if ((f->attr & EF_ATTR_SINGLE) && f->nwait) { pthread_mutex_unlock(&f->mx); return SCE_KERNEL_ERR(EPERM); }
    unsigned gen = f->gen;
    f->nwait++;
    while (!ef_match(f, pat, mode)) {
        if (f->deleted)    { rc = SCE_KERNEL_ERR(13); break; }
        if (f->gen != gen) { rc = SCE_KERNEL_ERR(85); break; }
        if (timeout_us) {
            struct timespec ts = { (time_t)(deadline / 1000000000ull), (long)(deadline % 1000000000ull) };
            if (pthread_cond_timedwait(&f->cv, &f->mx, &ts) == ETIMEDOUT && !ef_match(f, pat, mode)) {
                rc = SCE_KERNEL_ERR(60); break;
            }
        } else {
            pthread_cond_wait(&f->cv, &f->mx);
        }
    }
    if (rc == SCE_OK) ef_consume(f, pat, mode, res);
    else if (res) *res = f->bits;
    f->nwait--;
    if (f->deleted) pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->mx);
    if (timeout_us) {
        uint64_t t = now_ns();
        *timeout_us = t >= deadline ? 0 : (uint32_t)((deadline - t) / 1000);
    }
    return rc;
}

static int sceKernelPollEventFlag(keflag *f, uint64_t pat, uint32_t mode, uint64_t *res)
{
    if (!f || !pat || !ef_mode_ok(mode)) return EINVAL_SCE;
    pthread_mutex_lock(&f->mx);
    int ok = ef_match(f, pat, mode);
    if (ok) ef_consume(f, pat, mode, res);
    else if (res) *res = f->bits;
    pthread_mutex_unlock(&f->mx);
    return ok ? SCE_OK : SCE_KERNEL_ERR(16);
}

static int sceKernelSetEventFlag(keflag *f, uint64_t bits)
{
    if (!f) return EINVAL_SCE;
    pthread_mutex_lock(&f->mx);
    f->bits |= bits;
    pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->mx);
    return SCE_OK;
}

static int sceKernelClearEventFlag(keflag *f, uint64_t bits)
{
    if (!f) return EINVAL_SCE;
    pthread_mutex_lock(&f->mx);
    f->bits &= bits;
    pthread_mutex_unlock(&f->mx);
    return SCE_OK;
}

static int sceKernelCancelEventFlag(keflag *f, uint64_t bits, int *waiters)
{
    if (!f) return EINVAL_SCE;
    pthread_mutex_lock(&f->mx);
    if (waiters) *waiters = f->nwait;
    f->bits = bits;
    f->gen++;
    pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->mx);
    return SCE_OK;
}

static int sceKernelDeleteEventFlag(keflag *f)
{
    if (!f) return EINVAL_SCE;
    pthread_mutex_lock(&f->mx);
    f->deleted = 1;
    pthread_cond_broadcast(&f->cv);
    while (f->nwait) pthread_cond_wait(&f->cv, &f->mx);
    pthread_mutex_unlock(&f->mx);
    pthread_cond_destroy(&f->cv);
    pthread_mutex_destroy(&f->mx);
    free(f);
    return SCE_OK;
}

/* Masque de signaux invité (sigset BSD, 128 bits), tenu par thread : les
 * signaux hôtes ne sont jamais livrés au code invité, donc ce masque est
 * l'état complet visible par le jeu. how : 1 BLOCK, 2 UNBLOCK, 3 SETMASK. */
static _Thread_local uint32_t g_sigmask[4];
static int posix_sigprocmask(int how, const uint32_t *set, uint32_t *oset)
{
    if (set && (how < 1 || how > 3)) { errno = EINVAL; return -1; }
    uint32_t old[4];
    memcpy(old, g_sigmask, sizeof old);
    if (set) {
        for (int i = 0; i < 4; i++) {
            if (how == 1) g_sigmask[i] |= set[i];
            else if (how == 2) g_sigmask[i] &= ~set[i];
            else g_sigmask[i] = set[i];
        }
        g_sigmask[0] &= ~((1u << 8) | (1u << 16));   /* SIGKILL(9), SIGSTOP(17) */
    }
    if (oset) memcpy(oset, old, sizeof old);
    return 0;
}

/* Exceptions invitées (sceKernelInstallExceptionHandler / RaiseException).
 * Unity s'en sert pour son « stop-the-world » du GC : RaiseException(thread,
 * 30) interrompt le thread cible, dont le handler lit le contexte puis
 * attend. Chaque signal PS5 est porté par un signal temps réel hôte ; le
 * handler hôte traduit le ucontext Linux vers la disposition FreeBSD/PS5
 * (masque à 0, mcontext aligné sur 64 octets à +0x40) et appelle le handler
 * invité sur le thread cible. Les signaux matériels (SIGILL/FPE/BUS/SEGV)
 * ne sont pas pris en charge : erreur explicite. */
#include <signal.h>
#include <ucontext.h>
#define EXC_MAX 8
static struct { int sig; void (*fn)(int, void *); } g_exc[EXC_MAX];
static pthread_mutex_t g_exc_lock = PTHREAD_MUTEX_INITIALIZER;

static void exc_host_handler(int hs, siginfo_t *si, void *uc_)
{
    (void)si;
    int k = hs - SIGRTMIN - 1;
    if (k < 0 || k >= EXC_MAX) return;
    void (*fn)(int, void *) = __atomic_load_n(&g_exc[k].fn, __ATOMIC_ACQUIRE);
    if (!fn) return;
    const greg_t *g = ((ucontext_t *)uc_)->uc_mcontext.gregs;
    _Alignas(64) uint64_t bsd[0x500 / 8];
    memset(bsd, 0, sizeof bsd);
    uint64_t *mc = bsd + 0x40 / 8;              /* struct mcontext FreeBSD amd64 */
    mc[0x08/8] = g[REG_RDI]; mc[0x10/8] = g[REG_RSI]; mc[0x18/8] = g[REG_RDX];
    mc[0x20/8] = g[REG_RCX]; mc[0x28/8] = g[REG_R8];  mc[0x30/8] = g[REG_R9];
    mc[0x38/8] = g[REG_RAX]; mc[0x40/8] = g[REG_RBX]; mc[0x48/8] = g[REG_RBP];
    mc[0x50/8] = g[REG_R10]; mc[0x58/8] = g[REG_R11]; mc[0x60/8] = g[REG_R12];
    mc[0x68/8] = g[REG_R13]; mc[0x70/8] = g[REG_R14]; mc[0x78/8] = g[REG_R15];
    mc[0x98/8] = g[REG_ERR]; mc[0xa0/8] = g[REG_RIP]; mc[0xb0/8] = g[REG_EFL];
    mc[0xb8/8] = g[REG_RSP];
    fn(g_exc[k].sig, bsd);
}

static int exc_slot(int sig)
{
    for (int i = 0; i < EXC_MAX; i++) if (g_exc[i].sig == sig) return i;
    return -1;
}

static int sceKernelInstallExceptionHandler(int sig, void *handler)
{
    if (sig <= 0 || sig > 128 || !handler) return EINVAL_SCE;
    if (sig == 4 || sig == 8 || sig == 10 || sig == 11) {
        LOG_INFO("sceKernelInstallExceptionHandler(%d) : signal matériel non supporté", sig);
        return SCE_KERNEL_ERR(ENOSYS);
    }
    pthread_mutex_lock(&g_exc_lock);
    int k = exc_slot(sig);
    if (k < 0) for (int i = 0; i < EXC_MAX; i++) if (!g_exc[i].sig) { k = i; break; }
    if (k < 0 || SIGRTMIN + 1 + k > SIGRTMAX) { pthread_mutex_unlock(&g_exc_lock); return SCE_KERNEL_ERR(ENOMEM); }
    struct sigaction sa = {0};
    sa.sa_sigaction = exc_host_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    g_exc[k].sig = sig;
    __atomic_store_n(&g_exc[k].fn, (void (*)(int, void *))handler, __ATOMIC_RELEASE);
    int e = sigaction(SIGRTMIN + 1 + k, &sa, NULL);
    pthread_mutex_unlock(&g_exc_lock);
    if (e) return SCE_KERNEL_ERR(errno);
    LOG_INFO("sceKernelInstallExceptionHandler(%d, %p) -> signal hôte %d", sig, handler, SIGRTMIN + 1 + k);
    return SCE_OK;
}

static int sceKernelRemoveExceptionHandler(int sig)
{
    pthread_mutex_lock(&g_exc_lock);
    int k = exc_slot(sig);
    if (k >= 0) {
        signal(SIGRTMIN + 1 + k, SIG_IGN);
        __atomic_store_n(&g_exc[k].fn, NULL, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_exc_lock);
    return k < 0 ? EINVAL_SCE : SCE_OK;
}

static int sceKernelRaiseException(gthread *t, int sig)
{
    if (!t) return SCE_KERNEL_ERR(3);                  /* ESRCH */
    int k = exc_slot(sig);
    if (k < 0 || !__atomic_load_n(&g_exc[k].fn, __ATOMIC_ACQUIRE)) return EINVAL_SCE;
    int e = pthread_kill(gthread_pthread(t), SIGRTMIN + 1 + k);
    return e ? SCE_KERNEL_ERR(e) : SCE_OK;
}

#define SCE_MAP_NO_OVERWRITE 0x80
/* Réserve une plage d'adresses sans mémoire derrière (PROT_NONE) ; le jeu y
 * place ensuite ses mappings avec SCE_MAP_FIXED. */
static int sceKernelReserveVirtualRange(void **addr, size_t len, int flags, size_t align)
{
    if (!addr || !len || (len & 0x3fff) || (align & (align - 1))) return EINVAL_SCE;
    int f = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    if (flags & SCE_MAP_FIXED) f |= (flags & SCE_MAP_NO_OVERWRITE) ? MAP_FIXED_NOREPLACE : MAP_FIXED;
    void *p = map_aligned(*addr, len, PROT_NONE, f, -1, 0, align);
    if (p == MAP_FAILED) return sce_err(errno);
    *addr = p;
    return SCE_OK;
}

/* SceKernelVirtualQueryInfo (0x48 octets). */
typedef struct {
    uint64_t start, end;
    int64_t offset;
    int32_t protection, memory_type;
    uint8_t flags;          /* bit0 flexible, bit1 directe, bit2 pile, bit3 pool, bit4 engagée */
    char name[32];
} __attribute__((packed, aligned(8))) vq_info;
_Static_assert(sizeof(vq_info) == 0x48, "taille SceKernelVirtualQueryInfo");

#define SCE_VQ_FIND_NEXT 1
/* Décrit la région contenant addr (ou la suivante avec FIND_NEXT) d'après
 * /proc/self/maps. Une région anonyme PROT_NONE est une réservation non
 * engagée ; la mémoire directe est reconnue au memfd ps5emu-dmem. */
static int sceKernelVirtualQuery(const void *addr, int flags, vq_info *info, size_t size)
{
    if (!info || size < sizeof *info) return EINVAL_SCE;
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return sce_err(errno);
    uintptr_t a = (uintptr_t)addr;
    char line[512];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo, hi, off;
        char perm[5];
        int pos = 0;
        if (sscanf(line, "%lx-%lx %4s %lx %*s %*s%n", &lo, &hi, perm, &off, &pos) < 4) continue;
        if (hi <= a) continue;
        if (lo > a && !(flags & SCE_VQ_FIND_NEXT)) break;
        const char *path = line + pos;
        while (*path == ' ') path++;
        int direct = strstr(path, "ps5emu-dmem") != NULL;
        int none = perm[0] != 'r' && perm[1] != 'w' && perm[2] != 'x';
        memset(info, 0, sizeof *info);
        info->start = lo;
        info->end = hi;
        info->offset = direct ? (int64_t)off : 0;
        info->protection = (perm[0] == 'r' ? 0x01 : 0) | (perm[1] == 'w' ? 0x02 : 0) | (perm[2] == 'x' ? 0x04 : 0);
        if (direct)     info->flags = 0x02 | 0x10;
        else if (!none) info->flags = 0x01 | 0x10;
        if (!strncmp(path, "[stack", 6)) info->flags |= 0x04;
        found = 1;
        break;
    }
    fclose(f);
    return found ? SCE_OK : SCE_KERNEL_ERR(13);   /* EACCES : aucune région */
}
/* IsStack(addr, &début, &fin) : bornes de la pile du thread courant si addr
 * y est, sinon bornes nulles (non-pile). */
static int sceKernelIsStack(const void *addr, void **start, void **end)
{
    void *lo = NULL, *hi = NULL;
    pthread_attr_t ha;
    if (!pthread_getattr_np(pthread_self(), &ha)) {
        void *sa; size_t sz;
        if (!pthread_attr_getstack(&ha, &sa, &sz) &&
            (const char *)addr >= (char *)sa && (const char *)addr < (char *)sa + sz) {
            lo = sa; hi = (char *)sa + sz;
        }
        pthread_attr_destroy(&ha);
    }
    if (start) *start = lo;
    if (end) *end = hi;
    return SCE_OK;
}
static int sceKernelIsAddressSanitizerEnabled(void) { return 0; }
static int sceKernelMunmap(void *addr, size_t len)          { return munmap(addr, len) ? sce_err(errno) : SCE_OK; }
static int sceKernelMprotect(void *addr, size_t len, int p) { return mprotect(addr, len, host_prot(p)) ? sce_err(errno) : SCE_OK; }

/* ======================================================================
 * Fichiers : /app0 (et /hostapp) = répertoire de l'eboot. Les autres
 * chemins absolus sont refusés (pas d'accès libre au système hôte).
 * ==================================================================== */

static int xlate(const char *p, char *buf, size_t n)
{
    if (!p) return -1;
    size_t k = 0;
    if (!strncmp(p, "/app0", 5) && (p[5] == '/' || !p[5])) k = 5;
    else if (!strncmp(p, "/hostapp", 8) && (p[8] == '/' || !p[8])) k = 8;
    else if (!strcmp(p, "/dev/urandom") || !strcmp(p, "/dev/random"))
        return snprintf(buf, n, "%s", "/dev/urandom") < (int)n ? 0 : -1;   /* entropie hôte */
    else if (p[0] == '/') return -1;
    if (k == 0) return snprintf(buf, n, "%s/%s", g_emu.app0, p) < (int)n ? 0 : -1;
    if (strstr(p, "/../")) return -1;
    return snprintf(buf, n, "%s%s", g_emu.app0, p + k) < (int)n ? 0 : -1;
}
static int host_oflags(int f)
{
    int r = f & 3;                       /* RDONLY/WRONLY/RDWR identiques */
    if (f & 0x4)     r |= O_NONBLOCK;
    if (f & 0x8)     r |= O_APPEND;
    if (f & 0x200)   r |= O_CREAT;
    if (f & 0x400)   r |= O_TRUNC;
    if (f & 0x800)   r |= O_EXCL;
    if (f & 0x20000) r |= O_DIRECTORY;
    return r | O_CLOEXEC;
}
static int file_open(const char *path, int flags, int mode)
{
    char buf[4096 + 256];
    if (xlate(path, buf, sizeof buf)) { LOG_INFO("open « %s » : chemin non pris en charge", path ? path : "(null)"); return -ENOENT; }
    int fd = open(buf, host_oflags(flags), mode ? mode : 0644);
    if (fd < 0) { int e = errno; LOG_INFO("open « %s » (0x%x) : %s", path, flags, strerror(e)); return -e; }
    LOG_INFO("open « %s » -> fd %d", path, fd);
    return fd;
}
static int sceKernelOpen(const char *path, int flags, int mode)
{
    int r = file_open(path, flags, mode);
    return r < 0 ? sce_err(-r) : r;
}
static int sceKernelClose(int fd)                         { return close(fd) ? sce_err(errno) : SCE_OK; }
static int64_t sceKernelRead(int fd, void *b, size_t n)   { ssize_t r = read(fd, b, n);  return r < 0 ? sce_err(errno) : r; }
static int64_t sceKernelWrite(int fd, const void *b, size_t n) { ssize_t r = write(fd, b, n); return r < 0 ? sce_err(errno) : r; }
static int64_t sceKernelLseek(int fd, int64_t off, int wh){ off_t r = lseek(fd, off, wh); return r < 0 ? sce_err(errno) : r; }
static int64_t sceKernelPread(int fd, void *b, size_t n, int64_t off)  { ssize_t r = pread(fd, b, n, off); return r < 0 ? sce_err(errno) : r; }

/* struct stat FreeBSD (disposition PS4, 120 octets) : seuls mode, taille,
 * blocs et dates sont remplis. */
static void fill_bsd_stat(uint8_t *o, const struct stat *st)
{
    memset(o, 0, 120);
    uint16_t mode = (uint16_t)st->st_mode;
    int64_t sz = st->st_size, blk = st->st_blocks;
    uint32_t bs = (uint32_t)st->st_blksize;
    memcpy(o + 8, &mode, 2);
    memcpy(o + 24, &st->st_atim, 16);
    memcpy(o + 40, &st->st_mtim, 16);
    memcpy(o + 56, &st->st_ctim, 16);
    memcpy(o + 72, &sz, 8);
    memcpy(o + 80, &blk, 8);
    memcpy(o + 88, &bs, 4);
}
static int sceKernelStat(const char *path, uint8_t *out)
{
    char buf[4096 + 256];
    struct stat st;
    if (xlate(path, buf, sizeof buf) || stat(buf, &st)) { LOG_INFO("stat « %s » : introuvable", path ? path : "(null)"); return SCE_KERNEL_ERR(ENOENT); }
    if (out) fill_bsd_stat(out, &st);
    return SCE_OK;
}
static int sceKernelFstat(int fd, uint8_t *out)
{
    struct stat st;
    if (fstat(fd, &st)) return sce_err(errno);
    if (out) fill_bsd_stat(out, &st);
    return SCE_OK;
}

/* Alias POSIX : -1 et errno (FreeBSD) via __error(). */
static __thread int t_guest_errno;
static int *posix_error(void) { return &t_guest_errno; }
static int posix_ret(int64_t r) { if (r < 0) { t_guest_errno = bsd_errno((int)-r); return -1; } return (int)r; }
static int posix_open(const char *p, int f, int m) { return posix_ret(file_open(p, f, m)); }
static int posix_close(int fd) { return posix_ret(close(fd) ? -errno : 0); }
static int64_t posix_read(int fd, void *b, size_t n)  { ssize_t r = read(fd, b, n);  if (r < 0) { t_guest_errno = bsd_errno(errno); return -1; } return r; }
static int64_t posix_write(int fd, const void *b, size_t n) { ssize_t r = write(fd, b, n); if (r < 0) { t_guest_errno = bsd_errno(errno); return -1; } return r; }
static int64_t posix_lseek(int fd, int64_t off, int wh) { off_t r = lseek(fd, off, wh); if (r < 0) { t_guest_errno = bsd_errno(errno); return -1; } return r; }
static int posix_fstat(int fd, uint8_t *out)
{
    struct stat st;
    if (fstat(fd, &st)) { t_guest_errno = bsd_errno(errno); return -1; }
    if (out) fill_bsd_stat(out, &st);
    return 0;
}

/* ======================================================================
 * Apr / Ampr : lecture de fichiers par « command buffers ».
 * Le jeu résout des chemins /app0 en identifiants (ids + tailles), écrit
 * des commandes ReadFile dans un command buffer, le soumet puis attend.
 * Notre implémentation : ids = index d'une table de fd hôtes ; les
 * commandes sont encodées (format propre à l'émulateur) dans le tampon
 * fourni par SetBuffer ; Submit exécute les lectures (pread) de façon
 * synchrone, Wait n'a donc plus rien à attendre.
 * Objet command buffer invité (0x28 octets, alloué par le jeu) :
 *   +0x00 base du tampon, +0x08 capacité, +0x10 octets utilisés.
 * ==================================================================== */

#define APR_MAX_FILES 4096
typedef struct { char *path; int fd; uint64_t size; } apr_file;
static apr_file        g_apr[APR_MAX_FILES];
static uint32_t        g_apr_n;
static pthread_mutex_t g_apr_mx = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint     g_apr_wait_id;

typedef struct { uint32_t op, file; uint64_t dest, size, off; } apr_cmd;
enum { APR_OP_READ = 1 };
typedef struct { uint8_t *buf; uint64_t cap, used; } apr_cb;   /* vue sur l'objet invité */

/* Renvoie l'id (>= 0) ou -errno. Les fichiers restent ouverts (un fd par chemin distinct). */
static int apr_resolve_one(const char *path, uint64_t *size)
{
    char buf[4096 + 256];
    if (xlate(path, buf, sizeof buf)) return -ENOENT;
    pthread_mutex_lock(&g_apr_mx);
    int id = -1;
    for (uint32_t i = 0; i < g_apr_n; i++) if (!strcmp(g_apr[i].path, buf)) { id = (int)i; break; }
    if (id < 0) {
        int fd = open(buf, O_RDONLY | O_CLOEXEC), e = errno;
        struct stat st;
        if (fd < 0) id = -e;
        else if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); id = -EISDIR; }
        else if (g_apr_n == APR_MAX_FILES || !(g_apr[g_apr_n].path = strdup(buf))) { close(fd); id = -ENFILE; }
        else { g_apr[g_apr_n].fd = fd; g_apr[g_apr_n].size = (uint64_t)st.st_size; id = (int)g_apr_n; __atomic_store_n(&g_apr_n, g_apr_n + 1, __ATOMIC_RELEASE); }
    }
    if (id >= 0) *size = g_apr[id].size;
    pthread_mutex_unlock(&g_apr_mx);
    return id;
}

static int sceKernelAprResolveFilepathsToIdsAndFileSizes(const char **paths, uint32_t n, uint32_t *ids,
                                                         uint64_t *sizes, uint32_t *err_index)
{
    if (!paths || !ids || !sizes) { t_guest_errno = bsd_errno(EINVAL); return -1; }
    for (uint32_t i = 0; i < n; i++) {
        uint64_t sz = 0;
        int id = apr_resolve_one(paths[i], &sz);
        if (id < 0) {
            LOG_INFO("Apr : résolution de « %s » impossible : %s", paths[i] ? paths[i] : "(null)", strerror(-id));
            if (err_index) *err_index = i;
            t_guest_errno = bsd_errno(-id);
            return -1;
        }
        ids[i] = (uint32_t)id; sizes[i] = sz;
    }
    return 0;
}

static int sceAmprCommandBufferConstructor(apr_cb *cb) { if (!cb) return SCE_KERNEL_ERR(EINVAL); memset(cb, 0, 0x28); return SCE_OK; }
static int sceAmprAprCommandBufferConstructor(apr_cb *cb) { return cb ? SCE_OK : SCE_KERNEL_ERR(EINVAL); }
static int sceAmprCommandBufferSetBuffer(apr_cb *cb, void *buf, uint64_t cap)
{
    if (!cb || !buf) return SCE_KERNEL_ERR(EINVAL);
    cb->buf = buf; cb->cap = cap; cb->used = 0;
    return SCE_OK;
}
static int sceAmprCommandBufferReset(apr_cb *cb) { if (!cb) return SCE_KERNEL_ERR(EINVAL); cb->used = 0; return SCE_OK; }
static int sceAmprAprCommandBufferReadFile(apr_cb *cb, void *p1, void *p2, uint32_t file, void *dest,
                                           uint64_t size, uint64_t off)
{
    (void)p1; (void)p2;
    if (!cb || !cb->buf) return SCE_KERNEL_ERR(EINVAL);
    if (cb->used + sizeof(apr_cmd) > cb->cap) return SCE_KERNEL_ERR(ENOMEM);
    apr_cmd c = { APR_OP_READ, file, (uint64_t)(uintptr_t)dest, size, off };
    memcpy(cb->buf + cb->used, &c, sizeof c);
    cb->used += sizeof c;
    return SCE_OK;
}

/* Exécute les commandes ; *result = 0 ou code d'erreur de la première commande en échec. */
static int sceKernelAprSubmitCommandBufferAndGetResult(apr_cb *cb, int prio, uint64_t *result, uint32_t *wait_id)
{
    (void)prio;
    if (!cb || !cb->buf) { t_guest_errno = bsd_errno(EINVAL); return -1; }
    uint64_t res = 0;
    for (uint64_t o = 0; o + sizeof(apr_cmd) <= cb->used && !res; o += sizeof(apr_cmd)) {
        apr_cmd c;
        memcpy(&c, cb->buf + o, sizeof c);
        if (c.op != APR_OP_READ || c.file >= __atomic_load_n(&g_apr_n, __ATOMIC_ACQUIRE)) { res = (uint32_t)SCE_KERNEL_ERR(EINVAL); break; }
        int fd = g_apr[c.file].fd;
        uint8_t *d = (uint8_t *)(uintptr_t)c.dest;
        uint64_t done = 0;
        while (done < c.size) {
            ssize_t r = pread(fd, d + done, c.size - done, (off_t)(c.off + done));
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) {
                int e = r < 0 ? errno : EIO;
                LOG_ERR("Apr : lecture de %s (0x%llx octets à 0x%llx) : %s", g_apr[c.file].path,
                        (unsigned long long)c.size, (unsigned long long)c.off, r < 0 ? strerror(e) : "fin de fichier");
                res = (uint32_t)sce_err(e);
                break;
            }
            done += (uint64_t)r;
        }
    }
    cb->used = 0;
    if (result) *result = res;
    if (wait_id) *wait_id = atomic_fetch_add(&g_apr_wait_id, 1) + 1;
    return 0;
}
/* Submit est synchrone : il n'y a jamais rien en attente. */
static int sceKernelAprWaitCommandBuffer(uint32_t id) { (void)id; return 0; }

/* ======================================================================
 * Files d'événements (equeue)
 * ==================================================================== */

#define EQ_SLOTS 32
struct equeue {
    sem_t           sem;
    pthread_mutex_t reg;
    _Atomic int     n;
    struct {
        uint64_t         ident;
        void            *udata;
        int16_t          filter;
        _Atomic int64_t  data;
        _Atomic uint32_t pending;
    } s[EQ_SLOTS];
};

int equeue_add(equeue *q, uint64_t ident, int16_t filter, void *udata)
{
    pthread_mutex_lock(&q->reg);
    int n = atomic_load(&q->n), r = -1;
    for (int i = 0; i < n; i++)
        if (q->s[i].ident == ident && q->s[i].filter == filter) { q->s[i].udata = udata; r = i; }
    if (r < 0 && n < EQ_SLOTS) {
        q->s[n].ident = ident; q->s[n].filter = filter; q->s[n].udata = udata;
        atomic_store(&q->s[n].pending, 0);
        atomic_store(&q->n, n + 1);
        r = n;
    }
    pthread_mutex_unlock(&q->reg);
    return r;
}

void equeue_trigger(equeue *q, int slot, int64_t data)
{
    atomic_store_explicit(&q->s[slot].data, data, memory_order_relaxed);
    atomic_fetch_add_explicit(&q->s[slot].pending, 1, memory_order_release);
    sem_post(&q->sem);
}

static int sceKernelCreateEqueue(equeue **out, const char *name)
{
    (void)name;
    if (!out) return EINVAL_SCE;
    equeue *q = calloc(1, sizeof *q);
    if (!q) return SCE_KERNEL_ERR(ENOMEM);
    sem_init(&q->sem, 0, 0);
    pthread_mutex_init(&q->reg, NULL);
    *out = q;
    return SCE_OK;
}
static int sceKernelDeleteEqueue(equeue *q)
{
    if (!q) return SCE_KERNEL_ERR(EBADF);
    /* gardée : un déclencheur concurrent pourrait encore y écrire */
    return SCE_OK;
}
static int sceKernelWaitEqueue(equeue *q, sce_kevent *ev, int num, int *out, const uint32_t *timeout_us)
{
    if (!q || !ev || num < 1) return EINVAL_SCE;
    uint64_t deadline = timeout_us ? now_ns() + (uint64_t)*timeout_us * 1000 : 0;
    for (;;) {
        int got = 0, n = atomic_load_explicit(&q->n, memory_order_acquire);
        for (int i = 0; i < n && got < num; i++) {
            if (!atomic_load_explicit(&q->s[i].pending, memory_order_relaxed)) continue;
            if (!atomic_exchange_explicit(&q->s[i].pending, 0, memory_order_acquire)) continue;
            ev[got].ident  = q->s[i].ident;
            ev[got].filter = q->s[i].filter;
            ev[got].flags  = 0x20;     /* EV_CLEAR */
            ev[got].fflags = 0;
            ev[got].data   = atomic_load_explicit(&q->s[i].data, memory_order_relaxed);
            ev[got].udata  = q->s[i].udata;
            got++;
        }
        if (got) { if (out) *out = got; return SCE_OK; }
        if (!timeout_us) {
            while (sem_wait(&q->sem) && errno == EINTR) {}
        } else {
            uint64_t now = now_ns();
            if (now >= deadline) { if (out) *out = 0; return SCE_KERNEL_ERR(60); }
            struct timespec ts = { (time_t)(deadline / 1000000000ull), (long)(deadline % 1000000000ull) };
            sem_clockwait(&q->sem, CLOCK_MONOTONIC, &ts);
        }
    }
}

/* ======================================================================
 * Processus, divers
 * ==================================================================== */

_Noreturn void hle_exit(int code)
{
    static atomic_int once;
    if (!atomic_exchange(&once, 1)) {
        hle_libc_run_atexit();
        fflush(NULL);
        g_emu.exit_code = code;
        atomic_store(&g_emu.quit, 1);
        sem_post(&g_emu.wake);
    }
    for (;;) pause();            /* le thread principal termine le processus */
}
static _Noreturn void posix__exit(int code)
{
    fflush(NULL);
    g_emu.exit_code = code;
    atomic_store(&g_emu.quit, 1);
    sem_post(&g_emu.wake);
    for (;;) pause();
}

/* Remplace l'application courante par `path` ; le système termine l'appelant.
 * On ne lance aucune autre application : l'appel met fin au processus
 * (chemin "exit" = demande de sortie de l'application). */
static _Noreturn int sceSystemServiceLoadExec(const char *path, char *const argv[])
{
    (void)argv;
    LOG_INFO("sceSystemServiceLoadExec(\"%s\") : fin de l'application", path ? path : "(null)");
    hle_exit(0);
}

/* UUID version 4 (RFC 4122) tiré de l'entropie hôte. */
static int sceKernelUuidCreate(uint8_t *u)
{
    if (!u) return EINVAL_SCE;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return SCE_KERNEL_ERR(errno);
    ssize_t n = read(fd, u, 16);
    close(fd);
    if (n != 16) return SCE_KERNEL_ERR(EIO);
    u[6] = (uint8_t)((u[6] & 0x0f) | 0x40);
    u[8] = (uint8_t)((u[8] & 0x3f) | 0x80);
    return SCE_OK;
}

/* Paramètres système : valeurs dérivées de l'hôte (langue, fuseau horaire). */
#define SYSSVC_ERR_PARAMETER ((int)0x80A10003)
static int sceSystemServiceParamGetInt(int id, int32_t *v)
{
    if (!v) return SYSSVC_ERR_PARAMETER;
    switch (id) {
    case 1: {                                     /* LANG */
        const char *l = getenv("LANG");
        *v = (l && !strncmp(l, "fr", 2)) ? 2 : 1; /* 2 = français, 1 = anglais US */
        return SCE_OK;
    }
    case 2: *v = 0; return SCE_OK;                /* DATE_FORMAT : AAAA/MM/JJ */
    case 3: *v = 1; return SCE_OK;                /* TIME_FORMAT : 24 h */
    case 4: {                                     /* TIME_ZONE : minutes par rapport à UTC */
        time_t t = time(NULL); struct tm lt;
        localtime_r(&t, &lt);
        *v = (int32_t)((lt.tm_gmtoff - (lt.tm_isdst > 0 ? 3600 : 0)) / 60);
        return SCE_OK;
    }
    case 5: {                                     /* SUMMERTIME */
        time_t t = time(NULL); struct tm lt;
        localtime_r(&t, &lt);
        *v = lt.tm_isdst > 0;
        return SCE_OK;
    }
    case 7: *v = 0; return SCE_OK;                /* GAME_PARENTAL_LEVEL : désactivé */
    case 1000: *v = 1; return SCE_OK;             /* ENTER_BUTTON_ASSIGN : croix */
    default:
        LOG_ERR("sceSystemServiceParamGetInt(%d) : paramètre inconnu", id);
        return SYSSVC_ERR_PARAMETER;
    }
}

/* Ticks RTC : microsecondes depuis 0001-01-01 00:00 UTC. */
static int sceRtcGetCurrentTick(uint64_t *tick)
{
    if (!tick) return EINVAL_SCE;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    *tick = (uint64_t)(ts.tv_sec + 62135596800LL) * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
    return SCE_OK;
}

static int sceKernelIsNeoMode(void) { return 0; }
static int sceKernelGetCompiledSdkVersion(uint32_t *v) { if (v) *v = 0x05000000; return SCE_OK; }
static int sceKernelGetCurrentCpu(void) { return sched_getcpu(); }
static int sceKernelDebugOutText(int ch, const char *s) { (void)ch; if (s) fputs(s, stderr); return SCE_OK; }
static int sceUserServiceGetInitialUser(int *u) { if (!u) return EINVAL_SCE; *u = 1; return SCE_OK; }
static int sceUserServiceGetUserName(int u, char *buf, size_t n) { (void)u; if (buf && n) snprintf(buf, n, "Joueur1"); return SCE_OK; }
/* yH17Q6NWtVg (libSceUserService) : dépilement d'événement (0 = événement lu -> boucle infinie). */
static int user_yH17Q6NWtVg(void *ev) { (void)ev; return (int)0x80960007u; }

/* ======================================================================
 * Clés TLS (pthread_key_*) : table globale + tableau par thread.
 * Numérotation FreeBSD : clé = indice + 1 (0 jamais valide).
 * ==================================================================== */

#define GKEYS_MAX 256
static struct { _Atomic int used; void (*dtor)(void *); } g_keys[GKEYS_MAX];
static __thread void *t_keyval[GKEYS_MAX];

static int key_create(int *key, void (*dtor)(void *))
{
    if (!key) return EINVAL;
    for (int i = 0; i < GKEYS_MAX; i++) {
        int z = 0;
        if (atomic_compare_exchange_strong(&g_keys[i].used, &z, 1)) {
            g_keys[i].dtor = dtor;
            *key = i + 1;
            return 0;
        }
    }
    return EAGAIN;
}
static int key_delete(int key)
{
    if (key < 1 || key > GKEYS_MAX || !atomic_load(&g_keys[key - 1].used)) return EINVAL;
    g_keys[key - 1].dtor = NULL;
    atomic_store(&g_keys[key - 1].used, 0);
    return 0;
}
static void *key_get(int key)
{
    return (unsigned)(key - 1) < GKEYS_MAX ? t_keyval[key - 1] : NULL;
}
static int key_set(int key, const void *v)
{
    if (key < 1 || key > GKEYS_MAX || !atomic_load(&g_keys[key - 1].used)) return EINVAL;
    t_keyval[key - 1] = (void *)v;
    return 0;
}
/* Appelé par le trampoline à la fin d'un thread invité (TLS encore valide). */
void hle_keys_thread_exit(void)
{
    for (int pass = 0; pass < 4; pass++) {           /* PTHREAD_DESTRUCTOR_ITERATIONS */
        int any = 0;
        for (int i = 0; i < GKEYS_MAX; i++) {
            void *v = t_keyval[i];
            void (*d)(void *) = g_keys[i].dtor;
            if (!v) continue;
            t_keyval[i] = NULL;
            if (d && atomic_load(&g_keys[i].used)) { d(v); any = 1; }
        }
        if (!any) break;
    }
}
static int posix_key_create(int *k, void (*d)(void *)) { return bsd_errno(key_create(k, d)); }
static int posix_key_delete(int k)                     { return key_delete(k); }
static int posix_setspecific(int k, const void *v)     { return key_set(k, v); }
static int scePthreadKeyCreate(int *k, void (*d)(void *)) { return sce_err(key_create(k, d)); }
static int scePthreadKeyDelete(int k)                  { return sce_err(key_delete(k)); }
static int scePthreadSetspecific(int k, const void *v) { return sce_err(key_set(k, v)); }

/* ======================================================================
 * POSIX : mmap (drapeaux FreeBSD), sysconf, fichiers simples.
 * ==================================================================== */

#define BSD_MAP_SHARED  0x0001
#define BSD_MAP_PRIVATE 0x0002
#define BSD_MAP_FIXED   0x0010
#define BSD_MAP_STACK   0x0400
#define BSD_MAP_ANON    0x1000
#define BSD_MAP_EXCL    0x4000
static void *posix_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off)
{
    int f = (flags & BSD_MAP_SHARED) ? MAP_SHARED : MAP_PRIVATE;
    if (flags & BSD_MAP_ANON) { f |= MAP_ANONYMOUS; fd = -1; }
    if (flags & BSD_MAP_FIXED) f |= (flags & BSD_MAP_EXCL) ? MAP_FIXED_NOREPLACE : MAP_FIXED;
    if (flags & BSD_MAP_STACK) f |= MAP_STACK;
    unsigned al = (unsigned)flags >> 24;               /* MAP_ALIGNED(n) */
    size_t align = (al && al < 64) ? (size_t)1 << al : 0;
    void *p = map_aligned(addr, len, host_prot(prot), f, fd, (uint64_t)off, align);
    if (p == MAP_FAILED) { t_guest_errno = bsd_errno(errno); return MAP_FAILED; }
    return p;
}
static int posix_munmap(void *a, size_t n)        { return posix_ret(munmap(a, n) ? -errno : 0); }
static int posix_mprotect(void *a, size_t n, int p){ return posix_ret(mprotect(a, n, host_prot(p)) ? -errno : 0); }

static long posix_sysconf(int name)
{
    switch (name) {
    case 3:   return 1000000;                          /* _SC_CLK_TCK (PS5) */
    case 5:   return 1024;                             /* _SC_OPEN_MAX */
    case 47:  return 16384;                            /* _SC_PAGESIZE : pages PS5 de 16 Kio */
    case 57: case 58: {                                /* _SC_NPROCESSORS_CONF/ONLN */
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        return n < 1 ? 1 : n > 13 ? 13 : n;            /* 13 cœurs utilisables par un jeu */
    }
    default:  t_guest_errno = EINVAL; return -1;
    }
}
static int posix_getpid(void) { return (int)getpid(); }
static int posix_stat(const char *path, uint8_t *out)
{
    char buf[4096 + 256];
    struct stat st;
    if (xlate(path, buf, sizeof buf) || stat(buf, &st)) { LOG_INFO("stat « %s » : introuvable", path ? path : "(null)"); return posix_ret(-ENOENT); }
    if (out) fill_bsd_stat(out, &st);
    return 0;
}
static int posix_access(const char *path, int mode)
{
    char buf[4096 + 256];
    if (xlate(path, buf, sizeof buf)) return posix_ret(-ENOENT);
    return posix_ret(access(buf, mode & 7) ? -errno : 0);
}
static int posix_unlink(const char *path)
{
    char buf[4096 + 256];
    if (xlate(path, buf, sizeof buf)) return posix_ret(-ENOENT);
    return posix_ret(unlink(buf) ? -errno : 0);
}

/* SceKernelSwVersion : { size_t size; char str[0x1c]; uint32_t version; } */
static int sceKernelGetSystemSwVersion(uint8_t *v)
{
    if (!v) return EINVAL_SCE;
    uint64_t sz = 0x28;
    uint32_t ver = 0x05000000;                         /* cohérent avec le SDK annoncé */
    memset(v, 0, 0x28);
    memcpy(v, &sz, 8);
    snprintf((char *)v + 8, 0x1c, "%s", " 5.000.000");
    memcpy(v + 0x24, &ver, 4);
    return SCE_OK;
}

/* Chargement dynamique d'un PRX du jeu (ex. /app0/Media/Modules/<nom>.prx) :
 * chargé, lié, module_start exécuté ; renvoie un handle > 0. */
static int sceKernelLoadStartModule(const char *path, size_t argc, const void *argv, uint32_t flags,
                                    const void *opt, int *res)
{
    (void)flags; (void)opt;
    if (!path) return EINVAL_SCE;
    int r = 0, h = emu_load_module(path, argc, argv, &r);
    if (h < 0) {
        LOG_INFO("sceKernelLoadStartModule(\"%s\") : échec (%d)", path, -h);
        return SCE_KERNEL_ERR(-h);
    }
    if (res) *res = r;
    return h;
}
static int sceKernelDlsym(int handle, const char *sym, void **out)
{
    if (!sym || !out) return EINVAL_SCE;
    void *p = emu_module_sym(handle, sym);
    *out = p;
    LOG_TRACE("sceKernelDlsym(%d, \"%s\") -> %p", handle, sym, p);
    if (!p) { LOG_INFO("sceKernelDlsym(%d, \"%s\") : symbole absent", handle, sym); return SCE_KERNEL_ERR(ESRCH); }
    return SCE_OK;
}

static uint64_t g_stack_chk_guard = 0x2F8A5C31D46E0B97ull;
/* Variables de données exportées : __progname (pointeur vers le nom du
 * programme) et les drapeaux « Need_sceLibc » / « Need_sceLibcInternal »
 * que la libc invitée consulte (1 = bibliothèque présente). */
static char        g_progname_buf[512] = "eboot.bin";
static const char *g_progname = g_progname_buf;
static uint32_t    g_need_libc = 1, g_need_libc_internal = 1;
static _Noreturn void stack_chk_fail(void)
{
    LOG_ERR("débordement de pile détecté par l'invité (__stack_chk_fail)");
    hle_exit(134);
}

void hle_kernel_init(void)
{
    g_dmem_fd = memfd_create("ps5emu-dmem", MFD_CLOEXEC);
    if (g_dmem_fd >= 0 && ftruncate(g_dmem_fd, (off_t)DIRECT_MEM_SIZE)) {
        close(g_dmem_fd);
        g_dmem_fd = -1;
    }
    if (g_dmem_fd < 0) LOG_ERR("memfd indisponible : mémoire directe désactivée");
}


/* ---- sceKernelGetModuleInfoForUnwind : localise le .eh_frame du module
 * contenant une adresse (déroulement de pile des exceptions C++). ---- */
typedef struct {
    uint64_t st_size;                   /* 0x130 */
    char     name[256];
    uint64_t eh_frame_hdr_addr, eh_frame_addr, eh_frame_size;
    uint64_t seg0_addr, seg0_size;
} unwind_info;

static int read_encoded(const uint8_t *p, uint8_t enc, uint64_t hdr, uint64_t *out)
{
    int64_t v;
    switch (enc & 0x0f) {
    case 0x03: v = *(const uint32_t *)p; break;   /* udata4 */
    case 0x0b: v = *(const int32_t  *)p; break;   /* sdata4 */
    case 0x04: case 0x0c: v = *(const int64_t *)p; break;
    default: return -1;
    }
    switch (enc & 0x70) {
    case 0x00: break;                                  /* absolu */
    case 0x10: v += (int64_t)(uintptr_t)p; break;      /* pcrel */
    case 0x30: v += (int64_t)hdr; break;               /* datarel */
    default: return -1;
    }
    *out = (uint64_t)v;
    return 0;
}

/* NID crb5j7mkk1c (nom inconnu) : appelé par le libunwind de la libc quand
 * aucune FDE ne couvre l'IP. D'après le désassemblage (libc+0x38886) : non nul
 * => trame de signal (la libc lit alors un ucontext sur la pile) ; 0 => repli
 * sur le chaînage rbp, ou fin du déroulage si rbp == 0. L'émulateur n'a aucun
 * trampoline de signal invité : 0. Le code invité est appelé avec rbp = 0
 * (guest_call), donc le chaînage s'arrête proprement en bas de pile. */
static int kernel_is_signal_trampoline(uint64_t ip)
{
    (void)ip;
    return 0;
}

/* Pointeur sur les paramètres de processus de l'eboot (lus par la libc :
 * réglages du tas, etc.). NULL si l'eboot n'a pas de PT_SCE_PROCPARAM. */
static void *sceKernelGetProcParam(void)
{
    return emu_proc_param();
}

static int sceKernelGetModuleInfoForUnwind(uint64_t addr, int flags, unwind_info *info)
{
    (void)flags;
    if (!info || info->st_size < sizeof *info) return (int)0x80020016;   /* EINVAL */
    const module *m = emu_module_at(addr);
    if (!m) return (int)0x80020003;                                       /* ESRCH */
    if (m->ph_ehframe < 0) {
        LOG_ERR("GetModuleInfoForUnwind : %s sans PT_GNU_EH_FRAME", m->path);
        return (int)0x80020003;
    }
    uint64_t base = (uint64_t)(uintptr_t)m->base;
    const Elf64_Phdr *h = &m->ph[m->ph_ehframe];
    uint64_t hdr = base + h->p_vaddr;
    const uint8_t *hp = (const uint8_t *)(uintptr_t)hdr;
    uint64_t ehf;
    if (hp[0] != 1 || read_encoded(hp + 4, hp[1], hdr, &ehf) < 0) {
        LOG_ERR("GetModuleInfoForUnwind : eh_frame_hdr non géré (version %u, codage 0x%x)", hp[0], hp[1]);
        return (int)0x80020016;
    }
    /* taille : jusqu'à eh_frame_hdr s'il suit, sinon jusqu'à la fin du segment */
    uint64_t size = 0;
    for (int i = 0; i < m->nsegs; i++) {
        uint64_t s0 = base + m->segs[i].vaddr, s1 = s0 + m->segs[i].memsz;
        if (ehf >= s0 && ehf < s1) size = (hdr > ehf && hdr <= s1 ? hdr : s1) - ehf;
    }
    const char *nm = strrchr(m->path, '/'); nm = nm ? nm + 1 : m->path;
    memset(info->name, 0, sizeof info->name);
    strncpy(info->name, nm, sizeof info->name - 1);
    info->eh_frame_hdr_addr = hdr;
    info->eh_frame_addr = ehf;
    info->eh_frame_size = size;
    info->seg0_addr = m->nsegs ? base + m->segs[0].vaddr : base;
    info->seg0_size = m->nsegs ? m->segs[0].memsz : m->image_size;
    return 0;
}

const hle_sym hle_kernel_syms[] = {
    /* Apr / Ampr (lecture de fichiers par command buffers) */
    HLE(sceKernelAprResolveFilepathsToIdsAndFileSizes), HLE(sceKernelAprSubmitCommandBufferAndGetResult),
    HLE(sceKernelAprWaitCommandBuffer), HLE(sceAmprCommandBufferConstructor), HLE(sceAmprCommandBufferReset),
    HLE(sceAmprCommandBufferSetBuffer), HLE(sceAmprAprCommandBufferConstructor), HLE(sceAmprAprCommandBufferReadFile),
    /* temps */
    HLE(sceKernelGetProcessTime), HLE(sceKernelGetProcessTimeCounter),
    HLE(sceKernelGetProcessTimeCounterFrequency), HLE(sceKernelReadTsc),
    HLE(sceKernelGetTscFrequency), HLE(sceKernelUsleep), HLE(sceKernelSleep),
    HLE(sceKernelNanosleep), HLE(sceKernelClockGettime), HLE(sceKernelGettimeofday),
    HLE_AS("clock_gettime", posix_clock_gettime), HLE_AS("usleep", sceKernelUsleep),
    HLE_AS("nanosleep", nanosleep),
    HLE_AS("__tls_get_addr", ps5_tls_get_addr), HLE(sceKernelGetModuleInfoForUnwind), HLE(sceKernelGetProcParam),
    HLE_AS("#crb5j7mkk1c", kernel_is_signal_trampoline),
    HLE_AS("#4h6F1LLbTiw", kernel_libc_heap_map),
    HLE_AS("_write", posix_write),
    /* threads */
    HLE(scePthreadAttrInit), HLE(scePthreadAttrDestroy), HLE(scePthreadAttrSetstacksize),
    HLE(scePthreadAttrGetstacksize), HLE(scePthreadAttrSetdetachstate), HLE(scePthreadAttrSetschedparam),
    HLE(scePthreadAttrGet), HLE(scePthreadAttrGetstackaddr), HLE(scePthreadAttrGetstack),
    HLE(scePthreadAttrGetdetachstate), HLE_AS("pthread_equal", scePthreadEqual),
    HLE_AS("scePthreadAttrSetinheritsched", sce_noop_ok), HLE(scePthreadAttrSetschedpolicy),
    HLE_AS("pthread_attr_setstacksize", posix_attr_setstacksize), HLE_AS("scePthreadAttrSetaffinity", sce_noop_ok),
    HLE_AS("scePthreadSetaffinity", sce_noop_ok), HLE_AS("scePthreadSetprio", sce_noop_ok),
    HLE_AS("scePthreadRename", sce_noop_ok), HLE(scePthreadGetprio),
    HLE(scePthreadCreate), HLE(scePthreadJoin), HLE(scePthreadDetach), HLE(scePthreadSelf),
    HLE(scePthreadEqual), HLE(scePthreadExit), HLE(scePthreadYield), HLE(scePthreadOnce),
    HLE_AS("pthread_create", posix_pthread_create), HLE_AS("pthread_join", posix_pthread_join),
    HLE_AS("pthread_self", scePthreadSelf), HLE_AS("pthread_exit", scePthreadExit),
    HLE_AS("pthread_detach", scePthreadDetach), HLE_AS("pthread_once", posix_pthread_once),
    HLE_AS("pthread_attr_init", scePthreadAttrInit), HLE_AS("pthread_attr_destroy", scePthreadAttrDestroy),
    HLE_AS("sched_yield", sched_yield),
    /* clés TLS */
    HLE(scePthreadKeyCreate), HLE(scePthreadKeyDelete), HLE(scePthreadSetspecific),
    HLE_AS("scePthreadGetspecific", key_get),
    HLE_AS("pthread_key_create", posix_key_create), HLE_AS("pthread_key_delete", posix_key_delete),
    HLE_AS("pthread_getspecific", key_get), HLE_AS("pthread_setspecific", posix_setspecific),
    /* mutex */
    HLE(scePthreadMutexInit), HLE(scePthreadMutexDestroy), HLE(scePthreadMutexLock),
    HLE(scePthreadMutexTrylock), HLE(scePthreadMutexUnlock),
    HLE(scePthreadMutexattrInit), HLE(scePthreadMutexattrDestroy), HLE(scePthreadMutexattrSettype), HLE(scePthreadMutexattrSetprotocol),
    HLE_AS("pthread_mutex_init", posix_mutex_init), HLE_AS("pthread_mutex_destroy", posix_mutex_destroy),
    HLE_AS("pthread_mutex_lock", posix_mutex_lock), HLE_AS("pthread_mutex_trylock", posix_mutex_trylock),
    HLE_AS("pthread_mutex_unlock", posix_mutex_unlock),
    HLE_AS("pthread_mutexattr_init", posix_mattr_init), HLE_AS("pthread_mutexattr_destroy", posix_mattr_destroy),
    HLE_AS("pthread_mutexattr_settype", posix_mattr_settype),
    HLE(scePthreadRwlockInit), HLE(scePthreadRwlockDestroy), HLE(scePthreadRwlockRdlock),
    HLE(scePthreadRwlockWrlock), HLE(scePthreadRwlockTryrdlock), HLE(scePthreadRwlockTrywrlock), HLE(scePthreadRwlockUnlock),
    HLE_AS("pthread_rwlock_init", posix_rwlock_init), HLE_AS("pthread_rwlock_destroy", posix_rwlock_destroy),
    HLE_AS("pthread_rwlock_rdlock", posix_rwlock_rdlock), HLE_AS("pthread_rwlock_wrlock", posix_rwlock_wrlock),
    HLE_AS("pthread_rwlock_tryrdlock", posix_rwlock_tryrdlock), HLE_AS("pthread_rwlock_trywrlock", posix_rwlock_trywrlock),
    HLE_AS("pthread_rwlock_unlock", posix_rwlock_unlock),
    /* conditions */
    HLE_AS("scePthreadCondattrInit", scePthreadMutexattrInit), HLE_AS("scePthreadCondattrDestroy", scePthreadMutexattrDestroy),
    HLE(scePthreadCondInit), HLE(scePthreadCondDestroy), HLE(scePthreadCondWait),
    HLE(scePthreadCondTimedwait), HLE(scePthreadCondSignal), HLE(scePthreadCondBroadcast),
    HLE_AS("pthread_cond_init", posix_cond_init), HLE_AS("pthread_cond_destroy", posix_cond_destroy),
    HLE_AS("pthread_cond_wait", posix_cond_wait), HLE_AS("pthread_cond_signal", posix_cond_signal),
    HLE_AS("pthread_cond_broadcast", posix_cond_broadcast),
    /* mémoire */
    HLE(sceKernelAllocateDirectMemory), HLE(sceKernelAllocateMainDirectMemory),
    HLE(sceKernelReleaseDirectMemory), HLE(sceKernelGetDirectMemorySize),
    HLE(sceKernelAvailableDirectMemorySize), HLE(sceKernelMapDirectMemory),
    HLE(sceKernelMapNamedDirectMemory), HLE(sceKernelMapFlexibleMemory),
    HLE(sceKernelMapNamedFlexibleMemory), HLE(sceKernelMunmap), HLE(sceKernelMprotect),
    HLE(sceKernelReserveVirtualRange), HLE(sceKernelVirtualQuery),
    HLE(sceKernelIsStack), HLE(sceKernelIsAddressSanitizerEnabled),
    HLE(sceKernelCreateSema), HLE(sceKernelWaitSema), HLE(sceKernelPollSema),
    HLE(sceKernelSignalSema), HLE(sceKernelCancelSema), HLE(sceKernelDeleteSema),
    HLE(sceKernelCreateEventFlag), HLE(sceKernelWaitEventFlag), HLE(sceKernelPollEventFlag),
    HLE(sceKernelSetEventFlag), HLE(sceKernelClearEventFlag), HLE(sceKernelCancelEventFlag),
    HLE(sceKernelDeleteEventFlag), HLE(sceKernelInstallExceptionHandler),
    HLE(sceKernelRemoveExceptionHandler), HLE(sceKernelRaiseException),
    HLE_AS("_sigprocmask", posix_sigprocmask), HLE_AS("sigprocmask", posix_sigprocmask),
    HLE_AS("sceKernelSetVirtualRangeName", sce_noop_ok),
    HLE_AS("mmap", posix_mmap), HLE_AS("munmap", posix_munmap), HLE_AS("mprotect", posix_mprotect),
    /* fichiers */
    HLE(sceKernelOpen), HLE(sceKernelClose), HLE(sceKernelRead), HLE(sceKernelWrite),
    HLE(sceKernelLseek), HLE(sceKernelPread), HLE(sceKernelStat), HLE(sceKernelFstat),
    HLE_AS("open", posix_open), HLE_AS("close", posix_close),
    HLE_AS("_open", posix_open), HLE_AS("_close", posix_close),
    HLE_AS("read", posix_read), HLE_AS("write", posix_write), HLE_AS("lseek", posix_lseek), HLE_AS("fstat", posix_fstat), HLE_AS("__error", posix_error),
    HLE_AS("stat", posix_stat), HLE_AS("access", posix_access), HLE_AS("unlink", posix_unlink),
    /* files d'événements */
    HLE(sceKernelCreateEqueue), HLE(sceKernelDeleteEqueue), HLE(sceKernelWaitEqueue),
    /* processus / divers */
    HLE_AS("_exit", posix__exit), HLE_AS("sceKernelExitProcess", hle_exit),
    HLE(sceKernelIsNeoMode), HLE(sceKernelGetCompiledSdkVersion), HLE(sceKernelGetCurrentCpu),
    HLE(sceKernelDebugOutText), HLE(sceSystemServiceLoadExec),
    HLE(sceKernelUuidCreate), HLE(sceSystemServiceParamGetInt), HLE(sceRtcGetCurrentTick),
    HLE_AS("sceSystemServiceHideSplashScreen", sce_noop_ok),
    HLE(sceKernelGetSystemSwVersion), HLE(sceKernelLoadStartModule), HLE(sceKernelDlsym),
    HLE_AS("sysconf", posix_sysconf), HLE_AS("getpid", posix_getpid),
    HLE_AS("sceSysmoduleLoadModule", sce_noop_ok), HLE_AS("sceSysmoduleUnloadModule", sce_noop_ok),
    HLE_AS("sceSysmoduleIsLoaded", sce_noop_ok),
    HLE_AS("sceUserServiceInitialize", sce_noop_ok), HLE_AS("sceUserServiceTerminate", sce_noop_ok),
    HLE(sceUserServiceGetInitialUser), HLE(sceUserServiceGetUserName), HLE_AS("#yH17Q6NWtVg", user_yH17Q6NWtVg),
    HLE_AS("#djxxOmW6-aw", &g_progname),
    HLE_AS("#P330P3dFF68", &g_need_libc), HLE_AS("#ZT4ODD2Ts9o", &g_need_libc_internal),
    HLE_AS("__stack_chk_guard", &g_stack_chk_guard), HLE_AS("__stack_chk_fail", stack_chk_fail),
};
const size_t hle_kernel_count = sizeof hle_kernel_syms / sizeof *hle_kernel_syms;
