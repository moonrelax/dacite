/* Structures ELF64 et constantes propres aux exécutables PS4/PS5.
 * Les constantes viennent de la documentation publique du format. */
#ifndef PS5EMU_ELF_PS_H
#define PS5EMU_ELF_PS_H
#include <elf.h>     /* Elf64_Ehdr, Elf64_Phdr, Elf64_Sym, Elf64_Rela, R_X86_64_* */

/* e_type */
#define ET_SCE_EXEC        0xFE00
#define ET_SCE_DYNEXEC     0xFE10   /* exécutable principal relocalisable */
#define ET_SCE_DYNAMIC     0xFE18   /* module .prx */

/* p_type */
#define PT_SCE_RELA         0x60000000
#define PT_SCE_DYNLIBDATA   0x61000000
#define PT_SCE_PROCPARAM    0x61000001
#define PT_SCE_MODULE_PARAM 0x61000002
#define PT_SCE_RELRO        0x61000010
#define PT_SCE_COMMENT      0x6FFFFF00
#define PT_SCE_VERSION      0x6FFFFF01

/* d_tag de la table dynamique SCE */
#define DT_SCE_IDTABENTSZ        0x61000005
#define DT_SCE_FINGERPRINT       0x61000007
#define DT_SCE_ORIGINAL_FILENAME 0x61000009
#define DT_SCE_MODULE_INFO       0x6100000D
#define DT_SCE_NEEDED_MODULE     0x6100000F
#define DT_SCE_MODULE_ATTR       0x61000011
#define DT_SCE_EXPORT_LIB        0x61000013
#define DT_SCE_IMPORT_LIB        0x61000015
#define DT_SCE_EXPORT_LIB_ATTR   0x61000017
#define DT_SCE_IMPORT_LIB_ATTR   0x61000019
#define DT_SCE_HASH              0x61000025
#define DT_SCE_PLTGOT            0x61000027
#define DT_SCE_JMPREL            0x61000029
#define DT_SCE_PLTREL            0x6100002B
#define DT_SCE_PLTRELSZ          0x6100002D
#define DT_SCE_RELA              0x6100002F
#define DT_SCE_RELASZ            0x61000031
#define DT_SCE_RELAENT           0x61000033
#define DT_SCE_STRTAB            0x61000035
#define DT_SCE_STRSZ             0x61000037
#define DT_SCE_SYMTAB            0x61000039
#define DT_SCE_SYMENT            0x6100003B
#define DT_SCE_HASHSZ            0x6100003D
#define DT_SCE_SYMTABSZ          0x6100003F
/* Variantes PS5 (mêmes encodages que les balises PS4 ci-dessus) */
#define DT_SCE_EXPORT_LIB_PS5    0x61000047
#define DT_SCE_IMPORT_LIB_PS5    0x61000049

/* Magies des conteneurs SELF signés/chiffrés (4 premiers octets du fichier). */
#define SELF_MAGIC_PS4  0x1D3D154Fu  /* octets 4F 15 3D 1D */
#define SELF_MAGIC_PS5  0xEEF51454u  /* octets 54 14 F5 EE */

/* Paramètres de processus (pointés par PT_SCE_PROCPARAM). */
#define PROCPARAM_MAGIC 0x4942524Fu  /* "ORBI" */
typedef struct {
    uint64_t size;
    uint32_t magic;
    uint32_t entry_count;
    uint64_t sdk_version;
} sce_proc_param_head;

#endif
