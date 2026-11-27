/* Traducteur RDNA2 (gfx10.3) -> SPIR-V 1.0, vertex et pixel shaders, avec
 * branches scalaires (boucle + switch sur des blocs de base).
 * Écrit à partir de la documentation publique (ISA RDNA2 d'AMD, spécification
 * SPIR-V de Khronos). Aucune allocation : les sections SPIR-V vivent dans des
 * tampons statiques, puis sont concaténées dans o->spv dans l'ordre exigé par SPIR-V.
 *
 * Modèle : chaque registre (SGPR s0..s127 dont vcc/exec, VGPR v0..v255, scc) devient une
 * variable Private de type uint initialisée à 0, créée à la première
 * utilisation ; les opérations flottantes font des OpBitcast. Le pilote
 * Vulkan (SPIR-V -> NIR) promeut ces variables en registres. */
#include "gpu_shader.h"
#include <stdarg.h>
#include <string.h>

/* Opcodes SPIR-V utilisés */
enum {
    OpExtension = 10, OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14, OpEntryPoint = 15,
    OpExecutionMode = 16, OpCapability = 17, OpTypeVoid = 19, OpTypeInt = 21,
    OpTypeBool = 20, OpTypeFloat = 22, OpTypeVector = 23, OpTypeImage = 25,
    OpTypeSampledImage = 27, OpTypeArray = 28,
    OpTypeRuntimeArray = 29, OpTypeStruct = 30, OpArrayLength = 68,
    OpTypePointer = 32, OpTypeFunction = 33, OpConstant = 43, OpFunction = 54,
    OpFunctionParameter = 55, OpFunctionEnd = 56, OpFunctionCall = 57, OpVariable = 59, OpLoad = 61, OpStore = 62,
    OpAccessChain = 65, OpDecorate = 71, OpMemberDecorate = 72,
    OpCompositeConstruct = 80, OpCompositeExtract = 81, OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88,
    OpImage = 100, OpImageQuerySizeLod = 103,
    OpConvertFToU = 109, OpConvertFToS = 110,
    OpConvertSToF = 111, OpConvertUToF = 112, OpBitcast = 124, OpFNegate = 127,
    OpIAdd = 128, OpFAdd = 129, OpISub = 130, OpFSub = 131, OpIMul = 132,
    OpFMul = 133, OpFDiv = 136, OpSelect = 169, OpULessThan = 176, OpShiftRightLogical = 194,
    OpShiftRightArithmetic = 195,
    OpShiftLeftLogical = 196, OpBitwiseOr = 197, OpBitwiseXor = 198,
    OpBitwiseAnd = 199, OpNot = 200, OpBitFieldSExtract = 202, OpBitFieldUExtract = 203, OpBitReverse = 204, OpLabel = 248, OpReturn = 253, OpReturnValue = 254,
    OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168, OpIEqual = 170, OpINotEqual = 171,
    OpLoopMerge = 246, OpSelectionMerge = 247, OpBranch = 249, OpBranchConditional = 250,
    OpSwitch = 251, OpKill = 252, OpIsNan = 156,
    OpUGreaterThan = 172, OpSGreaterThan = 173, OpUGreaterThanEqual = 174, OpSGreaterThanEqual = 175,
    OpSLessThan = 177, OpULessThanEqual = 178, OpSLessThanEqual = 179,
    OpFOrdEqual = 180, OpFUnordEqual = 181, OpFOrdNotEqual = 182, OpFUnordNotEqual = 183,
    OpFOrdLessThan = 184, OpFUnordLessThan = 185, OpFOrdGreaterThan = 186, OpFUnordGreaterThan = 187,
    OpFOrdLessThanEqual = 188, OpFUnordLessThanEqual = 189, OpFOrdGreaterThanEqual = 190,
    OpFUnordGreaterThanEqual = 191,
};
enum { SC_UniformConstant = 0, SC_Input = 1, SC_Uniform = 2, SC_Output = 3, SC_Private = 6, SC_PushConstant = 9 };
enum { DEC_Block = 2, DEC_BufferBlock = 3, DEC_ArrayStride = 6, DEC_BuiltIn = 11, DEC_Flat = 14, DEC_ExplicitInterpAMD = 4999,
       DEC_NonWritable = 24, DEC_Location = 30, DEC_Binding = 33, DEC_DescriptorSet = 34, DEC_Offset = 35 };
/* GLSL.std.450 */
enum { G_RoundEven = 2, G_Ceil = 9, G_Trunc = 3, G_PackHalf2x16 = 58, G_UnpackHalf2x16 = 62, G_FAbs = 4, G_Floor = 8, G_Fract = 10, G_Sqrt = 31, G_Sin = 13, G_Cos = 14, G_Exp2 = 29, G_Log2 = 30, G_InvSqrt = 32, G_FClamp = 43, G_FMin = 37, G_FMax = 40, G_Fma = 50 };

#define NSGPR 128u
#define NK    512u
#define NBLK  1024u
#define NMIMG 256u

typedef struct { uint32_t *w; size_t n, cap; } sec;

typedef struct { size_t pc; uint8_t binding; const char *err; } mimg_site;

typedef struct {
    sec dec, glo, memfn, body;
    uint32_t id;
    int full, vs, img_q;
    const char *err;
    uint32_t t_void, t_fn, t_u32, t_i32, t_f32, t_v2, t_v4, t_iv2, t_iv3, p_pu, p_ov4, p_iv4, p_pcu, pcvar, glsl, fn, vidx;
    uint32_t t_bool, p_mu, memvar, mem_fn;   /* fenêtre mémoire (SSBO), paresseuse */
    uint32_t t_img[3], t_simg[3], p_uc_simg[3], imgvar[3], t_v3;  /* textures 2D/3D/Cube (binding 1/2/3), paresseux */
    uint32_t sgpr[NSGPR], vgpr[256], outv[64], inp[32];
    uint32_t ovr[2];                 /* sources SDWA déjà extraites (indices 512, 513) */
    uint8_t inp_flat[32];
    uint32_t expl_mask, amdx;       /* attributs lus par sommet (P10/P20) ; import SPV_AMD_shader_explicit_vertex_parameter */
    uint32_t kt[NK], kv[NK], kid[NK];
    unsigned nk;
    uint32_t sccvar, masked;        /* scc ; 1 si exec peut valoir 0 (put_v masqué) */
    unsigned ubase;                 /* premier SGPR des user data (0, ou 8 en NGG) */
    uint32_t iidx;                  /* NGG : variable InstanceIndex */
    uint32_t blkvar, itervar, cndm; /* bloc courant, garde-fou d'itérations, SGPR masque de cndmask */
    mimg_site mimg_sites[NMIMG];
    unsigned nmimg_sites;
} ctx;

static uint32_t nid(ctx *c) { return c->id++; }

static void ins(ctx *c, sec *s, unsigned op, unsigned n, ...)
{
    if (s->n + n + 1 > s->cap) { c->full = 1; return; }
    s->w[s->n++] = ((uint32_t)(n + 1) << 16) | op;
    va_list ap;
    va_start(ap, n);
    for (unsigned i = 0; i < n; i++) s->w[s->n++] = va_arg(ap, uint32_t);
    va_end(ap);
}

static size_t pack(uint32_t *w, const char *str)
{
    size_t l = strlen(str), n = l / 4 + 1;
    memset(w, 0, n * 4);
    memcpy(w, str, l);              /* hôte little-endian, comme SPIR-V */
    return n;
}

static uint32_t kconst(ctx *c, uint32_t type, uint32_t v)
{
    for (unsigned i = 0; i < c->nk; i++)
        if (c->kt[i] == type && c->kv[i] == v) return c->kid[i];
    uint32_t r = nid(c);
    ins(c, &c->glo, OpConstant, 3, type, r, v);
    if (c->nk < NK) { c->kt[c->nk] = type; c->kv[c->nk] = v; c->kid[c->nk++] = r; }
    return r;
}
#define KU(v) kconst(c, c->t_u32, (uint32_t)(v))

static uint32_t regvar(ctx *c, uint32_t *slot)
{
    if (!*slot) {
        uint32_t z = KU(0);
        *slot = nid(c);
        ins(c, &c->glo, OpVariable, 4, c->p_pu, *slot, (uint32_t)SC_Private, z);
    }
    return *slot;
}

static uint32_t un(ctx *c, unsigned op, uint32_t t, uint32_t a)
{ uint32_t r = nid(c); ins(c, &c->body, op, 3, t, r, a); return r; }
static uint32_t bin(ctx *c, unsigned op, uint32_t t, uint32_t a, uint32_t b)
{ uint32_t r = nid(c); ins(c, &c->body, op, 4, t, r, a, b); return r; }
static uint32_t ext1(ctx *c, unsigned g, uint32_t a)
{ uint32_t r = nid(c); ins(c, &c->body, OpExtInst, 5, c->t_f32, r, c->glsl, (uint32_t)g, a); return r; }
static uint32_t ext2(ctx *c, unsigned g, uint32_t a, uint32_t b)
{ uint32_t r = nid(c); ins(c, &c->body, OpExtInst, 6, c->t_f32, r, c->glsl, (uint32_t)g, a, b); return r; }
static uint32_t ext3(ctx *c, unsigned g, uint32_t a, uint32_t b, uint32_t d)
{ uint32_t r = nid(c); ins(c, &c->body, OpExtInst, 7, c->t_f32, r, c->glsl, (uint32_t)g, a, b, d); return r; }

static uint32_t ld(ctx *c, uint32_t var) { return un(c, OpLoad, c->t_u32, var); }
static uint32_t tof(ctx *c, uint32_t u) { return un(c, OpBitcast, c->t_f32, u); }
static uint32_t tou(ctx *c, uint32_t f) { return un(c, OpBitcast, c->t_u32, f); }

/* Opérande source (9 bits) -> id d'une valeur uint. 0 = non géré. */
static uint32_t src(ctx *c, unsigned s, uint32_t lit)
{
    if (s == 125) return KU(0);                 /* null */
    if (s < NSGPR) return ld(c, regvar(c, &c->sgpr[s]));
    if (s == 253) return ld(c, regvar(c, &c->sccvar));
    if (s >= 256 && s < 512) return ld(c, regvar(c, &c->vgpr[s - 256]));
    if (s == 512 || s == 513) return c->ovr[s - 512];
    if (s >= 128 && s <= 192) return KU(s - 128);
    if (s >= 193 && s <= 208) return KU(-(int32_t)(s - 192));
    switch (s) {
    case 240: return KU(0x3f000000);   /*  0.5 */
    case 241: return KU(0xbf000000);   /* -0.5 */
    case 242: return KU(0x3f800000);   /*  1.0 */
    case 243: return KU(0xbf800000);   /* -1.0 */
    case 244: return KU(0x40000000);   /*  2.0 */
    case 245: return KU(0xc0000000);   /* -2.0 */
    case 246: return KU(0x40800000);   /*  4.0 */
    case 247: return KU(0xc0800000);   /* -4.0 */
    case 248: return KU(0x3e22f983);   /* 1/(2*pi) */
    case 255: return KU(lit);
    }
    c->err = "opérande source non géré (vcc, m0, exec, scc...)";
    return 0;
}

/* Moitié haute d'une source scalaire 64 bits : registre suivant, ou extension
 * de signe d'une constante entière. Les constantes flottantes (doubles en
 * 64 bits) sont refusées. */
static uint32_t src_hi(ctx *c, unsigned s, uint32_t lit)
{
    if (s < NSGPR) {
        if (s + 1 >= NSGPR) { c->err = "source 64 bits hors limites"; return 0; }
        return src(c, s + 1, 0);
    }
    if ((s >= 128 && s <= 192) || s == 125) return KU(0);
    if (s >= 193 && s <= 208) return KU(~0u);
    if (s == 255) return KU((int32_t)lit < 0 ? ~0u : 0u);
    c->err = "source 64 bits non gérée";
    return 0;
}

/* Source flottante avec modificateurs VOP3 |x| puis -x. */
static uint32_t fsrc(ctx *c, unsigned s, uint32_t lit, int abs, int neg)
{
    uint32_t u = src(c, s, lit);
    if (!u) return 0;
    uint32_t f = tof(c, u);
    if (abs) f = ext1(c, G_FAbs, f);
    if (neg) f = un(c, OpFNegate, c->t_f32, f);
    return f;
}

static int put_s(ctx *c, unsigned d, uint32_t v)
{
    if (d == 124) return 0;                     /* m0 : ignoré (sert à l'interpolation LDS) */
    if (d == 125) return 0;                     /* null */
    if (d >= NSGPR) { c->err = "destination scalaire non gérée (vcc, m0, exec...)"; return -1; }
    if (d == 126) c->masked = 1;
    ins(c, &c->body, OpStore, 2, regvar(c, &c->sgpr[d]), v);
    return 0;
}
static uint32_t sel(ctx *c, uint32_t cond, uint32_t a, uint32_t b)
{ uint32_t r = nid(c); ins(c, &c->body, OpSelect, 5, c->t_u32, r, cond, a, b); return r; }
static uint32_t fsel(ctx *c, uint32_t cond, uint32_t a, uint32_t b)
{ uint32_t r = nid(c); ins(c, &c->body, OpSelect, 5, c->t_f32, r, cond, a, b); return r; }

/* Une invocation = une lane : si exec vaut 0, la lane est inactive et garde
 * l'ancienne valeur. */
static void put_v(ctx *c, unsigned d, uint32_t v)
{
    uint32_t var = regvar(c, &c->vgpr[d]);
    if (c->masked) {
        uint32_t on = bin(c, OpINotEqual, c->t_bool, ld(c, regvar(c, &c->sgpr[126])), KU(0));
        v = sel(c, on, v, ld(c, var));
    }
    ins(c, &c->body, OpStore, 2, var, v);
}

/* Bloc de push constants : membre 0 = user SGPR (16 x u32, offset 0 pour le
 * PS, 64 pour le VS), membre 1 = base de la fenêtre mémoire (u32, offset 128). */
static void pc_init(ctx *c)
{
    if (c->pcvar) return;
    uint32_t n16 = KU(16), arr = nid(c), st = nid(c), pst = nid(c);
    ins(c, &c->glo, OpTypeArray, 3, arr, c->t_u32, n16);
    ins(c, &c->glo, OpTypeStruct, 3, st, arr, c->t_u32);
    ins(c, &c->glo, OpTypePointer, 3, pst, (uint32_t)SC_PushConstant, st);
    c->p_pcu = nid(c);
    ins(c, &c->glo, OpTypePointer, 3, c->p_pcu, (uint32_t)SC_PushConstant, c->t_u32);
    c->pcvar = nid(c);
    ins(c, &c->glo, OpVariable, 3, pst, c->pcvar, (uint32_t)SC_PushConstant);
    ins(c, &c->dec, OpDecorate, 3, arr, (uint32_t)DEC_ArrayStride, 4u);
    ins(c, &c->dec, OpDecorate, 2, st, (uint32_t)DEC_Block);
    ins(c, &c->dec, OpMemberDecorate, 4, st, 0u, (uint32_t)DEC_Offset, c->vs ? GS_MAX_USER * 4u : 0u);
    ins(c, &c->dec, OpMemberDecorate, 4, st, 1u, (uint32_t)DEC_Offset, 2u * GS_MAX_USER * 4u);
}

static uint32_t mem_bin(ctx *c, unsigned op, uint32_t t, uint32_t a, uint32_t b)
{ uint32_t r = nid(c); ins(c, &c->memfn, op, 4, t, r, a, b); return r; }

static uint32_t mem_ld(ctx *c, uint32_t ptr)
{ uint32_t r = nid(c); ins(c, &c->memfn, OpLoad, 3, c->t_u32, r, ptr); return r; }

static uint32_t mem_sel(ctx *c, uint32_t cond, uint32_t a, uint32_t b)
{ uint32_t r = nid(c); ins(c, &c->memfn, OpSelect, 5, c->t_u32, r, cond, a, b); return r; }

/* Fenêtre de mémoire invitée : SSBO (set 0, binding 0) = tableau de u32
 * copié par l'hôte, dont l'adresse de départ (32 bits bas) est membase.
 * Émise une fois comme fonction SPIR-V auxiliaire pour éviter d'inliner
 * GS_MEM_AUX_SLOTS comparaisons à chaque lecture mémoire. */
