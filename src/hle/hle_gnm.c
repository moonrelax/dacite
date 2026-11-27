/* Gnm HLE : soumission des tampons de commandes au « GPU ».
 *
 * sceGnmSubmit* place la soumission (pointeurs + tailles, pas de copie : comme
 * sur la console, l'invité garde ses tampons vivants jusqu'à la fin) dans un
 * anneau fixe, puis rend la main. Un thread GPU, démarré à la première
 * soumission, exécute les DCB avec le lecteur PM4 (gpu_pm4.c), dans l'ordre,
 * puis transmet le flip éventuel à VideoOut. L'exécution est donc asynchrone :
 * WAIT_REG_MEM peut attendre une valeur que le CPU écrit après la soumission.
 *
 * Chaque draw est rendu par vk_render.c (Vulkan hors écran, synchrone, voir
 * ses limites) ; s'il ne peut pas l'être, il est seulement compté.
 * Limites : les CCB (constant engine) sont ignorés ; les commandes Agc
 * (hle_agc.c) ne passent pas par ici. Chemin chaud sans allocation ni journal (seuls les opcodes
 * inconnus et les échecs de rendu sont signalés, une fois chacun). */
#include "hle.h"
#include "hle_int.h"
#include "gpu_pm4.h"
#include "vk_render.h"
#include "log.h"
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <errno.h>

#define RING    64
#define MAX_CB  16
#define WAIT_TIMEOUT_NS 5000000000ull   /* WAIT_REG_MEM jamais satisfait : on abandonne */

typedef struct {
    uint32_t n;
    const uint32_t *dcb[MAX_CB];
    uint32_t ndw[MAX_CB];
    int flip, vo, idx, mode;
    int64_t arg;
} submission;

static struct {
    submission ring[RING];
    _Atomic uint32_t head, tail;
    atomic_flag prod_lock;
    sem_t work;
    pthread_t th;
    pthread_once_t once;
    int started;
    _Atomic int stop;
    _Atomic uint64_t submits, flips;
    pm4_state pm4;                      /* utilisé uniquement par le thread GPU */
    uint64_t rendered, skipped;         /* idem */
} G = { .prod_lock = ATOMIC_FLAG_INIT, .once = PTHREAD_ONCE_INIT };

static void on_draw(void *ctx, const pm4_state *s, uint32_t op)
{
    (void)ctx; (void)op;
    if (vkr_draw(s) == 0) G.rendered++; else G.skipped++;
}

static void on_sync(void *ctx) { (void)ctx; vkr_flush(); }
static void on_wait(void *ctx) { (void)ctx; vkr_invalidate(); }
static void on_eop(void *ctx, uint32_t id) { (void)ctx; agc_trigger_eop(id); }

static void on_flip(void *ctx, int h, int idx, int mode, int64_t arg)
{
    (void)ctx;
    vkr_flush();
    video_submit_flip(h, idx, mode, arg);
    atomic_fetch_add_explicit(&G.flips, 1, memory_order_relaxed);
}

static void *gpu_thread(void *unused)
{
    (void)unused;
    for (;;) {
        sem_wait(&G.work);
        uint32_t t = atomic_load_explicit(&G.tail, memory_order_relaxed);
        if (t == atomic_load_explicit(&G.head, memory_order_acquire)) {
            if (atomic_load(&G.stop)) break;
            continue;
        }
        submission *s = &G.ring[t & (RING - 1)];
        for (uint32_t i = 0; i < s->n; i++) {
            vkr_invalidate();   /* le CPU invité a pu écrire avant cette soumission */
            pm4_exec(&G.pm4, s->dcb[i], s->ndw[i]);
        }
        vkr_flush();   /* le CPU invité peut lire la cible après la soumission */
        if (s->flip) {
            video_submit_flip(s->vo, s->idx, s->mode, s->arg);
            atomic_fetch_add_explicit(&G.flips, 1, memory_order_relaxed);
        }
        atomic_store_explicit(&G.tail, t + 1, memory_order_release);
    }
    vkr_shutdown();
    return NULL;
}

