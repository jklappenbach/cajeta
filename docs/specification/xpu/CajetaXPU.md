# cajeta.xpu — one kernel, any device

This document is the contract for the accelerator substrate of the Cajeta
language. It describes how a kernel is declared, how it is compiled for
NVIDIA, AMD, Vulkan and the host CPU from one source, what the compiler
measures about it, what the runtime learns about the device it lands on, and
how the two are reconciled so that the kernel runs at that device's ceiling
without a table of parts and without a vendor branch in the source. The map
for readers is [One kernel, any device](../../xpu/README.md), and the how-to is
[Writing XPU Kernels](../../guide/25-xpu-kernels.md). The catalogs of kernels
built on this substrate are [cajeta-llm](../../xpu/catalog-llm.md) and
[cajeta-xgboost](../../xpu/catalog-xgboost.md).

Every statement here describes what the toolchain does today (2026-10-24),
with the engineering specification that governs it named where one exists.
Design that has not landed is marked as such.

## 1. Definition

`cajeta.xpu` is a package of the standard library and a set of compiler
backends. A **kernel** is a static method marked `@Kernel`, written in the
device subset of the language. The compiler lowers it for every backend the
build declares (`--xpu-backend=nvptx,amdgpu,vulkan,cpu`), bundles the device
code with the program, and emits beside each a **manifest** of what it
measured. At run time one backend is selected at the first device touch, the
kernel's launch resolves to that backend's code, and the host queries the
device through one geometry surface.

Three questions stand between a kernel and a device it has never run on, and
the substrate answers each in its own place (xpu-kernel-adaptor §1):

| question | answered by | home |
|---|---|---|
| what does the kernel need | its declarations, and the compiler's measurement of its code | the manifest, §4 |
| what does the device offer | the driver | `Device`, §5 |
| what configuration satisfies both, and which candidate is fastest here | the feasibility filter and the measured choice | `ShapeFilter`, `ShapeChoice`, `Autotune`, §6 |

The non-goals are as important. The substrate does not sweep. A device that
can be modelled is computed, and timing is reserved for candidates that all
fit. It does not fall back silently. A candidate that does not fit is pruned
with its rule, and a problem no candidate fits is a refusal that names them.
It does not substitute a value for a fact the driver did not report. Absent is
absent, and the rule that needs it does not apply. Furthermore, it does not let a
kernel assume a wave width, a block, or a vendor the hardware was not told
about.

## 2. The kernel

### 2.1 Declarations

```cajeta
@Kernel
public static void saxpy(KernelBuffer<float32> y, KernelBuffer<float32> x,
                         float32 a, uint32 n) {
    uint32 i = KernelThread.globalIdX();
    if (i < n) { y[i] = a * x[i] + y[i]; }
}
```

