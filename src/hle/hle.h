/* Registre des fonctions HLE (implémentations hôtes des bibliothèques PS5)
 * et état global de l'émulateur. */
#ifndef PS5EMU_HLE_H
#define PS5EMU_HLE_H
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <semaphore.h>
#include "loader.h"

typedef struct { const char *name; void *addr; } hle_sym;
#define HLE(f)        { #f, (void *)(f) }
#define HLE_AS(n, f)  { n, (void *)(f) }

/* Tables fournies par chaque module HLE. */
extern const hle_sym hle_kernel_syms[];   extern const size_t hle_kernel_count;
extern const hle_sym hle_libc_syms[];     extern const size_t hle_libc_count;
extern const hle_sym hle_video_syms[];    extern const size_t hle_video_count;
extern const hle_sym hle_pad_syms[];      extern const size_t hle_pad_count;
extern const hle_sym hle_audio_syms[];    extern const size_t hle_audio_count;
extern const hle_sym hle_gnm_syms[];      extern const size_t hle_gnm_count;
extern const hle_sym hle_agc_syms[];      extern const size_t hle_agc_count;
extern const hle_sym hle_net_syms[];      extern const size_t hle_net_count;
extern const hle_sym hle_appcontent_syms[]; extern const size_t hle_appcontent_count;

void  hle_init(void);                 /* construit la table de hachage par NID */
void *hle_lookup(uint64_t nid);       /* NULL si inconnu */
const char *hle_name(uint64_t nid);   /* nom en clair (journal) ou NULL */

typedef struct {
    module      *mod;
    char         app0[4096];          /* répertoire de l'eboot (= /app0) */
    int          tls_mode;
    int          vsync;
    int          gpu;                 /* 0 auto, 1 vulkan, 2 sdl */
    const char  *dump_frame;
    _Atomic int  quit;
    int          exit_code;
    sem_t        wake;                /* réveille la boucle principale */
    uint64_t     t_start_ns;
} emu_state;
extern emu_state g_emu;

_Noreturn void hle_exit(int code);
void hle_kernel_init(void);
/* Chargement dynamique (sceKernelLoadStartModule) : handle > 0 ou -errno. */
int   emu_load_module(const char *guest_path, size_t argc, const void *argv, int *start_res);
void *emu_module_sym(int handle, const char *sym);
struct module;
const struct module *emu_module_at(uint64_t addr);   /* module contenant addr, ou NULL */
void *emu_proc_param(void);            /* procparam de l'eboot, ou NULL */
void hle_keys_thread_exit(void);       /* destructeurs pthread_key (fin de thread) */
uint64_t now_ns(void);                 /* CLOCK_MONOTONIC en ns */

/* VideoOut (thread principal) */
int  video_active(void);
void video_pump(void);
void video_shutdown(void);
int  video_submit_flip(int h, int idx, int mode, int64_t arg); /* thread GPU */

/* Gnm (thread GPU, lecteur PM4) */
void gpu_shutdown(void);
int  gpu_submit_dcb(const uint32_t *dcb, uint32_t ndw);
int  host_sdl_init(unsigned flags);    /* SDL_InitSubSystem protégé, 0 = succès */

/* Pad (thread principal) */
void pad_pump(void);
void pad_handle_event(const void *ev); /* const SDL_Event * */
void pad_shutdown(void);
int  pad_sdl_on(void);

/* AudioOut */
void audio_shutdown(void);

#endif
