# One kernel, any device

The goal is to allow developers to write a kernel in Cajeta once, and have
it run everywhere. The compiler lowers one source to all major GPUs and CPUs
by directly supporting native drivers, Vulkan, and CPU virtualization.
Furthermore, Cajeta features a variety of run-time profiling and
optimization heuristics that can help your code run optimally on untested
architectures.

## The stack

This tab describes the compute stack of the language from the bottom up,
and its sections read in the same order:

| layer | package or library | what it owns |
|---|---|---|
| **XPU** (this page and its neighbours) | `cajeta.xpu` | the kernel model and the device; the manifest, the adaptor, the [scheduler](scheduler.md), the filter, the measured choice and the store ([optimization](optimization.md)); the kernel catalogs of the two libraries built directly on it |
| [**Math**](math/README.md) | `cajeta.math` | `Tensor`, dtypes, linear algebra, FFT, `.npy` |
| [**Nucleo**](nucleo/README.md) | `cajeta.nucleo` | columns and tables, the autograd tape, `Fuse`, `Grad`, `Vmap`, `Jit` |
| [**ML**](ml/README.md) | `dev.cajeta.ml`, `dev.cajeta.xgboost` | estimators, layers, trainers, boosted trees |
| [**LLM**](llm/README.md) | `dev.cajeta.llm` | the decoder-only engine: load, prefill, decode, sampling, serving |

The kernels of the LLM engine and of the boosted trees are `@Kernel` code
against `cajeta.xpu`. Nucleo's tensors and fusion sit on the same layer, and
the LLM engine uses `cajeta.math.Tensor` and `cajeta.xpu` directly without
nucleo. To see every layer at work on one concrete model, from the first
instruction to the last token, read [One model, start to last
token](walkthrough.md).

The technology has three layers, and each answers one question.

| question | answered by | when |
|---|---|---|
| What does the kernel need? | the kernel's declarations and the compiler's measurement of its code | at compile time, into the kernel manifest |
| What does the device offer? | the driver, through the geometry surface | at the first device touch |
| Which configuration satisfies both, and which candidate is fastest here? | the feasibility filter, then a timed choice remembered per device | at bind, at first use of a shape, at load |

The third layer never runs an open search. Where a device can be modelled,
the answer is computed. Where two candidates both fit, they are timed
against each other once and the answer is remembered against the build that
produced it. Where no candidate fits, the result is a refusal that names the
rule.

The pages in this section:

- **This page** describes the model, the three layers, and the gates that
  keep them honest.
- [Language models on the device](kernels-llm.md) covers the 265 kernels of
  `dev.cajeta.llm`. It explains how they serve decode, prefill, batched
  decode, mixture-of-experts and attention, how a kernel is chosen for a
  weight format and a batch shape, what is measured at load and per problem,
  and where the library stands against llama.cpp.
- [Gradient boosting on the device](kernels-xgboost.md) covers the 33
  kernels of `dev.cajeta.xgboost`, how bit-identical results on every device
  constrain them, and the one adaptation they make.
- The engine those kernels serve has its own section,
  [Language models](llm/README.md). It covers loading, the API, the
  scheduler, serving with cabra, and the measured standing.
- The complete catalogs list one row per registered kernel with its source,
  its reference counterpart and its census standing on each backend. They
  are [every cajeta-llm kernel](catalog-llm.md) and
  [every cajeta-xgboost kernel](catalog-xgboost.md).

The formal contract is the specification,
[cajeta.xpu](../specification/xpu/CajetaXPU.md), and the how-to is the guide,
[Writing XPU Kernels](../guide/25-xpu-kernels.md). This page is the map.

## 1. The kernel

A kernel is a static method marked `@Kernel`. Its body is Cajeta restricted
to the device subset, so it has no heap, no exceptions, and calls only
`@Device` helpers. It reads its coordinates through ordinary classes:

```cajeta
@Kernel
public static void saxpy(KernelBuffer<float32> y, KernelBuffer<float32> x,
                         float32 a, uint32 n) {
    uint32 i = KernelThread.globalIdX();
    if (i < n) { y[i] = a * x[i] + y[i]; }
}

saxpy.launch(stream, grid: [blocks], block: [256])(y, x, 3.0f, n);
```

