#!/bin/bash
# kernel-patterns 10a G2: the templated small tile below Gemm.large. Usage: run.sh <backend>... (amdgpu, vulkan, cpu)
# Columns, medians in tenths of a microsecond: hand linear (bias, relu), small tile same, hand again, hand plain 16, small tile plain, templated plain 16, small right transposed, small left transposed, hand copy then plain 16. Three passes.
D=$(cd "$(dirname "$0")" && pwd)
C=${CAJETA:-$(cd "$(dirname "$0")/../.." && pwd)/build/src/cajeta}
K=${KERNELS:?set KERNELS to the kernels directory of a cajeta-ml checkout}
U=${UNIT_CJA:?set UNIT_CJA to the cajeta-unit archive, dev.cajeta.unit-*.cja}
export TMPDIR="${TMPDIR:-/tmp}"
pgrep -fa '[R]unner.Worker'
for b in "$@"; do
    o="$D/out-$b"; mkdir -p "$o"
    "$C" --emit=cja -o "$o/kernels.cja" --xpu-backend="$b" --classpath="$U" dev.cajeta.ml.kernels.Kernels.version "$K/src/main/cajeta" "$o" > "$o/build.log" 2>&1 || { tail -5 "$o/build.log"; exit 1; }
    "$C" --emit=exe --release --xpu-backend="$b" --classpath="$o/kernels.cja,$U" -o "$o/sm" bench.Sm.main "$D/src" "$o" >> "$o/build.log" 2>&1 || { tail -5 "$o/build.log"; exit 1; }
done
for pass in 1 2 3; do
    for b in "$@"; do
        rb=$b; [ "$b" = amdgpu ] && rb=hip
        CAJETA_XPU_BACKEND="$rb" "$D/out-$b/sm" | grep '^row' | sed "s/^row/$b $pass/"
    done
done
