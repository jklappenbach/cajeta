# Single-source kernels: one kernel body for every device

Status: active. Opened by Julian 2027-01-02: "I want to produce a language and associated APIs,
where the obvious choice is to write the kernels using the API, and then have the API handle the
translation / expression to all the different devices. CPU is just another device with its own
limitations and capabilities." The same day: "I want you to come up with a spec and plan for
this, then execute using an Opus agent workflow." Earlier, 2026-11-18 (gpu-kernel-parity): "We
don't want device specific kernels".

Section 9 lists the decisions taken on a recommendation without asking. They are Julian's to
overturn.

Evidence: the counts in 1.2 (2027-01-02, from `@Kernel` annotations),
`agents/kernel-adoption-audit-2027-01-01.json`, and the cause list the plan's Unit 1 produces
(`agents/single-source-fork-causes.md`).

## 1. Definition

**1.1 Purpose.** A kernel is written once, as the work of one lane, against the xpu API. The
compiler and the runtime express that one body on every device we ship: the cpu, AMD and NVIDIA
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
- 1.2.2 The compiler already runs a GPU-shaped kernel on the cpu. On prefill such kernels ran 6.5
  to 9.3 times behind the hand cpu forms (2026-11-22). That gap is why a second body was the
  faster choice each time one was written.
- 1.2.3 kernel-patterns 1.1 gives each pattern "an implementation for each device class". An
  author of pieces writes once; the library forks underneath. This spec replaces that sentence
  with one body per form.
- 1.2.4 Two plans choose a route by asking whether a kernel name is usable on the device
  (`AttentionPlan`, `LayerPlan`). A target restriction is therefore also a routing signal, and
  widening a kernel's targets changes a route.
- 1.2.5 Launch sites carry device sizes as literals (`block: [256]`, `grid: [(n + 255) / 256]`),
  one launch method per device form (`runItems`, `runSpans`).
- 1.2.6 A body match of every llm kernel against every library kernel found 8 of 356 equal
  (kernel-patterns plan 10.2.7). Moving those is tidying. It does not change the counts above.

**1.3 What exists.**
- 1.3.1 The cpu backend lowers a kernel as host code, runs the work items of a block in a loop,
  and relies on the loop vectoriser to widen that loop; a wave is the host SIMD width
  (`src/cajeta/xpu/cpu/CpuKernelLowering`, `CpuRegistration`). A gate refuses a kernel whose wave
  operation was left scalar. Barriers split the work-item loop into regions
  (`CpuBarrierFission`). A portable build carries one copy per ISA level.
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

## 2. One body

- **2.1** When a kernel uses only portable API, it builds and is registered for every backend
  with no `targets` argument.
- **2.2** When an author writes a kernel, the body is the work of one lane: its index, its loads,
  its arithmetic and its store. Cooperation is spelled with the wave, workgroup, `Shared` and
  `Barrier` operations.
- **2.3** When a body depends on a width, it declares it (`@Wave(width = W)`) or asks the API,
  and the compiler makes that width hold on every device.
- **2.4** When a pattern is prepared, it has one kernel per form (per tile shape, per order
  contract), not one per device.
- **2.5** When a body needs a few values of its own (the partials of its lanes, a small table),
  it holds them in a local array of fixed size.
- **2.6** When a body indexes a buffer, the type the author picked for the index (`uint32` or
  `int64`) does not change how its loads are expressed on any device.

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
- **4.12** When a work item covers many items, an access outside a buffer is refused as it was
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
  cross-lane operation, shared memory, order, capability, other. Every row that is not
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
- 9.2 The one body is the per-lane (GPU-shaped) body and the cpu is derived from it. Not chosen:
  a new higher-level body that both are derived from; the cpu span body as the source.
- 9.3 A miss keeps the pair (1.5.3). Not chosen: accepting a stated cpu price to remove a pair
  sooner.
- 9.4 Not known: whether a per-lane body can match a cache-blocked cpu GEMM tile. Unit 1 measures
  it before any design depends on it.
- 9.4a Not known: whether a workgroup body (256 lanes a row, a join through shared memory) can
  reach the 16-lane row form on the cpu once its regions widen. It was 2.6 times behind.
- 9.5 Not known: how much of the 6.5 to 9.3 times is chunking, how much is widening. Unit 1
  measures each pair.
- 9.6 kernel-patterns 1.1, 1.4 and 8.3 are amended when 8.1 has its first pair through.