`KernelBuffer<T>` is device memory the host fills and drains. On the cpu
backend a kernel's access past the end of a `KernelBuffer` argument, or of
one of its own shared or local arrays, is not made, and the launch raises
`XpuLaunchException` (see `--bounds` in the
[compiler modes](../specification/buildtool/CompilerModes.md)); the GPU
backends do not check by default, and amdgpu does when it is asked to. `Shared<T>` is
workgroup memory declared inside the kernel, and `Barrier.workgroup()`
synchronises a workgroup. The wave verbs (`Wave.reduceSumF32`,
`Wave.prefixSumI64`, `Wave.ballotSync`, `Wave.shuffleSync`), the workgroup
verbs (`Workgroup.reduce`, `Workgroup.scan`), the integer dot products
(`dotSum`, `dotAccum`) and the cooperative matrix fragments
(`CooperativeMatrix<T, 16, 16, Use>`, `TileOps`) are the vocabulary the
kernels in [llm.md](kernels-llm.md) and [xgboost.md](kernels-xgboost.md) are
written in.

A kernel can state how many elements of a buffer it may touch, with
`@Extent` on the parameter, in the kernel's own integer parameters:

```cajeta
@Kernel
public static void rowSums(@Extent(rows) KernelBuffer<float32> out,
                           @Extent(rows * cols) KernelBuffer<float32> x,
                           uint32 rows, uint32 cols) {
    uint32 r = KernelThread.globalIdX();
    if (r < rows) {
        float32 acc = 0.0f;
        uint32 c = 0;
        while (c < cols) { acc = acc + x[r * cols + c]; c = c + 1; }
        out[r] = acc;
    }
}
```

The extent is made of the kernel's integer parameters, a class template's
integer parameters, whole numbers, `+`, `-`, `*` and parentheses. A launch
works it out once on the host. A buffer that holds fewer elements raises
`XpuLaunchException` naming the kernel, the parameter, the extent and the
buffer's elements, and nothing runs.

Where the compiler shows every index of a buffer under its stated extent,
the buffer is not bounds-checked at all. It reads the kernel's own tests.
These are shown:

- a row-major index whose parts are each tested under their size,
  `x[(p * h + i) * w + j]` inside `if (i < h && j < w)` or loops to `h` and
  `w`. A signed part needs both tests, `i >= 0 && i < (int32) h`;
- the parts of a counter, `t % ow` and `t / ow`, where `t` is tested under
  a product that holds `ow`;
- a strided index `offset + i * stride` for `i` under `count`, against
  `@Extent(offset + (count - 1) * stride + 1)`;
- the same through the smaller of two bounds, a difference that cannot
  wrap, and a value set under the test the access is under.

A kernel whose indexes come from its workgroup's position states its grid
as well, since nothing in its body bounds that position:

```cajeta
@Kernel @Occupancy(maxThreads = 4) @Grid(x = (m / 4) * (n / 4))
public static void tiled(@Extent(m * n) KernelBuffer<int32> c, uint32 m, uint32 n) {
    uint32 t = KernelThread.x();
    uint32 wg = Workgroup.x();
    uint32 ntiles = n / 4;
    uint32 mi = wg / ntiles;
    uint32 nj = wg - mi * ntiles;
    uint32 m0 = mi * 4;
    uint32 n0 = nj * 4;
    uint32 r = 0;
    while (r < 4) { c[(m0 + r) * n + n0 + t] = (int32) (wg + 1); r = r + 1; }
}
```

