/* libScePad HLE : une manette virtuelle alimentée par SDL2 (GameController)
 * et par le clavier de la fenêtre.
 *
 * Chemin chaud (thread invité, scePadReadState) : deux lectures atomiques,
 * sans verrou ni allocation. Le thread principal (pad_pump) lit SDL et publie
 * l'état ; c'est aussi lui qui applique vibrations et barre lumineuse.
 * La manette virtuelle est toujours « connectée », même sans manette physique. */
#include "hle.h"
#include "log.h"
#include <SDL2/SDL.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SCE_OK 0
#define PAD_ERR_INVALID_ARG     ((int)0x80920001)
#define PAD_ERR_INVALID_HANDLE  ((int)0x80920003)
#define PAD_ERR_ALREADY_OPENED  ((int)0x80920004)
#define PAD_ERR_NOT_INITIALIZED ((int)0x80920005)
#define PAD_HANDLE 1

enum {
    B_L3 = 0x2, B_R3 = 0x4, B_OPTIONS = 0x8,
    B_UP = 0x10, B_RIGHT = 0x20, B_DOWN = 0x40, B_LEFT = 0x80,
    B_L2 = 0x100, B_R2 = 0x200, B_L1 = 0x400, B_R1 = 0x800,
    B_TRIANGLE = 0x1000, B_CIRCLE = 0x2000, B_CROSS = 0x4000, B_SQUARE = 0x8000,
    B_TOUCHPAD = 0x100000,
};

typedef struct {
    uint32_t buttons;
    uint8_t  lx, ly, rx, ry;
    uint8_t  l2, r2, pad0[2];
    float    orientation[4];          /* quaternion x, y, z, w */
    float    acceleration[3];
    float    angular_velocity[3];
    struct {
        uint8_t  num, reserve[3];
        uint32_t reserve1;
        struct { uint16_t x, y; uint8_t id, reserve[3]; } touch[2];
    } touch;
    bool     connected;
    uint64_t timestamp;               /* µs */
    struct { uint32_t id; uint8_t reserve, len, data[10]; } ext;
    uint8_t  connected_count, reserve[2];
    uint8_t  unique_len, unique[12];
} pad_data;
_Static_assert(sizeof(pad_data) == 120, "disposition ScePadData");

typedef struct {
    float    pixel_density;
    uint16_t res_x, res_y;
    uint8_t  dead_zone_left, dead_zone_right;
    uint8_t  connection_type, connected_count;
    bool     connected;
    int32_t  device_class;
    uint8_t  reserve[8];
} pad_info;

/* Actions que le clavier peut tenir : les 17 boutons puis les directions des sticks. */
enum { A_LS_L = 17, A_LS_R, A_LS_U, A_LS_D, A_RS_L, A_RS_R, A_RS_U, A_RS_D, NACT };
static const uint32_t act_btn[17] = {
    B_UP, B_DOWN, B_LEFT, B_RIGHT, B_CROSS, B_CIRCLE, B_SQUARE, B_TRIANGLE,
    B_L1, B_R1, B_L2, B_R2, B_L3, B_R3, B_OPTIONS, B_TOUCHPAD, 0,
};

static struct {
    _Atomic int      inited, opened;
    _Atomic uint32_t buttons;
    _Atomic uint64_t axes;                     /* lx | ly<<8 | rx<<16 | ry<<24 | l2<<32 | r2<<40 */
    _Atomic uint32_t vib;                      /* large << 8 | small */
    _Atomic uint32_t led;                      /* 0x01RRGGBB si demandé, 0 sinon */
    /* thread principal uniquement (sauf `held`, écrit avant `inited`) */
    uint8_t          held[NACT];
    int              sdl_on, sdl_failed;
    SDL_GameController *gc;
    uint32_t         vib_applied, led_applied;
} P;

/* Correspondance par code physique (scancode) : WASD = ZQSD en AZERTY. */
static int key_action(SDL_Scancode sc)
{
    switch (sc) {
    case SDL_SCANCODE_UP:     return 0;
    case SDL_SCANCODE_DOWN:   return 1;
    case SDL_SCANCODE_LEFT:   return 2;
    case SDL_SCANCODE_RIGHT:  return 3;
    case SDL_SCANCODE_K:      return 4;   /* Croix */
    case SDL_SCANCODE_L:      return 5;   /* Rond */
    case SDL_SCANCODE_J:      return 6;   /* Carré */
    case SDL_SCANCODE_I:      return 7;   /* Triangle */
    case SDL_SCANCODE_U:      return 8;   /* L1 */
    case SDL_SCANCODE_O:      return 9;   /* R1 */
    case SDL_SCANCODE_Y:      return 10;  /* L2 */
    case SDL_SCANCODE_P:      return 11;  /* R2 */
    case SDL_SCANCODE_V:      return 12;  /* L3 */
    case SDL_SCANCODE_N:      return 13;  /* R3 */
    case SDL_SCANCODE_RETURN: return 14;  /* Options */
    case SDL_SCANCODE_TAB:    return 15;  /* pavé tactile */
    case SDL_SCANCODE_A:      return A_LS_L;
    case SDL_SCANCODE_D:      return A_LS_R;
    case SDL_SCANCODE_W:      return A_LS_U;
    case SDL_SCANCODE_S:      return A_LS_D;
    case SDL_SCANCODE_F:      return A_RS_L;
    case SDL_SCANCODE_H:      return A_RS_R;
    case SDL_SCANCODE_T:      return A_RS_U;
    case SDL_SCANCODE_G:      return A_RS_D;
    default:                  return -1;
    }
}

