/* Chargement d'un exécutable ELF PS5 déchiffré : vérification des en-têtes,
 * détection des conteneurs SELF chiffrés et mappage des segments. */
#include "loader.h"
#include "log.h"
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define PAGE 0x4000ull               /* pages de 16 Ko côté PS5 ; multiple de 4 Ko */
#define CAVE_SIZE (1u << 20)         /* 1 Mo de thunks */

static inline uint64_t align_up(uint64_t v, uint64_t a)   { return (v + a - 1) & ~(a - 1); }
static inline uint64_t align_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }

static int prot_of(uint32_t f)
{
    return ((f & PF_R) ? PROT_READ : 0) | ((f & PF_W) ? PROT_WRITE : 0) | ((f & PF_X) ? PROT_EXEC : 0);
}

/* Vrai si les pages de 4 Ko du segment i ne touchent aucun autre segment :
 * on peut alors le mapper directement depuis le fichier sans rien écraser. */
static int pages_exclusive(module *m, int i)
{
    Elf64_Phdr *p = &m->ph[i];
    uint64_t a = align_down(p->p_vaddr, 4096), b = align_up(p->p_vaddr + p->p_memsz, 4096);
    for (int j = 0; j < m->eh->e_phnum; j++) {
        Elf64_Phdr *q = &m->ph[j];
        if (j == i || (q->p_type != PT_LOAD && q->p_type != PT_SCE_RELRO) || q->p_memsz == 0) continue;
        if (align_down(q->p_vaddr, 4096) < b && a < align_up(q->p_vaddr + q->p_memsz, 4096)) return 0;
    }
    return 1;
}

/* En-tête et entrées d'un conteneur SELF (format PS4/PS5 « fake-signed »). */
typedef struct {
    uint32_t magic;
    uint8_t  version, mode, endian, attr;
    uint32_t key_type;
    uint16_t header_size, meta_size;
    uint64_t file_size;
    uint16_t num_entries, flags;
    uint32_t pad;
} self_hdr;
typedef struct { uint64_t props, offset, filesz, memsz; } self_entry;

#define SELF_ENC     (1ull << 1)
#define SELF_COMP    (1ull << 3)
#define SELF_BLOCKS  (1ull << 11)
#define SELF_SEG(p)  (((p) >> 20) & 0xFFF)

/* Un SELF dont aucun segment n'est chiffré ni compressé (homebrew « fake-signed »)
 * n'est qu'une enveloppe : on reconstruit l'ELF en plaçant chaque segment à son
 * p_offset. Aucun déchiffrement. Tout segment chiffré/compressé → refus. */
static int self_unwrap(module *m)
{
    const self_hdr *h = (const self_hdr *)m->file;
    size_t eoff = sizeof *h + (size_t)h->num_entries * sizeof(self_entry);
    if (m->file_size < sizeof *h || eoff + sizeof(Elf64_Ehdr) > m->file_size ||
        memcmp(m->file + eoff, ELFMAG, SELFMAG) != 0)
        return LOAD_ERR_FORMAT;
    const self_entry *en = (const self_entry *)(m->file + sizeof *h);
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)(m->file + eoff);
    size_t phsz = (size_t)eh->e_phnum * sizeof(Elf64_Phdr);
    if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phoff != sizeof(Elf64_Ehdr) ||
        eoff + sizeof *eh + phsz > m->file_size)
        return LOAD_ERR_FORMAT;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(m->file + eoff + sizeof *eh);

    size_t out = sizeof *eh + phsz;
    for (int i = 0; i < h->num_entries; i++) {
        if (!(en[i].props & SELF_BLOCKS)) continue;          /* signatures, empreintes */
        if (en[i].props & (SELF_ENC | SELF_COMP)) return LOAD_ERR_SELF;
        unsigned s = SELF_SEG(en[i].props);
        if (s >= eh->e_phnum || en[i].offset + en[i].filesz > m->file_size ||
            en[i].filesz > ph[s].p_filesz)
            return LOAD_ERR_FORMAT;
        if (ph[s].p_offset + ph[s].p_filesz > out) out = ph[s].p_offset + ph[s].p_filesz;
    }
    uint8_t *buf = mmap(NULL, out, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) return LOAD_ERR_IO;
    memcpy(buf, eh, sizeof *eh + phsz);
    Elf64_Ehdr *neh = (Elf64_Ehdr *)buf;
    neh->e_shoff = 0; neh->e_shnum = 0; neh->e_shstrndx = 0;
    for (int i = 0; i < h->num_entries; i++)
        if (en[i].props & SELF_BLOCKS)
            memcpy(buf + ph[SELF_SEG(en[i].props)].p_offset, m->file + en[i].offset, en[i].filesz);
    munmap(m->file, m->file_size);
    m->file = buf;
    m->file_size = out;
    m->from_self = 1;
    LOG_INFO("%s : SELF non chiffré, ELF reconstruit (%zu Ko)", m->path, out >> 10);
    return LOAD_OK;
}

