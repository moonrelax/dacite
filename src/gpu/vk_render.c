/* Rendu Vulkan hors écran (sans fenêtre) des draws PM4. Voir vk_render.h.
 * Initialisation paresseuse au premier draw ; tout ce qui est créé ensuite
 * (cible, pipelines) n'est recréé que si la taille, le format ou le shader
 * change, donc un draw ordinaire n'alloue rien et ne journalise rien. */
#include "vk_render.h"

#ifndef HAVE_VULKAN

int  vkr_draw(const pm4_state *s) { (void)s; return -1; }
void vkr_shutdown(void) {}

#else

#include "log.h"
#include "gpu_shader.h"
#include "gpu_tile.h"
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

/* Registres gfx10 (indices absolus en dwords). */
#define R_PGM_LO_PS      0x2C08u
#define R_PGM_HI_PS      0x2C09u
#define R_RSRC2_PS       0x2C0Bu
#define R_USER_DATA_PS   0x2C0Cu
#define R_PGM_LO_VS      0x2C48u
#define R_PGM_HI_VS      0x2C49u
#define R_RSRC2_VS       0x2C4Bu
#define R_USER_DATA_VS   0x2C4Cu
#define R_PGM_LO_ES      0x2CC8u   /* NGG : programme ES/GS fusionné */
#define R_PGM_HI_ES      0x2CC9u
#define R_RSRC2_GS       0x2C8Bu
#define R_USER_DATA_GS   0x2C8Cu
#define R_CB0_BASE       0xA318u
#define R_CB0_INFO       0xA31Cu
#define R_CB0_BASE_EXT   0xA390u
#define R_CB0_ATTRIB2    0xA3B0u
#define R_CB_BLEND0      0xA1E0u   /* CB_BLEND0_CONTROL */
#define R_CB_BLEND_RED   0xA105u   /* puis GREEN, BLUE, ALPHA (float) */
#define R_VPORT_XSCALE   0xA10Fu   /* puis XOFFSET, YSCALE, YOFFSET */
#define SH(s, r)  ((s)->sh[(r) - PM4_SH_BASE])
#define CX(s, r)  ((s)->context[(r) - PM4_CONTEXT_BASE])

#define NPIPE 32

static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
#define NFMT  8     /* 0..3 = 8_8_8_8, 4 = 16_16_16_16F, 5 = 16_16F, 6 = A2B10G10R10, 7 = A2R10G10B10 */
static inline size_t fmt_bpp(int f) { return f == 4 ? 8u : 4u; }
#define MEM_WINDOW (32u << 20)  /* fenêtre de mémoire invitée lue par les shaders */
#define MEM_BUF    (2u * MEM_WINDOW)  /* SSBO : la fenêtre peut glisser dedans sans relecture */
#define MEM_SSBO_SIZE (MEM_BUF + GS_MEM_AUX_TOTAL)
#define IBUF_MAX   (8u << 20)   /* tampon d'indices pour DRAW_INDEX_2 */
#define PC_BYTES   ((2u * GS_MAX_USER + 1u) * 4u) /* PS, VS, membase (cf. gpu_shader.c) */

typedef struct { VkBuffer buf; VkDeviceMemory mem; void *map; VkDeviceSize size; } hbuf;

/* Texture liée au binding 1 (élément i) : recréée si taille/format/swizzle changent. */
typedef struct {
    VkImage img; VkDeviceMemory mem; VkImageView view; VkSampler smp;
    uint32_t w, h, d; int cube; VkFormat fmt; uint32_t swz; uint32_t skey[4];
    VkDeviceSize off;            /* position des texels dans K.tstage pour ce draw */
    uint8_t *sh; size_t shcap, shlen;   /* copie des octets invités bruts du dernier envoi */
    uint64_t base;               /* adresse invitée de ce dernier envoi */
    uint64_t ep;                 /* époque où les octets invités ont été vérifiés */
    int ok, up;                  /* ok : image à jour ; up : envoi à enregistrer pour ce draw */
} tex;
#define TSTAGE_MAX (256u << 20)

static struct {
    int              has_m1;         /* VK_KHR_maintenance1 actif */
    int              state;          /* 0 = pas essayé, 1 = prêt, -1 = indisponible */
    VkInstance       inst;
    VkPhysicalDevice pd;
    VkPhysicalDeviceMemoryProperties memp;
    VkDevice         dev;
    VkQueue          q;
    uint32_t         qf;
    VkCommandPool    pool;
    VkCommandBuffer  cb;
    VkFence          fence;
    VkShaderModule   vs;
    VkPipelineLayout layout;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool dpool;
    VkDescriptorSet  dset;
    hbuf             mem;            /* fenêtre mémoire (SSBO set 0 binding 0) */
    VkRenderPass     rp[NFMT];
    /* cible courante */
    VkImage          img;
    VkDeviceMemory   img_mem;
    VkImageView      view;
    VkFramebuffer    fb;
    uint32_t         w, h;
    int              fmt;
    hbuf             stage;
    /* textures (set 0 binding 1 = 2D, binding 2 = 3D, binding 3 = Cube) ; factices pour les éléments inutilisés */
    tex              T[3][GS_MAX_IMG];
    hbuf             tstage, ibuf;
    VkImage          dimg[3];
    VkDeviceMemory   dmem[3];
    VkImageView      dview[3];
    VkSampler        dsmp;
    /* pipelines, clé (PS, VS, format, nuser) ; échecs mis en cache aussi.
     * fallback = 1 : VS plein écran intégré (3 sommets). */
    struct { uint64_t addr, vs; int fmt, ngg; unsigned nuser, nuvs; uint32_t blend; VkPrimitiveTopology topo;
             VkPipeline p; int used, fallback, uses_mem;
             unsigned nmem, nmemv, nvb, nvbv; gs_desc_loc mem[GS_MAX_MEM], memv[GS_MAX_MEM], vb[GS_MAX_MEM], vbv[GS_MAX_MEM];
             unsigned nimg; gs_img img[GS_MAX_IMG]; } pc[NPIPE];
    unsigned         pc_next;
    int              warned_fmt;
    /* cibles que ce rendu a réécrites en mémoire invitée, en linéaire serré */
    struct { uint64_t a; uint32_t w, h; } lrt[16];
    unsigned         nlrt;
    int has_expl;                  /* VK_AMD_shader_explicit_vertex_parameter activée */
    /* cible résidente : K.img contient la cible invitée rt_addr (0 = aucune) ;
     * dirty = dessinée depuis le dernier envoi vers la mémoire invitée. */
    uint64_t rt_addr;
    int      dirty;
    uint8_t *raw;                  /* tampon de détuilage (grandit, jamais libéré avant la fin) */
    size_t   rawcap;
    /* Époque : avance dès que la mémoire invitée a pu changer (soumission,
     * attente du CPU, écriture GPU, renvoi de la cible). Ce qui a été vérifié
     * dans l'époque courante n'a pas besoin d'être relu. */
    uint64_t epoch, mem_ep, mem_at;
    size_t   mem_req, mem_hi;      /* octets demandés depuis mem_at ; au-delà de mem_hi, SSBO à 0 */
    uint64_t aux_ep[GS_MEM_AUX_SLOTS], aux_at[GS_MEM_AUX_SLOTS];
    uint32_t aux_len[GS_MEM_AUX_SLOTS];            /* octets couverts (slots contigus) */
    uint8_t aux_own[GS_MEM_AUX_SLOTS];             /* slot de tête de l'entrée qui occupe ce slot */
    unsigned aux_next;
    int      img_src;              /* K.img laissée en TRANSFER_SRC par vkr_flush */
    uint64_t st_draws, st_flush, st_empty, st_reuse, st_nocolor;   /* statistiques de fin */
    uint64_t st_skip[11];                  /* draws ignorés par raison (voir skip_name) */
    struct { uint64_t rt; uint32_t w, h, info, ok, ko; } st_rt[16];   /* cibles CB0 vues */
    /* Lot : les draws s'enregistrent dans K.cb sans soumission ; batch_end
     * soumet et attend aux seuls points de synchro (relecture hôte, réutilisation
     * d'une ressource que le lot référence). toff = octets de K.tstage pris. */
    int          rec;
    VkDeviceSize toff, ioff;
    VkImageView  dv[3][GS_MAX_IMG];   /* ce que les descripteurs binding 1/2/3 contiennent déjà */
    VkSampler    ds[3][GS_MAX_IMG];
} K;

static void rec_begin(void);
static int  batch_end(void);

/* Protection en écriture de la cible renvoyée : tant que le CPU invité n'y
 * écrit pas, K.img reste identique à la mémoire invitée et le draw suivant
 * n'a pas à la recharger. Une écriture invitée lève SIGSEGV ; le gestionnaire
 * rend la plage inscriptible et note qu'elle a changé. Hors de K (survit au
 * memset de vkr_shutdown) et atomique (lu dans le gestionnaire). */
static _Atomic uint64_t wp_a;
static _Atomic size_t   wp_n;
static _Atomic int      wp_on;
static struct sigaction old_sa;
static int sa_set;

static void wp_off(void)
{
    size_t n = atomic_load(&wp_n);
    if (n) mprotect((void *)(uintptr_t)atomic_load(&wp_a), n, PROT_READ | PROT_WRITE);
    atomic_store(&wp_on, 0);
}

static void wp_segv(int sig, siginfo_t *si, void *uc)
{
    uint64_t a = (uint64_t)(uintptr_t)si->si_addr, b = atomic_load(&wp_a);
    size_t n = atomic_load(&wp_n);
    if (n && a - b < n && !mprotect((void *)(uintptr_t)b, n, PROT_READ | PROT_WRITE)) {
        atomic_store(&wp_on, 0);
        return;                                   /* l'écriture invitée reprend */
    }
    if (old_sa.sa_flags & SA_SIGINFO) { old_sa.sa_sigaction(sig, si, uc); return; }
    if (old_sa.sa_handler != SIG_DFL && old_sa.sa_handler != SIG_IGN) { old_sa.sa_handler(sig); return; }
    sigaction(sig, &old_sa, NULL);                /* défaut : on relaisse planter */
    raise(sig);
}

static void wp_install(void)
{
    struct sigaction sa = { .sa_sigaction = wp_segv, .sa_flags = SA_SIGINFO | SA_ONSTACK };
    sigemptyset(&sa.sa_mask);
    if (!sigaction(SIGSEGV, &sa, &old_sa)) sa_set = 1;
    else LOG_ERR("rendu : gestionnaire SIGSEGV impossible, cible rechargée à chaque soumission");
}

static gs_out tr, trv;

/* Lit n dwords invités à `a` sans planter si la page n'est pas mappée. */
static int guest_read(uint64_t a, void *dst, size_t bytes)
{
    if (!a || a >= (1ull << 47)) return -1;
    struct iovec l = { dst, bytes }, r = { (void *)(uintptr_t)a, bytes };
    return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == (ssize_t)bytes ? 0 : -1;
}

