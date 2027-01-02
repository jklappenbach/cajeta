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
| `Axis` | the elements along one axis of a dense block, one run per position on the other axes |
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
- **3.9** When `Reduce` reads through `Axis` over a block of outer x axis x inner elements, output
  (o, j) is the reduction over k of the element at (o, k, j), under the same order contract as
  over `Rows`. (Approved by Julian 2026-12-23.)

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

**Approved 2026-12-26, Julian (plan 10.2.1.7 and 10.2.1.9).** An optimizer
step updates a parameter and its state in one pass, and dropout writes its output and its mask.
`Map` writes one output, so neither fits. `Update` is the pattern for them, and a user's own
optimizer is one piece.

- **4.17** `Update`: when the piece declares up to three states, element i of the target and of
  each state is read, passed to the piece with the matching input, and written back in place.
  The piece gives all the new values at once, as a chain's stage does (6.5).
- **4.18** `Update`: when a run is given up to four tensors, one launch updates them all, each
  with its own per-tensor numbers. The bits are those of one launch a tensor.
- **4.19** `Update`: when a run binds a scale held on the device, every input is multiplied by
  it, and a scale of 0 leaves the target and the states unchanged.
- **4.20** Copy, fill and dtype conversion stay plain operations of the library. Each is one
  kernel already, with no hand twins for a pattern to replace.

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

**Chains over cells (approved 2026-12-25, Julian; plan 10.2.1.5).** A row chain today
reads one operand. ml's row kernels read up to three operands at an element, values bound a
column (a weight, a bias), values bound a row (a saved mean, a target), keep up to three sums in
one pass, and some write a value a row. A cell is what a stage sees at one element: the
operands' values there and the bound column and row values.

- **6.5** When a chain declares several operands of one shape, each stage's lift and the finish
  receive all their values at the element.
- **6.6** When a chain binds a value a column, a value a row or one value for the run, each
  stage and the finish receive it with the cell.
- **6.7** A stage says how many operands, column values and row values it reads, as an epilogue
  does (17.9.5). What no stage reads is not loaded and is not passed to the run.
- **6.8** When a reduce stage keeps several partials, they are reduced in the same pass under
  one order contract, and the stages after it see all of them.
- **6.9** When a chain declares row outputs, the finish writes one or more values a row to each,
  with or without the output an element.
- **6.10** When a chain has no reduce stage, the finish runs once an element with the cell: a
  map with bound column and row values.
- **6.11** A chain over cells reads through `Rows`, and through `Axis` with a run as the row.
- **6.12** A cell holds at most three operands, two column values and two row values, and a
  stage keeps at most four partials. Past that the build refuses the chain naming the limit.
- **6.13** Each of ml's row kernels is one chain over cells and passes 6.3: the L2 row VJP,
  layer norm with its saved statistics and its input VJP, the softmax VJP, cross-entropy rows
  and their VJP, the cosine rows and their VJP, the mean of rows, the max VJP along an axis.
- **6.14** `RowChain` and `RowChain2` keep compiling with their one-value pieces: a chain over
  one operand is a chain over cells of one operand and gives the same bits.

**Amendments to 6.6, 6.9, 6.10 and 6.12 (approved 2026-12-25, Julian; plan 10.2.1.5.5 and
10.2.1.5.6).**

- **6.6a** When a chain binds one value for the run, it is a host float32 or a one-element
  device buffer. The cross-entropy VJP's cotangent is the second: reading it back to pass it
  as a number would stop the stream.
- **6.9a** When a chain declares row outputs, a row stage of its own gives them, once a row. It
  sees the reduce stages' results and the bound row values, and it may read the operands at one
  place in the row that it names, as the cross-entropy loss reads its target's logit.
- **6.10a** When a chain has no reduce stage, an entry stage takes its place: once a row, or
  once an element where that is the faster form, it turns the bound row values and the run's
  value into at most four results, and the finish receives them with each cell.
- **6.12a** When an entry stage reads row values, each of its two row buffers may hold up to
  four values a row. The cosine VJP reads a cotangent and three saved values. The other limits
  of 6.12 stand.

**Approved 2026-12-26, Julian (plan 10.2.1.5.7.1 and 10.2.1.6).** Two
kernels of ml do not fit the chain above. The max VJP writes the cotangent at the first element
equal to the run's largest: as a chain it reads the run twice, once to find the place and once to
write, and trails the hand kernel's one pass by up to 1.27 on a GPU and 4 on the cpu. Batch
norm's row is a channel of an n x c x hw block, which no view reaches.

- **6.15** When a chain has no reduce stage, its finish may carry up to four partials along the
  row. It receives them with each cell, in element order, and gives them back with the value.
  Such a row runs in one lane and is not split.
- **6.16** When a chain reads through `Channels` over a block of n x c x hw elements, row j is
  the n x hw elements of channel j in storage order, under the same order contract as `Rows`.
- **6.17** When a chain of two reduce stages splits a long row, each slice runs both stages on
  its own elements, and the second stage's `join` merges two slices' results given how many
  elements each covers. A second stage without a `join` is not split.

**Amendments to 6.7 and 6.14 (approved 2026-12-26, Julian; plan 10.2.1.5.9).** `RowChain` and
`RowChain2` as fronts over chains over cells keep every bit but one form's: on a cpu the
two-stage row chain (softmax) joins 16 lane partials where it joined in element order. Its
last bits change on a cpu, inside `Stable`, which has always allowed a device its own shape.
Measured on proton against today's chain: 0.46 to 0.63 of the time at seven of eight shapes,
1.09 at 4096x10.