static int check_header(module *m)
{
    if (m->file_size >= 4) {
        uint32_t magic;
        memcpy(&magic, m->file, 4);
        if (magic == SELF_MAGIC_PS4 || magic == SELF_MAGIC_PS5) {
            int rc = self_unwrap(m);
            if (rc) {   /* chiffré, compressé ou ELF interne illisible */
                LOG_ERR("%s est un SELF chiffré (magie %02X %02X %02X %02X).\n"
                        "         Cet émulateur ne déchiffre rien : fournissez un eboot.bin déjà\n"
                        "         déchiffré (ELF) issu du dump de votre propre jeu.",
                        m->path, m->file[0], m->file[1], m->file[2], m->file[3]);
                return LOAD_ERR_SELF;
            }
        }
    }
    if (m->file_size < sizeof(Elf64_Ehdr) || memcmp(m->file, ELFMAG, SELFMAG) != 0) {
        LOG_ERR("%s : ni ELF ni SELF reconnu", m->path);
        return LOAD_ERR_FORMAT;
    }
    Elf64_Ehdr *eh = m->eh = (Elf64_Ehdr *)m->file;
    if (eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_ident[EI_DATA] != ELFDATA2LSB ||
        eh->e_machine != EM_X86_64) {
        LOG_ERR("%s : ELF non x86-64 little-endian 64 bits", m->path);
        return LOAD_ERR_FORMAT;
    }
    if (eh->e_type != ET_SCE_DYNEXEC && eh->e_type != ET_SCE_EXEC && eh->e_type != ET_SCE_DYNAMIC) {
        LOG_ERR("%s : e_type 0x%04X non pris en charge (attendu 0xFE10, 0xFE00 ou 0xFE18)", m->path, eh->e_type);
        return LOAD_ERR_FORMAT;
    }
    if (eh->e_phentsize != sizeof(Elf64_Phdr) ||
        eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > m->file_size) {
        LOG_ERR("%s : table des segments invalide", m->path);
        return LOAD_ERR_FORMAT;
    }
    m->ph = (Elf64_Phdr *)(m->file + eh->e_phoff);
    return LOAD_OK;
}