`@Grid(x = e, y = e, z = e)` is the most workgroups the kernel is launched
over in each dimension it states, in the kernel's own sizes with `+`, `-`,
`*`, `/` and parentheses. A launch with a larger grid raises
`XpuLaunchException` and runs nothing; so does one whose grid cannot be
worked out for its arguments (a division by zero, a value below zero or
past the kernel's own arithmetic). The compiler then takes
`Workgroup.x()` as under the stated `x`, and a thread's number as under
`@Occupancy(maxThreads = N)`. Write the grid the way the kernel works its
tile counts out (`n / 4` in both), so that the two are one value to the
proof.

A kernel generic over a view states its extent through the view, which
knows what it reads:

```cajeta
public final class Strided {
    @Device public static uint32 extent(uint32 n, uint32 p0, uint32 p1) { return p1 + (n - 1) * p0 + 1; }
    ...
}
@Kernel
public static void run(KernelBuffer<E> out, @Extent(V.extent(n, p0, p1)) KernelBuffer<E> x, uint32 n, uint32 p0, uint32 p1) {
```

The call stands for what the method returns, with the arguments put in.
The method is static and `@Device`, takes and returns whole numbers, and
its body is one `return` of names, whole numbers, `+`, `-`, `*` and
parentheses.

An index the compiler cannot show stays checked, against the stated extent
instead of the buffer's length. What stops a proof is usually one of
these: the index is a signed 32-bit value (`int32 xi`; keep it in a
`uint32`), a test is on one value and the index is built from another
(`o + k < oc` over `out[o * w + k * w]`; name `o + k` once and use it in
both), a remainder is by a size nothing shows above zero, or the index
comes from the workgroup's position and the kernel states no grid. Building with
`CAJETA_XPU_CPU_BOUNDS_WHY=<part of the kernel's name>` prints, for each
access not shown, the index, the extent and what was left that nothing
bounds. `CAJETA_XPU_UNSTATED=1` lists every buffer that states no extent
and is checked at each access, and a kernel's manifest carries the same
list.

Three things about this surface make adaptation possible.

The wave width is a query. `Group.width()` is the lane count of the wave the
kernel got. It is 32 on NVIDIA, 32 or 64 on AMD, the subgroup size on
Vulkan, and the host's SIMD width on the CPU backend (16 on AVX-512, 8 on
AVX2). A kernel that indexes lanes as `tid % Group.width()` is correct at
every width. A kernel whose arithmetic needs a particular width declares it
with `@Wave(width = 32)`, and every backend builds it for that width. NVIDIA
builds it natively and refuses any other declared width. AMD pins the
wavefront size as a target feature. The CPU backend runs the work-item loop
at the declared lane count regardless of the host's SIMD width. Vulkan
builds a virtual wave, folding a declared width W onto subgroups of size S
as W/S slots per invocation, or a narrow mode when S exceeds W, and requests
a required subgroup size where the driver offers one. A kernel whose built
width does not match its declaration is refused by name at build, and a
launch on a device that cannot supply the width is refused with that reason.
In neither form does the kernel assume a width of 32 without telling the
hardware.

Every backend is checked against one answer. The kernel reference
interpreter runs a kernel's source on the host, sharing the front end and
none of the lowering, and refuses by name what it cannot define. A backend
that lowers a verb wrongly disagrees with it, and the disagreement is a test
failure.

A launch is a submission, and it is checked. The kernel's manifest supplies
what the launch reads and writes. After every launch the compiler emits a
check, and a refused launch throws with one of seven named reasons: no code
registered, a misaligned buffer, the scalar twin of a wave kernel would have
run, an unsupported declared wave width, a block that differs from the one
the kernel was pinned to, a missed deadline, too many threads or too much
shared memory. On CUDA the runtime can defer a stream's launches with
`KernelStream.setDeferred`. The first sight of a launch sequence runs
direct, and repeats are recorded as a graph and replayed with changed grids
and arguments patched in. This is how a decode step of 1,360 launches is
issued in about a millisecond. Deferral is a no-op on the other backends,
and an armed profiler keeps every launch direct because it attributes each
one at submission. Launch sequences can also be recorded
(`CAJETA_XPU_RECORD`) and replayed through the reference interpreter
(`CAJETA_XPU_CONFORMANCE`), and that is how a backend's conformance corpus
is kept. Integers are bit-exact, floats are within a held list's ulps, and a
held kernel that now agrees is reported as stale.

## 2. What the kernel declares, and what the compiler measures

Adaptation starts from facts about the kernel. Half are declared by its
author and half are measured from its compiled code.

### 2.1 Declarations

