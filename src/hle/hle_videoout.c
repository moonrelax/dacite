/* VideoOut HLE : les tampons d'affichage de l'invité sont présentés par Vulkan
 * (vk_present.c), ou par SDL_Renderer en repli.
 *
 * Chemin chaud (thread invité, sceVideoOutSubmitFlip) : une entrée poussée
 * dans un anneau sans allocation, puis sem_post. Le thread principal
 * (video_pump) vide l'anneau, ne présente que la dernière image et signale
 * les événements de flip. SDL n'est touché que depuis le thread principal. */
#include "hle.h"
#include "hle_int.h"
#include "log.h"
#include "vk_present.h"
#include <SDL2/SDL.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SCE_OK 0
#define VO_ERR_INVALID_VALUE   ((int)0x80290001)
#define VO_ERR_INVALID_ADDRESS ((int)0x80290002)
#define VO_ERR_INVALID_HANDLE  ((int)0x8029000B)
#define VO_ERR_INVALID_INDEX   ((int)0x80290005)

#define VO_HANDLE   1
#define MAX_BUFS    16
#define RING        64             /* puissance de deux */
#define MAX_EVENTS  8
#define EVFILT_VIDEO_OUT (-13)
#define VO_EVENT_FLIP 0

#define FMT_A8R8G8B8 0x80000000u
#define FMT_A8B8G8R8 0x80002200u

typedef struct {
    int32_t  pixelFormat, tilingMode, aspectRatio;
    uint32_t width, height, pitchInPixel, option, reserved0;
    uint64_t reserved1;
} vo_attr;

typedef struct {
    uint64_t count, processTime, tsc;
    int64_t  flipArg;
    uint64_t submitTsc, reserved0;
    int32_t  gcQueueNum, flipPendingNum, currentBuffer;
    uint32_t reserved1;
} vo_flip_status;

typedef struct {
    uint32_t fullWidth, fullHeight, paneWidth, paneHeight;
    uint64_t refreshRate;
    float    screenSizeInInch;
    uint16_t flags, reserved0;
    uint32_t reserved1[3];
} vo_resolution;

typedef struct { int idx; int64_t arg; uint64_t t; } flip_req;

static struct {
    int        open;
    vo_attr    attr;
    void      *bufs[MAX_BUFS];
    int        nbufs;

    flip_req   ring[RING];
    _Atomic uint32_t head, tail;     /* head : producteur, tail : consommateur */
    atomic_flag prod_lock;

    _Atomic uint64_t submitted, presented;
    _Atomic int64_t  last_arg;
    _Atomic int      cur_buf;
    _Atomic uint64_t last_present_ns, last_submit_ns;

    equeue    *evq[MAX_EVENTS];
    int        evslot[MAX_EVENTS];
    int        nev;
    pthread_mutex_t ev_mx;

    /* thread principal uniquement */
    SDL_Window   *win;
    SDL_Renderer *ren;
    SDL_Texture  *tex;
    uint32_t      tex_w, tex_h, tex_fmt;
    int           sdl_failed;
    uint64_t      first_present_ns, frames;
    uint8_t      *dump;            /* dernière image en RGB24 (si --dump-frame) */
    uint32_t      dump_w, dump_h;
    int           dump_from_sdl;   /* 0 tampon invité, 1 rendu SDL relu, 2 rendu Vulkan relu */
    int           use_vk;
    int           show_fps;        /* Alt+F11 */
    double        fps;
    uint64_t      fps_t0, fps_n;
    uint32_t     *osd;             /* copie de l'image avec le compteur FPS dessiné dessus */
    size_t        osd_cap;
} V = { .prod_lock = ATOMIC_FLAG_INIT, .ev_mx = PTHREAD_MUTEX_INITIALIZER, .cur_buf = -1 };

/* ---- fonctions invitées ---- */

static int sceVideoOutOpen(int user, int bus, int index, const void *param)
{
    (void)user; (void)index; (void)param;
    if (bus != 0) return VO_ERR_INVALID_VALUE;
    if (V.open) return VO_ERR_INVALID_VALUE;   /* un seul port principal */
    V.open = 1;
    return VO_HANDLE;
}

