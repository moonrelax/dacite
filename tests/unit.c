/* Tests unitaires hôte : SHA-1 (vecteurs FIPS 180), NID, lecteur PM4 et
 * traducteur de shaders RDNA2 -> SPIR-V. */
#include "sha1.h"
#include "nid.h"
#include "gpu_pm4.h"
#include "gpu_shader.h"
#include "gpu_tile.h"
#include <stdio.h>
#include <string.h>

static int fails;
static void check(int ok, const char *what) { printf("  %-40s %s\n", what, ok ? "OK" : "ÉCHEC"); fails += !ok; }

#define LO(p) ((uint32_t)(uintptr_t)(p))
#define HI(p) ((uint32_t)((uint64_t)(uintptr_t)(p) >> 32))

static pm4_state st;

static uint32_t eop_calls, eop_last_id;
static void test_on_eop(void *ctx, uint32_t id) { (void)ctx; eop_calls++; eop_last_id = id; }

static void test_pm4(void)
{
    /* WRITE_DATA, DST_SEL=5 (mémoire) : deux dwords. */
    static uint32_t mem[2];
    uint32_t wd[] = { PM4_TYPE3(0x37, 5), 5u << 8, LO(mem), HI(mem), 0x11111111u, 0x22222222u };
    pm4_init(&st);
    check(pm4_exec(&st, wd, 6) == 0 && mem[0] == 0x11111111u && mem[1] == 0x22222222u
          && st.mem_writes == 2, "PM4 WRITE_DATA -> mémoire");

    /* SET_CONTEXT_REG : deux registres à partir de l'offset 0x10. */
    uint32_t sc[] = { PM4_TYPE3(0x69, 3), 0x10, 0xAAAAu, 0xBBBBu };
    pm4_init(&st);
    check(pm4_exec(&st, sc, 4) == 0 && st.context[0x10] == 0xAAAAu && st.context[0x11] == 0xBBBBu
          && st.reg_writes == 2, "PM4 SET_CONTEXT_REG (ombre)");

    /* INDIRECT_BUFFER contenant un DRAW_INDEX_AUTO. */
    static uint32_t ib[] = { PM4_TYPE3(0x2D, 2), 3, 2 };
    uint32_t ibp[] = { PM4_TYPE3(0x3F, 3), LO(ib), HI(ib), 3 };
    pm4_init(&st);
    check(pm4_exec(&st, ibp, 4) == 0 && st.ibs == 1 && st.draws == 1, "PM4 IB + draw (compté)");

    /* RELEASE_MEM, DATA_SEL=2 : écriture 64 bits. */
    static uint64_t fence;
    uint32_t rm[] = { PM4_TYPE3(0x49, 7), 0, 2u << 29, LO(&fence), HI(&fence), 0xDEADBEEFu, 0x12345678u, 0 };
    pm4_init(&st);
    eop_calls = 0; eop_last_id = 99;
    st.on_eop = test_on_eop;
    check(pm4_exec(&st, rm, 8) == 0 && fence == 0x12345678DEADBEEFull && st.fences == 1 && eop_calls == 0,
          "PM4 RELEASE_MEM 64 bits");

    /* RELEASE_MEM avec INT_SEL=3 : déclenche on_eop avec INT_CTXID. */
    uint32_t rmi[] = { PM4_TYPE3(0x49, 7), 0, (2u << 29) | (3u << 24), LO(&fence), HI(&fence), 1, 0, 7 };
    pm4_init(&st);
    eop_calls = 0; eop_last_id = 0;
    st.on_eop = test_on_eop;
    check(pm4_exec(&st, rmi, 8) == 0 && eop_calls == 1 && eop_last_id == 7,
          "PM4 RELEASE_MEM INT_SEL -> on_eop");

    /* Paquet tronqué : l'en-tête annonce 5 dwords, il n'y en a que 2. */
    uint32_t tr[] = { PM4_TYPE3(0x37, 5), 5u << 8, LO(mem) };
    pm4_init(&st);
    check(pm4_exec(&st, tr, 3) == -1 && st.errors == 1, "PM4 paquet tronqué -> -1");

    /* WAIT_REG_MEM en mémoire, fonction « égal », condition fausse, un seul essai. */
    static uint32_t flag = 1;
    uint32_t wr[] = { PM4_TYPE3(0x3C, 6), 3u | (1u << 4), LO(&flag), HI(&flag), 2, 0xFFFFFFFFu, 4 };
    pm4_init(&st);
    st.wait_timeout_ns = 0;
    check(pm4_exec(&st, wr, 7) == 0 && st.waits == 1 && st.wait_timeouts == 1,
          "PM4 WAIT_REG_MEM (délai nul)");
}


