/* Lecteur PM4 : voir gpu_pm4.h. Écrit d'après la documentation publique
 * AMD (format des paquets type 0/2/3 et opcodes IT_*). */
#include "gpu_pm4.h"
#include "log.h"
#include <string.h>
#include <time.h>
#include <sched.h>

enum {
    OP_NOP = 0x10, OP_SET_BASE = 0x11, OP_CLEAR_STATE = 0x12, OP_INDEX_BUFFER_SIZE = 0x13,
    OP_DISPATCH_DIRECT = 0x15, OP_DISPATCH_INDIRECT = 0x16,
    OP_DRAW_INDIRECT = 0x24, OP_DRAW_INDEX_INDIRECT = 0x25, OP_INDEX_BASE = 0x26,
    OP_DRAW_INDEX_2 = 0x27, OP_CONTEXT_CONTROL = 0x28, OP_INDEX_TYPE = 0x2A,
    OP_DRAW_INDEX_AUTO = 0x2D, OP_NUM_INSTANCES = 0x2F, OP_DRAW_INDEX_OFFSET_2 = 0x35,
    OP_WRITE_DATA = 0x37, OP_WAIT_REG_MEM = 0x3C, OP_DMA_DATA = 0x50, OP_INDIRECT_BUFFER = 0x3F,
    OP_PFP_SYNC_ME = 0x42, OP_EVENT_WRITE = 0x46, OP_EVENT_WRITE_EOP = 0x47,
    OP_RELEASE_MEM = 0x49, OP_ACQUIRE_MEM = 0x58,
    OP_SET_CONFIG_REG = 0x68, OP_SET_CONTEXT_REG = 0x69, OP_SET_SH_REG = 0x76,
    OP_SET_UCONFIG_REG = 0x79,
};

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void pm4_init(pm4_state *s)
{
    memset(s, 0, sizeof *s);
}

/* Registre absolu (indice dword) -> case de l'ombre, ou NULL hors des espaces suivis. */
static uint32_t *reg_slot(pm4_state *s, uint32_t r)
{
    if (r - PM4_CONFIG_BASE  < PM4_NREG) return &s->config[r - PM4_CONFIG_BASE];
    if (r - PM4_SH_BASE      < PM4_NREG) return &s->sh[r - PM4_SH_BASE];
    if (r - PM4_CONTEXT_BASE < PM4_NREG) return &s->context[r - PM4_CONTEXT_BASE];
    if (r - PM4_UCONFIG_BASE < PM4_NREG) return &s->uconfig[r - PM4_UCONFIG_BASE];
    return NULL;
}

static void set_regs(pm4_state *s, uint32_t base, const uint32_t *v, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint32_t *p = reg_slot(s, base + i);
        if (p) *p = v[i];
    }
    s->reg_writes += n;
}

static inline void *gpu_ptr(uint32_t lo, uint32_t hi)
{
    return (void *)(uintptr_t)(((uint64_t)(hi & 0xFFFFu) << 32) | lo);
}

/* Écriture de fin (EOP / RELEASE_MEM) selon DATA_SEL. */
static void eop_write(pm4_state *s, uint32_t sel, void *dst, uint32_t lo, uint32_t hi)
{
    if (!sel || !dst) return;
    if (s->on_sync) s->on_sync(s->draw_ctx);
    if (sel == 1)      __atomic_store_n((uint32_t *)dst, lo, __ATOMIC_RELEASE);
    else if (sel == 2) __atomic_store_n((uint64_t *)dst, ((uint64_t)hi << 32) | lo, __ATOMIC_RELEASE);
    else if (sel == 3) __atomic_store_n((uint64_t *)dst, mono_ns(), __ATOMIC_RELEASE);
    else return;
    s->fences++;
}

static int wait_cmp(uint32_t fn, uint32_t v, uint32_t ref)
{
    switch (fn) {
    case 0: return 1;
    case 1: return v <  ref;
    case 2: return v <= ref;
    case 3: return v == ref;
    case 4: return v != ref;
    case 5: return v >= ref;
    case 6: return v >  ref;
    default: return 1;
    }
}