| attribute | meaning |
|---|---|
| `@Kernel` | a device entry point, registered under its qualified name (a class template's kernel registers once per instantiation, `Tile_128_128_32_64_128_q4kQ8`, and a generic kernel once per element type its launches use, `twiceK_float32`, §3.5) |
| `@Kernel(targets = {...})` | the backends the kernel is built for: `"cpu"`, `"gpu"` (vulkan, amdgpu and nvptx) or backend names; every backend when absent (§3.6) |
| `@Device` | a static helper callable from kernels as well as from the host; lowered as an always-inlined device function per kernel that uses it |
| `@Wave(width = N)` | the lane count the body assumes (§3.2) |
| `@Occupancy(maxThreads, maxWaves, minResident, maxRegisters)` | the structural launch ceiling and the register and residency pins (§3.4) |
| `@FastMath` | IEEE arithmetic relaxed in this body (reassociation, reciprocals, approximate transcendentals, fusion) |
| `@Unfused` | every multiply and add in this body rounds on its own; a GPU kernel otherwise may fuse `a * b + c` into one multiply-add. On a class it covers every kernel and `@Device` helper the class declares |
| `@Float64Pairs` | a device without f64 may run this kernel on f32 (hi, lo) pairs (the `$f2` rung): about 46 to 49 bits, measured worst 2^-46 relative for a multiply, and f32's exponent range, so a value past it reads as inf or 0. Buffers keep IEEE doubles. An f64 op the rung has no form of (`%`, the transcendentals) is named at build and the kernel keeps the refusal. Without the marker such a device refuses the kernel by name |
| `@Unlowered(backend, tracked, mayLower, hold, hostWaveBelow)` | a construct one of the kernel's targets cannot lower, declared against the plan item that tracks it (§3.6) |
| `@Unbounded(tracked)` | a kernel launched with a non-constant block and no declared ceiling, tracked (§3.6) |
| `@Intrinsic`, `@TargetIntrinsic`, `@TargetAsm` | the escape hatches: a body-less declaration, or per-backend arms beside a portable body that the reference interpreter runs |
| `@Instantiate({T<…>, …})`, `@Requires(expr)` | on a class template: the members built ahead of time, and the constraint a member must satisfy or be refused by name (§3.5) |

The body is Cajeta restricted to the device subset. There is no heap
allocation and there are no exceptions. The subset has locals, control flow
including labelled `break` and `continue`, calls to `@Device` helpers, and the
verbs below. A function-typed value in device code is a tag over a closed set
of `@Device` statics and lowers to direct calls. An out-of-range dispatch is a
defined no-op. A
`CooperativeMatrix` fragment may be passed to a helper at its exact declared
shape and at no other.

### 2.2 Parameters and memory

| kind | marshals as |
|---|---|
| `KernelBuffer<T>` | a device handle; the buffer is **borrowed by the launch until the stream's next `sync()`**, and freeing it earlier is error XPU-K02 |
| primitives | by value |
| a plain class of primitive fields | by value, read-only, field by field |
| `Texture1D/2D/3D`, `Texture2DArray`, `TextureCube`, `Sampler`, `Image2D` | the backend's sampled or writable image, emulated where the backend lacks a kind (cube and mipmapped textures on AMD over layered arrays) |

`KernelBuffer<T>` is an RAII device allocation with `upload`, `download`, their
asynchronous forms against a stream, `slice`, and the `wordView` and
`halfView` reinterpretations the kernels use to read a byte slab as 32-bit
words or halves. Workgroup memory is declared inside the kernel,
`Shared<int8> tile = shared int8[TM * 144];`, static or sized at launch
(`sharedBytes:`), with the address-space marker types `Global<T>`,
`Shared<T>`, `Constant`, `Private` and the layout types `Swizzled<T, S>` and
`BlockPadded<T, Block, Pad>`, which degrade to the identity layout where a
backend has no swizzle. `Barrier.workgroup()` synchronises a workgroup; `Barrier.shared()` is the same rendezvous ordering only workgroup-shared memory, so a global load issued before it stays in flight (on AMDGPU the fences carry the local address-space annotation; elsewhere it is `workgroup()`).
Atomics carry a `MemoryOrder` and reach the device, or the workgroup for a `shared`
array, unless a trailing `MemoryScope` asks for more. `MemoryScope.System` is for a
kernel that signals the host through a pinned or unified buffer mid-launch
([IntegerAtomics](IntegerAtomics.md)). 64-bit integer atomics are native on CUDA, HIP
and the CPU backend and under `Int64Atomics` on Vulkan, and `Device.supports`
answers for them.

### 2.3 Coordinates, waves and collectives

| | |
|---|---|
| `KernelThread.x()/y()/z()`, `KernelThread.globalIdX()` | the thread in its workgroup, the flat item |
| `Workgroup.x()/y()/z()`, `Workgroup.dimX()` | the workgroup and its size |
| `Group.width()`, `Group.laneId()`, `Wave.width()`, `Wave.laneId()`, `Wave.isFirstLane()` | the wave the kernel got (§3.2) |
| `Wave.reduceSumF32/I64`, `reduceMaxF32`, `prefixSumI64`, `ballotSync`, `shuffleSync*`, the segmented reductions | wave verbs, exact at every width |
| `Workgroup.reduce(GroupOp, v)`, `Workgroup.scan(GroupOp, v)` | barrier collectives across every wave of the workgroup, with no wave width or count in the source; partials combine from wave 0 upward, so the result is deterministic at a given width |
| `Vector<T, N>`, `vload<N>`, `vstore`, `prefetch`, `asWords`, `asBytes`, `lut4` | wide loads and stores; an aligned byte-vector load lowers to a word load |
| `dotSum`, `dotAccum` | the integer dot products (`dp4a` and its equivalents); `dotSum` on float16 pairs (`v_dot2_f32_f16` where the AMD arch has it, two fmas elsewhere) |
| `CooperativeMatrix<T, 16, 16, Use>`, `load`, `store`, `storeAs<U>`, `mma`, `fromWords`, `splat`, `TileOps.scaledAccumI32`, `rank1Accum`, `scaledAccumInto(2)` | the matrix fragments and their epilogues (§3.3) |
| `Tile<T, Rows, Cols>`, `Group.mac` | the role-free fragment form; roles inferred from position |

**Load alignment.** A `vload<N>` or `vstore` of N elements wants one wide
access, and a device takes one only at an address aligned to its width. The
compiler proves the alignment from the index's own arithmetic once the kernel
is optimized. For example, `row * blocks * 144 + 16 + 32 * g` is a multiple of 16 by its
constants and needs nothing from the author. Where the proof cannot see, for
an offset that arrives as a parameter, state it:

```cajeta
Vector<int8, 16> v = x.vload<16>(o, align: 16);
out.vstore(so, acc, align: 16);
```

`align:` is a constant power of two from 1 to 16, no wider than the access,
and the access is emitted at the larger of the proven and the stated
alignment. A bad value fails the kernel naming the call and its line, and
`align:` outside a kernel is the kernel-only error. The cpu backend and the
reference interpreter accept a statement and read the same elements.

**Prefetch.** `buf.prefetch(i)` asks for the cache line holding element `i`
ahead of its use. It moves no bytes into the kernel and changes no result: the
cpu backend emits a read prefetch into the data cache, the GPU backends and
the reference interpreter do nothing, and an index past the buffer's end is
not an access. A kernel that eats a cache line a load can outrun the hardware
prefetchers; cajeta-llm's 16-row decode mat-vecs on a Zen 5 took a third of
their lines on demand until they prefetched the block two ahead.

A statement is a promise about the index. A build with `--ub-traps=on` (every
debug build) tests each one the proof does not confirm. A violation is
recorded, the access proceeds at the index rounded down to the statement, and
the launch throws `XpuLaunchException` naming the kernel, the line and the
index (cpu, CUDA and HIP; Vulkan has no test yet). A statement the proof
confirms costs nothing. A build without ubTraps does not test, and a broken
promise then behaves as the device does. That is a misaligned-address fault on CUDA, a
correct unaligned read on AMDGPU, and the elements at the index rounded down
on Vulkan.

A view (`slice`, `wordView`, `halfView`) starts at its offset, and the launch
holds its base to what the kernel needs. On CUDA that is the widest access proven
or stated over it. On Vulkan it is the device's storage-buffer binding alignment
(`minStorageBufferOffsetAlignment`, 4 bytes on RADV and 16 on llvmpipe).

### 2.4 Launch, streams, events

```cajeta
k.launch(stream, grid: [workgroups], block: [threads], sharedBytes: [n])(args);
```

`grid` counts workgroups. `KernelStream.current()` is the per-thread default
stream, and `create()` makes a real stream. `sync()`, `waitFor(Event)` and `destroy()`
are the rest. After every launch the compiler emits `Device.checkLaunch()`, and a
refused launch throws `XpuLaunchException` with one of these reasons: no code
registered, a misaligned buffer base, the scalar twin of a wave kernel would
have run, an unsupported declared wave width, a block that differs from the
one the kernel was pinned to, a missed deadline, too many threads, too much
shared memory, a broken `align:` statement in a checked build, or a Vulkan
view at an offset the device cannot bind.

When every launch site of a kernel passes the same constant block, the
compiler pins it and budgets registers for it (§3.4). A `KernelSubmission` in
the stream's place adds a policy, a deadline window and a budget to the
launch, and `Scheduler.submit` is the explicit form. The scheduler that acts on
those is design under the tile-scheduling specifications. Today `submit`
records and the launch after it executes immediately.

**Deferred streams.** On CUDA, `KernelStream.setDeferred(true)` queues a
stream's launches and flushes them at the next point where a result becomes
observable. The first sight of a launch sequence runs direct. A sequence seen
three times is recorded as a graph and replayed with its changed grids and
arguments patched into the nodes. A launch carrying a texture, an image, a
buffer array, a checked `align:` statement, or more than 48 arguments or 384
bytes of them goes direct.
`CAJETA_XPU_DEFER=0` never defers, and `all` defers every stream from its first
launch. When it is unset, `setDeferred` decides. Deferral is a no-op on the other
backends, and it is disabled while a profiler's device sink is live, because
the profiler attributes each launch at submission. `deferStat` reports queued,
replayed, direct, graphs, graph launches, patches and flushes.

### 2.5 One meaning, every backend

The reference interpreter runs a kernel's source on the host, sharing the
front end and none of the lowering, one work-item at a time with workgroups,
shared memory, barriers and waves modelled as rendezvous under deterministic
scheduling. It refuses by name what it cannot define (XPU-REF01) and reports
undefined behaviour it observes (XPU-REF02). Launches recorded from a run
(`CAJETA_XPU_RECORD`) replay through it (`CAJETA_XPU_CONFORMANCE=<dir>`, with
a held list and a budget). Integers must agree bit for bit, floats within the
held list's ulps, and a held kernel that now agrees is STALE. Its semantics
are [ReferenceInterpreter.md](ReferenceInterpreter.md). Every backend is
judged against it. A kernel's meaning is never what one vendor's compiler
happened to produce.

## 3. Compile time: what a kernel becomes on each backend

### 3.1 Backends

One AST walk lowers every kernel through a seam of virtual methods, one
implementation per target (`LoweringTarget`), so the body, control flow,
operators and buffer addressing are shared and only the coordinate source,
address spaces, wave and matrix intrinsics fork:

| backend | triple and artifact | selected at run time as |
|---|---|---|
| `nvptx` | PTX assembled by `ptxas` to a cubin per architecture; needs an assembler newer than CUDA 12.0, which miscompiles spilling cooperative-matrix kernels silently | `cuda` |
| `amdgpu` | AMDGPU ISA linked by `lld` to a code object per `gfx` (a comma list builds a multi-architecture bundle) | `hip` |
| `vulkan` | SPIR-V, dispatched through the Vulkan loader; MoltenVK on macOS | `vulkan` |
| `cpu` | host IR: the grid becomes threads, the body a vectorised work-item loop (§3.7) | `cpu` |

NVPTX, AMDGPU and SPIR-V are in-tree targets of the cajeta-llvm fork
(LLVM 23). The toolchain does not depend on the out-of-tree SPIR-V
translator. `CAJETA_GPU_<FEATURE>_IMPL=software|native` forces a feature's
tier for a sweep.

### 3.2 Wave width

`Group.width()` is the lane count of the wave the kernel got, folded to a
constant per target. It is 32 on NVIDIA. It is 32 or 64 on AMD, as the kernel's target
features pin. It is the subgroup size on Vulkan, and on the CPU backend it is
the host's SIMD width or the declared wave. A kernel that indexes lanes as
`tid % Group.width()` is correct at every width, and that is the recommended
form.

`@Wave(width = N)` declares a width the body assumes, and each backend builds
the kernel for it. NVIDIA accepts 32 only. AMD pins `+wavefrontsize32` or
`+wavefrontsize64`. The CPU backend runs the work-item loop at N lanes
regardless of the host's vector width. Vulkan folds a declared W onto
subgroups of size S as a virtual wave of W/S slots per invocation, or a
narrow mode when S exceeds W, and requests a required subgroup size where the
driver offers one (vulkan-virtual-waves). A kernel whose built width differs
from its declaration is refused at build. `Group.laneBlock()` reads the
device's wave at run time and `Group.laneBlockOf(kernel)` the width a kernel
was built at, which differ when a distributed software tile forced 32.

### 3.3 Cooperative matrices and tiers

A cooperative-matrix verb has more than one lowering, and the compiler picks
one per operand group:

| backend | Native | Portable |
|---|---|---|
| nvptx | 16×16×16 f16, bf16 and int8 operands with f32 or int32 accumulators (`wmma`) | everything else |
| amdgpu | the same table (`WMMA`, wave32) | everything else, distributed across the wave |
| vulkan | f16, f32 and integer under `SPV_KHR_cooperative_matrix`; bf16 Portable | everything else |
| cpu | none | all |

The portable software tile is either replicated or distributed. A replicated
tile is the whole tile per work-item, which lands in scratch. The standard
library's f32 and f64 tiles spilled kilobytes a work-item replicated and none
distributed. A distributed tile gives each lane its 1/W share. It is the
default on AMD and NVPTX, and `DIST=off` is the replicated control. The tier
is chosen for a group of operands as a whole. A GEMM whose operands straddle
tiers demotes entirely rather than splitting
(amdgpu-coopmatrix-tier-straddle), and each distinct (type, shape,
backend) reports once through an `[mma-tiering]` note. The manifest records
every native operation's instruction and tier (§4), so a route can learn a
kernel is on the slow tier before it launches it.

`fromWords` builds a B fragment from four 32-bit words a lane already holds.
On AMD those words are the lane's fragment. NVIDIA's int8 fragment is a
different partition of the same 256 bytes, so the lowering stages the words
through a per-wave shared buffer in the layout the hardware's load expects
and reloads them with `wmma`, once per fragment, for the 16×16 shape only,
sized from the kernel's `@Occupancy(maxThreads)`, without which the kernel is
refused (XPU-N04). The kernel source stays one. The cost is confined to the
backend with no cheaper form, and it is a cost a kernel on a hot path
measures before accepting.

`acc.storeAs<U>(dst, offset, layout, stride)` stores a float32 accumulator
at float16 or bfloat16, converting each element as the scalar cast `(U) x`
does. A kernel that writes a 16-bit result calls it in place of a loop over
`get`, `row` and `col`, so the backend can use its converting store where it
has one. It takes `store`'s arguments, and `storeAs<float32>` is `store`. On
the software tiles and wherever a backend has no converting store, it
converts and stores each element through the lane-to-element map. Any other
`U`, an operand fragment, or an accumulator of another type is refused by
name, and the reference interpreter defines it for the conformance corpus
(coop-converting-store). It is never slower than the loop it replaces.

**Tile placement.** A tile can sit at any offset and any stride, and every
backend reads and writes the right cells there. NVIDIA's `wmma` needs more:
each lane moves a contiguous run as one access, so the tile's address and its
pitch in bytes must be multiples of that run. The run is 8 bytes for a float32
or int32 accumulator and 4 for a 16-bit fragment or an 8-bit operand. Where the
compiler cannot prove that, nvptx guards the access at run time, taking `wmma`
when the placement is aligned and a per-element form otherwise. The guard costs
registers, because the site carries both forms. A kernel that knows its tiles
are aligned says so, and nvptx emits `wmma` alone:

```cajeta
a.load(xs, offset, 0, stride, align: 16);
acc.storeAs<float16>(y, offset, 0, n, align: 16);
```

`load`, `store` and `storeAs` take the same trailing `align:` as `vload`, a
constant power of two from 1 to 16. It states that the tile's address and its
pitch are both multiples of that many bytes. A statement narrower than the
run changes nothing, and the other backends accept it without effect. A tile
at a constant offset with a constant stride, such as a shared panel, is proven
aligned without one. A build with `--ub-traps=on` (every debug build) tests
each statement on every backend but Vulkan. A violation is recorded, the
access is skipped, and the launch throws `XpuLaunchException` naming the
kernel, the line and the tile's address or pitch. Two cajeta-llm GEMMs that
spilled on sm_89 under the guard spill nothing once they state it.

### 3.4 Occupancy: the block the kernel is budgeted for

A backend budgets a kernel's registers for the largest block it may be
launched with. Without a bound AMDGPU assumes the part's ceiling (1024
threads, the smallest register allowance a thread can get) and NVPTX applies
no bound. So the compiler scans every launch site for a constant block and
pins the largest, and a kernel whose block is not constant at every site must
declare its ceiling or fail the build (`[xpu-kernel-unbounded]`).

