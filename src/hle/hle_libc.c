/* libc HLE. Le code invité suit l'ABI System V x86-64, exactement comme
 * l'hôte : la plupart des imports pointent donc directement vers la glibc,
 * sans enveloppe. Seules exit/atexit/abort sont réécrites, pour que la fin
 * de l'invité passe par hle_exit (le thread principal termine le processus). */
#include "hle.h"
#include "hle_int.h"
#include "log.h"
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <ctype.h>

/* ---- atexit / __cxa_atexit : liste propre, exécutée par hle_exit ---- */

/* Liste extensible : les jeux C++ (Unity) enregistrent des milliers de
 * destructeurs statiques via __cxa_atexit. Hors chemin chaud. */
typedef struct { void (*fn)(void *); void *arg; int with_arg; } atexit_ent;
static atexit_ent *g_atexit;
static int g_natexit, g_capatexit;
static pthread_mutex_t g_atexit_mx = PTHREAD_MUTEX_INITIALIZER;

static int add_atexit(void (*fn)(void *), void *arg, int with_arg)
{
    pthread_mutex_lock(&g_atexit_mx);
    int ok = 1;
    if (g_natexit == g_capatexit) {
        int ncap = g_capatexit ? g_capatexit * 2 : 256;
        atexit_ent *n = realloc(g_atexit, (size_t)ncap * sizeof *n);
        if (n) { g_atexit = n; g_capatexit = ncap; } else ok = 0;
    }
    if (ok) g_atexit[g_natexit++] = (atexit_ent){ fn, arg, with_arg };
    pthread_mutex_unlock(&g_atexit_mx);
    if (!ok) LOG_ERR("atexit : mémoire épuisée (%d fonctions), ignorée", g_natexit);
    return ok ? 0 : -1;
}

static int guest_atexit(void (*fn)(void)) { return add_atexit((void (*)(void *))fn, NULL, 0); }
static int guest_cxa_atexit(void (*fn)(void *), void *arg, void *dso) { (void)dso; return add_atexit(fn, arg, 1); }

void hle_libc_run_atexit(void)
{
    static atomic_int done;
    if (atomic_exchange(&done, 1)) return;
    for (;;) {
        pthread_mutex_lock(&g_atexit_mx);
        if (!g_natexit) { pthread_mutex_unlock(&g_atexit_mx); break; }
        atexit_ent e = g_atexit[--g_natexit];
        pthread_mutex_unlock(&g_atexit_mx);
        if (e.with_arg) e.fn(e.arg);
        else ((void (*)(void))e.fn)();
    }
}

static _Noreturn void guest_exit(int code) { hle_exit(code); }
static _Noreturn void guest_abort(void)
{
    LOG_ERR("l'invité a appelé abort()");
    hle_exit(134);
}

/* Pas d'environnement sur la console : aucune variable n'est définie. */
static char *guest_getenv(const char *name) { (void)name; return NULL; }

/* ---- table ---- */

const hle_sym hle_libc_syms[] = {
    /* processus */
    HLE_AS("exit", guest_exit), HLE_AS("abort", guest_abort),
    HLE_AS("getenv", guest_getenv), HLE_AS("atexit", guest_atexit), HLE_AS("__cxa_atexit", guest_cxa_atexit),
    /* sorties */
    HLE(printf), HLE(puts), HLE(putchar), HLE(snprintf), HLE(sprintf),
    HLE(vsnprintf), HLE(vsprintf), HLE(vprintf),
    /* mémoire */
    HLE(malloc), HLE(calloc), HLE(realloc), HLE(free), HLE(memalign),
    HLE(posix_memalign), HLE(aligned_alloc),
    /* chaînes / mémoire */
    HLE(memcpy), HLE(memmove), HLE(memset), HLE(memcmp), HLE(memchr),
    HLE(strlen), HLE(strnlen), HLE(strcpy), HLE(strncpy), HLE(strcat), HLE(strncat),
    HLE(strcmp), HLE(strncmp), HLE(strcasecmp), HLE(strncasecmp),
    HLE(strchr), HLE(strrchr), HLE(strstr), HLE(strdup), HLE(strtok_r),
    HLE(tolower), HLE(toupper),
    /* conversions */
    HLE(strtol), HLE(strtoul), HLE(strtoll), HLE(strtoull), HLE(strtod), HLE(strtof),
    HLE(atoi), HLE(atol), HLE(atof),
    /* divers */
    HLE(qsort), HLE(bsearch), HLE(abs), HLE(labs), HLE(llabs), HLE(rand), HLE(srand),
    HLE(time),
    /* maths */
    HLE(sqrt), HLE(sqrtf), HLE(sin), HLE(sinf), HLE(cos), HLE(cosf), HLE(tan), HLE(tanf),
    HLE(atan2), HLE(atan2f), HLE(pow), HLE(powf), HLE(exp), HLE(expf), HLE(log), HLE(logf),
    HLE(floor), HLE(floorf), HLE(ceil), HLE(ceilf), HLE(fabs), HLE(fabsf), HLE(fmod), HLE(fmodf),
};
const size_t hle_libc_count = sizeof hle_libc_syms / sizeof *hle_libc_syms;
