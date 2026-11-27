#!/bin/sh
# Lance chaque test et affiche OK ou ÉCHEC. Code de sortie = nombre d'échecs.
B=${B:-build}
EMU=$B/ps5emu
G=$B/guest
export SDL_VIDEODRIVER=${SDL_VIDEODRIVER:-dummy}
export SDL_RENDER_DRIVER=${SDL_RENDER_DRIVER:-software}
export SDL_AUDIODRIVER=dummy
fails=0
LOG=$B/test-logs; mkdir -p "$LOG"

res() { # nom ok(0/1)
    if [ "$2" -eq 0 ]; then printf '  %-32s OK\n' "$1"; else printf '  %-32s ÉCHEC (voir %s)\n' "$1" "$LOG/$3.log"; fails=$((fails+1)); fi
}
run() { # nom-log args... -> code dans $rc, sortie dans le log
    n=$1; shift
    timeout 20 "$EMU" "$@" >"$LOG/$n.log" 2>&1; rc=$?
}

echo "== tests unitaires"
$B/unit $B/ps_test.spv $B/vs_test.spv $B/vs_tri.spv $B/ps_itp.spv $B/ps_mem.spv $B/ps_expl.spv $B/ps_mimg.spv >"$LOG/unit.log" 2>&1; res "sha1 / NID / PM4 / shaders" $? unit
if command -v spirv-val >/dev/null 2>&1; then
    spirv-val --target-env vulkan1.0 $B/ps_test.spv >"$LOG/spirv-val.log" 2>&1; res "SPIR-V valide (spirv-val)" $? spirv-val
    spirv-val --target-env vulkan1.0 $B/vs_test.spv >"$LOG/spirv-val-vs.log" 2>&1; res "VS plein écran valide (spirv-val)" $? spirv-val-vs
    spirv-val --target-env vulkan1.0 $B/vs_tri.spv >"$LOG/spirv-val-vstri.log" 2>&1; res "VS traduit valide (spirv-val)" $? spirv-val-vstri
    spirv-val --target-env vulkan1.0 $B/ps_itp.spv >"$LOG/spirv-val-itp.log" 2>&1; res "PS interpolé valide (spirv-val)" $? spirv-val-itp
    spirv-val --target-env vulkan1.0 $B/ps_mem.spv >"$LOG/spirv-val-mem.log" 2>&1; res "PS mémoire valide (spirv-val)" $? spirv-val-mem
    spirv-val --target-env vulkan1.0 $B/ps_expl.spv >"$LOG/spirv-val-expl.log" 2>&1; res "PS sommets explicites (spirv-val)" $? spirv-val-expl
    spirv-val --target-env vulkan1.0 $B/ps_mimg.spv >"$LOG/spirv-val-mimg.log" 2>&1; res "PS MIMG valide (spirv-val)" $? spirv-val-mimg
else
    printf '  %-32s ignoré (spirv-val absent)\n' "SPIR-V valide (spirv-val)"
fi

echo "== tests invités"
run hello $G/hello.bin
grep -q "argc=1 42 ok" "$LOG/hello.log" && [ $rc -eq 0 ]; res "printf" $? hello

run hello-plain $G/hello-plain.bin
grep -q "42 ok" "$LOG/hello-plain.log" && [ $rc -eq 0 ]; res "imports par nom en clair" $? hello-plain
run prx $G/prxapp/eboot.bin
grep -q "prx ok" "$LOG/prx.log" && grep -q "module_start" "$LOG/prx.log" && [ $rc -eq 0 ]; res "modules sce_module (.sprx)" $? prx

run exitcode $G/exitcode.bin
[ $rc -eq 7 ]; res "code de sortie (7)" $? exitcode

for m in gs call; do
    run tls-$m --tls=$m $G/tls.bin
    grep -q "tls ok" "$LOG/tls-$m.log" && [ $rc -eq 0 ]; res "TLS fs:[0] (--tls=$m)" $? tls-$m
    run threads-$m --tls=$m $G/threads.bin
    grep -q "compteur=400000" "$LOG/threads-$m.log" && [ $rc -eq 0 ]; res "threads + mutex (--tls=$m)" $? threads-$m
done

run unknown $G/unknown.bin
grep -q "import inconnu" "$LOG/unknown.log" && grep -q "renvoie 0" "$LOG/unknown.log" && [ $rc -eq 0 ]; res "import inconnu -> stub" $? unknown

rm -f $B/gradient.ppm
run gradient --dump-frame $B/gradient.ppm $G/gradient.bin
[ $rc -eq 0 ] && $B/checkppm $B/gradient.ppm >>"$LOG/gradient.log" 2>&1; res "VideoOut dégradé (capture)" $? gradient

export PS5EMU_PAD_TEST="K,Up,W"
run pad $G/pad.bin
unset PS5EMU_PAD_TEST
grep -q "pad ok" "$LOG/pad.log" && [ $rc -eq 0 ]; res "manette (touches simulées)" $? pad

run audio $G/audio.bin
grep -q "audio ok" "$LOG/audio.log" && [ $rc -eq 0 ]; res "AudioOut (cadence 48 kHz)" $? audio

run gpu $G/gpu.bin
grep -q "gpu ok" "$LOG/gpu.log" && [ $rc -eq 0 ]; res "PM4 (lecteur de commandes GPU)" $? gpu

run draw $G/draw.bin
if grep -q "rendu Vulkan indisponible" "$LOG/draw.log"; then
    printf '  %-32s ignoré (pas de Vulkan)\n' "PM4 draw rendu (Vulkan)"
else
    grep -q "draw ok" "$LOG/draw.log" && [ $rc -eq 0 ]; res "PM4 draw rendu (Vulkan hors écran)" $? draw
fi

run tri $G/tri.bin
if grep -q "rendu Vulkan indisponible" "$LOG/tri.log"; then
    printf '  %-32s ignoré (pas de Vulkan)\n' "triangle VS + interpolation"
else
    grep -q "tri ok" "$LOG/tri.log" && [ $rc -eq 0 ]; res "triangle VS + interpolation" $? tri
fi

run mem $G/mem.bin
if grep -q "rendu Vulkan indisponible" "$LOG/mem.log"; then
    printf '  %-32s ignoré (pas de Vulkan)\n' "lectures mémoire SMEM/MUBUF"
else
    grep -q "mem ok" "$LOG/mem.log" && [ $rc -eq 0 ]; res "lectures mémoire SMEM/MUBUF" $? mem
fi

printf '\117\025\075\035' > $B/fake_self.bin
head -c 4096 /dev/zero >> $B/fake_self.bin
run self $B/fake_self.bin
[ $rc -eq 2 ] && grep -qi "chiffr" "$LOG/self.log"; res "SELF chiffré -> message, code 2" $? self

echo
if [ $fails -eq 0 ]; then echo "Tous les tests : OK"; else echo "$fails test(s) en ÉCHEC"; fi
exit $fails