- **6.7a** A two-stage chain's finish says whether it `rests`: 1 when the second stage's lifts
  may wait in the output for it, so an expensive lift runs once an element. Such a chain's
  output is not one of its operands, unless the finish ignores the cell. A finish that answers
  0 gets each lift computed again and may write over an operand.
- **6.14a** When `RowChain2` runs on a cpu, its bits are those of a chain over cells, not those
  of the in-order join it had. On a GPU, and for `RowChain` everywhere, the bits do not change.

**Approved 2026-12-26, Julian (plan 10.2.1.6).** 6.16 and 6.17 cover batch
norm's statistics and parameter gradients. Its other two kernels do not fit: the normalise reads
gamma, beta, the mean and the variance of a channel from four buffers and writes both the output
and the normalised input the gradient needs; the input gradient reads gamma, 1/std and the two
parameter gradients, again four buffers. An entry stage reads two and a map writes one output.

- **6.10b** When a map over cells gives a second value an element, both are written in the one
  launch, the second to a buffer of the first's shape. Such a map may also save one value a row
  (6.9), as batch norm saves 1/std a channel.
- **6.12b** An entry stage reads at most four row buffers. With three or four, each holds one
  value a row, since the stage sees a row's values as two groups of four. Its results are still
  at most four, and the other limits of 6.12 and 6.12a stand.
- **6.16a** A map over cells reads through `Channels` as a chain does.

A stage is written against the cell, not against buffers. The layer norm input VJP, with the
cell (g, x), the column value w and the row values (mean, 1/std):

```cajeta
public final class LayerBackSums {                     // reduce stage: sum dxh, sum dxh xhat
    @Device public static uint32 operands() { return 2; }
    @Device public static uint32 columns() { return 1; }
    @Device public static uint32 rowValues() { return 2; }
    @Device public static uint32 partials() { return 2; }
    @Device public static Vector<float32,4> identity() { return Cells.zero(); }
    @Device public static Vector<float32,4> lift(Vector<float32,4> cell, Vector<float32,4> bound, int64 i) {
        float32 dxh = cell.x * bound.x;
        return Cells.of(dxh, dxh * ((cell.y - bound.z) * bound.w));
    }
    @Device public static Vector<float32,4> combine(Vector<float32,4> a, Vector<float32,4> b) { return a + b; }
}
CellChain<reduce: LayerBackSums, map: LayerBackOut> back;
```

`cell` holds the operands in the order the run takes them, `bound` holds the column values in
x and y and the row values in z and w, and `i` is the element's place in its row.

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
- **14.4** 2026-12-17: attention and the windowed operations are named operations (§15), specified
  before the verbs already built are reworked. Scope chosen: batched decode, the decode epilogue
  and prep, convolution gradients and pooling, and groups, per-axis geometry and optional bias.
  Not chosen: reworking the verbs before the spec; committing the interim verbs first;
  analysis only. The work comes before the language work of plan Unit 9a (not chosen: after
  it; attention before and convolution after).
- **14.5** 2026-12-17: `PerRow` takes host arrays and the plan builds the device table with its
  split counts (15.1.6, 15.1.10). Not chosen: a device table whose split column the plan fills
  with a kernel; a device table with the caller's split counts. The float16 output views are
  plain rows and the slot-major layout (15.1.13). Not chosen: slot-major only; plain rows only.
- **14.6** 2026-12-17: one method serves every LLM's prefill as a decoder-layer operation (15.3),
  specified now and built after plan Unit 9d. Not chosen: the attention block only (prep and
  attend fused); the whole model step (embedding to logits); building it after Unit 9f; writing
  the spec after 9c and 9d.
- **14.7** 2026-12-21: §16 approved as drafted. A pattern reads its piece's accumulator type from
  what `identity()` returns (16.6). Not chosen: a type declared in the piece; keeping
  `ReduceKeyed`. A lambda or literal piece's kernel is named by its class, method and ordinal,
  or by `name:` (16.14). Not chosen: an explicit name required; a content hash. Not chosen for
  scope: template arguments only; holding for revision.
- **14.8** 2026-12-21: the patterns' view parameter is named `layout` (16.5), since `view` is a
  reserved word. Not chosen: `over`; keeping `view` by relaxing the keyword.
- **14.9** 2026-12-21: a pattern declares its piece's functions with a `@Shape` interface named as
  the parameter's bound (16.18 to 16.21). Not chosen: no shape, with types written in the
  literal, no defaults and a second kernel for each `of`. Captured scalars reach the kernel in
  the piece, passed by value (16.22 to 16.25), copied when the literal is evaluated (16.11
  reworded). Not chosen: four fixed float32 slots on each `of` kernel; no captures in Unit 9a.

## 15. Named operations: attention, windowed operations and the decoder layer

