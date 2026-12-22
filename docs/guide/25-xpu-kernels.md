# 25 — Writing XPU Kernels

This chapter shows you how to write a kernel against `cajeta.xpu` that runs
at the ceiling of a device you have never measured, in the regime it serves
(decode, prefill, bind, or a fused chain), and how to confirm that it does.
The substrate's contract is [cajeta.xpu — one kernel, any device](../specification/xpu/CajetaXPU.md).
The reader's map, with the catalogs of every kernel in the LLM and XGBoost
libraries, is [Kernels](../xpu/README.md). How the layer picks among
kernels is described in [Kernel Routing](../specification/xpu/CajetaXPU-Routing.md).

Two kinds of rule follow. The adaptation rules (25.1, 25.8, 25.9) say how
a kernel declares what only its author knows and leaves the rest to the
compiler's measurement, the device's facts and a timed choice. A kernel that
breaks them is frozen to the part on your desk. The performance rules
(25.2 through 25.7) were each measured. Where a number is quoted it was taken
on gfx1151 (Radeon 8060S, wave32, shared LPDDR5X, ~206 GB/s practical
streaming ceiling) or an RTX 4090 (sm_89), and the record that holds it is
named.

## 25.1 What the layer gives you

Ask the device for what you need, and never test a backend name. The one
place the LLM library tests a backend name is a documented watchdog
workaround, and it stands in for no capability.

| you need | ask |
|---|---|
| lanes in a wave | `Group.width()` in the kernel (folded to the built width), `Device.waveSize()` on the host, `Group.laneBlockOf(kernel)` for the width a kernel was built at |
| how many blocks fill the device | `Device.simdCount()`, `Device.dispatchBlocks(wavesPerBlock)`, a floor to start from |
| shared memory you may take | `Device.sharedBytesPerBlock()`; the opt-in ceiling `sharedBytesPerBlockOptIn()` only where the launch asks for it |
| registers, threads and blocks a multiprocessor holds | `Device.registersPerMultiprocessor()`, `threadsPerMultiprocessor()`, `maxBlocksPerMultiprocessor()` |
| L2 size, integrated or discrete, memory | `Device.l2CacheBytes()`, `integrated()`, `memoryBytes()`, `freeMemoryBytes()` (live), `peakBandwidthGBps()` |
| can I use a feature | `Device.supports(Capability)` |
| is this kernel on this build and does it fit here | `Device.kernelAvailable(name)` |
| may a route launch it: available, not held by a recorded defect, not pinned off by a test | `Device.kernelUsable(name)`, `kernelUnusableReason(name)`; holds and overrides on `KernelCap` |
| what the compiler measured about your kernel | `KernelManifest.of(name)`: `vgpr`, `spillBytes`, `ldsStaticBytes`, `threadsPerGroup`, `residentGroupsPerCu`, `occupancyLimiter`, the native ops and their tiers |
| which of my shapes fit here, and which is fastest | `ShapeFilter` over `DeviceFacts.current()` and `KernelFacts.measured`, then `ShapeChoice.choose` (25.8) |
| a measured per-device setting | `Autotune.recallFor / rememberFor` with a build id; `reportUnderperforming` |
| is another process on the device | `Device.foreignLoadPercent()` |
| a device-side timing | `KernelTimer` at its tier (device events on CUDA and HIP, the host clock on cpu, unavailable on Vulkan) |

Inside a kernel body:

- `KernelThread.x()` is the thread in its workgroup and
  `KernelThread.globalIdX()` the flat item; `Workgroup.x()` the workgroup.
- `Group.width()` and `Group.laneId()`; `Wave.shuffleSync`,
  `Wave.reduceSumF32` and the segmented reductions; the `int64` forms with
  an `I64` suffix (`Wave.reduceSumI64`, `prefixSumI64`, `shuffleSyncI64`),
  exact on every backend at every wave width.
- `Workgroup.reduce(GroupOp.Add, x)` (and `Max`, `Min`) across every wave of
  the workgroup with no wave width or count in the source (25.2.3), and
  `Workgroup.scan`, its exclusive prefix (25.2.4).
- `Shared<T> t = shared T[n]` for LDS; `Barrier.workgroup()`.
- `Vector<T,N>` with `vload<N>`, `vstore`, `asWords` / `asBytes`, and `lut4`,
  a 16-entry byte table in one `v_perm_b32`.
- The integer dot products `dotSum` (signed × signed) and `dotAccum`
  (unsigned × signed). See
  [IntegerDotProduct](../specification/gpu/IntegerDotProduct.md).
- `dotSum` on an even-length `Vector<float16, N>` with a `float32`
  accumulator: the products summed in float32, two lanes at a time. On AMD
  GPUs that have it, each pair is one `v_dot2_f32_f16`.
- `CooperativeMatrix<T,16,16,Use>` with `load`, `store`, `mma`, `fromWords`,
  and the epilogues `TileOps.scaledAccumI32`, `rank1Accum`,
  `scaledAccumInto`.

Launch with `k.launch(stream, grid: [workgroups], block: [threads])(args)`.
`grid` is a count of workgroups, and `block` is a count of threads. Every
launch is checked, and a refusal names its reason.

Declare on the kernel what only you know. `@Occupancy(maxThreads = N)` or
`maxWaves = N` states the structural block the design assumes, so the backend
budgets registers for it instead of for a worst-case 1024. `@Wave(width = N)`
belongs only where the indexing cannot be written against `Group.width()`.
`@Unlowered(backend, tracked)` marks a construct a backend cannot lower,
against the plan item that tracks it. A kernel that belongs on some backends
only, such as a cooperative-matrix GEMM on the GPU, says so with
`@Kernel(targets = {"gpu"})`. Elsewhere it is not built and its launch throws
`not a target`, so a router asks `Device.kernelAvailable` before choosing it. A kernel design that has a shape is a
class template with `@Instantiate` and `@Requires` (25.8), and the layer
chooses the tile rather than the author.

The geometry surface does not report bandwidth. Measure it once per device
with a streaming copy at a size well past L2 and keep it in `Autotune`.
Every rule below is stated against it.

## 25.2 Decode: one row, one wave, the bus is the ceiling

A decode mat-vec reads every weight byte once and does almost nothing
with it. Its only figure of merit is bytes per second against the
ceiling, and everything that matters is how the wave touches memory.

- **One wave per row, consecutive lanes reading consecutive bytes.**
  One item per row reads strided. One wave per row reads coalesced.
  The two mappings measured 208 and 162 GB/s on the same kernel body,
  so the mapping sets the ceiling. Short rows pack several per wave so
  that no lanes idle.
- **Take the integer route.** Quantize the activation once to q8_K
  (256 int8 values, eight sub-block sums, one f32 scale, 320 bytes)
  and dot int8 against int8 with `dotSum`. Codebooks and nibbles reach
  int8 through `lut4`. A nonlinear 4-bit codebook decoded this way ran
  at 43 µs against llama.cpp's 58.4. The codebook maps to int8 and
  leaves the f16 scale out of the table. That separation is what keeps
  the whole dot integer.
- **`dotSum` takes a signed receiver.** Read the proven idiom in the
  same kernel family before inventing a bias. A first draft that folded
  +128 into a table and paid it back off the sub-block sum was wrong by
  140% and slower than the plain form.
- **Per-byte reads cost by where they land.** The same `vload` fix
  bought 22% in one format and 0% in another that issued four times
  more byte reads. The second format's bytes were already in the line
  the wave had fetched. Count the lines a wave touches, since the
  number of loads it issues says little.
- **Small tables live in L1 for a 32-lane decode wave.** One wave's
  worth of lookups never amortizes an 8 KB stage into LDS. Reading the
  table from L1 ran at 46.8 t/s against 37.1 staging it. Count lanes
  per stage before staging anything.
- **Halve the accumulators before anything else if the manifest shows
  spill.** Spilling is invisible to wall-clock A/Bs and reads as flat.
  Halving accumulators won 55–70% on kernels whose A/Bs had been flat
  for a week. Read `spillBytes` first, every time.
- **An unpinned launch block caps VGPRs at 192.** A non-literal `block`
  is budgeted for 1024 threads. The fix is `@Occupancy(maxThreads)` on
  the kernel, and a despill would miss the cause. The build fails on
  such a kernel by name
  (`[xpu-kernel-unbounded]`, held only by `@Unbounded(tracked = ...)`),
  so a launcher moved to a derived block without its ceiling cannot
  pass in silence. A kernel with no device code for a declared backend
  fails the same way (`[xpu-kernel-skipped]`, held by
  `@Unlowered(backend = ..., tracked = ...)`).