static uint8_t stick(uint8_t v, int neg, int pos) { return neg ? 0 : pos ? 255 : v; }

/* Combine manette physique et clavier, puis publie l'état. */
static void publish(void)
{
    uint32_t b = 0;
    uint8_t lx = 128, ly = 128, rx = 128, ry = 128, l2 = 0, r2 = 0;
    SDL_GameController *c = P.gc;
    if (c) {
        static const struct { SDL_GameControllerButton s; uint32_t b; } map[] = {
            { SDL_CONTROLLER_BUTTON_A, B_CROSS }, { SDL_CONTROLLER_BUTTON_B, B_CIRCLE },
            { SDL_CONTROLLER_BUTTON_X, B_SQUARE }, { SDL_CONTROLLER_BUTTON_Y, B_TRIANGLE },
            { SDL_CONTROLLER_BUTTON_START, B_OPTIONS }, { SDL_CONTROLLER_BUTTON_BACK, B_TOUCHPAD },
            { SDL_CONTROLLER_BUTTON_TOUCHPAD, B_TOUCHPAD },
            { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, B_L1 }, { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, B_R1 },
            { SDL_CONTROLLER_BUTTON_LEFTSTICK, B_L3 }, { SDL_CONTROLLER_BUTTON_RIGHTSTICK, B_R3 },
            { SDL_CONTROLLER_BUTTON_DPAD_UP, B_UP }, { SDL_CONTROLLER_BUTTON_DPAD_DOWN, B_DOWN },
            { SDL_CONTROLLER_BUTTON_DPAD_LEFT, B_LEFT }, { SDL_CONTROLLER_BUTTON_DPAD_RIGHT, B_RIGHT },
        };
        for (size_t i = 0; i < sizeof map / sizeof *map; i++)
            if (SDL_GameControllerGetButton(c, map[i].s)) b |= map[i].b;
        lx = (uint8_t)((SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX) + 32768) >> 8);
        ly = (uint8_t)((SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY) + 32768) >> 8);
        rx = (uint8_t)((SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX) + 32768) >> 8);
        ry = (uint8_t)((SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY) + 32768) >> 8);
        int t;
        t = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT);  l2 = (uint8_t)(t < 0 ? 0 : t >> 7);
        t = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT); r2 = (uint8_t)(t < 0 ? 0 : t >> 7);
    }
    const uint8_t *h = P.held;
    for (int i = 0; i < 16; i++) if (h[i]) b |= act_btn[i];
    if (h[10]) l2 = 255;
    if (h[11]) r2 = 255;
    if (l2 > 30) b |= B_L2;
    if (r2 > 30) b |= B_R2;
    lx = stick(lx, h[A_LS_L], h[A_LS_R]); ly = stick(ly, h[A_LS_U], h[A_LS_D]);
    rx = stick(rx, h[A_RS_L], h[A_RS_R]); ry = stick(ry, h[A_RS_U], h[A_RS_D]);
    atomic_store_explicit(&P.buttons, b, memory_order_relaxed);
    atomic_store_explicit(&P.axes, (uint64_t)lx | (uint64_t)ly << 8 | (uint64_t)rx << 16 |
                          (uint64_t)ry << 24 | (uint64_t)l2 << 32 | (uint64_t)r2 << 40,
                          memory_order_release);
}

/* ---- thread principal ---- */

int pad_sdl_on(void) { return P.sdl_on; }

static void open_first(void)
{
    for (int i = 0; !P.gc && i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i) && (P.gc = SDL_GameControllerOpen(i))) {
            LOG_INFO("manette : %s", SDL_GameControllerName(P.gc));
            P.vib_applied = P.led_applied = 0;
        }
}