static void wait_reg_mem(pm4_state *s, const uint32_t *b)
{
    uint32_t fn = b[1] & 7, mem = (b[1] >> 4) & 1, ref = b[4], mask = b[5];
    const uint32_t *src = mem ? (const uint32_t *)gpu_ptr(b[2] & ~3u, b[3])
                              : reg_slot(s, b[2] & 0xFFFFu);
    s->waits++;
    if (!src) return;
    uint64_t deadline = 0;
    for (;;) {
        uint32_t v = __atomic_load_n(src, __ATOMIC_ACQUIRE);
        if (wait_cmp(fn, v & mask, ref)) { if (s->on_wait) s->on_wait(s->draw_ctx); return; }
        if (!s->wait_timeout_ns || (s->abort && atomic_load(s->abort))) break;
        uint64_t t = mono_ns();
        if (!deadline) deadline = t + s->wait_timeout_ns;
        else if (t >= deadline) break;
        sched_yield();
    }
    if (s->wait_timeouts++ < 8)
        LOG_ERR("PM4 : WAIT_REG_MEM abandonné (%s 0x%08X%08X, fn %u, ref 0x%X, masque 0x%X, valeur 0x%X)",
                  mem ? "mém" : "reg", mem ? b[3] : 0u, mem ? b[2] & ~3u : b[2] & 0xFFFFu, fn, ref, mask,
                  __atomic_load_n(src, __ATOMIC_ACQUIRE));
    if (s->on_wait) s->on_wait(s->draw_ctx);
}

static void unknown_op(pm4_state *s, uint32_t op)
{
    s->unknown++;
    if (!(s->seen[op >> 3] & (1u << (op & 7)))) {
        s->seen[op >> 3] |= (uint8_t)(1u << (op & 7));
        LOG_INFO("PM4 : opcode 0x%02X non géré (ignoré)", op);
    }
}