/* Adresse d'un descripteur T#/S# : base 48 bits (paire SGPR, comme s_load) + décalage. */
static uint64_t desc_addr(const gs_desc_loc *d, const uint32_t *u)
{
    uint32_t hi = d->hi_is_const ? d->hi_const : u[d->hi_sgpr];
    uint64_t base = (uint64_t)(hi & 0xFFFF) << 32 | u[d->lo_sgpr];
    if (d->via_vbuf) {
        uint32_t V[4];
        if (guest_read(base + (uint64_t)(int64_t)d->vbuf_off, V, sizeof V)) return 0;
        base = (uint64_t)(V[1] & 0xFFFF) << 32 | V[0];
    }
    return base + (uint64_t)(int64_t)d->off;
}   /* ~70 Ko chacun : statiques, utilisés seulement par le thread GPU */

static const VkFormat vk_fmt[NFMT] = {
    VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM,
    VK_FORMAT_R8G8B8A8_SRGB,  VK_FORMAT_B8G8R8A8_SRGB,
    VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16_SFLOAT,
    VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32,
};

static int memtype(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < K.memp.memoryTypeCount; i++)
        if ((bits >> i & 1) && (K.memp.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

static void hbuf_free(hbuf *b)
{
    if (b->buf) vkDestroyBuffer(K.dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(K.dev, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

static int hbuf_need(hbuf *b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= size) return 0;
    if (b->buf) batch_end();                      /* le lot peut encore le lire */
    hbuf_free(b);
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                              .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    if (vkCreateBuffer(K.dev, &bi, NULL, &b->buf)) return -1;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(K.dev, b->buf, &mr);
    /* Un tampon que le GPU remplit (TRANSFER_DST) est relu par le CPU : sans
     * HOST_CACHED la mémoire est write-combined et la relecture est très lente. */
    VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int mt = -1;
    if (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) mt = memtype(mr.memoryTypeBits, hv | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (mt < 0) mt = memtype(mr.memoryTypeBits, hv);
    if (mt < 0) { hbuf_free(b); return -1; }
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (vkAllocateMemory(K.dev, &ai, NULL, &b->mem) || vkBindBufferMemory(K.dev, b->buf, b->mem, 0) ||
        vkMapMemory(K.dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map)) { hbuf_free(b); return -1; }
    b->size = size;
    return 0;
}

static int pick_device(void)
{
    VkPhysicalDevice pds[16];
    uint32_t n = 16;
    if (vkEnumeratePhysicalDevices(K.inst, &n, pds) < 0 || !n) return -1;
    int best = -1, best_score = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkQueueFamilyProperties qp[32];
        uint32_t nq = 32;
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, qp);
        for (uint32_t f = 0; f < nq; f++) {
            if (!(qp[f].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            VkPhysicalDeviceProperties pp;
            vkGetPhysicalDeviceProperties(pds[i], &pp);
            int score = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                        pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
            if (score > best_score) { best = (int)i; best_score = score; K.qf = f; }
            break;
        }
    }
    if (best < 0) return -1;
    K.pd = pds[best];
    vkGetPhysicalDeviceMemoryProperties(K.pd, &K.memp);
    return 0;
}

static int dummy_init(void);

static int make_rp(int f)
{
    VkAttachmentDescription at = {
        .format = vk_fmt[f], .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                .colorAttachmentCount = 1, .pColorAttachments = &ref };
    VkRenderPassCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                  .attachmentCount = 1, .pAttachments = &at,
                                  .subpassCount = 1, .pSubpasses = &sp };
    return vkCreateRenderPass(K.dev, &ci, NULL, &K.rp[f]) ? -1 : 0;
}

static int init(void)
{
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .pApplicationName = "ps5emu", .apiVersion = VK_API_VERSION_1_0 };
    VkInstanceCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    if (vkCreateInstance(&ii, NULL, &K.inst)) return -1;
    if (pick_device()) return -1;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                   .queueFamilyIndex = K.qf, .queueCount = 1, .pQueuePriorities = &prio };
    /* v_interp_mov P10/P20 se traduit en InterpolateAtVertexAMD : extension
     * activée si présente, sinon ces PS sont refusés dans make_pipe. */
    static const char *const ext_expl = "VK_AMD_shader_explicit_vertex_parameter";
    /* VK_KHR_maintenance1 : viewport de hauteur négative (PA_CL_VPORT_YSCALE < 0). */
    static const char *const ext_m1 = "VK_KHR_maintenance1";
    const char *exts[2];
    uint32_t next = 0;
    VkExtensionProperties ep[256];
    uint32_t nep = 256;
    if (vkEnumerateDeviceExtensionProperties(K.pd, NULL, &nep, ep) >= 0)
        for (uint32_t i = 0; i < nep; i++) {
            if (!strcmp(ep[i].extensionName, ext_expl)) K.has_expl = 1;
            if (!strcmp(ep[i].extensionName, ext_m1)) K.has_m1 = 1;
        }
    if (K.has_expl) exts[next++] = ext_expl;
    if (K.has_m1) exts[next++] = ext_m1;
    VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                              .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
                              .enabledExtensionCount = next, .ppEnabledExtensionNames = exts };
    if (vkCreateDevice(K.pd, &di, NULL, &K.dev)) return -1;
    vkGetDeviceQueue(K.dev, K.qf, 0, &K.q);

    VkCommandPoolCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                   .queueFamilyIndex = K.qf };
    if (vkCreateCommandPool(K.dev, &pi, NULL, &K.pool)) return -1;
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                       .commandPool = K.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                       .commandBufferCount = 1 };
    if (vkAllocateCommandBuffers(K.dev, &ai, &K.cb)) return -1;
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    if (vkCreateFence(K.dev, &fi, NULL, &K.fence)) return -1;

    size_t nvs;
    const uint32_t *vs = gs_fullscreen_vs(&nvs);
    VkShaderModuleCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = nvs * 4, .pCode = vs };
    if (vkCreateShaderModule(K.dev, &si, NULL, &K.vs)) return -1;

    /* Une seule plage VS|FS : PS 0..63, VS 64..127, membase 128 (cf. gpu_shader.c). */
    VkPushConstantRange pr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, PC_BYTES };
    VkDescriptorSetLayoutBinding db[4] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, GS_MAX_IMG, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, GS_MAX_IMG, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, GS_MAX_IMG, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo dli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 4, .pBindings = db };
    if (vkCreateDescriptorSetLayout(K.dev, &dli, NULL, &K.dsl)) return -1;
    VkPipelineLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                      .setLayoutCount = 1, .pSetLayouts = &K.dsl,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
    if (vkCreatePipelineLayout(K.dev, &li, NULL, &K.layout)) return -1;
    VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 },
                                   { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * GS_MAX_IMG } };
    VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = ps };
    if (vkCreateDescriptorPool(K.dev, &dpi, NULL, &K.dpool)) return -1;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = K.dpool, .descriptorSetCount = 1, .pSetLayouts = &K.dsl };
    if (vkAllocateDescriptorSets(K.dev, &dai, &K.dset)) return -1;
    if (hbuf_need(&K.mem, MEM_SSBO_SIZE, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) return -1;
    memset(K.mem.map, 0, MEM_SSBO_SIZE);
    VkDescriptorBufferInfo dbi = { K.mem.buf, 0, MEM_SSBO_SIZE };
    VkWriteDescriptorSet wd = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = K.dset,
                                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                .pBufferInfo = &dbi };
    vkUpdateDescriptorSets(K.dev, 1, &wd, 0, NULL);
    for (int f = 0; f < NFMT; f++) if (make_rp(f)) return -1;
    if (dummy_init()) return -1;

    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(K.pd, &pp);
    if (!sa_set) wp_install();
    LOG_INFO("Vulkan (rendu hors écran) : %s", pp.deviceName);
    return 0;
}

static void target_free(void)
{
    if (K.fb)      vkDestroyFramebuffer(K.dev, K.fb, NULL);
    if (K.view)    vkDestroyImageView(K.dev, K.view, NULL);
    if (K.img)     vkDestroyImage(K.dev, K.img, NULL);
    if (K.img_mem) vkFreeMemory(K.dev, K.img_mem, NULL);
    K.fb = VK_NULL_HANDLE; K.view = VK_NULL_HANDLE; K.img = VK_NULL_HANDLE; K.img_mem = VK_NULL_HANDLE;
    K.w = K.h = 0;
}

static int target_need(uint32_t w, uint32_t h, int f)
{
    if (K.img && K.w == w && K.h == h && K.fmt == f) return 0;
    batch_end();                                  /* le lot dessine peut-être dans l'ancienne */
    target_free();
    wp_off();
    K.rt_addr = 0; K.dirty = 0; K.img_src = 0;
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = vk_fmt[f], .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (vkCreateImage(K.dev, &ci, NULL, &K.img)) return -1;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(K.dev, K.img, &mr);
    int mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) mt = memtype(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || vkAllocateMemory(K.dev, &ai, NULL, &K.img_mem) ||
        vkBindImageMemory(K.dev, K.img, K.img_mem, 0)) { target_free(); return -1; }
    VkImageViewCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = K.img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = vk_fmt[f],
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    if (vkCreateImageView(K.dev, &vi, NULL, &K.view)) { target_free(); return -1; }
    VkFramebufferCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                   .renderPass = K.rp[f], .attachmentCount = 1, .pAttachments = &K.view,
                                   .width = w, .height = h, .layers = 1 };
    if (vkCreateFramebuffer(K.dev, &fi, NULL, &K.fb)) { target_free(); return -1; }
    if (hbuf_need(&K.stage, (VkDeviceSize)w * h * fmt_bpp(f),
                  VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) { target_free(); return -1; }
    K.w = w; K.h = h; K.fmt = f;
    return 0;
}

/* Débogage : PS5EMU_SPV_DUMP=<dossier> écrit chaque SPIR-V traduit dans
 * <dossier>/<adresse>.spv (à passer à spirv-val). */
static void spv_dump(uint64_t addr, const gs_out *o)
{
    const char *dir = getenv("PS5EMU_SPV_DUMP");
    if (!dir) return;
    char path[512];
    snprintf(path, sizeof path, "%s/%llx.spv", dir, (unsigned long long)addr);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(o->spv, 4, o->nwords, f);
    fclose(f);
}

/* Facteur de mélange GFX10 (BLEND_*) -> Vulkan ; -1 si non géré (SRC1 : double source). */
static int blend_factor(uint32_t v)
{
    static const signed char t[21] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, -1, -1, VK_BLEND_FACTOR_CONSTANT_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, -1, -1, -1, -1, VK_BLEND_FACTOR_CONSTANT_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA };
    return v < 21 ? t[v] : -1;
}

/* COMB_FCN : 0 ADD, 1 SUBTRACT (src-dst), 2 MIN, 3 MAX, 4 REVERSE_SUBTRACT. */
static int blend_op(uint32_t v)
{
    static const signed char t[5] = { VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX,
                                      VK_BLEND_OP_REVERSE_SUBTRACT };
    return v < 5 ? t[v] : -1;
}

