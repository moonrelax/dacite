/* AudioOut HLE : les ports audio de l'invité sont joués par SDL2.
 *
 * Chaque port possède un anneau de NGRAIN « grains » (un grain = len
 * échantillons, la taille fixée à l'ouverture), alloué à l'ouverture.
 * sceAudioOutOutput copie un grain dans l'anneau puis rend la main ; il ne
 * bloque que si l'anneau est plein, ce qui cadence l'invité sur la carte son
 * (comme sur la console). Le rappel SDL consomme les grains et produit du
 * silence en cas de manque. Sans SDL (ou sans périphérique audio), la
 * cadence est simulée avec l'horloge : l'invité avance au même rythme.
 * Chemin chaud : memcpy + sem_post, sans allocation ni journal. */
#include "hle.h"
#include "hle_int.h"
#include "log.h"
#include <SDL2/SDL.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define AO_ERR_NOT_INIT        ((int)0x80260001)
#define AO_ERR_INVALID_PORT    ((int)0x80260003)
#define AO_ERR_INVALID_POINTER ((int)0x80260004)
#define AO_ERR_PORT_FULL       ((int)0x80260005)
#define AO_ERR_INVALID_SIZE    ((int)0x80260006)
#define AO_ERR_INVALID_FORMAT  ((int)0x80260007)
#define AO_ERR_INVALID_FREQ    ((int)0x80260009)
#define AO_ERR_INVALID_VOLUME  ((int)0x8026000A)
#define AO_ERR_OUT_OF_MEMORY   ((int)0x80260011)

#define MAX_PORTS 8
#define NGRAIN    4
#define VOL_0DB   32768

typedef struct {
    int              used;
    uint32_t         len, freq, chans, bps;   /* bps : octets par échantillon */
    int              is_float;
    size_t           grain;                   /* octets par grain */
    uint8_t         *ring;                    /* NGRAIN grains */
    _Atomic uint32_t head, tail;              /* grains écrits / lus */
    size_t           partial;                 /* octets déjà lus du grain courant (rappel) */
    _Atomic int      vol[8];                  /* 0..VOL_0DB */
    SDL_AudioDeviceID dev;                    /* 0 = cadence par l'horloge */
    sem_t            space;                   /* posté quand un grain est libéré */
    uint64_t         next_ns;                 /* cadence sans SDL */
} ao_port;

static struct {
    _Atomic int     inited;
    pthread_mutex_t mx;                       /* ouverture / fermeture */
    ao_port         port[MAX_PORTS];
    int             sdl_state;                /* 0 inconnu, 1 actif, -1 indisponible */
    _Atomic uint64_t grains;
} A = { .mx = PTHREAD_MUTEX_INITIALIZER };

static int fmt_info(uint32_t fmt, uint32_t *ch, int *flt)
{
    switch (fmt) {
    case 0: *ch = 1; *flt = 0; return 0;      /* S16 mono */
    case 1: *ch = 2; *flt = 0; return 0;      /* S16 stéréo */
    case 2: case 6: *ch = 8; *flt = 0; return 0;
    case 3: *ch = 1; *flt = 1; return 0;      /* float mono */
    case 4: *ch = 2; *flt = 1; return 0;      /* float stéréo */
    case 5: case 7: *ch = 8; *flt = 1; return 0;
    default: return -1;
    }
}

/* Applique le volume (sauf à 0 dB, cas courant : simple copie). */
static void mix_out(ao_port *p, uint8_t *dst, const uint8_t *src, size_t n)
{
    int unity = 1;
    for (uint32_t c = 0; c < p->chans; c++)
        if (atomic_load_explicit(&p->vol[c], memory_order_relaxed) != VOL_0DB) unity = 0;
    if (unity) { memcpy(dst, src, n); return; }
    size_t frame = p->bps * p->chans;
    size_t off0 = 0;      /* n et l'origine sont alignés sur une trame */
    for (size_t o = off0; o + frame <= n; o += frame)
        for (uint32_t c = 0; c < p->chans; c++) {
            float g = (float)atomic_load_explicit(&p->vol[c], memory_order_relaxed) / VOL_0DB;
            if (p->is_float) {
                float v; memcpy(&v, src + o + c * 4, 4); v *= g; memcpy(dst + o + c * 4, &v, 4);
            } else {
                int16_t v; memcpy(&v, src + o + c * 2, 2);
                v = (int16_t)((float)v * g); memcpy(dst + o + c * 2, &v, 2);
            }
        }
}

