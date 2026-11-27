/* mkeboot : transforme un ELF PIE x86-64 produit par gcc/ld en eboot de test
 * au format ELF PS5 (type 0xFE10), avec des imports par NID.
 *
 *   mkeboot entrée.elf sortie.bin [--plain] [--prx]
 *
 * Opérations :
 *  - les symboles importés (non définis et nommés) sont renommés
 *    "NID#B#B" (NID = hachage du nom ; bibliothèque 1 = libkernel) ;
 *    --plain garde les noms en clair (chemin de repli du linker) ;
 *  - les tables (chaînes, symboles, relocations) sont copiées dans un bloc
 *    ajouté en fin de fichier, décrit par PT_SCE_DYNLIBDATA ;
 *  - une nouvelle table dynamique aux tags SCE (offsets dans ce bloc) est
 *    ajoutée et désignée par PT_DYNAMIC ;
 *  - la section .data.sce_process_param devient PT_SCE_PROCPARAM.
 * Outil de test uniquement : aucune donnée Sony n'est utilisée. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "elf_ps.h"
#include "nid.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *g_in;
static size_t   g_insz;

static void die(const char *m) { fprintf(stderr, "mkeboot : %s\n", m); exit(1); }

/* Tampon extensible simple. */
typedef struct { uint8_t *p; size_t n, cap; } buf;
static size_t put(buf *b, const void *d, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 256;
        b->p = realloc(b->p, b->cap);
        if (!b->p) die("mémoire");
    }
    size_t at = b->n;
    if (d) memcpy(b->p + at, d, n); else memset(b->p + at, 0, n);
    b->n += n;
    return at;
}
static void pad(buf *b, size_t a) { while (b->n % a) put(b, NULL, 1); }

