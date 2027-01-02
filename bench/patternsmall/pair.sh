#!/bin/bash
# kernel-patterns 10a.2.4: the mlp's forward step, medians in hundredths of a microsecond per round: hand, plans, small tiles, one small tile twice, hand then small tile. Usage: pair.sh <backend>...
D=$(cd "$(dirname "$0")" && pwd)
C=${CAJETA:-$(cd "$(dirname "$0")/../.." && pwd)/build/src/cajeta}
U=${UNIT_CJA:?set UNIT_CJA to the cajeta-unit archive, dev.cajeta.unit-*.cja}
export TMPDIR="${TMPDIR:-/tmp}"
pgrep -fa '[R]unner.Worker'
for b in "$@"; do
    o="$D/out-$b"
    "$C" --emit=exe --release --xpu-backend="$b" --classpath="$o/kernels.cja,$U" -o "$o/pair" bench.Pair.main "$D/src" "$o" > "$o/pair.log" 2>&1 || { tail -5 "$o/pair.log"; exit 1; }
done
for b in "$@"; do
    rb=$b; [ "$b" = amdgpu ] && rb=hip
    CAJETA_XPU_BACKEND="$rb" "$D/out-$b/pair" | grep '^row' | sed "s/^row/$b/"
done