static void mem_init(ctx *c)
{
    if (c->memvar) return;
    pc_init(c);
    uint32_t rt = nid(c), st = nid(c), pst = nid(c), t_mfn = nid(c);
    ins(c, &c->glo, OpTypeRuntimeArray, 2, rt, c->t_u32);
    ins(c, &c->glo, OpTypeStruct, 2, st, rt);
    ins(c, &c->glo, OpTypePointer, 3, pst, (uint32_t)SC_Uniform, st);
    c->p_mu = nid(c);
    ins(c, &c->glo, OpTypePointer, 3, c->p_mu, (uint32_t)SC_Uniform, c->t_u32);
    c->memvar = nid(c);
    ins(c, &c->glo, OpVariable, 3, pst, c->memvar, (uint32_t)SC_Uniform);
    ins(c, &c->glo, OpTypeFunction, 3, t_mfn, c->t_u32, c->t_u32);
    ins(c, &c->dec, OpDecorate, 3, rt, (uint32_t)DEC_ArrayStride, 4u);
    ins(c, &c->dec, OpDecorate, 2, st, (uint32_t)DEC_BufferBlock);
    ins(c, &c->dec, OpMemberDecorate, 3, st, 0u, (uint32_t)DEC_NonWritable);
    ins(c, &c->dec, OpMemberDecorate, 4, st, 0u, (uint32_t)DEC_Offset, 0u);
    ins(c, &c->dec, OpDecorate, 3, c->memvar, (uint32_t)DEC_DescriptorSet, 0u);
    ins(c, &c->dec, OpDecorate, 3, c->memvar, (uint32_t)DEC_Binding, 0u);

    uint32_t k0 = KU(0), k1 = KU(1), k2 = KU(2);
    uint32_t addr = nid(c), lbl = nid(c), p = nid(c), rawlen = nid(c);
    c->mem_fn = nid(c);
    ins(c, &c->memfn, OpFunction, 4, c->t_u32, c->mem_fn, 0u, t_mfn);
    ins(c, &c->memfn, OpFunctionParameter, 2, c->t_u32, addr);
    ins(c, &c->memfn, OpLabel, 1, lbl);
    ins(c, &c->memfn, OpAccessChain, 4, c->p_pcu, p, c->pcvar, k1);
    uint32_t membase = mem_ld(c, p);
    ins(c, &c->memfn, OpArrayLength, 4, c->t_u32, rawlen, c->memvar, 0u);
    uint32_t memlen = mem_bin(c, OpISub, c->t_u32, rawlen, KU(GS_MEM_AUX_TOTAL / 4u));
    uint32_t idx = mem_bin(c, OpShiftRightLogical, c->t_u32, mem_bin(c, OpISub, c->t_u32, addr, membase), k2);
    uint32_t ok = mem_bin(c, OpULessThan, c->t_bool, idx, memlen);
    uint32_t i2 = mem_sel(c, ok, idx, k0);
    for (unsigned s = 0; s < GS_MEM_AUX_SLOTS; s++) {
        uint32_t p0 = nid(c), p1 = nid(c), p2 = nid(c);
        uint32_t hb = mem_bin(c, OpIAdd, c->t_u32, memlen, KU(4u * s));
        ins(c, &c->memfn, OpAccessChain, 5, c->p_mu, p0, c->memvar, k0, hb);
        uint32_t ab = mem_ld(c, p0);
        ins(c, &c->memfn, OpAccessChain, 5, c->p_mu, p1, c->memvar, k0, mem_bin(c, OpIAdd, c->t_u32, hb, k1));
        uint32_t as = mem_ld(c, p1);
        ins(c, &c->memfn, OpAccessChain, 5, c->p_mu, p2, c->memvar, k0, mem_bin(c, OpIAdd, c->t_u32, hb, k2));
        uint32_t ao = mem_ld(c, p2);
        uint32_t off = mem_bin(c, OpISub, c->t_u32, addr, ab);
        uint32_t hit = mem_bin(c, OpULessThan, c->t_bool, off, as);
        uint32_t aidx = mem_bin(c, OpIAdd, c->t_u32, ao, mem_bin(c, OpShiftRightLogical, c->t_u32, off, k2));
        i2 = mem_sel(c, hit, aidx, i2);
        ok = mem_bin(c, OpLogicalOr, c->t_bool, ok, hit);
    }
    uint32_t dp = nid(c);
    ins(c, &c->memfn, OpAccessChain, 5, c->p_mu, dp, c->memvar, k0, i2);
    uint32_t res = mem_sel(c, ok, mem_ld(c, dp), k0);
    ins(c, &c->memfn, OpReturnValue, 1, res);
    ins(c, &c->memfn, OpFunctionEnd, 0);
}

/* Lecture d'un dword à l'adresse invitée addr (32 bits bas) ; 0 hors fenêtre. */
static uint32_t mem_load(ctx *c, uint32_t addr)
{
    mem_init(c);
    uint32_t r = nid(c);
    ins(c, &c->body, OpFunctionCall, 4, c->t_u32, r, c->mem_fn, addr);
    return r;
}

/* Tableau de textures 2D (ik=0, binding 1), 3D (ik=1, binding 2) ou Cube (ik=2, binding 3), paresseux. */
static void img_init(ctx *c, int ik)
{
    if (ik && !c->t_v3) {
        c->t_v3 = nid(c);
        ins(c, &c->glo, OpTypeVector, 3, c->t_v3, c->t_f32, 3u);
    }
    if (c->imgvar[ik]) return;
    uint32_t t_img = nid(c), t_arr = nid(c), p_arr = nid(c);
    c->t_img[ik] = t_img;
    c->t_simg[ik] = nid(c);
    c->p_uc_simg[ik] = nid(c);
    c->imgvar[ik] = nid(c);
    ins(c, &c->glo, OpTypeImage, 8, t_img, c->t_f32, (uint32_t)(ik + 1) /* 1=2D, 2=3D, 3=Cube */, 0u, 0u, 0u, 1u, 0u);
    ins(c, &c->glo, OpTypeSampledImage, 2, c->t_simg[ik], t_img);
    ins(c, &c->glo, OpTypeArray, 3, t_arr, c->t_simg[ik], KU(GS_MAX_IMG));
    ins(c, &c->glo, OpTypePointer, 3, p_arr, (uint32_t)SC_UniformConstant, t_arr);
    ins(c, &c->glo, OpTypePointer, 3, c->p_uc_simg[ik], (uint32_t)SC_UniformConstant, c->t_simg[ik]);
    ins(c, &c->glo, OpVariable, 3, p_arr, c->imgvar[ik], (uint32_t)SC_UniformConstant);
    ins(c, &c->dec, OpDecorate, 3, c->imgvar[ik], (uint32_t)DEC_DescriptorSet, 0u);
    ins(c, &c->dec, OpDecorate, 3, c->imgvar[ik], (uint32_t)DEC_Binding, (uint32_t)(ik + 1));
}

/* ALU vectorielle commune VOP1/VOP2/VOP3.
 * kind 1 = op VOP1, 2 = op VOP2, 3 = op VOP3 natif. s[] = sources 9 bits. */
static int valu(ctx *c, unsigned kind, unsigned op, unsigned vd, const unsigned *s,
                uint32_t lit, unsigned abs, unsigned neg, unsigned clamp, unsigned omod)
{
#define F(i) fsrc(c, s[i], lit, (abs >> (i)) & 1, (neg >> (i)) & 1)
#define U(i) src(c, s[i], lit)
#define NOMOD() do { if (abs | neg) { c->err = "modificateurs abs/neg sur une op entière"; return -1; } } while (0)
    uint32_t r = 0, fr = 0, a, b, d;
    if (kind == 1) {
        switch (op) {
        case 0x00: return 0;                                             /* v_nop */
        case 0x01: if (s[0] != 512) NOMOD();                             /* v_mov_b32 (SDWA entier ignore abs/neg) */
                   if (clamp || omod) { c->err = "clamp/omod sur v_mov_b32"; return -1; }
                   r = U(0); break;                                      /* v_mov_b32 */
        case 0x05: NOMOD(); if (!(a = U(0))) return -1;                  /* v_cvt_f32_i32 */
                   fr = un(c, OpConvertSToF, c->t_f32, a); break;
        case 0x06: NOMOD(); if (!(a = U(0))) return -1;                  /* v_cvt_f32_u32 */
                   fr = un(c, OpConvertUToF, c->t_f32, a); break;
        case 0x07: if (!(a = F(0))) return -1;                           /* v_cvt_u32_f32 */
                   r = un(c, OpConvertFToU, c->t_u32, a); break;
        case 0x08: if (!(a = F(0))) return -1;                           /* v_cvt_i32_f32 */
                   r = un(c, OpConvertFToS, c->t_u32, a); break;
        case 0x20: if (!(a = F(0))) return -1; fr = ext1(c, G_Fract, a); break;
        case 0x21: if (!(a = F(0))) return -1; fr = ext1(c, G_Trunc, a); break;
        case 0x22: if (!(a = F(0))) return -1; fr = ext1(c, G_Ceil, a); break;
        case 0x23: if (!(a = F(0))) return -1; fr = ext1(c, G_RoundEven, a); break; /* v_rndne_f32 */
        case 0x24: if (!(a = F(0))) return -1; fr = ext1(c, G_Floor, a); break;
        case 0x25: if (!(a = F(0))) return -1; fr = ext1(c, G_Exp2, a); break;
        case 0x27: if (!(a = F(0))) return -1; fr = ext1(c, G_Log2, a); break;
        case 0x2A: if (!(a = F(0))) return -1;                           /* v_rcp_f32 */
                   fr = bin(c, OpFDiv, c->t_f32, kconst(c, c->t_f32, 0x3f800000), a); break;
        case 0x2E: if (!(a = F(0))) return -1; fr = ext1(c, G_InvSqrt, a); break; /* v_rsq_f32 */
        case 0x33: if (!(a = F(0))) return -1; fr = ext1(c, G_Sqrt, a); break;
        case 0x35: if (!(a = F(0))) return -1;                           /* v_sin_f32 (révolutions -> rad) */
                   fr = ext1(c, G_Sin, bin(c, OpFMul, c->t_f32, a, kconst(c, c->t_f32, 0x40C90FDBu))); break;
        case 0x36: if (!(a = F(0))) return -1;                           /* v_cos_f32 (révolutions -> rad) */
                   fr = ext1(c, G_Cos, bin(c, OpFMul, c->t_f32, a, kconst(c, c->t_f32, 0x40C90FDBu))); break;
        case 0x37: NOMOD(); if (!(a = U(0))) return -1; r = un(c, OpNot, c->t_u32, a); break;
        case 0x38: NOMOD(); if (!(a = U(0))) return -1; r = un(c, OpBitReverse, c->t_u32, a); break;
        default: c->err = "opcode VOP1 non géré"; return -1;
        }
    } else if (kind == 2) {
        unsigned fop = 0, iop = 0, g = 0, swap = 0, shift = 0;
        switch (op) {
        case 0x03: fop = OpFAdd; break;
        case 0x04: fop = OpFSub; break;
        case 0x05: fop = OpFSub; swap = 1; break;                        /* v_subrev_f32 */
        case 0x08: fop = OpFMul; break;
        case 0x07:                                                       /* v_mul_legacy_f32 : 0 * x = 0 (même inf/NaN) */
            if (!(a = F(0)) || !(b = F(1))) return -1;
            fr = sel(c, bin(c, OpLogicalOr, c->t_bool, bin(c, OpFOrdEqual, c->t_bool, a, kconst(c, c->t_f32, 0)),
                                                       bin(c, OpFOrdEqual, c->t_bool, b, kconst(c, c->t_f32, 0))),
                     KU(0), tou(c, bin(c, OpFMul, c->t_f32, a, b)));
            fr = tof(c, fr);
            goto done;
        case 0x0B:                                                       /* v_mul_u32_u24 */
            NOMOD();
            if (!(a = U(0)) || !(b = U(1))) return -1;
            r = bin(c, OpIMul, c->t_u32, bin(c, OpBitwiseAnd, c->t_u32, a, KU(0xFFFFFFu)),
                    bin(c, OpBitwiseAnd, c->t_u32, b, KU(0xFFFFFFu)));
            goto done;
        case 0x0F: g = G_FMin; break;
        case 0x10: g = G_FMax; break;
        case 0x16: iop = OpShiftRightLogical; swap = 1; shift = 1; break; /* v_lshrrev_b32 */
        case 0x18: iop = OpShiftRightArithmetic; swap = 1; shift = 1; break; /* v_ashrrev_i32 */
        case 0x1A: iop = OpShiftLeftLogical;  swap = 1; shift = 1; break; /* v_lshlrev_b32 */
        case 0x1B: iop = OpBitwiseAnd; break;
        case 0x1C: iop = OpBitwiseOr; break;
        case 0x1D: iop = OpBitwiseXor; break;
        case 0x25: iop = OpIAdd; break;                                  /* v_add_nc_u32 */
        case 0x26: iop = OpISub; break;                                  /* v_sub_nc_u32 */
        case 0x1F: case 0x2B:                                            /* v_mac_f32 / v_fmac_f32 */
            if (!(a = F(0)) || !(b = F(1))) return -1;
            d = tof(c, ld(c, regvar(c, &c->vgpr[vd])));
            fr = ext3(c, G_Fma, a, b, d);
            goto done;
        case 0x20: case 0x2C:                                            /* v_madmk_f32 / v_fmamk_f32 */
            if (!(a = F(0)) || !(b = F(1))) return -1;
            fr = ext3(c, G_Fma, a, kconst(c, c->t_f32, lit), b);
            goto done;
        case 0x21: case 0x2D:                                            /* v_madak_f32 / v_fmaak_f32 */
            if (!(a = F(0)) || !(b = F(1))) return -1;
            fr = ext3(c, G_Fma, a, b, kconst(c, c->t_f32, lit));
            goto done;
        case 0x2F: {                                                     /* v_cvt_pkrtz_f16_f32 */
            if (!(a = F(0)) || !(b = F(1))) return -1;
            uint32_t v2 = nid(c);
            ins(c, &c->body, OpCompositeConstruct, 4, c->t_v2, v2, a, b);
            r = nid(c);
            ins(c, &c->body, OpExtInst, 5, c->t_u32, r, c->glsl, (uint32_t)G_PackHalf2x16, v2);
            goto done;
        }
        case 0x01: if (!(a = U(0)) || !(b = U(1))) return -1;            /* v_cndmask_b32 */
            /* abs/neg = modificateurs flottants appliqués aux sources : bit de signe. */
            if (abs & 1) a = bin(c, OpBitwiseAnd, c->t_u32, a, KU(0x7FFFFFFFu));
            if (neg & 1) a = bin(c, OpBitwiseXor, c->t_u32, a, KU(0x80000000u));
            if (abs & 2) b = bin(c, OpBitwiseAnd, c->t_u32, b, KU(0x7FFFFFFFu));
            if (neg & 2) b = bin(c, OpBitwiseXor, c->t_u32, b, KU(0x80000000u));
            r = sel(c, bin(c, OpINotEqual, c->t_bool, ld(c, regvar(c, &c->sgpr[c->cndm])), KU(0)), b, a);
            goto done;
        default: c->err = "opcode VOP2 non géré"; return -1;
        }
        if (iop) {
            NOMOD();
            if (!(a = U(0)) || !(b = U(1))) return -1;
            if (shift) a = bin(c, OpBitwiseAnd, c->t_u32, a, KU(31));
            r = swap ? bin(c, iop, c->t_u32, b, a) : bin(c, iop, c->t_u32, a, b);
        } else {
            if (!(a = F(0)) || !(b = F(1))) return -1;
            if (g) fr = ext2(c, g, a, b);
            else   fr = swap ? bin(c, fop, c->t_f32, b, a) : bin(c, fop, c->t_f32, a, b);
        }
    } else {
        switch (op) {
        case 0x141: case 0x14B:                                          /* v_mad_f32 / v_fma_f32 */
            if (!(a = F(0)) || !(b = F(1)) || !(d = F(2))) return -1;
            fr = ext3(c, G_Fma, a, b, d);
            break;
        case 0x151: case 0x154:                                          /* v_min3_f32, v_max3_f32 */
            if (!(a = F(0)) || !(b = F(1)) || !(d = F(2))) return -1;
            { unsigned g3 = op == 0x151 ? G_FMin : G_FMax;
              fr = ext2(c, g3, ext2(c, g3, a, b), d); }
            break;
        case 0x157:                                                      /* v_med3_f32 = max(min(a,b), min(max(a,b),c)) */
            if (!(a = F(0)) || !(b = F(1)) || !(d = F(2))) return -1;
            fr = ext2(c, G_FMax, ext2(c, G_FMin, a, b), ext2(c, G_FMin, ext2(c, G_FMax, a, b), d));
            break;
        case 0x148: case 0x149: {                                        /* v_bfe_u32 / v_bfe_i32 */
            NOMOD();
            if (!(a = U(0)) || !(b = U(1)) || !(d = U(2))) return -1;
            uint32_t off = bin(c, OpBitwiseAnd, c->t_u32, b, KU(31));
            uint32_t w   = bin(c, OpBitwiseAnd, c->t_u32, d, KU(31));
            /* SPIR-V exige off + w <= 32 : w est borné à 32 - off (le matériel
             * ne lit de toute façon pas au-delà du bit 31). w = 0 -> 0. */
            uint32_t room = bin(c, OpISub, c->t_u32, KU(32), off);
            w = sel(c, bin(c, OpULessThan, c->t_bool, w, room), w, room);
            uint32_t e = nid(c);
            ins(c, &c->body, op == 0x148 ? OpBitFieldUExtract : OpBitFieldSExtract, 5, c->t_u32, e, a, off, w);
            r = sel(c, bin(c, OpIEqual, c->t_bool, w, KU(0)), KU(0), e);
            break;
        }
        case 0x14A:                                                      /* v_bfi_b32 */
            NOMOD();
            if (!(a = U(0)) || !(b = U(1)) || !(d = U(2))) return -1;
            r = bin(c, OpBitwiseOr, c->t_u32, bin(c, OpBitwiseAnd, c->t_u32, a, b),
                    bin(c, OpBitwiseAnd, c->t_u32, un(c, OpNot, c->t_u32, a), d));
            break;
        case 0x144: case 0x145: case 0x146: case 0x147: {                /* v_cube{id,sc,tc,ma}_f32 */
            if (!(a = F(0)) || !(b = F(1)) || !(d = F(2))) return -1;
            uint32_t ax = ext1(c, G_FAbs, a), ay = ext1(c, G_FAbs, b), az = ext1(c, G_FAbs, d);
            uint32_t zmax = bin(c, OpLogicalAnd, c->t_bool,
                                bin(c, OpFOrdGreaterThanEqual, c->t_bool, az, ax),
                                bin(c, OpFOrdGreaterThanEqual, c->t_bool, az, ay));
            uint32_t ymax = bin(c, OpFOrdGreaterThanEqual, c->t_bool, ay, ax);
            if (op == 0x147) {
                fr = bin(c, OpFMul, c->t_f32, kconst(c, c->t_f32, 0x40000000u), ext2(c, G_FMax, ax, ext2(c, G_FMax, ay, az)));
            } else {
                uint32_t zero = kconst(c, c->t_f32, 0);
                uint32_t nx = bin(c, OpFOrdLessThan, c->t_bool, a, zero);
                uint32_t ny = bin(c, OpFOrdLessThan, c->t_bool, b, zero);
                uint32_t nz = bin(c, OpFOrdLessThan, c->t_bool, d, zero);
                uint32_t vz, vy, vx;
                if (op == 0x144) {
                    vz = fsel(c, nz, kconst(c, c->t_f32, 0x40a00000u), kconst(c, c->t_f32, 0x40800000u));
                    vy = fsel(c, ny, kconst(c, c->t_f32, 0x40400000u), kconst(c, c->t_f32, 0x40000000u));
                    vx = fsel(c, nx, kconst(c, c->t_f32, 0x3f800000u), zero);
                } else if (op == 0x145) {
                    vz = fsel(c, nz, un(c, OpFNegate, c->t_f32, a), a);
                    vy = a;
                    vx = fsel(c, nx, d, un(c, OpFNegate, c->t_f32, d));
                } else {
                    vz = un(c, OpFNegate, c->t_f32, b);
                    vy = fsel(c, ny, un(c, OpFNegate, c->t_f32, d), d);
                    vx = vz;
                }
                fr = fsel(c, zmax, vz, fsel(c, ymax, vy, vx));
            }
            break;
        }
        case 0x169:                                                      /* v_mul_lo_u32 */
            NOMOD();
            if (!(a = U(0)) || !(b = U(1))) return -1;
            r = bin(c, OpIMul, c->t_u32, a, b);
            break;
        case 0x346:                                                      /* v_lshl_add_u32 */
            NOMOD();
            if (!(a = U(0)) || !(b = U(1)) || !(d = U(2))) return -1;
            r = bin(c, OpIAdd, c->t_u32, bin(c, OpShiftLeftLogical, c->t_u32, a, bin(c, OpBitwiseAnd, c->t_u32, b, KU(31))), d);
            break;
        case 0x360:                                                      /* v_readlane_b32 (mono-voie : lane 0 -> SGPR) */
            NOMOD();
            if (!(a = U(0))) return -1;
            return put_s(c, vd, a);
        case 0x361:                                                      /* v_writelane_b32 (mono-voie : lane 0) */
            NOMOD();
            if (!(a = U(0)) || !(b = U(1))) return -1;
            r = sel(c, bin(c, OpIEqual, c->t_bool, bin(c, OpBitwiseAnd, c->t_u32, b, KU(63)), KU(0)),
                    a, ld(c, regvar(c, &c->vgpr[vd])));
            break;
        default: c->err = "opcode VOP3 non géré"; return -1;
        }
    }
done:
    if (fr) {
        if (omod) {
            static const uint32_t om[4] = { 0, 0x40000000u, 0x40800000u, 0x3f000000u };
            fr = bin(c, OpFMul, c->t_f32, fr, kconst(c, c->t_f32, om[omod]));
        }
        if (clamp)
            fr = ext3(c, G_FClamp, fr, kconst(c, c->t_f32, 0), kconst(c, c->t_f32, 0x3f800000u));
        r = tou(c, fr);
    } else if (clamp || omod) {
        c->err = "clamp/omod sur une op non flottante"; return -1;
    }
    if (!r) return -1;
    put_v(c, vd, r);
    return 0;
#undef F
#undef U
#undef NOMOD
}

