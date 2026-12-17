# Kernel patterns: write a computation once, run it on any cpu or GPU

Status: active. Spec approved by Julian 2026-12-15 ("Approved."); plan approved the same day. Opened by Julian 2026-12-14 ("I want you to survey, and
catalog all the kernel operations. Then provide an API that supports all of them that support all
use cases." "And then provide implementations that support all GPUs and CPUs.") and widened
2026-12-15 to cover graphics and engineering uses found by research.

Evidence: `agents/kernel-census-2026-12-14.tsv` (664 kernels), `agents/kernel-pattern-api-report.html`,
`agents/kernel-atoms-research-report.html`, `agents/kernel-atoms-research-2026-12-15/`.

## 1. Definition

**1.1 Purpose.** A class library in which an author states what a kernel computes, with no waves,
tiles, barriers or shared memory in their code. The library supplies an implementation for each
device class and wave width. The choice among implementations is made once, when the operation is
prepared, and costs nothing while the kernel runs.

**1.2 The problem, measured.** We have 664 kernels. 620 do real work and reduce to eleven
patterns. 567 (85%) have a twin: the same result rewritten for another weight format, tile shape,
layout or device. 547 carry a size fixed to one device. 165 build for GPUs only and 66 for the
cpu only. GPU-shaped kernels run on the cpu 6.5 to 9.3 times behind the cpu forms on prefill
(2026-11-22). Kernel drivers (specs/kernel-drivers-spec.md) removed this duplication for quantized
GEMM and passed their gate; this work applies the same split to every kind of kernel.

**1.3 What exists.** Kernel drivers: pieces as `@Device` statics, drivers as class templates over
a piece, `TileFamily`, `ShapeFilter` and the tuner. The compiler's kernel variants (native,
virtual wave, software tile) and the cpu's widening of a wave to a SIMD vector. The device layer:
wave operations, `Shared<T>`, `Barrier`, `Workgroup.reduce` and `scan`, `CooperativeMatrix`,
`KernelBuffer`, `Vector<T,N>`. Atomics on `KernelBuffer`: add, sub, min, max, and, or, xor,
exchange and compare-exchange, each returning the old value, on 32- and 64-bit integers and on
floats, with a `MemoryOrder` argument and scoped memory fences (tested on the cpu, Vulkan and
AMD; 64-bit on Vulkan needs the `Int64Atomics` capability). In the runtime already and to be
built on, not duplicated: `Texture2D.sample` with `Sampler`, `Image2D`, `Lbvh` (host builder),
`SoftwareRayQuery`, `Rng` (stateful), `Sobol`, `LowDiscrepancy`, `Reservoir` and `Ris`.

**1.4 Scope.** Thirteen patterns, the views they read and write through, two contracts, fusion,
the two-step call, and an implementation of each pattern for the cpu and for GPUs of 32- and
64-lane waves on every backend we ship (hip, cuda, Vulkan). The first eleven patterns replace
existing kernels in cajeta-llm, cajeta-ml and xgboost. `Expand`, `Sweep` and the added views
serve graphics, simulation and data uses we do not have applications for yet.

**1.5 Constraints.**
- 1.5.1 No hand kernel is removed until its pattern form gives equal values under the declared
  order contract and passes a speed gate on each backend the kernel ships on.
- 1.5.2 Nothing in this work requires a cajeta release while the release hold stands
  (gpu-kernel-parity §13). Needs on the compiler or runtime are raised as separate items.
- 1.5.3 Template arguments are types and integer literals. Contracts are therefore marker
  classes, not enum constants.
- 1.5.4 NVIDIA speed cannot be measured while Phoenix is unavailable. Values can be.

**1.6 Non-goals.**
- 1.6.1 A graph compiler: whole-model scheduling, graph-level branching and dynamic shapes sit
  above this library.
- 1.6.2 Fixed-function hardware (video encoders, the triangle pipeline).
- 1.6.3 Device-side convergence loops. Research found none in published code; loops run on the
  host over a plan.
- 1.6.4 Replacing the compiler's variant machinery. The library uses it as its fallback.

## 2. Pieces

A piece is the author's code: a class of `@Device` static methods holding plain arithmetic on
scalars and `Vector<T,N>`. A piece never names a wave, a tile, a barrier or shared memory.

- **2.1** When a piece is written for a pattern, the same source serves every implementation of
  that pattern on every device.
- **2.2** When a piece uses a device feature directly, the build reports an error naming the
  feature and the piece.
- **2.3** When a pattern needs more than one function from the author (a combine and its
  identity; a size and a write), the piece interface for that pattern lists them and a missing
  one is a compile error.