| annotation | what it tells the toolchain |
|---|---|
| `@Extent(e)` on a `KernelBuffer` parameter | how many elements of that buffer the kernel may touch, in the kernel's own integer parameters. A launch with a smaller buffer raises `XpuLaunchException` and runs nothing; a buffer whose every index is shown under its extent is not bounds-checked |
| `@Grid(x = e, y = e, z = e)` | the most workgroups the kernel is launched over in each stated dimension, in its own integer parameters with `+ - * /`. A launch with a larger grid raises `XpuLaunchException` and runs nothing, and the bounds proof takes the workgroup's number as under it |
| `@Occupancy(maxThreads = N)` | the kernel's structural launch ceiling, so the backend budgets registers for the true block rather than a worst-case 1024 threads. On the cpu a launch with a larger block raises `XpuLaunchException` and runs nothing |
| `@Occupancy(maxWaves = N)` | the same bound in waves, for a kernel written as N waves whose thread count follows the wave width (256 threads at wave 32, 512 at wave 64) |
| `@Occupancy(maxRegisters = N)`, `minResident = N` | explicit register and residency pins; a spilling kernel's remedy (NVPTX honours all four; AMD has no register pin; Vulkan's workgroup size is a specialisation constant and the annotation is a no-op there) |
| `@Wave(width = N)` | the lane count the body assumes |
| `@FastMath` | IEEE arithmetic relaxed over the body: reassociation, reciprocals and approximate transcendentals as well as fusion |
| `@Unfused` | every multiply and add rounds on its own; without it a GPU kernel's `a * b + c` may fuse into one multiply-add, which rounds once (the cpu never fuses). On a class it covers every kernel and helper the class declares |
| `@Device` | a helper callable from kernels; a `Vector<int8>` through a `@Device` parameter dots as unsigned today, so signed dots stay on locals |
| `@Unlowered(backend, tracked, mayLower, hold, hostWaveBelow)` | a construct this backend cannot lower, declared against the plan item that tracks it; the gate below reads an unneeded declaration as STALE |
| `@Unbounded(tracked)` | a kernel launched with a non-constant block and no declared ceiling, tracked |
| `@Instantiate({T<…>, T<…>})`, `@Requires(expr)` | on a class template: the shapes built ahead of time, and the constraint a shape must satisfy or be refused by name at instantiation |

Class templates are how a kernel design is written once over its shape.
`QkTile<TM, TN, WM, WN, KS>` is one body. `@Instantiate` lists the members
(128×128 at 256 threads, 64×64 at 128), and `@Requires` pins what the body
assumes, which here is that `TM == TN`, that the warp grid's lane count
equals the block, and that the K-run is a half block. An `@Occupancy`
argument may be an expression over the template's values, so the bound
travels with the shape. A member the body cannot serve is refused with its
name and the failing clause.

### 2.2 The manifest

For every (kernel, backend) the compiler emits a manifest beside the device
code, readable at run time as `KernelManifest.of(name)`. It holds the
identity (name, target, a hash of the device code, the compiler), the
footprint measured from the code object (registers a thread, spill bytes,
static shared bytes, threads a group, resident groups a multiprocessor, the
budget that limits occupancy, the feasible blocks), the access modes of
every buffer parameter (read, write, accumulate, streaming), and the native
operations the body lowered to, each with its instruction and its tier. A
field a backend cannot report is left absent. It is never written as zero.
The CPU backend has no register count, so a rule that needs one prunes
nothing there.

Two gates read the manifest at build time and fail the build by name.
`[xpu-kernel-spill]` fires for a kernel with scratch, because a kernel with
scratch is not a tuned kernel, and the message says whether the cause is
register pressure (cut live registers or pin a smaller block) or a construct
legalised through memory with zero spill stores (fix the lowering).
`[xpu-kernel-skipped]` fires for a kernel that produced no device code for a
backend the build declares, with the lowering's reason, unless an
`@Unlowered` declaration tracks it. `CAJETA_XPU_KERNEL_GATE=warn` demotes
both for a sweep.

### 2.3 Tiers

A cooperative-matrix multiply has more than one lowering. Where the silicon
has the shape natively (f16, bf16, int8 operands with f32 or int32
accumulators at 16×16×16 on sm_89 and RDNA3), the fragment is the hardware's
and the multiply is the tensor-core instruction. Elsewhere the tile is a
portable software tile. On AMD it is distributed across the wave's lanes,
and on other backends it is held per work-item. The replicated form of the
stdlib's f32 and f64 tiles spilled kilobytes a work-item, and the
distributed form spills none. The tier is chosen per group of operands as a
whole. A GEMM whose operands straddle tiers demotes entirely and is never
split, and the choice is reported once through an `[mma-tiering]` note. The
manifest records each native operation's tier, which is how a route learns a
kernel is on the slow tier before it launches it.

Some verbs exist because one vendor's fragment layout differs from
another's. `CooperativeMatrix.fromWords` hands over four 32-bit words that
on AMD are a lane's B fragment outright. NVIDIA's int8 fragment is a
different partition of the same 256 bytes, so the compiler stages the words
through shared memory in the layout the hardware's load expects and reloads
them, once per fragment, sized from the kernel's declared block. The kernel
source is one, and the cost is confined to the backend that has no cheaper
form. It is a real cost. The [llm catalog](kernels-llm.md) records a kernel
that paid it at every fragment and was replaced by one that stages whole
tiles instead.

### 2.4 The CPU backend

