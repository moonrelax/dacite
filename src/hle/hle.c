/* Registre HLE : table de hachage NID -> fonction hôte, construite une fois
 * au démarrage. La recherche n'a lieu qu'à l'édition de liens (aucun coût
 * à l'exécution : les imports pointent directement vers les fonctions). */
#include "hle.h"
#include "nid.h"
#include "log.h"
#include <stdlib.h>

emu_state g_emu;

typedef struct { uint64_t nid; const hle_sym *sym; } slot;
static slot  *g_tab;
static size_t g_mask;

static void insert(const hle_sym *s)
{
    /* "#<NID>" : symbole dont seul le NID est connu (nom d'origine inconnu). */
    uint64_t nid;
    if (s->name[0] != '#' || !nid_decode(s->name + 1, &nid)) nid = nid_hash(s->name);
    for (size_t i = (size_t)nid & g_mask;; i = (i + 1) & g_mask) {
        if (!g_tab[i].sym) { g_tab[i].nid = nid; g_tab[i].sym = s; return; }
        if (g_tab[i].nid == nid) {
            if (g_tab[i].sym->addr != s->addr)
                LOG_INFO("HLE : %s défini deux fois, première définition gardée", s->name);
            return;
        }
    }
}

void hle_init(void)
{
    struct { const hle_sym *t; size_t n; } all[] = {
        { hle_kernel_syms, hle_kernel_count },
        { hle_libc_syms,   hle_libc_count },
        { hle_video_syms,  hle_video_count },
        { hle_pad_syms,    hle_pad_count },
        { hle_audio_syms,  hle_audio_count },
        { hle_gnm_syms,    hle_gnm_count },
        { hle_agc_syms,    hle_agc_count },
        { hle_net_syms,    hle_net_count },
        { hle_appcontent_syms, hle_appcontent_count },
    };
    size_t n = 0;
    for (size_t k = 0; k < sizeof all / sizeof *all; k++) n += all[k].n;
    size_t cap = 16;
    while (cap < 2 * n) cap <<= 1;
    g_tab = calloc(cap, sizeof *g_tab);
    if (!g_tab) { LOG_ERR("mémoire insuffisante"); exit(1); }
    g_mask = cap - 1;
    for (size_t k = 0; k < sizeof all / sizeof *all; k++)
        for (size_t i = 0; i < all[k].n; i++) insert(&all[k].t[i]);
}

static const hle_sym *find(uint64_t nid)
{
    for (size_t i = (size_t)nid & g_mask;; i = (i + 1) & g_mask) {
        if (!g_tab[i].sym) return NULL;
        if (g_tab[i].nid == nid) return g_tab[i].sym;
    }
}

void *hle_lookup(uint64_t nid)       { const hle_sym *s = find(nid); return s ? s->addr : NULL; }
const char *hle_name(uint64_t nid)   { const hle_sym *s = find(nid); return s ? s->name : NULL; }