static int sceVideoOutClose(int h)
{
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    V.open = 0;
    return SCE_OK;
}

static void sceVideoOutSetBufferAttribute(vo_attr *a, uint32_t fmt, uint32_t tiling, uint32_t aspect,
                                          uint32_t w, uint32_t h, uint32_t pitch)
{
    if (!a) return;
    memset(a, 0, sizeof *a);
    a->pixelFormat = (int32_t)fmt; a->tilingMode = (int32_t)tiling; a->aspectRatio = (int32_t)aspect;
    a->width = w; a->height = h; a->pitchInPixel = pitch;
}

static int sceVideoOutRegisterBuffers(int h, int start, void *const *addrs, int num, const vo_attr *a)
{
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    if (!addrs || !a) return VO_ERR_INVALID_ADDRESS;
    if (start < 0 || num <= 0 || start + num > MAX_BUFS) return VO_ERR_INVALID_VALUE;
    if (a->width == 0 || a->height == 0 || a->pitchInPixel < a->width) return VO_ERR_INVALID_VALUE;
    if (a->tilingMode != 1)
        LOG_INFO("VideoOut : tiling %d non géré, affiché comme linéaire", a->tilingMode);
    if ((uint32_t)a->pixelFormat != FMT_A8R8G8B8 && (uint32_t)a->pixelFormat != FMT_A8B8G8R8)
        LOG_INFO("VideoOut : format 0x%08x non géré, affiché comme A8R8G8B8", (unsigned)a->pixelFormat);
    V.attr = *a;
    for (int i = 0; i < num; i++) V.bufs[start + i] = addrs[i];
    if (start + num > V.nbufs) V.nbufs = start + num;
    LOG_INFO("VideoOut : %d tampon(s) %ux%u enregistrés", num, a->width, a->height);
    return 0;   /* identifiant du groupe de tampons */
}

static int sceVideoOutSubmitFlip(int h, int idx, int mode, int64_t arg)
{
    (void)mode;
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    if (idx >= V.nbufs || idx < -1) return VO_ERR_INVALID_INDEX;
    uint64_t t = now_ns();
    while (atomic_flag_test_and_set_explicit(&V.prod_lock, memory_order_acquire)) sched_yield();
    uint32_t hd = atomic_load_explicit(&V.head, memory_order_relaxed);
    while (hd - atomic_load_explicit(&V.tail, memory_order_acquire) >= RING) {
        sem_post(&g_emu.wake);               /* anneau plein : on attend le thread principal */
        sched_yield();
    }
    V.ring[hd & (RING - 1)] = (flip_req){ idx, arg, t };
    atomic_store_explicit(&V.head, hd + 1, memory_order_release);
    atomic_flag_clear_explicit(&V.prod_lock, memory_order_release);
    atomic_fetch_add_explicit(&V.submitted, 1, memory_order_relaxed);
    atomic_store_explicit(&V.last_submit_ns, t, memory_order_relaxed);
    sem_post(&g_emu.wake);
    return SCE_OK;
}

static int sceVideoOutGetFlipStatus(int h, vo_flip_status *st)
{
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    if (!st) return VO_ERR_INVALID_ADDRESS;
    memset(st, 0, sizeof *st);
    uint64_t sub = atomic_load(&V.submitted), pre = atomic_load(&V.presented);
    st->count = pre;
    st->processTime = atomic_load(&V.last_present_ns) / 1000;
    st->tsc = atomic_load(&V.last_present_ns);
    st->flipArg = atomic_load(&V.last_arg);
    st->submitTsc = atomic_load(&V.last_submit_ns);
    st->flipPendingNum = (int32_t)(sub - pre);
    st->currentBuffer = atomic_load(&V.cur_buf);
    return SCE_OK;
}

static int sceVideoOutWaitVblank(int h)
{
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    const uint64_t period = 1000000000ull / 60;
    uint64_t t = now_ns(), next = (t / period + 1) * period;
    struct timespec ts = { (time_t)(next / 1000000000ull), (long)(next % 1000000000ull) };
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    return SCE_OK;
}

