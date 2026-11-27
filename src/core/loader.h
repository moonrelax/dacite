#ifndef PS5EMU_LOADER_H
#define PS5EMU_LOADER_H
#include <stdint.h>
#include <stddef.h>
#include "elf_ps.h"

#define MAX_SEGS 32

typedef struct {
    uint64_t vaddr, memsz;      /* vaddr relative à la base */
    int prot;                   /* PROT_* finales */
} mapped_seg;

typedef struct module {
    const char *path;
    uint8_t    *file;           /* fichier entier mappé en lecture */
    size_t      file_size;
    int         from_self;      /* image reconstruite depuis un SELF non chiffré */
    Elf64_Ehdr *eh;
    Elf64_Phdr *ph;

    uint8_t    *base;           /* adresse de chargement */
    size_t      image_size;     /* taille de l'image (pages) */
    uint8_t    *cave;           /* zone exécutable à <2 Go pour les thunks */
    size_t      cave_size, cave_used;

    mapped_seg  segs[MAX_SEGS];
    int         nsegs;

    uint64_t    entry;          /* adresse absolue */
    uint64_t    init;           /* DT_INIT absolu (0 si absent), rempli à l'édition de liens */
    /* segments particuliers (index dans ph, -1 si absent) */
    int ph_dynamic, ph_dynlibdata, ph_procparam, ph_tls, ph_ehframe;

    /* TLS statique */
    uint64_t tls_vaddr, tls_filesz, tls_memsz, tls_align, tls_offset;
    int      tls_modid;         /* 0 : programme principal (id 1) */
} module;

/* Codes de retour de module_load */
enum { LOAD_OK = 0, LOAD_ERR_IO = -1, LOAD_ERR_FORMAT = -2, LOAD_ERR_SELF = -3 };

int  module_load(module *m, const char *path);
void module_protect(module *m);   /* applique les protections finales */
/* Réserve n octets exécutables proches de l'image (thunks). */
uint8_t *module_cave_alloc(module *m, size_t n);

#endif
