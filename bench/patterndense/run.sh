#!/bin/bash
# kernel-patterns 10a G2: the templated dense tile against the hand tile. Usage: run.sh <backend>... (amdgpu, vulkan, cpu)
# Columns: shape m x n x k, hand median us, then tile, right-transposed and left-transposed time over hand, per mille. Three passes.
D=$(cd "$(dirname "$0")" && pwd)
C=${CAJETA:-$(cd "$(dirname "$0")/../.." && pwd)/build/src/cajeta}
K=${KERNELS:?set KERNELS to the kernels directory of a cajeta-ml checkout}
U=${UNIT_CJA:?set UNIT_CJA to the cajeta-unit archive, dev.cajeta.unit-*.cja}
export TMPDIR="${TMPDIR:-/tmp}"
pgrep -fa '[R]unner.Worker'
for b in "$@"; do
    o="$D/out-$b"; mkdir -p "$o"
    "$C" --emit=cja -o "$o/kernels.cja" --xpu-backend="$b" --classpath="$U" dev.cajeta.ml.kernels.Kernels.version "$K/src/main/cajeta" "$o" > "$o/build.log" 2>&1 || { tail -5 "$o/build.log"; exit 1; }
    "$C" --emit=exe --release --xpu-backend="$b" --classpath="$o/kernels.cja,$U" -o "$o/d" bench.D.main "$D/src" "$o" >> "$o/build.log" 2>&1 || { tail -5 "$o/build.log"; exit 1; }
done
for pass in 1 2 3; do
    for b in "$@"; do
        rb=$b; [ "$b" = amdgpu ] && rb=hip
        CAJETA_XPU_BACKEND="$rb" "$D/out-$b/d" | grep '^row' | sed "s/^row/$b $pass/"
    done
done
