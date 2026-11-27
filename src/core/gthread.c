#include "gthread.h"
#include "hle.h"
#include "tls.h"
#include "log.h"
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define ALTSTACK_SIZE (64 * 1024)

struct gthread {
    pthread_t   pt;
    gthread_fn  fn;
    void       *arg, *ret;
    void       *tls;
    void       *altstack;
    jmp_buf     exit_jb;          /* scePthreadExit : retour au trampoline */
    atomic_int  refs;             /* thread + (join|detach) */
    char        name[32];
};

static __thread gthread *t_self;

static void unref(gthread *t)
{
    if (atomic_fetch_sub(&t->refs, 1) == 1) free(t);
}

__asm__(
    ".text\n.globl guest_call\n.type guest_call,@function\n"
    "guest_call:\n"
    "  push %rbp\n"          /* rsp aligné sur 16 pour l'appel */
    "  xor %ebp, %ebp\n"
    "  mov %rdi, %rax\n"
    "  mov %rsi, %rdi\n"
    "  mov %rdx, %rsi\n"
    "  mov %rcx, %rdx\n"
    "  call *%rax\n"
    "  pop %rbp\n"
    "  ret\n"
    ".size guest_call, .-guest_call\n");

static void *trampoline(void *p)
{
    gthread *t = p;
    t_self = t;
    stack_t ss = { .ss_sp = t->altstack, .ss_size = ALTSTACK_SIZE, .ss_flags = 0 };
    sigaltstack(&ss, NULL);
    pthread_setname_np(pthread_self(), t->name);
    t->tls = tls_thread_init(g_emu.mod, g_emu.tls_mode);
    if (!t->tls) { LOG_ERR("TLS du thread %s impossible", t->name); return NULL; }

    /* On ne passe pas par pthread_exit : le déroulement forcé de la glibc
     * échouerait sur les cadres invités (pas d'informations de déroulement). */
    if (!setjmp(t->exit_jb))
        t->ret = (void *)(uintptr_t)guest_call((const void *)t->fn, (uint64_t)(uintptr_t)t->arg, 0, 0);

    hle_keys_thread_exit();
    void *ret = t->ret;
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);
    tls_thread_free(t->tls);
    free(t->altstack);
    t_self = NULL;
    unref(t);
    return ret;
}

int gthread_create(gthread **out, size_t stack, gthread_fn fn, void *arg, const char *name)
{
    gthread *t = calloc(1, sizeof *t);
    if (!t) return 12;
    t->altstack = malloc(ALTSTACK_SIZE);
    if (!t->altstack) { free(t); return 12; }
    t->fn = fn; t->arg = arg;
    atomic_init(&t->refs, 2);
    snprintf(t->name, sizeof t->name, "%s", name && *name ? name : "guest");
    t->name[15] = 0;                          /* limite de pthread_setname_np */

    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack < 65536 ? 65536 : stack);
    *out = t;                                 /* visible avant le démarrage du thread */
    int rc = pthread_create(&t->pt, &a, trampoline, t);
    pthread_attr_destroy(&a);
    if (rc) { free(t->altstack); free(t); *out = NULL; }
    return rc;
}

int gthread_join(gthread *t, void **ret)
{
    void *r;
    int rc = pthread_join(t->pt, &r);
    if (rc) return rc;
    if (ret) *ret = r;
    unref(t);
    return 0;
}

int gthread_detach(gthread *t)
{
    int rc = pthread_detach(t->pt);
    if (!rc) unref(t);
    return rc;
}

gthread *gthread_self(void) { return t_self; }
pthread_t gthread_pthread(gthread *t) { return t->pt; }

_Noreturn void gthread_exit(void *ret)
{
    gthread *t = t_self;
    if (!t) pthread_exit(ret);
    t->ret = ret;
    longjmp(t->exit_jb, 1);
}