/* CB_BLEND0_CONTROL -> état Vulkan. 0 = ok, -1 = combinaison non gérée. */
static int blend_state(uint32_t c, VkPipelineColorBlendAttachmentState *ba)
{
    *ba = (VkPipelineColorBlendAttachmentState){ .colorWriteMask = 0xF };
    if (!(c >> 30 & 1)) return 0;                       /* ENABLE */
    int sep = c >> 29 & 1;
    int cs = blend_factor(c & 0x1F), cop = blend_op(c >> 5 & 7), cd = blend_factor(c >> 8 & 0x1F);
    int as = sep ? blend_factor(c >> 16 & 0x1F) : cs, aop = sep ? blend_op(c >> 21 & 7) : cop;
    int ad = sep ? blend_factor(c >> 24 & 0x1F) : cd;
    if (cs < 0 || cop < 0 || cd < 0 || as < 0 || aop < 0 || ad < 0) return -1;
    ba->blendEnable = VK_TRUE;
    ba->srcColorBlendFactor = cs; ba->dstColorBlendFactor = cd; ba->colorBlendOp = cop;
    ba->srcAlphaBlendFactor = as; ba->dstAlphaBlendFactor = ad; ba->alphaBlendOp = aop;
    return 0;
}

static VkPipeline make_pipe(uint64_t addr, uint64_t vsa, int ngg, int f, unsigned nuser, unsigned nuvs, uint32_t bl,
                            VkPrimitiveTopology topo, int *fallback,
                            int *uses_mem)
{
    *uses_mem = 0;
    if (gs_translate_ps((const uint32_t *)(uintptr_t)addr, 8192, nuser, &tr)) {
        LOG_ERR("rendu : pixel shader 0x%llx refusé (%s, dword %zu = 0x%08X)",
                (unsigned long long)addr, tr.err, tr.err_pc, tr.err_word);
        return VK_NULL_HANDLE;
    }
    if (tr.explicit_vtx && !K.has_expl) {
        LOG_ERR("rendu : PS 0x%llx lit des sommets explicites (v_interp_mov P10/P20) mais le GPU "
                "n'a pas VK_AMD_shader_explicit_vertex_parameter, draw ignoré", (unsigned long long)addr);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = tr.nwords * 4, .pCode = tr.spv };
    VkShaderModule ps;
    spv_dump(addr, &tr);
    if (vkCreateShaderModule(K.dev, &si, NULL, &ps)) return VK_NULL_HANDLE;

    /* VS traduit ; sinon VS plein écran, seulement si le PS ne lit aucun attribut. */
    VkShaderModule vs = VK_NULL_HANDLE;
    *fallback = 1;
    int vok = vsa && (ngg ? gs_translate_ngg : gs_translate_vs)((const uint32_t *)(uintptr_t)vsa, 4096, nuvs, &trv) == 0;
    if (vok) {
        VkShaderModuleCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                        .codeSize = trv.nwords * 4, .pCode = trv.spv };
        spv_dump(vsa, &trv);
        if (vkCreateShaderModule(K.dev, &vi, NULL, &vs) == 0) *fallback = 0;
    } else if (vsa) {
        LOG_ERR("rendu : vertex shader %s0x%llx refusé (%s, dword %zu = 0x%08X), VS plein écran utilisé",
                ngg ? "NGG " : "", (unsigned long long)vsa, trv.err, trv.err_pc, trv.err_word);
    }
    if (*fallback && tr.in_mask) {
        LOG_ERR("rendu : PS 0x%llx lit des attributs sans VS traduit, draw ignoré", (unsigned long long)addr);
        vkDestroyShaderModule(K.dev, ps, NULL);
        return VK_NULL_HANDLE;
    }

    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = *fallback ? K.vs : vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = ps, .pName = "main" } };
    VkPipelineVertexInputStateCreateInfo vin = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                  .topology = topo };
    VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                             .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                  .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                  .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState ba;
    blend_state(bl, &ba);   /* validé par l'appelant */
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                               .attachmentCount = 1, .pAttachments = &ba };
    VkDynamicState dyn[3] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
    VkPipelineDynamicStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                            .dynamicStateCount = 3, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st,
        .pVertexInputState = &vin, .pInputAssemblyState = &ia, .pViewportState = &vp,
        .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
        .pDynamicState = &ds, .layout = K.layout, .renderPass = K.rp[f] };
    *uses_mem = tr.uses_mem || (!*fallback && trv.uses_mem);
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(K.dev, VK_NULL_HANDLE, 1, &gi, NULL, &p)) {
        LOG_ERR("rendu : création du pipeline refusée par le pilote (PS 0x%llx)", (unsigned long long)addr);
        p = VK_NULL_HANDLE;
    }
    vkDestroyShaderModule(K.dev, ps, NULL);
    if (vs) vkDestroyShaderModule(K.dev, vs, NULL);
    return p;
}

/* Pipeline en cache ; VK_NULL_HANDLE si la traduction a échoué (échec mémorisé). */
static VkPipeline get_pipe(uint64_t addr, uint64_t vsa, int ngg, int f, unsigned nuser, unsigned nuvs, uint32_t bl,
                           VkPrimitiveTopology topo, int *fallback,
                           int *uses_mem, unsigned *slot)
{
    for (unsigned i = 0; i < NPIPE; i++)
        if (K.pc[i].used && K.pc[i].addr == addr && K.pc[i].vs == vsa && K.pc[i].ngg == ngg && K.pc[i].fmt == f &&
            K.pc[i].nuser == nuser && K.pc[i].nuvs == nuvs && K.pc[i].blend == bl && K.pc[i].topo == topo) {
            *fallback = K.pc[i].fallback;
            *uses_mem = K.pc[i].uses_mem;
            *slot = i;
            return K.pc[i].p;
        }
    unsigned i = K.pc_next++ % NPIPE;     /* remplacement circulaire */
    if (K.pc[i].p) { batch_end(); vkDestroyPipeline(K.dev, K.pc[i].p, NULL); }   /* lot soumis : plus utilisé */
    K.pc[i].addr = addr; K.pc[i].vs = vsa; K.pc[i].ngg = ngg; K.pc[i].fmt = f;
    K.pc[i].nuser = nuser; K.pc[i].nuvs = nuvs; K.pc[i].blend = bl; K.pc[i].topo = topo; K.pc[i].used = 1;
    *slot = i;
    K.pc[i].p = make_pipe(addr, vsa, ngg, f, nuser, nuvs, bl, topo, &K.pc[i].fallback, &K.pc[i].uses_mem);
    K.pc[i].nimg = 0;
    if (K.pc[i].p) {
        memcpy(K.pc[i].img, tr.img, tr.nimg * sizeof tr.img[0]);
        K.pc[i].nimg = tr.nimg;
        if (!K.pc[i].fallback && trv.nimg) {
            unsigned av = GS_MAX_IMG - K.pc[i].nimg;
            unsigned cp = trv.nimg < av ? trv.nimg : av;
            memcpy(K.pc[i].img + K.pc[i].nimg, trv.img, cp * sizeof trv.img[0]);
            K.pc[i].nimg += cp;
        }
    }
    K.pc[i].nmem = K.pc[i].p ? tr.nmem : 0;
    K.pc[i].nmemv = K.pc[i].p && !K.pc[i].fallback ? trv.nmem : 0;
    memcpy(K.pc[i].mem, tr.mem, sizeof tr.mem);
    memcpy(K.pc[i].memv, trv.mem, sizeof trv.mem);
    K.pc[i].nvb = K.pc[i].p ? tr.nvbuf : 0;
    K.pc[i].nvbv = K.pc[i].p && !K.pc[i].fallback ? trv.nvbuf : 0;
    memcpy(K.pc[i].vb, tr.vbuf, sizeof tr.vbuf);
    memcpy(K.pc[i].vbv, trv.vbuf, sizeof trv.vbuf);
    *fallback = K.pc[i].fallback;
    *uses_mem = K.pc[i].uses_mem;
    return K.pc[i].p;
}

/* Adresse de base de la fenêtre mémoire : plus petit pointeur plausible parmi
 * les paires de user SGPR (s[2k], s[2k+1] & 0xFFFF : pointeur 64 bits ou
 * descripteur V#), aligné sur la page. 0 si aucun. */
static uint64_t mem_base(const uint32_t *u, unsigned n, uint64_t best, uint64_t hi32)
{
    for (unsigned i = 0; i + 1 < n; i += 2) {
        uint64_t a = (uint64_t)(u[i + 1] & 0xFFFF) << 32 | u[i];
        if (a >= 0x10000 && (!best || a < best)) best = a;
    }
    if (!best && (n & 1) && u[n - 1] >= 0x10000)
        best = (hi32 & ~0xFFFFFFFFull) | u[n - 1];
    return best;
}

/* Plus petite base localisée par le traducteur (user SGPR ou constante du
 * shader) parmi les lectures scalaires ; `best` inchangé si aucune. */
static uint64_t mem_base_loc(const gs_desc_loc *m, unsigned nm, const uint32_t *u, unsigned n, uint64_t best)
{
    for (unsigned k = 0; k < nm; k++) {
        if (m[k].lo_sgpr >= n || (!m[k].hi_is_const && m[k].hi_sgpr >= n)) continue;
        uint64_t a = desc_addr(&m[k], u);
        if (a >= 0x10000 && a < (1ull << 47) && (!best || a < best)) best = a;
    }
    return best;
}

/* Bases des V# relus en mémoire (buffer_load) : lit chaque V# invité et prend
 * sa base 48 bits dans le min (*lo) et sa fin (num_records) dans le max (*hi). */
static int vbuf_read(const gs_desc_loc *d, const uint32_t *u, unsigned n, uint32_t q[4])
{
    if (d->is_direct) {
        if ((unsigned)d->lo_sgpr + 4 > n) return -1;
        memcpy(q, &u[d->lo_sgpr], 16);
        return 0;
    }
    if (d->lo_sgpr >= n || (!d->hi_is_const && d->hi_sgpr >= n)) return -1;
    return guest_read(desc_addr(d, u), q, 16);
}

static void mem_vbuf_loc(const gs_desc_loc *m, unsigned nm, const uint32_t *u, unsigned n, uint64_t *lo, uint64_t *hi)
{
    for (unsigned k = 0; k < nm; k++) {
        uint32_t q[4];
        if (vbuf_read(&m[k], u, n, q)) continue;
        uint64_t a = q[0] | (uint64_t)(q[1] & 0xFFFF) << 32;
        if (a < 0x10000 || a >= (1ull << 47)) continue;
        uint32_t stride = (q[1] >> 16) & 0x3FFF;
        uint64_t end = a + (stride ? (uint64_t)q[2] * stride : q[2]);
        if (!*lo || a < *lo) *lo = a;
        if (end > *hi) *hi = end;
    }
}

/* La plage [a, a + n) recouvre-t-elle la cible résidente ? */
static int rt_overlap(uint64_t a, uint64_t n)
{
    return K.dirty && K.rt_addr && a < K.rt_addr + (uint64_t)K.w * K.h * fmt_bpp(K.fmt) && K.rt_addr < a + n;
}

/* Lit [mem_at + off, mem_at + off + n) dans le SSBO à off ; ce qui n'est pas
 * lisible (première page non mappée et au-delà) est mis à 0. Seuls les octets
 * qui ont pu être non nuls (< mem_hi) sont effacés. */