Approved by Julian 2026-12-17 ("Approve"). Opened by Julian ("Could convolve and attention be verbs?",
then "analyze the prefill executed by the different models to find ways to parameterize and
develop an API. Same thing with convolution, and attention."). Evidence: two surveys of the
same day, of cajeta-llm's attention routes (branch `cpu-kernel-split`) and of every convolution
and pooling kernel and caller in cajeta-ml.

A named operation is a plan with a fixed meaning and typed arguments, reached from `Patterns`.
Its definition is a pattern over pieces; its speed comes from device forms the plan selects.

- **15.0.1** When a named operation is prepared, the plan can say which kernel it will run and
  whether that kernel is the definition form, so a caller can tell a tuned route from a slow one.
- **15.0.2** When an argument is outside what the operation supports, `prepare` or `run` refuses
  with an error that names the argument and the supported values.
- **15.0.3** Arguments that describe the problem are typed values built by a named factory. No
  operation takes a positional table of numbers.

### 15.1 Attention

For each query row and query head, the output is the sum over the row's positions of the value
row weighted by the softmax of `scale` times the dot product of the query with the key row. The
cache is float16 key and value planes of `nKv * headSize` a row, in pages of 64 rows behind a
page table. Queries and outputs are float32, `rows * nH * headSize`.

What the survey found to vary: head size (128 for Llama 3.1, Qwen 3 and Mixtral, 256 for
Gemma 3), query heads per kv head (1, 2, 4, 8), the scale (Gemma has its own), a sliding window
on Gemma's local layers, and the range of positions a row reads. Prefill, decode and batched
decode differ only in that range. No model uses a mask buffer, a soft cap, cross attention or a
non-causal range.

```
AttentionPlan a #= Patterns.attend<Free>(Heads.of(nH, nKv, headSize, scale));
a.cache(keys, values, pages);
a.run(s, out, q, Causal.of(rows, pgBase, startPos, window));   // prefill
a.run(s, out, q, Span.of(rows, pgBase, from, count));          // decode at rows = 1
a.run(s, out, q, PerRow.of(pgBases, lasts, rows, window));      // batched decode
```

**Shape**
- **15.1.1** `Heads.of(nH, nKv, headSize, scale)` states the model's constants. When `nKv` does
  not divide `nH`, it is refused.
- **15.1.2** When the head size is one the library has no tuned form for, the definition form
  runs and 15.0.1 reports it. Tuned forms exist at 128 and 256.
- **15.1.3** When the ratio `nH / nKv` is one no tuned form serves, the definition form runs.

**Ranges**
- **15.1.4** `Causal`: row `r` reads positions 0 to `startPos + r`, or the last `window` of them
  when `window` is not 0.
- **15.1.5** `Span`: every row reads positions `from` to `from + count - 1`. With one row this
  is decode. With several rows it is attention with no causal order.
- **15.1.6** `PerRow`: row `r` reads from page-table base `pgBases[r]` up to position
  `lasts[r]`, or the last `window` of those positions, so several sequences decode in one
  launch. The caller gives host arrays. The plan builds the device table with its own split
  counts on first use and keeps it on the range, so every layer of a step shares one upload.
- **15.1.7** When a ring cache is used (a windowed layer), the caller's page table expresses
  the ring; the operation reads positions through the table and does not know.
- **15.1.8** When two ranges describe the same positions for a row (a `Span` of one row and the
  matching `Causal` row), the two results agree within the bound of 15.1.12.

**Forms and choices**
- **15.1.9** The definition is `Fold` over bound buffers: one work item a (row, head), one
  position a step, the online softmax. It serves any head size, ratio and range.
- **15.1.10** When decode splits a row's positions into runs folded apart and joined, the
  number of runs is the plan's choice from the device and the count. It is not an argument.
- **15.1.11** The order contract is a type argument. Under `Stable` only forms that keep the
  operands at their stored precision run. Under `Free` forms that round the query and the
  weights to float16 (cooperative matrix tiles) may run.
- **15.1.12** `Exact` is not offered: the fold calls `exp` (5.1.4). Results repeat on a device
  and are within 1e-4 of float64 softmax attention under `Stable`, 5e-3 under `Free`.

**Output**
- **15.1.13** When the output is declared as a view (`Q8k` for a quantized activation, `F16`
  for float16 rows, `F16Slots` for the slot-major float16 layout the float16 column GEMM
  reads), the last step writes that view directly, with no float32 pass between.
- **15.1.14** When a caller wants decode's partials unjoined, the plan gives them in the layout
  the join reads. This is the interface the hand drivers have today.

**Preparing queries and keys**
```
PrepPlan p #= Patterns.attendPrep(Heads.of(...), Rotary.of(invFreq));
p.norm(qWeight, kWeight, eps, Norm.PLAIN);        // optional; or Norm.ZERO_CENTERED
p.run(s, q, k, v, cacheKeys, cacheValues, pages, At.from(pgBase, startPos, rows));
```
- **15.1.15** Prep takes float32 query, key and value rows and leaves the query rotated in
  place and the keys and values in the cache as float16 at the rows' positions.
- **15.1.16** When norm weights are given, queries and keys are RMS-normalized per head before
  rotation.
- **15.1.17** Rotation is the half-split pairing by a per-layer inverse-frequency buffer and
  each row's absolute position. Positions come from a start and a row count, or a table for
  several sequences.

**Not provided, and how each would arrive**
- **15.1.18** A soft cap or an additive bias on the score: a score piece. The definition form
  takes one today (`Dot`); tuned forms exist for `Dot` only.
- **15.1.19** Cross attention: a `Span` over another sequence's cache. No tuned form.
- **15.1.20** A mask buffer, head sizes above 256 on tuned forms, and caches that are not
  float16 are out of scope.

### 15.2 Windowed operations: convolution and pooling

Each output position reads a window of its input: `kh` by `kw` taps, `dilation` apart, the
window moved `stride` an output, the input padded by `pad` zeros a side. Convolution sums input
times weight over the window and the input channels of the output's group and adds a bias.
Pooling combines the window's values of one plane. Tensors are float32, `(n, channels, h, w)`.

What the survey found: one 2-D convolution with a single stride and pad for both axes, a
required bias, no groups, no dilation in the tuned kernels, pooling by max, average and
adaptive average, and gradient kernels that the pattern forms do not reach. Every caller today
is a 3x3 or 5x5 convolution with small pools. Pretrained image backbones add 7x7 stride 2, 1x1,
convolution without a bias, depthwise convolution and global average pooling.

```
Window g #= Window.of(kh, kw);
g.stride(sh, sw);  g.pad(ph, pw);  g.dilate(dh, dw);
ConvPlan<float32> c #= Patterns.conv<Stable>(g, inCh, outCh, groups);
c.forward(s, y, x, w, b, n, h, wd);
c.backInput(s, dx, dy, w, n, h, wd);
c.backWeight(s, dw, x, dy, n, h, wd);
c.backBias(s, db, dy, n, h, wd);
PoolPlan<float32> p #= Patterns.maxPool(g);
p.forward(s, y, x, planes, h, wd);
p.forwardArg(s, y, arg, x, planes, h, wd);
p.back(s, dx, dy, arg, planes, h, wd);
```

**Window**
- **15.2.1** `Window` holds the taps, stride, padding and dilation of each axis. Stride and
  dilation default to 1 and padding to 0.
- **15.2.2** The window computes the output extent from the input extent. A caller does not
  pass output sizes. When the window does not fit the padded input, it is refused.
- **15.2.3** A 1-D operation is a window of height 1 over an input of height 1.
- **15.2.4** Padding is zeros. Other padding modes and 3-D windows are out of scope.

**Convolution**
- **15.2.5** `groups` divides the input and output channels; output channel `o` reads the input
  channels of its group. `groups` equal to both channel counts is depthwise.
- **15.2.6** When the bias is null, none is added.
- **15.2.7** Under `Exact` the definition form runs: one work item an output, taps in a fixed
  order, products added unfused, the same bits on every device and the host.
- **15.2.8** Under `Stable` or `Free` the plan picks by shape: depthwise runs a per-plane form;
  small windows run the tiled form; the rest run the direct form. A 1x1 window of stride 1 and
  a window whose stride equals its taps with no padding (a patch embedding) can also run as
  `Contract` on the tuned GEMM; for these the plan times the GEMM route against the shape's
  form at a problem's first run and keeps the faster. (Amended 2026-12-21, Julian: the GEMM
  route measured 0.47 to 0.92 of `nn/Conv` on patch windows and single images, and 1.5 to 2.0
  times slower on batched 1x1 at 32x32 and 56x56 on the GPUs.)