/* Rappel SDL (thread audio de SDL). */
static void sdl_cb(void *ud, Uint8 *out, int len)
{
    ao_port *p = ud;
    size_t need = (size_t)len;
    while (need) {
        uint32_t tl = atomic_load_explicit(&p->tail, memory_order_relaxed);
        uint32_t hd = atomic_load_explicit(&p->head, memory_order_acquire);
        if (tl == hd) { memset(out, 0, need); return; }          /* manque : silence */
        const uint8_t *g = p->ring + (size_t)(tl % NGRAIN) * p->grain;
        size_t n = p->grain - p->partial;
        if (n > need) n = need;
        mix_out(p, out, g + p->partial, n);
        out += n; need -= n; p->partial += n;
        if (p->partial == p->grain) {
            p->partial = 0;
            atomic_store_explicit(&p->tail, tl + 1, memory_order_release);
            sem_post(&p->space);
        }
    }
}

static void open_device(ao_port *p)
{
    pthread_mutex_lock(&A.mx);
    if (!A.sdl_state) {
        if (host_sdl_init(SDL_INIT_AUDIO)) {
            LOG_ERR("SDL (audio) : %s — son coupé, cadence simulée", SDL_GetError());
            A.sdl_state = -1;
        } else {
            A.sdl_state = 1;
            LOG_INFO("audio : pilote %s", SDL_GetCurrentAudioDriver());
        }
    }
    pthread_mutex_unlock(&A.mx);
    if (A.sdl_state < 0) return;
    SDL_AudioSpec want = {0}, got;
    want.freq = (int)p->freq;
    want.format = p->is_float ? AUDIO_F32SYS : AUDIO_S16SYS;
    want.channels = (Uint8)p->chans;
    want.samples = (Uint16)p->len;
    want.callback = sdl_cb;
    want.userdata = p;
    p->dev = SDL_OpenAudioDevice(NULL, 0, &want, &got, 0);   /* format exact : SDL convertit */
    if (!p->dev) { LOG_ERR("SDL (audio) : %s — cadence simulée", SDL_GetError()); return; }
    SDL_PauseAudioDevice(p->dev, 0);
}

static int sceAudioOutInit(void)
{
    atomic_store(&A.inited, 1);
    return 0;
}

static int sceAudioOutOpen(int user, int type, int index, uint32_t len, uint32_t freq, uint32_t param)
{
    (void)user; (void)type; (void)index;
    if (!atomic_load(&A.inited)) return AO_ERR_NOT_INIT;
    uint32_t ch; int flt;
    if (fmt_info(param & 0xFF, &ch, &flt)) return AO_ERR_INVALID_FORMAT;
    if (len < 64 || len > 4096 || len % 64) return AO_ERR_INVALID_SIZE;
    if (freq != 48000) return AO_ERR_INVALID_FREQ;

    pthread_mutex_lock(&A.mx);
    int h = -1;
    for (int i = 0; i < MAX_PORTS; i++) if (!A.port[i].used) { h = i; break; }
    if (h < 0) { pthread_mutex_unlock(&A.mx); return AO_ERR_PORT_FULL; }
    ao_port *p = &A.port[h];
    memset(p, 0, sizeof *p);
    p->len = len; p->freq = freq; p->chans = ch; p->is_float = flt;
    p->bps = flt ? 4 : 2;
    p->grain = (size_t)len * ch * p->bps;
    p->ring = malloc(p->grain * NGRAIN);
    if (!p->ring) { pthread_mutex_unlock(&A.mx); return AO_ERR_OUT_OF_MEMORY; }
    for (int c = 0; c < 8; c++) atomic_init(&p->vol[c], VOL_0DB);
    sem_init(&p->space, 0, 0);
    p->used = 1;
    pthread_mutex_unlock(&A.mx);

    open_device(p);
    LOG_INFO("audio : port %d ouvert (%u Hz, %u voie%s, %s, %u échantillons)%s", h + 1, freq, ch,
             ch > 1 ? "s" : "", flt ? "float" : "S16", len, p->dev ? "" : " sans périphérique");
    return h + 1;
}

static ao_port *port_of(int h)
{
    if (h < 1 || h > MAX_PORTS || !A.port[h - 1].used) return NULL;
    return &A.port[h - 1];
}

static void wait_space(ao_port *p)
{
    while (atomic_load_explicit(&p->head, memory_order_relaxed) -
           atomic_load_explicit(&p->tail, memory_order_acquire) >= NGRAIN) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100000000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        sem_timedwait(&p->space, &ts);        /* le test de la boucle fait foi */
        if (atomic_load_explicit(&g_emu.quit, memory_order_relaxed)) return;
    }
}

