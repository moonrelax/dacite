#include "tls.h"
#include "log.h"
#include <asm/prctl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define TCB_SIZE 64

/* Pointeur de thread invité pour le mode TLS_CALL. */
__attribute__((used)) __thread uint64_t g_guest_tls;

/* TLS dynamique : un bloc par (thread, module), créé au premier accès. */
#define TLS_MAX_MODS 64
static module *g_tls_mods[TLS_MAX_MODS];
static atomic_int g_tls_next = 2;              /* 1 = programme principal */
static __thread uint8_t *t_static_block;       /* bloc statique du principal */
static __thread uint8_t *t_dtv[TLS_MAX_MODS];

/* ps5_tls_get : ne touche qu'à rax (le thunk ne sauve que rax). */
__asm__(".text\n"
        ".globl ps5_tls_get\n"
        ".type ps5_tls_get,@function\n"
        ".p2align 4\n"
        "ps5_tls_get:\n"
        "\tmovq %fs:g_guest_tls@tpoff, %rax\n"
        "\tret\n"
        ".size ps5_tls_get, .-ps5_tls_get\n");

static uint8_t *emit_thunk(module *m, uint8_t *site, int reg, int32_t disp)
{
    uint8_t *t = module_cave_alloc(m, 48);
    if (!t) return NULL;
    uint8_t *p = t;
    *p++ = 0x48; *p++ = 0x8D; *p++ = 0x64; *p++ = 0x24; *p++ = 0x80;   /* lea rsp,[rsp-128] (zone rouge) */
    if (reg != 0) *p++ = 0x50;                                         /* push rax */
    uint8_t *call = p;
    *p++ = 0xFF; *p++ = 0x15; p += 4;                                  /* call [rip+lit] */
    *p++ = 0x48 | (reg >= 8 ? 4 : 0); *p++ = 0x8B;                      /* mov reg,[rax+disp32] */
    *p++ = 0x80 | ((reg & 7) << 3);
    memcpy(p, &disp, 4); p += 4;
    if (reg != 0) *p++ = 0x58;                                         /* pop rax */
    static const uint8_t lea_back[] = { 0x48, 0x8D, 0xA4, 0x24, 0x80, 0x00, 0x00, 0x00 };
    memcpy(p, lea_back, sizeof lea_back); p += sizeof lea_back;        /* lea rsp,[rsp+128] */
    int32_t back = (int32_t)((site + 9) - (p + 5));
    *p++ = 0xE9; memcpy(p, &back, 4); p += 4;                          /* jmp site+9 */
    while ((uintptr_t)p & 7) *p++ = 0xCC;
    uint64_t fn = (uint64_t)(uintptr_t)ps5_tls_get;
    memcpy(p, &fn, 8);
    int32_t rel = (int32_t)(p - (call + 6));
    memcpy(call + 2, &rel, 4);
    return t;
}

int tls_patch_module(module *m, int mode)
{
    int n = 0;
    for (int s = 0; s < m->nsegs; s++) {
        if (!(m->segs[s].prot & PROT_EXEC)) continue;
        uint8_t *c = m->base + m->segs[s].vaddr;
        uint64_t len = m->segs[s].memsz;
        for (uint64_t i = 0; i + 9 <= len; i++) {
            /* 64 REX.W(+R) 8B modrm(mod=00,rm=100) SIB=25 disp32 : mov r64, fs:[disp32] */
            if (c[i] != 0x64 || (c[i + 1] != 0x48 && c[i + 1] != 0x4C) || c[i + 2] != 0x8B ||
                (c[i + 3] & 0xC7) != 0x04 || c[i + 4] != 0x25)
                continue;
            int reg = ((c[i + 3] >> 3) & 7) | (c[i + 1] == 0x4C ? 8 : 0);
            if (reg == 4) continue;                                     /* rsp : jamais */
            int32_t disp; memcpy(&disp, c + i + 5, 4);
            if (mode == TLS_GS) {
                c[i] = 0x65;
            } else {
                uint8_t *t = emit_thunk(m, c + i, reg, disp);
                if (!t) { LOG_ERR("zone de thunks pleine (TLS)"); return -1; }
                int32_t rel = (int32_t)(t - (c + i + 5));
                c[i] = 0xE9; memcpy(c + i + 1, &rel, 4);
                c[i + 5] = 0x0F; c[i + 6] = 0x1F; c[i + 7] = 0x40; c[i + 8] = 0x00;  /* nop 4 */
            }
            n++;
            i += 8;
        }
    }
    LOG_INFO("TLS : %d accès fs:[...] patchés (mode %s)", n, mode == TLS_GS ? "gs" : "call");
    return n;
}

void *tls_thread_init(module *m, int mode)
{
    uint64_t align = m->tls_align < 64 ? 64 : m->tls_align;
    uint64_t off = m->tls_offset;
    size_t size = (size_t)((off + TCB_SIZE + align - 1) & ~(align - 1));
    uint8_t *block = aligned_alloc(align, size);
    if (!block) return NULL;
    memset(block, 0, size);
    uint8_t *tp = block + off;
    if (m->tls_filesz) memcpy(block, m->base + m->tls_vaddr, m->tls_filesz);
    uint64_t self = (uint64_t)(uintptr_t)tp;
    memcpy(tp, &self, 8);                 /* [tp] = tp (ABI variante II) */
    g_guest_tls = self;
    t_static_block = block;
    if (mode == TLS_GS && syscall(SYS_arch_prctl, ARCH_SET_GS, self) != 0) {
        LOG_ERR("arch_prctl(ARCH_SET_GS) a échoué");
        free(block);
        return NULL;
    }
    return block;
}

void tls_thread_free(void *block)
{
    for (int i = 0; i < TLS_MAX_MODS; i++) { free(t_dtv[i]); t_dtv[i] = NULL; }
    t_static_block = NULL;
    free(block);
}

int tls_register_module(module *m)
{
    if (m->ph_tls < 0) return 0;
    int id = atomic_fetch_add(&g_tls_next, 1);
    if (id >= TLS_MAX_MODS) { LOG_ERR("TLS : plus de %d modules avec TLS", TLS_MAX_MODS); return -1; }
    m->tls_modid = id;
    g_tls_mods[id] = m;
    return id;
}

void *ps5_tls_get_addr(const tls_index *ti)
{
    uint64_t id = ti->mod;
    if (id == 1) return t_static_block ? t_static_block + ti->off : NULL;
    if (id < 2 || id >= TLS_MAX_MODS || !g_tls_mods[id]) {
        LOG_ERR("__tls_get_addr : module TLS %llu inconnu", (unsigned long long)id);
        return NULL;
    }
    uint8_t *b = t_dtv[id];
    if (!b) {                                   /* premier accès de ce thread */
        module *m = g_tls_mods[id];
        size_t al = m->tls_align < 16 ? 16 : (size_t)m->tls_align;
        size_t sz = ((size_t)m->tls_memsz + al - 1) & ~(al - 1);
        b = aligned_alloc(al, sz ? sz : al);
        if (!b) { LOG_ERR("__tls_get_addr : mémoire insuffisante"); return NULL; }
        memset(b, 0, sz ? sz : al);
        if (m->tls_filesz) memcpy(b, m->base + m->tls_vaddr, m->tls_filesz);
        t_dtv[id] = b;
    }
    return b + ti->off;
}