- **15.2.9** `backInput` gives the gradient of the input from the gradient of the output. It is
  also transposed convolution's forward pass.
- **15.2.10** `backWeight` and `backBias` give the weight and bias gradients. Each repeats on a
  device: partial sums are joined in a fixed order.
- **15.2.11** When a gradient form does not exist on a device for a shape (the 3x3 workgroup
  form on Vulkan), another form runs. No shape is refused for the device it is on.

**Pooling**
- **15.2.12** `maxPool` skips padding taps. `forwardArg` also writes each output's winning input
  position as an int32, and `back` routes the gradient to it.
- **15.2.13** `avgPool(g, includePad)` divides by the whole window, or by the taps inside the
  input when `includePad` is false.
- **15.2.14** `adaptiveAvgPool(oh, ow)` and `adaptiveMaxPool(oh, ow)` take an output size; each
  window's bounds follow from it. An output of 1x1 is global pooling.
- **15.2.15** Pooling is `Stencil` with a window piece. A caller's own window piece runs through
  the same plan, forward only.

**Limits**
- **15.2.16** A tensor has fewer than 2^32 elements; a larger one is refused by name.
- **15.2.17** An activation or normalization fused into convolution is not part of the
  signature (4.7 holds here as well). float16 and quantized convolution are out of scope.

### 15.3 Decoder layer