static void mem_read(size_t off, size_t n)
{
    batch_end();                                  /* le lot lit encore l'ancienne fenêtre */
    ssize_t got = 0;
    if (K.mem_at) {
        struct iovec l = { (char *)K.mem.map + off, n }, r = { (void *)(uintptr_t)(K.mem_at + off), n };
        got = process_vm_readv(getpid(), &l, 1, &r, 1, 0);
        if (got < 0) got = 0;
    }
    size_t end = off + (size_t)got;
    if (end < K.mem_hi) memset((char *)K.mem.map + end, 0, K.mem_hi - end);
    K.mem_hi = end;
    K.mem_req = off + n;
}

/* Rend [base, base + MEM_WINDOW) lisible par les shaders et renvoie l'adresse
 * invitée de l'octet 0 du SSBO. Dans une même époque, la fenêtre déjà copiée
 * est réutilisée, et prolongée (sans relire le début) si base glisse en avant
 * de moins de MEM_WINDOW. */
static uint64_t mem_fill(uint64_t base)
{
    if (base && rt_overlap(base, MEM_WINDOW)) vkr_flush();
    if (K.mem_ep == K.epoch && base && K.mem_at && base >= K.mem_at && base - K.mem_at <= MEM_BUF - MEM_WINDOW) {
        size_t need = (size_t)(base - K.mem_at) + MEM_WINDOW;
        if (need > K.mem_req) {
            if (K.mem_hi < K.mem_req) return K.mem_at;   /* page non mappée avant : la suite se lit à 0 */
            mem_read(K.mem_req, need - K.mem_req);
        }
        return K.mem_at;
    }
    if (K.mem_ep == K.epoch && K.mem_at == base) return base;
    K.mem_ep = K.epoch; K.mem_at = base;
    mem_read(0, MEM_WINDOW);
    return base;
}

static int log_once(uint64_t key);

/* Au plus 3 Mio par buffer hors fenêtre principale (12 slots contigus). */
#define AUX_MAX_SPAN 12u

/* Rend [a, a + len) lisible via des slots auxiliaires contigus (un seul
 * en-tête couvre toute l'étendue, les suivants ont une taille nulle). */
static void mem_aux_add(uint64_t a, uint64_t len)
{
    if (a < 0x10000 || a >= (1ull << 47)) return;
    uint64_t a0 = a & ~0xFFFull, end = a + (len ? len : 0x1000);
    if (K.mem_at && a >= K.mem_at && end <= K.mem_at + MEM_WINDOW) return;
    unsigned k = (unsigned)((end - a0 + GS_MEM_AUX_BYTES - 1) / GS_MEM_AUX_BYTES);
    if (k > AUX_MAX_SPAN) {
        if (log_once(a ^ 0x7B00000000000000ull))
            LOG_ERR("rendu : buffer 0x%llx de %llu Kio hors fenêtre, seuls les %u premiers Kio sont lus (le reste à 0)",
                    (unsigned long long)a, (unsigned long long)((end - a) >> 10),
                    (unsigned)((AUX_MAX_SPAN * GS_MEM_AUX_BYTES) >> 10));
        k = AUX_MAX_SPAN;
    }
    size_t bytes = (size_t)k * GS_MEM_AUX_BYTES;
    for (unsigned s = 0; s < GS_MEM_AUX_SLOTS; s++)
        if (K.aux_ep[s] == K.epoch && K.aux_at[s] == a0 && K.aux_len[s] >= bytes) return;
    if (rt_overlap(a0, bytes)) vkr_flush();
    batch_end();
    unsigned s0 = K.aux_next % GS_MEM_AUX_SLOTS;
    if (s0 + k > GS_MEM_AUX_SLOTS) s0 = 0;
    K.aux_next = s0 + k;
    uint32_t *hdr = (uint32_t *)((char *)K.mem.map + MEM_BUF);
    for (unsigned s = s0; s < s0 + k; s++) {          /* invalide les entrées écrasées */
        unsigned o = K.aux_own[s];
        if (K.aux_len[o] && o + K.aux_len[o] / GS_MEM_AUX_BYTES > s) { hdr[4u * o + 1] = 0; K.aux_len[o] = 0; K.aux_ep[o] = 0; }
        hdr[4u * s + 1] = 0; K.aux_len[s] = 0; K.aux_ep[s] = 0; K.aux_own[s] = (uint8_t)s0;
    }
    size_t off = MEM_BUF + GS_MEM_AUX_HDR + (size_t)s0 * GS_MEM_AUX_BYTES;
    struct iovec l = { (char *)K.mem.map + off, bytes }, r = { (void *)(uintptr_t)a0, bytes };
    ssize_t got = process_vm_readv(getpid(), &l, 1, &r, 1, 0);
    if (got < 0) got = 0;
    if ((size_t)got < bytes) memset((char *)K.mem.map + off + got, 0, bytes - (size_t)got);
    hdr[4u * s0 + 0] = (uint32_t)a0;
    hdr[4u * s0 + 1] = (uint32_t)bytes;
    hdr[4u * s0 + 2] = (uint32_t)(off / 4u);
    hdr[4u * s0 + 3] = 0;
    K.aux_ep[s0] = K.epoch;
    K.aux_at[s0] = a0;
    K.aux_len[s0] = (uint32_t)bytes;
}


static void mem_aux_locs(const gs_desc_loc *m, unsigned nm, const uint32_t *u, unsigned n, int is_vb)
{
    for (unsigned k = 0; k < nm; k++) {
        uint64_t a, len = GS_MEM_AUX_BYTES;
        if (is_vb) {
            uint32_t q[4];
            if (vbuf_read(&m[k], u, n, q)) continue;
            a = q[0] | (uint64_t)(q[1] & 0xFFFF) << 32;
            uint32_t stride = (q[1] >> 16) & 0x3FFF;
            len = stride ? (uint64_t)q[2] * stride : q[2];
        } else {
            if (m[k].lo_sgpr >= n || (!m[k].hi_is_const && m[k].hi_sgpr >= n)) continue;
            a = desc_addr(&m[k], u);
        }
        mem_aux_add(a, len);
    }
}

static void img_barrier_on(VkImage im, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da,
                        VkPipelineStageFlags ss, VkPipelineStageFlags dst)
{
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                               .srcAccessMask = sa, .dstAccessMask = da, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im,
                               .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(K.cb, ss, dst, 0, 0, NULL, 0, NULL, 1, &b);
}
#define img_barrier(...) img_barrier_on(K.img, __VA_ARGS__)

/* ---- Textures (MIMG) : T#/S# gfx10 -> VkImage/VkSampler ----
 * Géré : T# 2D (TYPE 9), format 56 (8_8_8_8 UNORM), SW_MODE 0 (linéaire) —
 * ou une cible que notre rendu a écrite (relue en linéaire serré dans la
 * mémoire invitée, quel que soit le SW_MODE du T#), BASE_LEVEL 0, niveau 0 seul (pas de mips), DST_SEL ZERO/ONE/X/Y/Z/W.
 * Le pas (pitch) d'une surface linéaire n'est pas lu dans le T# : on n'accepte
 * que les largeurs multiples de 64 texels (ou h = 1), pour lesquelles le pas
 * vaut la largeur quel que soit l'alignement (<= 256 octets). Tout le reste
 * est refusé (draw ignoré) avec un message ; en particulier le format 1 (8 bits)
 * et le détuilage 64KB_R_X (SW_MODE 27) ne sont pas implémentés. */

/* Journalise une seule fois chaque clé (table fixe ; au-delà, plus de log). */
static int log_once(uint64_t key)
{
    static uint64_t seen[256];
    static unsigned n;
    for (unsigned i = 0; i < n; i++) if (seen[i] == key) return 0;
    if (n < 256) seen[n++] = key;
    return n <= 256;
}

static int img_make(uint32_t w, uint32_t h, uint32_t d, int cube, VkFormat fmt, VkImage *im, VkDeviceMemory *mem)
{
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
        .imageType = d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
        .format = fmt, .extent = { w, h, d ? d : 1 }, .mipLevels = 1, .arrayLayers = cube ? 6 : 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (vkCreateImage(K.dev, &ci, NULL, im)) return -1;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(K.dev, *im, &mr);
    int mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) mt = memtype(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || vkAllocateMemory(K.dev, &ai, NULL, mem) || vkBindImageMemory(K.dev, *im, *mem, 0)) {
        vkDestroyImage(K.dev, *im, NULL);
        if (*mem) vkFreeMemory(K.dev, *mem, NULL);
        *im = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static int view_make(VkImage im, VkFormat fmt, uint32_t swz, int ik, VkImageView *v)
{
    VkImageViewCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im,
        .viewType = ik == 1 ? VK_IMAGE_VIEW_TYPE_3D : ik == 2 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt,
        .components = { (VkComponentSwizzle)(swz & 0xFF), (VkComponentSwizzle)(swz >> 8 & 0xFF),
                        (VkComponentSwizzle)(swz >> 16 & 0xFF), (VkComponentSwizzle)(swz >> 24) },
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, ik == 2 ? 6u : 1u } };
    return vkCreateImageView(K.dev, &vi, NULL, v) ? -1 : 0;
}

/* Ouvre le lot si besoin : K.cb reste en enregistrement d'un draw à l'autre. */
static void rec_begin(void)
{
    if (K.rec) return;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkResetCommandBuffer(K.cb, 0);
    vkBeginCommandBuffer(K.cb, &bi);
    K.rec = 1;
}

/* Ferme le lot, le soumet et attend la fin. Après, le GPU est inactif : l'hôte
 * peut réécrire/détruire ce que le lot référençait. En cas d'échec, le contenu
 * de K.img et des textures est inconnu : on oublie tout (rien n'est renvoyé). */
static int batch_end(void)
{
    if (!K.rec) return 0;
    K.rec = 0; K.toff = 0; K.ioff = 0;
    VkSubmitInfo sub = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &K.cb };
    if (vkEndCommandBuffer(K.cb) == VK_SUCCESS && vkResetFences(K.dev, 1, &K.fence) == VK_SUCCESS &&
        vkQueueSubmit(K.q, 1, &sub, K.fence) == VK_SUCCESS &&
        vkWaitForFences(K.dev, 1, &K.fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS)
        return 0;
    if (log_once(0xBA7C4E2D00000000ull)) LOG_ERR("rendu : soumission du lot échouée, draws du lot perdus");
    K.rt_addr = 0; K.dirty = 0; K.img_src = 0;
    for (int ik = 0; ik < 3; ik++) for (unsigned i = 0; i < GS_MAX_IMG; i++) K.T[ik][i].ok = 0;
    return -1;
}

static void desc_write_img(int ik, unsigned i, VkImageView v, VkSampler smp)
{
    if (K.dv[ik][i] == v && K.ds[ik][i] == smp) return;
    batch_end();                                  /* le lot enregistré utilise l'ancien descripteur */
    K.dv[ik][i] = v; K.ds[ik][i] = smp;
    VkDescriptorImageInfo ii = { smp, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet wd = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = K.dset,
                                .dstBinding = (uint32_t)(ik + 1), .dstArrayElement = i, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii };
    vkUpdateDescriptorSets(K.dev, 1, &wd, 0, NULL);
}

