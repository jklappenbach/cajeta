#!/bin/bash
# kernel-patterns 10a.3.1: the wide tile with a column bias at the transformer block's shapes. Usage: bias.sh <backend>...
# Columns, medians in us: hand bias, plan bias, hand plain, plan plain, three hand bias launches to one sync, three plan bias launches. Three passes.
D=$(cd "$(dirname "$0")" && pwd)
C=${CAJETA:-$(cd "$(dirname "$0")/../.." && pwd)/build/src/cajeta}
U=${UNIT_CJA:?set UNIT_CJA to the cajeta-unit archive, dev.cajeta.unit-*.cja}
export TMPDIR="${TMPDIR:-/tmp}"
pgrep -fa '[R]unner.Worker'
for b in "$@"; do
    o="$D/out-$b"
    "$C" --emit=exe --release --xpu-backend="$b" --classpath="$o/kernels.cja,$U" -o "$o/bias" bench.Bias.main "$D/src" "$o" > "$o/bias.log" 2>&1 || { tail -5 "$o/bias.log"; exit 1; }
done
for pass in 1 2 3; do
    for b in "$@"; do
        rb=$b; [ "$b" = amdgpu ] && rb=hip
        CAJETA_XPU_BACKEND="$rb" "$D/out-$b/bias" | grep '^row' | sed "s/^row/$b $pass/"
    done
done
