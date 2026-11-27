/* Édition de liens dynamique d'un module PS5 : lecture de la table dynamique
 * SCE, résolution des imports par NID vers les fonctions HLE, stubs pour les
 * imports inconnus, application des relocations x86-64. */
#include "linker.h"
#include "hle.h"
#include "nid.h"
#include "log.h"
#include <stdatomic.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

/* ---- imports inconnus ------------------------------------------------- */

typedef struct {
    char        nid[12];
    const char *lib;
    uint8_t    *stub;                /* NULL une fois relié à un vrai export */
    atomic_int  logged;
} unknown_info;

static unknown_info *g_unknown;      /* alloué au chargement, jamais en chemin chaud */
static uint32_t      g_unknown_n, g_unknown_cap;

/* Appelé par le stub : journalise une seule fois puis renvoie 0. */
static uint64_t unknown_import(uint32_t idx, uint64_t a1, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5)
{
    unknown_info *u = &g_unknown[idx];
    if (!atomic_load_explicit(&u->logged, memory_order_relaxed) &&
        !atomic_exchange_explicit(&u->logged, 1, memory_order_relaxed)) {
        LOG_INFO("import inconnu %s (%s) appelé -> renvoie 0 (appelant %p, args %#llx %#llx %#llx %#llx %#llx)",
                 u->nid, u->lib ? u->lib : "?", __builtin_return_address(0),
                 (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3,
                 (unsigned long long)a4, (unsigned long long)a5);
    }
    return 0;
}

/* Petit pool pour les variables importées inconnues (lues comme des zéros). */
static uint8_t g_obj_pool[256 * 256] __attribute__((aligned(64)));
static size_t  g_obj_used;

/* ---- exports des modules invités (.sprx) ------------------------------- */

/* Rempli au chargement uniquement ; recherche linéaire (liaison seulement). */
typedef struct { uint64_t nid; uint64_t addr; } export_ent;
static export_ent *g_exports;
static uint32_t    g_exports_n, g_exports_cap;

static uint64_t export_lookup(uint64_t nid)
{
    for (uint32_t i = 0; i < g_exports_n; i++) if (g_exports[i].nid == nid) return g_exports[i].addr;
    return 0;
}

/* ---- contexte de liaison ---------------------------------------------- */

#define MAX_LIBS 64
typedef struct {
    module         *m;
    const char     *strtab; uint64_t strsz;
    const Elf64_Sym *symtab; uint64_t nsyms;
    const Elf64_Rela *rela;  uint64_t relasz;
    const Elf64_Rela *jmprel; uint64_t jmprelsz;
    uint64_t       *resolved;           /* cache par index de symbole */
    uint8_t        *done;
    struct { uint32_t id; const char *name; } libs[MAX_LIBS];
    int             nlibs;
    int             n_hle, n_mod, n_unknown;
} link_ctx;

static const char *lib_name(link_ctx *c, uint32_t id)
{
    for (int i = 0; i < c->nlibs; i++) if (c->libs[i].id == id) return c->libs[i].name;
    return NULL;
}

static uint8_t *make_stub(module *m, uint32_t idx)
{
    /* Décale les arguments d'un cran (le 6e est perdu) pour que
     * unknown_import voie les 5 premiers de l'appelant. */
    static const uint8_t shift[15] = {
        0x4D, 0x89, 0xC1,   /* mov r9, r8   */
        0x49, 0x89, 0xC8,   /* mov r8, rcx  */
        0x48, 0x89, 0xD1,   /* mov rcx, rdx */
        0x48, 0x89, 0xF2,   /* mov rdx, rsi */
        0x48, 0x89, 0xFE,   /* mov rsi, rdi */
    };
    uint8_t *s = module_cave_alloc(m, 34);
    if (!s) return NULL;
    uint64_t target = (uint64_t)(uintptr_t)unknown_import;
    memcpy(s, shift, 15);
    s[15] = 0xBF; memcpy(s + 16, &idx, 4);                /* mov edi, idx */
    s[20] = 0xFF; s[21] = 0x25; memset(s + 22, 0, 4);     /* jmp [rip+0] */
    memcpy(s + 26, &target, 8);
    return s;
}

/* Résout le symbole d'index si ; 0 en cas d'échec fatal (errno via *ok). */
static uint64_t resolve(link_ctx *c, uint32_t si, int *ok)
{
    if (si == 0) return 0;
    if (si >= c->nsyms) { *ok = 0; LOG_ERR("index de symbole %u hors table", si); return 0; }
    if (c->done[si]) return c->resolved[si];

    const Elf64_Sym *s = &c->symtab[si];
    uint64_t addr = 0;
    if (s->st_shndx != SHN_UNDEF) {
        addr = (uint64_t)(uintptr_t)(c->m->base + s->st_value);
    } else {
        const char *name = (s->st_name < c->strsz) ? c->strtab + s->st_name : "";
        const char *h = strchr(name, '#');
        uint64_t nid;
        const char *lib = NULL;
        char nidstr[12];
        if (h) {
            if (h - name != 11 || !nid_decode(name, &nid)) {
                LOG_ERR("NID mal formé : %s", name); *ok = 0; return 0;
            }
            const char *h2 = strchr(h + 1, '#');
            uint32_t lid;
            if (nid_decode_small(h + 1, (int)(h2 ? h2 - h - 1 : (long)strlen(h + 1)), &lid))
                lib = lib_name(c, lid);
            memcpy(nidstr, name, 11); nidstr[11] = 0;
        } else {
            nid = nid_hash(name);
            nid_encode(nid, nidstr);
        }
        void *p = hle_lookup(nid);
        uint64_t ex;
        if (p) {
            addr = (uint64_t)(uintptr_t)p;
            c->n_hle++;
            LOG_TRACE("import %s -> %s", nidstr, hle_name(nid));
        } else if ((ex = export_lookup(nid)) != 0) {
            addr = ex;
            c->n_mod++;
            LOG_TRACE("import %s (%s) -> module invité", nidstr, lib ? lib : "?");
        } else if (ELF64_ST_BIND(s->st_info) == STB_WEAK) {
            addr = 0;
            LOG_INFO("import faible non résolu %s (%s) -> 0", nidstr, lib ? lib : "?");
        } else if (ELF64_ST_TYPE(s->st_info) == STT_OBJECT) {
            if (g_obj_used + 256 > sizeof g_obj_pool) { LOG_ERR("pool d'objets épuisé"); *ok = 0; return 0; }
            addr = (uint64_t)(uintptr_t)(g_obj_pool + g_obj_used);
            g_obj_used += 256;
            c->n_unknown++;
            LOG_INFO("variable importée inconnue %s (%s) -> zéros", nidstr, lib ? lib : "?");
        } else {
            if (g_unknown_n == g_unknown_cap) {
                g_unknown_cap = g_unknown_cap ? g_unknown_cap * 2 : 64;
                unknown_info *n = realloc(g_unknown, g_unknown_cap * sizeof *n);
                if (!n) { *ok = 0; return 0; }
                g_unknown = n;
            }
            uint32_t idx = g_unknown_n++;
            memcpy(g_unknown[idx].nid, nidstr, 12);
            g_unknown[idx].lib = lib;
            atomic_init(&g_unknown[idx].logged, 0);
            uint8_t *stub = make_stub(c->m, idx);
            if (!stub) { LOG_ERR("zone de thunks pleine"); *ok = 0; return 0; }
            g_unknown[idx].stub = stub;
            addr = (uint64_t)(uintptr_t)stub;
            c->n_unknown++;
            LOG_TRACE("import %s (%s) inconnu -> stub", nidstr, lib ? lib : "?");
        }
    }
    c->resolved[si] = addr;
    c->done[si] = 1;
    return addr;
}

static int apply(link_ctx *c, const Elf64_Rela *r, uint64_t bytes)
{
    module *m = c->m;
    uint64_t n = bytes / sizeof(Elf64_Rela);
    for (uint64_t i = 0; i < n; i++) {
        uint32_t type = ELF64_R_TYPE(r[i].r_info), si = ELF64_R_SYM(r[i].r_info);
        if (r[i].r_offset + 8 > (uint64_t)(m->cave - m->base)) {
            LOG_ERR("relocation hors image (offset 0x%llx)", (unsigned long long)r[i].r_offset);
            return -1;
        }
        uint8_t *where = m->base + r[i].r_offset;
        int64_t a = r[i].r_addend;
        int ok = 1;
        uint64_t v;
        switch (type) {
        case R_X86_64_NONE:      continue;
        case R_X86_64_RELATIVE:  v = (uint64_t)(uintptr_t)m->base + a; break;
        case R_X86_64_64:        v = resolve(c, si, &ok) + a; break;
        case R_X86_64_GLOB_DAT:
        case R_X86_64_JUMP_SLOT: v = resolve(c, si, &ok);
            break;
        case R_X86_64_DTPMOD64:  v = m->tls_modid ? (uint64_t)m->tls_modid : 1; break;
        case R_X86_64_DTPOFF64:  v = (si ? c->symtab[si].st_value : 0) + a; break;
        case R_X86_64_TPOFF64:   v = (si ? c->symtab[si].st_value : 0) + a - m->tls_offset; break;
        case R_X86_64_PC32: {
            int64_t d = (int64_t)(resolve(c, si, &ok) + a - (uint64_t)(uintptr_t)where);
            int32_t d32 = (int32_t)d;
            if (d != d32) { LOG_ERR("PC32 hors portée"); return -1; }
            memcpy(where, &d32, 4);
            continue;
        }
        default:
            LOG_ERR("type de relocation %u non géré", type);
            return -1;
        }
        if (!ok) return -1;
        memcpy(where, &v, 8);
    }
    return 0;
}

/* Pointeur vers une table : décalage dans DYNLIBDATA (balises SCE) ou
 * adresse virtuelle (balises standard). */
static const void *dl_ptr(const uint8_t *dl, uint64_t dlsz, uint64_t off, uint64_t size)
{
    if (!dl || off > dlsz || size > dlsz - off) return NULL;
    return dl + off;
}
static const void *va_ptr(module *m, uint64_t va, uint64_t size)
{
    uint64_t span = (uint64_t)(m->cave - m->base);
    if (va > span || size > span - va) return NULL;
    return m->base + va;
}

/* Remplit c depuis la table dynamique de m : 0 = prêt, 1 = rien à lier, -1 = erreur. */
static int parse_tables(module *m, link_ctx *c)
{
    memset(c, 0, sizeof *c);
    c->m = m;
    if (m->ph_dynamic < 0) return 1;
    const Elf64_Phdr *pd = &m->ph[m->ph_dynamic];
    if (pd->p_offset + pd->p_filesz > m->file_size) { LOG_ERR("PT_DYNAMIC hors fichier"); return -1; }
    const Elf64_Dyn *dyn = (const void *)(m->file + pd->p_offset);
    uint64_t ndyn = pd->p_filesz / sizeof(Elf64_Dyn);

    const uint8_t *dl = NULL; uint64_t dlsz = 0;
    if (m->ph_dynlibdata >= 0) {
        const Elf64_Phdr *p = &m->ph[m->ph_dynlibdata];
        if (p->p_offset + p->p_filesz > m->file_size) { LOG_ERR("DYNLIBDATA hors fichier"); return -1; }
        dl = m->file + p->p_offset; dlsz = p->p_filesz;
    }

    uint64_t sce_str = 0, sce_strsz = 0, sce_sym = 0, sce_symsz = 0, sce_rela = 0, sce_relasz = 0,
             sce_jmp = 0, sce_jmpsz = 0;
    uint64_t std_str = 0, std_strsz = 0, std_sym = 0, std_rela = 0, std_relasz = 0, std_jmp = 0, std_jmpsz = 0;
    int have_sce = 0, have_std_sym = 0;
    uint64_t lib_vals[MAX_LIBS]; int nlib_vals = 0;

    for (uint64_t i = 0; i < ndyn && dyn[i].d_tag != DT_NULL; i++) {
        uint64_t v = dyn[i].d_un.d_val;
        switch (dyn[i].d_tag) {
        case DT_SCE_STRTAB:   sce_str = v; have_sce = 1; break;
        case DT_SCE_STRSZ:    sce_strsz = v; break;
        case DT_SCE_SYMTAB:   sce_sym = v; break;
        case DT_SCE_SYMTABSZ: sce_symsz = v; break;
        case DT_SCE_RELA:     sce_rela = v; break;
        case DT_SCE_RELASZ:   sce_relasz = v; break;
        case DT_SCE_JMPREL:   sce_jmp = v; break;
        case DT_SCE_PLTRELSZ: sce_jmpsz = v; break;
        case DT_SCE_IMPORT_LIB: case DT_SCE_IMPORT_LIB_PS5: if (nlib_vals < MAX_LIBS) lib_vals[nlib_vals++] = v; break;
        case DT_INIT:     m->init = v ? (uint64_t)(m->base + v) : 0; break;
        case DT_STRTAB:   std_str = v; break;
        case DT_STRSZ:    std_strsz = v; break;
        case DT_SYMTAB:   std_sym = v; have_std_sym = 1; break;
        case DT_RELA:     std_rela = v; break;
        case DT_RELASZ:   std_relasz = v; break;
        case DT_JMPREL:   std_jmp = v; break;
        case DT_PLTRELSZ: std_jmpsz = v; break;
        default: break;
        }
    }

    if (have_sce) {
        c->strtab = dl_ptr(dl, dlsz, sce_str, sce_strsz); c->strsz = sce_strsz;
        c->symtab = dl_ptr(dl, dlsz, sce_sym, sce_symsz); c->nsyms = sce_symsz / sizeof(Elf64_Sym);
        c->rela   = sce_relasz ? dl_ptr(dl, dlsz, sce_rela, sce_relasz) : NULL; c->relasz = sce_relasz;
        c->jmprel = sce_jmpsz ? dl_ptr(dl, dlsz, sce_jmp, sce_jmpsz) : NULL;   c->jmprelsz = sce_jmpsz;
        if (!c->strtab || !c->symtab || (sce_relasz && !c->rela) || (sce_jmpsz && !c->jmprel)) {
            LOG_ERR("tables dynamiques SCE hors de PT_SCE_DYNLIBDATA"); return -1;
        }
    } else if (have_std_sym) {
        /* Balises ELF standard (adresses virtuelles), cas des modules PS5.
         * Taille de la symtab : DT_SCE_SYMTABSZ si présent, sinon bornée par
         * la table de chaînes qui la suit usuellement. */
        c->strtab = va_ptr(m, std_str, std_strsz); c->strsz = std_strsz;
        c->nsyms = sce_symsz ? sce_symsz / sizeof(Elf64_Sym)
                 : (std_str > std_sym) ? (std_str - std_sym) / sizeof(Elf64_Sym) : 1;
        c->symtab = va_ptr(m, std_sym, c->nsyms * sizeof(Elf64_Sym));
        c->rela   = std_relasz ? va_ptr(m, std_rela, std_relasz) : NULL; c->relasz = std_relasz;
        c->jmprel = std_jmpsz ? va_ptr(m, std_jmp, std_jmpsz) : NULL;   c->jmprelsz = std_jmpsz;
        if (!c->strtab || !c->symtab) { LOG_ERR("tables dynamiques invalides"); return -1; }
    } else {
        return 1;
    }

    for (int i = 0; i < nlib_vals && c->nlibs < MAX_LIBS; i++) {
        uint32_t off = (uint32_t)lib_vals[i];
        if (off < c->strsz) {
            c->libs[c->nlibs].id = (uint32_t)(lib_vals[i] >> 48);
            c->libs[c->nlibs].name = c->strtab + off;
            c->nlibs++;
        }
    }

    return 0;
}

/* Un module chargé après coup (sceKernelLoadStartModule) peut définir des
 * symboles que des modules déjà liés importaient : comme l'éditeur de liens
 * du système, on rebranche ces imports. Le stub devient un saut direct
 * (jmp [rip+0] ; cible) vers l'export, ce qui couvre GOT, PC32 et 64. */
static void rebind_pending(void)
{
    long pg = sysconf(_SC_PAGESIZE);
    int n = 0;
    for (uint32_t i = 0; i < g_unknown_n; i++) {
        unknown_info *u = &g_unknown[i];
        uint64_t nid, target;
        if (!u->stub || !nid_decode(u->nid, &nid) || !(target = export_lookup(nid))) continue;
        uint8_t *pa = (uint8_t *)((uintptr_t)u->stub & ~(uintptr_t)(pg - 1));
        size_t len = (size_t)(u->stub + 14 - pa);
        if (mprotect(pa, len, PROT_READ | PROT_WRITE | PROT_EXEC)) { LOG_ERR("rebranchement %s : mprotect", u->nid); continue; }
        memcpy(u->stub + 6, &target, 8);                  /* cible d'abord */
        static const uint8_t jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
        memcpy(u->stub, jmp, 6);
        mprotect(pa, len, PROT_READ | PROT_EXEC);
        __builtin___clear_cache((char *)u->stub, (char *)u->stub + 14);
        u->stub = NULL;
        n++;
    }
    if (n) LOG_INFO("liaison : %d import(s) inconnu(s) rebranché(s) vers le module chargé", n);
}

int link_register_exports(module *m)
{
    link_ctx c;
    int r = parse_tables(m, &c);
    if (r) return r < 0 ? -1 : 0;
    int n = 0;
    for (uint64_t i = 1; i < c.nsyms; i++) {
        const Elf64_Sym *s = &c.symtab[i];
        int bind = ELF64_ST_BIND(s->st_info);
        if (s->st_shndx == SHN_UNDEF || (bind != STB_GLOBAL && bind != STB_WEAK)) continue;
        if (s->st_name == 0 || s->st_name >= c.strsz) continue;
        const char *name = c.strtab + s->st_name;
        uint64_t nid;
        const char *h = strchr(name, '#');
        if (h) { if (h - name != 11 || !nid_decode(name, &nid)) continue; }
        else nid = nid_hash(name);
        if (export_lookup(nid)) continue;                     /* premier arrivé gagne */
        if (g_exports_n == g_exports_cap) {
            g_exports_cap = g_exports_cap ? g_exports_cap * 2 : 256;
            export_ent *e = realloc(g_exports, g_exports_cap * sizeof *e);
            if (!e) return -1;
            g_exports = e;
        }
        g_exports[g_exports_n++] = (export_ent){ nid, (uint64_t)(uintptr_t)(m->base + s->st_value) };
        n++;
    }
    LOG_INFO("%s : %d symboles exportés", m->path, n);
    if (n) rebind_pending();
    return n;
}

uint64_t link_module_symbol(module *m, const char *sym)
{
    link_ctx c;
    if (parse_tables(m, &c)) return 0;
    uint64_t want;
    const char *h = strchr(sym, '#');
    if (h) { if (h - sym != 11 || !nid_decode(sym, &want)) return 0; }
    else want = nid_hash(sym);
    for (uint64_t i = 1; i < c.nsyms; i++) {
        const Elf64_Sym *s = &c.symtab[i];
        int bind = ELF64_ST_BIND(s->st_info);
        if (s->st_shndx == SHN_UNDEF || (bind != STB_GLOBAL && bind != STB_WEAK)) continue;
        if (s->st_name == 0 || s->st_name >= c.strsz) continue;
        const char *name = c.strtab + s->st_name;
        uint64_t nid;
        const char *hh = strchr(name, '#');
        if (hh) { if (hh - name != 11 || !nid_decode(name, &nid)) continue; }
        else nid = nid_hash(name);
        if (nid == want) return (uint64_t)(uintptr_t)(m->base + s->st_value);
    }
    return 0;
}

int link_module(module *m)
{
    link_ctx c;
    int pr = parse_tables(m, &c);
    if (pr < 0) return -1;
    if (pr > 0) { LOG_INFO("pas de table de symboles : rien à lier"); return 0; }

    c.resolved = calloc(c.nsyms ? c.nsyms : 1, sizeof *c.resolved);
    c.done = calloc(c.nsyms ? c.nsyms : 1, 1);
    if (!c.resolved || !c.done) { free(c.resolved); free(c.done); return -1; }

    int rc = 0;
    if (c.rela && apply(&c, c.rela, c.relasz)) rc = -1;
    if (!rc && c.jmprel && apply(&c, c.jmprel, c.jmprelsz)) rc = -1;
    free(c.resolved); free(c.done);
    if (!rc)
        LOG_INFO("liaison : %llu relocations, %d imports HLE, %d vers modules, %d inconnus (stubs)",
                 (unsigned long long)((c.relasz + c.jmprelsz) / sizeof(Elf64_Rela)), c.n_hle, c.n_mod, c.n_unknown);
    return rc;
}
