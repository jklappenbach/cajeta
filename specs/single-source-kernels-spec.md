# Single-source kernels: one kernel body for every device

Status: active. Opened by Julian 2027-01-02: "I want to produce a language and associated APIs,
where the obvious choice is to write the kernels using the API, and then have the API handle the
translation / expression to all the different devices. CPU is just another device with its own
limitations and capabilities." The same day: "I want you to come up with a spec and plan for
this, then execute using an Opus agent workflow." Earlier, 2026-11-18 (gpu-kernel-parity): "We
don't want device specific kernels".

Direction, Julian 2027-01-02: "Look for commonalities, kernels that can be parameterized and
combined, as well as how we can create an API that will easily degrade to a CPU with SIMD, etc.
if we structure the API correctly, the translation should be possible." Section 2 follows from
it: the API carries the structure, so each device's code is a translation of what the author
wrote and not something the compiler has to recover.

Section 9 lists the decisions taken on a recommendation without asking. They are Julian's to
overturn.

Evidence: the counts in 1.2 (2027-01-02, from `@Kernel` annotations),
`agents/kernel-adoption-audit-2027-01-01.json`, and the cause list the plan's Unit 1 produces
(`agents/single-source-fork-causes.md`).

## 1. Definition

**1.1 Purpose.** A kernel is written once, as the work of one lane, against an API whose
constructs each have a direct expression on a wave and on a SIMD vector. The compiler and the
runtime express that one body on every device we ship: the cpu, AMD and NVIDIA
GPUs, and Vulkan. What a device can and cannot do is a capability the API names. A second body
written for one device is a recorded defect in the language, the compiler or the API. It is not a
form the library offers.

**1.2 The problem, measured.**

| Library | Kernels | Restricted to a subset of devices |
|---|---|---|
| cajeta-llm | 356 | 181 (49 cpu only, 132 GPU only) |
| kernels library outside `pattern/` | 205 | 74 (20 cpu only, 40 GPU only, 13 cpu and two GPUs, 1 Vulkan) |
| kernels library `pattern/` | 81 | 38 (18 cpu only, 20 GPU only) |
| xgboost, ncm | 26 | 0 |

- 1.2.1 The 38 in `pattern/` are 18 groups that compute the same values: a GPU body (two or
  three in three groups) against a cpu body. Every body of every group was read
  (`agents/single-source-fork-causes.md`). What differs, by group count:
  - work-item size, all 18: the GPU body is one element or one lane a thread, the cpu body one
    span, row, chunk or block a work item;
  - a hand-written SIMD image of the lanes, 10: `Vector<T,16>` code that reproduces what wave
    lanes and a wave join do;
  - a value hoisted or a divide removed by hand, 9;
  - shared memory, barriers or a workgroup reduce on one side only, 7;
  - a different reduction order, so different bits, 6;
  - a serial scalar loop on the cpu where the GPU joins across a wave, 2.
  In 11 groups the two bodies give the same bits by reading; in 5 they do not; 2 are mixed.
- 1.2.1a Facts the plan recorded when the cpu forms were written: a kernel cannot hold a local
  array, only `Vector<T,N>`; a `uint32` place makes 16 neighbouring loads gathers, because it may
  wrap, so the cpu bodies index with `int64`; one wave kernel (`CellChainWave`) did not lower for
  the cpu at all and printed no reason; the cpu pool runs a launch of fewer than 256 work items
  on one thread until it has taken 20 us twice, so a cpu body sizes its spans to the pool.
  Recorded gaps of a GPU-shaped body on the cpu: up to 35 times (the lanes form of an axis
  reduce), 2 to 10 times (a thread a chunk, two 64-bit divides in each guarded load), 2.6 times
  (the workgroup form of a row chain). The reverse holds too: a cpu-shaped join (a head a work
  item) took 1 ms on amdgpu against 10 us for an element a thread.
- 1.2.1b kernel-patterns 8.3 requires the fork: "When the cpu runs a pattern, it runs the cpu
  form, never a GPU-shaped form through the software tile." This spec reverses that use case.
- 1.2.1c The kernels library's 74 (`agents/single-source-causes-kernels-hand.md`): 14 use a
  matrix core; the 13 built for the cpu and two GPUs are forked only against Vulkan, 8 of them
  for a pin gap or a code-generation workaround and not for hardware; 23 block-quant drivers
  differ by a recorded decision (kernel-drivers 3.2, 7.1: each device class has its own driver,
  weight packing and values); 8 have portable bodies and are restricted only for routing.