Approved by Julian 2026-12-17 ("Approve"), opened by Julian ("Can we come up with a prefill api
method that serves all LLMs?"; scope "Decoder layer", built after plan Unit 9d). Evidence: cajeta-llm main's
`ModelConfig` and its step function, which runs a prefill chunk and a decode token through one
forward path.

Every family llm runs (Llama 3.1, Qwen 3, Mixtral, Gemma 3, BitNet) has the same layer: RMS
norm, the query, key and value projections, query and key preparation (15.1.15), attention
(15.1), the output projection and the residual add, then RMS norm, the feed-forward and the
residual add. They differ only in these settings:

| Setting | Values seen |
|---|---|
| RMS norm form | `x·w` (Llama, Qwen, Mixtral); `x·(1+w)` (Gemma) |
| Norms a block | two; four, before and after each sublayer (Gemma 3) |
| Query and key norm before rotation | Qwen 3, Gemma 3 |
| Sub-norms before the output and down projections | BitNet |
| Rotation frequencies | a base; llama3 per-dimension factors; a second base on local layers (Gemma 3) |
| Window | none; on local layers (Gemma 3) |
| Query scale | `1/sqrt(headSize)`; `query_pre_attn_scalar` (Gemma) |
| Feed-forward | SwiGLU; GeGLU with tanh GELU (Gemma); mixture of experts (Mixtral, Qwen MoE) |

```
Decoder d #= Decoder.of(Heads.of(nH, nKv, headSize, scale), hidden, ffn)
    .norm(eps, Norm.ZERO_CENTERED).fourNorm().qkNorm()
    .rope(Rotary.of(invFreq)).window(1024)
    .ffn(Glu.GELU_TANH);                                  // or .moe(Experts.of(...))
LayerPlan p #= Patterns.decoderLayer<Free>(d);
p.run(s, x, layer, cache, At.from(pgBase, startPos, rows));   // prefill
p.run(s, x, layer, cache, At.from(pgBase, pos, 1));           // decode
p.run(s, x, layer, cache, At.rows(pgBases, positions, n));    // batched decode
```

**Settings**
- **15.3.1** `Decoder.of(heads, hidden, ffn)` states the layer's sizes. With no other setting
  the layer is Llama's: `x·w` norms, two of them, no query and key norm, SwiGLU, no window.
- **15.3.2** `norm(eps, form)`: `Norm.PLAIN` (`x·w`) or `Norm.ZERO_CENTERED` (`x·(1+w)`), for
  every norm of the layer.
- **15.3.3** `qkNorm()`: queries and keys are RMS-normalized per head before rotation
  (15.1.16).
- **15.3.4** `fourNorm()`: each sublayer's output is normalized before it is added to the
  residual stream.
- **15.3.5** `subNorm()`: the attention output is normalized before the output projection, and
  the feed-forward's inner activation before the down projection.
- **15.3.6** `rope(Rotary.of(invFreq))` and `window(w)` hold for the layers the `Decoder`
  describes. A model whose layers alternate (Gemma 3's local and global) builds one `Decoder`
  and one plan for each kind; the inverse-frequency buffer carries any per-dimension factors.
- **15.3.7** The query scale is the scale `Heads` carries.
- **15.3.8** `ffn(Glu.SILU)` or `ffn(Glu.GELU_TANH)`: the output is `down(act(gate(x)) * up(x))`.
- **15.3.9** `moe(Experts.of(count, used, width))`: a router projection scores the experts for
  each row; the top `used` run, each a GLU of `width`, and their outputs are summed by their
  router weights. `gating(SOFTMAX)` or `gating(SIGMOID)`, `normTopk()` (the chosen weights
  renormalized to sum to one), `scale(s)` and `shared(width)` (an expert every row runs) are the
  router's settings.
- **15.3.9a** (added and approved 2026-12-22, Julian) `shared(width).sharedGate()`: the shared
  expert's output is scaled a row by the sigmoid of the row's product with a `hidden`-long
  vector, given with the layer's weights (Qwen1.5-MoE).
- **15.3.9b** (added and approved 2026-12-22, Julian) `biases()`: the query, key and value
  projections each add a bias, given with the layer's weights (Qwen 2, Qwen1.5-MoE).
- **15.3.10** When a setting is outside what the layer supports, the plan refuses and names it
  (15.0.2).

**Run**
- **15.3.11** `run(s, x, layer, cache, at)`: `x` is rows of the float32 residual stream, updated
  in place; the rows' keys and values land in the cache (15.1.15). One plan serves every layer of
  its kind: the layer's weights and cache are arguments, borrowed for the run.
- **15.3.11a** `run(s, x, layer, cache, at, nextNorm)` names the next layer's attention-norm
  weights: where the layer's last step can, it also writes the next layer's normalized row and its
  pack, and the next run on the same residual with those weights does not norm again. Without
  the hint every run norms its own input. (Decision 2026-12-20, Julian: "Next-layer hint".)
- **15.3.12** `At.from(pgBase, startPos, rows)` is prefill: row `r` is at position
  `startPos + r` and attends causally (15.1.4). With one row it is decode. `At.rows(pgBases,
  positions, n)` is one row for each of `n` sequences: batched decode (15.1.6).
- **15.3.13** `layer` holds each projection's weight as any operand `Contract` takes (float16 or
  a block format) and the norm weights as float32.
- **15.3.14** The order contract is a type argument. Under `Free` the plan may round the
  activations to q8_K or float16 where the weight's route calls for it, as llm's routes do.
  Under `Stable` the activations stay float32. A form that rounds to float16 is right only
  while its operands are inside float16's range, 65,504 in magnitude: a value past it rounds
  to infinity and so does the result (17.3.2). Decided with Julian 2027-01-02; not chosen: a
  launch that raises when a packed row passes the range, and keeping the rounding members out
  of the plans.
- **15.3.15** The plan lists the kernel each step runs and marks the steps that run a
  definition form (15.0.1).

**Not provided, and how each would arrive**
- **15.3.16** The embedding gather and scale, the final norm, the logits and sampling stay with
  the caller: a `Gather`, a norm and a `Contract`.
- **15.3.17** Several sequences of several rows each (batched prefill): an `At` over a table of
  runs, when a caller needs it.
- **15.3.18** Soft caps on scores or logits (Gemma 2) and parallel attention and feed-forward
  blocks: a setting each, when a model that needs it is supported. Projection biases are 15.3.9b.

### 15.4 Acceptance

- **15.4.1** Each tuned route equals the definition form within its contract's bound on the
  cpu, AMD and Vulkan, for every range (15.1) and every route of 15.2.8.
- **15.4.2** Each route is within the plan's gate of the hand kernel it stands for: llm's
  attention kernels through ml's drivers, and ml's `nn` convolution and pooling kernels.
- **15.4.3** cajeta-ml's autograd operations for convolution and pooling run through these
  plans on a branch, with its tests and benches unchanged.
- **15.4.4** cajeta-llm's prefill, decode and batched decode run through `attend` and
  `attendPrep` on a branch, held to logits KL and the model benches. Nothing reaches llm's main
  while the release hold stands.
- **15.4.5** For each family in 15.3, one layer through `decoderLayer` equals llm's layer on the
  same weights within the order contract's bound, and llm's forward pass through it on a branch
  holds logits KL and the model benches.

## 16. Pattern spelling in the language (approved 2026-12-21; plan Unit 9a)

A pattern today is spelled by position with every argument present
(`Reduce<Sum, Rows, Exact, float32>`), a keyed reduce is a second class (`ReduceKeyed`) because
the pattern cannot read its piece's accumulator type, and a one-line piece needs a class. This
section is compiler work on cajeta main. What the language carries today, probed 2026-12-21: no
defaulted template parameter and no named template argument (both are syntax errors); a lambda
is a closure record passed as an opaque pointer and called indirectly, so a pattern cannot see
a lambda's body through a function-typed parameter.

```
Reduce<piece: Sum, order: Exact> r;                    // layout Rows, element float32
Reduce<piece: ArgMaxKey, order: Stable> k;             // the int64 form, no ReduceKeyed
MapPlan<float32> sq #= Map.of((v) -> v * v);
MapPlan<float32> ax #= Map.of((v) -> v * a + b);       // a and b arrive as kernel arguments
ReducePlan<float32> mx #= Reduce.of<order: Stable>(piece {
    identity() => -3.4e38f;
    combine(a, b) => a > b ? a : b;
});
```

**Template arguments**
- **16.1** A class or method template parameter may declare a default
  (`class Reduce<piece, layout = Rows, order = Stable, element = float32>`). Parameters with
  defaults follow those without. When an argument is omitted, its default is used.
- **16.2** A template argument may be given by its parameter's name (`piece: Sum`). Positional
  arguments come first; named ones follow in any order.
- **16.3** When two spellings give the same arguments, they are the same type: one
  instantiation, one registered kernel name.
- **16.4** When a name is unknown, is given twice, or names a parameter a positional argument
  already filled, the build refuses it naming the template and the argument.
- **16.5** The pattern classes' parameters are renamed to words (`piece`, `layout`, `order`,
  `element`, and for `Contract` `left`, `right`, `pair`); the positional spellings in the tree
  keep compiling. The view parameter is `layout` because `view` is a reserved word.

