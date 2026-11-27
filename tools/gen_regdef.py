import re,sys
src=open(sys.argv[1]).read()
def sets(name):
    i=src.index(name); j=src.index(']);',i)+1
    body=src[i:j]
    arrs=re.findall(r'\[([^\[\]]*)\]',body)
    return [[int(x,16) for x in re.findall(r'0x[0-9a-fA-F]+',a)] for a in arrs]
out=["/* Généré par tools/gen_regdef.py — NE PAS ÉDITER.",
" * Valeurs par défaut des registres Agc, version 10 (partagée par la v12).",
" * Données issues de l'implémentation publique Kyty (GPL-2.0), via la",
" * référence SharpEmu (GPL-2.0-or-later) ; le code de construction est le nôtre. */",
"#include <stdint.h>"]
names=["regs0","off0","regs1","off1","regs2","off2","regs3","off3","types"]
for tag,key in (("pub","PublicRegisterDefaultsVersion10 ="),("int","InternalRegisterDefaultsVersion10 =")):
    a=sets(key); assert len(a)==9,(tag,len(a))
    for n,v in zip(names,a):
        t="uint16_t" if n.startswith("off") else "uint32_t"
        if not v: out.append(f"#define AGC_V10_{tag.upper()}_{n.upper()}_EMPTY 1"); v=[0]
        out.append(f"static const {t} agc_v10_{tag}_{n}[] = {{")
        for k in range(0,len(v),8): out.append("    "+", ".join(f"0x{x:x}" for x in v[k:k+8])+",")
        out.append("};")
        out.append(f"#define AGC_V10_{tag.upper()}_{n.upper()}_N {len(a[names.index(n)])}u")
open(sys.argv[2],"w").write("\n".join(out)+"\n")