static int sceVideoOutSetFlipRate(int h, int rate) { (void)rate; return h == VO_HANDLE ? SCE_OK : VO_ERR_INVALID_HANDLE; }

static int sceVideoOutAddFlipEvent(equeue *q, int h, void *udata)
{
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    if (!q) return VO_ERR_INVALID_ADDRESS;
    int slot = equeue_add(q, VO_EVENT_FLIP, EVFILT_VIDEO_OUT, udata);
    if (slot < 0) return SCE_KERNEL_ERR(12);
    pthread_mutex_lock(&V.ev_mx);
    int ok = V.nev < MAX_EVENTS;
    if (ok) { V.evq[V.nev] = q; V.evslot[V.nev] = slot; V.nev++; }
    pthread_mutex_unlock(&V.ev_mx);
    return ok ? SCE_OK : SCE_KERNEL_ERR(12);
}

static int sceVideoOutGetResolutionStatus(int h, vo_resolution *r)
{
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    if (!r) return VO_ERR_INVALID_ADDRESS;
    memset(r, 0, sizeof *r);
    r->fullWidth = r->paneWidth = 1920;
    r->fullHeight = r->paneHeight = 1080;
    r->refreshRate = 3;                     /* 59,94 Hz */
    r->screenSizeInInch = 32.0f;
    return SCE_OK;
}

/* sceVideoOutGetOutputStatus (NID utPrVdxio-8, PS5) : 0x30 octets.
 *   +0x00 int32 classe de résolution (1 = 1080p, 2 = 2160p)
 *   +0x04 int32 plage dynamique (1 = SDR, 2 = HDR)
 *   +0x08 u64   code de rafraîchissement (3 = 59,94 Hz, même code que GetResolutionStatus)
 *   +0x10 u64   HDR pris en charge (0/1) ; reste réservé, à zéro.
 * Notre sortie est réellement une fenêtre 1080p SDR à 59,94 Hz. */
static int sceVideoOutGetOutputStatus(int h, void *status)
{
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    if (!status) return VO_ERR_INVALID_ADDRESS;
    uint8_t *o = status;
    memset(o, 0, 0x30);
    int32_t cls = 1, range = 1; uint64_t refresh = 3;
    memcpy(o, &cls, 4); memcpy(o + 4, &range, 4); memcpy(o + 8, &refresh, 8);
    return SCE_OK;
}

/* sceVideoOutConfigureOutput (w0hLuNarQxY) : choix du mode de sortie. Notre fenêtre a un mode
 * unique (1080p SDR) : on valide le handle et on accepte sans rien changer. */
static int sceVideoOutConfigureOutput(int h, uint64_t mode)
{
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    static int warned;
    if (!warned++) LOG_INFO("VideoOut : ConfigureOutput mode %#llx ignoré (sortie fixe 1080p SDR)", (unsigned long long)mode);
    return SCE_OK;
}

/* Variante PS5 : l'attribut est opaque côté jeu (80 octets réservés, observé sur
 * ProsperoStore : le tableau de buffers suit à +0x50), on y met notre propre disposition. */
typedef struct {
    uint64_t pixelFormat; uint32_t tilingMode, width, height, pad;
    uint64_t option; uint32_t dccControl, pad2; uint64_t dccClearColor;
} vo_attr2;
_Static_assert(sizeof(vo_attr2) <= 80, "attr2 dépasse la taille réservée par le jeu");

typedef struct { void *data, *metadata; uint64_t reserved[2]; } vo_buffers2;

static void sceVideoOutSetBufferAttribute2(vo_attr2 *a, uint64_t fmt, uint32_t tiling, uint32_t w, uint32_t h,
                                           uint64_t option, uint32_t dcc, uint64_t dcc_clear)
{
    if (!a) return;
    *a = (vo_attr2){ fmt, tiling, w, h, 0, option, dcc, 0, dcc_clear };
}