static gs_out so;

/* Pixel shader en ligne droite (encodages gfx10.3 vérifiés avec llvm-mc). */
static const uint32_t ps_ok[] = {
    0xbe8403f2,             /* s_mov_b32 s4, 1.0 */
    0x80050100,             /* s_add_u32 s5, s0, s1 */
    0x87068f00,             /* s_and_b32 s6, s0, 15 */
    0x7e000200,             /* v_mov_b32 v0, s0 */
    0x7e0202f2,             /* v_mov_b32 v1, 1.0 */
    0x7e040c01,             /* v_cvt_f32_u32 v2, s1 */
    0x06040300,             /* v_add_f32 v2, v0, v1 */
    0x100402f0,             /* v_mul_f32 v2, 0.5, v1 */
    0x56040300,             /* v_fmac_f32 v2, v0, v1 */
    0xd54b0403, 0x440a0300, /* v_fma_f32 v3, v0, -v1, |v2| */
    0xd5080003, 0x22000500, /* v_mul_f32_e64 v3, -v0, s2 */
    0x060402ff, 0x40400000, /* v_add_f32 v2, 3.0 (littéral), v1 */
    0xbf8c0000,             /* s_waitcnt 0 */
    0xbf800000,             /* s_nop 0 */
    0xf800180f, 0x03020100, /* exp mrt0 v0, v1, v2, v3 done vm */
    0xf8000015, 0x00000200, /* exp mrt1 v0, off, v2, off */
    0xf8000890, 0x00000000, /* exp null off, off, off, off */
    0xbf810000,             /* s_endpgm */
};

static int rejects(const uint32_t *code, size_t n, size_t pc)
{
    return gs_translate_ps(code, n, 4, &so) == -1 && so.err && so.err_pc == pc;
}

static void test_shader(const char *spv_path)
{
    int rc = gs_translate_ps(ps_ok, sizeof ps_ok / 4, 4, &so);
    if (rc) printf("  erreur : %s (pc %zu, 0x%08x)\n", so.err, so.err_pc, so.err_word);
    check(rc == 0 && so.spv[0] == 0x07230203u && so.mrt_mask == 3 && so.nwords > 20,
          "shader PS -> SPIR-V (mrt0+mrt1)");
    if (rc == 0 && spv_path) {
        FILE *f = fopen(spv_path, "wb");
        check(f && fwrite(so.spv, 4, so.nwords, f) == so.nwords && fclose(f) == 0,
              "SPIR-V écrit pour spirv-val");
    }
    static const uint32_t br[]  = { 0xbf800000, 0xbf840000, 0xbf810000 };  /* s_cbranch_scc0 */
    check(gs_translate_ps(br, 3, 0, &so) == 0 && so.nwords > 20, "shader : branche (s_cbranch_scc0)");
    static const uint32_t itp[] = { 0xc80a0403, 0xbf810000 };              /* v_interp_mov vsrc 3 */
    check(rejects(itp, 2, 0), "shader : v_interp_mov vsrc invalide refusé (pc 0)");
    static const uint32_t mix[] = { 0xc8080400, 0xc80a0400, 0xbf810000 };  /* p1 puis mov p10 attr1 */
    check(rejects(mix, 3, 1), "shader : attr à la fois interpolé et par sommet refusé (pc 1)");
    static const uint32_t ne[]  = { 0x7e000200 };                           /* pas de s_endpgm */
    check(rejects(ne, 1, 1), "shader : s_endpgm manquant refusé");
    static const uint32_t cp[]  = { 0xbf800000, 0xf8000403, 0x00000100, 0xbf810000 }; /* compr */
    check(gs_translate_ps(cp, 4, 0, &so) == 0 && so.mrt_mask == 1, "shader : exp compressé (mrt0)");
    static const uint32_t tr[]  = { 0xd54b0403 };                            /* VOP3 tronqué */
    check(rejects(tr, 1, 0), "shader : instruction tronquée refusée");
}