void pad_handle_event(const void *ev)
{
    const SDL_Event *e = ev;
    switch (e->type) {
    case SDL_KEYDOWN: case SDL_KEYUP: {
        int a = key_action(e->key.keysym.scancode);
        if (a >= 0) P.held[a] = e->type == SDL_KEYDOWN;
        break;
    }
    case SDL_CONTROLLERDEVICEADDED:
        if (P.sdl_on) open_first();
        break;
    case SDL_CONTROLLERDEVICEREMOVED:
        if (P.gc && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(P.gc)) == e->cdevice.which) {
            SDL_GameControllerClose(P.gc);
            P.gc = NULL;
            LOG_INFO("manette débranchée");
            open_first();
        }
        break;
    }
}

void pad_pump(void)
{
    if (!atomic_load_explicit(&P.inited, memory_order_acquire)) return;
    if (!P.sdl_on && !P.sdl_failed) {
        if (host_sdl_init(SDL_INIT_GAMECONTROLLER)) {
            LOG_ERR("SDL (manettes) : %s — clavier seulement", SDL_GetError());
            P.sdl_failed = 1;
        } else {
            P.sdl_on = 1;
            open_first();
        }
    }
    if (P.gc) {
        uint32_t v = atomic_load_explicit(&P.vib, memory_order_relaxed);
        if (v != P.vib_applied) {
            SDL_GameControllerRumble(P.gc, (Uint16)((v >> 8) * 257), (Uint16)((v & 0xFF) * 257),
                                     v ? 10000 : 0);
            P.vib_applied = v;
        }
        uint32_t l = atomic_load_explicit(&P.led, memory_order_relaxed);
        if (l != P.led_applied) {
            if (l) SDL_GameControllerSetLED(P.gc, (Uint8)(l >> 16), (Uint8)(l >> 8), (Uint8)l);
            P.led_applied = l;
        }
    }
    publish();
}

void pad_shutdown(void)
{
    if (P.gc) {
        SDL_GameControllerRumble(P.gc, 0, 0, 0);
        SDL_GameControllerClose(P.gc);
        P.gc = NULL;
    }
}

/* ---- fonctions invitées ---- */

/* PS5EMU_PAD_TEST="K,Up,W" : touches tenues en permanence (tests sans affichage). */
static void test_keys(void)
{
    const char *s = getenv("PS5EMU_PAD_TEST");
    if (!s) return;
    char name[32];
    while (*s) {
        size_t n = strcspn(s, ",");
        if (n && n < sizeof name) {
            memcpy(name, s, n); name[n] = 0;
            int a = key_action(SDL_GetScancodeFromName(name));
            if (a >= 0) P.held[a] = 1;
            else LOG_ERR("PS5EMU_PAD_TEST : touche « %s » inconnue", name);
        }
        s += n + (s[n] == ',');
    }
}

static int scePadInit(void)
{
    if (atomic_load(&P.inited)) return SCE_OK;
    test_keys();
    publish();                                   /* état initial (clavier seulement) */
    atomic_store_explicit(&P.inited, 1, memory_order_release);
    sem_post(&g_emu.wake);
    return SCE_OK;
}

static int scePadOpen(int user, int type, int index, const void *param)
{
    (void)user; (void)type; (void)index; (void)param;
    if (!atomic_load(&P.inited)) return PAD_ERR_NOT_INITIALIZED;
    if (atomic_exchange(&P.opened, 1)) return PAD_ERR_ALREADY_OPENED;
    return PAD_HANDLE;
}

static int scePadGetHandle(int user, int type, int index)
{
    (void)user; (void)type; (void)index;
    if (!atomic_load(&P.inited)) return PAD_ERR_NOT_INITIALIZED;
    return atomic_load(&P.opened) ? PAD_HANDLE : PAD_ERR_INVALID_HANDLE;
}

static int check(int h) { return h == PAD_HANDLE && atomic_load_explicit(&P.opened, memory_order_relaxed) ? 0 : PAD_ERR_INVALID_HANDLE; }

static int scePadClose(int h)
{
    if (check(h)) return PAD_ERR_INVALID_HANDLE;
    atomic_store(&P.opened, 0);
    atomic_store(&P.vib, 0);
    return SCE_OK;
}

static int scePadReadState(int h, pad_data *d)
{
    if (check(h)) return PAD_ERR_INVALID_HANDLE;
    if (!d) return PAD_ERR_INVALID_ARG;
    uint64_t ax = atomic_load_explicit(&P.axes, memory_order_acquire);
    memset(d, 0, sizeof *d);
    d->buttons = atomic_load_explicit(&P.buttons, memory_order_relaxed);
    d->lx = (uint8_t)ax; d->ly = (uint8_t)(ax >> 8); d->rx = (uint8_t)(ax >> 16); d->ry = (uint8_t)(ax >> 24);
    d->l2 = (uint8_t)(ax >> 32); d->r2 = (uint8_t)(ax >> 40);
    d->orientation[3] = 1.0f;
    d->acceleration[1] = 1.0f;                   /* gravité, manette posée à plat */
    d->connected = true;
    d->connected_count = 1;
    d->timestamp = now_ns() / 1000;
    return SCE_OK;
}

