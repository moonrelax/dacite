/* Agc HLE (libSceAgc) : API GPU bas niveau de la PS5.
 *
 * Écrit à partir du désassemblage de l'appelant (driver Mesa embarqué du
 * store homebrew) ; seules les fonctions dont la sémantique est établie sont
 * implémentées, les autres restent des stubs du lieur (retour 0).
 *
 * sceAgcGetRegisterDefaults : sans argument, renvoie un descripteur dont
 *   +0x00 = pointeur vers un pointeur sur le tableau {u16 reg, u16 0, u32 val}
 *   +0x20 = nombre d'entrées.
 * L'appelant y cherche les 16 registres de contexte CB_COLOR0_* (gfx10, en
 * mots depuis 0xA000) et échoue s'il en manque un. Valeur par défaut : 0
 * (cible couleur désactivée), ce qui correspond à l'état de reset. */
#include "hle.h"
#include "hle_int.h"
#include "log.h"
#include "../gpu/gpu_pm4.h"
#include <pthread.h>
#include <stdint.h>
#include <string.h>

typedef struct { uint16_t reg; uint16_t pad; uint32_t val; } agc_reg;

static const agc_reg cx_defaults[] = {
    { 0x318, 0, 0 },  /* CB_COLOR0_BASE */
    { 0x31b, 0, 0 },  /* CB_COLOR0_VIEW */
    { 0x31c, 0, 0 },  /* CB_COLOR0_INFO */
    { 0x31d, 0, 0 },  /* CB_COLOR0_ATTRIB */
    { 0x31e, 0, 0 },  /* CB_COLOR0_DCC_CONTROL */
    { 0x31f, 0, 0 },  /* CB_COLOR0_CMASK */
    { 0x321, 0, 0 },  /* CB_COLOR0_FMASK */
    { 0x323, 0, 0 },  /* CB_COLOR0_CLEAR_WORD0 */
    { 0x324, 0, 0 },  /* CB_COLOR0_CLEAR_WORD1 */
    { 0x325, 0, 0 },  /* CB_COLOR0_DCC_BASE */
    { 0x390, 0, 0 },  /* CB_COLOR0_BASE_EXT */
    { 0x398, 0, 0 },  /* CB_COLOR0_CMASK_BASE_EXT */
    { 0x3a0, 0, 0 },  /* CB_COLOR0_FMASK_BASE_EXT */
    { 0x3a8, 0, 0 },  /* CB_COLOR0_DCC_BASE_EXT */
    { 0x3b0, 0, 0 },  /* CB_COLOR0_ATTRIB2 */
    { 0x3b8, 0, 0 },  /* CB_COLOR0_ATTRIB3 */
};

static const agc_reg *const cx_defaults_ptr = cx_defaults;

static const struct {
    const agc_reg *const *regs;          /* +0x00 */
    uint64_t       rsv[3];               /* +0x08 */
    uint32_t       count;                /* +0x20 */
} reg_defaults = { &cx_defaults_ptr, {0}, sizeof cx_defaults / sizeof *cx_defaults };

/* sceAgcGetRegisterDefaults2(version) : descripteur compact
 *   +0x00..+0x18 = 4 tables de pointeurs (NULL si vide) ; l'entrée i pointe
 *                  sur une suite de paires {u32 reg, u32 val}
 *   +0x20..+0x2C = nombre de paires de chaque table de registres
 *   +0x30 = tableau de triplets {u32 hachage du nom, u32 spec, u32 0}
 *   +0x38 = nombre de triplets.
 * L'appelant cherche un hachage, puis lit tables[spec & 3][(spec & 0x3fc) >> 2]
 * et copie la suite de paires (taille codée dans les bits hauts de spec).
 * Seules les données de la version 10 sont présentes (la v12 les partage) ;
 * toute autre version renvoie NULL. */
#include "agc_regdefaults_v10.h"
#include <pthread.h>

typedef struct {
    const uint32_t *tables[4];           /* +0x00 */
    uint32_t        pairs[4];            /* +0x20 */
    const uint32_t *types;               /* +0x30 */
    uint32_t        ntypes;              /* +0x38 */
} agc_regdef2;

#define V10(tag, n) agc_v10_##tag##_##n
#define PTRS(tag, n, N) static const uint32_t *ptrs_##tag##n[(N) ? (N) : 1]
PTRS(pub, 0, AGC_V10_PUB_OFF0_N); PTRS(pub, 1, AGC_V10_PUB_OFF1_N);
PTRS(pub, 2, AGC_V10_PUB_OFF2_N); PTRS(pub, 3, AGC_V10_PUB_OFF3_N);
PTRS(int, 0, AGC_V10_INT_OFF0_N); PTRS(int, 1, AGC_V10_INT_OFF1_N);
PTRS(int, 2, AGC_V10_INT_OFF2_N); PTRS(int, 3, AGC_V10_INT_OFF3_N);

