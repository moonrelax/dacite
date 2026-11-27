/* Interfaces internes partagées entre les modules HLE. */
#ifndef PS5EMU_HLE_INT_H
#define PS5EMU_HLE_INT_H
#include <stdint.h>
#include <errno.h>

/* Codes d'erreur SCE : 0x80020000 | errno FreeBSD. */
#define SCE_KERNEL_ERR(e) ((int)(0x80020000u | (unsigned)(e)))

static inline int bsd_errno(int e)
{
    switch (e) {                /* seuls les errnos qui diffèrent Linux/FreeBSD */
    case EAGAIN:    return 35;
    case EDEADLK:   return 11;
    case ETIMEDOUT: return 60;
    case ENOSYS:    return 78;
    case ENOTEMPTY: return 66;
    case ENAMETOOLONG: return 63;
    default:        return e;
    }
}
static inline int sce_err(int e) { return e ? SCE_KERNEL_ERR(bsd_errno(e)) : 0; }

/* Evénement de file (SceKernelEvent, même disposition que kevent FreeBSD). */
typedef struct {
    uint64_t ident;
    int16_t  filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t  data;
    void    *udata;
} sce_kevent;

typedef struct equeue equeue;
/* Enregistre un événement ; renvoie l'indice de l'emplacement ou -1. */
int  equeue_add(equeue *q, uint64_t ident, int16_t filter, void *udata);
/* Déclenche l'emplacement `slot` (sans allocation, sans verrou). */
void equeue_trigger(equeue *q, int slot, int64_t data);

/* libc : exécute les fonctions atexit enregistrées (une seule fois). */
void hle_libc_run_atexit(void);

/* agc : déclenche les événements EOP enregistrés pour `int_ctxid`. */
void agc_trigger_eop(uint32_t int_ctxid);

#endif