- **2.4** When a piece contains a loop whose length depends on the data, it is accepted; the
  cost of lanes waiting on each other is the author's to weigh.

## 3. Views

A view states how data is reached. Patterns are templates over views, so one pattern serves every
layout.

| View | Reaches |
|---|---|
| `Rows` | dense rows |
| `Strided` | every n-th element, with an offset |
| `Paged` | rows through a page table |
| `Indexed` | elements through an index array |
| `Segments` | ragged rows by offsets; readable and writable |
| `Blocks<Codec>` | fixed-size blocks decoded on read or encoded on write |
| `Keyed<K>` | elements by key |
| `Sampled<Filter>`, `Footprint<N>` | a grid at a fractional position |
| `Pyramid` | grids at halving resolution, by level |

- **3.1** When a pattern reads through a view, the view's addressing is resolved when the kernel
  is built; no per-element dispatch remains.
- **3.2** When a weight format is added, one `Codec` is written and every pattern that reads
  `Blocks` works with it.
- **3.3** When `Accumulate` writes through `Keyed`, a key is inserted or its value combined; when
  `Gather` reads through `Keyed`, the key is probed and a miss returns the declared default.
- **3.4** When a `Keyed` view is prepared, the plan chooses a hash table or a sort with boundary
  detection. Contents are the same; slot placement is not part of the contract.
- **3.5** When `Gather` reads through `Sampled`, it returns the filtered value under the declared
  filter, edge rule and level. Through `Footprint<N>` it returns the N×N texels and their
  weights.
- **3.6** When `Accumulate` writes through `Sampled` or `Footprint`, the value is deposited onto
  the same cells with the same weights.
- **3.7** When a backend has hardware samplers, the plan may use them for `Sampled` where the
  result is within the declared tolerance; under `Exact` it does not.
- **3.8** When a `Pyramid` is built, each level is computed from the one below by the author's
  reduce piece.

## 4. Patterns

| Pattern | Computes |
|---|---|
| `Map<F>` | each output from the matching inputs |
| `Gather<F>` | each output from inputs at computed or stored positions |
| `Scatter<F>` | writes to computed positions, one writer each |
| `Reduce<R>` | many to one by an associative combine |
| `Scan<R>` | running combine, inclusive or exclusive |
| `Accumulate<K>` | many writers per destination, combined |
| `Select<C>` | keeps a subset: filter, top-k, partition |
| `Contract<L,X,S,O>` | sum over a shared index of products: left view, right view, pair piece, order contract |
| `Fold<S>` | a small state carried in order along a sequence |
| `Stencil<W>` | each output from a fixed neighbourhood |
| `Traverse<V>` | a per-element walk of a tree or graph |
| `Expand<G>` | zero or more outputs per input |
| `Sweep<F>` | ordered levels, parallel inside each |

- **4.1** When a kernel in the census is classed under a pattern, it can be written as that
  pattern with pieces and views, or the spec's strain list (4.16) names it.
- **4.2** `Reduce`, `Scan`: when the combine is declared, the author also declares its order
  contract (§5.1).
- **4.3** `Accumulate`: when the combine is declared, the author states its class: add, min or
  max, or a compare-exchange loop. The class fixes which atomic the device form uses.
- **4.4** `Accumulate`: when the combine is min or max on a packed word of priority and payload,
  the winner's payload is what remains. 64-bit words are supported where the backend has 64-bit
  atomic min and max; otherwise the build reports the requirement.
- **4.5** `Scatter`: when the author declares that all writers to a destination write the same
  value, races are permitted.
- **4.6** `Select`: when it filters, output order follows input order under `Stable` and `Exact`.
- **4.7** `Contract`: under `Exact` it is `Reduce` over the products of its operands, in
  `Reduce`'s shape, with the same bits on every device. Under `Stable` or `Free` a sum of
  products may take a device form (tiles), and only under `Free` one that rounds its operands
  (cooperative matrix hardware). Sum and product pairs other than add and multiply run the
  exact form. An epilogue (bias, activation) is not part of the signature yet.
- **4.8** `Fold`, `Reduce`, `Traverse`: when the piece declares itself finished, the work item
  stops reading. A workgroup form stops when every item in it has finished.
- **4.9** `Fold`, `Scan`, `Sweep`: when a direction is declared, the same piece runs forward or
  in reverse.
- **4.10** `Stencil`: when dilation or stride is declared, taps are spaced accordingly.
- **4.11** `Expand`: the piece supplies a size for each input and a write of its k-th output.
  Output goes to a flat counted list or to `Segments`.