/* VS : triangle couvrant tout l'écran à partir de v0 = indice de sommet,
 * exp pos0 + param0 (u, v). PS : interpolation de attr0.xy -> mrt0. */
static const uint32_t vs_tri[] = {
    0x36020081, 0x2c040081, 0x7e020d01, 0x7e040d02, /* and, lshrrev, cvt x2 */
    0x100602f6, 0x060606f3, 0x100804f6, 0x060808f3, /* x,y = 4*t - 1 */
    0x7e0a0280, 0x7e0c02f2,                         /* v5 = 0, v6 = 1.0 */
    0xf80008cf, 0x06050403,                         /* exp pos0 done */
    0xf800020f, 0x06050201,                         /* exp param0 */
    0xbf810000,
};
static const uint32_t ps_itp[] = {
    0xc8080000, 0xc8090001, 0xc80c0100, 0xc80d0101, /* v_interp_p1/p2 x, y */
    0x7e080280, 0x7e0a02f2,
    0xf800180f, 0x05040302,                         /* exp mrt0 done vm */
    0xbf810000,
};

/* PS : v_interp_mov p10/p20/p0 sur attr1 (valeurs brutes des sommets 1, 2, 0). */
static const uint32_t ps_expl[] = {
    0xc80a0400, 0xc80e0501, 0xc8120602,             /* mov v2 p10 .x, v3 p20 .y, v4 p0 .z */
    0x7e0a02f2,                                     /* v5 = 1.0 */
    0xf800180f, 0x05040302,                         /* exp mrt0 done vm */
    0xbf810000,
};

static void dump(const char *path, const uint32_t *w, size_t n, const char *what)
{
    if (!path) return;
    FILE *f = fopen(path, "wb");
    check(f && fwrite(w, 4, n, f) == n && fclose(f) == 0, what);
}

static void test_vs_interp(const char *vs_path, const char *itp_path, const char *expl_path)
{
    int rc = gs_translate_vs(vs_tri, sizeof vs_tri / 4, 0, &so);
    if (rc) printf("  erreur : %s (pc %zu, 0x%08x)\n", so.err, so.err_pc, so.err_word);
    check(rc == 0 && so.param_mask == 1 && so.mrt_mask == 0, "shader VS -> SPIR-V (pos0 + param0)");
    if (rc == 0) dump(vs_path, so.spv, so.nwords, "VS traduit écrit pour spirv-val");
    rc = gs_translate_ps(ps_itp, sizeof ps_itp / 4, 0, &so);
    if (rc) printf("  erreur : %s (pc %zu, 0x%08x)\n", so.err, so.err_pc, so.err_word);
    check(rc == 0 && so.in_mask == 1 && so.mrt_mask == 1, "shader PS interpolé -> SPIR-V (attr0)");
    if (rc == 0) dump(itp_path, so.spv, so.nwords, "PS interpolé écrit pour spirv-val");
    rc = gs_translate_ps(ps_expl, sizeof ps_expl / 4, 0, &so);
    if (rc) printf("  erreur : %s (pc %zu, 0x%08x)\n", so.err, so.err_pc, so.err_word);
    check(rc == 0 && so.in_mask == 2 && so.explicit_vtx, "shader PS v_interp_mov p10/p20 -> InterpolateAtVertexAMD");
    if (rc == 0) dump(expl_path, so.spv, so.nwords, "PS sommets explicites écrit pour spirv-val");
    rc = gs_translate_vs(ps_itp, sizeof ps_itp / 4, 0, &so);
    check(rc == -1 && so.err_pc == 0, "shader : interpolation dans un VS refusée");
}

/* PS mémoire : s_load_dwordx2 (pointeur s[0:1]), s_buffer_load_dword et
 * buffer_load_dword (V# s[4:7]), dont un hors num_records -> 0. */
static const uint32_t ps_mem[] = {
    0xf4040200, 0xfa000000,                         /* s_load_dwordx2 s[8:9], s[0:1], 0 */
    0xf4200302, 0xfa000010,                         /* s_buffer_load_dword s12, s[4:7], 0x10 */
    0xe0300014, 0x80010000,                         /* buffer_load_dword v0, off, s[4:7], 0 offset:20 */
    0xe0300fa0, 0x80010400,                         /* buffer_load_dword v4, ... offset:4000 */
    0xbf8c0070,                                     /* s_waitcnt */
    0x7e020208, 0x7e040209, 0x06060c0c,             /* v1 = s8, v2 = s9, v3 = s12 + v4 */
    0xf800180f, 0x00030201,                         /* exp mrt0 v1, v2, v3, v0 done vm */
    0xbf810000,
};