static int sceVideoOutRegisterBuffers2(int h, int set, int start, const vo_buffers2 *b, int num,
                                       const vo_attr2 *a, int category, void *option)
{
    (void)option;
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    if (!b || !a) return VO_ERR_INVALID_ADDRESS;
    if (set != 0 || start < 0 || num <= 0 || start + num > MAX_BUFS) return VO_ERR_INVALID_VALUE;
    if (!a->width || !a->height) return VO_ERR_INVALID_VALUE;
    /* les formats 2 portent le format 32 bits historique dans leurs 32 bits hauts */
    uint32_t fmt = (uint32_t)(a->pixelFormat >> 32);
    if (fmt != FMT_A8R8G8B8 && fmt != FMT_A8B8G8R8)
        LOG_INFO("VideoOut2 : format %#llx inconnu, lu comme A8R8G8B8", (unsigned long long)a->pixelFormat);
    if (a->tilingMode || a->dccControl || category)
        LOG_INFO("VideoOut2 : tiling=%u dcc=%u category=%d (lus comme linéaires)", a->tilingMode, a->dccControl, category);
    V.attr = (vo_attr){ .pixelFormat = (int32_t)(fmt == FMT_A8B8G8R8 ? FMT_A8B8G8R8 : FMT_A8R8G8B8),
                        .tilingMode = 1, .width = a->width, .height = a->height, .pitchInPixel = a->width };
    for (int i = 0; i < num; i++) V.bufs[start + i] = b[i].data;
    if (start + num > V.nbufs) V.nbufs = start + num;
    LOG_INFO("VideoOut2 : %d buffers %ux%u (%p...) appelant %p", num, a->width, a->height, b[0].data, __builtin_return_address(0));
    return start;
}

static int sceVideoOutIsFlipPending(int h)
{
    if (h != VO_HANDLE) return VO_ERR_INVALID_HANDLE;
    return (int)(atomic_load(&V.submitted) - atomic_load(&V.presented));
}

/* ---- thread principal ---- */

int video_active(void) { return V.win != NULL; }

static void to_rgb(const uint8_t *src, uint32_t w, uint32_t h, uint32_t pitch_px, uint32_t fmt, uint8_t *dst)
{
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t *row = (const uint32_t *)src + (size_t)y * pitch_px;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t p = row[x];
            uint8_t a = (uint8_t)(p >> 16), b = (uint8_t)(p >> 8), c = (uint8_t)p;
            uint8_t *d = dst + ((size_t)y * w + x) * 3;
            if (fmt == FMT_A8B8G8R8) { d[0] = c; d[1] = b; d[2] = a; }
            else                     { d[0] = a; d[1] = b; d[2] = c; }
        }
    }
}

/* SDL_InitSubSystem n'est pas réentrant : l'audio peut l'appeler depuis un
 * thread invité pendant que le thread principal initialise la vidéo. */
int host_sdl_init(unsigned flags)
{
    static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mx);
    int r = SDL_InitSubSystem(flags);
    pthread_mutex_unlock(&mx);
    return r;
}