/* Comparaison -> masque de lane (~0 ou 0). t : 0 f32, 1 i32, 2 u32 ;
 * op : codes ISA F LT EQ LE GT LG GE O U NGE NLG NGT NLE NEQ NLT T (entiers : F..GE, T = 7). */
static uint32_t cmpmask(ctx *c, unsigned t, unsigned op, uint32_t a, uint32_t b)
{
    static const uint16_t fo[16] = { 0, OpFOrdLessThan, OpFOrdEqual, OpFOrdLessThanEqual,
        OpFOrdGreaterThan, OpFOrdNotEqual, OpFOrdGreaterThanEqual, 0, 0,
        OpFUnordLessThan, OpFUnordEqual, OpFUnordLessThanEqual, OpFUnordGreaterThan,
        OpFUnordNotEqual, OpFUnordGreaterThanEqual, 0 };
    static const uint16_t io[2][8] = {
        { 0, OpSLessThan, OpIEqual, OpSLessThanEqual, OpSGreaterThan, OpINotEqual, OpSGreaterThanEqual, 0 },
        { 0, OpULessThan, OpIEqual, OpULessThanEqual, OpUGreaterThan, OpINotEqual, OpUGreaterThanEqual, 0 } };
    if (op == 0) return KU(0);
    if (op == (t ? 7u : 15u)) return KU(~0u);
    uint32_t r;
    if (!t && (op == 7 || op == 8)) {                                    /* ordonné / non ordonné */
        r = bin(c, OpLogicalOr, c->t_bool, un(c, OpIsNan, c->t_bool, a), un(c, OpIsNan, c->t_bool, b));
        if (op == 7) r = un(c, OpLogicalNot, c->t_bool, r);
    } else
        r = bin(c, t ? io[t - 1][op] : fo[op], c->t_bool, a, b);
    return sel(c, r, KU(~0u), KU(0));
}

/* v_cmp* (f32, i32, u32) : masque & exec -> sdst ; v_cmpx* : -> exec seul (gfx10). */
static int vopc(ctx *c, unsigned op, unsigned sdst, const unsigned *s, uint32_t lit,
                unsigned abs, unsigned neg)
{
    unsigned t;
    if (op < 0x20) t = 0;
    else if ((op & 0xE8) == 0x80) t = 1;
    else if ((op & 0xE8) == 0xC0) t = 2;
    else { c->err = "opcode VOPC non géré (seuls f32, i32, u32)"; return -1; }
    uint32_t a, b;
    if (!t) {
        a = fsrc(c, s[0], lit, abs & 1, neg & 1);
        b = a ? fsrc(c, s[1], lit, (abs >> 1) & 1, (neg >> 1) & 1) : 0;
    } else {
        if (abs | neg) { c->err = "modificateurs abs/neg sur une comparaison entière"; return -1; }
        a = src(c, s[0], lit);
        b = a ? src(c, s[1], lit) : 0;
    }
    if (!b) return -1;
    uint32_t m = bin(c, OpBitwiseAnd, c->t_u32, cmpmask(c, t, t ? op & 7 : op & 15, a, b),
                     ld(c, regvar(c, &c->sgpr[126])));
    if (op & 0x10) return put_s(c, 126, m);
    return put_s(c, sdst, m);
}

/* exp : mrt0..7 (PS), pos0 et param0..31 (VS), null. */
static int do_exp(ctx *c, uint32_t w0, uint32_t w1, gs_out *o)
{
    unsigned en = w0 & 0xF, tgt = (w0 >> 4) & 0x3F, compr = (w0 >> 10) & 1;
    if (tgt == 9 || (!c->vs && tgt == 8)) return 0;                      /* null, ou mrtz (profondeur PS ignorée) */
    if (c->vs == 2 && tgt == 20) return 0;  /* NGG : exp prim ignoré, l'assemblage des primitives est fait par Vulkan */
    if (c->vs ? !(tgt == 12 || tgt >= 32) : tgt > 7) {
        c->err = c->vs ? "cible exp non gérée dans un VS (seules pos0, param0..31, null)"
                       : "cible exp non gérée dans un PS (seules mrt0..7, null)";
        return -1;
    }
    if (!c->outv[tgt]) {
        c->outv[tgt] = nid(c);
        ins(c, &c->glo, OpVariable, 3, c->p_ov4, c->outv[tgt], (uint32_t)SC_Output);
        if (tgt == 12) ins(c, &c->dec, OpDecorate, 3, c->outv[tgt], (uint32_t)DEC_BuiltIn, 0u); /* Position */
        else ins(c, &c->dec, OpDecorate, 3, c->outv[tgt], (uint32_t)DEC_Location, tgt >= 32 ? tgt - 32 : tgt);
    }
    uint32_t comp[4];
    if (compr) {
        for (unsigned h = 0; h < 2; h++) {
            uint32_t pk = ld(c, regvar(c, &c->vgpr[(w1 >> (8 * h)) & 0xFF])), v2 = nid(c);
            ins(c, &c->body, OpExtInst, 5, c->t_v2, v2, c->glsl, (uint32_t)G_UnpackHalf2x16, pk);
            for (unsigned j = 0; j < 2; j++) {
                comp[2 * h + j] = nid(c);
                ins(c, &c->body, OpCompositeExtract, 4, c->t_f32, comp[2 * h + j], v2, j);
            }
            if (!((en >> (2 * h)) & 3)) comp[2 * h] = comp[2 * h + 1] = kconst(c, c->t_f32, 0);
        }
    } else
    for (unsigned i = 0; i < 4; i++)
        comp[i] = (en >> i) & 1 ? tof(c, ld(c, regvar(c, &c->vgpr[(w1 >> (8 * i)) & 0xFF])))
                                : kconst(c, c->t_f32, 0);   /* composante désactivée -> 0.0 */
    uint32_t v = nid(c);
    ins(c, &c->body, OpCompositeConstruct, 6, c->t_v4, v, comp[0], comp[1], comp[2], comp[3]);
    ins(c, &c->body, OpStore, 2, c->outv[tgt], v);
    if (tgt < 8) o->mrt_mask |= 1u << tgt;
    else if (tgt >= 32) o->param_mask |= 1u << (tgt - 32);
    return 0;
}

/* VINTRP p1/p2 : l'interpolation matérielle est confiée à Vulkan (attribut
 * d'entrée Location attr, interpolation perspective par défaut) ; p1 et p2
 * écrivent tous deux la valeur finale, ce qui donne le bon résultat pour la
 * séquence habituelle p1 puis p2 sur le même registre. */
static int do_interp(ctx *c, uint32_t w, gs_out *o)
{
    unsigned vd = (w >> 18) & 0xFF, op = (w >> 16) & 3, attr = (w >> 10) & 0x3F, chan = (w >> 8) & 3;
    if (c->vs) { c->err = "interpolation dans un VS"; return -1; }
    if (op == 3) { c->err = "VINTRP op 3 invalide"; return -1; }
    if (attr >= 32) { c->err = "attribut d'interpolation >= 32"; return -1; }
    /* v_interp_mov (op 2) : vsrc 0 = P10, 1 = P20, 2 = P0.  Pour un attribut
     * flat, le matériel AMD range les valeurs brutes des sommets 0/1/2 dans
     * P0/P10/P20.  Si le shader lit P10 ou P20 (repéré en pré-passe), l'attribut
     * est déclaré ExplicitInterpAMD et lu par InterpolateAtVertexAMD(sommet),
     * que RADV compile justement en v_interp_mov P0/P10/P20.  Sinon P0 seul
     * = sommet provoquant = attribut Flat. */
    unsigned vsrc = w & 0xFF;
    if (op == 2 && vsrc > 2) { c->err = "v_interp_mov : vsrc invalide"; return -1; }
    unsigned flat = op == 2, expl = (c->expl_mask >> attr) & 1;
    if (c->inp[attr] && c->inp_flat[attr] != flat) { c->err = "attribut à la fois flat et interpolé"; return -1; }
    if (!c->p_iv4) { c->p_iv4 = nid(c); ins(c, &c->glo, OpTypePointer, 3, c->p_iv4, (uint32_t)SC_Input, c->t_v4); }
    if (!c->inp[attr]) {
        c->inp[attr] = nid(c);
        ins(c, &c->glo, OpVariable, 3, c->p_iv4, c->inp[attr], (uint32_t)SC_Input);
        ins(c, &c->dec, OpDecorate, 3, c->inp[attr], (uint32_t)DEC_Location, attr);
        if (flat) ins(c, &c->dec, OpDecorate, 2, c->inp[attr], (uint32_t)(expl ? DEC_ExplicitInterpAMD : DEC_Flat));
        c->inp_flat[attr] = (uint8_t)flat;
    }
    uint32_t v, f = nid(c);
    if (flat && expl) {
        if (!c->amdx) c->amdx = nid(c);
        static const uint32_t vtx[3] = { 1, 2, 0 };   /* P10, P20, P0 */
        v = nid(c);
        ins(c, &c->body, OpExtInst, 6, c->t_v4, v, c->amdx, 1u /* InterpolateAtVertexAMD */, c->inp[attr], KU(vtx[vsrc]));
    } else {
        v = un(c, OpLoad, c->t_v4, c->inp[attr]);
    }
    ins(c, &c->body, OpCompositeExtract, 4, c->t_f32, f, v, chan);
    put_v(c, vd, tou(c, f));
    o->in_mask |= 1u << attr;
    if (expl) o->explicit_vtx = 1;
    return 0;
}

/* Extrait le champ SDWA sel (0..3 octet, 4..5 mot, 6 dword) de v. */
static uint32_t sdwa_get(ctx *c, uint32_t v, unsigned sel, unsigned sext)
{
    if (sel >= 6) return v;
    unsigned sh = sel < 4 ? 8 * sel : 16 * (sel - 4), wd = sel < 4 ? 8 : 16;
    if (!sext) {
        if (sh) v = bin(c, OpShiftRightLogical, c->t_u32, v, KU(sh));
        return bin(c, OpBitwiseAnd, c->t_u32, v, KU((1u << wd) - 1));
    }
    if (32 - sh - wd) v = bin(c, OpShiftLeftLogical, c->t_u32, v, KU(32 - sh - wd));
    return bin(c, OpShiftRightArithmetic, c->t_u32, v, KU(32 - wd));
}

/* Prépare les sources SDWA (src0 == 0xF9) ; renvoie -1 si non géré. */
static int sdwa_pre(ctx *c, uint32_t w1, unsigned *s, unsigned n, unsigned vd,
                    int is_vopc, unsigned *abs, unsigned *neg, uint32_t *old)
{
    unsigned s0 = (w1 & 0xFF) + (((w1 >> 23) & 1) ? 0 : 256);
    uint32_t a = src(c, s0, 0);
    if (!a) return -1;
    c->ovr[0] = sdwa_get(c, a, (w1 >> 16) & 7, (w1 >> 19) & 1);
    s[0] = 512;
    *abs = (w1 >> 21) & 1; *neg = (w1 >> 20) & 1;
    if (n > 1) {
        unsigned s1 = ((w1 >> 31) & 1) ? s[1] - 256 : s[1];
        uint32_t b = src(c, s1, 0);
        if (!b) return -1;
        c->ovr[1] = sdwa_get(c, b, (w1 >> 24) & 7, (w1 >> 27) & 1);
        s[1] = 513;
        *abs |= ((w1 >> 29) & 1) << 1; *neg |= ((w1 >> 28) & 1) << 1;
    }
    *old = !is_vopc && ((w1 >> 8) & 7) < 6 && ((w1 >> 11) & 3) == 2 ? ld(c, regvar(c, &c->vgpr[vd])) : 0;
    return 0;
}