`@Occupancy(maxThreads = N)` is that ceiling, a structural fact of the
kernel's design. `maxWaves = N` is the same bound in waves, for a kernel
written as N waves whose thread count follows the wave width (256 threads at
wave 32, 512 at wave 64). Declaring both is refused. `minResident` and
`maxRegisters` are explicit pins. Each backend lowers the annotation its own
way. NVPTX lowers all four (`maxntid`, `minctasm`, `maxnreg`). AMD lowers the
block and residency (`amdgpu-flat-work-group-size`, `waves-per-eu`), has no
register pin, and finishes `maxWaves` once the wave is known. Vulkan's
workgroup size is a specialisation constant, and the annotation is a no-op
there. In a class template an argument may be an expression over the
template's values, so the bound travels with the shape, as in
`@Occupancy(maxWaves = (TM / WM) * (TN / WN))`.

### 3.5 Shapes as templates

A kernel design is written once over its shape as a class template, and the
members are built ahead of time:

```cajeta
@Instantiate({QkTile<64, 64, 32, 32, 128>, QkTile<128, 128, 32, 64, 128>})
@Requires(TM == TN && TM % WM == 0 && TN % WN == 0 && WM % 16 == 0
    && WN % 16 == 0 && (TM / WM) * (TN / WN) * 16 == TN && KS == 128)
public final class QkTile<uint32 TM, uint32 TN, uint32 WM, uint32 WN, uint32 KS>
        implements Q4TileShape { ... }
```

