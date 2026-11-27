/* Traducteur de shaders RDNA2 (gfx10.3, format public AMD) -> SPIR-V.
 *
 * Module pur (libc seulement), testable sur l'hôte, sans allocation.
 * Gérés : VS classique, VS NGG (programme ES/GS fusionné, une invocation par
 * sommet) et PS. ALU scalaire (SOP1/SOP2/SOPC/SOPK, sous-ensemble), ALU
 * vectorielle (VOP1/VOP2/VOPC/VOP3, sous-ensemble, abs/neg en VOP3, dont
 * v_bfe_u32/i32 et v_bfi_b32), SOP2 64 bits (s_and/or/xor/andn2_b64...),
 * VOP3P v_fma_mix_f32/lo/hi,
 * constantes en ligne et littérales, branches (s_branch, s_cbranch_*), EXEC
 * (masquage des écritures VGPR), SCC et VCC. `exp mrt0..7` (PS), `exp pos0` /
 * `exp param0..31` (VS), v_interp_p1/p2 (PS, attribut N lu à la Location N).
 * Les user SGPR viennent d'un bloc de push constants (16 x u32, offset 0 pour
 * le PS, 64 pour le VS) : s0.. en VS/PS, s8.. en NGG. Les écritures de m0 sont
 * ignorées, s_waitcnt* est un no-op.
 *
 * NGG (approximation documentée) : s2 = 0, s3 = 0x101 (1 thread ES, 1 thread
 * GS), v5 = gl_VertexIndex, v8 = gl_InstanceIndex, v0 = 0. s_sendmsg
 * GS_ALLOC_REQ est sans objet et `exp prim` est ignoré : l'assemblage des
 * primitives est fait par Vulkan (liste de triangles), pas par le shader.
 *
 * Mémoire : s_load_dword(x2..x16), s_buffer_load_dword(x2..x16) (num_records
 * ignoré), buffer_load_dword(x2..x4) et buffer_load_format_x (lu en 32 bits bruts,
 * offen/idxen, hors limites -> 0). Les lectures passent par une fenêtre de
 * mémoire invitée : SSBO set 0 binding 0 (tableau de u32), dont l'adresse de
 * base (32 bits bas) est au push constant d'offset 128. Hors fenêtre -> 0.
 * gs_out.mem rapporte d'où viennent les 32 bits bas/hauts de la base de chaque
 * lecture scalaire (user SGPR, ou constante posée par s_movk/s_mov dans le
 * shader) : l'hôte place la fenêtre à partir de ces bases. Les lectures dont la
 * base n'est pas localisable (pointeur relu en mémoire, ...) n'y figurent pas.
 * gs_out.vbuf rapporte où sont les V# (4 dwords) des buffer_load chargés par
 * s_load_dwordx4 : l'hôte lit leur base pour que la fenêtre couvre les données.
 * MIMG : échantillonnage via set 0 binding 1 (tableau de sampledImage), avec
 * la localisation des T#/S# rapportée dans gs_out.img.
 * Tout le reste (LDS, FLAT, écritures mémoire, autres s_sendmsg, ...) est
 * refusé avec la position. */
#ifndef PS5EMU_GPU_SHADER_H
#define PS5EMU_GPU_SHADER_H
#include <stdint.h>
#include <stddef.h>

#define GS_MAX_WORDS 262144u
#define GS_MAX_USER  31u
#define GS_MEM_AUX_SLOTS 32u
#define GS_MEM_AUX_BYTES (256u << 10)
#define GS_MEM_AUX_HDR   (GS_MEM_AUX_SLOTS * 16u)
#define GS_MEM_AUX_TOTAL (GS_MEM_AUX_HDR + GS_MEM_AUX_SLOTS * GS_MEM_AUX_BYTES)
#define GS_MAX_IMG   16u
#define GS_MAX_MEM   16u

typedef struct {
    uint8_t  lo_sgpr;      /* user SGPR des 32 bits bas de la base */
    uint8_t  hi_sgpr;      /* user SGPR des 32 bits hauts (si !hi_is_const) */
    uint8_t  hi_is_const;  /* 1 si les 32 bits hauts sont une constante */
    uint8_t  is_direct;    /* 1 si le descripteur est directement dans user SGPR[lo_sgpr..] */
    uint8_t  via_vbuf;     /* 1 si base est un V# lu à base + vbuf_off */
    uint32_t hi_const;     /* valeur des 32 bits hauts si hi_is_const */
    int32_t  off;          /* décalage signé (octets) depuis la base */
    int32_t  vbuf_off;     /* décalage du V# si via_vbuf */
} gs_desc_loc;

typedef struct {
    gs_desc_loc t;         /* localisation du T# (8 dwords) */
    gs_desc_loc s;         /* localisation du S# (4 dwords) */
    uint8_t     binding;   /* indice dans le tableau sampledImage (binding 1, 2 ou 3) */
    uint8_t     dim3d;     /* 0 = 2D (binding 1), 1 = 3D (binding 2), 2 = Cube (binding 3) */
    uint8_t     is_vs;     /* 1 si l'image vient du vertex shader */
} gs_img;

typedef struct {
    uint32_t    spv[GS_MAX_WORDS];
    size_t      nwords;
    uint32_t    mrt_mask;      /* cibles MRT écrites (bit i = location i) */
    uint32_t    in_mask;       /* PS : attributs interpolés lus (bit i = location i) */
    uint32_t    param_mask;    /* VS : exp param écrits (bit i = location i) */
    uint32_t    uses_mem;      /* lit la fenêtre mémoire (SSBO set 0 binding 0) */
    uint32_t    explicit_vtx;  /* PS : lit des sommets explicites (VK_AMD_shader_explicit_vertex_parameter) */
    uint32_t    nimg;          /* nombre de paires (T#, S#) uniques en binding 1 */
    gs_img      img[GS_MAX_IMG];
    uint32_t    nmem;          /* bases des lectures scalaires localisées (user SGPR / constante) */
    gs_desc_loc mem[GS_MAX_MEM];
    uint32_t    nvbuf;         /* V# (buffer_load) relus en mémoire depuis une base localisée */
    gs_desc_loc vbuf[GS_MAX_MEM];
    const char *err;           /* NULL si succès */
    size_t      err_pc;        /* position (en dwords) de l'instruction fautive */
    uint32_t    err_word;      /* son premier dword */
} gs_out;

/* Traduit un pixel shader. `nuser` = nombre de user SGPR initialisés depuis
 * les push constants (<= GS_MAX_USER). Renvoie 0, ou -1 (voir o->err). */
int gs_translate_ps(const uint32_t *code, size_t ndw, unsigned nuser, gs_out *o);

/* Traduit un vertex shader (étage VS classique, pas NGG). Push constants à
 * l'offset 64. Doit écrire pos0. */
int gs_translate_vs(const uint32_t *code, size_t ndw, unsigned nuser, gs_out *o);

/* Vertex shader SPIR-V intégré (pas une traduction) : un triangle qui couvre
 * tout l'écran à partir de gl_VertexIndex 0..2, sans attribut ni sortie. */
/* Traduit le programme ES/GS fusionné d'un pipeline NGG comme un vertex
 * shader Vulkan (voir l'approximation NGG ci-dessus). User data en s8.. */
int gs_translate_ngg(const uint32_t *code, size_t ndw, unsigned nuser, gs_out *o);

const uint32_t *gs_fullscreen_vs(size_t *nwords);

#endif
