/* ps5emu : point d'entrée. */
#include "hle.h"
#include "loader.h"
#include "linker.h"
#include "tls.h"
#include "gthread.h"
#include "log.h"
#include <dirent.h>
#include <errno.h>
#include <libgen.h>
#include <pthread.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define GUEST_MAIN_STACK (16u << 20)

typedef struct { int64_t argc; char *argv[32]; } entry_args;

#define MAX_PRX 32

static module     g_mod;
static entry_args g_args;
static module     g_prx[MAX_PRX];   /* modules de <app0>/sce_module */
static int        g_nprx;

/* Démarre un .sprx : l'init proc (DT_INIT) exécute preinit_array et les
 * constructeurs puis enchaîne sur module_start (3e argument) ; sans DT_INIT,
 * appel direct de l'entrée. e_entry == 0 : pas de module_start propre. */
static int module_run_start(module *m, size_t argc, const void *argv)
{
    void *start = m->eh->e_entry ? (void *)(uintptr_t)m->entry : NULL;
    if (m->init) return (int)guest_call((const void *)(uintptr_t)m->init, argc, (uintptr_t)argv, (uintptr_t)start);
    return start ? (int)guest_call(start, argc, (uintptr_t)argv, 0) : 0;
}

static void guest_exit_handler(void) { /* fonction de fin passée à l'entrée : rien à faire */ }

static void *guest_main(void *p)
{
    (void)p;
    /* module_start de chaque .sprx, dans l'ordre de chargement */
    for (int k = 0; k < g_nprx; k++) {
        int r = module_run_start(&g_prx[k], 0, NULL);
        LOG_INFO("module_start(%s) = %d", g_prx[k].path, r);
    }
    guest_call((const void *)(uintptr_t)g_mod.entry, (uintptr_t)&g_args,
               (uintptr_t)guest_exit_handler, 0);
    hle_exit(0);   /* l'entrée est revenue sans appeler exit() */
}

/* ---- chargement dynamique (sceKernelLoadStartModule / sceKernelDlsym) ---- */

static pthread_mutex_t g_dl_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_dl_paths[MAX_PRX][PATH_MAX + 300];   /* module.path y pointe */

int emu_load_module(const char *gp, size_t argc, const void *argv, int *start_res)
{
    char hp[PATH_MAX + 300];
    if (!strncmp(gp, "/app0/", 6)) snprintf(hp, sizeof hp, "%s/%s", g_emu.app0, gp + 6);
    else snprintf(hp, sizeof hp, "%s", gp);
    const char *base = strrchr(hp, '/'); base = base ? base + 1 : hp;

    pthread_mutex_lock(&g_dl_lock);
    for (int k = 0; k < g_nprx; k++) {             /* déjà chargé : même handle */
        const char *b = strrchr(g_prx[k].path, '/');
        if (!strcmp(b ? b + 1 : g_prx[k].path, base)) {
            pthread_mutex_unlock(&g_dl_lock);
            if (start_res) *start_res = 0;
            return k + 1;
        }
    }
    if (g_nprx >= MAX_PRX) { pthread_mutex_unlock(&g_dl_lock); return -ENOMEM; }
    int k = g_nprx;
    module *m = &g_prx[k];
    memset(m, 0, sizeof *m);
    snprintf(g_dl_paths[k], sizeof g_dl_paths[k], "%s", hp);
    if (module_load(m, g_dl_paths[k]) != LOAD_OK) { pthread_mutex_unlock(&g_dl_lock); return -ENOENT; }
    if (tls_register_module(m) < 0) { pthread_mutex_unlock(&g_dl_lock); return -ENOMEM; }
    link_register_exports(m);
    if (link_module(m) || tls_patch_module(m, g_emu.tls_mode) < 0) {
        LOG_ERR("%s : édition de liens échouée", hp);
        pthread_mutex_unlock(&g_dl_lock);
        return -ENOEXEC;
    }
    module_protect(m);
    g_nprx = k + 1;                                 /* visible du gestionnaire de plantage */
    pthread_mutex_unlock(&g_dl_lock);

    int r = module_run_start(m, argc, argv);
    LOG_INFO("chargement dynamique : module_start(%s) = %d (handle %d)", base, r, k + 1);
    if (start_res) *start_res = r;
    return k + 1;
}