`@Instantiate` lists the instantiations (default cap eight, raised with
`max`), each registering its kernel under a name carrying its arguments.
`@Requires` is evaluated over the non-type parameters at instantiation, and a
member that fails it is refused by name with the failing clause
(`CAJETA_ERROR_TEMPLATE_REQUIREMENT`), and it is never miscompiled. The family object
that lists the members and chooses among them is the library's (§6.2).
The specification is xpu-tile-shape-selection, and the template mechanics are
[ExplicitInstantiation](../lang/templates/ExplicitInstantiation.md).

A kernel may also be generic over its element type, as a method template. Its
launch sits in code generic over that type, and the kernel is instantiated
for the concrete types at that launch, inferred from the launch arguments:

```cajeta
@Kernel
public static void twiceK<E>(KernelBuffer<E> y, KernelBuffer<E> x, uint32 n) {
    uint32 i = KernelThread.globalIdX();
    if (i < n) { y[i] = x[i] + x[i]; }
}
public static void twice<E>(KernelBuffer<E> y, KernelBuffer<E> x, uint32 n) {
    KernelStream s #= KernelStream.current();
    twiceK.launch(s, grid: [(n + 63) / 64], block: [64])(y, x, n);
    s.sync();
}
```

`Gen.twice<float32>(…)` and `Gen.twice<float16>(…)` build and register
`twiceK_float32` and `twiceK_float16`, once each however many launches reach
them. The uninstantiated template builds nothing. The arguments may be any
expressions, `t.deviceBuffer()` on a `Tensor<E>` included; a call's type is
read once it is lowered. A type parameter the
arguments do not determine, or two arguments that disagree, fails the build
(`XPU-N02`), and an instantiation that a backend cannot lower is named by the
build gates with its type (§3.6).