static void tex_free(int ik, unsigned i)
{
    tex *t = &K.T[ik][i];
    if (t->img || t->smp) batch_end();            /* le lot peut encore la lire */
    if (K.dview[ik]) desc_write_img(ik, i, K.dview[ik], K.dsmp); /* ne jamais laisser un descripteur pendant */
    if (t->smp)  vkDestroySampler(K.dev, t->smp, NULL);
    if (t->view) vkDestroyImageView(K.dev, t->view, NULL);
    if (t->img)  vkDestroyImage(K.dev, t->img, NULL);
    if (t->mem)  vkFreeMemory(K.dev, t->mem, NULL);
    free(t->sh);
    memset(t, 0, sizeof *t);
}

/* Images 1x1 (2D, 3D, Cube) + sampler factices pour les éléments inutilisés. */
static int dummy_init(void)
{
    if (img_make(1, 1, 0, 0, VK_FORMAT_R8G8B8A8_UNORM, &K.dimg[0], &K.dmem[0])) return -1;
    if (view_make(K.dimg[0], VK_FORMAT_R8G8B8A8_UNORM, 0, 0, &K.dview[0])) return -1;
    if (img_make(1, 1, 1, 0, VK_FORMAT_R8G8B8A8_UNORM, &K.dimg[1], &K.dmem[1])) return -1;
    if (view_make(K.dimg[1], VK_FORMAT_R8G8B8A8_UNORM, 0, 1, &K.dview[1])) return -1;
    if (img_make(1, 1, 0, 1, VK_FORMAT_R8G8B8A8_UNORM, &K.dimg[2], &K.dmem[2])) return -1;
    if (view_make(K.dimg[2], VK_FORMAT_R8G8B8A8_UNORM, 0, 2, &K.dview[2])) return -1;
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    if (vkCreateSampler(K.dev, &sci, NULL, &K.dsmp)) return -1;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkBeginCommandBuffer(K.cb, &bi);
    VkClearColorValue cc = { .float32 = { 0, 0, 0, 0 } };
    for (int ik = 0; ik < 3; ik++) {
        VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, ik == 2 ? 6u : 1u };
        img_barrier_on(K.dimg[ik], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdClearColorImage(K.cb, K.dimg[ik], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rr);
        img_barrier_on(K.dimg[ik], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }
    vkEndCommandBuffer(K.cb);
    VkSubmitInfo sub = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &K.cb };
    vkResetFences(K.dev, 1, &K.fence);
    if (vkQueueSubmit(K.q, 1, &sub, K.fence) ||
        vkWaitForFences(K.dev, 1, &K.fence, VK_TRUE, 5000000000ull)) return -1;
    for (int ik = 0; ik < 3; ik++)
        for (unsigned i = 0; i < GS_MAX_IMG; i++) desc_write_img(ik, i, K.dview[ik], K.dsmp);
    return 0;
}

static int map_swz(uint32_t sel, uint32_t *out)
{
    if (sel == 0) *out = VK_COMPONENT_SWIZZLE_ZERO;
    else if (sel == 1) *out = VK_COMPONENT_SWIZZLE_ONE;
    else if (sel >= 4 && sel <= 7) *out = VK_COMPONENT_SWIZZLE_R + (sel - 4);
    else return -1;
    return 0;
}

static int map_clamp(uint32_t c, VkSamplerAddressMode *m)
{
    switch (c) {
    case 0: *m = VK_SAMPLER_ADDRESS_MODE_REPEAT; return 0;
    case 1: *m = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; return 0;
    case 2: *m = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; return 0;
    case 6: *m = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; return 0;
    default: return -1;
    }
}

/* Mémorise qu'une cible a été écrite en linéaire (pas = largeur) par ce rendu. */
static void lrt_note(uint64_t a, uint32_t w, uint32_t h)
{
    unsigned i;
    for (i = 0; i < K.nlrt && K.lrt[i].a != a; i++) ;
    if (i == K.nlrt) {
        if (K.nlrt == 16) i = 0, memmove(K.lrt, K.lrt + 1, 15 * sizeof K.lrt[0]), i = 15;
        else K.nlrt++;
    }
    K.lrt[i].a = a; K.lrt[i].w = w; K.lrt[i].h = h;
}

static int lrt_is(uint64_t a, uint32_t w, uint32_t h)
{
    for (unsigned i = 0; i < K.nlrt; i++)
        if (K.lrt[i].a == a && K.lrt[i].w == w && K.lrt[i].h == h) return 1;
    return 0;
}

#define TEX_REFUSE(key, ...) do { if (log_once(key)) LOG_ERR(__VA_ARGS__); return 1; } while (0)

/* Lit les T#/S# du PS (user SGPR = u), prépare images/samplers et copie les
 * texels dans K.tstage. 0 = prêt, 1 = draw à ignorer (déjà journalisé). */