int module_load(module *m, const char *path)
{
    memset(m, 0, sizeof *m);
    m->path = path;
    m->ph_dynamic = m->ph_dynlibdata = m->ph_procparam = m->ph_tls = m->ph_ehframe = -1;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { LOG_ERR("impossible d'ouvrir %s", path); return LOAD_ERR_IO; }
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size == 0) { close(fd); LOG_ERR("%s vide", path); return LOAD_ERR_IO; }
    m->file_size = (size_t)st.st_size;
    m->file = mmap(NULL, m->file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m->file == MAP_FAILED) { close(fd); return LOAD_ERR_IO; }

    int rc = check_header(m);
    if (rc) { close(fd); return rc; }

    /* 1er passage : étendue de l'image et segments spéciaux. */
    uint64_t lo = UINT64_MAX, hi = 0;
    for (int i = 0; i < m->eh->e_phnum; i++) {
        Elf64_Phdr *p = &m->ph[i];
        switch (p->p_type) {
        case PT_LOAD:
        case PT_SCE_RELRO:
            if (p->p_memsz == 0) break;
            if (p->p_offset + p->p_filesz > m->file_size) { LOG_ERR("segment %d hors fichier", i); close(fd); return LOAD_ERR_FORMAT; }
            if (p->p_vaddr < lo) lo = p->p_vaddr;
            if (p->p_vaddr + p->p_memsz > hi) hi = p->p_vaddr + p->p_memsz;
            break;
        case PT_DYNAMIC:        m->ph_dynamic = i; break;
        case PT_SCE_DYNLIBDATA: m->ph_dynlibdata = i; break;
        case PT_SCE_PROCPARAM:  m->ph_procparam = i; break;
        case PT_TLS:            m->ph_tls = i; break;
        case 0x6474e550:        m->ph_ehframe = i; break;   /* PT_GNU_EH_FRAME */
        default: break;          /* PT_SCE_COMMENT, VERSION... ignorés */
        }
    }
    if (hi == 0) { LOG_ERR("aucun segment chargeable"); close(fd); return LOAD_ERR_FORMAT; }
    lo = align_down(lo, PAGE);
    m->image_size = align_up(hi - lo, PAGE);

    /* Une seule réservation : image + zone de thunks juste après (portée rel32). */
    size_t total = m->image_size + CAVE_SIZE;
    void *want = (m->eh->e_type == ET_SCE_EXEC) ? (void *)lo : NULL;
    uint8_t *res = mmap(want, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE |
                        (want ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (res == MAP_FAILED) { LOG_ERR("réservation mémoire échouée"); close(fd); return LOAD_ERR_IO; }
    m->base = res - lo;            /* adresse absolue = base + p_vaddr */
    m->cave = res + m->image_size;
    m->cave_size = CAVE_SIZE;
    mprotect(m->cave, CAVE_SIZE, PROT_READ | PROT_WRITE);

    /* 2e passage : mappage. Pages fichier en MAP_PRIVATE (copie à l'écriture,
     * pas de recopie), écriture permise le temps des relocations et patchs. */
    for (int i = 0; i < m->eh->e_phnum; i++) {
        Elf64_Phdr *p = &m->ph[i];
        if ((p->p_type != PT_LOAD && p->p_type != PT_SCE_RELRO) || p->p_memsz == 0) continue;
        uint64_t va = p->p_vaddr, pg = align_down(va, PAGE);
        uint64_t end = align_up(va + p->p_memsz, PAGE);
        uint8_t *dst = m->base + pg;
        int rw = PROT_READ | PROT_WRITE;
        if (p->p_filesz && !m->from_self && (va % 4096) == (p->p_offset % 4096) && p->p_filesz == p->p_memsz &&
            pages_exclusive(m, i)) {
            uint64_t a4 = align_down(va, 4096), off = align_down(p->p_offset, 4096);
            if (mmap(m->base + a4, align_up(va + p->p_filesz, 4096) - a4, rw,
                     MAP_PRIVATE | MAP_FIXED, fd, (off_t)off) == MAP_FAILED) {
                LOG_ERR("mmap segment %d échoué", i); close(fd); return LOAD_ERR_IO;
            }
            /* reste de la page de 16 Ko éventuel */
            mprotect(dst, end - pg, rw);
        } else {
            mprotect(dst, end - pg, rw);
            memcpy(m->base + va, m->file + p->p_offset, p->p_filesz);
            /* .bss : déjà à zéro (pages anonymes neuves) */
        }
        if (m->nsegs < MAX_SEGS)
            m->segs[m->nsegs++] = (mapped_seg){ pg, end - pg, prot_of(p->p_flags) };
    }
    close(fd);

    m->entry = (uint64_t)(m->base + m->eh->e_entry);
    if (m->ph_tls >= 0) {
        Elf64_Phdr *t = &m->ph[m->ph_tls];
        m->tls_vaddr = t->p_vaddr; m->tls_filesz = t->p_filesz;
        m->tls_memsz = t->p_memsz; m->tls_align = t->p_align ? t->p_align : 1;
        /* variante II : bloc statique juste sous le pointeur de thread */
        m->tls_offset = align_up(m->tls_memsz, m->tls_align);
    }
    if (m->ph_procparam >= 0) {
        sce_proc_param_head *pp = (void *)(m->base + m->ph[m->ph_procparam].p_vaddr);
        if (pp->magic == PROCPARAM_MAGIC)
            LOG_INFO("procparam : SDK 0x%08llx", (unsigned long long)pp->sdk_version);
    }
    LOG_INFO("chargé %s : base %p, image %zu Ko, %d segments, entrée +0x%llx",
             path, (void *)m->base, m->image_size >> 10, m->nsegs,
             (unsigned long long)m->eh->e_entry);
    return LOAD_OK;
}

void module_protect(module *m)
{
    /* Union des droits si deux segments partagent une page. */
    for (int i = 0; i < m->nsegs; i++) {
        int prot = m->segs[i].prot;
        for (int j = 0; j < m->nsegs; j++)
            if (j != i && m->segs[j].vaddr < m->segs[i].vaddr + m->segs[i].memsz &&
                m->segs[i].vaddr < m->segs[j].vaddr + m->segs[j].memsz)
                prot |= m->segs[j].prot;
        mprotect(m->base + m->segs[i].vaddr, m->segs[i].memsz, prot);
    }
    mprotect(m->cave, m->cave_size, PROT_READ | PROT_EXEC);
}

uint8_t *module_cave_alloc(module *m, size_t n)
{
    n = (n + 15) & ~(size_t)15;
    if (m->cave_used + n > m->cave_size) return NULL;
    uint8_t *p = m->cave + m->cave_used;
    m->cave_used += n;
    return p;
}