static int sdl_setup(void)
{
    if (V.sdl_failed) return -1;
    if (!V.win) {
        if (host_sdl_init(SDL_INIT_VIDEO)) {
            LOG_ERR("SDL : %s (affichage désactivé)", SDL_GetError());
            V.sdl_failed = 1;
            return -1;
        }
        if (g_emu.gpu != 2) {          /* auto ou --gpu=vulkan */
            V.win = SDL_CreateWindow("ps5emu", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                     (int)V.attr.width, (int)V.attr.height,
                                     SDL_WINDOW_RESIZABLE | SDL_WINDOW_VULKAN);
            if (V.win && vkp_init(V.win, g_emu.vsync) == 0) { V.use_vk = 1; return 0; }
            if (g_emu.gpu == 1) LOG_ERR("Vulkan indisponible, repli sur SDL_Renderer");
            else LOG_INFO("Vulkan indisponible, repli sur SDL_Renderer");
            if (V.win) { SDL_DestroyWindow(V.win); V.win = NULL; }
        }
        V.win = SDL_CreateWindow("ps5emu", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                 (int)V.attr.width, (int)V.attr.height, SDL_WINDOW_RESIZABLE);
        if (V.win) {
            Uint32 fl = g_emu.vsync ? SDL_RENDERER_PRESENTVSYNC : 0;
            V.ren = SDL_CreateRenderer(V.win, -1, fl | SDL_RENDERER_ACCELERATED);
            if (!V.ren) V.ren = SDL_CreateRenderer(V.win, -1, fl);
        }
        if (!V.win || !V.ren) {
            LOG_ERR("SDL : %s (affichage désactivé)", SDL_GetError());
            V.sdl_failed = 1;
            return -1;
        }
        SDL_RenderSetLogicalSize(V.ren, (int)V.attr.width, (int)V.attr.height);
    }
    if (V.use_vk) return 0;
    uint32_t fmt = (uint32_t)V.attr.pixelFormat == FMT_A8B8G8R8 ? SDL_PIXELFORMAT_ABGR8888 : SDL_PIXELFORMAT_ARGB8888;
    if (!V.tex || V.tex_w != V.attr.width || V.tex_h != V.attr.height || V.tex_fmt != fmt) {
        if (V.tex) SDL_DestroyTexture(V.tex);
        V.tex = SDL_CreateTexture(V.ren, fmt, SDL_TEXTUREACCESS_STREAMING, (int)V.attr.width, (int)V.attr.height);
        if (!V.tex) { LOG_ERR("SDL : %s", SDL_GetError()); V.sdl_failed = 1; return -1; }
        V.tex_w = V.attr.width; V.tex_h = V.attr.height; V.tex_fmt = fmt;
    }
    return 0;
}

/* Police 3x5 écrite à la main : chaque ligne = 3 bits (bit 2 = colonne de gauche). */
static const uint8_t *glyph(char c)
{
    static const uint8_t dig[10][5] = {
        {7,5,5,5,7},{2,6,2,2,7},{7,1,7,4,7},{7,1,7,1,7},{5,5,7,1,1},
        {7,4,7,1,7},{7,4,7,5,7},{7,1,1,1,1},{7,5,7,5,7},{7,5,7,1,7}};
    static const uint8_t alpha[26][5] = {
        {2,5,7,5,5},{6,5,6,5,6},{7,4,4,4,7},{6,5,5,5,6},{7,4,6,4,7},{7,4,6,4,4},
        {7,4,5,5,7},{5,5,7,5,5},{7,2,2,2,7},{1,1,1,5,7},{5,5,6,5,5},{4,4,4,4,7},
        {5,7,7,5,5},{5,7,5,5,5},{7,5,5,5,7},{7,5,7,4,4},{7,5,5,7,3},{7,5,6,5,5},
        {7,4,7,1,7},{7,2,2,2,2},{5,5,5,5,7},{5,5,5,5,2},{5,5,7,7,5},{5,5,2,5,5},
        {5,5,2,2,2},{7,1,2,4,7}};
    static const uint8_t dot[5]={0,0,0,0,2}, col[5]={0,2,0,2,0}, sl[5]={1,1,2,4,4},
                         dash[5]={0,0,7,0,0}, pipe[5]={2,2,2,2,2}, sp[5]={0};
    if (c >= '0' && c <= '9') return dig[c - '0'];
    if (c >= 'A' && c <= 'Z') return alpha[c - 'A'];
    if (c >= 'a' && c <= 'z') return alpha[c - 'a'];
    return c == '.' ? dot : c == ':' ? col : c == '/' ? sl : c == '-' ? dash : c == '|' ? pipe : sp;
}