static void test_mem(const char *path)
{
    int rc = gs_translate_ps(ps_mem, sizeof ps_mem / 4, 8, &so);
    if (rc) printf("  erreur : %s (pc %zu, 0x%08x)\n", so.err, so.err_pc, so.err_word);
    check(rc == 0 && so.uses_mem && so.mrt_mask == 1, "shader PS SMEM + MUBUF -> SPIR-V");
    if (rc == 0) dump(path, so.spv, so.nwords, "PS mémoire écrit pour spirv-val");
    check(gs_translate_ps(ps_itp, sizeof ps_itp / 4, 0, &so) == 0 && !so.uses_mem, "PS sans lecture : uses_mem = 0");
    static const uint32_t st[] = { 0xe0700000, 0x80010000, 0xbf810000 }; /* buffer_store_dword */
    check(rejects(st, 3, 0), "shader : buffer_store refusé (pc 0)");
}

/* PS MIMG : s_load_dwordx8 + s_load_dwordx4 + image_sample + exp + s_endpgm. */
static const uint32_t ps_mimg[] = {
    0xf40c0200, 0xfa000030,                         /* s_load_dwordx8 s[8:15], s[0:1], 0x30 */
    0xf4080100, 0xfa000050,                         /* s_load_dwordx4 s[4:7], s[0:1], 0x50 */
    0xbf8cc07f,                                     /* s_waitcnt lgkmcnt(0) */
    0xf0800f08, 0x00220002,                         /* image_sample v[0:3], v[2:3], s[8:15], s[4:7] dmask:0xf dim:2D */
    0xbf8c3f70,                                     /* s_waitcnt vmcnt(0) */
    0xf800180f, 0x03020100,                         /* exp mrt0 v0, v1, v2, v3 done vm */
    0xbf810000,                                     /* s_endpgm */
};

static void test_mimg(const char *path)
{
    int rc = gs_translate_ps(ps_mimg, sizeof ps_mimg / 4, 2, &so);
    if (rc) printf("  erreur : %s (pc %zu, 0x%08x)\n", so.err, so.err_pc, so.err_word);
    check(rc == 0 && so.nimg == 1 && so.img[0].t.off == 0x30 && so.img[0].s.off == 0x50 &&
          so.img[0].t.lo_sgpr == 0 && !so.img[0].t.hi_is_const && so.img[0].t.hi_sgpr == 1 &&
          so.mrt_mask == 1, "shader PS MIMG image_sample -> SPIR-V (nimg == 1)");
    if (rc == 0) dump(path, so.spv, so.nwords, "PS MIMG écrit pour spirv-val");

    /* MIMG avec T# non suivable (pas de s_load_dwordx8) refusé au pc 2. */
    static const uint32_t bad_t[] = {
        0xf4080100, 0xfa000050,                     /* s_load_dwordx4 s[4:7], s[0:1], 0x50 */
        0xf0800f08, 0x00220002,                     /* image_sample ... s[8:15], s[4:7] */
        0xbf810000,
    };
    check(rejects(bad_t, sizeof bad_t / 4, 2), "shader : MIMG T# non suivable refusé (pc 2)");

    /* MIMG avec tfe=1 refusé au pc 5. */
    static const uint32_t bad_tfe[] = {
        0xf40c0200, 0xfa000030,                     /* s_load_dwordx8 s[8:15], s[0:1], 0x30 */
        0xf4080100, 0xfa000050,                     /* s_load_dwordx4 s[4:7], s[0:1], 0x50 */
        0xbf8cc07f,
        0xf0810f08, 0x00220002,                     /* image_sample ... tfe=1 */
        0xbf810000,
    };
    check(rejects(bad_tfe, sizeof bad_tfe / 4, 5), "shader : MIMG tfe=1 refusé (pc 5)");
}