static int scePadRead(int h, pad_data *d, int num)
{
    if (num < 1) return PAD_ERR_INVALID_ARG;
    int r = scePadReadState(h, d);
    return r ? r : 1;
}

static int scePadGetControllerInformation(int h, pad_info *i)
{
    if (check(h)) return PAD_ERR_INVALID_HANDLE;
    if (!i) return PAD_ERR_INVALID_ARG;
    memset(i, 0, sizeof *i);
    i->pixel_density = 44.86f;
    i->res_x = 1920; i->res_y = 943;
    i->dead_zone_left = i->dead_zone_right = 13;
    i->connected_count = 1;
    i->connected = true;
    i->device_class = 0;                          /* manette standard */
    return SCE_OK;
}

static int scePadSetVibration(int h, const uint8_t *p)
{
    if (check(h)) return PAD_ERR_INVALID_HANDLE;
    if (!p) return PAD_ERR_INVALID_ARG;
    atomic_store_explicit(&P.vib, (uint32_t)p[0] << 8 | p[1], memory_order_relaxed);
    return SCE_OK;
}

static int scePadSetLightBar(int h, const uint8_t *c)
{
    if (check(h)) return PAD_ERR_INVALID_HANDLE;
    if (!c) return PAD_ERR_INVALID_ARG;
    atomic_store_explicit(&P.led, 0x01000000u | (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2],
                          memory_order_relaxed);
    return SCE_OK;
}

static int scePadResetLightBar(int h)
{
    if (check(h)) return PAD_ERR_INVALID_HANDLE;
    atomic_store_explicit(&P.led, 0x01000040u, memory_order_relaxed);   /* bleu par défaut */
    return SCE_OK;
}

static int scePadSetMotionSensorState(int h, int on)
{
    (void)on;
    return check(h) ? PAD_ERR_INVALID_HANDLE : SCE_OK;
}

/* Souris : aucune souris USB n'est émulée. Open fournit un handle, Read
 * renvoie un échantillon « déconnecté » (connected = 0). */
typedef struct {
    uint64_t timestamp;
    uint8_t  connected; uint8_t pad0[3];
    uint32_t buttons;
    int32_t  x, y, wheel, tilt;
    uint8_t  reserved[8];
} mouse_data;

static int sceMouseInit(void) { return SCE_OK; }
static int sceMouseOpen(int user, int type, int index, const void *param)
{
    (void)user; (void)type; (void)index; (void)param;
    LOG_INFO("sceMouseOpen : aucune souris émulée (échantillons déconnectés)");
    return 0;
}
static int sceMouseClose(int h) { (void)h; return SCE_OK; }
static int sceMouseRead(int h, mouse_data *d, int num)
{
    (void)h;
    if (!d || num < 1) return PAD_ERR_INVALID_ARG;
    memset(d, 0, sizeof *d);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    d->timestamp = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
    return 1;
}

/* Clavier IME : aucun clavier USB émulé. ResourceId renvoie un tableau vide. */
typedef struct { int32_t user; uint32_t resource_id[5]; } ime_kbd_resource_ids;

static int sceImeKeyboardOpen(int user, const void *param)
{
    (void)user; (void)param;
    LOG_INFO("sceImeKeyboardOpen : aucun clavier émulé");
    return SCE_OK;
}
static int sceImeKeyboardClose(int user) { (void)user; return SCE_OK; }
static int sceImeKeyboardGetResourceId(int user, ime_kbd_resource_ids *r)
{
    if (!r) return PAD_ERR_INVALID_ARG;
    memset(r, 0, sizeof *r);
    r->user = user;
    return SCE_OK;
}
static int sceImeUpdate(void *handler) { (void)handler; return SCE_OK; }

const hle_sym hle_pad_syms[] = {
    HLE(scePadInit), HLE(scePadOpen), HLE(scePadGetHandle), HLE(scePadClose),
    HLE(scePadReadState), HLE(scePadRead), HLE(scePadGetControllerInformation),
    HLE(scePadSetVibration), HLE(scePadSetLightBar), HLE(scePadResetLightBar),
    HLE(scePadSetMotionSensorState),
    HLE(sceMouseInit), HLE(sceMouseOpen), HLE(sceMouseClose), HLE(sceMouseRead),
    HLE(sceImeKeyboardOpen), HLE(sceImeKeyboardClose), HLE(sceImeKeyboardGetResourceId),
    HLE(sceImeUpdate),
};
const size_t hle_pad_count = sizeof hle_pad_syms / sizeof *hle_pad_syms;