### 3.6 The build gates

A build fails by name, under one error (`CAJETA_ERROR_XPU_KERNEL_GATE`), after
every offending kernel has been listed, for:

- `[xpu-kernel-skipped]`: a `@Kernel` with no device code for a backend the
  build declares, with the lowering's reason. A launch would find nothing.
- `[xpu-kernel-unbounded]`: a non-constant block with no declared ceiling.
- `[xpu-kernel-spill]`: a kernel with scratch on NVPTX or AMDGPU. The message
  distinguishes three causes. For a portable software tile the scratch is the
  tile, so use a natively tiered type. For zero spill stores a construct was
  legalised through memory, so fix the lowering. For register pressure, cut
  live registers or pin a smaller block.
- `[xpu-kernel-hung]`: a CPU vectorisation that exceeded its deadline
  (`CAJETA_XPU_CPU_VECTORIZE_DEADLINE_S`, 600 s).

Each has one escape, a declaration naming the plan item that tracks the
condition, and the line becomes a note tagged `[tracked: <item>]`.
`@Unlowered(backend = "cpu", tracked = "...")` is per backend. A held kernel
that now lowers is STALE and fails until the declaration goes. `mayLower =
true` makes the hold per instantiation of a template, at the price of stale
detection. One member may need 73 KB of shared memory and be declined while
another fits. `hold = true` skips the attempt before lowering. `hostWaveBelow =
N` holds on the CPU backend only on a host narrower than N lanes.
`@Unbounded(tracked)` tracks the derived block. A box without the assembler is
not the kernel's failure. The line stays a note saying `no assembler`.
`CAJETA_XPU_KERNEL_GATE=warn` demotes the gates for a sweep.

A kernel written for some backends only says so with `@Kernel(targets =
{...})`, not with a hold. A backend outside the targets does not lower or
register it and spends no build time on it. On that backend
`Device.kernelUnavailableReason(name)` answers `not a target`, a launch throws
`XpuLaunchException` naming the kernel and the backend, and
`Device.offTargetKernel(i)` lists such kernels for a census. `@Unlowered` may
only name backends among the targets. A hold over every GPU backend, or over
the CPU one, gets a note suggesting the targets form. `@Backend` is retired
and is an error.

### 3.7 The CPU backend

The host is a target in its own right. It is not an emulator. A kernel's body is wrapped in a
per-block work-item loop and handed to LLVM's loop vectoriser at the host's
SIMD width (16 lanes on AVX-512, 8 on AVX2), or at the declared `@Wave`
width. Wave verbs lower to scalar calls carrying vector-function-ABI variants
that the vectoriser substitutes, so a wave is a vector. Reductions become
vector reductions, ballots become a mask, and shuffles become a gather. A divergent block
takes the masked variant, so active-lane semantics hold. A workgroup barrier
is honoured by fission of the loop into regions, with uniform loops
scaffolded so the work-item loop stays innermost. Fission cannot carry a
per-work-item local across a barrier that sits inside a non-uniform loop, so
a lane that keeps an accumulator across a `Barrier.workgroup()` in its own
position loop is refused at compile time; reduce such a value within a wave
(`Wave.reduceSumF32`) instead of through shared memory per position. Shared
memory is a per-block array. Blocks fan out across pthread workers, one a physical core
by default, capped by `CAJETA_XPU_CPU_WORKERS` or `Device.setCpuWorkerCap`,
which may go up to the hardware threads. Workers above a lowered cap sleep
until it is raised, instead of waking for every launch. A launch under 256 work-items runs
inline unless its kernel has measured over 20 µs inline twice, and
`CAJETA_XPU_CPU_TRACE=1` accounts every launch's wall time per kernel
(CajetaCPU.md §8). A kernel whose loop the
vectoriser would leave scalar is refused at launch rather than run slowly
(reason 3 of §2.4), and the manifest records the width it was built at, or 1
for a kernel with no wave verb. The device-geometry surface on this backend
describes the host. Cores are the multiprocessors, the SIMD width is the wave,
the memory is physical memory, and the device is integrated. The backend reports no register or spill count,
so every feasibility rule that needs one passes (§6.1).

## 4. The kernel manifest

For every (kernel, backend) the compiler records a manifest beside the device
code, embedded in the artifact and registered at load, readable as
`KernelManifest.of(name)` for the active backend (xpu-tile-manifest):

| group | fields |
|---|---|
| identity | kernel, target (`nvptx/sm_89`, `cpu/<host>`), `codeHash` (SHA-256 of the shipped device code), compiler version, XPU ABI version, schema version |
| footprint, from the code object | `waveWidth` (the lane block), `vgpr`, `sgpr`, `spillBytes`, `spillStoreBytes`, `ldsStaticBytes`, `ldsDynamicParam`, `threadsPerGroup` (the pinned block), `residentGroupsPerCu`, `feasibleBlocks`, `occupancyLimiter` |
| access | per buffer parameter: read, write, accumulate, streaming; the derived `restartable`, `drainsDevice`, `captureSafe` |
| native operations | per cooperative verb: the instruction chosen and its tier (`wmma…`, or `software-tile.replicated` / `.distributed`) |