/* Replace le résultat dans le champ dst_sel (pad / sext / preserve). */
static int sdwa_post(ctx *c, uint32_t w1, unsigned vd, uint32_t old)
{
    unsigned sel = (w1 >> 8) & 7, un_ = (w1 >> 11) & 3;
    if (sel >= 6) return 0;
    if (un_ == 3) { c->err = "SDWA dst_unused invalide"; return -1; }
    unsigned sh = sel < 4 ? 8 * sel : 16 * (sel - 4), wd = sel < 4 ? 8 : 16;
    uint32_t m = ((1u << wd) - 1) << sh;
    uint32_t r = ld(c, regvar(c, &c->vgpr[vd]));
    if (sh) r = bin(c, OpShiftLeftLogical, c->t_u32, r, KU(sh));
    r = bin(c, OpBitwiseAnd, c->t_u32, r, KU(m));
    if (un_ == 1) {                                   /* extension de signe vers le haut */
        if (32 - sh - wd) r = bin(c, OpShiftLeftLogical, c->t_u32, r, KU(32 - sh - wd));
        r = bin(c, OpShiftRightArithmetic, c->t_u32, r, KU(32 - sh - wd));
        if (sh) r = bin(c, OpBitwiseAnd, c->t_u32, r, KU(~((1u << sh) - 1)));
    } else if (un_ == 2)
        r = bin(c, OpBitwiseOr, c->t_u32, r, bin(c, OpBitwiseAnd, c->t_u32, old, KU(~m)));
    put_v(c, vd, r);
    return 0;
}

static int dpp_pre(ctx *c, uint32_t w1, unsigned *s, unsigned *abs, unsigned *neg)
{
    unsigned ctrl = (w1 >> 8) & 0x1FF, rm = w1 >> 28, bm = (w1 >> 24) & 0xF;
    if (ctrl >= 0x100 || rm != 0xF || bm != 0xF) {
        c->err = "DPP non géré (seul quad_perm avec masques 0xF)"; return -1;
    }
    s[0] = 256 + (w1 & 0xFF);
    *neg = ((w1 >> 20) & 1) | (((w1 >> 22) & 1) << 1);
    *abs = ((w1 >> 21) & 1) | (((w1 >> 23) & 1) << 1);
    return 0;
}

static size_t ilen(const uint32_t *code, size_t ndw, size_t pc, ctx *c)
{
    uint32_t w = code[pc];
    size_t len = 1;
    if ((w >> 23) == 0x17F) len = 1;                                     /* SOPP */
    else if ((w >> 23) == 0x17D) len = 1 + ((w & 0xFF) == 255);          /* SOP1 */
    else if ((w >> 23) == 0x17E)                                         /* SOPC */
        len = 1 + ((w & 0xFF) == 255 || ((w >> 8) & 0xFF) == 255);
    else if ((w >> 28) == 0xB) len = 1;                                  /* SOPK */
    else if ((w >> 30) == 2)                                             /* SOP2 */
        len = 1 + ((w & 0xFF) == 255 || ((w >> 8) & 0xFF) == 255);
    else if ((w >> 25) == 0x3F || (w >> 25) == 0x3E) {                   /* VOP1 / VOPC */
        unsigned s0 = w & 0x1FF;
        len = (s0 == 249 || s0 == 250 || s0 == 255) ? 2 : 1;
    } else if ((w >> 31) == 0) {                                         /* VOP2 */
        unsigned op = (w >> 25) & 0x3F, s0 = w & 0x1FF;
        len = (op == 0x20 || op == 0x21 || op == 0x2C || op == 0x2D || s0 == 249 || s0 == 250 || s0 == 255) ? 2 : 1;
    } else {
        unsigned enc = w >> 26;
        if (enc == 0x35 || enc == 0x33) {                                /* VOP3 / VOP3P */
            if (pc + 2 > ndw) { c->err = "instruction tronquée"; return 0; }
            uint32_t w1 = code[pc + 1];
            unsigned s0 = w1 & 0x1FF, s1 = (w1 >> 9) & 0x1FF, s2 = (w1 >> 18) & 0x1FF;
            len = (s0 == 255 || s1 == 255 || s2 == 255) ? 3 : 2;
        } else if (enc == 0x3E || enc == 0x3D || enc == 0x38 || enc == 0x3A || enc == 0x36 || enc == 0x37) {
            len = 2;                                                     /* EXP, SMEM, MUBUF, MTBUF, DS, FLAT */
        } else if (enc == 0x32) {
            len = 1;                                                     /* VINTRP */
        } else if (enc == 0x3C) {
            len = 2 + ((w >> 1) & 3);                                    /* MIMG */
        } else {
            c->err = "format d'instruction non géré (LDS, MIMG, FLAT...)";
            return 0;
        }
    }
    if (pc + len > ndw) { c->err = "instruction tronquée"; return 0; }
    return len;
}

static unsigned find_blk(const size_t *blk_pc, unsigned nblk, size_t target)
{
    unsigned lo = 0, hi = nblk;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (blk_pc[mid] < target) lo = mid + 1;
        else hi = mid;
    }
    return (lo < nblk && blk_pc[lo] == target) ? lo : nblk;
}

static void emit_switch(ctx *c, uint32_t sel_id, uint32_t def_lbl, const uint32_t *lbls, unsigned nblk)
{
    unsigned n = 3 + 2 * nblk;
    if (c->body.n + n > c->body.cap) { c->full = 1; return; }
    c->body.w[c->body.n++] = ((uint32_t)n << 16) | OpSwitch;
    c->body.w[c->body.n++] = sel_id;
    c->body.w[c->body.n++] = def_lbl;
    for (unsigned i = 0; i < nblk; i++) {
        c->body.w[c->body.n++] = i;
        c->body.w[c->body.n++] = lbls[i];
    }
}

/* Masque des `wd` bits bas (wd >= 32 -> tous les bits). */
static uint32_t lowmask(ctx *c, uint32_t wd)
{
    uint32_t m = bin(c, OpISub, c->t_u32,
                     bin(c, OpShiftLeftLogical, c->t_u32, KU(1), bin(c, OpBitwiseAnd, c->t_u32, wd, KU(31))), KU(1));
    return sel(c, bin(c, OpUGreaterThanEqual, c->t_bool, wd, KU(32)), KU(~0u), m);
}