- 1.2.1d cajeta-llm's 181 (`agents/single-source-causes-llm.md`): 106 use a matrix core, 55 of
  them one tile repeated for 20 weight formats. Lifted on a branch, 131 of the 132 GPU kernels
  lowered for the cpu through the software tile, so the restriction is about speed. 35 of the 49
  cpu-only kernels are one family whose fork is a cpu-only arrangement of the weights in memory
  (rows interleaved across vector lanes, scales converted at load); the plan attributes the
  remaining mat-vec gap on the cpu wholly to that layout. 18 wave mat-vecs are GPU-only to keep
  the cpu build short (123 s of vectorisation). 143 are twins by weight format or tile shape.
- 1.2.1e Whether a multiply and an add fuse is decided per class and per device: GPUs fuse by
  default, the cpu does not, and `@Unfused` on a class does not reach a helper of another class.
  Four library kernels with the same source as cajeta-llm's gave results one ulp off on amdgpu
  until the library's copies were marked (kernel-patterns plan 10.2.7.1, 2027-01-02).
- 1.2.2 The compiler already runs a GPU-shaped kernel on the cpu. On prefill such kernels ran 6.5
  to 9.3 times behind the hand cpu forms (2026-11-22). That gap is why a second body was the
  faster choice each time one was written.
- 1.2.3 kernel-patterns 1.1 gives each pattern "an implementation for each device class". An
  author of pieces writes once; the library forks underneath. This spec replaces that sentence
  with one body per form.
- 1.2.4 Routes are chosen by asking whether a kernel name is registered: 78 checks in 36 files
  of the kernels library, and `KernelCap.usable` in cajeta-llm. Every pattern form class finds
  out that it is on the cpu by asking whether its cpu kernel is registered. A target restriction
  is therefore also a routing signal, and removing or widening a kernel changes a route in
  silence.
- 1.2.5 Launch sites carry device sizes as literals: 273 of the kernels library's 309 launches
  put a literal in `block:` (198 of them 256). The literal is more than a launch argument: when
  every launch of a kernel passes the same block the compiler pins it, folds workgroup-size reads
  to constants, sets the AMD register budget from it and shapes the cpu's barrier regions, and
  the runtime refuses a launch with another block (`agents/single-source-launch-map.md`).
- 1.2.6 A body match of every llm kernel against every library kernel found 8 of 356 equal
  (kernel-patterns plan 10.2.7). Moving those is tidying. It does not change the counts above.

**1.3 What exists.**
- 1.3.1 The cpu backend lowers a kernel as host code and wraps it in a loop over the work items
  of one block (`agents/single-source-cpu-path.md`). The chunk a thread takes is the launch's
  block; nothing re-chunks a body whose lanes do not cooperate, hoists a per-row value or lifts
  a guard out of the loop. Widening is the loop vectoriser on that wrapper: a wave kernel is
  forced to a vector of W lanes and splitting it into native vectors is left to the code
  generator; `Lanes.swap` is built as W extracts and inserts; unit-stride speculation is off, so
  an index multiplied by a run-time value is a gather. A cpu-only kernel keeps work-item order,
  so `targets` also changes cpu code. A gate refuses a wave operation left scalar and names the
  kernel but no source line. A launch of fewer than 256 work items runs on one thread until it
  has twice taken 20 us, and a one-block launch never spreads. Barriers split the loop into
  regions (`CpuBarrierFission`). A portable build carries one copy per ISA level. A local array
  with a literal initialiser lowers; one declared without is refused.
- 1.3.1a No bench times a GPU body against its cpu form; each runs the plan, which on the cpu
  picks the cpu form. The compiler can report a work-item loop's width and why it stayed
  scalar. It cannot report gathers, per-item guards, per-item divides or the width of inner
  loops (`agents/single-source-bench-map.md`).
- 1.3.2 Pieces, views, pattern plans, `TileFamily`, `ShapeFilter` and the tuner (kernel-drivers,
  kernel-patterns).
- 1.3.3 The kernel census of each library's test leg, and the gates G1 and G2 (kernel-patterns
  17.7).
