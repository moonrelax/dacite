/* Présentation Vulkan : tampon invité (CPU) → tampon de transfert → image
 * intermédiaire → blit mis à l'échelle dans l'image de la swapchain.
 * Aucun shader : uniquement des commandes de transfert. Thread principal. */
#include "vk_present.h"

#ifndef HAVE_VULKAN

int  vkp_init(SDL_Window *w, int vsync) { (void)w; (void)vsync; return -1; }
int  vkp_present(const void *px, uint32_t w, uint32_t h, uint32_t pitch_px, int rgba, int keep)
{ (void)px; (void)w; (void)h; (void)pitch_px; (void)rgba; (void)keep; return -1; }
int  vkp_read_dump(uint8_t *rgb, uint32_t w, uint32_t h) { (void)rgb; (void)w; (void)h; return -1; }
void vkp_resize(void) {}
void vkp_shutdown(void) {}

#else

#include "log.h"
#include <vulkan/vulkan.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <stdlib.h>
#include <string.h>

#define NF     2    /* images en vol */
#define MAXIMG 8    /* images de swapchain au plus */

typedef struct { VkBuffer buf; VkDeviceMemory mem; void *map; VkDeviceSize size; } hbuf;

static struct {
    SDL_Window      *win;
    int              vsync, ready;
    VkInstance       inst;
    VkSurfaceKHR     surf;
    VkPhysicalDevice pd;
    VkPhysicalDeviceMemoryProperties memp;
    VkDevice         dev;
    VkQueue          q;
    uint32_t         qf;
    /* swapchain */
    VkSwapchainKHR   sc;
    VkFormat         sc_fmt;
    VkExtent2D       ext;
    uint32_t         nimg;
    VkImage          img[MAXIMG];
    VkSemaphore      done[MAXIMG];
    int              sc_src, need_resize;
    /* images en vol */
    VkCommandPool    pool;
    struct { VkCommandBuffer cb; VkFence fence; VkSemaphore acq; hbuf stage, rb; } f[NF];
    uint32_t         fi;
    /* image intermédiaire à la taille de l'invité */
    VkImage          im;
    VkDeviceMemory   im_mem;
    uint32_t         im_w, im_h;
    VkFormat         im_fmt;
    int              im_linear;
    /* dernière image relue pour --dump-frame */
    int              kept, kept_rgba;
    uint32_t         kept_f, kept_w, kept_h;
} K;

