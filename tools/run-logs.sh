#!/bin/sh
# Lance ps5emu dans une fenêtre Konsole, logs en direct (copie dans /tmp/ps5emu-scratch/live.log).
cd "$(dirname "$0")/.." || exit 1
make -j16 || { echo "build échoué"; read -r _; exit 1; }
./build/ps5emu "${1:-homebrew/PPSA99000/eboot.bin}" 2>&1 | tee /tmp/ps5emu-scratch/live.log
echo; echo "ps5emu terminé — Entrée pour fermer"; read -r _