- 1.3.4 The cpu bounds checks of kernel-buffer-extents.

**1.4 Scope.** The cpu lowering; the launch call; restriction by capability; a fork register in
the census; then the removal of forks in this order: `pattern/`, the rest of the kernels library,
cajeta-llm.

**1.5 Constraints.**
- 1.5.1 The one body of a pair is the per-lane body, which is today's GPU form. Its GPU code must
  not change: the device binary is compared before and after, or G2 is run again on that GPU.
- 1.5.2 No form is removed until the single body gives equal values under the pattern's order
  contract (G1) and runs within 5% of the removed cpu form on the cpu (G2), on one buffer, on a
  quiet box. For a kernel on cajeta-llm's path, llm's model benches hold on every backend too.
- 1.5.3 A miss keeps the pair and records the cause. The gate has no exemption.
- 1.5.4 Work lands on branches. Nothing here gates cajeta v0.56.0 or kernels 0.3.0.
- 1.5.5 The cpu bounds checks stay on. A work item that covers many items is checked as its items
  were.
- 1.5.6 NVIDIA: values and code equality are checked on Phoenix. Timing waits for a window Julian
  opens.

**1.6 Non-goals.**
- 1.6.1 A schedule search. The tuner keeps choosing among the members a family has.
- 1.6.2 Removing kernels that use hardware one device has, such as a matrix core. They are
  restricted by capability (section 3).
- 1.6.3 A new kernel language or IR. The body is today's `@Kernel`.
- 1.6.4 Making hand-vectorised cpu source fast on GPUs. It is replaced by the per-lane body.
- 1.6.5 Rewriting cajeta-llm's routes onto patterns. kernel-patterns 10.5 and 10.6 own that. This
  spec removes the reason a route forks by device.

## 2. The API carries the structure

The constructs of 2.2 are proposed. The plan's Unit 1a tests them by porting real kernels and
may change them; the use cases below hold whatever the final spelling is.

- **2.1** When a kernel uses only portable API, it builds and is registered for every backend
  with no `targets` argument.
- **2.2** When an author writes a kernel, the body is the work of one lane, written against
  constructs that each have a stated expression on every device:

  | Construct | What the author states | On a GPU | On a cpu |
  |---|---|---|---|
  | Extent | the work, by dimension (rows by columns) | the grid | a loop nest the runtime chunks |
  | Level value | a value fixed over an outer index | computed by each thread, or shared | computed once per outer iteration |
  | Item | an element whose work needs no other lane | a thread | a SIMD lane of the chunk's loop |
  | Gang | W lanes in step over consecutive elements | a wave | W SIMD lanes in native vectors |
  | Join | a reduction over a gang in a stated tree | wave swaps and reductions | a vector reduction in the same tree |
  | Team | gangs that share scratch and run in phases | a workgroup, `Shared`, `Barrier` | one work item's frame, phases in order |
  | Pool | independent teams | the grid's blocks | worker threads |

- **2.3** When a body depends on a width, it takes it from the construct (the gang's width, the
  team's size) or from the order contract, and the device supplies the value. Where the result
  bits depend on the width, the order contract fixes it for every device.
- **2.4** When a pattern is prepared, it has one kernel per form (per tile shape, per order
  contract), not one per device.
- **2.5** When a body needs a few values of its own (the partials of its lanes, a small table),
  it holds them in a local array of fixed size.
- **2.6** When a body indexes a buffer, the type the author picked for the index (`uint32` or
  `int64`) does not change how its loads are expressed on any device.
- **2.7** When two kernels differ only in a view, a piece, a number of stages or outputs, a tile
  shape or a weight format, they are one skeleton with those as parameters.
- **2.8** When devices want the same data arranged differently in memory (rows interleaved
  across lanes on a cpu, blocks split for a wave on a GPU), the arrangement is a layout the
  device picks when the data is loaded, and the one body reads through it.
- **2.9** When a body is written against the raw operations (a thread index, `Shared`,
  `Barrier`, wave operations) it still builds everywhere, and the census counts it as
  unstructured.

## 3. Restrictions name capabilities

- **3.1** When a kernel needs hardware or an operation some devices lack, it states the
  capability, and the build registers it on every device that has it.
- **3.2** When a caller asks whether such a kernel is usable on a device that lacks the
  capability, the answer names the capability.
- **3.3** When a kernel names a device or device class in `targets`, the library's test leg
  accepts it only with a row in the fork register (section 7).
- **3.4** When a plan chooses a route, it asks the device for facts (kind, lane width, cache
  sizes, capabilities) or the tuner for a timing. It does not ask whether a kernel name is
  registered.

## 4. Expression on the cpu

- **4.1** When a kernel's lanes do not cooperate (no wave operation, no shared memory, no
  barrier), the cpu runs its items in chunks whose size the runtime picks from the device and the
  amount of work, not from the block size the launch gave.