static int memtype(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < K.memp.memoryTypeCount; i++)
        if ((bits >> i & 1) && (K.memp.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

static void hbuf_free(hbuf *b)
{
    if (b->buf) vkDestroyBuffer(K.dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(K.dev, b->mem, NULL);   /* libère aussi le mappage */
    memset(b, 0, sizeof *b);
}

/* Tampon hôte (visible et cohérent), mappé en permanence. Ne réalloue que s'il grandit. */
static int hbuf_need(hbuf *b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= size) return 0;
    hbuf_free(b);
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                              .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    if (vkCreateBuffer(K.dev, &bi, NULL, &b->buf)) return -1;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(K.dev, b->buf, &mr);
    int mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) { hbuf_free(b); return -1; }
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (vkAllocateMemory(K.dev, &ai, NULL, &b->mem) || vkBindBufferMemory(K.dev, b->buf, b->mem, 0) ||
        vkMapMemory(K.dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map)) { hbuf_free(b); return -1; }
    b->size = size;
    return 0;
}

static void sc_destroy_sems(void)
{
    for (uint32_t i = 0; i < MAXIMG; i++)
        if (K.done[i]) { vkDestroySemaphore(K.dev, K.done[i], NULL); K.done[i] = VK_NULL_HANDLE; }
}

/* (Re)crée la swapchain. 0 = prête, 1 = fenêtre de taille nulle (image sautée), -1 = erreur. */
static int sc_create(void)
{
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(K.pd, K.surf, &caps)) return -1;
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        int w, h;
        SDL_Vulkan_GetDrawableSize(K.win, &w, &h);
        ext.width = (uint32_t)(w < 0 ? 0 : w);
        ext.height = (uint32_t)(h < 0 ? 0 : h);
        if (ext.width < caps.minImageExtent.width) ext.width = caps.minImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.width > caps.maxImageExtent.width) ext.width = caps.maxImageExtent.width;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    if (!ext.width || !ext.height) return 1;   /* fenêtre réduite */
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        LOG_ERR("Vulkan : la swapchain n'accepte pas les transferts");
        return -1;
    }

    VkSurfaceFormatKHR fmts[64];
    uint32_t nf = 64;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(K.pd, K.surf, &nf, fmts) < 0 || !nf) return -1;
    VkSurfaceFormatKHR sf = fmts[0];
    if (nf == 1 && fmts[0].format == VK_FORMAT_UNDEFINED) {
        sf.format = VK_FORMAT_B8G8R8A8_UNORM;
        sf.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    } else {
        for (uint32_t i = 0; i < nf; i++)
            if ((fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) &&
                fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    }

    VkPresentModeKHR pm[16];
    uint32_t np = 16;
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(K.pd, K.surf, &np, pm) < 0) np = 0;
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;   /* toujours disponible */
    if (!K.vsync) {
        int has_mb = 0, has_im = 0;
        for (uint32_t i = 0; i < np; i++) {
            if (pm[i] == VK_PRESENT_MODE_MAILBOX_KHR) has_mb = 1;
            if (pm[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) has_im = 1;
        }
        mode = has_mb ? VK_PRESENT_MODE_MAILBOX_KHR : has_im ? VK_PRESENT_MODE_IMMEDIATE_KHR : mode;
    }

    uint32_t n = caps.minImageCount + 1;
    if (caps.maxImageCount && n > caps.maxImageCount) n = caps.maxImageCount;
    if (n > MAXIMG) n = MAXIMG;
    VkCompositeAlphaFlagBitsKHR ca = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & ca))
        for (uint32_t b = 1; b; b <<= 1)
            if (caps.supportedCompositeAlpha & b) { ca = (VkCompositeAlphaFlagBitsKHR)b; break; }

    int src = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = K.surf, .minImageCount = n,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace,
        .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | (src ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = ca,
        .presentMode = mode, .clipped = VK_TRUE, .oldSwapchain = K.sc,
    };
    VkSwapchainKHR sc;
    VkResult r = vkCreateSwapchainKHR(K.dev, &ci, NULL, &sc);
    if (K.sc) vkDestroySwapchainKHR(K.dev, K.sc, NULL);
    K.sc = VK_NULL_HANDLE;
    sc_destroy_sems();
    if (r) { LOG_ERR("Vulkan : vkCreateSwapchainKHR = %d", (int)r); return -1; }
    K.sc = sc;

    uint32_t ni = 0;
    vkGetSwapchainImagesKHR(K.dev, sc, &ni, NULL);
    if (!ni || ni > MAXIMG) { LOG_ERR("Vulkan : %u images de swapchain", ni); return -1; }
    if (vkGetSwapchainImagesKHR(K.dev, sc, &ni, K.img)) return -1;
    VkSemaphoreCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (uint32_t i = 0; i < ni; i++)
        if (vkCreateSemaphore(K.dev, &si, NULL, &K.done[i])) return -1;
    K.nimg = ni;
    K.ext = ext;
    K.sc_fmt = sf.format;
    K.sc_src = src;
    K.need_resize = 0;
    return 0;
}

static void im_destroy(void)
{
    if (K.im) vkDestroyImage(K.dev, K.im, NULL);
    if (K.im_mem) vkFreeMemory(K.dev, K.im_mem, NULL);
    K.im = VK_NULL_HANDLE; K.im_mem = VK_NULL_HANDLE; K.im_w = K.im_h = 0;
}