**Piece-declared types**
- **16.6** A pattern reads its piece's accumulator type from the piece: the type `identity()`
  returns, spelled `typeof(piece.identity())`. `Reduce<piece: ArgMaxKey>` builds the int64 form,
  and `ReduceKeyed` is removed.
- **16.7** When a piece's functions disagree on the accumulator type (`identity` returns one
  type and `combine` takes another), the build refuses it naming the piece and both types.

**Piece literals and lambda pieces**
- **16.8** A piece literal (`piece { name(params) => expr; ... }`) is a piece class written in
  place: the same functions a piece class for that pattern gives, each an expression. It builds
  the kernel the equivalent class builds, with the same bits.
- **16.9** A pattern whose piece is one function takes a lambda where it is created
  (`Map.of((v) -> v * v)`). It builds the kernel the equivalent piece class builds, with the
  same bits. Parameter types come from the pattern's element type.
- **16.10** A lambda piece is a literal at the call. When a function-typed variable or parameter
  is passed, the build refuses it: the pattern cannot see its body.
- **16.11** When a lambda or a piece literal reads a scalar local of the enclosing method, the
  value arrives as a kernel argument. It is copied when the literal is evaluated, as the
  language's lambdas capture a primitive. Two evaluations with different values use one kernel.
- **16.12** When a lambda or piece literal reads anything else of its surroundings (an object,
  an array, a buffer, a field through `this`), the build refuses it naming what was read.
  Captured buffers stay deferred (plan, 2026-12-16).
- **16.13** A lambda or literal piece obeys 2.2: a device feature named inside it is refused as
  in a piece class.

**Names and contracts**
- **16.14** A kernel built from a lambda or a piece literal has a registered name that does not
  change when unrelated code moves: the enclosing class and method and the literal's ordinal in
  that method (`Stats_variance_piece1`), or the name given with `name:`
  (`Map.of(name: "square", (v) -> v * v)`). Two literals given one name are refused.
- **16.15** The order and commutativity refusals (5.x) fire from named arguments as from
  positional ones, and for a piece literal from the functions it gives: a literal with no
  `commutative()` under a pattern that needs one is refused naming the literal's position.

**Limits**
- **16.16** No general closure runs on a device: a lambda piece is an expression (or block) over
  its parameters and captured scalars. Recursion, allocation and calls to methods that are not
  `@Device` are refused as in a piece class.
- **16.17** The IDE plugin's parser takes the new syntax in the same change; a file that uses it
  must not show as an error in the editor.

**Declaring a piece's functions** (Julian 2026-12-21, 14.9)

```
@Shape
public interface ReducePiece<E> {
    E identity();
    E lift(E v, int64 i) { return v; }
    E combine(E a, E b);
    int32 commutative();
}
public final class Reduce<piece extends ReducePiece<element>, layout = Rows, order = Stable,
                          element = float32> {
    public static #SegmentPlan<element, typeof(piece.identity())> of(piece p) { ... }
}
```

- **16.18** A pattern names the functions its piece gives with a `@Shape` interface as the bound
  of its piece parameter. A function with no body comes from the piece; a function with a body
  is the default a literal takes when it leaves that function out.
- **16.19** A `@Shape` bound is met by a class's static `@Device` functions, not by
  `implements`. The piece classes in the tree compile unchanged.
