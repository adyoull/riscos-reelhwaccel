#!/bin/bash
# hwvideo/ipum/build.sh [OUTDIR] - builds the HWVideoIPU module (HWVideoIPU,ffa):
# freestanding C and the header in assembler, linked at 0 with the header
# first and written out flat (as hevchw/module). A module is loaded anywhere
# in the RMA, so anything that would need relocating is refused.
# Part of riscos-reelhwaccel (hwvideo). GPL version 2 (see COPYING).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-$HERE/out}
CROSS=${MODULE_CROSS:-arm-linux-gnueabihf-}
mkdir -p "$OUT"
CFLAGS="-O2 -marm -march=armv7-a -mfloat-abi=hard -mfpu=vfpv3 -mgeneral-regs-only
  -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -fPIE -fvisibility=hidden
  -fno-stack-protector -fno-common -fno-unwind-tables -fno-asynchronous-unwind-tables
  -fno-plt -mno-unaligned-access -Wall -Wextra -Werror"
${CROSS}gcc $CFLAGS -S -o "$OUT/offsets.s" "$HERE/offsets.c"
sed -n 's/^.*->\(WS_[A-Z_]*\) #\{0,1\}\([0-9]*\).*/        .equ \1, \2/p' "$OUT/offsets.s" > "$OUT/offsets.inc"
[ "$(wc -l < "$OUT/offsets.inc")" = 8 ] || { echo "ipum: offsets not found"; cat "$OUT/offsets.inc"; exit 1; }
${CROSS}gcc $CFLAGS -c -o "$OUT/ipum.o" "$HERE/ipum.c"
${CROSS}gcc $CFLAGS -c -o "$OUT/vpum.o" "$HERE/vpum.c"
{ cat "$OUT/offsets.inc"; cat "$HERE/header.s"; } > "$OUT/header_all.s"
${CROSS}gcc -march=armv7-a -mfloat-abi=hard -c -o "$OUT/header.o" "$OUT/header_all.s"
cat > "$OUT/module.ld" <<'LD'
ENTRY(module_base)
SECTIONS
{
  . = 0;
  .text : { *(.text.header) *(.text .text.*) *(.rodata .rodata.*) *(.data .data.*) *(.bss .bss.* COMMON) . = ALIGN(4); }
  /DISCARD/ : { *(.comment) *(.ARM.attributes) *(.note*) *(.ARM.exidx*) }
}
LD
${CROSS}ld -nostdlib --emit-relocs -T "$OUT/module.ld" -o "$OUT/ipum.elf" "$OUT/header.o" "$OUT/ipum.o" "$OUT/vpum.o"
BAD=$(${CROSS}readelf -rW "$OUT/ipum.elf" | grep -E 'R_ARM_(ABS|GOT|BASE|TARGET1|GLOB|JUMP|RELATIVE)' || true)
[ -z "$BAD" ] || { echo "ipum: relocations a module can't have:"; echo "$BAD"; exit 1; }
SECS=$(${CROSS}readelf -SW "$OUT/ipum.elf" | grep -oE '\] \.[a-z.]+' | sed 's/] //' | grep -vE '^\.(text|symtab|strtab|shstrtab|rel\.text)$' || true)
[ -z "$SECS" ] || { echo "ipum: unexpected sections: $SECS"; exit 1; }
${CROSS}objcopy -O binary "$OUT/ipum.elf" "$OUT/HWVideoIPU,ffa"
FIRST=$(od -An -tx4 -N4 "$OUT/HWVideoIPU,ffa" | tr -d ' ')
[ "$FIRST" = 00000000 ] || { echo "ipum: the header isn't first"; exit 1; }
echo "ipum: $OUT/HWVideoIPU,ffa ($(stat -c %s "$OUT/HWVideoIPU,ffa") bytes)"