- **4.2** When a body computes a value that depends only on a coarser index (the row of an
  element, the block of a lane), the cpu computes it once per row or block.
- **4.3** When a body guards its work on its index being inside the extent, the cpu pays the
  guard once per chunk.
- **4.4** When a kernel declares a wave of W lanes, the cpu runs a wave as W SIMD lanes in as
  many native vectors as W needs: 32 lanes are two 16-lane vectors on AVX-512 and four 8-lane
  vectors on AVX2.
- **4.5** When lanes of a wave read or write consecutive elements, the cpu uses one vector load
  or store per native vector, not a gather or scatter.
- **4.6** When a body uses a cross-lane operation (reduce, swap, broadcast, prefix), the cpu
  performs it as a vector operation in the lane order the GPUs use, so the result bits are the
  GPUs'.
- **4.7** When a kernel uses shared memory and barriers, the block's memory is the work item's
  own and the regions run in order, and each region widens as 4.4 to 4.6 say.
- **4.8** When a kernel cannot be expressed as 4.1 to 4.7 require, the build says which operation
  and which source line prevented it. Nothing falls back to scalar code in silence.
- **4.9** When asked, the compiler reports for a kernel on the cpu: the chunking chosen, the
  width it widened to, each load or store that stayed a gather or scatter, each guard left per
  item, and each value recomputed per item. Tests of this section read that report.
- **4.10** When the build is portable, 4.1 to 4.9 hold at each ISA level it carries.
- **4.11** When a wave kernel is refused for the cpu, the refusal prints the reason, as 4.8
  says; no kernel is left without cpu code and without a message.
- **4.11a** When a body's order contract needs each product and sum rounded on its own, that
  holds on every device and in every helper the body calls, whatever class the helper is in; the
  author states it once.
- **4.12** When a kernel is built for the cpu, the build reports the time it took, and a kernel
  that takes longer than a stated bound fails the build with its name. Build time is not a
  reason to restrict a kernel.
- **4.13** When a work item covers many items, an access outside a buffer is refused as it was
  for one item.

## 5. The launch states the work

- **5.1** When a caller launches a kernel, it states the extent of the work (a number of items,
  rows by columns, or a number of waves), and the runtime derives the grid and block for the
  device.
- **5.2** When the work has two or three dimensions, the extent is given per dimension, so a
  value fixed over a row is fixed over an index the compiler can see.
- **5.3** When a body cooperates in blocks of a chosen size (a tile, a number of waves a
  workgroup), the size is a parameter the tuner or the family picks per device, not a literal at
  the launch site.
- **5.4** When a launch is small, the runtime decides how many threads take it from the amount
  of work the launch states, not from the number of work items.
- **5.5** When existing code launches with `grid:` and `block:`, it keeps working, and the census
  counts it as a device-shaped launch.

## 6. Gates

- **6.1** G1: the single body against each body it replaces, bit for bit where the pattern's
  order contract is `Exact` or `Stable`, within the stated tolerance under `Free`. Where the
  removed cpu body had an order of its own, the cpu's bits become the GPUs', and the tests that
  pinned the old bits are changed in the same commit.
- **6.2** G2: on the cpu, within 5% of the cpu form it replaces, on one buffer, A,A,B,B order.
- **6.3** GPU unchanged: the device binary of the single body is the binary it had as the GPU
  form, on hip, cuda and Vulkan. Where it is not, G2 at 2% on that GPU.
- **6.4** For kernels cajeta-llm launches: llm's test legs and model benches on cpu, amdgpu and
  Vulkan.
- **6.5** When a compiler change makes a property of section 4 hold, it has a test that the
  property holds for a kernel that should get it and a test for a kernel that must not.

## 7. The fork register