- **16.20** A piece literal's functions take their parameter and result types from the shape's
  function of the same name. A function the shape does not name is refused naming the literal
  and the shape. A function the literal leaves out that has no default is absent from the made
  class, and the pattern refuses it where it needs it, as it refuses a piece class.
- **16.21** A lambda is the shape's one function with no body. Its parameters are that
  function's leading parameters. When the shape has more than one such function the lambda is
  refused, naming the pattern and the functions a literal must give.

**Captured values**

- **16.22** The class made from a lambda or a literal keeps each captured scalar as a field, and
  a pattern's `of` holds the piece it was given.
- **16.23** A kernel may take a piece as an argument: a final class whose fields are all
  scalars is passed by value. A class with no fields is accepted and adds nothing to the
  kernel, so a kernel that takes its piece keeps its bits for the pieces in the tree.
- **16.24** A `@Device` method of such a class may be an instance method and read the fields. A
  kernel calls it on its piece argument (`p.apply(v, c)`); a static function called the same way
  is the same call as today.
- **16.25** Patterns take their piece kernel by kernel: `Map`, `Map2`, `Select` and `Reduce`
  first. A capturing literal under a pattern whose kernel does not take its piece is refused
  naming the pattern and the captured names.
- **16.26** (added 2026-12-22 while building 16.25; approved 2026-12-22, Julian) A piece may hold another
  piece as a field when the held class is final: its fields go by value inside the holder's,
  and one with no fields adds nothing. `Select` and `Reduce` reach their piece through wrapper
  pieces (`Kept`, `Join`), which carry it this way. An ordinary class that holds a class is
  still refused as a kernel argument.
- **16.27** (added 2026-12-22 while building 16.7; approved 2026-12-22, Julian) In a kernel, a value given
  to a piece's function and the value the function returns are already the type the function
  names: nothing is converted between them, a literal constant excepted. This is how 16.7 is
  refused, and the refusal names the piece, the function and both types.
- **16.28** (added 2026-12-22; approved 2026-12-22, Julian) A kernel's registered name is at most 218
  characters. A longer one is its first 200 characters and a 16-digit hash of the whole name,
  so it does not change between builds and two long names stay distinct.

## 17. Dense products (approved 2026-12-23, Julian; plan Unit 10a)

**17.1 Definition.** `Contract` over two dense operands with a sum of products: the matrix
product ml's layers, autograd and attention heads use, and the f16 and bf16 products llm's
dense route uses. Today it is 29 kernels in `Gemm.cajeta` and five more classes (`Linear`,
`FusedGemm`, `DecodedGemm`, `DecodedGemm16`, `MatVec`). They are one result written again for
each element type (float32, float16, bfloat16, int8), tile (16, 64, 128 or 256 wide, on matrix
hardware or on plain lanes, rolled or unrolled), orientation (as stored, right operand
transposed, left operand transposed), batch form (stacked, strided), split of the shared
dimension (2, 4, 8, n) and epilogue (none, bias, bias and relu, GELU slope, accumulate, scale,
convert). Most of ml's call sites carry a fallback branch because a kernel can decline.
This section makes each of those a template argument or a plan decision. It amends 4.7.

Not in scope: quantized block weights (kernel drivers), an exact tiled product (deferred in
plan Unit 7), float64 on the device, tile shapes that do not exist today, NVIDIA tuning (plan
Unit 18).

**17.2 Operands.**

- **17.2.1** When an operand is stored transposed, its view says so (`Rows` or `Columns` on
  either side) and the caller makes no transposed copy. The family for that orientation has
  a member that reads the operand in place. Where a copy and the as-stored tile is faster on
  a device and shape, the family also has that member, with the copy in scratch the plan
  owns (17.5.4), and the tuner picks between them (17.5.1). (Amended 2026-12-23, Julian:
  "Two members, tuner picks". Measured on gfx1151: the right operand read in place loses to
  the copy by 15 to 30% at 8192x2048x512 and 8192x512x2048 and wins or ties elsewhere; the
  left operand read in place is the fastest member at every shape.)
- **17.2.2** When the operands are stacks of equal matrices, the batch count is a `run`
  argument and one launch covers the stack.
- **17.2.3** When an operand sits inside a larger tensor (attention heads in batch x heads x
  rows x cols), its view is bound with the strides and the product reads and writes in place.
- **17.2.4** Orientation, batch form and strides are resolved when the kernel is built (3.1).
  The tile has no layout switch at run time. A member built for one backend may pick its walk
  at run time where a measured behaviour of that backend's driver needs it; the member's
  comment names the measurement, and the other backends keep the member without the switch.
  (Amended by Julian 2026-12-25 for the vulkan 64 x 64 tile.)

**17.3 Elements.**

- **17.3.1** An element type is a codec piece: float32, float16, bfloat16, int8. It names the
  stored type, the type the tile multiplies, the accumulator and the output type, and gives a
  vector load.
- **17.3.2** When the device has matrix hardware for the stored type, a member may feed it the
  stored values directly. That is allowed under `Stable`. A member that rounds operands to a
  narrower type is allowed only under `Free` (4.7), and it holds only for operands inside the
  narrower type's range: when an operand is past it, the result is infinite, not an error.
- **17.3.3** When the device has no matrix hardware for a codec (bfloat16 on Vulkan), the plan
  takes a lanes member. The author's code does not change.
- **17.3.4** int8 operands accumulate in int32 and give the same bits on every device.
- **17.3.5** The output is the accumulator's type or the operands' type, as the output codec
  says. A converted output is written by the tile, not by a second launch.

**17.4 Epilogue.**