static const Elf64_Shdr *find_sec(const Elf64_Ehdr *eh, const char *name)
{
    const Elf64_Shdr *sh = (const void *)(g_in + eh->e_shoff);
    const char *shs = (const char *)g_in + sh[eh->e_shstrndx].sh_offset;
    for (int i = 0; i < eh->e_shnum; i++)
        if (!strcmp(shs + sh[i].sh_name, name)) return &sh[i];
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage : mkeboot entrée.elf sortie.bin [--plain] [--prx]\n"); return 1; }
    int plain = 0, prx = 0;
    for (int a = 3; a < argc; a++) {
        if (!strcmp(argv[a], "--plain")) plain = 1;
        else if (!strcmp(argv[a], "--prx")) prx = 1;   /* module ET_SCE_DYNAMIC, exports par NID */
        else die("option inconnue");
    }

    FILE *f = fopen(argv[1], "rb");
    if (!f) die("lecture impossible");
    fseek(f, 0, SEEK_END); g_insz = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    g_in = malloc(g_insz);
    if (!g_in || fread(g_in, 1, g_insz, f) != g_insz) die("lecture");
    fclose(f);

    Elf64_Ehdr *eh = (Elf64_Ehdr *)g_in;
    if (g_insz < sizeof *eh || memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_machine != EM_X86_64 ||
        eh->e_type != ET_DYN || !eh->e_shoff)
        die("il faut un ELF PIE x86-64 avec en-têtes de sections");

    const Elf64_Shdr *s_dynsym = find_sec(eh, ".dynsym"), *s_dynstr = find_sec(eh, ".dynstr");
    const Elf64_Shdr *s_rela = find_sec(eh, ".rela.dyn"), *s_jmp = find_sec(eh, ".rela.plt");
    const Elf64_Shdr *s_pp = find_sec(eh, ".data.sce_process_param");
    if (!s_dynsym || !s_dynstr) die(".dynsym/.dynstr absents");

    const Elf64_Sym *syms = (const void *)(g_in + s_dynsym->sh_offset);
    size_t nsyms = s_dynsym->sh_size / sizeof *syms;
    const char *str = (const char *)g_in + s_dynstr->sh_offset;

    /* 1. nouvelle table de chaînes + table de symboles */
    buf bstr = {0}, bsym = {0};
    put(&bstr, "", 1);
    size_t lib_off = put(&bstr, "libkernel", 10);
    int nimp = 0;
    for (size_t i = 0; i < nsyms; i++) {
        Elf64_Sym s = syms[i];
        const char *name = str + s.st_name;
        if (i == 0 || !*name) { s.st_name = 0; put(&bsym, &s, sizeof s); continue; }
        if (s.st_shndx == SHN_UNDEF && !plain) {
            char nid[12], full[32];
            nid_of(name, nid);
            snprintf(full, sizeof full, "%s#B#B", nid);
            s.st_name = (uint32_t)put(&bstr, full, strlen(full) + 1);
            nimp++;
        } else if (prx && ELF64_ST_BIND(s.st_info) != STB_LOCAL && !plain) {
            char nid[12], full[32];          /* export : "NID#A#A" comme un vrai module */
            nid_of(name, nid);
            snprintf(full, sizeof full, "%s#A#A", nid);
            s.st_name = (uint32_t)put(&bstr, full, strlen(full) + 1);
        } else {
            s.st_name = (uint32_t)put(&bstr, name, strlen(name) + 1);
            if (s.st_shndx == SHN_UNDEF) nimp++;
        }
        put(&bsym, &s, sizeof s);
    }

    /* 2. bloc DYNLIBDATA : symboles, chaînes, relocations */
    buf blob = {0};
    size_t o_sym = put(&blob, bsym.p, bsym.n);
    size_t o_str = put(&blob, bstr.p, bstr.n);
    pad(&blob, 8);
    size_t o_rela = blob.n, n_rela = s_rela ? s_rela->sh_size : 0;
    if (n_rela) put(&blob, g_in + s_rela->sh_offset, n_rela);
    size_t o_jmp = blob.n, n_jmp = s_jmp ? s_jmp->sh_size : 0;
    if (n_jmp) put(&blob, g_in + s_jmp->sh_offset, n_jmp);

    /* 3. nouvelle table dynamique */
    Elf64_Dyn dyn[] = {
        { DT_SCE_STRTAB,   { o_str } }, { DT_SCE_STRSZ,    { bstr.n } },
        { DT_SCE_SYMTAB,   { o_sym } }, { DT_SCE_SYMTABSZ, { bsym.n } },
        { DT_SCE_RELA,     { o_rela } }, { DT_SCE_RELASZ,  { n_rela } },
        { DT_SCE_JMPREL,   { o_jmp } }, { DT_SCE_PLTRELSZ, { n_jmp } },
        { DT_SCE_IMPORT_LIB, { lib_off | (1ull << 48) } },
        { DT_NULL, { 0 } },
    };

    /* 4. fichier de sortie = entrée + bloc + dyn + phdrs */
    buf out = {0};
    put(&out, g_in, g_insz);
    pad(&out, 16);
    size_t f_blob = put(&out, blob.p, blob.n);
    pad(&out, 16);
    size_t f_dyn = put(&out, dyn, sizeof dyn);
    pad(&out, 16);

    const Elf64_Phdr *oph = (const void *)(g_in + eh->e_phoff);
    buf ph = {0};
    for (int i = 0; i < eh->e_phnum; i++) {
        Elf64_Phdr p = oph[i];
        if (p.p_type == PT_INTERP || p.p_type == PT_PHDR) continue;
        if (p.p_type == PT_DYNAMIC) {
            p.p_offset = f_dyn; p.p_vaddr = p.p_paddr = 0;
            p.p_filesz = p.p_memsz = sizeof dyn;
        }
        put(&ph, &p, sizeof p);
    }
    Elf64_Phdr dl = { .p_type = PT_SCE_DYNLIBDATA, .p_flags = PF_R, .p_offset = f_blob,
                      .p_filesz = blob.n, .p_align = 16 };
    put(&ph, &dl, sizeof dl);
    if (s_pp) {
        Elf64_Phdr pp = { .p_type = PT_SCE_PROCPARAM, .p_flags = PF_R, .p_offset = s_pp->sh_offset,
                          .p_vaddr = s_pp->sh_addr, .p_paddr = s_pp->sh_addr,
                          .p_filesz = s_pp->sh_size, .p_memsz = s_pp->sh_size, .p_align = 8 };
        put(&ph, &pp, sizeof pp);
    }
    size_t f_ph = put(&out, ph.p, ph.n);

    Elf64_Ehdr *neh = (Elf64_Ehdr *)out.p;
    neh->e_type = prx ? ET_SCE_DYNAMIC : ET_SCE_DYNEXEC;
    neh->e_phoff = f_ph;
    neh->e_phnum = (uint16_t)(ph.n / sizeof(Elf64_Phdr));

    f = fopen(argv[2], "wb");
    if (!f || fwrite(out.p, 1, out.n, f) != out.n || fclose(f)) die("écriture");
    printf("mkeboot : %s -> %s (%d imports%s, %zu octets de relocations)\n",
           argv[1], argv[2], nimp, plain ? " en clair" : " par NID", n_rela + n_jmp);
    return 0;
}