void *emu_module_sym(int h, const char *sym)
{
    if (h < 0 || h > g_nprx) return NULL;            /* 0 = exécutable principal */
    return (void *)(uintptr_t)link_module_symbol(h ? &g_prx[h - 1] : &g_mod, sym);
}

const module *emu_module_at(uint64_t a)
{
    for (int k = -1; k < g_nprx; k++) {
        const module *m = k < 0 ? &g_mod : &g_prx[k];
        uint64_t base = (uint64_t)(uintptr_t)m->base;
        if (base && a >= base && a < base + m->image_size) return m;
    }
    return NULL;
}

/* Paramètres de processus de l'eboot (segment PT_SCE_PROCPARAM), ou NULL. */
void *emu_proc_param(void)
{
    if (g_mod.ph_procparam < 0 || !g_mod.base) return NULL;
    const sce_proc_param_head *pp =
        (const void *)(g_mod.base + g_mod.ph[g_mod.ph_procparam].p_vaddr);
    return pp->magic == PROCPARAM_MAGIC ? (void *)pp : NULL;
}

/* ---- diagnostic des plantages (async-signal-safe : write uniquement) ---- */

static void put_hex(char *b, int *n, uint64_t v)
{
    static const char hx[] = "0123456789abcdef";
    b[(*n)++] = '0'; b[(*n)++] = 'x';
    int started = 0;
    for (int s = 60; s >= 0; s -= 4) {
        int d = (int)(v >> s) & 15;
        if (d || started || s == 0) { b[(*n)++] = hx[d]; started = 1; }
    }
}
static void put_str(char *b, int *n, const char *s) { while (*s) b[(*n)++] = *s++; }

/* " module+offset" pour une adresse, ou rien si elle est hors modules. */
static int put_where(char *b, int *n, uint64_t a)
{
    for (int k = -1; k < g_nprx; k++) {
        const module *m = k < 0 ? &g_mod : &g_prx[k];
        uint64_t base = (uint64_t)(uintptr_t)m->base;
        if (base && a >= base && a < base + m->image_size) {
            put_str(b, n, k < 0 ? " (eboot+" : " (sprx+"); put_hex(b, n, a - base); put_str(b, n, ")");
            return 1;
        }
    }
    return 0;
}