Absent is a value. A field a backend cannot report is an empty `Optional` and
never zero, and `KernelManifest.of` is `null` where the backend has no device
code for the kernel. On NVPTX the footprint comes from `ptxas -v`. On AMDGPU
it comes from the code object's kernel descriptor. The manifest is what `KernelFacts`
reads (§6.1), what `Group.laneBlockOf` reads, and what the spill gate judges.

## 5. Run time: what the device reports

### 5.1 Selection

One backend is selected at the first device touch, in the order CUDA, HIP,
Vulkan, CPU among those the binary bundles, restricted by `CAJETA_XPU_BACKEND`
or by `Device.force(name)` called before that touch. A forced backend that is
unavailable degrades like the environment route, with one note. Selection is
per process and cached. `Device.activeBackend()` names what was got, and is
itself a touch.

### 5.2 The geometry surface

`Device` answers for the backend that will run the kernel, reading the
driver rather than a table of parts. A zero is a fact the backend does not
report.

| fact | surface |
|---|---|
| multiprocessors (SMs; WGPs on RDNA), schedulers per multiprocessor, SIMDs in all | `multiprocessorCount()`, `simdsPerMultiprocessor()`, `simdCount()` |
| blocks that fill the device at a waves-per-block | `dispatchBlocks(wavesPerBlock)`, from an empirical waves-per-SIMD target (1 on NVIDIA, 2 on AMD); a floor and the start of a sweep, not its answer |
| shared memory a block may use, the raised opt-in ceiling, the per-multiprocessor total | `sharedBytesPerBlock()`, `sharedBytesPerBlockOptIn()`, `sharedBytesPerMultiprocessor()` |
| registers, threads and blocks a multiprocessor holds | `registersPerMultiprocessor()`, `threadsPerMultiprocessor()`, `maxBlocksPerMultiprocessor()` |
| wave size, block and grid limits | `waveSize()`, `maxThreadsPerBlock()`, `maxBlockDimX()`, `maxGridDimX()` |
| memory, L2, discrete or integrated | `memoryBytes()`, `freeMemoryBytes()` (live), `vramBytes()`, `l2CacheBytes()`, `integrated()` |
| clocks and bandwidth | `clockKHz()`, `memoryClockKHz()`, `memoryBusWidthBits()`, `peakBandwidthGBps()` |
| identity and neighbours | `uuid()`, `driverVersion()`, `foreignLoadPercent()` |
| capabilities | `supports(Capability)`, from the driver: see the table below |
| the registry | `kernelAvailable(name)`, `kernelUsable(name)`, `kernelUnusableReason(name)`, `registeredKernelCount()`, `registeredKernel(i)`, `variantBase(name)`, `kernelRung(name)`, `rungLaunches(name, rung)`, `kernelLaunchCount(name)`, `launchFailures()`, `checkLaunch()` |

`Device.supports(Capability)` answers for the active device. A program reads it after its
first device touch (a launch or an allocation): before that no backend is active and every
answer is no.

| Capability | Meaning | vulkan | hip | cuda | cpu |
|---|---|---|---|---|---|
| `RayQueryNative` | hardware inline ray query | the ray-query extensions | no | no | no |
| `RayQueryRtCore` | pipeline ray query on RT cores | no | no | OptiX, opt-in | no |
| `CoopMatrixBf16F32Acc` | a bf16 x bf16 -> f32 tile can be launched (native or not) | no | gfx11, gfx12 | sm_80+ | yes |
| `AtomicInt64` | 64-bit buffer atomics | the device's int64-atomics feature | yes | yes | yes |
| `CoopMatrixF16F32Acc` | a native f16 x f16 -> f32 16x16 matrix unit | a 16x16x16 subgroup config the driver lists | RDNA3+, CDNA with matrix cores | sm_70+ | no |
| `CoopMatrixInt8Int32Acc` | a native int8 x int8 -> int32 16x16 matrix unit | as above | as above | sm_72+ | no |
| `CoopMatrixBf16F32AccNative` | a native bf16 x bf16 -> f32 16x16 matrix unit | as above | as above | sm_80+ | no |
| `Float64` | f64 arithmetic in kernels; without it a `@Float64Pairs` kernel takes `$f2` and any other is refused | `shaderFloat64` | yes | yes | yes |
| `Float16Arithmetic` | f16 arithmetic in the device's own instructions | `shaderFloat16` | yes | sm_53+ | no |
| `IntegerDot4x8` | an accelerated 4 x 8-bit packed signed dot product | the integer dot product properties | RDNA3+, CDNA with matrix cores | sm_61+ | no |
| `SubgroupWidth32` | kernels can run at a 32-lane wave | the subgroup size range, or the default | not gfx9 | yes | yes |
| `SubgroupWidth64` | kernels can run at a 64-lane wave | as above | yes | no | yes |
| `FloatDot2Mix` | a 2-wide f16 dot accumulated in f32 in one instruction | `VK_VALVE_shader_mixed_float_dot_product` | RDNA3+, CDNA with matrix cores | no | no |

On proton (gfx1151, RADV, 2026-11-18) vulkan answers yes to everything but
`CoopMatrixBf16F32AccNative` and the two ray-query capabilities, and hip answers yes to
all the matrix, arithmetic and width rows (`XpuCapabilityCatalogTests`).

The per-block shared limit is the load-bearing one. An RTX 4090 holds 100 KB
a multiprocessor and caps a block at 48 KB unless the launch opts in to
99 KB, while on RDNA the two are equal. A tile sized against the wrong figure
assembles on one part and fails on the other. Size tiles against
`sharedBytesPerBlock()`, and against the opt-in ceiling only where the launch
asks for it.

`kernelAvailable(name)` is the registry question. It asks whether there is device code for this kernel
on the active backend, with a manifest whose shared memory fits this device.
A route asks it before considering a candidate, and nothing falls through to a
kernel it denies. The remaining capability traits that older versions of this
document described as `xpu.cap.*` are empty markers nothing reads. The
capability surface is `Device.supports` and the registry.