- **7.1** When a kernel is restricted by device, the library carries a row for it: the kernel,
  what it is restricted to, its counterpart, a cause class, and the item that will remove it.
- **7.2** When a restricted kernel has no row, the library's test leg fails.
- **7.3** When the number of rows is above the recorded number, the leg fails. The recorded
  number only moves down, and the census line prints it.
- **7.4** Cause classes: chunk size, per-row value, guard, wave width, consecutive access,
  cross-lane operation, shared memory, order, fusion, data layout, format or shape twin, route, build
  time, toolchain, capability, other. Every row that is not
  `capability` names the use case of this spec that removes it.
- **7.5** cajeta-llm carries the same register and the same check.

## 8. Removing the forks

- **8.1** When a pair in `pattern/` passes section 6, its cpu form is deleted, the plan launches
  the one kernel on every device, and its register rows go.
- **8.2** When a pair misses G2, it stays, and its row records the measured ratio and what the
  4.9 report says about the kernel.
- **8.3** The same for the kernels library's hand kernels, then for cajeta-llm's.
- **8.4** Done means: `pattern/` has no row that is not `capability`; the kernels library's rows
  are each a capability or an open item with a measured miss; cajeta-llm's count is printed by
  its census and is below 181.

## 9. Decisions taken on a recommendation, and what is not known

- 9.1 The goal applies inside the kernels library as well as to applications. Not chosen:
  applications only, with `pattern/` keeping a cpu form and GPU forms behind the API.
- 9.2 Revised by Julian's direction of 2027-01-02 (above). The one body is written per lane
  against the constructs of 2.2, and each device's code is their translation. First drafted as
  "today's GPU body, with the cpu derived by the compiler recovering its structure"; that is now
  the fallback of 2.9. Not chosen: the cpu span body as the source.
- 9.2a Not known: whether the seven constructs of 2.2 are the right ones. They come from the
  form names of the 18 groups (items and spans; lanes, wave and rows; group, slices and strips).
  Unit 1a ports real kernels to them on paper before anything is built.
- 9.3 A miss keeps the pair (1.5.3). Not chosen: accepting a stated cpu price to remove a pair
  sooner.
- 9.3a Decided by Julian 2027-01-02 from the design study (`agents/single-source-api-design.md`
  section 8), each against the option named after it:
  - Row chains: when a cpu body is deleted, the cpu keeps its own bits for now, one source
    instantiated per device under `Free` (D3 a). Not chosen: one `Exact` tree on every device.
  - The quantized matrix-vector product: kernel-drivers 7.1 (each device class its own driver,
    weight packing and values) is reversed family by family, a family moving only when its
    values are within cajeta-llm's tolerance, it passes G2, and llm's model benches hold (D4 a).
    Not chosen: keep the fork.
  - The eight smaller decisions as recommended: the GPU's float order in the mat-vec port (D5 a);
    no cost label at the launch, the pool reads the manifest (D6 a); `Group` stays as the
    device-width gang (D7 a); a second launch for a step that must follow all teams (D8 a); the
    sign of zero made canonical in an order-free max whose bits are written (D9 a); the order
    contract controls fusion in a kernel and every helper, in place of `@Unfused` per class
    (D10 a); levels spelled as loops over `Work.dim` (D11 a); the speculative scan and the
    serial top-k keep their cpu forms, registered, until measured (D12 a).
- 9.3b Open, Julian's: which of four designs to build (D1, D2): constructs with a new cpu
  emitter; the same constructs on today's vectoriser; lane-typed values; library skeletons
  only. He asked for a report showing how the current code solves one problem and a page for
  each option. The problem is one token through a decoder layer; prefill was set aside because
  its bulk is matrix-core kernels that stay restricted by capability under every option.
- 9.4 Not known: whether a per-lane body can match a cache-blocked cpu GEMM tile. Unit 1 measures
  it before any design depends on it.
- 9.4a Not known: whether a workgroup body (256 lanes a row, a join through shared memory) can
  reach the 16-lane row form on the cpu once its regions widen. It was 2.6 times behind.
- 9.5 Not known: how much of the 6.5 to 9.3 times is chunking, how much is widening. Unit 1
  measures each pair.
- 9.6 kernel-patterns 1.1, 1.4 and 8.3 are amended when 8.1 has its first pair through.