/* Dessine « FPS xx.x » en haut à gauche sur une copie de l'image (V.osd). */
static const uint8_t *draw_fps(const uint8_t *buf, const vo_attr *a)
{
    size_t pitch = a->pitchInPixel, n = pitch * a->height;
    if (n > V.osd_cap) {
        uint32_t *p = realloc(V.osd, n * 4);
        if (!p) return buf;
        V.osd = p; V.osd_cap = n;
    }
    memcpy(V.osd, buf, n * 4);
    int rgba = (uint32_t)a->pixelFormat == FMT_A8B8G8R8;
    uint32_t fg = 0xFF000000u | (rgba ? 0x0040FF40u : 0x0040FF40u);
    uint32_t bg = 0xFF000000u;
    int sc = a->height >= 720 ? 3 : 2;
    char txt[32];
    int len = snprintf(txt, sizeof txt, "FPS %.1f", V.fps);
    int x0 = 12, y0 = 12, pad = sc * 2;
    int bw = len * 4 * sc - sc + pad * 2, bh = 5 * sc + pad * 2;
    if (x0 + bw > (int)a->width || y0 + bh > (int)a->height) return (const uint8_t *)V.osd;
    for (int y = y0; y < y0 + bh; y++)
        for (int x = x0; x < x0 + bw; x++)
            V.osd[(size_t)y * pitch + x] = bg;
    for (int i = 0; txt[i]; i++) {
        const uint8_t *gl = glyph(txt[i]);
        int gx = x0 + pad + i * 4 * sc;
        for (int rr = 0; rr < 5; rr++)
            for (int cc = 0; cc < 3; cc++) {
                if (!(gl[rr] >> (2 - cc) & 1)) continue;
                int px = gx + cc * sc, py = y0 + pad + rr * sc;
                for (int dy = 0; dy < sc; dy++)
                    for (int dx = 0; dx < sc; dx++)
                        V.osd[(size_t)(py + dy) * pitch + px + dx] = fg;
            }
    }
    return (const uint8_t *)V.osd;
}

static void present(int idx)
{
    const vo_attr *a = &V.attr;
    const uint8_t *buf = V.bufs[idx];
    if (!buf) return;
    const uint8_t *guest = buf;
    if (V.show_fps) buf = draw_fps(buf, a);
    int want_dump = g_emu.dump_frame != NULL;
    if (want_dump && !V.dump) {
        V.dump = malloc((size_t)a->width * a->height * 3);
        V.dump_w = a->width; V.dump_h = a->height;
    }
    V.dump_from_sdl = 0;
    int dump_ok = want_dump && V.dump && V.dump_w == a->width && V.dump_h == a->height;
    if (sdl_setup() == 0 && V.use_vk) {
        int rgba = (uint32_t)a->pixelFormat == FMT_A8B8G8R8;
        if (vkp_present(buf, a->width, a->height, a->pitchInPixel, rgba, dump_ok) == 0 &&
            dump_ok && vkp_read_dump(V.dump, a->width, a->height) == 0)
            V.dump_from_sdl = 2;
    } else if (!V.sdl_failed) {
        SDL_UpdateTexture(V.tex, NULL, buf, (int)(a->pitchInPixel * 4));
        SDL_RenderClear(V.ren);
        SDL_RenderCopy(V.ren, V.tex, NULL, NULL);
        if (dump_ok) {
            int ww, wh;
            SDL_GetRendererOutputSize(V.ren, &ww, &wh);
            if ((uint32_t)ww == a->width && (uint32_t)wh == a->height &&
                SDL_RenderReadPixels(V.ren, NULL, SDL_PIXELFORMAT_RGB24, V.dump, (int)a->width * 3) == 0)
                V.dump_from_sdl = 1;
        }
        SDL_RenderPresent(V.ren);
    }
    if (dump_ok && !V.dump_from_sdl)
        to_rgb(guest, a->width, a->height, a->pitchInPixel, (uint32_t)a->pixelFormat, V.dump);
}