- **4.12** `Expand`: when the capacity contract is declared (§5.2), the plan picks the matching
  implementation; the piece does not change.
- **4.13** `Sweep`: when levels come from a formula, the author supplies it. When they come from
  the data (colour groups, dependency levels), they are computed on the host in `prepare` and
  passed as `Segments`.
- **4.14** `Sweep`: when one problem instance fits a workgroup, the plan may run all levels in
  one kernel with a barrier per level; otherwise it launches once per level.
- **4.15** When a computation starts each item as its inputs arrive, with no level analysis
  (BVH bounds, ticketed triangular solves), it is written as a raw kernel (§10). This form is not
  a pattern in this spec.
- **4.16 Strain list.** About 25 census kernels may not reach hand-kernel speed as patterns:
  prefill flash attention (about 9), `SpelaHead` (4), xgboost `histTiles`, `featureScan` and
  `levelScan` (3), multi-segment mat-vecs (about 8), exact float sums (2). When one fails its
  gate, it stays a raw kernel behind the same operation interface.

## 5. Contracts

**5.1 Order.** Declared on every combine.

| Contract | Promise |
|---|---|
| `Exact` | the same bits on every device |
| `Stable` | the same bits run to run on one device |
| `Free` | no promise |

- **5.1.1** When `Exact` is declared, every implementation uses one reduction shape and the
  build rejects an implementation that cannot.
- **5.1.2** When `Stable` is declared, the plan may choose the shape per device and then keeps
  it.
- **5.1.4** `Exact` covers the order of operations, and holds bit for bit where a piece adds,
  multiplies and compares, unfused. A piece that divides or calls a transcendental (`exp`,
  `log`, `pow`, `sqrt` is to be measured) repeats on a device but is not promised the same bits
  on every device: measured, a float32 divide on Vulkan is one unit in the last place from the
  correctly rounded value, and `exp` is not specified to round alike. Such a piece is held to a
  tolerance against a host reference.
- **5.1.3** When a combine is not commutative and the destination has many writers, the author
  sorts first and uses `Fold`. `Accumulate` rejects a non-commutative combine.

**5.2 Capacity.** Declared wherever output size is not known when the kernel starts: `Expand`,
`Select` into a list, and `Keyed` builds.

| Contract | Behaviour |
|---|---|
| `Counted` | count, allocate exactly, fill. Never overflows. |
| `Retry` | write into an estimate; record true demand and a failed flag; the host grows the buffer and runs again |
| `Drop` | write into a fixed buffer; the excess is discarded and counted |

- **5.2.1** When `Counted` is declared with `Stable` or `Exact`, output placement is fixed.
- **5.2.2** When `Retry` or `Drop` is declared, placement may vary and the order contract must
  be `Free`.
- **5.2.3** When `Retry` overflows, `run` returns only after a pass that fit, and reports how
  many passes it took.
- **5.2.4** When `Drop` overflows, the count dropped is available to the caller after `run`.
- **5.2.5** The estimate, growth rule and fixed size are arguments to `prepare`.

## 6. Chains

A chain is several patterns compiled into one kernel that makes one pass over the data.

- **6.1** When patterns are chained, intermediate results stay in registers or shared memory and
  are not written to buffers.
- **6.2** When a chain ends in a `finish` stage, that stage runs once per output after the last
  pattern.
- **6.3** When a chain replaces a fused hand kernel, its values are checked against the hand
  kernel under the declared order contract.
- **6.4** When the library cannot fuse a chain on a device, the build says so and names the
  stage; it does not fall back silently to separate launches.

## 7. Operations, plans and counted lists

An operation is a named chain. It is called in two steps.

```
Plan p #= op.prepare(device, shape);
p.run(stream, args…);
```

- **7.1** When `prepare` runs, it selects the implementation for the device, repacks data the
  views require, computes host-side inputs (levels, colours), and tunes among candidates.
- **7.2** When `run` executes, no selection or tuning happens.
- **7.3** When the same operation is prepared for two devices, the two plans give results that
  agree under the declared order contract.
- **7.4** When no implementation fits a device, `prepare` falls back to the compiler's virtual
  wave form and reports that it did.
- **7.5** A `Worklist<T>` is a buffer whose length lives on the device. When `Expand` or `Select`
  produces one, any pattern can take it as its domain.
- **7.6** When a pattern's domain is a `Worklist`, the plan sizes the launch by one of: a host
  read of the count; a launch at capacity where items past the count exit; indirect dispatch
  where the backend has it. The default is the host read.