static int emit_insn(ctx *c, const uint32_t *code, size_t ndw, size_t *ppc, gs_out *o,
                     const size_t *blk_pc, unsigned nblk, unsigned cur_blk,
                     uint32_t lbl_sm, int *br_done)
{
    size_t pc = *ppc, len = ilen(code, ndw, pc, c);
    if (!len) return -1;
    uint32_t w = code[pc], lit = 0;
    *ppc = pc + len;

    if ((w >> 23) == 0x17F) {                                            /* SOPP */
        unsigned op = (w >> 16) & 0x7F;
        if (op == 1) {                                                   /* s_endpgm */
            if (c->masked && !c->vs) {
                uint32_t k = nid(c), x = nid(c);
                uint32_t ez = bin(c, OpIEqual, c->t_bool, ld(c, regvar(c, &c->sgpr[126])), KU(0));
                ins(c, &c->body, OpSelectionMerge, 2, x, 0u);
                ins(c, &c->body, OpBranchConditional, 3, ez, k, x);
                ins(c, &c->body, OpLabel, 1, k);
                ins(c, &c->body, OpKill, 0);
                ins(c, &c->body, OpLabel, 1, x);
            }
            ins(c, &c->body, OpStore, 2, regvar(c, &c->blkvar), KU(NBLK));
            ins(c, &c->body, OpBranch, 1, lbl_sm);
            *br_done = 1;
            return 0;
        }
        if (op == 2 || (op >= 4 && op <= 9)) {
            size_t tgt = (size_t)((int64_t)pc + 1 + (int16_t)(w & 0xFFFF));
            unsigned tb = find_blk(blk_pc, nblk, tgt);
            if (tb >= nblk) { c->err = "cible de branchement invalide"; return -1; }
            uint32_t nxt;
            if (op == 2) {
                nxt = KU(tb);
            } else {
                uint32_t reg = op <= 5 ? regvar(c, &c->sccvar)
                             : regvar(c, &c->sgpr[op <= 7 ? 106 : 126]);
                unsigned cmp = (op & 1) ? OpINotEqual : OpIEqual;
                uint32_t cond = bin(c, cmp, c->t_bool, ld(c, reg), KU(0));
                unsigned fb = cur_blk + 1 < nblk ? cur_blk + 1 : NBLK;
                nxt = sel(c, cond, KU(tb), KU(fb));
            }
            ins(c, &c->body, OpStore, 2, regvar(c, &c->blkvar), nxt);
            ins(c, &c->body, OpBranch, 1, lbl_sm);
            *br_done = 1;
            return 0;
        }
        if (op == 0x10) {                                                /* s_sendmsg */
            if (c->vs == 2 && (w & 0xF) == 9) return 0;                  /* GS_ALLOC_REQ (NGG) : sans objet ici */
            c->err = "s_sendmsg non géré"; return -1;
        }
        if (op != 0 && op != 0xC && op != 0xE && op != 0xF && (op < 0x1F || op > 0x25)) {
            c->err = "SOPP non géré"; return -1;
        }
        return 0;
    }

    if ((w >> 23) == 0x17D) {                                            /* SOP1 */
        unsigned op = (w >> 8) & 0xFF, d = (w >> 16) & 0x7F, s0 = w & 0xFF;
        if (s0 == 255) lit = code[pc + 1];
        if (op == 9 || op == 0xA) {                                      /* s_wqm */
            if (d == 126 && s0 == 126) return 0;
            if (op == 9) {
                uint32_t a = src(c, s0, lit);
                return (!a || put_s(c, d, a)) ? -1 : 0;
            }
        }
        if (op == 3) {                                                   /* s_mov_b32 */
            uint32_t a = src(c, s0, lit);
            return (!a || put_s(c, d, a)) ? -1 : 0;
        }
        if (op == 4 || op == 0xA) {                                      /* s_mov_b64 / s_wqm_b64 */
            if (d != 124 && d != 125 && d + 1 >= NSGPR) { c->err = "destination s_mov_b64 hors limites"; return -1; }
            uint32_t lo, hi;
            if (s0 < NSGPR) {
                if (s0 + 1 >= NSGPR) { c->err = "source s_mov_b64 hors limites"; return -1; }
                lo = src(c, s0, 0); hi = src(c, s0 + 1, 0);
            } else if (s0 == 125) {
                lo = hi = KU(0);
            } else if (s0 >= 128 && s0 <= 192) {
                lo = KU(s0 - 128); hi = KU(0);
            } else if (s0 >= 193 && s0 <= 208) {
                lo = KU((uint32_t)(-(int32_t)(s0 - 192))); hi = KU(~0u);
            } else if (s0 == 255) {
                lo = KU(lit); hi = KU((int32_t)lit < 0 ? ~0u : 0u);
            } else {
                c->err = "source s_mov_b64 non gérée"; return -1;
            }
            if (!lo || !hi || put_s(c, d, lo)) return -1;
            if (d != 124 && d != 125 && put_s(c, d + 1, hi)) return -1;
            return 0;
        }
        if (op == 0x08) {                                                /* s_not_b64 */
            if (d + 1 >= NSGPR) { c->err = "destination s_not_b64 hors limites"; return -1; }
            uint32_t lo = src(c, s0, lit), hi = lo ? src_hi(c, s0, lit) : 0;
            if (!hi) return -1;
            lo = un(c, OpNot, c->t_u32, lo); hi = un(c, OpNot, c->t_u32, hi);
            if (put_s(c, d, lo) || put_s(c, d + 1, hi)) return -1;
            ins(c, &c->body, OpStore, 2, regvar(c, &c->sccvar),
                sel(c, bin(c, OpINotEqual, c->t_bool, bin(c, OpBitwiseOr, c->t_u32, lo, hi), KU(0)), KU(1), KU(0)));
            return 0;
        }
        if (op == 0x0B) {                                                /* s_brev_b32 */
            uint32_t a = src(c, s0, lit);
            return (!a || put_s(c, d, un(c, OpBitReverse, c->t_u32, a))) ? -1 : 0;
        }
        if (op == 0x24 || op == 0x3C) {                                  /* s_and_saveexec_b64 / _b32 */
            uint32_t ex = ld(c, regvar(c, &c->sgpr[126])), a = src(c, s0, lit);
            if (!a || put_s(c, d, ex)) return -1;
            if (op == 0x24 && d != 124 && d != 125 && d + 1 < NSGPR && put_s(c, d + 1, KU(0))) return -1;
            uint32_t nex = bin(c, OpBitwiseAnd, c->t_u32, ex, a);
            if (put_s(c, 126, nex)) return -1;
            ins(c, &c->body, OpStore, 2, regvar(c, &c->sccvar),
                sel(c, bin(c, OpINotEqual, c->t_bool, nex, KU(0)), KU(1), KU(0)));
            return 0;
        }
        c->err = "opcode SOP1 non géré"; return -1;
    }

    if ((w >> 23) == 0x17E) {                                            /* SOPC */
        unsigned op = (w >> 16) & 0x7F, s1 = (w >> 8) & 0xFF, s0 = w & 0xFF;
        if (s0 == 255 || s1 == 255) lit = code[pc + 1];
        static const uint16_t co[12] = {
            OpIEqual, OpINotEqual, OpSGreaterThan, OpSGreaterThanEqual, OpSLessThan, OpSLessThanEqual,
            OpIEqual, OpINotEqual, OpUGreaterThan, OpUGreaterThanEqual, OpULessThan, OpULessThanEqual,
        };
        if (op >= 12) { c->err = "opcode SOPC non géré"; return -1; }
        uint32_t a = src(c, s0, lit), b = a ? src(c, s1, lit) : 0;
        if (!b) return -1;
        ins(c, &c->body, OpStore, 2, regvar(c, &c->sccvar),
            sel(c, bin(c, co[op], c->t_bool, a, b), KU(1), KU(0)));
        return 0;
    }

    if ((w >> 28) == 0xB) {                                              /* SOPK */
        unsigned op = (w >> 23) & 0x1F;
        if (op == 0)                                                     /* s_movk_i32 */
            return put_s(c, (w >> 16) & 0x7F, KU((uint32_t)(int32_t)(int16_t)(w & 0xFFFF)));
        if (op < 0x17 || op > 0x1A) { c->err = "SOPK non géré"; return -1; }
        return 0;                                                        /* s_waitcnt_* */
    }

    if ((w >> 30) == 2) {                                                /* SOP2 */
        unsigned op = (w >> 23) & 0x7F, d = (w >> 16) & 0x7F, s1 = (w >> 8) & 0xFF, s0 = w & 0xFF;
        if (s0 == 255 || s1 == 255) lit = code[pc + 1];
        uint32_t a = src(c, s0, lit), b = a ? src(c, s1, lit) : 0;
        if (!b) return -1;
        uint32_t r, sc = 0;
        switch (op) {
        case 0x00: case 0x02: r = bin(c, OpIAdd, c->t_u32, a, b);        /* s_add_u32 / s_add_i32 */
                   sc = op == 0 ? bin(c, OpULessThan, c->t_bool, r, a)
                                : bin(c, OpINotEqual, c->t_bool, bin(c, OpBitwiseAnd, c->t_u32,
                                      bin(c, OpBitwiseAnd, c->t_u32, bin(c, OpBitwiseXor, c->t_u32, a, r),
                                           bin(c, OpBitwiseXor, c->t_u32, b, r)), KU(0x80000000u)), KU(0));
                   break;
        case 0x01: case 0x03: r = bin(c, OpISub, c->t_u32, a, b);        /* s_sub_u32 / s_sub_i32 */
                   sc = op == 1 ? bin(c, OpULessThan, c->t_bool, a, b)
                                : bin(c, OpINotEqual, c->t_bool, bin(c, OpBitwiseAnd, c->t_u32,
                                      bin(c, OpBitwiseAnd, c->t_u32, bin(c, OpBitwiseXor, c->t_u32, a, b),
                                           bin(c, OpBitwiseXor, c->t_u32, a, r)), KU(0x80000000u)), KU(0));
                   break;
        case 0x0A: r = sel(c, bin(c, OpINotEqual, c->t_bool, ld(c, regvar(c, &c->sccvar)), KU(0)), a, b);
                   break;                                                /* s_cselect_b32 */
        case 0x0E: r = bin(c, OpBitwiseAnd, c->t_u32, a, b); goto scc_nz;
        case 0x10: r = bin(c, OpBitwiseOr,  c->t_u32, a, b); goto scc_nz;
        case 0x12: r = bin(c, OpBitwiseXor, c->t_u32, a, b); goto scc_nz;
        case 0x14: r = bin(c, OpBitwiseAnd, c->t_u32, a, un(c, OpNot, c->t_u32, b)); goto scc_nz; /* s_andn2_b32 */
        case 0x1E: r = bin(c, OpShiftLeftLogical,  c->t_u32, a, bin(c, OpBitwiseAnd, c->t_u32, b, KU(31))); goto scc_nz;
        case 0x20: r = bin(c, OpShiftRightLogical, c->t_u32, a, bin(c, OpBitwiseAnd, c->t_u32, b, KU(31))); goto scc_nz;
        case 0x1F: case 0x21: {                                          /* s_lshl_b64 / s_lshr_b64 */
            uint32_t ah = src_hi(c, s0, lit);
            if (!ah || d + 1 >= NSGPR) { if (!c->err) c->err = "destination 64 bits hors limites"; return -1; }
            uint32_t sh = bin(c, OpBitwiseAnd, c->t_u32, b, KU(63)), o5 = bin(c, OpBitwiseAnd, c->t_u32, sh, KU(31));
            uint32_t ge32 = bin(c, OpUGreaterThanEqual, c->t_bool, sh, KU(32)), z = bin(c, OpIEqual, c->t_bool, o5, KU(0));
            uint32_t inv = bin(c, OpBitwiseAnd, c->t_u32, bin(c, OpISub, c->t_u32, KU(32), o5), KU(31));
            uint32_t rlo, rhi;
            if (op == 0x1F) {
                uint32_t lo0 = bin(c, OpShiftLeftLogical, c->t_u32, a, o5);
                uint32_t hi0 = bin(c, OpBitwiseOr, c->t_u32, bin(c, OpShiftLeftLogical, c->t_u32, ah, o5),
                                   sel(c, z, KU(0), bin(c, OpShiftRightLogical, c->t_u32, a, inv)));
                rlo = sel(c, ge32, KU(0), lo0);
                rhi = sel(c, ge32, lo0, hi0);
            } else {
                uint32_t hi0 = bin(c, OpShiftRightLogical, c->t_u32, ah, o5);
                uint32_t lo0 = bin(c, OpBitwiseOr, c->t_u32, bin(c, OpShiftRightLogical, c->t_u32, a, o5),
                                   sel(c, z, KU(0), bin(c, OpShiftLeftLogical, c->t_u32, ah, inv)));
                rlo = sel(c, ge32, hi0, lo0);
                rhi = sel(c, ge32, KU(0), hi0);
            }
            if (put_s(c, d, rlo) || put_s(c, d + 1, rhi)) return -1;
            ins(c, &c->body, OpStore, 2, regvar(c, &c->sccvar),
                sel(c, bin(c, OpINotEqual, c->t_bool, bin(c, OpBitwiseOr, c->t_u32, rlo, rhi), KU(0)), KU(1), KU(0)));
            return 0;
        }
        case 0x24: {                                                     /* s_bfm_b32 */
            uint32_t ma = bin(c, OpBitwiseAnd, c->t_u32, a, KU(31));
            uint32_t mb = bin(c, OpBitwiseAnd, c->t_u32, b, KU(31));
            uint32_t m1 = bin(c, OpISub, c->t_u32, bin(c, OpShiftLeftLogical, c->t_u32, KU(1), ma), KU(1));
            r = bin(c, OpShiftLeftLogical, c->t_u32, m1, mb);
            break;
        }
        case 0x26: r = bin(c, OpIMul, c->t_u32, a, b); break;            /* s_mul_i32 */
        case 0x27: {                                                     /* s_bfe_u32 */
            uint32_t off = bin(c, OpBitwiseAnd, c->t_u32, b, KU(31));
            uint32_t wd = bin(c, OpBitwiseAnd, c->t_u32, bin(c, OpShiftRightLogical, c->t_u32, b, KU(16)), KU(0x7F));
            r = bin(c, OpBitwiseAnd, c->t_u32, bin(c, OpShiftRightLogical, c->t_u32, a, off), lowmask(c, wd));
            goto scc_nz;
        }
        case 0x29: {                                                     /* s_bfe_u64 */
            uint32_t hi = src_hi(c, s0, lit);
            if (!hi) return -1;
            if (d + 1 >= NSGPR) { c->err = "destination 64 bits hors limites"; return -1; }
            uint32_t off = bin(c, OpBitwiseAnd, c->t_u32, b, KU(63));
            uint32_t wd = bin(c, OpBitwiseAnd, c->t_u32, bin(c, OpShiftRightLogical, c->t_u32, b, KU(16)), KU(0x7F));
            /* (hi:lo) >> off, en 32 bits avec décalages gardés (>= 32 -> 0). */
            uint32_t ge32 = bin(c, OpUGreaterThanEqual, c->t_bool, off, KU(32));
            uint32_t o5 = bin(c, OpBitwiseAnd, c->t_u32, off, KU(31));
            uint32_t lo_sh = bin(c, OpShiftRightLogical, c->t_u32, a, o5);
            uint32_t carry = sel(c, bin(c, OpIEqual, c->t_bool, o5, KU(0)), KU(0),
                                 bin(c, OpShiftLeftLogical, c->t_u32, hi,
                                     bin(c, OpBitwiseAnd, c->t_u32, bin(c, OpISub, c->t_u32, KU(32), o5), KU(31))));
            uint32_t hi_sh = bin(c, OpShiftRightLogical, c->t_u32, hi, o5);
            uint32_t rlo = sel(c, ge32, hi_sh, bin(c, OpBitwiseOr, c->t_u32, lo_sh, carry));
            uint32_t rhi = sel(c, ge32, KU(0), hi_sh);
            uint32_t wd_hi = sel(c, bin(c, OpUGreaterThan, c->t_bool, wd, KU(32)), bin(c, OpISub, c->t_u32, wd, KU(32)), KU(0));
            rlo = bin(c, OpBitwiseAnd, c->t_u32, rlo, lowmask(c, wd));
            rhi = bin(c, OpBitwiseAnd, c->t_u32, rhi, lowmask(c, wd_hi));
            if (put_s(c, d, rlo) || put_s(c, d + 1, rhi)) return -1;
            ins(c, &c->body, OpStore, 2, regvar(c, &c->sccvar),
                sel(c, bin(c, OpINotEqual, c->t_bool, bin(c, OpBitwiseOr, c->t_u32, rlo, rhi), KU(0)), KU(1), KU(0)));
            return 0;
        }
        case 0x0B: case 0x0F: case 0x11: case 0x13: case 0x15: case 0x17: { /* s_cselect/and/or/xor/andn2/orn2_b64 */
            uint32_t ah = src_hi(c, s0, lit), bh = ah ? src_hi(c, s1, lit) : 0;
            if (!bh) return -1;
            if (d + 1 >= NSGPR) { c->err = "destination 64 bits hors limites"; return -1; }
            uint32_t rl, rh;
            if (op == 0x0B) {
                uint32_t cs = bin(c, OpINotEqual, c->t_bool, ld(c, regvar(c, &c->sccvar)), KU(0));
                rl = sel(c, cs, a, b); rh = sel(c, cs, ah, bh);
            } else {
                unsigned io = (op == 0x11 || op == 0x17) ? OpBitwiseOr : op == 0x13 ? OpBitwiseXor : OpBitwiseAnd;
                if (op == 0x15 || op == 0x17) { b = un(c, OpNot, c->t_u32, b); bh = un(c, OpNot, c->t_u32, bh); }
                rl = bin(c, io, c->t_u32, a, b); rh = bin(c, io, c->t_u32, ah, bh);
            }
            /* Lecture des deux moitiés faite avant toute écriture (d peut recouvrir s0/s1). */
            if (put_s(c, d, rl) || put_s(c, d + 1, rh)) return -1;
            if (op != 0x0B)
                ins(c, &c->body, OpStore, 2, regvar(c, &c->sccvar),
                    sel(c, bin(c, OpINotEqual, c->t_bool, bin(c, OpBitwiseOr, c->t_u32, rl, rh), KU(0)), KU(1), KU(0)));
            return 0;
        }
        case 0x2E: case 0x2F: case 0x30: case 0x31:                      /* s_lshl{1..4}_add_u32 */
            r = bin(c, OpIAdd, c->t_u32, bin(c, OpShiftLeftLogical, c->t_u32, a, KU(op - 0x2D)), b);
            break;
        case 0x32: r = bin(c, OpBitwiseOr, c->t_u32, bin(c, OpBitwiseAnd, c->t_u32, a, KU(0xFFFF)), /* s_pack_ll_b32_b16 */
                           bin(c, OpShiftLeftLogical, c->t_u32, b, KU(16))); break;
        default: c->err = "opcode SOP2 non géré"; return -1;
        scc_nz:
            sc = bin(c, OpINotEqual, c->t_bool, r, KU(0));
            break;
        }
        if (put_s(c, d, r)) return -1;
        if (sc) ins(c, &c->body, OpStore, 2, regvar(c, &c->sccvar), sel(c, sc, KU(1), KU(0)));
        return 0;
    }

    if ((w >> 25) == 0x3F) {                                             /* VOP1 */
        unsigned s[1] = { w & 0x1FF }, vd = (w >> 17) & 0xFF, ab = 0, ng = 0;
        uint32_t old = 0, sw = 0;
        if (s[0] == 249) { sw = code[pc + 1]; if (sdwa_pre(c, sw, s, 1, vd, 0, &ab, &ng, &old)) return -1; }
        else if (s[0] == 250) { if (dpp_pre(c, code[pc + 1], s, &ab, &ng)) return -1; }
        else if (s[0] == 255) lit = code[pc + 1];
        if (valu(c, 1, (w >> 9) & 0xFF, vd, s, lit, ab, ng, sw ? (sw >> 13) & 1 : 0, sw ? (sw >> 14) & 3 : 0)) return -1;
        return sw ? sdwa_post(c, sw, vd, old) : 0;
    }

    if ((w >> 25) == 0x3E) {                                             /* VOPC */
        unsigned op = (w >> 17) & 0xFF, s[2] = { w & 0x1FF, 256 + ((w >> 9) & 0xFF) }, ab = 0, ng = 0, sdst = 106;
        if (s[0] == 249) {
            uint32_t sw = code[pc + 1], old = 0;
            if (sdwa_pre(c, sw, s, 2, 0, 1, &ab, &ng, &old)) return -1;
            if ((sw >> 15) & 1) sdst = (sw >> 8) & 0x7F;
        } else if (s[0] == 250) { if (dpp_pre(c, code[pc + 1], s, &ab, &ng)) return -1; }
        else if (s[0] == 255) lit = code[pc + 1];
        return vopc(c, op, sdst, s, lit, ab, ng);
    }

    if ((w >> 31) == 0) {                                                /* VOP2 */
        unsigned op = (w >> 25) & 0x3F, vd = (w >> 17) & 0xFF;
        unsigned s[2] = { w & 0x1FF, 256 + ((w >> 9) & 0xFF) }, ab = 0, ng = 0;
        uint32_t old = 0, sw = 0;
        if (s[0] == 249) { sw = code[pc + 1]; if (sdwa_pre(c, sw, s, 2, vd, 0, &ab, &ng, &old)) return -1; }
        else if (s[0] == 250) { if (dpp_pre(c, code[pc + 1], s, &ab, &ng)) return -1; }
        else if (s[0] == 255 || op == 0x20 || op == 0x21 || op == 0x2C || op == 0x2D) lit = code[pc + 1];
        if (op == 0x01) c->cndm = 106;
        if (valu(c, 2, op, vd, s, lit, ab, ng, sw ? (sw >> 13) & 1 : 0, sw ? (sw >> 14) & 3 : 0)) return -1;
        return sw ? sdwa_post(c, sw, vd, old) : 0;
    }

    if ((w >> 26) == 0x35) {                                             /* VOP3 */
        uint32_t w1 = code[pc + 1];
        unsigned op = (w >> 16) & 0x3FF, vd = w & 0xFF, abs = (w >> 8) & 7, neg = w1 >> 29;
        unsigned clamp = (w >> 15) & 1, omod = (w1 >> 27) & 3;
        unsigned s[3] = { w1 & 0x1FF, (w1 >> 9) & 0x1FF, (w1 >> 18) & 0x1FF };
        if ((w >> 11) & 0xF) { c->err = "VOP3 opsel non géré"; return -1; }
        if (s[0] == 255 || s[1] == 255 || s[2] == 255) lit = code[pc + 2];
        if (op < 0x100) {
            if (clamp || omod) { c->err = "VOP3 clamp/omod sur VOPC"; return -1; }
            return vopc(c, op, vd, s, lit, abs, neg);
        }
        if (op >= 0x100 && op < 0x140) {
            if (op == 0x101) {
                if (s[2] >= NSGPR) { c->err = "v_cndmask_b32_e64 : src2 hors SGPR"; return -1; }
                c->cndm = s[2];
            }
            return valu(c, 2, op - 0x100, vd, s, lit, abs, neg, clamp, omod);
        }
        if (op >= 0x180 && op < 0x200)
            return valu(c, 1, op - 0x180, vd, s, lit, abs, neg, clamp, omod);
        return valu(c, 3, op, vd, s, lit, abs, neg, clamp, omod);
    }

    if ((w >> 26) == 0x33) {                                             /* VOP3P */
        /* Seule la famille FMA_MIX : chaque source est f32 (op_sel_hi = 0) ou la
         * moitié f16 choisie par op_sel ; neg_hi sert de |x|. Conversion f16 via
         * Pack/UnpackHalf2x16 (arrondi du pilote, pas forcément RTE). */
        uint32_t w1 = code[pc + 1];
        unsigned op = (w >> 16) & 0x7F, vd = w & 0xFF, clamp = (w >> 15) & 1;
        unsigned s[3] = { w1 & 0x1FF, (w1 >> 9) & 0x1FF, (w1 >> 18) & 0x1FF };
        unsigned opsel = (w >> 11) & 7, abs = (w >> 8) & 7, neg = w1 >> 29;
        unsigned hi = ((w1 >> 27) & 3) | (((w >> 14) & 1) << 2);
        if (op < 0x20 || op > 0x22) { c->err = "VOP3P non géré (seuls v_fma_mix_f32/mixlo/mixhi)"; return -1; }
        if (s[0] == 255 || s[1] == 255 || s[2] == 255) lit = code[pc + 2];
        uint32_t f[3];
        for (unsigned i = 0; i < 3; i++) {
            uint32_t u = src(c, s[i], lit);
            if (!u) return -1;
            if (((hi >> i) & 1) && !(s[i] >= 240 && s[i] <= 248)) {     /* f16 (constantes flottantes : déjà en f32) */
                uint32_t v2 = nid(c);
                ins(c, &c->body, OpExtInst, 5, c->t_v2, v2, c->glsl, (uint32_t)G_UnpackHalf2x16, u);
                f[i] = nid(c);
                ins(c, &c->body, OpCompositeExtract, 4, c->t_f32, f[i], v2, (opsel >> i) & 1);
            } else f[i] = tof(c, u);
            if ((abs >> i) & 1) f[i] = ext1(c, G_FAbs, f[i]);
            if ((neg >> i) & 1) f[i] = un(c, OpFNegate, c->t_f32, f[i]);
        }
        uint32_t r = ext3(c, G_Fma, f[0], f[1], f[2]);
        if (clamp) r = ext3(c, G_FClamp, r, kconst(c, c->t_f32, 0), kconst(c, c->t_f32, 0x3f800000));
        if (op == 0x20) { put_v(c, vd, tou(c, r)); return 0; }
        uint32_t v2 = nid(c), pk = nid(c);
        ins(c, &c->body, OpCompositeConstruct, 4, c->t_v2, v2, r, kconst(c, c->t_f32, 0));
        ins(c, &c->body, OpExtInst, 5, c->t_u32, pk, c->glsl, (uint32_t)G_PackHalf2x16, v2);
        uint32_t old = ld(c, regvar(c, &c->vgpr[vd]));
        uint32_t res = op == 0x21
            ? bin(c, OpBitwiseOr, c->t_u32, pk, bin(c, OpBitwiseAnd, c->t_u32, old, KU(0xFFFF0000u)))
            : bin(c, OpBitwiseOr, c->t_u32, bin(c, OpShiftLeftLogical, c->t_u32, pk, KU(16)),
                  bin(c, OpBitwiseAnd, c->t_u32, old, KU(0xFFFFu)));
        put_v(c, vd, res);
        return 0;
    }

    if ((w >> 26) == 0x3E) return do_exp(c, w, code[pc + 1], o);         /* EXP */
    if ((w >> 26) == 0x32) return do_interp(c, w, o);                    /* VINTRP */

    if ((w >> 26) == 0x3D) {                                             /* SMEM */
        uint32_t w1 = code[pc + 1], off = w1 & 0x1FFFFF;
        unsigned sb = (w & 0x3F) * 2, sd = (w >> 6) & 0x7F, op = (w >> 18) & 0xFF, so = w1 >> 25, n;
        if (op <= 4) { n = 1u << op; if (off & 0x100000) off |= 0xFFE00000u; }
        else if (op >= 8 && op <= 12) n = 1u << (op - 8);
        else { c->err = "opcode SMEM non géré"; return -1; }
        if (sd + n > NSGPR) { c->err = "destination SMEM hors des SGPR"; return -1; }
        uint32_t a = src(c, sb, 0);
        if (!a) return -1;
        if (off) a = bin(c, OpIAdd, c->t_u32, a, KU(off));
        if (so != 0x7D) {
            if (so >= NSGPR) { c->err = "soffset SMEM non géré"; return -1; }
            a = bin(c, OpIAdd, c->t_u32, a, src(c, so, 0));
        }
        for (unsigned i = 0; i < n; i++) {
            uint32_t ai = i ? bin(c, OpIAdd, c->t_u32, a, KU(4 * i)) : a;
            if (put_s(c, sd + i, mem_load(c, ai))) return -1;
        }
        return 0;
    }

    if ((w >> 26) == 0x38) {                                             /* MUBUF */
        uint32_t w1 = code[pc + 1];
        unsigned off = w & 0xFFF, offen = (w >> 12) & 1, idxen = (w >> 13) & 1, op = (w >> 18) & 0x7F;
        unsigned va = w1 & 0xFF, vd = (w1 >> 8) & 0xFF, rs = ((w1 >> 16) & 0x1F) * 4, so = w1 >> 24;
        if (op > 0x03 && (op < 0x0C || op > 0x0F)) {
            c->err = "opcode MUBUF non géré (seuls buffer_load_dword[x2..x4] et buffer_load_format_x[yzw])"; return -1;
        }
        /* GFX10 : 0x00..0x03 format x..xyzw ; 0x0C dword, 0x0D x2, 0x0E x4, 0x0F x3. */
        unsigned nd = (op == 0x00 || op == 0x0C) ? 1 : (op == 0x01 || op == 0x0D) ? 2 : (op == 0x03 || op == 0x0E) ? 4 : 3;
        if (vd + nd > 256) { c->err = "registres MUBUF hors limites"; return -1; }
        if ((w >> 16) & 1 || (w1 >> 23) & 1) { c->err = "MUBUF lds/tfe non géré"; return -1; }
        if (rs + 3 >= NSGPR || (idxen && offen && va == 255)) { c->err = "registres MUBUF hors limites"; return -1; }
        uint32_t base = src(c, rs, 0), nrec = src(c, rs + 2, 0);
        uint32_t vo = KU(off), inb;
        if (offen) vo = bin(c, OpIAdd, c->t_u32, vo, ld(c, regvar(c, &c->vgpr[idxen ? va + 1 : va])));
        uint32_t a = bin(c, OpIAdd, c->t_u32, base, vo);
        if (so != 0x7D && so != 0x80) {
            if (so >= NSGPR) { c->err = "soffset MUBUF non géré"; return -1; }
            a = bin(c, OpIAdd, c->t_u32, a, src(c, so, 0));
        }
        if (idxen) {
            uint32_t ix = ld(c, regvar(c, &c->vgpr[va]));
            uint32_t stride = bin(c, OpBitwiseAnd, c->t_u32,
                                  bin(c, OpShiftRightLogical, c->t_u32, src(c, rs + 1, 0), KU(16)), KU(0x3FFF));
            a = bin(c, OpIAdd, c->t_u32, a, bin(c, OpIMul, c->t_u32, ix, stride));
            inb = bin(c, OpULessThan, c->t_bool, ix, nrec);
        } else {
            inb = 0;
        }
        /* Lire tout avant d'écrire : vd peut recouvrir va. */
        uint32_t val[4];
        for (unsigned k = 0; k < nd; k++) {
            uint32_t ok = inb ? inb : bin(c, OpULessThan, c->t_bool, bin(c, OpIAdd, c->t_u32, vo, KU(4 * k)), nrec);
            val[k] = sel(c, ok, mem_load(c, k ? bin(c, OpIAdd, c->t_u32, a, KU(4 * k)) : a), KU(0));
        }
        for (unsigned k = 0; k < nd; k++) put_v(c, vd + k, val[k]);
        return 0;
    }

    if ((w >> 26) == 0x3C) {                                             /* MIMG */
        uint32_t w1 = code[pc + 1];
        unsigned op = (w >> 18) & 0x7F, lwe = (w >> 17) & 1, tfe = (w >> 16) & 1;
        unsigned r128 = (w >> 15) & 1, unorm = (w >> 12) & 1, dmask = (w >> 8) & 0xF;
        unsigned dim = (w >> 3) & 7, nsa = (w >> 1) & 3;
        unsigned d16 = w1 >> 31, a16 = (w1 >> 30) & 1;
        unsigned ssamp = ((w1 >> 21) & 0x1F) * 4, srsrc = ((w1 >> 16) & 0x1F) * 4;
        unsigned vdata = (w1 >> 8) & 0xFF, vaddr = w1 & 0xFF;
        if (c->vs && op == 0x20) { c->err = "MIMG LOD implicite non géré dans un VS"; return -1; }
        if (tfe || lwe) { c->err = "MIMG tfe/lwe non géré"; return -1; }
        if (d16) { c->err = "MIMG d16 non géré"; return -1; }
        if (a16) { c->err = "MIMG a16 non géré"; return -1; }
        if (r128) { c->err = "MIMG r128 non géré"; return -1; }
        if (nsa > 1) { c->err = "MIMG NSA > 1 non géré"; return -1; }
        if (unorm) { c->err = "MIMG unorm non géré"; return -1; }
        if (dim != 1 && dim != 2 && dim != 3) { c->err = "MIMG dimension non 2D/3D/Cube non gérée"; return -1; }
        if (op != 0x20 && op != 0x24 && op != 0x27 && op != 0x2F && op != 0x37) {
            c->err = "opcode MIMG non géré (seuls image_sample / _l / _lz / _c_lz / _lz_o)"; return -1;
        }
        int ik = (dim == 2) ? 1 : (dim == 3) ? 2 : 0;
        int is3 = (dim == 2 || dim == 3), is_cmp = (op == 0x2F), is_off = (op == 0x37);
        unsigned ncomp = 0;
        for (unsigned i = 0; i < 4; i++) ncomp += (dmask >> i) & 1;
        if (!ncomp) { c->err = "MIMG dmask nul"; return -1; }
        unsigned va0 = vaddr;
        unsigned va1 = nsa ? (code[pc + 2] & 0xFF) : vaddr + 1;
        unsigned va2 = nsa ? ((code[pc + 2] >> 8) & 0xFF) : vaddr + 2;
        unsigned va3 = nsa ? ((code[pc + 2] >> 16) & 0xFF) : vaddr + 3;
        unsigned valod = is3 ? va3 : va2;
        if (srsrc + 7 >= NSGPR || ssamp + 3 >= NSGPR || va0 >= 256 || va1 >= 256 ||
            ((is3 || is_cmp || is_off) && va2 >= 256) || ((op == 0x24 || (is3 && is_off)) && va3 >= 256) ||
            vdata + ncomp > 256) {
            c->err = "registres MIMG hors limites"; return -1;
        }
        unsigned binding = GS_MAX_IMG;
        for (unsigned i = 0; i < c->nmimg_sites; i++) {
            if (c->mimg_sites[i].pc == pc) {
                if (c->mimg_sites[i].err) { c->err = c->mimg_sites[i].err; return -1; }
                binding = c->mimg_sites[i].binding;
                break;
            }
        }
        if (binding >= GS_MAX_IMG) { c->err = "MIMG : descripteur T# ou S# non suivable"; return -1; }
        img_init(c, ik);
        uint32_t ptr = nid(c), simg = nid(c), coord = nid(c), res = nid(c);
        ins(c, &c->body, OpAccessChain, 4, c->p_uc_simg[ik], ptr, c->imgvar[ik], KU(binding));
        ins(c, &c->body, OpLoad, 3, c->t_simg[ik], simg, ptr);
        if (is_cmp) {
            uint32_t dref = tof(c, ld(c, regvar(c, &c->vgpr[va0])));
            uint32_t cs = tof(c, ld(c, regvar(c, &c->vgpr[va1])));
            uint32_t ct = tof(c, ld(c, regvar(c, &c->vgpr[va2])));
            ins(c, &c->body, OpCompositeConstruct, 4, c->t_v2, coord, cs, ct);
            uint32_t tex = nid(c), x = nid(c), cmpv = nid(c);
            ins(c, &c->body, OpImageSampleExplicitLod, 6, c->t_v4, tex, simg, coord, 2u /* Lod */, kconst(c, c->t_f32, 0));
            ins(c, &c->body, OpCompositeExtract, 4, c->t_f32, x, tex, 0u);
            cmpv = tof(c, sel(c, bin(c, OpFOrdLessThanEqual, c->t_bool, dref, x),
                              KU(0x3f800000u), KU(0)));
            ins(c, &c->body, OpCompositeConstruct, 6, c->t_v4, res, cmpv, cmpv, cmpv, kconst(c, c->t_f32, 0x3f800000u));
        } else {
            unsigned va[4] = { va0, va1, va2, va3 };
            unsigned cb = is_off ? 1u : 0u;
            uint32_t cs = tof(c, ld(c, regvar(c, &c->vgpr[va[cb]])));
            uint32_t ct = tof(c, ld(c, regvar(c, &c->vgpr[va[cb + 1]])));
            uint32_t cr = is3 ? tof(c, ld(c, regvar(c, &c->vgpr[va[cb + 2]]))) : 0;
            if (is_off) {
                c->img_q = 1;
                if (!c->t_i32) {
                    c->t_i32 = nid(c); c->t_iv2 = nid(c); c->t_iv3 = nid(c);
                    ins(c, &c->glo, OpTypeInt, 3, c->t_i32, 32u, 1u);
                    ins(c, &c->glo, OpTypeVector, 3, c->t_iv2, c->t_i32, 2u);
                    ins(c, &c->glo, OpTypeVector, 3, c->t_iv3, c->t_i32, 3u);
                }
                uint32_t pk = un(c, OpBitcast, c->t_i32, ld(c, regvar(c, &c->vgpr[va0])));
                uint32_t img = un(c, OpImage, c->t_img[ik], simg);
                uint32_t sz_i = bin(c, OpImageQuerySizeLod, dim == 2 ? c->t_iv3 : c->t_iv2, img, KU(0));
                uint32_t k6 = KU(6);
                uint32_t ox = nid(c), oy = nid(c), sx = nid(c), sy = nid(c);
                ins(c, &c->body, OpBitFieldSExtract, 5, c->t_i32, ox, pk, KU(0), k6);
                ins(c, &c->body, OpBitFieldSExtract, 5, c->t_i32, oy, pk, KU(8), k6);
                ins(c, &c->body, OpCompositeExtract, 4, c->t_i32, sx, sz_i, 0u);
                ins(c, &c->body, OpCompositeExtract, 4, c->t_i32, sy, sz_i, 1u);
                cs = bin(c, OpFAdd, c->t_f32, cs, bin(c, OpFDiv, c->t_f32, un(c, OpConvertSToF, c->t_f32, ox), un(c, OpConvertSToF, c->t_f32, sx)));
                ct = bin(c, OpFAdd, c->t_f32, ct, bin(c, OpFDiv, c->t_f32, un(c, OpConvertSToF, c->t_f32, oy), un(c, OpConvertSToF, c->t_f32, sy)));
                if (dim == 2) {
                    uint32_t oz = nid(c), sz = nid(c);
                    ins(c, &c->body, OpBitFieldSExtract, 5, c->t_i32, oz, pk, KU(16), k6);
                    ins(c, &c->body, OpCompositeExtract, 4, c->t_i32, sz, sz_i, 2u);
                    cr = bin(c, OpFAdd, c->t_f32, cr, bin(c, OpFDiv, c->t_f32, un(c, OpConvertSToF, c->t_f32, oz), un(c, OpConvertSToF, c->t_f32, sz)));
                }
            }
            if (is3) {
                ins(c, &c->body, OpCompositeConstruct, 5, c->t_v3, coord, cs, ct, cr);
            } else {
                ins(c, &c->body, OpCompositeConstruct, 4, c->t_v2, coord, cs, ct);
            }
            if (op == 0x24 || op == 0x27 || is_off) {
                uint32_t lod = op == 0x24 ? tof(c, ld(c, regvar(c, &c->vgpr[valod]))) : kconst(c, c->t_f32, 0);
                ins(c, &c->body, OpImageSampleExplicitLod, 6, c->t_v4, res, simg, coord, 2u /* Lod */, lod);
            } else {
                ins(c, &c->body, OpImageSampleImplicitLod, 4, c->t_v4, res, simg, coord);
            }
        }
        unsigned k = 0;
        for (unsigned ch = 0; ch < 4; ch++) {
            if ((dmask >> ch) & 1) {
                uint32_t comp = nid(c);
                ins(c, &c->body, OpCompositeExtract, 4, c->t_f32, comp, res, ch);
                put_v(c, vdata + k, tou(c, comp));
                k++;
            }
        }
        return 0;
    }

    c->err = "format d'instruction non géré (LDS, FLAT...)";
    return -1;
}