static void crash_handler(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx;
    uint64_t rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    char b[256]; int n = 0;
    put_str(b, &n, "[ps5emu] PLANTAGE : signal ");
    put_str(b, &n, sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL" : "SIGFPE");
    put_str(b, &n, " rip="); put_hex(b, &n, rip);
    int found = 0;
    for (int k = -1; k < g_nprx && !found; k++) {
        const module *m = k < 0 ? &g_mod : &g_prx[k];
        uint64_t base = (uint64_t)(uintptr_t)m->base;
        if (base && rip >= base && rip < base + m->image_size) {
            put_str(b, &n, k < 0 ? " (eboot+" : " (sprx+"); put_hex(b, &n, rip - base); put_str(b, &n, ")");
            found = 1;
        }
    }
    if (!found) put_str(b, &n, " (hors modules)");
    put_str(b, &n, " adresse="); put_hex(b, &n, (uint64_t)(uintptr_t)si->si_addr);
    b[n++] = '\n';
    if (write(2, b, (size_t)n) < 0) { /* rien */ }
    /* registres utiles puis pile d'appels via la chaîne rbp (le code invité garde les frame pointers) */
    static const struct { const char *nm; int r; } regs[] = {
        {"rax", REG_RAX}, {"rbx", REG_RBX}, {"rcx", REG_RCX}, {"rdx", REG_RDX}, {"rsi", REG_RSI},
        {"rdi", REG_RDI}, {"rbp", REG_RBP}, {"rsp", REG_RSP}, {"r12", REG_R12}, {"r14", REG_R14}, {"r15", REG_R15} };
    n = 0; put_str(b, &n, "[ps5emu]  ");
    for (size_t i = 0; i < sizeof regs / sizeof *regs; i++) {
        put_str(b, &n, " "); put_str(b, &n, regs[i].nm); put_str(b, &n, "=");
        put_hex(b, &n, (uint64_t)uc->uc_mcontext.gregs[regs[i].r]);
    }
    b[n++] = '\n';
    if (write(2, b, (size_t)n) < 0) { /* rien */ }
    uint64_t rsp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP], fp = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
    /* une fonction feuille n'empile pas rbp : [rsp] est alors son vrai appelant */
    n = 0; put_str(b, &n, "[ps5emu]   [rsp] "); put_hex(b, &n, *(const uint64_t *)(uintptr_t)rsp);
    put_where(b, &n, *(const uint64_t *)(uintptr_t)rsp); b[n++] = '\n';
    if (write(2, b, (size_t)n) < 0) { /* rien */ }
    for (int d = 0; d < 16 && !(fp & 7) && fp >= rsp && fp < rsp + (8u << 20); d++) {
        const uint64_t *f = (const uint64_t *)(uintptr_t)fp;
        n = 0; put_str(b, &n, "[ps5emu]   appelant "); put_hex(b, &n, f[1]);
        put_where(b, &n, f[1]); b[n++] = '\n';
        if (write(2, b, (size_t)n) < 0) { /* rien */ }
        if (f[0] <= fp) break;
        fp = f[0];
    }
    _exit(128 + sig);
}

static void on_term(int sig) { (void)sig; atomic_store(&g_emu.quit, 1); }

static void install_crash_handler(void)
{
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    static char alt[64 * 1024];
    stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt };
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE };
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
}

/* Charge les fichiers .sprx/.prx de <app0>/sce_module (ordre alphabétique). Un module
 * illisible ou chiffré est signalé puis ignoré : le jeu peut s'en passer
 * si ses imports sont couverts par le HLE. */
static void load_sce_modules(void)
{
    char dir[PATH_MAX + 16];
    snprintf(dir, sizeof dir, "%s/sce_module", g_emu.app0);
    struct dirent **ents;
    int n = scandir(dir, &ents, NULL, alphasort);
    if (n < 0) return;
    for (int k = 0; k < n; k++) {
        const char *nm = ents[k]->d_name;
        size_t l = strlen(nm);
        int ok = (l > 5 && !strcmp(nm + l - 5, ".sprx")) || (l > 4 && !strcmp(nm + l - 4, ".prx"));
        if (ok && g_nprx < MAX_PRX) {
            static char paths[MAX_PRX][PATH_MAX + 300];   /* module.path y pointe : durée de vie du processus */
            char *p = paths[g_nprx];
            snprintf(p, sizeof paths[0], "%s/%s", dir, nm);
            if (module_load(&g_prx[g_nprx], p) == LOAD_OK) {
                if (tls_register_module(&g_prx[g_nprx]) >= 0) g_nprx++;
                else LOG_INFO("attention : %s : module ignoré (TLS)", nm);
            } else LOG_INFO("attention : %s : module ignoré", nm);
        } else if (ok) LOG_INFO("attention : %s : plus de %d modules, ignoré", nm, MAX_PRX);
        free(ents[k]);
    }
    free(ents);
}

static void usage(const char *p)
{
    fprintf(stderr,
        "usage : %s [options] chemin/eboot.bin [arguments...]\n"
        "  --tls=gs|call       accès TLS fs:[0] (gs : défaut, plus rapide)\n"
        "  --vsync             synchronisation verticale de la fenêtre\n"
        "  --gpu=vulkan|sdl    présentation (défaut : Vulkan si possible, sinon SDL)\n"
        "  --dump-frame F.ppm  écrit la dernière image affichée\n", p);
}

