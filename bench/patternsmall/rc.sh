#!/bin/bash
# kernel-patterns 10.2.1.5 (G2): row kernels, hand against chain. Usage: rc.sh <backend>...
# Rebuilds the kernels archive from the tree unless NOARCHIVE is set; ENTRY picks the bench method (main, cross). Columns: kernel, shape, hand median us, chain median us, elements that differ in bits. Three passes.
D=$(cd "$(dirname "$0")" && pwd)
C=${CAJETA:-$(cd "$(dirname "$0")/../.." && pwd)/build/src/cajeta}
K=${KERNELS:?set KERNELS to the kernels directory of a cajeta-ml checkout}
U=${UNIT_CJA:?set UNIT_CJA to the cajeta-unit archive, dev.cajeta.unit-*.cja}
export TMPDIR="${TMPDIR:-/tmp}"
pgrep -fa '[R]unner.Worker'
for b in "$@"; do
    o="$D/out-$b"; mkdir -p "$o"
    [ -n "$NOARCHIVE" ] || "$C" --emit=cja -o "$o/kernels.cja" --xpu-backend="$b" --classpath="$U" dev.cajeta.ml.kernels.Kernels.version "$K/src/main/cajeta" "$o" > "$o/build.log" 2>&1 || { tail -5 "$o/build.log"; exit 1; }
    "$C" --emit=exe --release --xpu-backend="$b" --classpath="$o/kernels.cja,$U" -o "$o/rc" bench.${CLS:-Rc}.${ENTRY:-main} "$D/src" "$o" >> "$o/build.log" 2>&1 || { tail -5 "$o/build.log"; exit 1; }
done
for pass in 1 2 3; do
    for b in "$@"; do
        rb=$b; [ "$b" = amdgpu ] && rb=hip
        CAJETA_XPU_BACKEND="$rb" "$D/out-$b/rc" | grep '^row' | sed "s/^row/$b $pass/"
    done
done