The CPU backend is a target in its own right. A kernel's body becomes a
per-block work-item loop handed to LLVM's loop vectoriser at the host's SIMD
width, the wave verbs become vector-function variants the vectoriser
substitutes, and workgroup barriers are honoured by fission of the loop into
regions. `Group.width()` reads the host's lanes, or the declared wave for a
`@Wave` kernel, whose loop is versioned to that width. Shared memory is a
per-block array, and blocks fan out across cores. A kernel the vectoriser
cannot carry within its deadline is declined with its name, and the hold
`@Unlowered(backend = "cpu", hold = true)` keeps a known one from being
tried. The CPU backend answers absent for registers and spills, so the
feasibility filter prunes nothing there and every listed shape is a
candidate. What differs is which ones are fast.

## 3. What the device reports

`Device` answers for the backend that will run the kernel, and
`Device.activeBackend()` names it (`cuda`, `hip`, `vulkan`, `cpu`). The
backend is selected at the first device touch in that order of preference
or by `CAJETA_XPU_BACKEND`, and `Device.force(name)` forces it in-process
before that touch. The geometry surface reads the driver and holds no table
of parts:

| fact | surface |
|---|---|
| multiprocessors, schedulers per multiprocessor, SIMDs in all | `multiprocessorCount()`, `simdsPerMultiprocessor()`, `simdCount()` |
| how many blocks fill the device at a given waves-per-block | `dispatchBlocks(wavesPerBlock)`, from a measured waves-per-SIMD target |
| shared memory a block may use, the raised opt-in ceiling, the per-multiprocessor total | `sharedBytesPerBlock()`, `sharedBytesPerBlockOptIn()`, `sharedBytesPerMultiprocessor()` |
| registers and threads a multiprocessor holds, blocks a multiprocessor holds | `registersPerMultiprocessor()`, `threadsPerMultiprocessor()`, `maxBlocksPerMultiprocessor()` |
| wave size, block and grid limits | `waveSize()`, `maxThreadsPerBlock()`, `maxBlockDimX()`, `maxGridDimX()` |
| memory, L2, integrated or discrete | `memoryBytes()`, `freeMemoryBytes()` (live), `vramBytes()`, `l2CacheBytes()`, `integrated()` |
| clocks, bus width, the datasheet bandwidth | `clockKHz()`, `memoryClockKHz()`, `memoryBusWidthBits()`, `peakBandwidthGBps()` |
| what other processes are doing | `foreignLoadPercent()` |
| features | `supports(Capability)`: native ray query, RT-core ray query, a launchable bf16 cooperative matrix, native 64-bit atomics |
| the kernel registry | `kernelAvailable(name)`, `registeredKernel(i)`, `kernelLaunchCount(name)`, `launchFailures()` |

A zero is a fact the backend does not report. The per-block shared limit is
the load-bearing one. An RTX 4090's multiprocessor holds 100 KB but caps a
block at 48 KB unless the launch opts in, while on RDNA the two are equal,
so a 54 KB tile sized against the per-multiprocessor figure assembles on one
and fails on the other. Size tiles against `sharedBytesPerBlock()`.

`Device.kernelAvailable(name)` is the registry question. It asks whether the
active backend holds device code for this kernel, and whether its shared
memory fits this device. A route asks it before considering a candidate,
and a kernel it denies is not a candidate. Nothing falls through to it.
Libraries wrap it with their own defect registry, a list by name of the
kernels known to lower wrongly on one backend, each against the plan item
that tracks it, so that a kernel the compiler produced but the tests
condemned is also not a candidate.

## 4. The reconciliation

### 4.1 At bind: the feasibility filter

Given a family of candidate shapes for one problem, `ShapeFilter` checks
each candidate's `KernelFacts` (registers a thread, spill bytes, shared
bytes, from the manifest plus the launch's dynamic shared request) against
`DeviceFacts.current()`, at the problem's exact `(M, N, K)`:

| rule | prunes when |
|---|---|
| R1 | the kernel spills |
| R2 | threads × registers exceed the register file |
| R3 | shared bytes exceed the per-block limit, opt-in included |
| R4 | no workgroup is resident on a multiprocessor |
| R5 | never: records whether the grid fills the multiprocessors, or the split-K count that would |
| R6 | never: records the padding the shape wastes at this problem |

Every pruned candidate is kept with its rule, its need and the limit it
exceeded. An empty survivor set is a named refusal, an `XpuLaunchException`
that carries the family, the problem and every verdict.

