/* Déclarations minimales pour les invités de test (aucun en-tête glibc :
 * l'invité est compilé en autonome, chaque appel devient un import NID). */
#ifndef PS5_GUEST_H
#define PS5_GUEST_H
typedef unsigned long  u64;
typedef long           i64;
typedef unsigned int   u32;
typedef unsigned long  size_t;
#define NULL ((void *)0)

int   printf(const char *, ...);
int   puts(const char *);
void *malloc(size_t);
void *memalign(size_t, size_t);
void  free(void *);
void  exit(int) __attribute__((noreturn));

typedef void *ScePthread;
typedef void *ScePthreadMutex;
int scePthreadCreate(ScePthread *, void *attr, void *(*)(void *), void *, const char *);
int scePthreadJoin(ScePthread, void **);
int scePthreadMutexInit(ScePthreadMutex *, void *attr, const char *);
int scePthreadMutexLock(ScePthreadMutex *);
int scePthreadMutexUnlock(ScePthreadMutex *);
u64 sceKernelGetProcessTimeCounter(void);
int sceKernelUsleep(u32);

typedef struct {
    int pixelFormat, tilingMode, aspectRatio;
    u32 width, height, pitchInPixel, option, reserved0;
    u64 reserved1;
} SceVideoOutBufferAttribute;
int  sceVideoOutOpen(int user, int bus, int idx, const void *param);
void sceVideoOutSetBufferAttribute(SceVideoOutBufferAttribute *, u32 fmt, u32 tiling, u32 aspect,
                                   u32 w, u32 h, u32 pitch);
int  sceVideoOutRegisterBuffers(int h, int start, void *const *addrs, int num,
                                const SceVideoOutBufferAttribute *);
int  sceVideoOutSubmitFlip(int h, int idx, int mode, i64 arg);
int  sceVideoOutClose(int h);
#define FMT_A8R8G8B8 0x80000000u

/* Manette : seuls les premiers champs sont lus par les tests (120 octets en tout). */
typedef struct {
    u32 buttons;
    unsigned char lx, ly, rx, ry, l2, r2, pad0[2];
    unsigned char rest[108];
} ScePadData;
#define PAD_UP    0x10u
#define PAD_CROSS 0x4000u
int scePadInit(void);
int scePadOpen(int user, int type, int index, const void *param);
int scePadReadState(int h, ScePadData *);
int scePadSetLightBar(int h, const unsigned char *rgb);
int scePadClose(int h);

int sceAudioOutInit(void);
int sceAudioOutOpen(int user, int type, int index, u32 len, u32 freq, u32 param);
int sceAudioOutOutput(int h, const void *ptr);
int sceAudioOutSetVolume(int h, u32 flag, const int *vol);
int sceAudioOutClose(int h);

/* Gnm : tailles des tampons en octets ; CCB facultatifs (ignorés). */
int sceGnmSubmitCommandBuffers(u32 count, void **dcb, u32 *dcbSize, void **ccb, u32 *ccbSize);
int sceGnmSubmitDone(void);

static inline u64 read_fs0(void) { u64 v; __asm__ volatile("mov %%fs:0, %0" : "=r"(v)); return v; }
#endif