static void add_leader(size_t *ldr, unsigned *nl, size_t x, ctx *c)
{
    for (unsigned i = 0; i < *nl; i++) if (ldr[i] == x) return;
    if (*nl >= NBLK) { c->err = "trop de blocs de base"; return; }
    ldr[(*nl)++] = x;
}

/* Suivi statique des descripteurs T#/S# pour MIMG par flot de données sur les SGPR. */
typedef enum { SG_UNDEF = 0, SG_USER, SG_CONST, SG_LOAD, SG_UNK } sg_kind;

typedef struct {
    uint8_t  kind;
    uint8_t  u;        /* SG_USER : indice user SGPR ; SG_LOAD : mot dans le T#/S# (0..7) */
    uint8_t  n;        /* SG_LOAD : nombre de dwords (4 ou 8) */
    uint8_t  _pad;
    uint32_t v;        /* SG_CONST : constante ; SG_LOAD : pc du s_load */
} sg_val;

static int sg_const_src(unsigned s0, uint32_t lit, uint32_t *out)
{
    if (s0 == 125) { *out = 0; return 1; }
    if (s0 >= 128 && s0 <= 192) { *out = s0 - 128; return 1; }
    if (s0 >= 193 && s0 <= 208) { *out = (uint32_t)(-(int32_t)(s0 - 192)); return 1; }
    static const uint32_t fc[9] = {
        0x3f000000u, 0xbf000000u, 0x3f800000u, 0xbf800000u,
        0x40000000u, 0xc0000000u, 0x40800000u, 0xc0800000u, 0x3e22f983u
    };
    if (s0 >= 240 && s0 <= 248) { *out = fc[s0 - 240]; return 1; }
    if (s0 == 255) { *out = lit; return 1; }
    return 0;
}

static void sg_step(sg_val *st, const uint32_t *code, size_t pc)
{
    uint32_t w = code[pc], lit = 0;
    const sg_val unk = { SG_UNK, 0, 0, 0, 0 };
    if ((w >> 23) == 0x17F || (w >> 23) == 0x17E) return;                /* SOPP / SOPC */
    if ((w >> 23) == 0x17D) {                                            /* SOP1 */
        unsigned op = (w >> 8) & 0xFF, d = (w >> 16) & 0x7F, s0 = w & 0xFF;
        if (s0 == 255) lit = code[pc + 1];
        if (op == 9 && d == 126 && s0 == 126) return;
        if (d == 124 || d == 125) return;
        if (op == 3) {                                                   /* s_mov_b32 */
            uint32_t cv;
            if (s0 < NSGPR) st[d] = st[s0];
            else if (sg_const_src(s0, lit, &cv)) st[d] = (sg_val){ SG_CONST, 0, 0, 0, cv };
            else st[d] = unk;
            return;
        }
        if (op == 4 || op == 0xA) {                                      /* s_mov_b64 / s_wqm_b64 */
            if (d + 1 >= NSGPR) { st[d] = unk; return; }
            if (s0 < NSGPR && s0 + 1 < NSGPR) { st[d] = st[s0]; st[d + 1] = st[s0 + 1]; }
            else if (s0 == 125) {
                st[d] = st[d + 1] = (sg_val){ SG_CONST, 0, 0, 0, 0 };
            } else if (s0 >= 128 && s0 <= 192) {
                st[d] = (sg_val){ SG_CONST, 0, 0, 0, s0 - 128 };
                st[d + 1] = (sg_val){ SG_CONST, 0, 0, 0, 0 };
            } else if (s0 >= 193 && s0 <= 208) {
                st[d] = (sg_val){ SG_CONST, 0, 0, 0, (uint32_t)(-(int32_t)(s0 - 192)) };
                st[d + 1] = (sg_val){ SG_CONST, 0, 0, 0, ~0u };
            } else if (s0 == 255) {
                st[d] = (sg_val){ SG_CONST, 0, 0, 0, lit };
                st[d + 1] = (sg_val){ SG_CONST, 0, 0, 0, (int32_t)lit < 0 ? ~0u : 0u };
            } else {
                st[d] = st[d + 1] = unk;
            }
            return;
        }
        if (op == 0x3C) { st[d] = unk; st[126] = unk; return; }          /* s_and_saveexec_b32 */
        st[d] = unk;
        return;
    }
    if ((w >> 28) == 0xB) {                                              /* SOPK */
        unsigned op = (w >> 23) & 0x1F, d = (w >> 16) & 0x7F;
        if (op >= 0x17 && op <= 0x1A) return;                            /* s_waitcnt_* */
        if (d == 124 || d == 125) return;
        st[d] = (op == 0) ? (sg_val){ SG_CONST, 0, 0, 0, (uint32_t)(int32_t)(int16_t)(w & 0xFFFF) } : unk;
        return;
    }
    if ((w >> 30) == 2) {                                                /* SOP2 */
        unsigned d = (w >> 16) & 0x7F;
        if (d != 124 && d != 125) st[d] = unk;
        return;
    }
    if ((w >> 25) == 0x3E) {                                             /* VOPC */
        unsigned op = (w >> 17) & 0xFF;
        st[(op & 0x10) ? 126 : 106] = unk;
        return;
    }
    if ((w >> 26) == 0x35) {                                             /* VOP3 */
        unsigned op = (w >> 16) & 0x3FF, vd = w & 0xFF;
        if (op < 0x100) {
            unsigned sd = (op & 0x10) ? 126 : vd;
            if (sd < NSGPR && sd != 124 && sd != 125) st[sd] = unk;
        }
        return;
    }
    if ((w >> 26) == 0x3D) {                                             /* SMEM */
        uint32_t w1 = code[pc + 1];
        unsigned op = (w >> 18) & 0xFF, sd = (w >> 6) & 0x7F, so = w1 >> 25, n = 0;
        if (op <= 4) n = 1u << op;
        else if (op >= 8 && op <= 12) n = 1u << (op - 8);
        for (unsigned i = 0; i < n && sd + i < NSGPR; i++) {
            if (sd + i == 124 || sd + i == 125) continue;
            if (((op >= 2 && op <= 4) || (op >= 10 && op <= 12)) && (so == 0x7D || so == 0x80 || so < NSGPR))
                st[sd + i] = (sg_val){ SG_LOAD, (uint8_t)i, (uint8_t)n, 0, (uint32_t)pc };
            else
                st[sd + i] = unk;
        }
    }
}