### 4.2 At first use: the measured choice

Among the survivors, `ShapeChoice` picks by measurement. One survivor is
taken outright. Several are timed through the family's probe, every survivor
once per round, five rounds interleaved so that a drifting clock cannot
favour an arm, and the fastest median wins. A lead under three percent is a
tie, and it is recorded as such. The winner is remembered in the `Autotune`
store under `shape.<family>.<M>x<N>x<K>` against a build id made from every
survivor's code hash, so a rebuild that changes any candidate measures
again. A hint written for a kernel that no longer exists is discarded and
reported. A measurement taken while another process held more than a
quarter of the device is used for this run and not stored. A sweep can force
a member for a family (`ShapeChoice.setShapeOverride`), and a test can hold
the trial so that an undecided problem runs its first survivor untimed.

The probe is the family's own. It is a burst of launches at the problem's
shape, or, for the mixture-of-experts GEMM families, the real launches of
the running model, bracketed in place by `KernelTimer`. The timer has tiers.
It uses device events on CUDA and HIP and the synchronous host clock on the
CPU backend. On Vulkan it is unavailable outside the profiler's timestamp
seam, where it answers so and the caller times on the host. On first use it
calibrates the event clock against the host clock, because the CUDA event
clock runs several percent fast on WSL2, and it refuses a scale outside sane
bounds. Timing in place costs stream synchronisations, so a library warms
its probes at load and reads a measurement of the model only after the
store has settled.

### 4.3 At load and once per process: the pays probes

A library's remaining choices are binary and measured once. Does this
device's matrix-core GEMM beat its integer dot-product GEMM at all (on the
CPU backend it does not)? Does a prefetching variant of a mat-vec beat the
plain one? Does serving four sequences from one weight pass beat four
passes? Do fused launches beat separate ones? Each is an A/B of real
launches at the real width, remembered per device and per kernel-code
fingerprint, with a pin for tests. [llm.md §4](kernels-llm.md) lists them.

### 4.4 The store

`Autotune` is one small file per (device, name) under a directory the
application supplies. There is no parser and nothing to corrupt, and a stale
entry is removed by deleting a file. The device key is the backend plus the
geometry that changes what the right answer is, so a store copied between
machines is ignored, and a part that reports no geometry is keyed as unknown
and shares nothing. `rememberFor` and `recallFor` carry a build id, and each
build keeps its own entry, so two binaries sharing a store do not re-time
each other; an entry recorded for other code is dropped and the drop is
reported. A box with no writable store still tunes once per execution. The
test suites run with the store off, so no earlier run's verdict reaches a
test.

## 5. The gates that keep it honest

Adaptation that can silently pick a fast wrong answer is worse than a
constant. Four gates hold the line.

The reference interpreter (§1) decides what a kernel means, and every
backend is compared to it.

The build gates (§2.2) refuse a spilling kernel, a kernel with no device
code for a declared backend, and an unbounded launch. Each is refused by
name, and each has one declared escape that itself goes stale when its cause
is gone.

The kernel census runs after a library's test run on a backend. Every
kernel the backend registered must have been value-checked by some test
against a host or oracle value, or be excused by name against a plan item.
An uncovered kernel fails the run, and so does an excuse that is no longer
needed. Running is not coverage. The committed census tables are the record
of what each backend has proven ([llm.md §6](kernels-llm.md)).

Measurement discipline is the fourth gate. A device-timing bracket near the
launch floor reads up to twelve percent of noise, so a timed choice uses
twenty-launch brackets, a warm round, interleaved rounds and medians, and a
kernel-level gap is believed only after the generated code is diffed. A
route change in an inference library is gated by token-for-token agreement
with the reference implementation, because a route that is fast and wrong
looks like a win in every other instrument.

## 6. What follows from this for a kernel author

- Ask the device what it offers, and do not branch on a backend name. The
  one place a backend name is tested in the LLM library is documented as a
  watchdog workaround.
- Declare what only you know: the structural block, the wave your indexing
  assumes, the shapes your body serves and the constraint that refuses the
  rest.
- Read what the compiler measured before you time anything. A spill or a
  serialised load chain is in the manifest and the generated code.
- Write a design as a template over its shape and let the filter and the
  timer choose the member. Never hand-pick a tile for the part on your desk.
- When a kernel runs far below the memory bus, time the design that reaches
  the bus on the equivalent problem before reading its instruction stream.
- Every probe needs a pin for tests, and every tuned value needs a build id.