int main(int argc, char **argv)
{
    g_emu.t_start_ns = now_ns();
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i++) {
        if (!strcmp(argv[i], "--tls=gs")) g_emu.tls_mode = TLS_GS;
        else if (!strcmp(argv[i], "--tls=call")) g_emu.tls_mode = TLS_CALL;
        else if (!strcmp(argv[i], "--vsync")) g_emu.vsync = 1;
        else if (!strcmp(argv[i], "--gpu=vulkan")) g_emu.gpu = 1;
        else if (!strcmp(argv[i], "--gpu=sdl")) g_emu.gpu = 2;
        else if (!strcmp(argv[i], "--dump-frame") && i + 1 < argc) g_emu.dump_frame = argv[++i];
        else { usage(argv[0]); return 1; }
    }
    if (i >= argc) { usage(argv[0]); return 1; }
    const char *path = argv[i++];

    int rc = module_load(&g_mod, path);
    if (rc == LOAD_ERR_SELF) return 2;
    if (rc != LOAD_OK) return 1;
    g_emu.mod = &g_mod;

    char real[PATH_MAX];
    if (realpath(path, real)) snprintf(g_emu.app0, sizeof g_emu.app0, "%s", dirname(real));
    else snprintf(g_emu.app0, sizeof g_emu.app0, ".");

    hle_init();
    hle_kernel_init();
    load_sce_modules();
    /* exports d'abord (tous les modules), puis résolution des imports */
    for (int k = 0; k < g_nprx; k++) link_register_exports(&g_prx[k]);
    link_register_exports(&g_mod);
    for (int k = 0; k < g_nprx; k++)
        if (link_module(&g_prx[k])) { LOG_ERR("%s : édition de liens échouée", g_prx[k].path); return 1; }
    if (link_module(&g_mod)) { LOG_ERR("édition de liens échouée"); return 1; }
    for (int k = 0; k < g_nprx; k++) {
        if (tls_patch_module(&g_prx[k], g_emu.tls_mode) < 0) { LOG_ERR("patch TLS échoué"); return 1; }
        module_protect(&g_prx[k]);
    }
    if (tls_patch_module(&g_mod, g_emu.tls_mode) < 0) { LOG_ERR("patch TLS échoué"); return 1; }
    module_protect(&g_mod);
    if (g_nprx) LOG_INFO("%d module(s) sce_module chargé(s)", g_nprx);
    install_crash_handler();
    LOG_INFO("chargé en %.2f ms (TLS : %s)", (double)(now_ns() - g_emu.t_start_ns) / 1e6,
             g_emu.tls_mode == TLS_GS ? "gs" : "call");

    static char argv0[] = "/app0/eboot.bin";
    g_args.argv[0] = argv0;
    g_args.argc = 1;
    for (; i < argc && g_args.argc < 31; i++) g_args.argv[g_args.argc++] = argv[i];
    g_args.argv[g_args.argc] = NULL;

    sem_init(&g_emu.wake, 0, 0);
    gthread *gm;
    int e = gthread_create(&gm, GUEST_MAIN_STACK, guest_main, NULL, "guest-main");
    if (e) { LOG_ERR("thread principal invité : %s", strerror(e)); return 1; }

    /* Boucle du thread hôte principal : affichage et attente de la fin. */
    while (!atomic_load(&g_emu.quit)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 4000000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        while (sem_timedwait(&g_emu.wake, &ts) && errno == EINTR) {}
        video_pump();
        pad_pump();
    }
    video_pump();
    audio_shutdown();
    pad_shutdown();
    gpu_shutdown();
    video_shutdown();
    fflush(NULL);
    _exit(g_emu.exit_code);
}