static int sg_meet(sg_val *dst, const sg_val *src_v)
{
    int changed = 0;
    for (unsigned i = 0; i < NSGPR; i++) {
        if (src_v[i].kind == SG_UNDEF) continue;
        if (dst[i].kind == SG_UNDEF) { dst[i] = src_v[i]; changed = 1; continue; }
        if (dst[i].kind == SG_UNK) continue;
        if (dst[i].kind != src_v[i].kind || dst[i].u != src_v[i].u ||
            dst[i].n != src_v[i].n || dst[i].v != src_v[i].v) {
            dst[i] = (sg_val){ SG_UNK, 0, 0, 0, 0 };
            changed = 1;
        }
    }
    return changed;
}

static int resolve_desc_load(const sg_val *st, const uint32_t *code, size_t pc, gs_desc_loc *loc)
{
    uint32_t w = code[pc], w1 = code[pc + 1];
    unsigned sb = (w & 0x3F) * 2, op = (w >> 18) & 0xFF, so = w1 >> 25;
    if (op < 2 || op > 4 || (so != 0x7D && so != 0x80 && so >= NSGPR) || sb + 1 >= NSGPR) return 0;
    if (st[sb].kind != SG_USER) return 0;
    if (st[sb + 1].kind != SG_USER && st[sb + 1].kind != SG_CONST) return 0;
    uint32_t off = w1 & 0x1FFFFFu;
    if (off & 0x100000u) off |= 0xFFE00000u;
    memset(loc, 0, sizeof *loc);
    loc->lo_sgpr = st[sb].u;
    loc->hi_is_const = (st[sb + 1].kind == SG_CONST);
    loc->hi_sgpr = loc->hi_is_const ? 0 : st[sb + 1].u;
    loc->hi_const = loc->hi_is_const ? st[sb + 1].v : 0;
    loc->off = (so == 0x7D) ? (int32_t)off : 0;
    return 1;
}

/* Base de toute lecture scalaire (s_load_* 0..4, s_buffer_load_* 8..12) dont
 * la paire de base vient de user SGPR (bas) et de user SGPR ou constante (haut). */
static int resolve_mem_base(const sg_val *st, const uint32_t *code, size_t pc, gs_desc_loc *loc)
{
    uint32_t w = code[pc], w1 = code[pc + 1];
    unsigned sb = (w & 0x3F) * 2, op = (w >> 18) & 0xFF, so = w1 >> 25;
    if (op > 12 || (op > 4 && op < 8) || sb + 1 >= NSGPR) return 0;
    if (st[sb].kind != SG_USER) return 0;
    if (st[sb + 1].kind != SG_USER && st[sb + 1].kind != SG_CONST) return 0;
    uint32_t off = w1 & 0x1FFFFFu;
    if (off & 0x100000u) off |= 0xFFE00000u;
    memset(loc, 0, sizeof *loc);
    loc->lo_sgpr = st[sb].u;
    loc->hi_is_const = (st[sb + 1].kind == SG_CONST);
    loc->hi_sgpr = loc->hi_is_const ? 0 : st[sb + 1].u;
    loc->hi_const = loc->hi_is_const ? st[sb + 1].v : 0;
    loc->off = so == 0x7D ? (int32_t)off : 0;
    return 1;
}

static void analyze_mimg(ctx *c, const uint32_t *code, size_t ndw, unsigned nuser,
                         const size_t *ldr, unsigned nblk, size_t end_pc, gs_out *o)
{
    static sg_val in_st[NBLK][NSGPR];
    static uint8_t vis[NBLK];
    unsigned succ[NBLK][2];
    uint8_t nsucc[NBLK];

    for (unsigned bi = 0; bi < nblk; bi++) {
        size_t b_end = (bi + 1 < nblk) ? ldr[bi + 1] : end_pc + 1;
        size_t ipc = ldr[bi], last = ipc;
        while (ipc < b_end) { last = ipc; ipc += ilen(code, ndw, ipc, c); }
        uint32_t lw = code[last];
        nsucc[bi] = 0;
        if ((lw >> 23) == 0x17F) {
            unsigned op = (lw >> 16) & 0x7F;
            if (op == 1) continue;
            if (op == 2 || (op >= 4 && op <= 9)) {
                size_t tgt = (size_t)((int64_t)last + 1 + (int16_t)(lw & 0xFFFF));
                succ[bi][nsucc[bi]++] = find_blk(ldr, nblk, tgt);
                if (op != 2 && bi + 1 < nblk) succ[bi][nsucc[bi]++] = bi + 1;
                continue;
            }
        }
        if (bi + 1 < nblk) succ[bi][nsucc[bi]++] = bi + 1;
    }

    memset(vis, 0, nblk);
    for (unsigned i = 0; i < NSGPR; i++)
        in_st[0][i] = (i >= c->ubase && i < c->ubase + nuser) ? (sg_val){ SG_USER, (uint8_t)(i - c->ubase), 0, 0, 0 }
                                                              : (sg_val){ SG_UNK, 0, 0, 0, 0 };
    vis[0] = 1;

    int changed = 1;
    while (changed) {
        changed = 0;
        for (unsigned bi = 0; bi < nblk; bi++) {
            if (!vis[bi]) continue;
            sg_val cur[NSGPR];
            memcpy(cur, in_st[bi], sizeof cur);
            size_t b_end = (bi + 1 < nblk) ? ldr[bi + 1] : end_pc + 1;
            for (size_t ipc = ldr[bi]; ipc < b_end; ipc += ilen(code, ndw, ipc, c))
                sg_step(cur, code, ipc);
            for (unsigned si = 0; si < nsucc[bi]; si++) {
                unsigned sb = succ[bi][si];
                if (sb >= nblk) continue;
                if (!vis[sb]) { memcpy(in_st[sb], cur, sizeof cur); vis[sb] = 1; changed = 1; }
                else if (sg_meet(in_st[sb], cur)) changed = 1;
            }
        }
    }

    struct { size_t pc; gs_desc_loc loc; } loads[256];
    unsigned nloads = 0;
    for (unsigned bi = 0; bi < nblk; bi++) {
        size_t b_end = (bi + 1 < nblk) ? ldr[bi + 1] : end_pc + 1;
        sg_val cur[NSGPR];
        if (vis[bi]) memcpy(cur, in_st[bi], sizeof cur);
        for (size_t ipc = ldr[bi]; ipc < b_end; ipc += ilen(code, ndw, ipc, c)) {
            uint32_t w = code[ipc];
            if (!vis[bi]) {
                if ((w >> 26) == 0x3C && c->nmimg_sites < NMIMG)
                    c->mimg_sites[c->nmimg_sites++] = (mimg_site){ ipc, 0, "MIMG dans un bloc inatteignable" };
                continue;
            }
            if ((w >> 26) == 0x3D) {
                gs_desc_loc loc;
                if (resolve_mem_base(cur, code, ipc, &loc)) {
                    int dup = 0;
                    for (uint32_t j = 0; j < o->nmem; j++)
                        if (memcmp(&o->mem[j], &loc, sizeof loc) == 0) { dup = 1; break; }
                    if (!dup && o->nmem < GS_MAX_MEM) o->mem[o->nmem++] = loc;
                }
                int ok = resolve_desc_load(cur, code, ipc, &loc);
                if (!ok) {
                    uint32_t w1 = code[ipc + 1];
                    unsigned sb = (w & 0x3F) * 2, op = (w >> 18) & 0xFF, so = w1 >> 25;
                    if ((op == 10 || op == 11) && (so == 0x7D || so == 0x80) &&
                        sb + 3 < NSGPR && cur[sb].kind == SG_LOAD && cur[sb].n == 4 && cur[sb].u == 0) {
                        for (unsigned j = 0; j < nloads; j++) {
                            if (loads[j].pc == cur[sb].v && !loads[j].loc.via_vbuf) {
                                uint32_t off = w1 & 0x1FFFFFu;
                                if (off & 0x100000u) off |= 0xFFE00000u;
                                loc = loads[j].loc;
                                loc.via_vbuf = 1;
                                loc.vbuf_off = loc.off;
                                loc.off = (int32_t)off;
                                ok = 1;
                                break;
                            }
                        }
                    }
                }
                if (ok) {
                    unsigned idx = nloads;
                    for (unsigned j = 0; j < nloads; j++) if (loads[j].pc == ipc) { idx = j; break; }
                    if (idx < 256) { loads[idx].pc = ipc; loads[idx].loc = loc; if (idx == nloads) nloads++; }
                }
            } else if ((w >> 26) == 0x38 && ipc + 1 < ndw) {
                /* MUBUF : V# chargé par s_load_dwordx4/x8/x16 ou directement dans user SGPR. */
                unsigned srsrc = ((code[ipc + 1] >> 16) & 0x1F) * 4;
                if (srsrc + 3 < NSGPR && cur[srsrc].kind == SG_USER) {
                    gs_desc_loc loc = { .lo_sgpr = cur[srsrc].u, .is_direct = 1 };
                    int dup = 0;
                    for (uint32_t k = 0; k < o->nvbuf; k++)
                        if (memcmp(&o->vbuf[k], &loc, sizeof loc) == 0) { dup = 1; break; }
                    if (!dup && o->nvbuf < GS_MAX_MEM) o->vbuf[o->nvbuf++] = loc;
                } else if (srsrc + 3 < NSGPR && cur[srsrc].kind == SG_LOAD && (cur[srsrc].u & 3) == 0 &&
                    cur[srsrc].u + 4 <= cur[srsrc].n) {
                    for (unsigned j = 0; j < nloads; j++) {
                        if (loads[j].pc != cur[srsrc].v) continue;
                        gs_desc_loc loc = loads[j].loc;
                        loc.off += (int32_t)cur[srsrc].u * 4;
                        int dup = 0;
                        for (uint32_t k = 0; k < o->nvbuf; k++)
                            if (memcmp(&o->vbuf[k], &loc, sizeof loc) == 0) { dup = 1; break; }
                        if (!dup && o->nvbuf < GS_MAX_MEM) o->vbuf[o->nvbuf++] = loc;
                        break;
                    }
                }
            } else if ((w >> 26) == 0x3C && c->nmimg_sites < NMIMG) {
                uint32_t w1 = code[ipc + 1];
                unsigned ssamp = ((w1 >> 21) & 0x1F) * 4, srsrc = ((w1 >> 16) & 0x1F) * 4;
                const char *err = NULL;
                uint32_t t_pc = 0, s_pc = 0;
                int t_direct = 0, s_direct = 0;
                gs_desc_loc tl, sl;
                int found_t = 0, found_s = 0;
                if (srsrc + 7 >= NSGPR || ssamp + 3 >= NSGPR) {
                    err = "registres MIMG hors limites";
                } else {
                    if (cur[srsrc].kind == SG_USER && cur[srsrc].u + 7u < GS_MAX_USER) {
                        for (unsigned k = 0; k < 8; k++)
                            if (cur[srsrc + k].kind != SG_USER || cur[srsrc + k].u != cur[srsrc].u + k) {
                                err = "MIMG : descripteur T# direct partiellement écrasé"; break;
                            }
                        if (!err) {
                            t_direct = 1; found_t = 1;
                            memset(&tl, 0, sizeof tl);
                            tl.lo_sgpr = cur[srsrc].u; tl.is_direct = 1;
                        }
                    } else if (cur[srsrc].kind != SG_LOAD || cur[srsrc].n != 8) {
                        err = "MIMG : descripteur T# non suivable (pas de s_load_dwordx8)";
                    } else {
                        t_pc = cur[srsrc].v;
                        for (unsigned k = 0; k < 8; k++)
                            if (cur[srsrc + k].kind != SG_LOAD || cur[srsrc + k].n != 8 ||
                                cur[srsrc + k].u != k || cur[srsrc + k].v != t_pc) {
                                err = "MIMG : descripteur T# partiellement écrasé ou non dominant"; break;
                            }
                    }
                    if (!err) {
                        if (cur[ssamp].kind == SG_USER && cur[ssamp].u + 3u < GS_MAX_USER) {
                            for (unsigned k = 0; k < 4; k++)
                                if (cur[ssamp + k].kind != SG_USER || cur[ssamp + k].u != cur[ssamp].u + k) {
                                    err = "MIMG : descripteur S# direct partiellement écrasé"; break;
                                }
                            if (!err) {
                                s_direct = 1; found_s = 1;
                                memset(&sl, 0, sizeof sl);
                                sl.lo_sgpr = cur[ssamp].u; sl.is_direct = 1;
                            }
                        } else if (cur[ssamp].kind != SG_LOAD || cur[ssamp].n != 4) err = "MIMG : descripteur S# non suivable (pas de s_load_dwordx4)";
                        else {
                            s_pc = cur[ssamp].v;
                            for (unsigned k = 0; k < 4; k++)
                                if (cur[ssamp + k].kind != SG_LOAD || cur[ssamp + k].n != 4 ||
                                    cur[ssamp + k].u != k || cur[ssamp + k].v != s_pc) {
                                    err = "MIMG : descripteur S# partiellement écrasé ou non dominant"; break;
                                }
                        }
                    }
                }
                if (!err && (!t_direct || !s_direct)) {
                    for (unsigned j = 0; j < nloads; j++) {
                        if (!t_direct && loads[j].pc == t_pc) { tl = loads[j].loc; found_t = 1; }
                        if (!s_direct && loads[j].pc == s_pc) { sl = loads[j].loc; found_s = 1; }
                    }
                    if (!found_t || !found_s) err = "MIMG : base T#/S# non calculable au draw";
                }
                uint8_t binding = 0;
                uint32_t dm = (w >> 3) & 7;
                uint8_t dim3d = (uint8_t)(dm == 2 ? 1 : dm == 3 ? 2 : 0);
                if (!err) {
                    int dup = -1;
                    for (uint32_t j = 0; j < o->nimg; j++) {
                        if (o->img[j].dim3d == dim3d &&
                            memcmp(&o->img[j].t, &tl, sizeof tl) == 0 &&
                            memcmp(&o->img[j].s, &sl, sizeof sl) == 0) {
                            dup = (int)j; break;
                        }
                    }
                    if (dup >= 0) {
                        binding = o->img[dup].binding;
                    } else if (o->nimg < GS_MAX_IMG) {
                        binding = (uint8_t)o->nimg;
                        o->img[o->nimg++] = (gs_img){ tl, sl, binding, dim3d, (uint8_t)c->vs };
                    } else {
                        err = "trop de textures MIMG distinctes (max 16)";
                    }
                }
                c->mimg_sites[c->nmimg_sites++] = (mimg_site){ ipc, binding, err };
            }
            sg_step(cur, code, ipc);
        }
    }
}