static void test_tile(void)
{
    /* 64KB_R_X 8 bpp : quelques texels de l'équation dérivée, puis bijection
     * sur un bloc entier (aucune collision, 65536 offsets distincts). */
    check(gt_64kb_r_x_8bpp(1, 0, 256) == 1 && gt_64kb_r_x_8bpp(0, 1, 256) == 16 &&
          gt_64kb_r_x_8bpp(0, 2, 256) == 8 && gt_64kb_r_x_8bpp(8, 0, 256) == 0x140 &&
          gt_64kb_r_x_8bpp(0, 8, 256) == 0x100 && gt_64kb_r_x_8bpp(255, 255, 256) == 0xF0FF,
          "64KB_R_X 8 bpp : texels de référence");
    check(gt_64kb_r_x_8bpp(256, 0, 2048) == 65536 && gt_64kb_r_x_8bpp(0, 256, 2048) == 8 * 65536 &&
          gt_64kb_size(2048, 679) == 1572864, "64KB_R_X 8 bpp : ordre des blocs");
    static uint8_t seen[65536];
    int ok = 1;
    for (uint32_t y = 0; y < 256; y++)
        for (uint32_t x = 0; x < 256; x++) {
            uint64_t o = gt_64kb_r_x_8bpp(x, y, 256);
            if (o >= 65536 || seen[o]++) ok = 0;
        }
    check(ok, "64KB_R_X 8 bpp : bijection sur un bloc");
    check(gt_64kb_r_x_32bpp(1, 0, 128) == 4 && gt_64kb_r_x_32bpp(0, 1, 128) == 16 &&
          gt_64kb_r_x_32bpp(4, 0, 128) == 0x80 && gt_64kb_r_x_32bpp(0, 8, 128) == 0x1100 &&
          gt_64kb_r_x_32bpp(128, 0, 512) == 65536 && gt_64kb_r_x_32bpp(0, 128, 512) == 4 * 65536 &&
          gt_64kb_size_32bpp(480, 270) == 12 * 65536, "64KB_R_X 32 bpp : texels de référence et blocs");
    memset(seen, 0, sizeof seen);
    ok = 1;
    for (uint32_t y = 0; y < 128; y++)
        for (uint32_t x = 0; x < 128; x++) {
            uint64_t o = gt_64kb_r_x_32bpp(x, y, 128);
            if (o >= 65536 || (o & 3) || seen[o]++) ok = 0;
        }
    check(ok, "64KB_R_X 32 bpp : bijection sur un bloc");
}

static void hex(const uint8_t *d, char *o) { for (int i = 0; i < 20; i++) sprintf(o + 2 * i, "%02x", d[i]); }

int main(int argc, char **argv)
{
    uint8_t d[20]; char h[41];
    sha1("abc", 3, d); hex(d, h);
    check(!strcmp(h, "a9993e364706816aba3e25717850c26c9cd0d89d"), "sha1(\"abc\")");
    sha1("", 0, d); hex(d, h);
    check(!strcmp(h, "da39a3ee5e6b4b0d3255bfef95601890afd80709"), "sha1(\"\")");
    const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha1(m, strlen(m), d); hex(d, h);
    check(!strcmp(h, "84983e441c3bd26ebaae4aa1f95129e5e54670f1"), "sha1(448 bits)");
    sha1_ctx c; sha1_init(&c);
    for (int i = 0; i < 1000000; i++) sha1_update(&c, "a", 1);
    sha1_final(&c, d); hex(d, h);
    check(!strcmp(h, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"), "sha1(10^6 x 'a') incrémental");

    char n[12];
    nid_of("printf", n);
    check(!strcmp(n, "hcuQgD53UxM"), "NID(printf) = hcuQgD53UxM");
    uint64_t v = 0;
    check(nid_decode(n, &v) && v == nid_hash("printf"), "NID aller-retour");
    uint32_t s = 0;
    check(nid_decode_small("B", 1, &s) && s == 1, "id de bibliothèque \"B\" = 1");
    test_pm4();
    test_shader(argc > 1 ? argv[1] : NULL);
    size_t nvs; const uint32_t *vs = gs_fullscreen_vs(&nvs);
    check(vs[0] == 0x07230203u && nvs > 50, "VS plein écran intégré");
    dump(argc > 2 ? argv[2] : NULL, vs, nvs, "VS plein écran écrit pour spirv-val");
    test_vs_interp(argc > 3 ? argv[3] : NULL, argc > 4 ? argv[4] : NULL, argc > 6 ? argv[6] : NULL);
    test_mem(argc > 5 ? argv[5] : NULL);
    test_mimg(argc > 7 ? argv[7] : NULL);
    test_tile();
    return fails != 0;
}