void video_pump(void)
{
    if (V.win || pad_sdl_on()) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) {
                LOG_INFO("fenêtre fermée");
                g_emu.exit_code = 0;
                atomic_store(&g_emu.quit, 1);
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat &&
                       e.key.keysym.sym == SDLK_F11 && (e.key.keysym.mod & KMOD_ALT)) {
                V.show_fps = !V.show_fps;
                V.fps_t0 = 0;
            } else {
                if (V.use_vk && e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED)
                    vkp_resize();
                pad_handle_event(&e);
            }
        }
    }
    uint32_t tl = atomic_load_explicit(&V.tail, memory_order_relaxed);
    uint32_t hd = atomic_load_explicit(&V.head, memory_order_acquire);
    if (tl == hd) return;
    flip_req last = V.ring[(hd - 1) & (RING - 1)];
    uint32_t n = hd - tl;
    atomic_store_explicit(&V.tail, hd, memory_order_release);

    if (last.idx >= 0) present(last.idx);   /* les flips intermédiaires sont sautés */
    uint64_t t = now_ns();
    if (!V.frames) V.first_present_ns = t;
    V.frames++;
    if (!V.fps_t0) { V.fps_t0 = t; V.fps_n = 0; }
    else if (++V.fps_n, t - V.fps_t0 >= 500000000ull) {
        V.fps = (double)V.fps_n * 1e9 / (double)(t - V.fps_t0);
        V.fps_t0 = t; V.fps_n = 0;
    }
    atomic_store(&V.cur_buf, last.idx);
    atomic_store(&V.last_arg, last.arg);
    atomic_store(&V.last_present_ns, t);
    atomic_fetch_add(&V.presented, n);
    pthread_mutex_lock(&V.ev_mx);
    for (int i = 0; i < V.nev; i++) equeue_trigger(V.evq[i], V.evslot[i], last.arg);
    pthread_mutex_unlock(&V.ev_mx);
}

void video_shutdown(void)
{
    uint64_t sub = atomic_load(&V.submitted);
    if (sub) {
        double secs = (double)(atomic_load(&V.last_present_ns) - V.first_present_ns) / 1e9;
        double fps = (V.frames > 1 && secs > 0) ? (double)(V.frames - 1) / secs : 0.0;
        LOG_INFO("VideoOut : %llu flips soumis, %llu images présentées, %.1f FPS%s",
                 (unsigned long long)sub, (unsigned long long)V.frames, fps,
                 V.sdl_failed ? " (sans SDL)" : V.use_vk ? " (Vulkan)" : " (SDL_Renderer)");
    }
    if (g_emu.dump_frame) {
        if (!V.dump) {
            LOG_ERR("--dump-frame : aucune image présentée");
        } else {
            FILE *f = fopen(g_emu.dump_frame, "wb");
            if (!f) LOG_ERR("impossible d'écrire %s", g_emu.dump_frame);
            else {
                fprintf(f, "P6\n%u %u\n255\n", V.dump_w, V.dump_h);
                fwrite(V.dump, 3, (size_t)V.dump_w * V.dump_h, f);
                fclose(f);
                LOG_INFO("image écrite dans %s (source : %s)", g_emu.dump_frame,
                         V.dump_from_sdl == 2 ? "rendu Vulkan relu" : V.dump_from_sdl ? "rendu SDL relu" : "tampon invité");
            }
        }
    }
    if (V.tex) SDL_DestroyTexture(V.tex);
    if (V.ren) SDL_DestroyRenderer(V.ren);
    if (V.use_vk) vkp_shutdown();
    if (V.win) SDL_DestroyWindow(V.win);
    free(V.osd); V.osd = NULL; V.osd_cap = 0;
    if (SDL_WasInit(0)) SDL_Quit();
}

const hle_sym hle_video_syms[] = {
    HLE(sceVideoOutOpen), HLE(sceVideoOutClose), HLE(sceVideoOutSetBufferAttribute),
    HLE(sceVideoOutRegisterBuffers), HLE(sceVideoOutSubmitFlip), HLE(sceVideoOutGetFlipStatus),
    HLE(sceVideoOutWaitVblank), HLE(sceVideoOutSetFlipRate), HLE(sceVideoOutAddFlipEvent),
    HLE(sceVideoOutGetResolutionStatus), HLE(sceVideoOutSetBufferAttribute2), HLE(sceVideoOutRegisterBuffers2), HLE(sceVideoOutIsFlipPending), HLE(sceVideoOutGetOutputStatus),
    HLE_AS("#w0hLuNarQxY", sceVideoOutConfigureOutput),
};
const size_t hle_video_count = sizeof hle_video_syms / sizeof *hle_video_syms;

/* Flip demandé par le thread GPU après exécution d'un DCB (hle_gnm.c). */
int video_submit_flip(int h, int idx, int mode, int64_t arg)
{
    return sceVideoOutSubmitFlip(h, idx, mode, arg);
}