`kernelUsable(name)` is the route's question: available here, not held, not pinned
off. `KernelCap.hold(backend, name, why)` records a kernel that lowers on a backend
but was measured wrong there (the plan item that owns the defect), so no route
launches it and tests skip it by name until `release`; `KernelCap.setOverride(name,
on)` pins an answer for the arm of a test that proves a gate fires, and
`clearOverrides()` returns to the registry. `kernelUnusableReason(name)` says which:
`not a target`, `no usable device code`, `held: <why>` or `overridden off`.

### 5.3 Timing

`KernelTimer` brackets a stream between two events and answers nanoseconds at
a tier. The tier is device events on CUDA and HIP, and the synchronous host clock on the
CPU backend. It is unavailable on Vulkan outside the profiler's timestamp seam,
where it answers -1 and the caller times on the host. On first use it calibrates
the event clock's scale against the host clock over busy copies (the CUDA
event clock runs 4.6 percent fast on WSL2) and refuses a scale outside
[0.5, 2]. `impliedGBps`, `impliedOpsPerSecond` and `withinPeak` turn a
reading into a figure against the device's roofline.

### 5.4 Profiling

`CAJETA_PROFILER=1` arms the host sampler and the device capture in one
window before any backend initialises. Every device span carries the tier
that produced it. DEVICE comes from the vendor's dispatch records (CUPTI on CUDA,
rocprofiler on HIP), EVENT from device-event brackets (CUDA with only the
driver installed), and HOST from submit-to-complete. On Vulkan the tier is timestamp writes
inside the command buffer around each profiled dispatch, with the period
refined by a drift fit, and it degrades to host windows where the queue family has
no valid timestamp bits. Records flow through lock-free per-sink rings that
never block the launch path. A long run's pending table grows rather than
dropping launches, and the record's `gpu_pending_overflow`, `unclaimed` and
`records_dropped` counters say when a capture is incomplete. An armed capture
keeps every launch direct (§2.4). The specification is cajeta-profiler.

## 6. The reconciliation

### 6.1 The feasibility filter

A family is a list of candidate shapes of one kernel design. At a problem
`(M, N, K)` the family builds a `ShapeFilter` over `DeviceFacts.current()`
(registers per multiprocessor, shared per block with and without opt-in,
shared per multiprocessor, threads and blocks per multiprocessor,
multiprocessor count, threads per block) and considers each
`ShapeCandidate(kernel, tileM, tileN, threads, kBlock, maxSplits)` with its
`KernelFacts.measured(kernel, dynamicSharedBytes)`, which gives registers a thread, spill
bytes, and static plus dynamic shared bytes from the manifest, each -1 when
absent.

| rule | prunes when | note |
|---|---|---|
| R1 | the kernel spills | any spill |
| R2 | threads × registers exceed the register file | |
| R3 | shared bytes exceed the per-block limit | the opt-in ceiling where present |
| R4 | no workgroup is resident on a multiprocessor | |
| R5 | never | records whether the grid fills the multiprocessors, or the split-K count that would |
| R6 | never | records the padding waste at this problem, per mille |

Every pruned candidate is kept with its rule, its need and the limit. A fact
the backend does not report prunes nothing. An empty survivor set is a
`refusal()` that names the family, the problem and every verdict, and the
family throws it as `XpuLaunchException`. It is never silently replaced.

### 6.2 The measured choice

`ShapeChoice.choose(dir, filter, probe)` decides among survivors. An override
set by `setShapeOverride(family, kernel)` wins, and it is a sweep's lever. No survivor
refuses. One survivor is picked outright. Several are first looked up in the
store under `shape.<family>.<M>x<N>x<K>` against a build id of the device
UUID, the driver version and every survivor's code hash. A hit is taken with
its recorded margin (`.margin`, per mille; under 30 is a tie). A miss times
every survivor through the family's `ShapeProbe` at the `KernelTimer` tier,
five interleaved rounds, and the fastest median wins. The winner and its
margin are remembered unless another process held 25 percent or more of the
device while it was timed (`Device.foreignLoadPercent`, read once per five
seconds). In that case the result is used and not stored, with a note. The
result (`ShapeResult`) says which kernel, whether it came from the cache, a
timing or an override, the margin, the tie, and the refusal if any.

`prewarm` runs the same at load so that a model's first real launch is the
settled choice. A family whose probe is the running program's own launches,
bracketed in place, holds its trial through the warm-up and spends the first
uses of a shape on the trial's samples. Such a program's throughput is read
only after the store has settled.

### 6.3 The store