static int tex_prepare(unsigned slot, const uint32_t *pu, unsigned npu, const uint32_t *vu, unsigned nvu)
{
    unsigned n = K.pc[slot].nimg;
    uint64_t psa = K.pc[slot].addr;
    if (K.toff > TSTAGE_MAX / 2) batch_end();     /* place pour les envois de ce draw */
    int fresh = K.toff == 0;                      /* tampon vide : pas de reprise possible */
again:;
    VkDeviceSize total = K.toff;                  /* [0, toff) : lu par le lot en cours */
    for (unsigned k = 0; k < n; k++) {
        const gs_img *gi = &K.pc[slot].img[k];
        const uint32_t *u = gi->is_vs ? vu : pu;
        unsigned nuser = gi->is_vs ? nvu : npu;
        unsigned b = gi->binding;
        int ik = gi->dim3d, d3 = ik == 1, cube = ik == 2;
        uint32_t T[8], S[4];
        if (b >= GS_MAX_IMG)
            TEX_REFUSE(psa ^ 0x1000, "rendu : PS 0x%llx : binding MIMG %u hors limites, draw ignoré", (unsigned long long)psa, b);
        if (gi->t.is_direct) {
            if (gi->t.lo_sgpr + 8u > nuser)
                TEX_REFUSE(psa ^ 0x1000, "rendu : PS 0x%llx : T# direct hors des user SGPR, draw ignoré", (unsigned long long)psa);
            memcpy(T, &u[gi->t.lo_sgpr], sizeof T);
        } else {
            if (gi->t.lo_sgpr >= nuser || (!gi->t.hi_is_const && gi->t.hi_sgpr >= nuser))
                TEX_REFUSE(psa ^ 0x1000, "rendu : PS 0x%llx : T# hors des user SGPR, draw ignoré", (unsigned long long)psa);
            uint64_t ta = desc_addr(&gi->t, u);
            if (!ta || guest_read(ta, T, sizeof T))
                TEX_REFUSE(psa ^ 0x2000, "rendu : PS 0x%llx : T# (0x%llx) illisible, draw ignoré",
                           (unsigned long long)psa, (unsigned long long)ta);
        }
        if (gi->s.is_direct) {
            if (gi->s.lo_sgpr + 4u > nuser)
                TEX_REFUSE(psa ^ 0x1000, "rendu : PS 0x%llx : S# direct hors des user SGPR, draw ignoré", (unsigned long long)psa);
            memcpy(S, &u[gi->s.lo_sgpr], sizeof S);
        } else {
            if (gi->s.lo_sgpr >= nuser || (!gi->s.hi_is_const && gi->s.hi_sgpr >= nuser))
                TEX_REFUSE(psa ^ 0x1000, "rendu : PS 0x%llx : S# hors des user SGPR, draw ignoré", (unsigned long long)psa);
            uint64_t sa = desc_addr(&gi->s, u);
            if (!sa || guest_read(sa, S, sizeof S))
                TEX_REFUSE(psa ^ 0x2000, "rendu : PS 0x%llx : S# (0x%llx) illisible, draw ignoré",
                           (unsigned long long)psa, (unsigned long long)sa);
        }
        uint64_t base = ((uint64_t)(T[1] & 0xFF) << 32 | T[0]) << 8;
        uint32_t fmt = T[1] >> 20 & 0x1FF;
        uint32_t w = ((T[1] >> 30) | (T[2] & 0xFFF) << 2) + 1, h = (T[2] >> 14 & 0x3FFF) + 1;
        uint32_t dep = d3 ? (T[4] & 0x1FFF) + 1 : 1;
        uint32_t blev = T[3] >> 12 & 0xF, sw = T[3] >> 20 & 0x1F, type = T[3] >> 28;
        uint64_t cfg = (uint64_t)fmt << 48 | (uint64_t)sw << 40 | (uint64_t)type << 36 | (uint64_t)w << 18 | h;
        if (log_once(cfg ^ 0x5A5A000000000000ull))
            LOG_INFO("rendu : texture %ux%ux%u format %u SW_MODE %u TYPE %u base 0x%llx (T# dw3=0x%08X dw4=0x%08X "
                     "dw5=0x%08X)", w, h, dep, fmt, sw, type, (unsigned long long)base, T[3], T[4], T[5]);
        if ((ik == 0 && type != 9) || (ik == 1 && type != 10) || (ik == 2 && type != 11))
            TEX_REFUSE(cfg ^ 1, "rendu : texture TYPE %u non gérée (attendu %u), draw ignoré", type, 9u + (unsigned)ik);
        VkFormat vf;
        uint32_t tbpp;
        int bc = 0;
        switch (fmt) {
        case 1:   vf = VK_FORMAT_R8_UNORM; tbpp = 1; break;
        case 7:   vf = VK_FORMAT_R16_UNORM; tbpp = 2; break;
        case 22:  vf = VK_FORMAT_R32_SFLOAT; tbpp = 4; break;
        case 29:  vf = VK_FORMAT_R16G16_SFLOAT; tbpp = 4; break;
        case 50:  vf = VK_FORMAT_A2B10G10R10_UNORM_PACK32; tbpp = 4; break;
        case 56:  vf = VK_FORMAT_R8G8B8A8_UNORM; tbpp = 4; break;
        case 71:  vf = VK_FORMAT_R16G16B16A16_SFLOAT; tbpp = 8; break;
        case 130: vf = VK_FORMAT_R8G8B8A8_SRGB; tbpp = 4; break;
        case 170: vf = VK_FORMAT_BC1_RGBA_SRGB_BLOCK; tbpp = 8; bc = 1; break;
        case 174: vf = VK_FORMAT_BC3_SRGB_BLOCK; tbpp = 16; bc = 1; break;
        case 179: vf = VK_FORMAT_BC6H_UFLOAT_BLOCK; tbpp = 16; bc = 1; break;
        case 182: vf = VK_FORMAT_BC7_SRGB_BLOCK; tbpp = 16; bc = 1; break;
        default:
            TEX_REFUSE(cfg ^ 2, "rendu : format de texture %u non géré, draw ignoré", fmt);
        }
        uint32_t tw = bc ? (w + 3u) >> 2 : w, th = bc ? (h + 3u) >> 2 : h;
        /* Une texture qui pointe sur une cible que nous avons nous-mêmes écrite
         * (même adresse, même taille) est en linéaire serré dans la mémoire
         * invitée, quel que soit le SW_MODE déclaré : on la lit comme telle. */
        int own = !ik && !bc && tbpp >= 4 && lrt_is(base, w, h);
        if (bc && sw != 0 && sw != 5)
            TEX_REFUSE(cfg ^ 3, "rendu : texture BC SW_MODE %u non gérée (seuls 0 et 5), draw ignoré", sw);
        if ((d3 || cube) && sw != 0 && sw != 5 && !(sw == 27 && !bc && (tbpp == 1 || tbpp == 4 || tbpp == 8)))
            TEX_REFUSE(cfg ^ 3, "rendu : texture 3D/Cube SW_MODE %u non gérée, draw ignoré", sw);
        if (!ik && !own && sw != 0 && sw != 5 && !(sw == 24 && !bc && (tbpp == 2 || tbpp == 4)) && !(sw == 27 && !bc && (tbpp == 1 || tbpp == 4 || tbpp == 8)))
            TEX_REFUSE(cfg ^ 3, "rendu : texture %u bpp SW_MODE %u non gérée, draw ignoré", tbpp * 8, sw);
        if (blev) TEX_REFUSE(cfg ^ 4, "rendu : texture BASE_LEVEL %u non géré, draw ignoré", blev);
        if (!own && !bc && sw == 0 && tbpp == 4 && h > 1 && (w & 63))
            TEX_REFUSE(cfg ^ 5, "rendu : texture linéaire %ux%u : largeur non multiple de 64, pas (pitch) "
                       "inconnu, draw ignoré", w, h);
        uint32_t swz = 0, c;
        for (int ch = 0; ch < 4; ch++) {
            if (map_swz(T[3] >> (3 * ch) & 7, &c))
                TEX_REFUSE(cfg ^ 6, "rendu : DST_SEL %u de texture non géré, draw ignoré", T[3] >> (3 * ch) & 7);
            swz |= c << (8 * ch);
        }
        VkSamplerAddressMode mx, my;
        uint32_t mag = S[2] >> 20 & 3, min = S[2] >> 22 & 3, bct = S[3] >> 30;
        uint64_t skey = (uint64_t)S[0] << 32 | S[2];
        if (map_clamp(S[0] & 7, &mx) || map_clamp(S[0] >> 3 & 7, &my))
            TEX_REFUSE(skey ^ 7, "rendu : S# CLAMP_X/Y %u/%u non géré, draw ignoré", S[0] & 7, S[0] >> 3 & 7);
        if (S[0] >> 15 & 1)
            TEX_REFUSE(skey ^ 9, "rendu : S# FORCE_UNNORMALIZED non géré, draw ignoré");
        if ((mx == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || my == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) &&
            bct == 3)
            TEX_REFUSE(skey ^ 10, "rendu : S# couleur de bordure lue en registre non gérée, draw ignoré");

        tex *t = &K.T[ik][b];
        uint32_t td = d3 ? dep : 0;
        if (!t->img || t->w != w || t->h != h || t->d != td || t->cube != cube || t->fmt != vf || t->swz != swz) {
            tex_free(ik, b);
            if (img_make(w, h, td, cube, vf, &t->img, &t->mem) || view_make(t->img, vf, swz, ik, &t->view)) {
                tex_free(ik, b);
                TEX_REFUSE(cfg ^ 11, "rendu : allocation d'une texture %ux%ux%u impossible, draw ignoré", w, h, dep);
            }
            t->w = w; t->h = h; t->d = td; t->cube = cube; t->fmt = vf; t->swz = swz;
        }
        uint32_t sk[4] = { S[0], S[1], S[2], S[3] };
        if (!t->smp || memcmp(t->skey, sk, sizeof sk)) {
            if (t->smp) { batch_end(); desc_write_img(ik, b, K.dview[ik], K.dsmp); vkDestroySampler(K.dev, t->smp, NULL); t->smp = VK_NULL_HANDLE; }
            static const VkBorderColor bc[3] = { VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
                                                 VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE };
            VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                        .magFilter = (mag & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                        .minFilter = (min & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                        .addressModeU = mx, .addressModeV = my,
                                        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                        .borderColor = bc[bct < 3 ? bct : 0] };
            if (vkCreateSampler(K.dev, &sci, NULL, &t->smp))
                TEX_REFUSE(skey ^ 12, "rendu : création du sampler impossible, draw ignoré");
            memcpy(t->skey, sk, sizeof sk);
        }
        total = (total + 15) & ~(VkDeviceSize)15;
        uint32_t layers = cube ? 6u : 1u;
        VkDeviceSize fbytes = (VkDeviceSize)tw * th * dep * tbpp;
        VkDeviceSize bytes = fbytes * layers;
        if (total + bytes > TSTAGE_MAX && !fresh) {
            /* Le lot en cours occupe le début du tampon : on le soumet et on
             * reprend ce draw depuis un tampon vide (les textures déjà lues
             * ont ok = 0, elles sont relues et renvoyées). */
            batch_end();
            fresh = 1;
            goto again;
        }
        if (total + bytes > TSTAGE_MAX)
            TEX_REFUSE(psa ^ 0x3000, "rendu : PS 0x%llx : textures > %u Mo, draw ignoré",
                       (unsigned long long)psa, TSTAGE_MAX >> 20);
        if (hbuf_need(&K.tstage, TSTAGE_MAX, VK_BUFFER_USAGE_TRANSFER_SRC_BIT))
            TEX_REFUSE(0x4000, "rendu : allocation du tampon de textures impossible, draw ignoré");
        size_t s64 = tbpp == 1 ? gt_64kb_size(tw, th)
                   : tbpp == 2 ? gt_64kb_size_16bpp(tw, th)
                   : tbpp == 4 ? gt_64kb_size_32bpp(tw, th)
                   : gt_64kb_size_64bpp(tw, th);
        size_t nt_face = own || sw == 0 ? (size_t)fbytes
                       : sw == 5 ? (d3 ? gt_4kb_s_3d_size(tw, th, dep, tbpp) : gt_4kb_s_size(tw, th, tbpp))
                       : s64 * dep;
        size_t nt = nt_face * layers;
        if (rt_overlap(base, nt)) vkr_flush();   /* la texture lit la cible résidente */
        if (nt > K.rawcap) {
            uint8_t *nr = realloc(K.raw, nt);
            if (!nr) TEX_REFUSE(cfg ^ 14, "rendu : tampon de lecture de %zu octets impossible, draw ignoré", nt);
            K.raw = nr; K.rawcap = nt;
        }
        if (t->ok && t->base == base && t->shlen == nt && t->ep == K.epoch) {
            t->up = 0; continue;
        }
        if (guest_read(base, K.raw, nt))
            TEX_REFUSE(cfg ^ 13, "rendu : texels de la texture 0x%llx (%ux%u) illisibles, draw ignoré",
                       (unsigned long long)base, w, h);
        /* Même adresse, même configuration, mêmes octets bruts : l'image est déjà à jour. */
        t->up = !(t->ok && t->base == base && t->shlen == nt && !memcmp(t->sh, K.raw, nt));
        t->ep = K.epoch;
        if (!t->up) continue;
        if (nt > t->shcap) {
            uint8_t *ns = realloc(t->sh, nt);
            if (!ns) TEX_REFUSE(cfg ^ 15, "rendu : copie de texture de %zu octets impossible, draw ignoré", nt);
            t->sh = ns; t->shcap = nt;
        }
        memcpy(t->sh, K.raw, nt);
        t->shlen = nt; t->base = base; t->ok = 0;   /* ok repasse à 1 une fois l'envoi enregistré */
        uint8_t *dst = (uint8_t *)K.tstage.map + total;
        for (uint32_t l = 0; l < layers; l++) {
            const uint8_t *src = K.raw + (size_t)l * nt_face;
            uint8_t *ldst = dst + (size_t)l * fbytes;
            if (own || sw == 0) memcpy(ldst, src, (size_t)fbytes);
            else if (sw == 5 && d3) gt_detile_4kb_s_3d(src, ldst, tw, th, dep, tbpp);
            else if (sw == 5) gt_detile_4kb_s(src, ldst, tw, th, tbpp);
            else if (sw == 24 && tbpp == 2) gt_detile_64kb_d_16bpp(src, ldst, tw, th);
            else if (sw == 24) gt_detile_64kb_d_32bpp(src, ldst, tw, th);
            else {
                size_t sb = (size_t)tw * th * tbpp;
                for (uint32_t z = 0; z < dep; z++) {
                    const uint8_t *zs = src + (size_t)z * s64;
                    uint8_t *zd = ldst + (size_t)z * sb;
                    if (tbpp == 1) gt_detile_64kb_r_x_8bpp(zs, zd, tw, th);
                    else if (tbpp == 4) gt_detile_64kb_r_x_32bpp(zs, zd, tw, th);
                    else gt_detile_64kb_r_x_64bpp(zs, zd, tw, th);
                }
            }
        }
        t->off = total;
        total += bytes;
    }
    /* Descripteurs après la boucle : une écriture qui change quelque chose
     * soumet le lot (qui lit l'ancien), sans toucher aux envois pas encore enregistrés. */
    for (unsigned k = 0; k < n; k++) {
        unsigned b = K.pc[slot].img[k].binding;
        int ik = K.pc[slot].img[k].dim3d;
        desc_write_img(ik, b, K.T[ik][b].view, K.T[ik][b].smp);
    }
    K.toff = total;                               /* après : batch_end remet toff à 0 */
    return 0;
}

/* Enregistre l'envoi des textures préparées (avant le render pass). */
static void tex_record(unsigned slot)
{
    for (unsigned k = 0; k < K.pc[slot].nimg; k++) {
        tex *t = &K.T[K.pc[slot].img[k].dim3d][K.pc[slot].img[k].binding];
        if (!t->up) continue;
        t->up = 0; t->ok = 1;
        VkBufferImageCopy r = { .bufferOffset = t->off,
                                .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, t->cube ? 6u : 1u },
                                .imageExtent = { t->w, t->h, t->d ? t->d : 1 } };
        img_barrier_on(t->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyBufferToImage(K.cb, K.tstage.buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        img_barrier_on(t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT);
    }
}

static int draw_inner(const pm4_state *s)
{
    if (K.state == 0) {
        K.state = init() ? -1 : 1;
        if (K.state < 0) LOG_ERR("rendu Vulkan indisponible : les draws ne seront pas rendus");
    }
    if (K.state < 0) return -1;

    uint64_t ps = ((uint64_t)SH(s, R_PGM_HI_PS) << 32 | SH(s, R_PGM_LO_PS)) << 8;
    uint64_t rt = ((uint64_t)(CX(s, R_CB0_BASE_EXT) & 0xFF) << 32 | CX(s, R_CB0_BASE)) << 8;
    uint32_t info = CX(s, R_CB0_INFO), a2 = CX(s, R_CB0_ATTRIB2);
    {   /* diagnostic (PS5EMU_RTWATCH=adresse) : draws visant cette cible, tout slot MRT */
        static uint64_t watch = 1; static int nw;
        if (watch == 1) { const char *e = getenv("PS5EMU_RTWATCH"); watch = e ? strtoull(e, NULL, 16) : 0; }
        if (watch && nw < 80)
            for (unsigned i = 0; i < 8; i++) {
                uint64_t b = ((uint64_t)(CX(s, R_CB0_BASE_EXT + i) & 0xFF) << 32 | CX(s, R_CB0_BASE + 0xF * i)) << 8;
                if (b != watch) continue;
                nw++;
                LOG_INFO("rtwatch : slot %u info 0x%08X a2 0x%08X ps 0x%llx cb0 0x%llx info0 0x%08X tmask 0x%08X cnt %u",
                         i, CX(s, R_CB0_INFO + 0xF * i), CX(s, R_CB0_ATTRIB2 + i), (unsigned long long)ps,
                         (unsigned long long)rt, info, CX(s, 0xA08E), s->draw_count);
                const uint32_t *u = &s->sh[R_USER_DATA_PS - PM4_SH_BASE];
                uint64_t pa = (uint64_t)u[0] | (uint64_t)(u[1] & 0xFFFF) << 32;
                uint32_t c[4] = {0};
                int rr = guest_read(pa, c, sizeof c);
                LOG_INFO("rtwatch : user ps %08X %08X %08X %08X -> 0x%llx [%d] %08X %08X %08X %08X",
                         u[0], u[1], u[2], u[3], (unsigned long long)pa, rr, c[0], c[1], c[2], c[3]);
            }
    }
    if (!ps || !rt) return 2;
    uint32_t format = info >> 2 & 0x1F, ntype = info >> 8 & 7, swap = info >> 11 & 3;
    /* FORMAT = COLOR_INVALID : CB0 désactivée, le draw n'écrit aucune couleur
     * (passe profondeur seule). La profondeur n'est pas émulée : rien à faire. */
    if (format == 0) { K.st_nocolor++; return 1; }
    int f = (format == 0xC && ntype == 7) ? 4
          : (format == 5 && ntype == 7) ? 5
          : (format == 9 && ntype == 0 && swap <= 1) ? 6 + (int)swap
          : (format == 0xA && (ntype == 0 || ntype == 6) && swap <= 1) ? (int)swap + (ntype == 6 ? 2 : 0) : -1;
    if (f < 0) {
        if (!K.warned_fmt) {
            K.warned_fmt = 1;
            LOG_ERR("rendu : cible CB_COLOR0_INFO=0x%08X non gérée (seul 8_8_8_8 UNORM/SRGB et 16_16_16_16 FLOAT)", info);
        }
        return 3;
    }
    /* CB_COLOR0_ATTRIB2 : MIP0_HEIGHT bits 0-13, MIP0_WIDTH bits 14-27 */
    uint32_t h = (a2 & 0x3FFF) + 1, w = (a2 >> 14 & 0x3FFF) + 1;
    uint32_t r2p = SH(s, R_RSRC2_PS), r2v = SH(s, R_RSRC2_VS);
    unsigned nuser = (r2p >> 1 & 0x1F) | ((r2p >> 27 & 1) << 5);
    if (nuser > GS_MAX_USER) nuser = GS_MAX_USER;
    uint64_t vsa = ((uint64_t)SH(s, R_PGM_HI_VS) << 32 | SH(s, R_PGM_LO_VS)) << 8;
    unsigned nuvs = (r2v >> 1 & 0x1F) | ((r2v >> 27 & 1) << 5);
    unsigned ruvs = R_USER_DATA_VS;
    int ngg = 0;
    if (!vsa) {                 /* pas de VS classique : programme NGG (ES/GS fusionné) */
        vsa = ((uint64_t)SH(s, R_PGM_HI_ES) << 32 | SH(s, R_PGM_LO_ES)) << 8;
        uint32_t r2g = SH(s, R_RSRC2_GS);
        nuvs = (r2g >> 1 & 0x1F) | ((r2g >> 27 & 1) << 5);
        ruvs = R_USER_DATA_GS;
        ngg = vsa != 0;
    }
    if (nuvs > GS_MAX_USER) nuvs = GS_MAX_USER;

    int fallback, uses_mem;
    unsigned slot;
    uint32_t bl = CX(s, R_CB_BLEND0);
    if (!(bl >> 30 & 1)) bl = 0;             /* mélange désactivé : une seule entrée de cache */
    {
        VkPipelineColorBlendAttachmentState chk;
        if (blend_state(bl, &chk)) {
            if (log_once((uint64_t)bl << 8 | 0x42))
                LOG_ERR("rendu : CB_BLEND0_CONTROL=0x%08X non géré (facteur SRC1/inconnu), draw ignoré", bl);
            return 4;
        }
    }
    uint32_t prim = s->uconfig[0x242] & 0x1Fu;
    VkPrimitiveTopology topo = prim == 1 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                             : prim == 2 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                             : prim == 3 ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP
                             : prim == 5 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN
                             : (prim == 6 || prim == 7 || prim == 17) ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                             : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipeline p = get_pipe(ps, vsa, ngg, f, nuser, nuvs, bl, topo, &fallback, &uses_mem, &slot);
    if (!p) return 5;
    /* VS traduit : nombre de sommets/indices (0 = indirect/inconnu, non géré). */
    uint32_t count = fallback ? 3 : s->draw_count;
    if (!fallback && !s->draw_indexed && (prim == 7 || prim == 17) && count == 3) count = 4;
    if (!count) {
        static int warned;
        if (!warned) { warned = 1; LOG_ERR("rendu : draw indirect (DRAW_INDIRECT...) pas encore géré, draw ignoré"); }
        return 6;
    }
    int indexed = !fallback && s->draw_indexed;
    VkDeviceSize ioff = 0;
    size_t isz = (s->index_type == 1) ? 4 : 2;
    if (indexed) {
        VkDeviceSize ibytes = (VkDeviceSize)count * isz;
        if (ibytes > IBUF_MAX || hbuf_need(&K.ibuf, IBUF_MAX, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return 7;
        if (K.ioff + ibytes > IBUF_MAX) batch_end();
        uint64_t ia = s->index_base + (uint64_t)s->index_offset * isz;
        if (rt_overlap(ia, ibytes)) vkr_flush();
        if (guest_read(ia, (uint8_t *)K.ibuf.map + K.ioff, (size_t)ibytes)) {
            if (log_once(ia ^ 0x1D00000000000000ull))
                LOG_ERR("rendu : tampon d'indices 0x%llx (%u indices) illisible, draw ignoré",
                        (unsigned long long)ia, count);
            return 7;
        }
        ioff = K.ioff;
        K.ioff = (K.ioff + ibytes + 15) & ~(VkDeviceSize)15;
    }
    /* Changement de cible : l'ancienne retourne d'abord en mémoire invitée. */
    if (K.dirty && K.rt_addr && (K.rt_addr != rt || K.w != w || K.h != h || K.fmt != f)) vkr_flush();
    if (target_need(w, h, f)) {
        LOG_ERR("rendu : allocation de la cible %ux%u impossible", w, h);
        return 8;
    }
    size_t bytes = (size_t)w * h * fmt_bpp(f);
    uint32_t pcb[PC_BYTES / 4];
    memcpy(pcb, &s->sh[R_USER_DATA_PS - PM4_SH_BASE], GS_MAX_USER * 4);
    memcpy(pcb + GS_MAX_USER, &s->sh[ruvs - PM4_SH_BASE], GS_MAX_USER * 4);
    pcb[2 * GS_MAX_USER] = 0;
    if (uses_mem) {
        const __typeof__(K.pc[0]) *pe = &K.pc[slot];
        uint64_t base = mem_base_loc(pe->mem, pe->nmem, pcb, nuser, 0);
        if (!fallback) base = mem_base_loc(pe->memv, pe->nmemv, pcb + GS_MAX_USER, nuvs, base);
        if (!pe->nmem && !pe->nmemv) {   /* aucune base localisée : heuristique sur les user SGPR */
            base = mem_base(pcb, nuser, 0, ps);
            if (!fallback) base = mem_base(pcb + GS_MAX_USER, nuvs, base, vsa);
        }
        uint64_t top = base;
        mem_vbuf_loc(pe->vb, pe->nvb, pcb, nuser, &base, &top);
        if (!fallback) mem_vbuf_loc(pe->vbv, pe->nvbv, pcb + GS_MAX_USER, nuvs, &base, &top);
        if (base >= (1ull << 47)) base = 0;
        base &= ~0xFFFull;
        pcb[2 * GS_MAX_USER] = (uint32_t)mem_fill(base);
        mem_aux_locs(pe->mem, pe->nmem, pcb, nuser, 0);
        mem_aux_locs(pe->vb, pe->nvb, pcb, nuser, 1);
        if (!fallback) {
            mem_aux_locs(pe->memv, pe->nmemv, pcb + GS_MAX_USER, nuvs, 0);
            mem_aux_locs(pe->vbv, pe->nvbv, pcb + GS_MAX_USER, nuvs, 1);
        }
    }
    if (K.pc[slot].nimg && tex_prepare(slot, pcb, nuser, pcb + GS_MAX_USER, nuvs)) return 9;
    /* mem_fill/tex_prepare ont pu renvoyer la cible : on la recharge alors. */
    /* Cible déjà dans K.img : dessinée depuis (dirty) ou renvoyée puis restée
     * protégée (aucune écriture invitée depuis). */
    int upload = !(K.rt_addr == rt && (K.dirty || atomic_load(&wp_on)));
    if (!upload && !K.dirty) K.st_reuse++;
    if (upload) {
        batch_end();                              /* le lot peut encore lire K.stage */
        /* Lecture protégée : une base CB0 non mappée (ex. BASE_EXT inattendu)
         * ignore le draw au lieu de planter. */
        if (guest_read(rt, K.stage.map, bytes)) {
            if (log_once(rt ^ 0x7E7E000000000000ull))
                LOG_ERR("rendu : cible couleur 0x%llx (%ux%u, BASE_EXT=0x%X) illisible, draw ignoré",
                        (unsigned long long)rt, w, h, CX(s, R_CB0_BASE_EXT));
            return 10;
        }
    }

    {   /* diagnostic (PS5EMU_RTDBG) : état du draw sur la cible, borné */
        static int dbg = -1, nlog;
        if (dbg < 0) dbg = getenv("PS5EMU_RTDBG") != NULL;
        if (dbg && f == 4 && nlog < 60) {
            nlog++;
            LOG_INFO("rtdbg draw : rt 0x%llx %ux%u ps 0x%llx vs 0x%llx fb %d bl 0x%08X tmask 0x%08X colfmt 0x%08X "
                     "cbctl 0x%08X vp %g,%g,%g,%g up %d cnt %u prim %u idx %d nimg %u",
                     (unsigned long long)rt, w, h, (unsigned long long)ps, (unsigned long long)vsa, fallback, bl,
                     CX(s, 0xA08E), CX(s, 0xA1C5), CX(s, 0xA202),
                     u2f(CX(s, R_VPORT_XSCALE)), u2f(CX(s, R_VPORT_XSCALE + 1)),
                     u2f(CX(s, R_VPORT_XSCALE + 2)), u2f(CX(s, R_VPORT_XSCALE + 3)),
                     upload, count, prim, indexed, K.pc[slot].nimg);
        }
    }
    rec_begin();
    tex_record(slot);
    if (!upload && !K.img_src) {
        /* Render pass précédent du lot sur K.img : le render pass n'a pas de
         * dépendance de sous-passe, l'ordre des écritures couleur est imposé ici. */
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT };
        vkCmdPipelineBarrier(K.cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    if (!upload && K.img_src)
        img_barrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_ACCESS_TRANSFER_READ_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    if (upload) {
        VkBufferImageCopy reg = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                  .imageExtent = { w, h, 1 } };
        img_barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyBufferToImage(K.cb, K.stage.buf, K.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        img_barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    }

    VkRenderPassBeginInfo rb = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                 .renderPass = K.rp[f], .framebuffer = K.fb,
                                 .renderArea = { { 0, 0 }, { w, h } } };
    vkCmdBeginRenderPass(K.cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(K.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    /* Viewport 0 du jeu : écran = scale * ndc + offset (PA_CL_VPORT_*). Vulkan
     * calcule écran = y + hauteur/2 * (ndc + 1), d'où y = offset - scale et
     * hauteur = 2 * scale. Registres à 0 : toute la cible. */
    VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
    float vxs = u2f(CX(s, R_VPORT_XSCALE)), vxo = u2f(CX(s, R_VPORT_XSCALE + 1));
    float vys = u2f(CX(s, R_VPORT_XSCALE + 2)), vyo = u2f(CX(s, R_VPORT_XSCALE + 3));
    if (vxs != 0.0f && vys != 0.0f) {
        vp.x = vxo - vxs; vp.width = 2.0f * vxs;
        vp.y = vyo - vys; vp.height = 2.0f * vys;
        if (vp.width < 0) {                       /* Vulkan interdit une largeur négative */
            static int warned;
            if (!warned++) LOG_ERR("rendu : viewport X miroir (XSCALE < 0) non géré, image non retournée en X");
            vp.x += vp.width; vp.width = -vp.width;
        }
        if (vp.height < 0 && !K.has_m1) {
            static int warned;
            if (!warned++) LOG_ERR("rendu : viewport Y inversé demandé mais VK_KHR_maintenance1 absent, image retournée");
            vp.y += vp.height; vp.height = -vp.height;
        }
    }
    VkRect2D sc = { { 0, 0 }, { w, h } };
    vkCmdSetViewport(K.cb, 0, 1, &vp);
    vkCmdSetScissor(K.cb, 0, 1, &sc);
    {
        float bc[4];
        memcpy(bc, &CX(s, R_CB_BLEND_RED), sizeof bc);
        vkCmdSetBlendConstants(K.cb, bc);
    }
    vkCmdBindDescriptorSets(K.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, K.layout, 0, 1, &K.dset, 0, NULL);
    vkCmdPushConstants(K.cb, K.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, PC_BYTES, pcb);
    if (indexed) {
        vkCmdBindIndexBuffer(K.cb, K.ibuf.buf, ioff, isz == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(K.cb, count, s->num_instances ? s->num_instances : 1, 0, 0, 0);
    } else {
        vkCmdDraw(K.cb, count, s->num_instances ? s->num_instances : 1, 0, 0);
    }
    vkCmdEndRenderPass(K.cb);
    /* Pas de soumission ici : le draw reste dans le lot jusqu'au prochain point
     * de synchro (batch_end). Un échec du lot oublie alors cible et textures. */
    K.rt_addr = rt;
    K.dirty = 1;
    K.img_src = 0;
    K.st_draws++;
    lrt_note(rt, w, h);
    return 0;
}

static const char *const skip_name[11] = {
    "rendu", "sans couleur", "sans PS ni cible", "format CB0", "mélange", "pipeline",
    "indirect", "indices", "allocation cible", "textures", "cible illisible" };

/* Statistiques par raison et par cible CB0 (table fixe, pas d'allocation). */
int vkr_draw(const pm4_state *s)
{
    int r = draw_inner(s);
    if (r < 0) return r;
    K.st_skip[r]++;
    uint64_t rt = ((uint64_t)(CX(s, R_CB0_BASE_EXT) & 0xFF) << 32 | CX(s, R_CB0_BASE)) << 8;
    uint32_t a2 = CX(s, R_CB0_ATTRIB2), info = CX(s, R_CB0_INFO);
    for (unsigned i = 0; i < 16; i++) {
        if (K.st_rt[i].rt != rt && K.st_rt[i].ok + K.st_rt[i].ko) continue;
        K.st_rt[i].rt = rt; K.st_rt[i].info = info;
        K.st_rt[i].h = (a2 & 0x3FFF) + 1; K.st_rt[i].w = (a2 >> 14 & 0x3FFF) + 1;
        if (r) K.st_rt[i].ko++; else K.st_rt[i].ok++;
        break;
    }
    return r ? 1 : 0;
}

/* Renvoie la cible résidente en mémoire invitée si elle a été dessinée, puis
 * l'oublie : le prochain draw relira la mémoire invitée (écritures CPU). */
void vkr_invalidate(void) { K.epoch++; }

void vkr_flush(void)
{
    K.epoch++;   /* la cible renvoyée modifie la mémoire invitée */
    uint64_t rt = K.rt_addr;
    if (K.state <= 0 || !rt || !K.dirty) {
        if (K.state > 0) batch_end();             /* synchro : le lot part quand même */
        K.st_empty++;
        return;
    }
    K.dirty = 0;   /* K.img reste résidente : voir la protection plus bas */
    K.st_flush++;
    uint32_t w = K.w, h = K.h;
    VkBufferImageCopy reg = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                              .imageExtent = { w, h, 1 } };
    rec_begin();                                  /* à la suite des draws du lot */
    img_barrier(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdCopyImageToBuffer(K.cb, K.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, K.stage.buf, 1, &reg);
    VkBufferMemoryBarrier hb = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                 .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                                 .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .buffer = K.stage.buf, .size = VK_WHOLE_SIZE };
    vkCmdPipelineBarrier(K.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         0, NULL, 1, &hb, 0, NULL);
    if (batch_end()) {
        static int warned;
        if (!warned++) LOG_ERR("rendu : relecture de la cible 0x%llx échouée, mémoire invitée non mise à jour",
                               (unsigned long long)rt);
        K.rt_addr = 0;
        return;
    }
    K.img_src = 1;
    size_t bytes = (size_t)w * h * fmt_bpp(K.fmt);
    wp_off();
    memcpy((void *)(uintptr_t)rt, K.stage.map, bytes);
    {   /* diagnostic (PS5EMU_RTDBG) : octets non nuls renvoyés, hors chemin chaud */
        static int dbg = -1;
        if (dbg < 0) dbg = getenv("PS5EMU_RTDBG") != NULL;
        if (dbg) {
            const uint8_t *p = K.stage.map;
            size_t nz = 0;
            for (size_t i = 0; i < bytes; i++) nz += p[i] != 0;
            LOG_INFO("rtdbg : cible 0x%llx %ux%u fmt %d : %zu/%zu octets non nuls",
                     (unsigned long long)rt, w, h, K.fmt, nz, bytes);
        }
    }
    /* Pages entièrement couvertes par la cible seulement : une page partagée
     * avec d'autres données ferait recharger la cible à chaque écriture voisine. */
    uint64_t a = (rt + 0xFFF) & ~0xFFFull, e = (rt + bytes) & ~0xFFFull;
    if (sa_set && rt == a && e > a) {
        atomic_store(&wp_a, a);
        atomic_store(&wp_n, (size_t)(e - a));
        if (!mprotect((void *)(uintptr_t)a, (size_t)(e - a), PROT_READ)) atomic_store(&wp_on, 1);
        else atomic_store(&wp_n, 0);
    }
}

void vkr_shutdown(void)
{
    vkr_flush();
    batch_end();
    wp_off();
    atomic_store(&wp_n, 0);
    if (K.st_draws) LOG_INFO("rendu : %llu draw(s), %llu relecture(s) de cible, %llu synchro(s) sans cible, "
                             "%llu rechargement(s) de cible évité(s), %llu draw(s) sans couleur (CB0 désactivée)",
                             (unsigned long long)K.st_draws, (unsigned long long)K.st_flush,
                             (unsigned long long)K.st_empty, (unsigned long long)K.st_reuse,
                             (unsigned long long)K.st_nocolor);
    for (unsigned i = 1; i < 11; i++)
        if (K.st_skip[i]) LOG_INFO("rendu : %llu draw(s) ignoré(s) : %s", (unsigned long long)K.st_skip[i], skip_name[i]);
    for (unsigned i = 0; i < 16 && K.st_rt[i].ok + K.st_rt[i].ko; i++)
        LOG_INFO("rendu : cible 0x%llx %ux%u INFO=0x%X : %u rendu(s), %u ignoré(s)",
                 (unsigned long long)K.st_rt[i].rt, K.st_rt[i].w, K.st_rt[i].h, K.st_rt[i].info,
                 K.st_rt[i].ok, K.st_rt[i].ko);
    free(K.raw);
    if (K.dev) {
        vkDeviceWaitIdle(K.dev);
        for (unsigned i = 0; i < NPIPE; i++) if (K.pc[i].p) vkDestroyPipeline(K.dev, K.pc[i].p, NULL);
        target_free();
        for (int ik = 0; ik < 3; ik++) {
            for (unsigned i = 0; i < GS_MAX_IMG; i++) tex_free(ik, i);
            if (K.dview[ik]) vkDestroyImageView(K.dev, K.dview[ik], NULL);
            if (K.dimg[ik])  vkDestroyImage(K.dev, K.dimg[ik], NULL);
            if (K.dmem[ik])  vkFreeMemory(K.dev, K.dmem[ik], NULL);
        }
        hbuf_free(&K.tstage);
        hbuf_free(&K.ibuf);
        if (K.dsmp)  vkDestroySampler(K.dev, K.dsmp, NULL);
        hbuf_free(&K.stage);
        hbuf_free(&K.mem);
        if (K.dpool)  vkDestroyDescriptorPool(K.dev, K.dpool, NULL);
        if (K.dsl)    vkDestroyDescriptorSetLayout(K.dev, K.dsl, NULL);
        for (int f = 0; f < NFMT; f++) if (K.rp[f]) vkDestroyRenderPass(K.dev, K.rp[f], NULL);
        if (K.layout) vkDestroyPipelineLayout(K.dev, K.layout, NULL);
        if (K.vs)     vkDestroyShaderModule(K.dev, K.vs, NULL);
        if (K.fence)  vkDestroyFence(K.dev, K.fence, NULL);
        if (K.pool)   vkDestroyCommandPool(K.dev, K.pool, NULL);
        vkDestroyDevice(K.dev, NULL);
    }
    if (K.inst) vkDestroyInstance(K.inst, NULL);
    if (sa_set) { sigaction(SIGSEGV, &old_sa, NULL); sa_set = 0; }
    memset(&K, 0, sizeof K);
}

#endif
