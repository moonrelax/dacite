/* Lecteur de tampons de commandes PM4 (format public des GPU AMD GCN/RDNA).
 *
 * Module pur : ne dépend que de la libc et de log.h, testable sur l'hôte.
 * Il décode les paquets, tient l'ombre des registres et exécute ce qui a un
 * effet visible par le CPU (écritures mémoire, barrières de fin, attentes).
 * Les draws sont comptés puis transmis au crochet `on_draw` (s'il existe),
 * qui lit l'ombre des registres pour rendre ; les dispatches sont seulement
 * comptés. Les adresses GPU sont des adresses hôtes (HLE). */
#ifndef PS5EMU_GPU_PM4_H
#define PS5EMU_GPU_PM4_H
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>

/* Bases des espaces de registres (indices en dwords). */
#define PM4_CONFIG_BASE   0x2000u
#define PM4_SH_BASE       0x2C00u
#define PM4_CONTEXT_BASE  0xA000u
#define PM4_UCONFIG_BASE  0xC000u
#define PM4_NREG          0x400u     /* registres conservés par espace */
#define PM4_IB_DEPTH      4          /* imbrication max des INDIRECT_BUFFER */

typedef struct pm4_state {
    uint32_t config[PM4_NREG], sh[PM4_NREG], context[PM4_NREG], uconfig[PM4_NREG];
    uint64_t packets, draws, dispatches, reg_writes, mem_writes, fences;
    uint64_t waits, wait_timeouts, ibs, unknown, errors;
    uint32_t draw_count;             /* sommets/indices du dernier draw (0 : inconnu) */
    uint32_t num_instances;          /* dernier NUM_INSTANCES (0 : jamais posé -> 1 instance) */
    uint64_t index_base;             /* INDEX_BASE / DRAW_INDEX_2 */
    uint32_t index_type;             /* INDEX_TYPE (0 = u16, 1 = u32) */
    uint32_t index_offset;           /* DRAW_INDEX_OFFSET_2 */
    uint8_t  draw_indexed;           /* 1 si DRAW_INDEX_2 / DRAW_INDEX_OFFSET_2 */
    uint8_t  seen[32];               /* opcodes inconnus déjà signalés */
    uint64_t wait_timeout_ns;        /* 0 : WAIT_REG_MEM ne teste qu'une fois */
    _Atomic int *abort;              /* optionnel : interrompt une attente */
    /* optionnel : appelé à chaque draw (opcode PM4), registres à jour */
    void (*on_draw)(void *ctx, const struct pm4_state *s, uint32_t op);
    void *draw_ctx;
    /* optionnel : flip demandé dans le DCB (paquet NOP privé PM4_FLIP_MAGIC,
     * émis par sceAgcDcbSetFlip), appelé après les draws qui le précèdent */
    void (*on_flip)(void *ctx, int h, int idx, int mode, int64_t arg);
    /* optionnel : appelé avant une écriture mémoire visible du CPU
     * (WRITE_DATA mémoire, EVENT_WRITE_EOP, RELEASE_MEM), pour que les draws
     * précédents soient d'abord visibles en mémoire invitée */
    void (*on_sync)(void *ctx);
    /* Le GPU attend le CPU (WAIT_REG_MEM) : la mémoire invitée a pu changer. */
    void (*on_wait)(void *ctx);
    /* optionnel : interruption EOP demandée (EVENT_WRITE_EOP / RELEASE_MEM avec INT_SEL != 0) */
    void (*on_eop)(void *ctx, uint32_t int_ctxid);
} pm4_state;

/* NOP privé : [en-tête NOP][MAGIC][h][idx][mode][arg bas][arg haut] */
#define PM4_FLIP_MAGIC 0x50464C50u   /* « PLFP » : jamais émis par un vrai pilote */
/* NOP privé : [en-tête NOP][MAGIC][opcode SET_*_REG][adr bas][adr haut][n]
 * -> n entrées {u16 reg, u16, u32 val} lues à l'adresse lors de l'exécution */
#define PM4_IREG_MAGIC 0x47455249u   /* « IREG » */

#define PM4_TYPE3(op, body) (0xC0000000u | (((uint32_t)(body) - 1u) << 16) | ((uint32_t)(op) << 8))

void pm4_init(pm4_state *s);
/* Exécute `ndw` dwords. Renvoie 0, ou -1 si le tampon est mal formé
 * (la lecture s'arrête au premier paquet invalide). */
int  pm4_exec(pm4_state *s, const uint32_t *cmd, size_t ndw);

#endif