`Autotune` is one small file per (device key, name) under a directory the
caller supplies (`<dir>/<deviceKey>/<name>`), with an in-memory memo so that a
box without a writable store tunes once per execution. The device key is
the backend plus the geometry the answer depends on (multiprocessors × SIMDs,
wave, registers, shared memory, threads). A part that reports nothing is
keyed `unknown` and shares nothing. `remember`/`recall` are the plain forms.
`rememberFor`/`recallFor` carry a build id, and each build keeps its own
entry, `<name>.b` and 16 hex digits of a seed-free fingerprint of the build id
(`slotOf`), so two binaries over one store do not re-time each other. Another
build misses and tunes. An entry whose recorded build differs from the one
asked for is discarded and reported (XPU-T02). `invalidate` drops a name for
every build. Entries of builds that no longer run stay until `cajeta tune
--reset`. `reportUnderperforming` records a tuned value that measured below its
promise (XPU-T01). `claimOnce` serialises a one-time probe across threads, and
`persists()` says whether this execution's values are surviving. `cajeta tune
--reset <dir>` clears a store. No per-user directory is assumed. An
application knows where its cache belongs, and libraries resolve one from
their own option or environment.

The separate calibration store (`DeviceCalibration.current()`,
`CalibrationStore`) holds device-wide measured facts (peaks, bandwidth idle
and under host load, bytes in flight, launch cost, event and inter-queue
cost) keyed by device, driver, compiler and power mode. They are served from records
built into the artifact and then the platform cache directory, never `/tmp`.
`cajeta calibrate` and `--with-calibration` build a snapshot in for a fixed
device.

### 6.4 Routing

Which kernel serves which data format in which regime is a declaration the
layer audits. No package restates it as a predicate. The declaration is a `RouteTable` of rows.
Each row is one kernel variant serving one format in one regime, with a static
`shapeRefusal` the audit walks and a runtime `readyRefusal` read at bind. Both
answer with the gate that refused rather than a boolean. The audit names,
from any machine and with no model loaded, every row a new format lacks.
[CajetaXPU-Routing.md](CajetaXPU-Routing.md) is the contract.

### 6.5 What the compiler configures without being asked

Two configuration decisions need no library code. The compiler pins each
kernel's launch block from its constant launch sites (§3.4), so registers are
budgeted for the real occupancy. And `DeviceProfile`, the compile-time model,
fills `feasibleBlocks` and `occupancyLimiter` into the manifest from the
kernel's measured footprint where its architecture table knows the part. On a
part it does not know, those fields are absent, so the run-time
filter above reads the driver instead. Applying a run-time-chosen geometry to
a kernel with a tunable block is design (xpu-kernel-adaptor §5, §6). Today
the kernels that adapt their geometry do so as families (§6.1, §6.2).

## 7. Discipline

**Measure in brackets, interleaved, by medians.** A device-timing bracket
near the launch floor (6 to 13 us a launch on WSL2) reads up to twelve
percent of noise. A kernel-level choice uses twenty-launch brackets, a warm
round, fifteen interleaved rounds and medians, and a gap is believed only
after the generated code (PTX, then SASS) is diffed.

**Poison fresh device memory.** `CAJETA_XPU_POISON=1`, the test suites'
default, fills every fresh device buffer with 0xFF so that a kernel reading a
region nothing wrote answers NaN deterministically, where a zero page let it
pass and a recycled chunk made a test red only after some unrelated test had
run. An order-dependent red is an unwritten read.

**Census.** A library's test run on a backend enumerates every registered
kernel (`Device.registeredKernel`) and requires each to have been
value-checked, or excused by name against a plan item. A compiler variant
(`$vN`, `$sw`, `$pt`, `$d2`, `$f2`) is counted against the kernel that
`Device.variantBase` names. A kernel that ran is not thereby covered. The committed tables per backend are the record of what
each has proven.

**Rungs.** On Vulkan, each registered kernel's rung is resolved once, when the
device opens, from the capabilities the device has and the variants the
compiler built. `Device.kernelRung(name)` and `KernelManifest.rung()` name it,
whether or not the kernel ever launches: `native`, `$d2`, `$pt`, `$f2`, `$v<N>`
(a virtual wave, taken first on a device that cannot run the kernel's wave), or
`refused`. At exit the runtime prints a `rung-row` line per kernel and rung that
launched, with the count. Under `CAJETA_XPU_RUNG_REPORT=1` it also prints a
`rung-pick` line for each kernel resolved to anything but `native`.

**The portable tile's width.** `$pt` spreads each tile over 32 lanes where the
device runs 32-lane subgroups, over 16 or 8 lanes where it runs only those, and
over 32-lane segments of a wider fixed subgroup. The width is set when the
pipeline is built, so one image serves every device. Kernels are written for a
32-thread wave: below 32 lanes each wave holds two or four copies of the tile,
and only the first copy's lanes own cells (`store`, `elements`, `get`, `set`,
`row`, `col`), so a per-element update applies once. A kernel that uses
`WaveVector.ofLane` or `fromWords` needs at least 16 lanes and is refused by
name on an 8-lane device. A kernel that stages a tile through `Shared` memory
relies on its other lanes reading the cells back with no barrier, which holds
only while the wave is one subgroup. Below 32 lanes each such store is fenced
with workgroup barriers, so the kernel runs in a block of one 32-thread wave
and is refused by name in a bigger one.

**A route change is gated by the answer alone.** Speed does not gate it. An inference
library's route change passes only when its greedy walk agrees with the
reference implementation token for token. A batched throughput figure is read
only beside the tokens it produced. A fast route that is wrong is
indistinguishable from a win in every other instrument.

## 8. Lineage

The v1 design of this package (2026-07) specified the three native backends
under one namespace, the dlopen-on-demand runtime library, graph capture and
the vendor FFI. Those remain, and the contract above supersedes its
descriptions of capability traits, build configuration and device detection.
The engineering specifications behind the present behaviour are route-table
(closed 2026-09-18), xpu-kernel-independence (`@Instantiate`, `@Requires`,
the interpreter, the escape hatches), xpu-kernel-adaptor (the three
questions, the declaration vocabulary, the gate), xpu-tile-manifest (§4),
xpu-tile-shape-selection (§6.1, §6.2), vulkan-virtual-waves (§3.2),
amdgpu-coopmatrix-tier-straddle (§3.3), cajeta-profiler (§5.4). The feature notes
beside this document are [the capability matrix](CajetaXPU-Matrix.md) and the
[CPU bring-up log](CajetaCPU.md) (historical; the current CPU model is §3.7),
[the launch FFI](CajetaXPU-FFI.md), the wave verbs
([WaveReductions](WaveReductions.md), [WavePrefixScan](WavePrefixScan.md),
[SubgroupRotate](SubgroupRotate.md), [QuadControl](QuadControl.md)), the
atomics ([IntegerAtomics](IntegerAtomics.md), [FloatAtomics](FloatAtomics.md)),
[ShaderClock](ShaderClock.md), and the device foundation
[CajetaGPU](../gpu/CajetaGPU.md).
