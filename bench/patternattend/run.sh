#!/bin/bash
# kernel-patterns G2: decode attention as a Fold against the hand decode drivers. Usage: run.sh <backend>...
# Columns: op, hand median us, pattern median us, pattern/hand per mille. Three passes.
set -e
D=$(cd "$(dirname "$0")" && pwd)
C=${CAJETA:-$(cd "$(dirname "$0")/../.." && pwd)/build/src/cajeta}
K=${KERNELS:?set KERNELS to the kernels directory of a cajeta-ml checkout}
U=${UNIT_CJA:?set UNIT_CJA to the cajeta-unit archive, dev.cajeta.unit-*.cja}
export TMPDIR="${TMPDIR:-/tmp}"
for b in "$@"; do
    o="$D/out-$b"; mkdir -p "$o"
    "$C" --emit=cja ${CJA_FLAGS:-} -o "$o/kernels.cja" --classpath="$U" dev.cajeta.ml.kernels.Kernels.version "$K/src/main/cajeta" "$o" > "$o/build.log" 2>&1
    "$C" --emit=exe --release --xpu-backend="$b" --classpath="$o/kernels.cja,$U" -o "$o/r" ${MAIN:-bench.A.main} "$D/src" "$o" >> "$o/build.log" 2>&1
done
for pass in 1 2 3; do
    for b in "$@"; do
        CAJETA_XPU_BACKEND="$b" "$o/../out-$b/r" | grep '^row' | sed "s/^row/$b $pass/"
    done
done