static void gpu_start(void)
{
    pm4_init(&G.pm4);
    G.pm4.wait_timeout_ns = WAIT_TIMEOUT_NS;
    G.pm4.abort = &G.stop;
    G.pm4.on_draw = on_draw;
    G.pm4.on_flip = on_flip;
    G.pm4.on_sync = on_sync;
    G.pm4.on_wait = on_wait;
    G.pm4.on_eop = on_eop;
    sem_init(&G.work, 0, 0);
    if (pthread_create(&G.th, NULL, gpu_thread, NULL)) { LOG_ERR("Gnm : thread GPU impossible"); return; }
    G.started = 1;
    LOG_INFO("Gnm : thread GPU démarré (lecteur PM4, rendu Vulkan hors écran)");
}

static int submit(uint32_t count, void **dcb, const uint32_t *dcbSize, int flip,
                  int vo, int idx, int mode, int64_t arg)
{
    if (count == 0 || count > MAX_CB || !dcb || !dcbSize) return SCE_KERNEL_ERR(EINVAL);
    pthread_once(&G.once, gpu_start);
    if (!G.started) return SCE_KERNEL_ERR(EAGAIN);
    while (atomic_flag_test_and_set_explicit(&G.prod_lock, memory_order_acquire)) sched_yield();
    uint32_t hd = atomic_load_explicit(&G.head, memory_order_relaxed);
    while (hd - atomic_load_explicit(&G.tail, memory_order_acquire) >= RING) sched_yield();
    submission *s = &G.ring[hd & (RING - 1)];
    s->n = count;
    for (uint32_t i = 0; i < count; i++) { s->dcb[i] = dcb[i]; s->ndw[i] = dcbSize[i] / 4; }
    s->flip = flip; s->vo = vo; s->idx = idx; s->mode = mode; s->arg = arg;
    atomic_store_explicit(&G.head, hd + 1, memory_order_release);
    atomic_flag_clear_explicit(&G.prod_lock, memory_order_release);
    atomic_fetch_add_explicit(&G.submits, 1, memory_order_relaxed);
    sem_post(&G.work);
    return 0;
}

/* Soumission d'un seul DCB (chemin Agc : sceAgcDriverSubmitDcb). */
int gpu_submit_dcb(const uint32_t *dcb, uint32_t ndw)
{
    void *p = (void *)dcb;
    uint32_t bytes = ndw * 4;
    return submit(1, &p, &bytes, 0, 0, 0, 0, 0);
}

static int sceGnmSubmitCommandBuffers(uint32_t count, void **dcb, uint32_t *dcbSize,
                                      void **ccb, uint32_t *ccbSize)
{
    (void)ccb; (void)ccbSize;
    return submit(count, dcb, dcbSize, 0, 0, 0, 0, 0);
}

static int sceGnmSubmitAndFlipCommandBuffers(uint32_t count, void **dcb, uint32_t *dcbSize,
                                             void **ccb, uint32_t *ccbSize,
                                             uint32_t vo, uint32_t idx, uint32_t mode, int64_t arg)
{
    (void)ccb; (void)ccbSize;
    return submit(count, dcb, dcbSize, 1, (int)vo, (int)idx, (int)mode, arg);
}

static int  sceGnmSubmitDone(void) { return 0; }
static void sceGnmFlushGarlic(void) {}

void gpu_shutdown(void)
{
    if (!G.started) return;
    atomic_store(&G.stop, 1);
    sem_post(&G.work);
    pthread_join(G.th, NULL);
    const pm4_state *p = &G.pm4;
    LOG_INFO("Gnm : %llu soumission(s), %llu paquet(s) PM4, %llu draw(s) (%llu rendu(s), %llu ignoré(s)), "
             "%llu dispatch(es), %llu barrière(s), %llu opcode(s) inconnu(s), %llu erreur(s)",
             (unsigned long long)G.submits, (unsigned long long)p->packets,
             (unsigned long long)p->draws, (unsigned long long)G.rendered, (unsigned long long)G.skipped,
             (unsigned long long)p->dispatches,
             (unsigned long long)p->fences, (unsigned long long)p->unknown,
             (unsigned long long)p->errors);
    if (p->wait_timeouts)
        LOG_INFO("Gnm : %llu WAIT_REG_MEM abandonné(s) après délai", (unsigned long long)p->wait_timeouts);
}

const hle_sym hle_gnm_syms[] = {
    HLE(sceGnmSubmitCommandBuffers), HLE(sceGnmSubmitAndFlipCommandBuffers),
    HLE(sceGnmSubmitDone), HLE(sceGnmFlushGarlic),
};
const size_t hle_gnm_count = sizeof hle_gnm_syms / sizeof *hle_gnm_syms;