static int im_create(uint32_t w, uint32_t h, VkFormat fmt)
{
    vkDeviceWaitIdle(K.dev);
    im_destroy();
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(K.pd, fmt, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        LOG_ERR("Vulkan : format %d non utilisable comme source de blit", (int)fmt);
        return -1;
    }
    K.im_linear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt, .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vkCreateImage(K.dev, &ci, NULL, &K.im)) return -1;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(K.dev, K.im, &mr);
    int mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) mt = memtype(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || vkAllocateMemory(K.dev, &ai, NULL, &K.im_mem) ||
        vkBindImageMemory(K.dev, K.im, K.im_mem, 0)) { im_destroy(); return -1; }
    K.im_w = w; K.im_h = h; K.im_fmt = fmt;
    return 0;
}

static int pick_device(void)
{
    VkPhysicalDevice pds[16];
    uint32_t n = 16;
    if (vkEnumeratePhysicalDevices(K.inst, &n, pds) < 0 || !n) return -1;
    int best = -1, best_score = -1;
    uint32_t best_qf = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, NULL);
        VkQueueFamilyProperties qp[32];
        if (nq > 32) nq = 32;
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, qp);
        for (uint32_t f = 0; f < nq; f++) {
            VkBool32 pres = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(pds[i], f, K.surf, &pres);
            if (!(qp[f].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !pres) continue;   /* le blit exige une file graphique */
            VkPhysicalDeviceProperties pp;
            vkGetPhysicalDeviceProperties(pds[i], &pp);
            int score = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                        pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
            if (score > best_score) { best = (int)i; best_score = score; best_qf = f; }
            break;
        }
    }
    if (best < 0) return -1;
    K.pd = pds[best];
    K.qf = best_qf;
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(K.pd, &pp);
    LOG_INFO("Vulkan : %s", pp.deviceName);
    return 0;
}

int vkp_init(SDL_Window *w, int vsync)
{
    memset(&K, 0, sizeof K);
    K.win = w;
    K.vsync = vsync;

    unsigned ne = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(w, &ne, NULL)) goto sdl_fail;
    const char **ext = calloc(ne ? ne : 1, sizeof *ext);
    if (!ext || !SDL_Vulkan_GetInstanceExtensions(w, &ne, ext)) { free(ext); goto sdl_fail; }
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "ps5emu",
                              .pEngineName = "ps5emu", .apiVersion = VK_API_VERSION_1_0 };
    VkInstanceCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                .enabledExtensionCount = ne, .ppEnabledExtensionNames = ext };
    VkResult r = vkCreateInstance(&ii, NULL, &K.inst);
    free(ext);
    if (r) { LOG_ERR("Vulkan : vkCreateInstance = %d", (int)r); goto fail; }
    if (!SDL_Vulkan_CreateSurface(w, K.inst, &K.surf)) goto sdl_fail;
    if (pick_device()) { LOG_ERR("Vulkan : aucun GPU avec file graphique et présentation"); goto fail; }
    vkGetPhysicalDeviceMemoryProperties(K.pd, &K.memp);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                   .queueFamilyIndex = K.qf, .queueCount = 1, .pQueuePriorities = &prio };
    const char *dext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qi, .enabledExtensionCount = 1, .ppEnabledExtensionNames = dext };
    if ((r = vkCreateDevice(K.pd, &di, NULL, &K.dev))) { LOG_ERR("Vulkan : vkCreateDevice = %d", (int)r); goto fail; }
    vkGetDeviceQueue(K.dev, K.qf, 0, &K.q);

    VkCommandPoolCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = K.qf };
    if (vkCreateCommandPool(K.dev, &pi, NULL, &K.pool)) goto fail;
    VkCommandBuffer cbs[NF];
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = K.pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = NF };
    if (vkAllocateCommandBuffers(K.dev, &ai, cbs)) goto fail;
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (int i = 0; i < NF; i++) {
        K.f[i].cb = cbs[i];
        if (vkCreateFence(K.dev, &fci, NULL, &K.f[i].fence) ||
            vkCreateSemaphore(K.dev, &sci, NULL, &K.f[i].acq)) goto fail;
    }
    if (sc_create() < 0) goto fail;   /* 1 (fenêtre réduite) : recréée à la première image */
    if (!K.sc) K.need_resize = 1;
    K.ready = 1;
    LOG_INFO("Vulkan : swapchain %ux%u, %u images, %s", K.ext.width, K.ext.height, K.nimg,
             K.vsync ? "vsync" : "sans vsync");
    return 0;

