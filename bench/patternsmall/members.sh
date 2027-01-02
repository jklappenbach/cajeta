#!/bin/bash
# kernel-patterns 10a.3.1 (G2): each dense member ml runs, hand route against plan, at the transformer block's shapes. Usage: members.sh <backend>...
# Rebuilds the kernels archive from the tree. Columns: member, shape, hand median us, plan median us, plan over hand per mille. Three passes.
D=$(cd "$(dirname "$0")" && pwd)
C=${CAJETA:-$(cd "$(dirname "$0")/../.." && pwd)/build/src/cajeta}
K=${KERNELS:?set KERNELS to the kernels directory of a cajeta-ml checkout}
U=${UNIT_CJA:?set UNIT_CJA to the cajeta-unit archive, dev.cajeta.unit-*.cja}
export TMPDIR="${TMPDIR:-/tmp}"
pgrep -fa '[R]unner.Worker'
for b in "$@"; do
    o="$D/out-$b"; mkdir -p "$o"
    "$C" --emit=cja -o "$o/kernels.cja" --xpu-backend="$b" --classpath="$U" dev.cajeta.ml.kernels.Kernels.version "$K/src/main/cajeta" "$o" > "$o/build.log" 2>&1 || { tail -5 "$o/build.log"; exit 1; }
    "$C" --emit=exe --release --xpu-backend="$b" --classpath="$o/kernels.cja,$U" -o "$o/members" bench.Members.main "$D/src" "$o" >> "$o/build.log" 2>&1 || { tail -5 "$o/build.log"; exit 1; }
done
for pass in 1 2 3; do
    for b in "$@"; do
        rb=$b; [ "$b" = amdgpu ] && rb=hip
        CAJETA_XPU_BACKEND="$rb" "$D/out-$b/members" | grep '^row' | sed "s/^row/$b $pass/"
    done
done