static agc_regdef2 regdef_v10_pub, regdef_v10_int;
static pthread_once_t regdef_once = PTHREAD_ONCE_INIT;
static int regdef_ok;

/* Remplit une table de pointeurs ; échoue si un décalage sort des paires. */
static int fill_ptrs(const uint32_t **dst, const uint16_t *off, uint32_t noff,
                     const uint32_t *regs, uint32_t nwords)
{
    for (uint32_t i = 0; i < noff; i++) {
        if ((uint32_t)off[i] * 2 >= nwords) return 0;
        dst[i] = regs + (uint32_t)off[i] * 2;
    }
    return 1;
}

#define FILL(d, tag, TAG, k) do { \
    (d).tables[k] = AGC_V10_##TAG##_OFF##k##_N ? (const uint32_t *)ptrs_##tag##k : NULL; \
    (d).pairs[k]  = AGC_V10_##TAG##_REGS##k##_N / 2; \
    ok &= fill_ptrs(ptrs_##tag##k, V10(tag, off##k), AGC_V10_##TAG##_OFF##k##_N, \
                    V10(tag, regs##k), AGC_V10_##TAG##_REGS##k##_N); } while (0)

static void regdef_build(void)
{
    int ok = 1;
    FILL(regdef_v10_pub, pub, PUB, 0); FILL(regdef_v10_pub, pub, PUB, 1);
    FILL(regdef_v10_pub, pub, PUB, 2); FILL(regdef_v10_pub, pub, PUB, 3);
    regdef_v10_pub.types  = V10(pub, types);
    regdef_v10_pub.ntypes = AGC_V10_PUB_TYPES_N / 3;
    FILL(regdef_v10_int, int, INT, 0); FILL(regdef_v10_int, int, INT, 1);
    FILL(regdef_v10_int, int, INT, 2); FILL(regdef_v10_int, int, INT, 3);
    regdef_v10_int.types  = V10(int, types);
    regdef_v10_int.ntypes = AGC_V10_INT_TYPES_N / 3;
    regdef_ok = ok;
}

static const agc_regdef2 *regdef_get(int version, int internal)
{
    if (version != 10 && version != 12) {
        LOG_ERR("Agc : sceAgcGetRegisterDefaults2%s(%d) : version sans données -> NULL",
                internal ? "Internal" : "", version);
        return NULL;
    }
    pthread_once(&regdef_once, regdef_build);
    if (!regdef_ok) { LOG_ERR("Agc : table v10 incohérente -> NULL"); return NULL; }
    LOG_INFO("Agc : sceAgcGetRegisterDefaults2%s(%d) -> données v10",
             internal ? "Internal" : "", version);
    return internal ? &regdef_v10_int : &regdef_v10_pub;
}

static const void *sceAgcGetRegisterDefaults2(int version) { return regdef_get(version, 0); }
static const void *sceAgcGetRegisterDefaults2Internal(int version) { return regdef_get(version, 1); }

static int sceAgcInit(int flags)
{
    LOG_INFO("Agc : sceAgcInit(%d)", flags);
    return 0;
}

static const void *sceAgcGetRegisterDefaults(void)
{
    return &reg_defaults;
}

/* En-tête de shader Agc (magic "1234") : les champs u64 de +0x08 à +0x38
 * sont des décalages relatifs au champ lui-même (0 = absent). Constaté sur
 * le store : +0x20 -> paires {reg,val} (compte octet +0x5c), +0x18 -> paires
 * (compte +0x5b), +0x28 -> paires (compte +0x5a). CreateShader les
 * transforme en pointeurs, en place, et renvoie l'en-tête comme objet. */
static int sceAgcCreateShader(void **out, uint8_t *hdr, const void *code)
{
    if (!out || !hdr || memcmp(hdr, "1234", 4) != 0) {
        LOG_ERR("Agc : CreateShader en-tête inconnu %p", (void *)hdr);
        return -1;
    }
    for (int off = 0x08; off <= 0x38; off += 8) {
        if (off == 0x10) continue;      /* +0x10 = adresse du code, écrite ci-dessous */
        uint64_t v;
        memcpy(&v, hdr + off, 8);
        if (v) { v += (uint64_t)(uintptr_t)(hdr + off); memcpy(hdr + off, &v, 8); }
    }
    /* +0x08 -> table des entrées (sémantiques) : ses champs +0x00..+0x20 sont
     * aussi des décalages relatifs au champ (+0x00 -> u16[] indexé par
     * sémantique, +0x08.. -> listes dont les comptes u16 sont en +0x2e). */
    uint64_t sem;
    memcpy(&sem, hdr + 0x08, 8);
    if (sem) {
        uint8_t *t = (uint8_t *)(uintptr_t)sem;
        for (int off = 0; off <= 0x20; off += 8) {
            uint64_t v;
            memcpy(&v, t + off, 8);
            if (v) { v += (uint64_t)(uintptr_t)(t + off); memcpy(t + off, &v, 8); }
        }
    }
    LOG_INFO("Agc : CreateShader %p code=%p", (void *)hdr, code);
    /* Paires SH (+0x20, compte +0x5c) : le pilote y écrit l'adresse du code
     * dans SPI_SHADER_PGM_LO/HI_xx (décalages 0x08/0x09 modulo 0x40). */
    uint64_t sh;
    uint32_t nsh;
    memcpy(&sh, hdr + 0x20, 8);
    memcpy(&nsh, hdr + 0x5c, 4);
    uint32_t *r = (uint32_t *)(uintptr_t)sh;
    for (uint32_t i = 0; r && code && i < nsh && i < 64; i++) {
        uint32_t lo = r[2 * i] & 0x3F;
        if (lo == 0x08) r[2 * i + 1] = (uint32_t)((uintptr_t)code >> 8);
        else if (lo == 0x09) r[2 * i + 1] = (uint32_t)((uintptr_t)code >> 40);
    }
    uint64_t ca = (uint64_t)(uintptr_t)code;
    memcpy(hdr + 0x10, &ca, 8);
    *out = hdr;
    return 0;
}

/* ---- Command buffers (Dcb/Cb) ------------------------------------------
 * Structure lue chez l'appelant : +0x10 curseur, +0x18 fin, +0x20 rappel de
 * débordement cb_full(cb, ndw) (0 = échec). Chaque fonction écrit son paquet
 * PM4 au curseur, l'avance et renvoie l'adresse du paquet (NULL si plein). */
typedef struct agc_cb {
    uint32_t *begin, *end0, *cur, *end;
    int (*full)(struct agc_cb *, uint32_t);
} agc_cb;

enum { OP_NOP = 0x10, OP_INDEX_BUFFER_SIZE = 0x13, OP_INDEX_BASE = 0x26,
       OP_DRAW_INDEX_2 = 0x27, OP_INDEX_TYPE = 0x2A, OP_DRAW_INDEX_AUTO = 0x2D,
       OP_NUM_INSTANCES = 0x2F, OP_WRITE_DATA = 0x37, OP_WAIT_REG_MEM = 0x3C, OP_RELEASE_MEM = 0x49,
       OP_DMA_DATA = 0x50, OP_ACQUIRE_MEM = 0x58,
       OP_SET_CONTEXT_REG = 0x69, OP_SET_SH_REG = 0x76, OP_SET_UCONFIG_REG = 0x79 };

static uint32_t *cb_alloc(agc_cb *cb, uint32_t ndw)
{
    if (!cb || !cb->cur) return NULL;
    if (cb->cur + ndw > cb->end) {
        if (!cb->full || !cb->full(cb, ndw) || cb->cur + ndw > cb->end) return NULL;
    }
    uint32_t *p = cb->cur;
    cb->cur += ndw;
    return p;
}

/* Paquet de type 3 avec `body` dwords de charge utile. */
static uint32_t *pkt(agc_cb *cb, uint32_t op, uint32_t body)
{
    uint32_t *p = cb_alloc(cb, body + 1);
    if (p) p[0] = PM4_TYPE3(op, body);
    return p;
}

static uint32_t *sceAgcDcbAcquireMem(agc_cb *cb, uint32_t engine, uint32_t cb_db,
                                     uint32_t gcr, uint64_t base, uint64_t size, uint32_t poll)
{
    (void)engine; (void)cb_db;
    uint32_t *p = pkt(cb, OP_ACQUIRE_MEM, 7);
    if (!p) return NULL;
    p[1] = 0;
    p[2] = (uint32_t)size; p[3] = (uint32_t)(size >> 32);
    p[4] = (uint32_t)base; p[5] = (uint32_t)(base >> 32);
    p[6] = poll; p[7] = gcr;
    return p;
}

/* RELEASE_MEM : (cb, événement, gcr, dst, ?, adresse, data_sel, valeur, ...).
 * Constaté : fin de trame (0x28 BOTTOM_OF_PIPE_TS) avec data_sel 2 et la
 * valeur 'CSP5' à begin+0x3fc0, que le CPU attend. */
static uint32_t *sceAgcCbReleaseMem(agc_cb *cb, uint32_t event, uint32_t gcr, uint32_t dst,
                                    uint32_t a4, uint64_t addr, uint32_t data_sel, uint64_t value)
{
    LOG_TRACE("Agc : ReleaseMem ev=%#x gcr=%#x dst=%u a4=%u addr=%#llx sel=%u val=%#llx",
              event, gcr, dst, a4, (unsigned long long)addr, data_sel, (unsigned long long)value);
    uint32_t *p = pkt(cb, OP_RELEASE_MEM, 7);
    if (!p) return NULL;
    p[1] = (event & 0x3Fu) | (5u << 8) | (gcr << 12);
    p[2] = ((data_sel & 7u) << 29) | ((a4 & 3u) << 24) | ((dst & 3u) << 16);
    p[3] = (uint32_t)addr; p[4] = (uint32_t)(addr >> 32);
    p[5] = (uint32_t)value; p[6] = (uint32_t)(value >> 32);
    p[7] = 0;
    return p;
}

static uint32_t *sceAgcCbSetShRegisterRangeDirect(agc_cb *cb, uint32_t off, const uint32_t *vals,
                                                  uint32_t n)
{
    uint32_t *p = pkt(cb, OP_SET_SH_REG, n + 1);
    if (!p) return NULL;
    p[1] = off;
    /* vals = NULL : le jeu réserve la place et écrit les valeurs ensuite
     * (via V++UgBtQhn0 ci-dessous). */
    if (n) { if (vals) memcpy(p + 2, vals, n * 4); else memset(p + 2, 0, n * 4); }
    return p;
}

/* Tableaux {u16 reg, u16, u32 val} « indirects » : le jeu garde le paquet
 * renvoyé comme objet patch, puis change l'adresse du tableau
 * (sceAgcSet*RegIndirectPatchSetAddress) et y ajoute des entrées
 * (…AddRegisters) après l'enregistrement. Constaté dans l'eboot : le tableau
 * commence à l'adresse donnée et grandit vers le haut. On émet donc un NOP
 * privé PM4_IREG_MAGIC (voir gpu_pm4.h) que le lecteur PM4 développe au
 * moment de l'exécution, quand les entrées sont écrites. */
static uint32_t *set_indirect(agc_cb *cb, uint32_t op, const agc_reg *r, uint32_t n)
{
    uint32_t *p = pkt(cb, OP_NOP, 5);
    if (!p) return NULL;
    uint64_t a = (uint64_t)(uintptr_t)r;
    p[1] = PM4_IREG_MAGIC; p[2] = op;
    p[3] = (uint32_t)a; p[4] = (uint32_t)(a >> 32);
    p[5] = r ? n : 0;
    return p;
}

static int ireg_ok(const uint32_t *p, const char *fn)
{
    if (p && p[0] == PM4_TYPE3(OP_NOP, 5) && p[1] == PM4_IREG_MAGIC) return 1;
    LOG_ERR("Agc : %s sur un objet qui n'est pas un patch indirect (%p)", fn, (const void *)p);
    return 0;
}
static int ireg_set_address(uint32_t *p, const void *addr, const char *fn)
{
    if (!ireg_ok(p, fn)) return -1;
    uint64_t a = (uint64_t)(uintptr_t)addr;
    p[3] = (uint32_t)a; p[4] = (uint32_t)(a >> 32);
    return 0;
}
static int ireg_add(uint32_t *p, uint32_t n, const char *fn)
{
    if (!ireg_ok(p, fn)) return -1;
    p[5] += n;
    return 0;
}
static int sceAgcSetCxRegIndirectPatchSetAddress(uint32_t *p, const void *a) { return ireg_set_address(p, a, __func__); }
static int sceAgcSetShRegIndirectPatchSetAddress(uint32_t *p, const void *a) { return ireg_set_address(p, a, __func__); }
static int sceAgcSetUcRegIndirectPatchSetAddress(uint32_t *p, const void *a) { return ireg_set_address(p, a, __func__); }
static int sceAgcSetCxRegIndirectPatchAddRegisters(uint32_t *p, uint32_t n) { return ireg_add(p, n, __func__); }
static int sceAgcSetShRegIndirectPatchAddRegisters(uint32_t *p, uint32_t n) { return ireg_add(p, n, __func__); }
static int sceAgcSetUcRegIndirectPatchAddRegisters(uint32_t *p, uint32_t n) { return ireg_add(p, n, __func__); }

static uint32_t *sceAgcDcbSetShRegistersIndirect(agc_cb *cb, const agc_reg *r, uint32_t n)
{ return set_indirect(cb, OP_SET_SH_REG, r, n); }
static uint32_t *sceAgcDcbSetCxRegistersIndirect(agc_cb *cb, const agc_reg *r, uint32_t n)
{ return set_indirect(cb, OP_SET_CONTEXT_REG, r, n); }
static uint32_t *sceAgcDcbSetUcRegistersIndirect(agc_cb *cb, const agc_reg *r, uint32_t n)
{ return set_indirect(cb, OP_SET_UCONFIG_REG, r, n); }

static uint32_t *sceAgcDcbDrawIndexAuto(agc_cb *cb, uint32_t count, uint32_t flags)
{
    (void)flags;
    uint32_t *p = pkt(cb, OP_DRAW_INDEX_AUTO, 2);
    if (p) { p[1] = count; p[2] = 2; /* SOURCE_SELECT = auto-index */ }
    return p;
}

static uint32_t *sceAgcDcbDrawIndex(agc_cb *cb, uint32_t count, uint64_t index_addr, uint32_t flags)
{
    (void)flags;
    uint32_t *p = pkt(cb, OP_DRAW_INDEX_2, 5);
    if (p) {
        p[1] = count; p[2] = (uint32_t)index_addr; p[3] = (uint32_t)(index_addr >> 32);
        p[4] = count; p[5] = 0;
    }
    return p;
}

static uint32_t *one(agc_cb *cb, uint32_t op, uint32_t v)
{
    uint32_t *p = pkt(cb, op, 1);
    if (p) p[1] = v;
    return p;
}
static uint32_t *sceAgcDcbSetIndexSize(agc_cb *cb, uint32_t size, uint32_t cache)
{ (void)cache; return one(cb, OP_INDEX_TYPE, size); }
static uint32_t *sceAgcDcbSetIndexCount(agc_cb *cb, uint32_t n) { return one(cb, OP_INDEX_BUFFER_SIZE, n); }
static uint32_t *sceAgcDcbSetNumInstances(agc_cb *cb, uint32_t n) { return one(cb, OP_NUM_INSTANCES, n); }
static uint32_t *sceAgcDcbSetIndexBuffer(agc_cb *cb, uint64_t addr)
{
    uint32_t *p = pkt(cb, OP_INDEX_BASE, 2);
    if (p) { p[1] = (uint32_t)addr; p[2] = (uint32_t)(addr >> 32); }
    return p;
}

/* Le flip réel passe par sceVideoOutSubmitFlip : ici un NOP de même place. */
/* Flip en fin de DCB : (cb, handle VideoOut, index du tampon, mode, arg, …).
 * Encodé en NOP privé que le thread GPU transmet à VideoOut après les draws. */
static uint32_t *sceAgcDcbSetFlip(agc_cb *cb, uint32_t h, uint32_t idx, uint32_t mode, int64_t arg)
{
    uint32_t *p = pkt(cb, OP_NOP, 6);
    if (p) {
        p[1] = PM4_FLIP_MAGIC; p[2] = h; p[3] = idx; p[4] = mode;
        p[5] = (uint32_t)arg; p[6] = (uint32_t)((uint64_t)arg >> 32);
    }
    return p;
}

/* k3GhuSNmBLU : nom inconnu, (cb, a, b, c, flags) ; doit renvoyer un paquet. */
static uint32_t *agc_k3GhuSNmBLU(agc_cb *cb, uint32_t a, uint32_t b, uint32_t c, uint32_t f)
{
    (void)a; (void)b; (void)c; (void)f;
    LOG_TRACE("Agc : k3GhuSNmBLU %#x %#x %#x %#x", a, b, c, f);
    return one(cb, OP_NOP, 0);
}

/* sceAgcCbNop(cb, ndw) : NOP de ndw dwords au total (en-tête compris),
 * charge utile mise à zéro. TABS s'en sert comme mémoire de travail dans le
 * cb (adresse obtenue par V++UgBtQhn0). */
static uint32_t *sceAgcCbNop(agc_cb *cb, uint32_t ndw)
{
    if (ndw < 1) ndw = 1;
    uint32_t *p = cb_alloc(cb, ndw);
    if (!p) return NULL;
    /* Corps 0 non encodable en type 3 : un NOP d'un seul dword est un type 2. */
    p[0] = ndw == 1 ? 0x80000000u : PM4_TYPE3(OP_NOP, ndw - 1);
    if (ndw > 1) memset(p + 1, 0, (ndw - 1) * 4);
    return p;
}

/* DMA_DATA : (cb, a1, a2, a3, a4, src_sel, src/données, a7, octets, …).
 * Constaté (TABS, init) : src_sel 2 (DATA) = remplissage avec une valeur,
 * destination fixée plus tard par #IxYiarKlXxM. Encodage gfx10 :
 *   [1] SRC_SEL bits 29-30, DST_SEL bits 20-21 (0 = adresse)
 *   [2..3] source ou donnée, [4..5] destination, [6] nombre d'octets.
 * Le sens exact de a1..a4 et a7 n'est pas établi ; ils sont ignorés. */
static uint32_t *sceAgcDcbDmaData(agc_cb *cb, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
                                  uint32_t src_sel, uint64_t src, uint64_t a7, uint32_t bytes)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a7;
    LOG_TRACE("Agc : DmaData %u %u %u %u sel=%u src=%#llx a7=%#llx n=%u", a1, a2, a3, a4, src_sel,
              (unsigned long long)src, (unsigned long long)a7, bytes);
    uint32_t *p = pkt(cb, OP_DMA_DATA, 6);
    if (!p) return NULL;
    p[1] = (src_sel & 3u) << 29;
    p[2] = (uint32_t)src; p[3] = (uint32_t)(src >> 32);
    p[4] = 0; p[5] = 0;
    p[6] = bytes & 0x3FFFFFFu;
    return p;
}

/* WAIT_REG_MEM : (cb, a1, fonction, a3, a4, adresse, référence, masque, poll).
 * Constaté : fonction 3 (égal), adresse 0 corrigée ensuite par
 * sceAgcWaitRegMemPatchAddress. On attend toujours en mémoire. */
static uint32_t *sceAgcDcbWaitRegMem(agc_cb *cb, uint32_t a1, uint32_t fn, uint32_t a3, uint32_t a4,
                                     uint64_t addr, uint32_t ref, uint32_t mask, uint32_t poll)
{
    (void)a1; (void)a3; (void)a4;
    uint32_t *p = pkt(cb, OP_WAIT_REG_MEM, 6);
    if (!p) return NULL;
    p[1] = (fn & 7u) | (1u << 4);
    p[2] = (uint32_t)addr; p[3] = (uint32_t)(addr >> 32);
    p[4] = ref; p[5] = mask; p[6] = poll;
    return p;
}

/* #i1jyy49AjXU = sceAgcDcbWriteData(cb, dst, cache, adresse, données, n, inc, confirm).
 * On émet un vrai WRITE_DATA PM4 vers la mémoire (dst_sel 5). Constaté : le jeu passe
 * dst = 4 ; on le tient pour « mémoire » (déduction). Adresse 0 permise : corrigée
 * plus tard. */
static uint32_t *sceAgcDcbWriteData(agc_cb *cb, uint32_t dst, uint32_t cache, uint64_t addr,
                                    const uint32_t *data, uint32_t n, uint32_t inc, uint32_t confirm)
{
    (void)cache; (void)inc;
    if (!cb || !data || n == 0 || n > 0x3FFDu) {
        LOG_ERR("Agc : WriteData invalide (cb %p, données %p, n %u)", (void *)cb, (const void *)data, n);
        return NULL;
    }
    static int warned;
    if ((dst & 0xFF) != 4 && !warned) { warned = 1; LOG_INFO("Agc : WriteData dst %u traité comme mémoire", dst & 0xFF); }
    uint32_t *p = pkt(cb, OP_WRITE_DATA, n + 3);
    if (!p) return NULL;
    p[1] = (5u << 8) | ((confirm & 0xFF) ? 1u << 20 : 0);
    p[2] = (uint32_t)addr; p[3] = (uint32_t)(addr >> 32);
    for (uint32_t k = 0; k < n; k++) p[4 + k] = data[k];
    return p;
}

static int is_op(const uint32_t *p, uint32_t op, const char *who)
{
    uint32_t got = p ? (p[0] >> 8) & 0xFF : 0;
    if (p && (p[0] >> 30) == 3 && got == op) return 1;
    LOG_ERR("Agc : %s sur un paquet inattendu (%p, op %#x)", who, (const void *)p, got);
    return 0;
}

static int sceAgcWaitRegMemPatchAddress(uint32_t *p, uint64_t addr)
{
    if (!is_op(p, OP_WAIT_REG_MEM, "WaitRegMemPatchAddress")) return -1;
    p[2] = (uint32_t)addr; p[3] = (uint32_t)(addr >> 32);
    return 0;
}

/* #IxYiarKlXxM : nom inconnu. Appelée sur le paquet de sceAgcDcbDmaData avec
 * l'adresse de travail : on la tient pour la correction de la destination
 * (déduction, le paquet DATA n'ayant pas de source mémoire). */
static int agc_IxYiarKlXxM(uint32_t *p, uint64_t addr)
{
    if (!is_op(p, OP_DMA_DATA, "IxYiarKlXxM")) return -1;
    p[4] = (uint32_t)addr; p[5] = (uint32_t)(addr >> 32);
    return 0;
}

/* #0fWWK5uG9rQ : nom inconnu. Appelée sur le paquet de sceAgcCbReleaseMem
 * avec la même adresse : correction de l'adresse de destination. */
static int agc_0fWWK5uG9rQ(uint32_t *p, uint64_t addr)
{
    if (!is_op(p, OP_RELEASE_MEM, "0fWWK5uG9rQ")) return -1;
    p[3] = (uint32_t)addr; p[4] = (uint32_t)(addr >> 32);
    return 0;
}

/* V++UgBtQhn0 : nom inconnu, (u32 **out, paquet, k) avec k = 0 ou 1. Le jeu
 * l'appelle sur le paquet renvoyé par SetShRegisterRangeDirect(vals = NULL),
 * puis écrit les valeurs à partir de *out (*out - 4*reg_début sert de base
 * indexée par registre) : *out = début des valeurs du paquet. Le sens de k
 * n'est pas établi ; nos paquets SET_*_REG ont tous les valeurs en +2. */
static int agc_V__UgBtQhn0(uint32_t **out, uint32_t *p, uint32_t k)
{
    (void)k;
    uint32_t op = p ? (p[0] >> 8) & 0xFF : 0;
    if (out && op == OP_NOP && p && (p[0] >> 30) == 3) { *out = p + 1; return 0; }  /* charge du NOP */
    if (!out || (op != OP_SET_SH_REG && op != OP_SET_CONTEXT_REG && op != OP_SET_UCONFIG_REG)) {
        LOG_ERR("Agc : V++UgBtQhn0 sur un paquet non reconnu (%p, op %#x)", (void *)p, op);
        if (out) *out = NULL;
        return -1;
    }
    *out = p + 2;
    return 0;
}

static int sceAgcLinkShaders(void) { return 0; }
static int sceAgcSuspendPoint(void) { return 0; }
static int sceAgcDriverWaitUntilSafeForRendering(void) { return 0; }

/* Réglages de pilote (anneau tessellation, paramètre off-chip des hull shaders) : notre
 * traducteur Vulkan ne les utilise pas ; acceptés sans effet. */
static int sceAgcDriverSetTFRing(uint64_t ring, uint64_t size)
{
    static int w; if (!w++) LOG_INFO("Agc : SetTFRing %#llx/%#llx ignoré", (unsigned long long)ring, (unsigned long long)size);
    return 0;
}
static int sceAgcDriverSetHsOffchipParam(uint64_t buf, uint64_t param)
{
    static int w; if (!w++) LOG_INFO("Agc : SetHsOffchipParam %#llx/%#llx ignoré", (unsigned long long)buf, (unsigned long long)param);
    return 0;
}

/* Événement graphique (filtre -14) : enregistré dans la file et déclenché par
 * RELEASE_MEM / EVENT_WRITE_EOP lorsque INT_SEL != 0. */
#define MAX_EOP_EVENTS 8
static struct {
    pthread_mutex_t mx;
    int n;
    struct { equeue *q; int slot; uint64_t id; } ev[MAX_EOP_EVENTS];
} E = { .mx = PTHREAD_MUTEX_INITIALIZER };

static int sceAgcDriverAddEqEvent(equeue *q, uint64_t id, void *udata)
{
    if (!q) return SCE_KERNEL_ERR(22);
    int slot = equeue_add(q, id, -14, udata);
    if (slot < 0) return SCE_KERNEL_ERR(12);
    pthread_mutex_lock(&E.mx);
    int ok = 0;
    for (int i = 0; i < E.n; i++)
        if (E.ev[i].q == q && E.ev[i].slot == slot) { E.ev[i].id = id; ok = 1; break; }
    if (!ok && E.n < MAX_EOP_EVENTS) {
        E.ev[E.n].q = q; E.ev[E.n].slot = slot; E.ev[E.n].id = id;
        E.n++;
        ok = 1;
    }
    pthread_mutex_unlock(&E.mx);
    return ok ? 0 : SCE_KERNEL_ERR(12);
}

void agc_trigger_eop(uint32_t int_ctxid)
{
    pthread_mutex_lock(&E.mx);
    for (int i = 0; i < E.n; i++)
        if (E.ev[i].id == int_ctxid) equeue_trigger(E.ev[i].q, E.ev[i].slot, 0);
    pthread_mutex_unlock(&E.mx);
}

/* Remise à zéro de la file : seul op 0x3FF est connu (sinon refus, NULL). Le 3e argument
 * (vu à 0xa sur TABS) n'a pas de sens établi ; le paquet est un NOP pour notre lecteur PM4. */
static uint32_t *sceAgcDcbResetQueue(agc_cb *cb, uint32_t op, uint32_t arg)
{
    if (op != 0x3FF) {
        LOG_ERR("Agc : ResetQueue op %#x non pris en charge", op);
        return NULL;
    }
    static int w; if (!w++) LOG_INFO("Agc : ResetQueue 3e argument %#x ignoré", arg);
    return sceAgcCbNop(cb, 2);
}

/* Attente « flip terminé » avant de réécrire le tampon : nos flips sont exécutés dans l'ordre
 * par le thread GPU, l'attente est donc implicite ; NOP de même taille (7 dwords). */
static uint32_t *sceAgcDcbWaitUntilSafeForRendering(agc_cb *cb, uint32_t h, uint32_t idx)
{ (void)h; (void)idx; return sceAgcCbNop(cb, 7); }

/* EVENT_WRITE (PM4 0x46) : dw1 = EVENT_TYPE | EVENT_INDEX << 8 ; adresse en plus pour les
 * événements de type 0x38/0x39 (échantillonnage de compteurs). */
static uint32_t *sceAgcDcbEventWrite(agc_cb *cb, uint32_t type, uint64_t addr)
{
    if (type > 0x3F) return NULL;
    int with_addr = type == 0x38 || type == 0x39;
    uint32_t idx = with_addr ? 1 : (type == 7 || type == 0xF || type == 0x10) ? 4 : 0;
    uint32_t *p = pkt(cb, 0x46, with_addr ? 3 : 1);
    if (!p) return NULL;
    p[1] = type | idx << 8;
    if (with_addr) { p[2] = (uint32_t)addr; p[3] = (uint32_t)(addr >> 32); }
    return p;
}

/* Marqueurs de débogage : NOP portant la chaîne (terminée par 0) / NOP vide. */
static uint32_t *sceAgcDcbPushMarker(agc_cb *cb, const char *str)
{
    size_t n = str ? strlen(str) + 1 : 1;
    uint32_t body = (uint32_t)((n + 3) / 4);
    uint32_t *p = pkt(cb, OP_NOP, body);
    if (!p) return NULL;
    memset(p + 1, 0, body * 4);
    if (str) memcpy(p + 1, str, n);
    return p;
}
static uint32_t *sceAgcDcbPopMarker(agc_cb *cb) { return sceAgcCbNop(cb, 2); }

/* 23LRUSvYu1M : initialisation de l'état Agc du titre (nom réel inconnu). L'état commence
 * par la version d'interface demandée suivie d'un mot nul ; rien d'autre n'est requis ici. */
static int agc_23LRUSvYu1M(uint32_t *state, uint32_t version)
{
    if (!state) return SCE_KERNEL_ERR(22);
    state[0] = version; state[1] = 0;
    LOG_INFO("Agc : init état %p version %u", (void *)state, version);
    return 0;
}

/* -KRzWekV120 : nom inconnu, mêmes arguments que SetIndexSize (+1 ignoré). */
static uint32_t *agc_KRzWekV120(agc_cb *cb, uint32_t size, uint32_t cache, uint32_t x)
{ (void)x; return sceAgcDcbSetIndexSize(cb, size, cache); }

typedef struct { uint64_t addr; uint32_t ndw; uint32_t flags; } agc_submit;

static int sceAgcDriverSubmitDcb(const agc_submit *s)
{
    if (!s || !s->addr || !s->ndw) return -1;
    LOG_TRACE("Agc : SubmitDcb %#llx %u dw", (unsigned long long)s->addr, s->ndw);
    return gpu_submit_dcb((const uint32_t *)(uintptr_t)s->addr, s->ndw);
}

const hle_sym hle_agc_syms[] = {
    HLE(sceAgcInit), HLE(sceAgcGetRegisterDefaults), HLE(sceAgcGetRegisterDefaults2), HLE(sceAgcGetRegisterDefaults2Internal), HLE(sceAgcCreateShader),
    HLE(sceAgcDcbAcquireMem), HLE(sceAgcCbReleaseMem), HLE(sceAgcCbSetShRegisterRangeDirect),
    HLE(sceAgcDcbSetShRegistersIndirect), HLE(sceAgcDcbSetCxRegistersIndirect),
    HLE(sceAgcDcbSetUcRegistersIndirect), HLE(sceAgcDcbDrawIndexAuto), HLE(sceAgcDcbDrawIndex),
    HLE(sceAgcDcbSetIndexSize), HLE(sceAgcDcbSetIndexCount), HLE(sceAgcDcbSetNumInstances),
    HLE(sceAgcDcbSetIndexBuffer), HLE(sceAgcDcbSetFlip), HLE(sceAgcLinkShaders),
    HLE(sceAgcSuspendPoint), HLE(sceAgcDriverWaitUntilSafeForRendering),
    HLE(sceAgcDriverSubmitDcb), HLE_AS("#k3GhuSNmBLU", agc_k3GhuSNmBLU), HLE_AS("#V++UgBtQhn0", agc_V__UgBtQhn0),
    HLE(sceAgcCbNop), HLE(sceAgcDcbDmaData), HLE(sceAgcDcbWaitRegMem), HLE(sceAgcWaitRegMemPatchAddress),
    HLE(sceAgcSetCxRegIndirectPatchSetAddress), HLE(sceAgcSetShRegIndirectPatchSetAddress),
    HLE(sceAgcSetUcRegIndirectPatchSetAddress), HLE(sceAgcSetCxRegIndirectPatchAddRegisters),
    HLE(sceAgcSetShRegIndirectPatchAddRegisters), HLE(sceAgcSetUcRegIndirectPatchAddRegisters),
    HLE_AS("#IxYiarKlXxM", agc_IxYiarKlXxM), HLE_AS("#i1jyy49AjXU", sceAgcDcbWriteData), HLE_AS("#0fWWK5uG9rQ", agc_0fWWK5uG9rQ),
    HLE(sceAgcDriverSetTFRing), HLE(sceAgcDriverSetHsOffchipParam), HLE(sceAgcDriverAddEqEvent),
    HLE(sceAgcDcbResetQueue), HLE(sceAgcDcbWaitUntilSafeForRendering), HLE(sceAgcDcbEventWrite),
    HLE(sceAgcDcbPushMarker), HLE(sceAgcDcbPopMarker), HLE_AS("#-KRzWekV120", agc_KRzWekV120), HLE_AS("#23LRUSvYu1M", agc_23LRUSvYu1M),
};
const size_t hle_agc_count = sizeof hle_agc_syms / sizeof *hle_agc_syms;