sdl_fail:
    LOG_ERR("Vulkan : %s", SDL_GetError());
fail:
    vkp_shutdown();
    return -1;
}

void vkp_resize(void) { K.need_resize = 1; }

static void img_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to,
                        VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = sa, .dstAccessMask = da,
        .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cb, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}

int vkp_present(const void *px, uint32_t w, uint32_t h, uint32_t pitch_px, int rgba, int keep)
{
    if (!K.ready || !px || !w || !h || pitch_px < w) return -1;
    if (K.need_resize) {
        vkDeviceWaitIdle(K.dev);
        int r = sc_create();
        if (r) return r > 0 ? 0 : -1;   /* fenêtre réduite : image sautée */
    }
    const VkPipelineStageFlags XFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkFormat fmt = rgba ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
    if ((K.im_w != w || K.im_h != h || K.im_fmt != fmt) && im_create(w, h, fmt)) return -1;

    __typeof__(&K.f[0]) fr = &K.f[K.fi];
    vkWaitForFences(K.dev, 1, &fr->fence, VK_TRUE, UINT64_MAX);
    VkDeviceSize bytes = ((VkDeviceSize)(h - 1) * pitch_px + w) * 4;
    if (hbuf_need(&fr->stage, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) return -1;
    if (keep && hbuf_need(&fr->rb, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return -1;

    uint32_t ii;
    VkResult r = vkAcquireNextImageKHR(K.dev, K.sc, UINT64_MAX, fr->acq, VK_NULL_HANDLE, &ii);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { K.need_resize = 1; return 0; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return -1;
    if (r == VK_SUBOPTIMAL_KHR) K.need_resize = 1;
    memcpy(fr->stage.map, px, (size_t)bytes);

    /* rectangle de destination : mise à l'échelle sans déformation, centrée */
    uint32_t ew = K.ext.width, eh = K.ext.height, dw, dh;
    if ((uint64_t)ew * h <= (uint64_t)eh * w) { dw = ew; dh = (uint32_t)((uint64_t)ew * h / w); }
    else { dh = eh; dw = (uint32_t)((uint64_t)eh * w / h); }
    if (!dw) dw = 1;
    if (!dh) dh = 1;
    int32_t dx = (int32_t)((ew - dw) / 2), dy = (int32_t)((eh - dh) / 2);
    VkImage sc_img = K.img[ii];

    VkCommandBuffer cb = fr->cb;
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkBeginCommandBuffer(cb, &bi);

    /* 1. tampon de transfert → image intermédiaire (attend la lecture de l'image précédente) */
    img_barrier(cb, K.im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT, XFER, XFER);
    VkBufferImageCopy up = { .bufferRowLength = pitch_px, .bufferImageHeight = h,
                             .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageExtent = { w, h, 1 } };
    vkCmdCopyBufferToImage(cb, fr->stage.buf, K.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
    img_barrier(cb, K.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, XFER, XFER);

    /* 2. image de swapchain : fond noir puis blit */
    img_barrier(cb, sc_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT, XFER, XFER);
    VkClearColorValue black = { .float32 = { 0, 0, 0, 1 } };
    VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(cb, sc_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
    img_barrier(cb, sc_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, XFER, XFER);
    VkImageBlit bl = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { dx, dy, 0 }, { dx + (int32_t)dw, dy + (int32_t)dh, 1 } },
    };
    int same = dw == w && dh == h;
    vkCmdBlitImage(cb, K.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &bl, (same || !K.im_linear) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);

    /* 3. relecture éventuelle (--dump-frame) : l'image de la fenêtre si elle est
     *    à la taille de l'invité, sinon l'image intermédiaire. */
    VkImageLayout sc_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkAccessFlags sc_access = VK_ACCESS_TRANSFER_WRITE_BIT;
    if (keep) {
        VkBufferImageCopy dn = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { w, h, 1 } };
        if (same && K.sc_src) {
            img_barrier(cb, sc_img, sc_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, XFER, XFER);
            sc_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            sc_access = 0;
            dn.imageOffset = (VkOffset3D){ dx, dy, 0 };
            vkCmdCopyImageToBuffer(cb, sc_img, sc_layout, fr->rb.buf, 1, &dn);
            K.kept_rgba = K.sc_fmt == VK_FORMAT_R8G8B8A8_UNORM || K.sc_fmt == VK_FORMAT_R8G8B8A8_SRGB;
        } else {
            vkCmdCopyImageToBuffer(cb, K.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fr->rb.buf, 1, &dn);
            K.kept_rgba = rgba;
        }
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
        vkCmdPipelineBarrier(cb, XFER, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    img_barrier(cb, sc_img, sc_layout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, sc_access, 0,
                XFER, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    if (vkEndCommandBuffer(cb)) return -1;

    vkResetFences(K.dev, 1, &fr->fence);
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .waitSemaphoreCount = 1, .pWaitSemaphores = &fr->acq, .pWaitDstStageMask = &XFER,
                        .commandBufferCount = 1, .pCommandBuffers = &cb,
                        .signalSemaphoreCount = 1, .pSignalSemaphores = &K.done[ii] };
    if (vkQueueSubmit(K.q, 1, &si, fr->fence)) return -1;
    VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                            .waitSemaphoreCount = 1, .pWaitSemaphores = &K.done[ii],
                            .swapchainCount = 1, .pSwapchains = &K.sc, .pImageIndices = &ii };
    r = vkQueuePresentKHR(K.q, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) K.need_resize = 1;
    else if (r) return -1;

    if (keep) { K.kept = 1; K.kept_f = K.fi; K.kept_w = w; K.kept_h = h; }
    K.fi = (K.fi + 1) % NF;
    return 0;
}

int vkp_read_dump(uint8_t *rgb, uint32_t w, uint32_t h)
{
    if (!K.ready || !K.kept || K.kept_w != w || K.kept_h != h) return -1;
    vkWaitForFences(K.dev, 1, &K.f[K.kept_f].fence, VK_TRUE, UINT64_MAX);
    const uint8_t *p = K.f[K.kept_f].rb.map;
    int ri = K.kept_rgba ? 0 : 2, bi = K.kept_rgba ? 2 : 0;
    for (size_t i = 0, n = (size_t)w * h; i < n; i++, p += 4, rgb += 3) {
        rgb[0] = p[ri]; rgb[1] = p[1]; rgb[2] = p[bi];
    }
    return 0;
}

void vkp_shutdown(void)
{
    if (K.dev) {
        vkDeviceWaitIdle(K.dev);
        for (int i = 0; i < NF; i++) {
            hbuf_free(&K.f[i].stage);
            hbuf_free(&K.f[i].rb);
            if (K.f[i].fence) vkDestroyFence(K.dev, K.f[i].fence, NULL);
            if (K.f[i].acq) vkDestroySemaphore(K.dev, K.f[i].acq, NULL);
        }
        im_destroy();
        sc_destroy_sems();
        if (K.sc) vkDestroySwapchainKHR(K.dev, K.sc, NULL);
        if (K.pool) vkDestroyCommandPool(K.dev, K.pool, NULL);
        vkDestroyDevice(K.dev, NULL);
    }
    if (K.surf) vkDestroySurfaceKHR(K.inst, K.surf, NULL);
    if (K.inst) vkDestroyInstance(K.inst, NULL);
    memset(&K, 0, sizeof K);
}

#endif