- **Integer multiply is quarter-rate on RDNA.** `vector * scalar`
  inside a kernel costs eight `v_mul_lo`. Reduce first, then scale once.
  That is integer-exact, and the scale is one multiply.
- **A weight-GB/s figure hides a fixed cost.** Fit `t = bytes / rate + b`
  across formats before chasing a low-bit kernel's apparent slack. At
  2 bits the constant term is most of the time.
- **Dispatch once per bank.** A mixture layer that launches one mat-vec
  per selected expert spends three quarters of its decode outside any
  kernel, 231 ms of device time in 944 ms of wall. One launch per
  projection over an expert-id buffer, in the `mul_mat_vec_id` shape
  with the row's slab offset through `sel[kk]`, took the same model
  from 39.9 to 122.1 t/s and the device to 80% busy. The kernels were
  already bit-identical, so the launch count was the whole cost.

### 25.2.1 Example — an integer decode wave

This is the IQ4_NL mat-vec on the integer route, as shipped. One wave
serves each row, and each lane owns one 32-element block. The nibble
reaches int8 through a 16-entry codebook in a single `lut4`. Two
`dotSum`s run against the q8_K-packed activation, one wave reduction
follows, and lane 0 stores.

`cajeta-llm/src/main/cajeta/dev/cajeta/llm/io/QuantKernel.cajeta:14962-15009`

```cajeta
/**
 * WAVE-COOPERATIVE IQ4_NL x q8_K. Q4_0's twin — one LANE per
 * 32-element block, the same 16-byte payload and f16 scale — with
 * the nibble through a codebook instead of `q - 8`.
 *
 * `dotSum` takes a SIGNED receiver, so the codebook feeds it
 * directly — no bias term, where Q4_0 rides its -8 on the
 * activation sum to keep its quants unsigned.
 */
@Kernel
public static void iq4nlQ8WaveMatVecKernel(KernelBuffer<float32> y,
        KernelBuffer<int8> packed, KernelBuffer<int8> xp,
        uint32 rows, int64 blocksPerRow, int64 yOff) {
    uint32 lane = KernelThread.x();
    uint32 row = KernelThread.globalIdX() / 32;
    int64 prefix = ((blocksPerRow * 2L + 3L) / 4L) * 4L;
    int64 rowBytes = prefix + blocksPerRow * 16L;
    Vector<int8,16> kv = QuantKernel.iq4Kv();
    float32 acc = 0.0f;
    if (row < rows) {
        int64 i = (int64) row;
        int64 wb = (int64) lane;
        while (wb < blocksPerRow) {
            int64 ro = i * rowBytes + prefix + wb * 16L;
            float32 d = QuantKernel.scaleAtDev(packed,
                i * rowBytes / 2L + wb);
            Vector<int8,16> qs = packed.vload<16>(ro);
            Vector<int8,16> dl = (qs & 15).lut4(kv);
            Vector<int8,16> dh = ((qs >> 4) & 15).lut4(kv);
            int64 ab = wb / 8L;
            int64 xb = ab * 320L + (wb % 8L) * 32L;
            Vector<int8,16> a0 = xp.vload<16>(xb);
            Vector<int8,16> a1 = xp.vload<16>(xb + 16L);
            int32 dot = dl.dotSum(a0, 0) + dh.dotSum(a1, 0);
            Vector<int8,4> dv = xp.vload<4>(ab * 320L + 288L);
            float32 xs = Cajeta.bitsToF32(((int32) dv[0] & 255)
                | (((int32) dv[1] & 255) << 8)
                | (((int32) dv[2] & 255) << 16)
                | (((int32) dv[3] & 255) << 24));
            acc = acc + d * xs * (float32) dot;
            wb = wb + 32L;
        }
    }
    float32 tot = Wave.reduceSumF32(acc);
    if (lane == 0 && row < rows) {
        y[yOff + (int64) row] = tot;
    }
}
```

What to read in it:

- `int64 i = (int64) row;` then `i * rowBytes + prefix + wb * 16L` walks
  the resident layout. A row is its f16 scale prefix, padded to a
  dword, followed by dword-clean 16-byte payloads. `scaleAtDev(packed,
  i * rowBytes / 2L + wb)` reads the block's scale from that prefix.
- `int64 wb = (int64) lane; ... wb = wb + 32L;`. Lane `l` takes
  blocks `l, l+32, ...`, so consecutive lanes read consecutive 16-byte
  payloads. That is the coalesced mapping (208 against 162 GB/s).
- `(qs & 15).lut4(kv)` and `((qs >> 4) & 15).lut4(kv)`. The codebook
  maps a nibble to int8 and leaves f16 out, which is what lets the dot
  stay integer. `dl.dotSum(a0, 0)` is signed × signed. The receiver is
  the int8 weight vector and the argument is the int8 activation.
- `ab = wb / 8L; xb = ab * 320L + (wb % 8L) * 32L;`. A q8_K block is
  320 bytes, made of 256 int8 values, eight int32 sub-block sums at
  +256 and one f32 scale at +288. Eight weight blocks of 32 share one
  q8_K block.
- `acc = acc + d * xs * (float32) dot;`. There is one float multiply
  per block, after the integer dot. The kernel reduces first and scales
  once.
- `Wave.reduceSumF32(acc)` then `if (lane == 0 ...)`. The reduction is
  the hardware's, with no LDS tree.

This kernel decodes the IQ4_NL 8B at 211 GB/s. The Q4_0 twin it was
modelled on reads 213. Its first draft folded a +128 bias into the
table for a mixed unsigned × signed dot and was wrong by 140%. Read
the family's proven idiom (`iqDot16` in the same file) before
inventing one.

### 25.2.2 Example — the same kernel, grouped over experts

This is the IQ3_XXS id twin. Everything in the dot loop is the dense
wave kernel's. Three things change, and together they are the whole of
grouped dispatch: which slab row the wave reads, where its activation
starts, and where its output lands.

`cajeta-llm/src/main/cajeta/dev/cajeta/llm/io/QuantKernel.cajeta:13146-13186`

```cajeta
/**
 * 6.4.3 cause 3 — the IQ3_XXS id twin of
 * {@link #iq3xxsQ8WaveMatVecKernel}: one wave per (selection slot,
 * row) against the bank's whole slab, the dot loop unchanged. The
 * codebook experts dispatched one launch per expert per projection
 * because this kernel did not exist.
 */
@Kernel
public static void iq3xxsQ8IdMatVecKernel(KernelBuffer<float32> y,
        KernelBuffer<int8> slab, KernelBuffer<int8> xp,
        KernelBuffer<int32> grid, KernelBuffer<int32> sel,
        uint32 rowsPerExpert, int64 blocksPerRow, int64 xRowBlocks,
        int64 yOff) {
    uint32 lane = KernelThread.x();
    uint32 wave = KernelThread.globalIdX() / 32;
    uint32 kk = wave / rowsPerExpert;
    uint32 row = wave - kk * rowsPerExpert;
    int64 prefix = ((blocksPerRow * 2L + 3L) / 4L) * 4L;
    int64 rowBytes = prefix + blocksPerRow * 96L;
    float32 acc = 0.0f;
    if (row < rowsPerExpert) {
        int64 i = (int64) sel[(int64) kk] * (int64) rowsPerExpert
            + (int64) row;
        int64 xbase = (int64) kk * xRowBlocks;
        int64 sub = (int64) (lane & 7);
        int64 b = (int64) (lane >> 3);
        while (b < blocksPerRow) {
            int64 xb = (xbase + b) * 320L + sub * 32L;
            float32 v = QuantKernel.iq3xxsSub(slab, xp, grid,
                i * rowBytes + prefix + b * 96L, sub, xb);
            acc = acc + QuantKernel.scaleAtDev(slab,
                i * rowBytes / 2L + b)
                * QuantKernel.q8kScaleAtDev(xp, xbase + b) * 0.25f * v;
            b = b + 4L;
        }
    }
    float32 tot = Wave.reduceSumF32(acc);
    if (lane == 0 && row < rowsPerExpert) {
        y[yOff + (int64) kk * (int64) rowsPerExpert + (int64) row] = tot;
    }
}
```