static int translate(const uint32_t *code, size_t ndw, unsigned nuser, int vs, gs_out *o)
{
    static uint32_t dec[2048], glo[16384], memfn[4096], body[262144];
    ctx cx, *c = &cx;
    memset(c, 0, sizeof *c);
    c->dec   = (sec){ dec,   0, 2048 };
    c->glo   = (sec){ glo,   0, 16384 };
    c->memfn = (sec){ memfn, 0, 4096 };
    c->body  = (sec){ body,  0, 262144 };
    c->id = 1;
    c->vs = vs;
    c->ubase = vs == 2 ? 8 : 0;
    o->nwords = 0; o->mrt_mask = 0; o->in_mask = 0; o->param_mask = 0; o->err = NULL; o->err_pc = 0; o->err_word = 0; o->uses_mem = 0; o->explicit_vtx = 0; o->nimg = 0; o->nmem = 0; o->nvbuf = 0;

    size_t pc = 0;
    if (nuser > GS_MAX_USER) { c->err = "trop de user SGPR (max 16)"; goto fail; }

    /* Pré-passe : longueurs, cibles de branchement, leaders, fin et usage mémoire. */
    size_t ldr[NBLK], tgt[NBLK], max_t = 0, end_pc = 0;
    unsigned nl = 0, nt = 0;
    int has_mem = 0, has_img = 0, found_end = 0;
    add_leader(ldr, &nl, 0, c);
    while (pc < ndw) {
        size_t len = ilen(code, ndw, pc, c);
        if (!len) goto fail;
        uint32_t w = code[pc];
        if ((w >> 26) == 0x3D || (w >> 26) == 0x38) has_mem = 1;
        if ((w >> 26) == 0x3C) has_img = 1;
        if ((w >> 26) == 0x32 && ((w >> 16) & 3) == 2 && (w & 0xFF) < 2 && ((w >> 10) & 0x3F) < 32)
            c->expl_mask |= 1u << ((w >> 10) & 0x3F);                  /* v_interp_mov P10/P20 */
        if ((w >> 23) == 0x17F) {
            unsigned op = (w >> 16) & 0x7F;
            if (op == 2 || (op >= 4 && op <= 9)) {
                int64_t t = (int64_t)pc + 1 + (int16_t)(w & 0xFFFF);
                if (t < 0 || (size_t)t >= ndw) { c->err = "cible de branchement hors bornes"; goto fail; }
                size_t tu = (size_t)t;
                if (tu > max_t) max_t = tu;
                add_leader(tgt, &nt, tu, c);
                add_leader(ldr, &nl, tu, c);
                add_leader(ldr, &nl, pc + len, c);
                if (c->err) goto fail;
            } else if (op == 1) {
                if (pc >= max_t) { end_pc = pc; found_end = 1; break; }
                add_leader(ldr, &nl, pc + len, c);
                if (c->err) goto fail;
            }
        }
        pc += len;
    }
    if (!found_end) { c->err = "fin du code sans s_endpgm"; goto fail; }

    /* Garde les leaders <= end_pc et trie par pc croissant. */
    unsigned nblk = 0;
    for (unsigned i = 0; i < nl; i++) if (ldr[i] <= end_pc) ldr[nblk++] = ldr[i];
    for (unsigned i = 1; i < nblk; i++) {
        size_t v = ldr[i]; unsigned j = i;
        while (j > 0 && ldr[j - 1] > v) { ldr[j] = ldr[j - 1]; j--; }
        ldr[j] = v;
    }
    /* Vérifie que chaque cible est un début d'instruction (donc dans ldr). */
    for (unsigned i = 0; i < nt; i++) {
        if (find_blk(ldr, nblk, tgt[i]) >= nblk) {
            pc = tgt[i]; c->err = "branchement au milieu d'une instruction"; goto fail;
        }
    }
    if (has_img || has_mem) analyze_mimg(c, code, ndw, nuser, ldr, nblk, end_pc, o);

    c->glsl = nid(c);
    c->fn = nid(c);
    c->t_void = nid(c); ins(c, &c->glo, OpTypeVoid, 1, c->t_void);
    c->t_fn = nid(c);   ins(c, &c->glo, OpTypeFunction, 2, c->t_fn, c->t_void);
    c->t_bool = nid(c); ins(c, &c->glo, OpTypeBool, 1, c->t_bool);
    c->t_u32 = nid(c);  ins(c, &c->glo, OpTypeInt, 3, c->t_u32, 32u, 0u);
    c->t_f32 = nid(c);  ins(c, &c->glo, OpTypeFloat, 2, c->t_f32, 32u);
    c->t_v4 = nid(c);   ins(c, &c->glo, OpTypeVector, 3, c->t_v4, c->t_f32, 4u);
    c->t_v2 = nid(c);   ins(c, &c->glo, OpTypeVector, 3, c->t_v2, c->t_f32, 2u);
    c->p_pu = nid(c);   ins(c, &c->glo, OpTypePointer, 3, c->p_pu, (uint32_t)SC_Private, c->t_u32);
    c->p_ov4 = nid(c);  ins(c, &c->glo, OpTypePointer, 3, c->p_ov4, (uint32_t)SC_Output, c->t_v4);
    if (nuser) pc_init(c);

    uint32_t lbl_e = nid(c), lbl_h = nid(c), lbl_s = nid(c), lbl_sm = nid(c), lbl_c = nid(c), lbl_m = nid(c);
    uint32_t lbl_b[NBLK];
    for (unsigned i = 0; i < nblk; i++) lbl_b[i] = nid(c);

    /* Bloc E (entrée) */
    ins(c, &c->body, OpFunction, 4, c->t_void, c->fn, 0u, c->t_fn);
    ins(c, &c->body, OpLabel, 1, lbl_e);
    ins(c, &c->body, OpStore, 2, regvar(c, &c->sgpr[126]), KU(~0u));
    for (unsigned i = 0; i < nuser; i++) {
        uint32_t k0 = KU(0), ki = KU(i), p = nid(c);
        ins(c, &c->body, OpAccessChain, 5, c->p_pcu, p, c->pcvar, k0, ki);
        put_s(c, c->ubase + i, ld(c, p));
    }
    if (vs) {                                   /* v0 (VS) / v5 (NGG) = indice du sommet */
        uint32_t piu = nid(c);
        ins(c, &c->glo, OpTypePointer, 3, piu, (uint32_t)SC_Input, c->t_u32);
        c->vidx = nid(c);
        ins(c, &c->glo, OpVariable, 3, piu, c->vidx, (uint32_t)SC_Input);
        ins(c, &c->dec, OpDecorate, 3, c->vidx, (uint32_t)DEC_BuiltIn, 42u); /* VertexIndex */
        if (vs == 2) {
            /* NGG, une invocation par sommet : vague 0, 1 thread ES et 1 thread GS
             * (s3 = 0x101), s2 = 0 (pas d'ordre de vague), v0 = 0. */
            c->iidx = nid(c);
            ins(c, &c->glo, OpVariable, 3, piu, c->iidx, (uint32_t)SC_Input);
            ins(c, &c->dec, OpDecorate, 3, c->iidx, (uint32_t)DEC_BuiltIn, 43u); /* InstanceIndex */
            put_s(c, 2, KU(0));
            put_s(c, 3, KU(0x101));
            put_v(c, 0, KU(0));
            put_v(c, 5, ld(c, c->vidx));
            put_v(c, 8, ld(c, c->iidx));
        } else
            put_v(c, 0, ld(c, c->vidx));
    }
    if (has_mem) mem_init(c);
    ins(c, &c->body, OpStore, 2, regvar(c, &c->blkvar), KU(0));
    ins(c, &c->body, OpStore, 2, regvar(c, &c->itervar), KU(0));
    ins(c, &c->body, OpBranch, 1, lbl_h);

    /* Bloc H (en-tête de boucle) */
    ins(c, &c->body, OpLabel, 1, lbl_h);
    ins(c, &c->body, OpLoopMerge, 3, lbl_m, lbl_c, 0u);
    ins(c, &c->body, OpBranch, 1, lbl_s);

    /* Bloc S (switch sur blk) */
    ins(c, &c->body, OpLabel, 1, lbl_s);
    uint32_t bval = ld(c, regvar(c, &c->blkvar));
    ins(c, &c->body, OpSelectionMerge, 2, lbl_sm, 0u);
    emit_switch(c, bval, lbl_sm, lbl_b, nblk);

    /* Blocs L_i */
    if (nblk > 1) c->masked = 1;
    for (unsigned bi = 0; bi < nblk; bi++) {
        ins(c, &c->body, OpLabel, 1, lbl_b[bi]);
        size_t b_end = (bi + 1 < nblk) ? ldr[bi + 1] : end_pc + 1;
        pc = ldr[bi];
        int br_done = 0;
        while (pc < b_end) {
            size_t ipc = pc;
            if (emit_insn(c, code, ndw, &pc, o, ldr, nblk, bi, lbl_sm, &br_done)) {
                pc = ipc; goto fail;
            }
            if (c->err) { pc = ipc; goto fail; }
        }
        if (!br_done) {
            ins(c, &c->body, OpStore, 2, regvar(c, &c->blkvar), KU(bi + 1 < nblk ? bi + 1 : NBLK));
            ins(c, &c->body, OpBranch, 1, lbl_sm);
        }
    }
    if (vs && !c->outv[12]) { pc = end_pc; c->err = "VS sans exp pos0"; goto fail; }

    /* Bloc SM -> C -> (M | H) */
    ins(c, &c->body, OpLabel, 1, lbl_sm);
    ins(c, &c->body, OpBranch, 1, lbl_c);

    ins(c, &c->body, OpLabel, 1, lbl_c);
    uint32_t it = bin(c, OpIAdd, c->t_u32, ld(c, regvar(c, &c->itervar)), KU(1));
    ins(c, &c->body, OpStore, 2, regvar(c, &c->itervar), it);
    uint32_t b2 = ld(c, regvar(c, &c->blkvar));
    uint32_t done = bin(c, OpIEqual, c->t_bool, b2, KU(NBLK));
    uint32_t over = bin(c, OpUGreaterThan, c->t_bool, it, KU(65536u));
    uint32_t stop = bin(c, OpLogicalOr, c->t_bool, done, over);
    ins(c, &c->body, OpBranchConditional, 3, stop, lbl_m, lbl_h);

    /* Bloc M (sortie) */
    ins(c, &c->body, OpLabel, 1, lbl_m);
    ins(c, &c->body, OpReturn, 0);
    ins(c, &c->body, OpFunctionEnd, 0);
    if (c->full) { c->err = "shader trop long pour le tampon SPIR-V"; goto fail; }

    /* Assemblage : en-tête, préambule, décorations, globales, fonction. */
    uint32_t *w = o->spv, nm[4];
    size_t n = 0, ln = pack(nm, "main"), nif = 0;
    uint32_t iface[97], gl[5];
    size_t lg = pack(gl, "GLSL.std.450");
    uint32_t ax[12];
    size_t la = c->amdx ? pack(ax, "SPV_AMD_shader_explicit_vertex_parameter") : 0;
    for (unsigned i = 0; i < 64; i++) if (c->outv[i]) iface[nif++] = c->outv[i];
    for (unsigned i = 0; i < 32; i++) if (c->inp[i]) iface[nif++] = c->inp[i];
    if (c->vidx) iface[nif++] = c->vidx;
    if (c->iidx) iface[nif++] = c->iidx;
    size_t need = 5 + 2 + (c->img_q ? 2 : 0) + 2 + lg + (la ? 2 * (1 + la) + 1 : 0) + 3 + 3 + ln + nif + (vs ? 0 : 3) + c->dec.n + c->glo.n + c->memfn.n + c->body.n;
    if (need > GS_MAX_WORDS) { c->err = "shader trop long pour le tampon SPIR-V"; goto fail; }
    w[n++] = 0x07230203; w[n++] = 0x00010000; w[n++] = 0; w[n++] = c->id; w[n++] = 0;
    w[n++] = (2u << 16) | OpCapability; w[n++] = 1;                     /* Shader */
    if (c->img_q) { w[n++] = (2u << 16) | OpCapability; w[n++] = 50; }  /* ImageQuery */
    if (la) { w[n++] = (uint32_t)(1 + la) << 16 | OpExtension; memcpy(w + n, ax, la * 4); n += la; }
    w[n++] = (uint32_t)(2 + lg) << 16 | OpExtInstImport; w[n++] = c->glsl;
    memcpy(w + n, gl, lg * 4); n += lg;
    if (la) { w[n++] = (uint32_t)(2 + la) << 16 | OpExtInstImport; w[n++] = c->amdx; memcpy(w + n, ax, la * 4); n += la; }
    w[n++] = (3u << 16) | OpMemoryModel; w[n++] = 0; w[n++] = 1;      /* Logical GLSL450 */
    w[n++] = (uint32_t)(3 + ln + nif) << 16 | OpEntryPoint; w[n++] = vs ? 0 : 4; w[n++] = c->fn; /* Vertex / Fragment */
    memcpy(w + n, nm, ln * 4); n += ln;
    memcpy(w + n, iface, nif * 4); n += nif;
    if (!vs) { w[n++] = (3u << 16) | OpExecutionMode; w[n++] = c->fn; w[n++] = 7; } /* OriginUpperLeft */
    memcpy(w + n, dec, c->dec.n * 4);     n += c->dec.n;
    memcpy(w + n, glo, c->glo.n * 4);     n += c->glo.n;
    memcpy(w + n, memfn, c->memfn.n * 4); n += c->memfn.n;
    memcpy(w + n, body, c->body.n * 4);   n += c->body.n;
    o->nwords = n;
    o->uses_mem = c->memvar != 0;
    return 0;

fail:
    o->err = c->err ? c->err : "erreur interne";
    o->err_pc = pc;
    o->err_word = pc < ndw ? code[pc] : 0;
    o->mrt_mask = o->in_mask = o->param_mask = o->uses_mem = o->explicit_vtx = o->nimg = o->nmem = o->nvbuf = 0;
    return -1;
}

int gs_translate_ps(const uint32_t *code, size_t ndw, unsigned nuser, gs_out *o)
{ return translate(code, ndw, nuser, 0, o); }

int gs_translate_vs(const uint32_t *code, size_t ndw, unsigned nuser, gs_out *o)
{ return translate(code, ndw, nuser, 1, o); }

int gs_translate_ngg(const uint32_t *code, size_t ndw, unsigned nuser, gs_out *o)
{ return translate(code, ndw, nuser, 2, o); }

/* Triangle plein écran : x = (i<<1 & 2)*2-1, y = (i & 2)*2-1 → (-1,-1) (3,-1) (-1,3). */
static const uint32_t fs_vs[] = {
    0x07230203u, 0x00010000u, 0, 28, 0,
    2u << 16 | 17, 1,                                   /* Capability Shader */
    3u << 16 | 14, 0, 1,                                /* MemoryModel Logical GLSL450 */
    7u << 16 | 15, 0, 15, 0x6E69616Du, 0, 7, 9,         /* EntryPoint Vertex %15 "main" %7 %9 */
    4u << 16 | 71, 7, 11, 42,                           /* %7 BuiltIn VertexIndex */
    4u << 16 | 71, 9, 11, 0,                            /* %9 BuiltIn Position */
    2u << 16 | 19, 1,                                   /* void */
    3u << 16 | 33, 2, 1,                                /* fn void() */
    4u << 16 | 21, 3, 32, 1,                            /* int */
    3u << 16 | 22, 4, 32,                               /* float */
    4u << 16 | 23, 5, 4, 4,                             /* vec4 */
    4u << 16 | 32, 6, 1, 3,                             /* Input int* */
    4u << 16 | 59, 6, 7, 1,
    4u << 16 | 32, 8, 3, 5,                             /* Output vec4* */
    4u << 16 | 59, 8, 9, 3,
    4u << 16 | 43, 3, 10, 1,
    4u << 16 | 43, 3, 11, 2,
    4u << 16 | 43, 4, 12, 0x40000000u,                  /* 2.0 */
    4u << 16 | 43, 4, 13, 0x3f800000u,                  /* 1.0 */
    4u << 16 | 43, 4, 14, 0,                            /* 0.0 */
    5u << 16 | 54, 1, 15, 0, 2,
    2u << 16 | 248, 16,
    4u << 16 | 61, 3, 17, 7,                            /* i */
    5u << 16 | 196, 3, 18, 17, 10,                      /* i << 1 */
    5u << 16 | 199, 3, 19, 18, 11,                      /* & 2 */
    5u << 16 | 199, 3, 20, 17, 11,                      /* i & 2 */
    4u << 16 | 111, 4, 21, 19,
    4u << 16 | 111, 4, 22, 20,
    5u << 16 | 133, 4, 23, 21, 12,
    5u << 16 | 131, 4, 24, 23, 13,
    5u << 16 | 133, 4, 25, 22, 12,
    5u << 16 | 131, 4, 26, 25, 13,
    7u << 16 | 80, 5, 27, 24, 26, 14, 13,
    3u << 16 | 62, 9, 27,
    1u << 16 | 253,
    1u << 16 | 56,
};

const uint32_t *gs_fullscreen_vs(size_t *nwords)
{
    *nwords = sizeof fs_vs / sizeof *fs_vs;
    return fs_vs;
}