/* Sans périphérique : l'invité dort jusqu'à l'échéance du grain. */
static void pace_clock(ao_port *p)
{
    uint64_t dur = (uint64_t)p->len * 1000000000ull / p->freq;
    uint64_t t = now_ns();
    if (!p->next_ns || p->next_ns + 4 * dur < t) p->next_ns = t;   /* reprise après une pause */
    p->next_ns += dur;
    if (p->next_ns > t + dur) {
        uint64_t w = p->next_ns - dur;
        struct timespec ts = { (time_t)(w / 1000000000ull), (long)(w % 1000000000ull) };
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
    }
}

static int sceAudioOutOutput(int h, const void *ptr)
{
    ao_port *p = port_of(h);
    if (!p) return AO_ERR_INVALID_PORT;
    if (!p->dev) {
        pace_clock(p);
        if (ptr) atomic_fetch_add_explicit(&A.grains, 1, memory_order_relaxed);
        return 0;
    }
    wait_space(p);
    if (!ptr) return 0;                       /* NULL : attendre seulement */
    uint32_t hd = atomic_load_explicit(&p->head, memory_order_relaxed);
    memcpy(p->ring + (size_t)(hd % NGRAIN) * p->grain, ptr, p->grain);
    atomic_store_explicit(&p->head, hd + 1, memory_order_release);
    atomic_fetch_add_explicit(&A.grains, 1, memory_order_relaxed);
    return 0;
}

typedef struct { int32_t handle; uint32_t pad; const void *ptr; } ao_output_param;

static int sceAudioOutOutputs(const ao_output_param *v, uint32_t n)
{
    if (!v) return AO_ERR_INVALID_POINTER;
    for (uint32_t i = 0; i < n; i++) {
        int r = sceAudioOutOutput(v[i].handle, v[i].ptr);
        if (r < 0) return r;
    }
    return 0;
}

/* flag : bit c = voie c ; 32768 = 0 dB. */
static int sceAudioOutSetVolume(int h, uint32_t flag, const int32_t *vol)
{
    ao_port *p = port_of(h);
    if (!p) return AO_ERR_INVALID_PORT;
    if (!vol) return AO_ERR_INVALID_POINTER;
    for (int c = 0; c < 8; c++)
        if (flag & (1u << c)) {
            if (vol[c] < 0 || vol[c] > VOL_0DB) return AO_ERR_INVALID_VOLUME;
            atomic_store_explicit(&p->vol[c], vol[c], memory_order_relaxed);
        }
    return 0;
}

/* SceAudioOutPortState (0x20 octets) : u16 output, u8 channel, u8 rsv,
 * s16 volume, u16 rerouteCounter, u64 flag, u64 rsv[2].
 * La sortie hôte est déclarée « connectée, principale » (1) ; volume -1 =
 * sans objet hors haut-parleur de manette. */
static int sceAudioOutGetPortState(int h, uint8_t *st)
{
    ao_port *p = port_of(h);
    if (!p) return AO_ERR_INVALID_PORT;
    if (!st) return AO_ERR_INVALID_POINTER;
    memset(st, 0, 0x20);
    st[0] = 1;
    st[2] = (uint8_t)p->chans;
    st[4] = 0xff; st[5] = 0xff;
    return 0;
}

static int sceAudioOutClose(int h)
{
    ao_port *p = port_of(h);
    if (!p) return AO_ERR_INVALID_PORT;
    if (p->dev) SDL_CloseAudioDevice(p->dev);  /* attend la fin du rappel */
    pthread_mutex_lock(&A.mx);
    sem_destroy(&p->space);
    free(p->ring);
    memset(p, 0, sizeof *p);
    pthread_mutex_unlock(&A.mx);
    return 0;
}

void audio_shutdown(void)
{
    uint64_t g = atomic_load(&A.grains);
    if (g) LOG_INFO("AudioOut : %llu grains joués", (unsigned long long)g);
    for (int i = 0; i < MAX_PORTS; i++)
        if (A.port[i].used && A.port[i].dev) {
            SDL_CloseAudioDevice(A.port[i].dev);
            A.port[i].dev = 0;
        }
}

const hle_sym hle_audio_syms[] = {
    HLE(sceAudioOutInit), HLE(sceAudioOutOpen), HLE(sceAudioOutOutput), HLE(sceAudioOutOutputs),
    HLE(sceAudioOutSetVolume), HLE(sceAudioOutClose), HLE(sceAudioOutGetPortState),
};
const size_t hle_audio_count = sizeof hle_audio_syms / sizeof *hle_audio_syms;
