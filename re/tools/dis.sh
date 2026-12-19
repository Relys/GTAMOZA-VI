#!/bin/sh
# usage: dis.sh <rva-start-hex> <length-hex>   (read-only disassembly of the game exe)
OD=$(command -v llvm-objdump)
EXE=${EXE:?set EXE to the game exe (game_scarlett_master.exe of build 1.0.2.1)}
s=$((0x140000000 + $1)); e=$((s + $2))
"$OD" -d --no-show-raw-insn -M intel --start-address=$s --stop-address=$e "$EXE" | tail -n +7 | sed -e 's/ *<\.text[^>]*>//' -e 's/<__XMemAllocationHooks__[^>]*>//'