static int exec(pm4_state *s, const uint32_t *cmd, size_t ndw, int depth)
{
    size_t i = 0, at = 0;
    while (i < ndw) {
        at = i;
        uint32_t h = cmd[i], type = h >> 30;
        if (type == 2) { i++; continue; }                 /* bourrage */
        if (type == 1) goto bad;
        uint32_t n = ((h >> 16) & 0x3FFFu) + 1;          /* dwords après l'en-tête */
        if (n > ndw - i - 1) goto bad;
        const uint32_t *b = &cmd[i];                     /* b[0] = en-tête */
        s->packets++;
        i += 1 + n;
        if (type == 0) { set_regs(s, h & 0xFFFFu, b + 1, n); continue; }

        uint32_t op = (h >> 8) & 0xFFu;
        switch (op) {
        case OP_NOP:
            if (n >= 6 && b[1] == PM4_FLIP_MAGIC && s->on_flip)
                s->on_flip(s->draw_ctx, (int)b[2], (int)b[3], (int)b[4],
                           (int64_t)((uint64_t)b[5] | (uint64_t)b[6] << 32));
            else if (n == 5 && b[1] == PM4_IREG_MAGIC) {
                const uint32_t *e = (const uint32_t *)(uintptr_t)((uint64_t)b[3] | (uint64_t)b[4] << 32);
                uint32_t base = b[2] == OP_SET_CONTEXT_REG ? PM4_CONTEXT_BASE
                              : b[2] == OP_SET_SH_REG      ? PM4_SH_BASE
                              : b[2] == OP_SET_UCONFIG_REG ? PM4_UCONFIG_BASE : 0;
                if (e && base)
                    for (uint32_t k = 0; k < b[5]; k++)
                        set_regs(s, base + (e[2 * k] & 0xFFFFu), &e[2 * k + 1], 1);
            }
            break;
        case OP_SET_BASE: case OP_CLEAR_STATE: case OP_INDEX_BUFFER_SIZE:
        case OP_CONTEXT_CONTROL:
        case OP_PFP_SYNC_ME: case OP_EVENT_WRITE: case OP_ACQUIRE_MEM:
            break;                                        /* sans effet visible ici */
        case OP_INDEX_BASE:
            if (n < 2) goto bad;
            s->index_base = (uint64_t)(b[2] & 0xFFFFu) << 32 | (b[1] & ~1u);
            break;
        case OP_INDEX_TYPE:
            if (n < 1) goto bad;
            s->index_type = b[1] & 3u;
            break;
        case OP_NUM_INSTANCES:
            if (n < 1) goto bad;
            s->num_instances = b[1];
            break;
        case OP_SET_CONFIG_REG:  if (n < 1) goto bad; set_regs(s, PM4_CONFIG_BASE  + (b[1] & 0xFFFFu), b + 2, n - 1); break;
        case OP_SET_CONTEXT_REG: if (n < 1) goto bad; set_regs(s, PM4_CONTEXT_BASE + (b[1] & 0xFFFFu), b + 2, n - 1); break;
        case OP_SET_SH_REG:      if (n < 1) goto bad; set_regs(s, PM4_SH_BASE      + (b[1] & 0xFFFFu), b + 2, n - 1); break;
        case OP_SET_UCONFIG_REG: if (n < 1) goto bad; set_regs(s, PM4_UCONFIG_BASE + (b[1] & 0xFFFFu), b + 2, n - 1); break;
        case OP_WRITE_DATA: {
            if (n < 3) goto bad;
            uint32_t dst = (b[1] >> 8) & 0xFu, cnt = n - 3;
            if (dst == 0) { set_regs(s, b[2] & 0xFFFFu, b + 4, cnt); break; }
            if (dst != 5 && dst != 2) { unknown_op(s, op); break; }
            uint32_t *p = (uint32_t *)gpu_ptr(b[2] & ~3u, b[3]);
            if (!p) goto bad;
            if (s->on_sync) s->on_sync(s->draw_ctx);
            for (uint32_t k = 0; k < cnt; k++) __atomic_store_n(&p[k], b[4 + k], __ATOMIC_RELEASE);
            s->mem_writes += cnt;
            break;
        }
        case OP_EVENT_WRITE_EOP:
            if (n < 5) goto bad;
            eop_write(s, b[3] >> 29, gpu_ptr(b[2] & ~3u, b[3]), b[4], b[5]);
            if (((b[3] >> 24) & 3u) && s->on_eop) s->on_eop(s->draw_ctx, 0);
            break;
        case OP_RELEASE_MEM:
            if (n < 6) goto bad;
            eop_write(s, b[2] >> 29, gpu_ptr(b[3] & ~3u, b[4]), b[5], b[6]);
            if (((b[2] >> 24) & 3u) && s->on_eop) s->on_eop(s->draw_ctx, n >= 7 ? b[7] : 0);
            break;
        case OP_WAIT_REG_MEM:
            if (n < 5) goto bad;
            wait_reg_mem(s, b);
            break;
        case OP_DMA_DATA: {
            /* Remplissage (SRC_SEL 2) ou copie mémoire → mémoire ; GDS reste inconnu. */
            if (n < 6) goto bad;
            uint32_t ssel = (b[1] >> 29) & 3u, dsel = (b[1] >> 20) & 3u, bytes = b[6] & 0x3FFFFFFu;
            /* SEL 0/3 = adresse mémoire (3 : via L2), 2 = donnée immédiate (source seulement). */
            int src_mem = ssel == 0 || ssel == 3, dst_mem = dsel == 0 || dsel == 3;
            if (!dst_mem || !(src_mem || ssel == 2)) { unknown_op(s, op); break; }
            uint32_t *p = (uint32_t *)gpu_ptr(b[4] & ~3u, b[5]);
            if (!p) break;                                /* destination non fixée : rien à écrire */
            if (s->on_sync) s->on_sync(s->draw_ctx);
            if (src_mem) {
                const uint8_t *q = gpu_ptr(b[2], b[3]);
                if (!q) { unknown_op(s, op); break; }
                memmove(p, q, bytes);
                __atomic_thread_fence(__ATOMIC_RELEASE);
            } else {
                for (uint32_t k = 0; k < bytes / 4; k++) __atomic_store_n(&p[k], b[2], __ATOMIC_RELEASE);
            }
            s->mem_writes += bytes / 4;
            break;
        }
        case OP_INDIRECT_BUFFER: {
            if (n < 3) goto bad;
            const uint32_t *ib = gpu_ptr(b[1] & ~3u, b[2]);
            uint32_t sz = b[3] & 0xFFFFFu;
            if (!ib || depth >= PM4_IB_DEPTH) goto bad;
            s->ibs++;
            if (exec(s, ib, sz, depth + 1)) return -1;
            break;
        }
        case OP_DRAW_INDEX_2:
            if (n < 4) goto bad;
            s->draws++;
            s->index_base = (uint64_t)(b[3] & 0xFFFFu) << 32 | (b[2] & ~1u);
            s->index_offset = 0;
            s->draw_count = b[4];
            s->draw_indexed = 1;
            if (s->on_draw) s->on_draw(s->draw_ctx, s, op);
            break;
        case OP_DRAW_INDEX_OFFSET_2:
            if (n < 3) goto bad;
            s->draws++;
            s->index_offset = b[2];
            s->draw_count = b[3];
            s->draw_indexed = 1;
            if (s->on_draw) s->on_draw(s->draw_ctx, s, op);
            break;
        case OP_DRAW_INDEX_AUTO: case OP_DRAW_INDIRECT: case OP_DRAW_INDEX_INDIRECT:
            s->draws++;
            s->draw_count = op == OP_DRAW_INDEX_AUTO && n >= 1 ? b[1] : 0;
            s->draw_indexed = 0;
            if (s->on_draw) s->on_draw(s->draw_ctx, s, op);
            break;
        case OP_DISPATCH_DIRECT: case OP_DISPATCH_INDIRECT:
            s->dispatches++;
            break;
        default:
            unknown_op(s, op);
        }
    }
    return 0;
bad:
    s->errors++;
    LOG_ERR("PM4 : paquet invalide à +%zu dwords (en-tête 0x%08X)", at, cmd[at]);
    return -1;
}

int pm4_exec(pm4_state *s, const uint32_t *cmd, size_t ndw)
{
    return cmd ? exec(s, cmd, ndw, 0) : -1;
}