- `kk = wave / rowsPerExpert; row = wave - kk * rowsPerExpert;`. The
  grid is `rowsPerExpert × used` waves, flattened. `kk` is the
  selection slot and `row` is the output row within the expert.
- `i = sel[kk] * rowsPerExpert + row`. This is the row's offset in the
  bank's contiguous slab, read through the device-side selection
  buffer. One launch covers every selected expert, and nothing is read
  back to pick.
- `xbase = kk * xRowBlocks` is 0 in decode, where every expert reads
  the one staged token, and `width/256` when each slot has its own row.
- `y[yOff + kk * rowsPerExpert + row]`. The output is slot-major, so
  the combine reads `used` contiguous rows.

The result is bit-identical to `used` per-expert launches of the dense
kernel over the same slab (§25.7's gate). The difference between 39.9
and 122.1 t/s on a 60-expert model came from the launch count alone,
since the arithmetic was unchanged.

### 25.2.3 Example — a sum across the whole workgroup

`Wave.reduceSumF32` stops at one wave. When every lane needs one value
from the whole workgroup, such as the sum of squares behind an RMSNorm
scale or the maximum behind a softmax, call `Workgroup.reduce`. It
takes `GroupOp.Add`, `GroupOp.Max` or `GroupOp.Min` over a `float32` or
an `int32`, and every lane receives the result.

```cajeta
package guide.xpu;

import cajeta.lang.Math;
import cajeta.xpu.GroupOp;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Workgroup;

public class RmsNorm {
    @Kernel
    @Wave(width = 32)
    public static void rmsNorm(KernelBuffer<float32> y, KernelBuffer<float32> x, uint32 n) {
        uint32 t = KernelThread.x();
        uint32 row = Workgroup.x() * n;
        float32 ss = 0.0f;
        uint32 i = t;
        while (i < n) {
            float32 v = x[row + i];
            ss = ss + v * v;
            i = i + Workgroup.dimX();
        }
        float32 total = Workgroup.reduce(GroupOp.Add, ss);
        float32 scale = 1.0f / Math.sqrt(total / (float32) n + 0.00001f);
        i = t;
        while (i < n) {
            y[row + i] = x[row + i] * scale;
            i = i + Workgroup.dimX();
        }
    }
}
```

What to read in it:

- The kernel names no wave width and no wave count. Each wave reduces
  its lanes as `Wave.reduceSumF32` does, lane 0 of each wave writes its
  partial into scratch the compiler owns, one workgroup barrier
  follows, and then every lane adds the partials from wave 0 upward.
  That is the code a hand-written cross-wave sum spells out, and it
  costs the same one barrier.
- The order is fixed, so a `float32` sum is one defined value. Two
  backends that run the kernel at the same wave width agree bit for
  bit (measured on cpu, nvptx, amdgpu and RADV), and the reference
  interpreter reproduces it. `@Wave(width = 32)`
  pins the width so every backend agrees. A Vulkan device whose subgroups
  are another width runs the kernel as a virtual wave of 32 and agrees too.
- A call inside a loop is safe. Each call site has its own scratch,
  and a call in a loop adds a second barrier so the next trip cannot
  overwrite a partial another wave has not read.
- Launch the kernel with the same constant block at every site. The
  compiler then builds it for that block, so the reduce counts its waves
  at compile time and reads no workgroup size at run time. A block that
  varies costs that read on every launch, about a microsecond on AMD.
- Every lane must reach the call. A call under a branch, a loop exit
  or an early `return` whose condition depends on the lane is refused
  at compile time. Guard the value and leave the call unguarded.
  Compute `0.0f` for a lane past the end and let it contribute.
- The operator is a `GroupOp` literal and the value a `float32` or an
  `int32`. Anything else is refused by name, a `uint32` included.
  Called from host code, it acts as a workgroup of one lane and returns
  its own value. `Workgroup.reduce` also takes an `int64`, exact in any
  order.

### 25.2.4 Example — each lane's place in the workgroup

A filter that writes the items it keeps densely needs each keeping lane
to know how many lanes before it kept one. `Workgroup.scan` returns that
number. It is the exclusive combination over the lanes before this one in
the workgroup's order, and the first lane receives the identity.

```cajeta
package guide.xpu;

import cajeta.xpu.GroupOp;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Workgroup;

public class Compact {
    @Kernel
    @Wave(width = 32)
    public static void keepPositive(KernelBuffer<float32> out, KernelBuffer<int32> counts,
                                    KernelBuffer<float32> x, uint32 n) {
        uint32 g = KernelThread.globalIdX();
        float32 v = 0.0f;
        if (g < n) { v = x[g]; }
        int32 keep = 0;
        if (v > 0.0f) { keep = 1; }
        int32 slot = Workgroup.scan(GroupOp.Add, keep);
        uint32 base = Workgroup.x() * Workgroup.dimX();
        if (keep == 1) { out[base + (uint32) slot] = v; }
        int32 kept = Workgroup.reduce(GroupOp.Add, keep);
        if (KernelThread.x() == 0) { counts[Workgroup.x()] = kept; }
    }
}
```

What to read in it:

- Each workgroup writes its kept values densely into its own span, in
  lane order. Lanes past `n` compute `0.0f` and keep nothing, so every
  lane still reaches both calls.
- It takes `GroupOp.Add`, `Max` or `Min` over an `int32` or an `int64`
  and is exact on every backend. The expansion is the reduce's. Each wave
  scans its lanes, the wave's last lane stores the wave's total, one
  barrier follows, and then each lane adds the totals of the waves before
  its own.
- The workgroup's total is not returned. Take it with a `Workgroup.reduce`
  of the same value, as here, or from the last lane's `slot + keep`.
- The refusals are the reduce's. A call some lane may not reach, an
  operator that is not a `GroupOp` literal, and a value that is not an
  `int32` or `int64` are each refused by name. Inside a loop, each pass
  ends with a barrier.

## 25.3 Prefill: fill the device, then feed the tile

A prefill GEMM is compute- or L2-bound only once every SIMD has work.
Before tuning a tile, check that the grid can fill the device.

- **A launch that issues sixteen workgroups cannot be fast.** One
  expert's GEMM at 64 padded tokens over 2048 outputs is `(2048/128) ×
  (64/64)` = 16 workgroups. It moved 1.62 MB in 182 µs, which is
  8.9 GB/s, 4% of the ceiling, with 89 VGPRs, no spill and healthy
  occupancy in the
  manifest. The kernel was sound and the grid was the problem. Group
  the work into one launch over an expert map (`mul_mat_id`), so that
  no expert gets a launch of its own.
- **Pad to the finest tile the format has.** Padding a ragged expert
  batch of ~34 tokens to 128 rows paid 3.7× dead work. A 64-row tile
  variant with four accumulators instead of eight was lighter (86–148
  VGPRs, no spill) and 31% faster on the same batches.
- **Pick the tile by K.** The cooperative X3 tile (32×64 warp tile)
  serves below K = 8192, and X1 (64×32) serves above it. That partition
  was measured and lives in `Autotune`, so no literal in the source
  holds it.
- **Reuse is a kernel property.** A GEMM that reads the same weight
  tile for every M-block is at the ceiling before its inner loop is.
  A prefill gap that looked like a kernel's rate was weight reuse
  across the batch (recorded as 6.4.2 in the codebook-quants plan).
- **Attention costs what the context costs.** An 8-token prompt made
  attention look like 3 ms. At 512 tokens of context it is 97 ms of a
  125 ms token. Bench at the context you ship.
- **The tile gates on the head dimension.** The flash decode / prefill
  tile pair requires `hd == 128`. A 96-wide head silently takes the
  scalar pair. That is a routing row (§25.6), and the kernel itself has
  no bug.

### 25.3.1 Example — a grid that cannot fill the device

These are the first sixteen lines of the per-expert coop launch for
IQ4_NL. The lesson is the grid, and the kernel body is incidental.

`cajeta-llm/src/main/cajeta/dev/cajeta/llm/io/QuantKernel.cajeta:4971-4986`

<!-- snippet: skip -->
```cajeta
public static void iq4nlF16CoopAutoLaunchNoSync(KernelBuffer<float32> y,
        KernelBuffer<int32> packed, KernelBuffer<float16> xh,
        int64 rows, int64 outDim, int64 cols) {
    int64 wgL = (outDim / 128L) * (rows / 128L);
    KernelStream s = QuantKernel.stream();
    // 6.4.3: a ragged MoE expert batch takes the halved tile rather
    // than paying for 128 rows it does not have.
    if (QuantKernel.coopN64 && rows % 128L != 0L && rows % 64L == 0L) {
        iq4nlF16CoopN64Kernel.launch(s,
            grid: [(uint32) ((outDim / 128L) * (rows / 64L))],
            block: [256])
            (y, packed, xh, (uint32) rows, (uint32) outDim,
             (uint32) (outDim / 128L), cols / 32L);
        return;
    }
    if (cols > 8192L) {
```

For one expert's down projection, with `outDim` 2048 and ~34 routed
tokens padded to 64, `grid: [(outDim / 128L) * (rows / 64L)]` is
sixteen workgroups of 256 threads. The kernel has 89 VGPRs, no spill
and three resident groups a CU in its manifest. It moved 1.62 MB in
182 µs, which is 8.9 GB/s, because sixteen workgroups leave most of
the device idle and 3810 such launches ran in series. The
`rows % 128L != 0L` test chose the halved tile correctly. The tile is
right and the launch shape is wrong. The fix is the id-GEMM shape of
§25.2.2 applied to a GEMM, one launch over an expert map.

## 25.4 Bind: one layout, and the copy that reads the lines

Weights are converted at upload, once. The rules are the decode rules
applied to a copy.

- **One resident layout for every format.** A row is its scale prefix
  (padded to a dword) followed by its dword-clean payloads. The scale
  sits at one end of the file block by construction, so the payload is
  a single contiguous run. Every kernel reads that layout, and nothing
  repacks at first touch. Retiring the runtime repack moved 177 ms out
  of a mixture model's first prefill.
- **One work item per payload dword.** A 64-lane wave copying an
  18-byte block a byte at a time left 46 lanes idle, which is 28%
  occupancy. One item per dword dispatches 16× fewer threads and cut
  load on that file by 10.6%, while a 210-byte block that already
  filled the wave stayed flat. That flat block was the control that
  proved the mapping was the cause.
- **A separate pass over scattered bytes is read-amplification bound.**
  Extracting two scale bytes per block pulls one cache line per block,
  which is 49× amplification. The kernel ran at ~221 GB/s of lines,
  the ceiling, for 1% useful bytes. No lane mapping improves it. Fold
  the extraction into the pass that already reads those lines.
- **Budget device memory against the driver's pool, live.** On a UMA
  part the GTT limit is reached before `MemAvailable`. A device request
  one byte over 2 MB costs two 2 MB blocks. Read
  `Device.freeMemoryBytes()` and the allocation trace. RSS is the wrong
  figure.

### 25.4.1 Example — the split, one item per dword

This is the payload half of the resident split, with the launcher that
gates it.

`cajeta-llm/src/main/cajeta/dev/cajeta/llm/io/QuantKernel.cajeta:6353-6386`

```cajeta
/**
 * The DWORD form of {@link #splitKernel}: one work item per payload
 * dword rather than one wave per block.
 *
 * The scale sits at one END of the block by construction, so a
 * block's payload is a single contiguous run in the source, and its
 * destination is dword-aligned because the row prefix is padded to
 * one. The byte form gave every block a 64-lane wave and walked it
 * a byte at a time: an 18-byte IQ4_NL block left 46 lanes idle and
 * issued 18 byte-writes where this issues 4 dword-writes, coalesced
 * across the wave.
 */
@Kernel
public static void splitPayloadKernel(KernelBuffer<int32> outW,
        KernelBuffer<int8> src, uint32 total, int64 blockBase,
        uint32 blockBytes, uint32 payloadWords, uint32 srcPayloadOff,
        int64 bpr, int64 prefixWords, int64 rowWords) {
    uint32 t = KernelThread.globalIdX();
    if (t < total) {
        int64 b = (int64) (t / payloadWords);
        int64 k = (int64) (t % payloadWords);
        int64 gb = blockBase + b;
        int64 row = gb / bpr;
        int64 j = gb - row * bpr;
        int64 so = b * (int64) blockBytes + (int64) srcPayloadOff
            + k * 4L;
        int32 w = ((int32) src[so] & 255)
            | (((int32) src[so + 1L] & 255) << 8)
            | (((int32) src[so + 2L] & 255) << 16)
            | (((int32) src[so + 3L] & 255) << 24);
        outW[row * rowWords + prefixWords
            + j * (int64) payloadWords + k] = w;
    }
}
```

- There is one work item per payload dword, with `t / payloadWords`
  the block and `t % payloadWords` the word within it. The byte form
  gave each block a 64-lane wave, and on an 18-byte block that wave
  left 46 lanes idle. This form dispatches 16× fewer threads and cut
  load 10.6%.
- `outW` is `KernelBuffer<int32>`, the byte buffer's word view. The
  store is a dword because the row prefix is padded to one and every
  payload is dword-clean by construction.
- The source read is four byte loads assembled with shifts, because
  the file block is unaligned while the resident row is aligned.

`cajeta-llm/src/main/cajeta/dev/cajeta/llm/io/QuantKernel.cajeta:6491-6539`

<!-- snippet: skip -->
```cajeta
public static void splitLaunch(KernelBuffer<int8> out,
        KernelBuffer<int8> src, int64 nBlocks, int64 blockBase,
        int32 ty, int64 bpr) {
    KernelStream s = QuantKernel.stream();
    int64 prefix = Quant.rowPrefixBytes(ty, bpr);
    int64 rowBytes = Quant.rowResidentBytes(ty, bpr);
    int64 pay = (int64) Quant.payloadBytes(ty);
    int64 scaleB = (int64) Quant.scaleBytes(ty);
    int64 scaleOff = (int64) Quant.scaleOffset(ty);
    if (pay % 4L == 0L && prefix % 4L == 0L && rowBytes % 4L == 0L) {
        KernelBuffer<int32> outW #= out.wordView();
        int64 pw = pay / 4L;
        int64 total = nBlocks * pw;
        int64 srcPayOff = 0L;
        if (scaleOff == 0L) { srcPayOff = scaleB; }
        splitPayloadKernel.launch(s,
            grid: [(uint32) ((total + 255L) / 256L)], block: [256])
            (outW, src, (uint32) total, blockBase,
             (uint32) Quant.blockBytes(ty), (uint32) pw,
             (uint32) srcPayOff, bpr, prefix / 4L, rowBytes / 4L);
        if (scaleB == 2L && blockBase % bpr == 0L
                && nBlocks % bpr == 0L) {
            int64 pfw = prefix / 4L;
            int64 st = (nBlocks / bpr) * pfw;
            QuantKernel.scaleWordLaunches =
                QuantKernel.scaleWordLaunches + 1L;
            splitScaleWordKernel.launch(s,
                grid: [(uint32) ((st + 255L) / 256L)], block: [256])
                (outW, src, (uint32) st, blockBase / bpr,
                 (uint32) Quant.blockBytes(ty), (uint32) scaleOff,
                 bpr, pfw, rowBytes / 4L);
        } else {
            splitScaleKernel.launch(s,
                grid: [(uint32) ((nBlocks + 255L) / 256L)], block: [256])
                (out, src, (uint32) nBlocks, blockBase,
                 (uint32) Quant.blockBytes(ty), (uint32) scaleB,
                 (uint32) scaleOff, bpr, rowBytes);
        }
        s.sync();
        return;
    }
    splitKernel.launch(s, grid: [(uint32) nBlocks], block: [64])
        (out, src, (uint32) nBlocks, blockBase,
         (uint32) Quant.blockBytes(ty), (uint32) Quant.payloadBytes(ty),
         (uint32) Quant.scaleBytes(ty), (uint32) Quant.scaleOffset(ty),
         bpr, prefix, Quant.rowResidentBytes(ty, bpr));
    s.sync();
    return;
}
```

- The dword form is taken only when `pay % 4 == 0 && prefix % 4 == 0
  && rowBytes % 4 == 0`, and the byte kernel stays for anything else.
  A route with a shape constraint keeps its fallback and names it.
- The scale half takes its own dword kernel only when the chunk starts
  and ends on a row (`blockBase % bpr == 0 && nBlocks % bpr == 0`),
  because a prefix dword spans two blocks of the same row.
  `scaleWordLaunches` counts it, so a test can assert the branch fired
  (§25.7.2). That scale kernel is read-amplification bound at the
  ceiling, with 49 lines pulled per 2 useful bytes, and no mapping
  fixes that. Folding it into the payload pass is the open item.
- The `s.sync()` at the end is allowed because bind-time work may pay
  one round trip per chunk. Decode may not (§25.5).

## 25.5 Execution: launches, syncs, and what the compiler will not tell you

- **A sync per launch is a round trip.** Chain launches on one stream
  (the LLM library's `*LaunchNoSync` launchers are this convention) and
  wait once at the read side. A fused tail
  (down-projection + combine + the next layer's norm and pack in one
  launch) removes the gaps between them as well as the launches.
- **Keep the launch a top-level statement.** A kernel launched inside a
  lambda faults, because captured buffers are unreachable to launch
  codegen.
- **No `?:` in a kernel body.** It lowers to wrong device code. Use the
  `if` form.
- **Never reuse a name in a kernel body.** A differently-typed shadow
  in a `@Kernel` ships silent wrong device code.
- **Index vector lanes with constants.** A runtime lane index allocas
  per extract and never restores in a loop. Constant lanes unroll.
- **`@FastMath` folds `x - (f32)(f16) x` to zero.** A device-computed
  f16 residual under `@FastMath` is dead. Take it from LDS after a
  barrier, or leave `@FastMath` off that kernel.
- **A GPU kernel's `a * b + c` fuses.** On cuda, hip and vulkan the
  multiply and the add become one multiply-add that rounds once, as nvcc
  and hipcc do, so a float32 result can differ from the cpu backend's in
  the last bit. That fusion is half the arithmetic of a GEMM inner loop.
  Put `@Unfused` on a kernel that must match the cpu bit for bit. On a
  class it covers every kernel and `@Device` helper the class declares, and
  a helper follows its own class rather than its caller's. On vulkan the
  driver compiles the SPIR-V and fuses on its own, so an `@Unfused`
  kernel's multiplies, adds and subtracts carry `NoContraction`, which
  keeps its results the same from one driver version to the next.
- **Initialize accumulators by writing to them.** A `0 *` on an
  uninitialized NaN churns and looks like allocator corruption.
- **`int64 *` traps on overflow.** Multiplicative hashing in a kernel
  is impossible. Use the library's hash.
- **Trust the manifest over the wall clock.** `spillBytes`, `vgpr` and
  `residentGroupsPerCu` are read from the code object. A kernel that
  spills can A/B flat against one that does not.
- **A launch is a driver call before it is a kernel.** A launch costs
  6 to 13 microseconds on an RTX 4090 under WSL2, whatever the kernel
  does, and a decode token is hundreds of them.
  `KernelStream.setDeferred(true)` queues a stream's launches and
  replays a sequence it has seen three times as one recorded
  submission, which is a CUDA graph and a no-op on the other backends.
  It submits at the next sync, transfer, event or release. Results are
  unchanged, and the token's submit cost goes from milliseconds to a
  fraction of one. The same floor sits under a timing loop. A bracket
  around back-to-back launches of a kernel faster than the submit reads
  the submit rate instead of the kernel. Defer the timed stream (the
  LLM parity harness's `--deferred`).
- **Byte vectors are words on NVPTX when the offset is provable.**
  `vload<32>` on a `KernelBuffer<int8>` is a byte-by-byte load unless
  the index is a multiple of four, and the compiler proves that from
  the index's own arithmetic (a product of 144, a shift by five, a
  loop carried in steps of 32) without a depth limit. Where it can, the
  load becomes word loads, or 16-byte vector loads where the offset
  proves a multiple of sixteen, and `dotAccum` becomes `dp4a`. The hot
  Q4_K mat-vec went from 260 byte loads and 258 multiplies to 16 vector
  loads, 8 word loads and 80 `dp4a`. The proof is about the offset, so
  the launch checks the base. A buffer parameter read in words or
  vectors whose base is short of the widest access proved on it is
  refused by name (`XpuLaunchException`, "not aligned"), and a slice
  handed to such a kernel must start at that multiple (four bytes for
  words, sixteen for vectors). An index the compiler cannot prove stays
  a byte load and works at any alignment.

## 25.6 Routing: declare it, then let the test find the gaps

Which kernel serves which format in which regime is one table with one
audit, described in [Kernel Routing](../specification/xpu/CajetaXPU-Routing.md).
The failure it prevents was measured four times in one day. Each time,
a predicate named two formats where it meant "on an integer route", and
each cost a whole route. One of them had a bare `else` that would have
fed one format's bytes through another's decoder.

Three rules carry it. The rest of this section is what each looks like
in code you can read today.

- **One row is one kernel variant.** A family with arms is the wrong
  unit. Q4_K's wave variant and its packed variant are two rows, and
  `priority` orders them. A family row keeps its arms, an arm-set keeps
  its bare `else`, and that `else` is the defect.
- **A static constraint and a runtime one go in different halves.**
  `shapeRefusal(query)` is pure and the audit walks it with nothing
  bound. `readyRefusal(call)` reads the receiver and no audit can check
  it. The types enforce the split, because a query carries no receiver
  to reach through, so a static gate cannot read a slab even by accident.
- **A half answers with the gate.** Both return the row's own name for
  what refused, or null to admit, and neither returns a bare `false`.
  A string literal is a static instance, so naming costs nothing, and
  there is one statement of each gate instead of a predicate plus a
  list of reasons beside it.

A row's `needs` is a `Capability`, and a backend name has no place
there. Every row owes a test that it fires and a test that it does not
(§25.7.2).

### 25.6.1 Example — a predicate and the dispatcher it guards

These are `Linear.packedWaveReady` and `matvecPackedKeep` as they are
now. Until 2026-09-17 the predicate ended `return (this.q8 && this.wave) ||
this.wave6;` and the dispatcher was `if (q8 && wave) { q4k } else {
q6k }`. Widening the predicate alone would have sent codebook bytes
through the Q6_K decoder, giving wrong logits and no crash. A route's
admission and its arms must therefore change together, and the audit
checks that an admitted format has an arm.

`cajeta-llm/src/main/cajeta/dev/cajeta/llm/model/Linear.cajeta:3118-3126`

<!-- snippet: skip -->
```cajeta
boolean packedWaveReady() {
    if (this.packedTy < 0 || !QuantKernel.routingEnabled()) {
        return false;
    }
    this.ensureDevice();
    if (this.hasEpilogue() || !this.packedAct) { return false; }
    return (this.q8 && this.wave) || this.wave6 || this.waveIq
        || this.wave4nl;
}
```

`cajeta-llm/src/main/cajeta/dev/cajeta/llm/model/Linear.cajeta:3135-3156`

<!-- snippet: skip -->
```cajeta
boolean matvecPackedKeep(KernelBuffer<int8> xp) {
    if (!this.packedWaveReady()) { return false; }
    if (this.q8 && this.wave) {
        QuantKernel.q4kQ8WaveMatVecLaunchNoSync(this.yDev, this.payloadDev,
            xp, (int64) this.outDim, (int64) this.inDim, 0L);
    } else if (this.wave6) {
        QuantKernel.q6kQ8WaveMatVecLaunchNoSync(this.yDev, this.payloadDev,
            xp, (int64) this.outDim, (int64) this.inDim, 0L);
    } else if (this.waveIq) {
        QuantKernel.iqQ8WaveMatVecLaunchNoSync(this.packedTy, this.yDev,
            this.payloadDev, xp, (int64) this.outDim,
            (int64) this.inDim, 0L);
    } else if (this.wave4nl) {
        QuantKernel.iq4nlQ8WaveMatVecLaunchNoSync(this.yDev,
            this.payloadDev, xp, (int64) this.outDim,
            (int64) this.inDim, 0L);
    } else {
        return false;
    }
    Linear.nLaunches = Linear.nLaunches + 1L;
    return true;
}
```

- `this.waveIq || this.wave4nl`. The predicate now asks "on an integer
  wave route", which is what it always meant. Each of those booleans is
  one row, so the predicate and its matching arm become a `format()`
  and a `dispatch()` that has nothing left to choose.
- Every branch is explicit and the last is `return false`. A bare
  `else` is a dispatcher with an arm for a format it was never asked
  to serve. One row per variant is how that `else` stops existing. There
  is no arm to omit and nothing to fall through to.
- `Linear.nLaunches + 1`. The launch count is instrumented at the
  dispatch, so a census can be checked against it.

### 25.6.2 Example — which half a constraint belongs in

This is `ExpertBank.idReady` as it is now. Its four lines answer two
different questions at once, which formats this row is for and whether
this bank's widen actually happened. Widening it for a new format also
claims that format's slab is ready. That conflation is the defect
itself, and it is why one predicate cannot be both halves.

`cajeta-llm/src/main/cajeta/dev/cajeta/llm/model/ExpertBank.cajeta:929-936`

<!-- snippet: skip -->

```cajeta
public boolean idReady() {
    if (this.packedTy == 12 || this.packedTy == 14) { return true; }
    if (ExpertBank.codebookId(this.packedTy)) { return true; }
    return ExpertBank.widenSlabOn && !this.widenRefused
        && (this.packedTy == Quant.GG_Q8_0
            || this.packedTy == Quant.GG_Q5_0
            || this.packedTy == Quant.GG_Q4_0);
}
```

- `packedTy == 12 || packedTy == 14`, and `codebookId`'s twin list, are
  the row's `format()`. They are the key the table resolves on, and no
  constraint at all. A list of them in a predicate is the duplicated
  knowledge the table removes.
- `this.widenRefused` is written by a bind that failed. It is the
  receiver's state, so it belongs in `readyRefusal`.
- `ExpertBank.widenSlabOn` is a mutable static, an A/B arm someone can
  flip at run time. It goes in `readyRefusal` too. The test for the
  static half is whether the audit's answer could change depending on
  when it ran, and compile-time knowledge of the value is beside the
  point. A global switch fails that test. A query field passes it.

`MoeFfn.zeroSyncReady` (`MoeFfn.cajeta:1248-1288`) is the same reading
with every case present. It has nine gates with nine sentences in the
`moe-row-route` record. Three are per-bank format tests, so they become
the `format()` of three rows. Four are shape tests, namely `gating != 1`,
`hidden % 256`, `widthN % 32` and the shared expert's width, and they go in
`shapeRefusal`, where the audit can walk them with nothing bound. Two
read a slab that did or did not bind, and go in `readyRefusal`. Each
keeps its own sentence, and that is the whole reason a half answers
with the gate. Collapse them and you have reproduced the thing the
table was built to remove.

### 25.6.3 Example — the row those predicates become

This is the shape of one row. The registrant declares its static facts
once, on its own `RouteQuery` subclass, and both halves read them. The
receiver and the operands ride on `RouteCall`. The llm rows land with
codebook-quants 9.2.9.

```cajeta
import cajeta.lang.String;
import cajeta.xpu.Capability;
import cajeta.xpu.Regime;
import cajeta.xpu.Route;
import cajeta.xpu.RouteCall;
import cajeta.xpu.RouteQuery;

public final class WeightQuery extends RouteQuery {
    public int32 inDim;
    public int32 outDim;
    public WeightQuery(Regime g, int32 ty, int32 inDim, int32 outDim) {
        this.regime = g;
        this.ty = ty;
        this.inDim = inDim;
        this.outDim = outDim;
    }
}

public final class WeightCall extends RouteCall {
    public boolean slabBound;
    public boolean widened;
    public WeightCall(WeightQuery q, boolean slabBound, boolean widened) {
        this.query #= q;
        this.slabBound = slabBound;
        this.widened = widened;
    }
}

public final class IntWaveRow implements Route {
    String nm;
    int32 fmt;
    Capability[] caps;

    public IntWaveRow(String nm, int32 fmt, Capability[] caps) {
        this.nm #= nm;
        this.fmt = fmt;
        this.caps #= caps;
    }

    public String name() { return this.nm; }
    public Regime regime() { return Regime.DecodeRow; }
    public int32 format() { return this.fmt; }
    public int32 priority() { return 20; }
    public Capability[] needs() { return this.caps; }

    public String shapeRefusal(RouteQuery q) {
        if (q instanceof WeightQuery w) {
            if (w.inDim % 256 != 0) { return "in width not 256-aligned"; }
            if (w.outDim % 32 != 0) { return "out width not 32-aligned"; }
            return null;
        }
        return "not a weight query";
    }

    public String readyRefusal(RouteCall c) {
        if (c instanceof WeightCall w) {
            if (!w.slabBound) { return "slab is not bound"; }
            if (!w.widened) { return "slab is not widened"; }
            return null;
        }
        return "not a weight call";
    }

    public void dispatch(RouteCall c) {
        return;
    }
}
```

- `format()` is one format. A second variant for the same format is a
  second row with a different `priority()`, and the audit reports the pair
  as shadowed, so the choice is never implicit.
- `shapeRefusal` names which width refused. A row with one gate could
  have returned a boolean. A row with four could not, and every real
  one has four.
- `readyRefusal` reads `WeightCall`. It could not read it from
  `shapeRefusal`, because that parameter is a `RouteQuery` and has no
  receiver on it.
- `dispatch` is where the launch goes, and it is the only arm. It holds
  one `k.launch(...)`, with no `if` and nothing to fall through. Compare
  `matvecPackedKeep` above, which is five arms and a bare `else`.
- `needs()` returns a stored list, so the selector asking it costs no
  allocation. `null` means the row needs nothing.

Registration happens once, at start-up. Resolution happens once, at
bind. The weight stores the row it got and the launch is one virtual
call. This is the same trade the sixteen booleans on `Linear` make today,
with the knowledge in one place instead of sixteen.

<!-- snippet: skip -->

```cajeta
table.register(heap IntWaveRow("q4k-int-wave", Quant.GG_Q4_K, null));

WeightCall call = heap WeightCall(this.query, this.slabBound,
    this.widened);
this.row = table.pick(call);
if (this.row == null) {
    RouteRefusal why #= table.whyNotPicked(call);
    Diag.emit("weight-route", 0 - 1, why.text(), 0L, 0L, 0L, 0L, 0L, 0L);
}
```

- `pick` returns the row or nothing, and allocates nothing either way.
  The refusal is built by `whyNotPicked`, on the branch that is already
  about to print, so a route record costs nothing on the path that took
  the row.
- `why.text()` names the row and the gate in one line. The failure this
  replaces is a census showing the old kernels and no way to tell which
  of a dozen predicates said no.
- Nothing here tests a format. If you find yourself writing
  `ty == GG_IQ3_XXS || ty == GG_IQ4_NL` outside a row's `format()`, that
  is the list the table exists to delete.

### 25.6.4 Example — the audit, and what it will not check

`audit` walks the declared half over the registrant's own queries,
meaning format, regime and shape. Nothing is bound and no device is
asked, so it can run in the same commit as the route it checks and on a
machine with none of the hardware.

<!-- snippet: skip -->

```cajeta
RouteQuery[] qs = heap RouteQuery[3];
qs[0] = heap WeightQuery(Regime.DecodeRow, Quant.GG_Q4_K, 2048, 4096);
qs[1] = heap WeightQuery(Regime.DecodeRow, Quant.GG_IQ3_XXS, 1408, 4096);
qs[2] = heap WeightQuery(Regime.DecodeRow, Quant.GG_IQ4_NL, 2048, 4096);
RouteAudit a #= table.audit(qs);
Assert.equals(a.unservedCount(), 0);
Assert.equals(a.neverFiringCount(), 0);
```

- `unservedCount()` is the check that a new format has a row. Run it
  over the package's whole format set and it names every row that lacks
  the format, the day the format lands.
- `neverFiringCount()` is the other direction. A row that serves
  nothing in the set has a format that left it, or a gate that refuses
  everything. A predicate that silently disabled a whole check once read
  as a clean run for an hour.
- `a.shadowed(qi)` says two rows admit one query. Priority still
  decides, and the choice is visible.
- `table.auditRow(row, qs)` is the per-row fire / no-fire count. Hand
  it the row's own format at shapes that should and should not take it,
  and assert both halves. §25.7.2 is that pair written against a real
  kernel.

- `a.needsCount(ri)` / `a.needAt(ri, k)` list what a row declares it
  needs. The audit reports that and does not rule on it, because a
  capability is a fact about the box, and a row the local machine cannot
  run still serves its format. `needs` is `pick`'s question, on the live
  device.

The audit will never ask `readyRefusal`, and it will never ask the
device. A slab that did not bind and a capability this box lacks are
both invisible to it. Those refusals are `whyNotPicked`'s, at bind, in
the route record. This is the same question the two halves answer. If
the answer could change with where or when the walk ran, it is not the
audit's to give.

## 25.7 Measuring: the order that does not lie

1. **Bit gate first.** A kernel that is faster and computes something
   different is no fix. Compare against the host or the kernel it
   replaces. Where the arithmetic is the same, use `==` and no
   tolerance.
2. **Validate the instrument.** Compare only bytes the layout defines.
   A fixture whose f16 scales are rotated bytes reads as NaN, and NaN
   compares unequal to itself and passes a bare non-zero check.
3. **Read the manifest before editing.** Spill is invisible to timing.
4. **Presence before rate.** The profiler's kernel table says whether
   the new kernel ran at all. A route that refused shows the old
   kernels at the old counts, and no A/B is worth taking until it does.
5. **A/B on the same box, arms alternating, gated on idle.** Run ABBA,
   three reps a pass. A fixed arm order let a decaying load read as a
   speedup. Load time is the box's witness, and a shift there says the
   box moved while the code stayed the same.
6. **A flat A/B under the noise floor says nothing about change.** A
   45 ms kernel inside a 2.2 s load is 2% against ±3% spread. The
   kernel table resolves what the wall clock cannot.
7. **Controls must vary the mechanism.** A control that could not have
   refuted the explanation is decoration. The 210-byte block that
   already filled the wave was the control for the lane-mapping claim.
8. **Window the profiler on kernel populations.** The device and host
   tiers have different origins, so a host-frame span is the wrong
   window. The load frame's span read as a device offset swept every
   prefill GEMM into "load". The window is right when its wall matches
   the harness's phase timer.
9. **Name the engine.** Write `llama.cpp (Vulkan)` and never the bare
   `vulkan`, because cajeta has its own Vulkan backend and the bare
   name misreads.
10. **The first model in a loop runs cold.** Re-measure a surprise on
    its own.

### 25.7.1 Example — the bit gate for a grouped kernel

This is the test that admitted §25.2.2's kernel. It builds a slab of
six experts from a real fixture, gives each expert a different block
rotation so a kernel that ignored `sel` cannot agree by accident,
packs one activation, and compares the grouped launch against the
per-expert wave launches it replaces with `==` and no tolerance.

`cajeta-llm/src/test/cajeta/dev/cajeta/llm/selftest/MoeCodebookIdMatVecTest.cajeta:84-167`

<!-- snippet: skip -->
```cajeta
static void check(int32 ty, String fixture) {
    String be #= Device.activeBackend();
    if (be.equals("cpu") || be.equals("none")) { return; }
    if (!Linear.residentEnabled()) { return; }
    int64 E = 6L;
    int64 rows = 64L;
    int64 cols = 2048L;
    int32 used = 3;
    KernelBuffer<int8> slab #= MoeCodebookIdMatVecTest.slabOf(ty,
        fixture, E, rows, cols);
    float32[] xv #= heap float32[cols];
    int64 j = 0;
    while (j < cols) {
        xv[j] = (float32) ((j % 25L) - 12L) / 64.0f;
        j = j + 1;
    }
    KernelBuffer<float32> xf #= heap KernelBuffer<float32>((uint64) cols);
    xf.upload(xv, cols);
    KernelBuffer<int8> xp #= heap KernelBuffer<int8>(
        (uint64) ((cols / 256L) * 320L));
    QuantKernel.q8kPackLaunchNoSync(xp, xf, cols);

    int32[] ids #= heap int32[used];
    ids[0] = 4;
    ids[1] = 0;
    ids[2] = 3;
    KernelBuffer<int32> sel #= heap KernelBuffer<int32>((uint64) used);
    sel.upload(ids, (int64) used);
    int64 n = (int64) used * rows;
    KernelBuffer<float32> yId #= heap KernelBuffer<float32>((uint64) n);
    KernelBuffer<float32> yWv #= heap KernelBuffer<float32>((uint64) n);

    boolean ok = QuantKernel.idMatVecLaunchNoSync(ty, yId, slab, xp,
        sel, used, rows, cols, 0L);
    if (!ok) {
        Assert.fail("ty=" + ty + ": no id mat-vec kernel");
    }
    int64 resRow = Quant.rowResidentBytes(ty,
        cols / (int64) Quant.blockElems(ty));
    int32 k = 0;
    while (k < used) {
        KernelBuffer<int8> ex #= slab.slice(
            (uint64) ((int64) ids[k] * rows * resRow),
            (uint64) (rows * resRow));
        if (ty == Quant.GG_IQ4_NL) {
            QuantKernel.iq4nlQ8WaveMatVecLaunchNoSync(yWv, ex, xp,
                rows, cols, (int64) k * rows);
        } else {
            QuantKernel.iqQ8WaveMatVecLaunchNoSync(ty, yWv, ex, xp,
                rows, cols, (int64) k * rows);
        }
        k = k + 1;
    }
    KernelStream s = QuantKernel.stream();
    s.sync();
    float32[] a #= heap float32[n];
    float32[] b #= heap float32[n];
    yId.download(a, n);
    yWv.download(b, n);
    int64 diff = 0L;
    int64 nan = 0L;
    boolean nz = false;
    int64 i = 0;
    while (i < n) {
        if (a[i] != b[i]) {
            if (diff < 4L) {
                System.stdout.println("   ty=" + ty + " row " + i
                    + ": id " + a[i] + " wave " + b[i]);
            }
            diff = diff + 1L;
        }
        if (a[i] != 0.0f && a[i] == a[i]) { nz = true; }
        if (a[i] != a[i]) { nan = nan + 1L; }
        i = i + 1;
    }
    Assert.equals(0L, diff);
    // A NaN output compares unequal to itself, so it would read as a
    // kernel disagreement AND satisfy a bare non-zero check.
    Assert.equals(0L, nan);
    Assert.isTrue(nz);
    System.stdout.println("   ty=" + ty + " id == wave over " + n
        + " rows");
    return;
}
```

- `a[i] != a[i]` counts NaN, and the non-zero check demands
  `a[i] == a[i]` as well. The first version of this fixture rotated
  resident bytes, slid the f16 scale field onto payload bytes, and
  produced NaN on both arms. NaN compares unequal to itself and would
  have satisfied a bare "not all zero." Validate the instrument.
- `QuantKernel.stream().sync()` once, after every launch on both arms.

### 25.7.2 Example — a test that the route fires, and one that it does not

This pair is for the split's dword scale kernel (§25.4.1). The existing
byte-exact tests would have gone green without executing a line of the
new kernel, because their chunks end mid-row and both took the fallback.
So the branch got a counter and a pair of tests against it.

`cajeta-llm/src/test/cajeta/dev/cajeta/llm/selftest/ResidentLayoutTest.cajeta:190-205`

<!-- snippet: skip -->
```cajeta
@Test
public void theScaleSplitTakesTheDwordKernelOnARowAlignedChunk() {
    String be #= Device.activeBackend();
    if (be.equals("cpu") || be.equals("none")) { return; }
    int64 before = QuantKernel.scaleWordLaunchCount();
    ResidentLayoutTest.checkDeviceSplit(Quant.GG_IQ4_NL, "iq4_nl.bin",
        13L, 317L, 0L);
    ResidentLayoutTest.checkDeviceSplit(Quant.GG_Q6_K, "q6_k.bin",
        7L, 53L, 0L);
    int64 fired = QuantKernel.scaleWordLaunchCount() - before;
    if (fired != 2L) {
        Assert.fail("a row-aligned split took the dword scale kernel "
            + fired + " times, wanted 2");
    }
    return;
}
```

The twin, `theScaleSplitKeepsTheBlockKernelOnAChunkThatEndsMidRow`,
splits at `first = 2000` with `bpr = 317` and asserts the counter did
not move. The test was red first, at "0 times, wanted 2", and the
byte-exactness half of the same test passed while it was red. That is
the pair every route row gets.

## 25.8 Shapes as families: the filter and the timed choice

A tile kernel has a shape, and the right shape is a property of the device
and the problem. The author cannot know it in advance. Write the design once
over its shape and let the layer choose the member.

```cajeta
@Instantiate({QkTile<64, 64, 32, 32, 128>, QkTile<128, 128, 32, 64, 128>})
@Requires(TM == TN && TM % WM == 0 && TN % WN == 0 && WM % 16 == 0
    && WN % 16 == 0 && (TM / WM) * (TN / WN) * 16 == TN && KS == 128)
