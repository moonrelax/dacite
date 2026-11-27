#!/bin/sh
# Lien d'un eboot de test : ld abandonne les symboles non résolus d'un PIE
# sans bibliothèque partagée. On génère donc une bibliothèque factice qui
# déclare chaque import ; ld émet alors de vraies relocations JUMP_SLOT /
# GLOB_DAT nommées, que mkeboot convertit en NID.
#   link.sh sortie.elf dossier_tmp objets.o... -- options_ld...
set -e
out=$1; tmp=$2; shift 2
objs=; while [ "$1" != "--" ]; do objs="$objs $1"; shift; done; shift
base=$(basename "$out" .elf)
{ nm -u --format=just-symbols $objs | sort -u
  nm --defined-only --format=just-symbols $objs | sort -u
  nm --defined-only --format=just-symbols $objs | sort -u
  echo _GLOBAL_OFFSET_TABLE_; echo _GLOBAL_OFFSET_TABLE_
} | sort | uniq -u | sed 's/.*/void &(void){}/' > "$tmp/$base-imp.c"
${CC:-gcc} -shared -nostdlib -fPIC -fno-builtin -w "$tmp/$base-imp.c" -o "$tmp/lib$base-imp.so"
${CC:-gcc} "$@" $objs -L"$tmp" -l"$base-imp" -o "$out"