- **7.7** When `Expand` or `Select` routes outputs by a key, it fills one `Worklist` per key.
- **7.8** When a computation repeats to convergence, the caller loops over `run` and reads the
  condition; the plan is not prepared again.

## 8. Implementations

Each pattern has, written once in the library:

| Form | For |
|---|---|
| cpu rows | the cpu: one work item owns whole rows, sums held in registers |
| GPU wave, width W | GPUs: W is a template argument, with members for 32 and 64 |
| GPU tile | GPUs where a workgroup stages data in shared memory or uses cooperative matrices |
| virtual wave | any device, through the compiler; the fallback |

- **8.1** When a device reports a wave width of 32 or 64, the plan selects the member built for
  it; no kernel declares a width in application code.
- **8.2** When a pattern has several tile shapes, they are members of a `TileFamily` and the
  tuner chooses, as kernel drivers do today.
- **8.3** When the cpu runs a pattern, it runs the cpu form, never a GPU-shaped form through the
  software tile.
- **8.4** When a backend is added, each pattern needs its forms checked on it once; pieces and
  application code do not change.

## 9. Library algorithms and pieces

Built from the patterns and shipped with them: `Sort`, `Fft`, `Partition` (existing); `Random`
(counter-based streams); `Merge` and set operations; `Unique`, run-length encode, segmented scan;
`RadixSelect`; `BuildBvh` and `BuildOctree`; alias-table and cumulative-distribution builds.

- **9.1** When `Random` is asked for draw d of element e under a seed, it returns the same value
  on every device and keeps no state.
- **9.2** When a library algorithm contains a raw kernel (the bounds climb in `BuildBvh`), that
  kernel is internal and the algorithm's interface is device-neutral.

## 10. Raw kernels

- **10.1** When a kernel cannot be expressed or fails its gate, it is wrapped as an operation
  with the same `prepare` and `run`, so application code does not depend on which it is.
- **10.2** When a raw kernel serves only some devices, `prepare` on another device reports that
  no form exists.

## 11. Backward passes

- **11.1** When a pattern is differentiated, its backward form is expressible with patterns in
  this set: `Gather` ↔ `Accumulate`, `Sampled` read ↔ deposit, `Fold` ↔ reverse `Fold`,
  `Reduce` ↔ `Map`, `Expand` ↔ `Reduce` over `Segments`.
- **11.2** This spec does not provide automatic differentiation. It requires only that no
  addition breaks 11.1.

## 12. Acceptance

- **12.1** When a pattern form replaces a hand kernel, a test compares values on every backend
  the hand kernel ran on, under its order contract.
- **12.2** When a pattern form replaces a hand kernel, its speed is within the gate set in the
  plan for that pattern (kernel drivers used 5% on the cpu and 2% on the GPU).
- **12.3** cajeta-llm and xgboost are the acceptance applications for the first eleven patterns:
  model benches and logits KL for llm, exact agreement for xgboost.
- **12.4** A small path tracer and a Gaussian splatting renderer are the acceptance applications
  for `Expand`, `Worklist`, `Sampled` and the packed-key winner.
- **12.5** When a hand kernel is removed, its twin count in the census drops and the census is
  re-run at each milestone.

## 13. Open decisions

- **13.1 Arrival-gated sweeps (4.15).** Left as raw kernels in this spec. The device layer
  already has what they need (atomics that return the old value, acquire and release ordering,
  fences), and llm's ticket kernels use the idiom. Promoting them to a third form of `Sweep` is
  open until a second application needs it.
- **13.2 64-bit atomics on NVIDIA.** Documented as native; no device test in the tree covers
  it. To be run when Phoenix is available.

## 14. Decisions taken

- **14.0** Approved with the spec, 2026-12-15: one spec with a phased plan (not chosen: two
  specs, the eleven patterns first); the library lives in cajeta-ml's kernels library beside the
  drivers and tuner (not chosen: a new repository; the cajeta runtime, which the release hold
  blocks).

- **14.1** Names stay ours (`Expand`, `Scan`, `Accumulate`, `Select`). ONNX, SYCL, Thrust and
  Futhark are not our systems; their equivalents are a documentation cross-reference. Not
  chosen: renaming the two that collide, or adopting standard names throughout.
- **14.2** Contracts are marker classes passed as type arguments, because templates do not take
  enum constants.
- **14.3** No device-side `Repeat`, no device-side colouring or level analysis, and no ordered
  combine on `Reduce` or `Scan`. Each was proposed and withdrawn after verification against
  published source.