public final class QkTile<uint32 TM, uint32 TN, uint32 WM, uint32 WN, uint32 KS>
        implements Q4TileShape {
    public #String kernel() { return "QkTile_" + TM + "_" + TN + "_" + WM + "_" + WN + "_" + KS + "_q4kQ8"; }
    public int32 threads() { return (int32) (2 * TN); }
    public boolean fits(int64 rows, int64 outDim, int64 cols) { ... }

    @Occupancy(maxThreads = 2 * TN)
    @Kernel @FastMath
    public static void q4kQ8(...) { ... }
}
```

- **`@Instantiate` builds the members and `@Requires` refuses by name** the
  shapes the body cannot serve, at instantiation, with the failing clause.
  A member that would miscompile does not exist.
- **The `@Occupancy` bound travels with the shape** as an expression over
  the template's values. It is `maxThreads = 2 * TN` here, and
  `maxWaves = (TM / WM) * (TN / WN)` on a multi-wave design.
- **Each member registers its own kernel**, named with its arguments, so the
  registry, the manifest and the census see each member as a kernel of its
  own.

At a problem, the family builds a `ShapeFilter` over `DeviceFacts.current()`
and considers each member with `KernelFacts.measured(kernel, dynamicShared)`:

```cajeta
ShapeFilter f #= heap ShapeFilter("q4kTcTile", DeviceFacts.current(), m, n, k);
for each member sh that fits and Device.kernelAvailable(sh.kernel()):
    f.consider(#heap ShapeCandidate(sh.kernel(), sh.tileM(), sh.tileN(), sh.threads(), 256, 8),
               #KernelFacts.measured(sh.kernel(), 0));
if (f.survivorCount() == 0) { throw heap XpuLaunchException(f.refusal()); }
ShapeResult r #= ShapeChoice.choose(tuneDir, f, probe);
```

The filter prunes a spilling member, a member whose threads × registers
exceed the register file, one whose shared bytes exceed the per-block limit,
and one with no resident workgroup, each with its rule kept. It records,
without pruning, whether the grid fills the device (or the split-K that would)
and the padding the shape wastes. A fact the backend does not report prunes
nothing, so every member survives on the CPU backend and the timer decides
there. `ShapeChoice` then takes a lone survivor outright, or recalls the
remembered winner for this exact problem and build, or times the survivors
through your `ShapeProbe` and remembers the result, unless another process
held the device. The probe runs five interleaved rounds and takes the fastest
median, and a lead under three percent is a tie. An override
(`ShapeChoice.setShapeOverride`) wins for a sweep.

Two rules govern the probe. Prewarm at load (`ShapeChoice.prewarm`) at every
shape the program will meet, so the first real launch is the settled choice.
A probe that times the running program in place costs stream
synchronisations for its samples. The LLM library's Id families do this,
bracketing real mixture-of-experts layers with `KernelTimer`. Hold the trial
through the warm-up, and read the program's throughput only after the store
has settled. A 30B-parameter prefill measured before the store settled read
three times its kernel time (2026-10-24).

Every remembered value carries a build id made from the survivors' code
hashes, so a rebuild that changes any candidate measures again and a value
tuned for a kernel that no longer exists is discarded and reported. Tests run
with the store off and pin the answer they assert (`setShapeOverride`, the
libraries' `setPays` pins).

## 25.9 The gates, and what each one would have let through

- **The reference interpreter** decides what the kernel means. Every backend
  is compared to it, and recorded launches replay through it. A kernel's
  meaning is never what one vendor's compiler produced.
- **The build gates** refuse a spilling kernel, a kernel with no device code
  for a declared backend, an unbounded block and a vectorisation that hung,
  each by name. Each has one declared escape, tracked, that goes STALE when
  its cause is gone. `[xpu-kernel-spill]` tells you whether the cause is
  register pressure or a construct legalised through memory, and you can
  believe it.
- **The launch check** refuses the scalar twin of a wave kernel, an
  unsupported declared wave, a block that differs from the pinned one, and a
  misaligned buffer base. A refused launch that fell through would have been
  a slow or wrong kernel that looked like a run.
- **The census** (the libraries' test gates) requires every registered kernel
  to be value-checked by some test or excused by name. A kernel that merely
  ran is not covered. Add a kernel and the census names it until a test
  holds it.
- **Device-memory poisoning** (`CAJETA_XPU_POISON=1`, the suites' default)
  fills fresh buffers with 0xFF so an unwritten read answers NaN at once. An
  order-dependent red is an unwritten read. Without the poison, a readiness
  answer that did not launch would hand the next layer whatever the
  allocator left.
- **The route gate.** A change to which kernel serves a weight passes only
  when the program's greedy walk agrees token for token with the reference,
  and a batched throughput is read beside its tokens. Four quant formats
  once decoded garbage at full speed for a morning because the batched
  route's dispatcher knew two kernels while its admission knew six. A test
  through the route caught it, where the kernel tests had not.


## 25.10 Pieces: a kernel's functions as a template argument

A kernel written once over its functions is a class template whose argument, a
*piece*, gives those functions as static `@Device` methods. The kernel is built
for each piece, with the piece's code inlined.

<!-- snippet: skip -->
```cajeta
public final class Scale {
    public Scale() { return; }
    @Device
    public static float32 apply(float32 v, float32 c) { return v * c; }
}

public final class MapItems<F> {
    @Kernel
    public static void run(KernelBuffer<float32> out, KernelBuffer<float32> x, uint32 n, float32 c, F p) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) { out[i] = p.apply(x[i], c); }
    }
}
```

### 25.10.1 A piece as a kernel argument

A kernel may take its piece as an argument, as `F p` above.

- A final class whose fields are all scalars is passed by value. A `@Device`
  method of such a class may be an instance method and read the fields.
- A class with no fields adds nothing to the kernel. A static method called on
  the argument (`p.apply(...)` on a `Scale`) is the same call as
  `Scale.apply(...)`, so a kernel that takes its piece costs the pieces without
  fields nothing.
- An instance method that reads fields, called on the type instead of on a
  piece argument, is refused and the build names the class and its fields.
- A piece may hold another piece as a field, when the held class is final. The
  held piece's fields go by value inside the holder's, and one with no fields
  adds nothing. A method calls it through the field
  (`this.inner.keep(v, i)`). This is how a wrapper piece carries the piece it
  wraps. An ordinary class that holds a class is still not a kernel argument.

### 25.10.2 A lambda or a piece literal

A pattern that names its piece's functions with a `@Shape` interface (14,
"Shape bounds") takes a lambda or a piece literal where it is created:

<!-- snippet: skip -->
```cajeta
float32 gain = 2.0f;
UnaryPlan<float32> scaled #= Map.of((v) -> v * gain);
SegmentPlan<float32, float32> peak #= Reduce.of<order: Stable>(piece {
    identity() => -3.4e38f;
    combine(a, b) => a > b ? a : b;
    commutative() => 1;
});
```

- A piece literal is a piece class written in place. Each function takes its
  parameter and result types from the shape's function of the same name, so a
  parameter is written without a type. A function the shape gives a body is
  the default for a literal that leaves it out. A function the shape does not
  name is `CAJETA_ERROR_PIECE_SHAPE`.
- A lambda is the shape's one function with no body, and its parameters are
  that function's leading parameters. When the shape leaves several functions
  to the piece, write a literal.
- A scalar local read inside is captured: it is copied when the lambda is
  evaluated and reaches the kernel as an argument, so one kernel serves every
  value. Anything else read from the surroundings (an array, a buffer, a
  field, `this`) is `CAJETA_ERROR_PIECE_CAPTURE` and names what was read.
- Captures need a pattern whose kernel takes its piece (25.10.1): `Map`,
  `Map2`, `Select` and `Reduce` do. Under one that does not, the build refuses
  the kernel and names the captured values.
- The lambda or literal is written at the call. A function-typed variable or
  parameter is a closure the pattern cannot read, and
  `CAJETA_ERROR_PIECE_LITERAL` says so.
- The class made is named for its place: the enclosing class, the method and
  the literal's ordinal among that method's lambdas and literals
  (`Stats_variance_piece1`). `name:` gives it a name instead
  (`Map.of(name: "Square", (v) -> v * v)`). Two literals given one name are
  refused. The kernel's registered name carries that class name, so it does
  not change when unrelated code moves.
- A registered name is at most 218 characters. A longer one is its first 200
  characters and a 16-digit hash of the whole name.
- A piece's functions agree on their types. In a kernel, a value given to a
  piece's function, or returned by one, is not converted: an `identity()` that
  returns int64 beside a `combine(float32, float32)` is refused, naming the
  piece, the function and both types. A literal constant still converts.
- `piece` stays an ordinary name everywhere else.