- **17.4.1** An epilogue piece is applied to each sum before it is stored. It sees the sum, the
  output's row and column, and up to two bound buffers (one value a column, or one a cell).
- **17.4.2** The library's epilogues: none, column bias, column bias then an activation, the
  sum times an activation's slope at a bound cell (a layer's backward), the sum added to the
  output (accumulate), a scale.
- **17.4.3** An author's epilogue may be a lambda or a piece literal (section 16).
- **17.4.4** The epilogue is built into the tile's store: no second launch and no intermediate
  buffer. When the shared dimension is split, it is applied once, at the join.

**17.5 Members and choice.**

- **17.5.1** The tiles are members of one family for each codec, orientation and epilogue. The
  tuner times the members that fit, as it does for the block drivers; with no tune store a
  fixed rule picks.
- **17.5.2** When the output has few tiles and the shared dimension is long, the plan splits it
  into slices and joins them in slice order. The slice count is the tuner's choice.
- **17.5.3** A prepared plan runs every shape. Where no fast member fits (a length that is not
  a multiple of the vector load, a split a member cannot take), it runs a member that does.
  The caller has no fallback branch.
- **17.5.4** Partials, scratch buffers and choices belong to the plan (7.1, 7.2). Nothing is
  static.
- **17.5.5** A member is built for a wave width (32 or 64) as a template argument and does not
  branch on the width at run time.
- **17.5.6** On the cpu the plan runs a cpu member (8.3).

**17.6 Order.**

- **17.6.1** Under `Stable` a prepared plan gives the same bits run to run on its device.
  Different members may differ in the last places, so the choice is kept once made (5.1.2).
- **17.6.2** `Exact` holds for int8. An exact float product stays the untiled form.

**17.7 Acceptance.**

- **17.7.1** G1: each member against the hand kernel it replaces, bit for bit where the order
  of operations is the same and within the hand kernel's tolerance otherwise, on every backend
  the hand kernel ran on.
- **17.7.2** G2: within 2% on the GPU and 5% on the cpu of the hand kernel on one buffer, at
  ml's bench shapes and llm's dense shapes. A member that fails stays a raw operation and is
  added to 4.16.
- **17.7.3** ml's `linear`, the three matrix products, the batched product, the two attention
  head products, the GELU backward product and `SpelaHead`'s accumulate run through `Contract`
  plans with no fallback branches. ml's suite and bench rows hold.
- **17.7.4** A hand kernel is removed only after 17.7.1 and 17.7.2. The census is re-run and
  the dense twins removed are counted (12.5).

**17.8 Stages.**

- **17.8.1** First the float32 lanes tiles ml's operations call (the 16, 64 and 128 tiles,
  their transposed, split, batched and strided forms, `Linear`): 17.2, 17.4, 17.5.
- **17.8.2** Then the matrix-hardware tiles (16, 128, 256; float16, bfloat16, int8; converted
  outputs) that the f16 and bf16 routes use: 17.3.

**17.9 Spelling (approved by Julian 2026-12-24; plan 10b.1).** A dense product is written in
matrix terms, `c` (m x n) = `a` (m x k) . `b` (k x n), by someone who has not read `Contract`'s
operand roles.

```
Product<epilogue: ColumnBias> layer;                  // both operands as stored, float32, Stable
Product<right: Columns> back;                         // b stored n x k
Product<left: Columns, epilogue: Added> grad;         // a stored k x m
ProductPlan<float32> p #= layer.prepare();
p.run(s, c, a, b, m, n, k, bias);
ProductPlan<float32> scaled #= Product.of((sum) -> sum * alpha);
```

- **17.9.1** `Product<left = Rows, right = Rows, epilogue = Plain, order = Stable, element =
  float32>` is `Contract` by add and multiply over two dense operands of one element type.
  `left` and `right` say how each operand is stored: `Rows` as its matrix (m x k, k x n),
  `Columns` transposed (k x m, n x k). (Julian 2026-12-24: "Product, matrix terms".)
- **17.9.2** `prepare()` gives a `ProductPlan<element>`. `run(s, c, a, b, m, n, k)` is the
  product; an epilogue that reads a bound buffer takes it as a last argument of `run`. The plan
  holds no per-call state, so one plan serves any number of buffers.
- **17.9.3** A stack of equal products is `runStack(s, c, a, b, m, n, k, batch)`, one launch
  (17.2.2).
- **17.9.4** An operand or output inside a larger tensor is placed by its strides, given to the
  run: `runInside(s, c, a, b, m, n, k, batch, heads, cAt, aAt, bAt)` with each place an
  `Inside.of(outer, inner, row, col)`. Strides are arguments of the run and not bound to the
  plan, so 17.9.2 holds (17.2.3).
- **17.9.5** An epilogue is a piece of three functions: `apply(sum, column, cell)`, and
  `columns()` and `cells()`, which say whether it reads a bound value a column or a cell and
  default to no. A lambda is `apply` over the sum alone; a scalar it reads arrives as a kernel
  argument (16.11). `Product.of(...)` takes a lambda or a piece literal (17.4.3).
- **17.9.6** Under `Exact` a float `Product` is refused naming `Contract`, whose exact form is
  the untiled one (17.6.2).
- **17.9.7** `Contract` over a dense left operand and dense right rows keeps compiling and runs
  the same tiles. `ContractPlan` is not changed by this section.
- **17.9.8** Tiles, stagers, members and families are not part of the public surface. A plan
  exposes the kernel it ran, its tune store and the count of its timings, as the other plans
  do (7.2, 7.3).
