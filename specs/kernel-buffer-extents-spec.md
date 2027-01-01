# Kernel buffer extents

Status: **approved** 2026-12-28 (Julian, "Approve, write the plan"); §8, 2.9,
6.6 and 6.7 added and approved 2026-12-29; 5.4 reworded, and §9, 2.11, 5.7 to
5.12, 6.8 and 6.9 added and approved, 2027-01-01 (Julian, "Approve."). Origin:
open-defects D-22 (kernel bounds checks). Plan: `agents/kernel-buffer-extents-plan.md`.
Julian 2026-12-28, asked what to work on next: "Spec: kernels state their sizes
(Recommended)". Decided with Julian the same day: the extent is spelled on the
parameter; the first version shows the two measured index forms and the
strided one; the kernels library adopts it and reports what it has not
covered; a strided extent is exact and uses subtraction; a check that is kept
compares with the stated extent; only kernels state extents; the report is in
the kernels library's census.

## 1. Definition

### 1.1 Problem

A kernel's memory accesses are bounds-checked on the cpu, and on amdgpu when
asked for (D-22). A check costs nothing where the compiler shows the access
safe: when the kernel is built, or once before a loop. What is left costs a
compare at each access, and it is left in the kernels that take sizes and a
buffer:

```cajeta
@Kernel
public static void max2d<E>(KernelBuffer<E> out, KernelBuffer<E> argmax, KernelBuffer<E> x,
                            uint32 n, uint32 c, uint32 h, uint32 wd, uint32 oh, uint32 ow, ...) {
    ...
    if (iw >= 0 && iw < (int32) wd) {
        uint32 xi = (plane * h + (uint32) ih) * wd + (uint32) iw;
        float32 v = (float32) x[xi];
```

`xi` is below `n * c * h * wd` whenever the kernel's own tests hold. Nothing
tells the compiler that `x` holds that many elements, so it compares `xi` with
the buffer's length every time.

Measured 2026-12-28, checked over unchecked:

| Row | cpu | amdgpu (gfx1151) |
|---|---|---|
| op-maxpool2d | 1.21 to 1.29 | 1.07 to 1.10 |
| cnn-train-step | 1.13 to 1.25 | 1.14 to 1.15 |
| op-conv2d | 1.00 to 1.10 | 1.10 |
| cnn-infer | 1.03 to 1.05 | 1.07 to 1.08 |

The same shape is in the tile kernels, whose staging reads are
`a[LA.cell(m0 + ar, ak, m, k)]` under `m0 + ar < m && ak < k`. On amdgpu two
128-wide block tiles spill with the checks and are then not chosen, which is
what keeps the device checks from being the default (Julian 2026-12-28: "Opt-in
until the tiles fit").

### 1.2 What exists

- The bounds checks themselves and their proofs (D-22): ranges of values when a
  kernel is built, `LoopBoundsProof` before a loop, a kernel's declared block
  (`@Occupancy(maxThreads)`).
- `align:` (kernel-load-alignment): the precedent for a fact an author states
  where the proof cannot reach, which the build uses and a checked build
  verifies.
- `@Requires(expr)` on a class template: a constraint over template
  parameters, held when a shape is instantiated.
- The launch's record of each buffer argument's bytes, which the checks
  compare against.

### 1.3 Scope

- How a kernel states how many elements a buffer parameter holds, in terms of
  its other parameters (§2).
- What a launch does with the statement (§3).
- What the compiler may conclude from it (§4), and the index forms it must be
  able to conclude about (§5).
- Which kernels in the kernels library state it (§6).

### 1.4 Non-goals

- Removing a check the compiler cannot show unneeded. A statement gives the
  proof a fact; it does not switch a check off.
- A general precondition language. Only a buffer's extent is stated.
- Vulkan and cuda, until they have checks at all.
- Arrays of buffers and acceleration structures.

## 2. Stating an extent

Julian 2026-12-28: "On the parameter (Recommended)". Not chosen: "A verb in the
body", "On the kernel".

```cajeta
@Kernel
public static void max2d<E>(KernelBuffer<E> out, KernelBuffer<E> argmax,
                            @Extent(n * c * h * wd) KernelBuffer<E> x,
                            uint32 n, uint32 c, uint32 h, uint32 wd, uint32 oh, uint32 ow, ...) {
```

- **2.1** When a kernel's buffer parameter carries `@Extent(e)`, the kernel
  may read and write that buffer's elements 0 to `e - 1` and no others.
- **2.2** When `e` is made of the kernel's integer parameters, a class
  template's integer parameters, integer constants, `+`, `-`, `*` and
  parentheses, it is accepted. Division, `min` and `max` are not: nothing in
  §5 needs them yet.
- **2.9** When `e` calls `P.extent(a, b, ...)`, where `P` is a class, usually
  the piece a type parameter names, and `extent` is a static `@Device`
  method whose body is one `return` of an expression 2.2 accepts over its own
  integer parameters, the call stands for that expression with its arguments
  put in. A kernel generic over its view states `@Extent(V.extent(n, p0,
  p1))`, and each view says what it reads: `Rows` returns `n`, `Strided`
  returns `p1 + (n - 1) * p0 + 1`. (Julian 2026-12-29: "View supplies it
  (Recommended)"; not chosen: "Leave them unstated".)
- **2.10** When the method 2.9 names is missing, is not static, takes or
  returns anything but integers, or has a body that is not one such
  `return`, compilation fails naming the method.
- **2.11** When the expression a 2.9 method returns itself calls
  such a method (`Blocks<P>.extent` returning `P.extent(rows, units)`), that
  call stands for its method's expression the same way, to any depth. A
  method that reaches itself fails compilation naming it (2.10).
- **2.3** When `e` names anything else, such as a buffer, a local or a
  floating-point parameter, compilation fails naming it.
- **2.4** When `@Extent` is on a parameter that is not a `KernelBuffer`, or on
  a method that is not a kernel, compilation fails naming the parameter. That
  includes a `@Device` helper: it sees the buffer it was passed, with the
  calling kernel's extent. (Julian 2026-12-28: "Kernels only (Recommended)";
  not chosen: "Helpers too".)
- **2.5** When a buffer parameter carries no `@Extent`, nothing changes for
  it.
- **2.6** When the argument is a slice, the extent is held against the
  slice's own elements.
- **2.7** When `@Extent` is given twice on one parameter, compilation fails.
- **2.8** When a kernel's signature is shown in documentation or to a driver,
  its extents are part of it.

## 3. At a launch

Proposed:

- **3.1** When a launch's arguments make a stated extent larger than the
  buffer it is stated of, the launch raises `XpuLaunchException` naming the
  kernel, the parameter, the extent and the buffer's elements, and nothing
  runs.
- **3.2** When an extent's value does not fit 64 bits, the launch raises the
  same way.
- **3.6** When an extent's value is below zero, it is taken as zero: the
  kernel may touch no element of that buffer. A strided extent at a count of
  zero is the case.
- **3.3** When bounds checking is off, a statement is not evaluated.
- **3.4** When a kernel is launched other than from a launch site (a driver, a
  test that drives a compiled kernel), the statement is evaluated the same.
- **3.5** When a launch is made, each statement is evaluated once, on the
  host, before any work item runs, whatever the backend.

## 4. What the compiler concludes

Proposed:

- **4.1** When an access's index is shown below the stated extent, the access
  gets no check, on every backend that checks.
- **4.2** When an access's index is not shown below the stated extent, it is
  checked against the stated extent. An index inside the buffer and past the
  extent is refused like one past the buffer. (Julian 2026-12-28: "The stated
  extent (Recommended)"; not chosen: "The buffer's length, as today".)
- **4.5** When a buffer has no stated extent, its accesses are checked against
  its length, as today.
- **4.3** When a statement is wrong and the launch did not catch it, no access
  passes the buffer's end: 3.1 makes the extent no larger than the buffer
  before anything runs.
- **4.4** When a proof credits an index with a bound it does not have, a test
  catches it: each form in §5 has a case that must still be checked.

## 5. Index forms to be shown

Julian 2026-12-28: "Those two, plus strided". Not chosen: "Those two forms
(Recommended)", "Row-major only". An index of any other form is checked as
today (4.2).

- **5.1** Row-major. When an index is `(...((d0 * r1 + d1) * r2 + d2)...) * rk
  + dk`, each `d` is shown at least 0 and under its `r` (with `d0` under
  `r0`), and the extent is the product of the `r`s, the index is under the
  extent. A part is shown under its size by a test of the kernel that the
  access is inside (`if (iw >= 0 && iw < wd)`), by a loop's bound, or by the
  ranges the checks already work out.
- **5.2** Parts of a counter. When `t` is shown under `a * b`, `t / b` is
  under `a` and `t % b` is under `b`, and so on through a chain
  (`q = t / ow`, `y = q % oh`, `p = q / oh`). The kernel's first test,
  `if (t < n * c * oh * ow)`, is where such a chain starts.
- **5.3** Strided. When an index is `offset + i * stride`, `i` is shown at
  least 0 and under `count`, and the extent is
  `offset + (count - 1) * stride + 1`, the index is under the extent. The
  extent is exact: the last element touched, plus one. (Julian 2026-12-28:
  "Exact, with subtraction"; not chosen: "offset + count * stride
  (Recommended)", "A form of its own".)
- **5.3.1** When the count is zero, the extent as written is
  `offset - stride + 1`. Below zero it is taken as zero (3.6). At zero or
  above, which is an offset of at least the stride less one, it is held like
  any other, so a launch that touches nothing can still be refused on a
  buffer smaller than that. An extent does not know which of its names is the
  count; a form that does is the "form of its own" Julian did not choose.
  (Claude 2026-12-28, found building 3.6; told to Julian the same day.)
- **5.4** When a size appears in the extent under one name and in the index
  under another that the kernel computed from it, the form is shown only
  where the computed value is shown at most the stated one: `(w * 2) / 2`
  against `w` is, `(w * 2 + 2) / 2` is not and stays checked. (Julian
  2027-01-01: "Agree". Before, no computed size was shown; the division
  rule that finds a block's number in its row shows the first as well.)
- **5.5** When the factors of a stated product are written in another order
  than the index nests them, the form is still shown.
- **5.6** When a part is off by one from its size (`i <= h`), the index is not
  shown and stays checked: each form has such a case in its tests (4.4).

Added 2027-01-01 (Julian: "Approve."). Ways of writing a kernel that are not
shown, each with the way that is. Found restating `BlockGemvWave` (units 15.3 and 15.4): 5.7
to 5.10 needed no change to the proof, 5.11 and 5.12 are two forms added to
it. Each has its pair in the tests (4.4).

- **5.7** A division before its test. When a kernel divides or takes a
  remainder by a value it has not yet tested above zero, the result has no
  bound: nothing stops at a zero divisor on a device. A test written after
  the division does not help, since the compiler may drop it. With
  everything that uses the quotient under `if (d > 0)`, the remainder is
  under `d`.
- **5.8** The tested value. When a kernel tests one expression and indexes
  with another that equals it (`if (row0 + 1 < rows)` beside `y[o + 1]`),
  the index is not shown. Named, tested and indexed by that name
  (`ra = row0 + 1; if (ra < rows) { y[yOff + ra] ... }`), it is.
- **5.9** A clamp. When a value is held to the last element through
  `n - 1`, it is not shown: `n - 1` wraps at zero and is a value of its own
  to the proof. Held by a test that falls back to a value already shown
  under `n` (`if (r1 >= rows) { r1 = row0; }`), it is.
- **5.10** A choice by arithmetic. When a kernel chooses between two places
  by a sign bit or a mask, the place is not shown. Chosen by a comparison
  (`if (bn < bpr) { bl = bn; }`), it is.
- **5.11** A count tested above a number. When a stated size has a count as
  a factor (`(ncols - 1) * stride + rows`) and the kernel reads its columns
  unrolled, each under a test of the count (`if (ncols > 2)`), the count is
  taken as at least the next number there, and column 2 is inside. Read
  under a test of fewer (`if (ncols > 1)`), it is not shown. (Found restating
  `colsWave`, 2027-01-01; before it no test bounded a stated size from
  below.)
- **5.12** One less than a count. When a kernel works out `n - 1` and the
  access is reached only where `n` was tested above zero, the difference
  does not wrap and is taken apart. Not so tested, it stays a value of its
  own (5.9). An offset held to the last column's is written with it:
  `last = (ncols - 1) * stride; if (o > last) { o = last; }`, in unsigned
  64 bits, since a product of two widened 32-bit numbers can pass 2^63 and a
  signed test of it is not the unsigned one.

## 6. The kernels library

Julian 2026-12-28: "Adopt, and report (Recommended)". Not chosen: "Adopt, no
report", "Compiler only".

- **6.1** When this work is done, the kernels library's convolution, pooling,
  tile-staging and strided-reduction kernels state their buffers' extents.
- **6.2** When a kernel states an extent, its rows are measured before and
  after on the cpu and on amdgpu with the checks on, and the figures are
  recorded with the change.
- **6.3** When the kernels library's tests take their census, each kernel that
  still has a check inside a loop, on a buffer with no stated extent, is
  listed with the buffer. The run does not fail for it. (Julian 2026-12-28:
  "The kernels library's census (Recommended)"; not chosen: "Every project's
  build output", "Census, and it fails on new ones".)
- **6.5** When another project wants the same list for its own kernels, a
  switch on its build prints it.
- **6.4** When the two 128-wide block tiles that spill with the device checks
  run without a spill, the amdgpu default can be asked of Julian again.
- **6.6** When a kernel states extents, it states all of its buffers' that
  can be stated, together. On gfx1151 a kernel with one buffer shown and
  another still checked ran slower than with both checked (measured
  2026-12-29, op-relu 1.065 against 1.008).
- **6.7** When this work is done, the tile kernels state their grids (§8)
  and their buffers' extents, and the view-generic pattern kernels state
  theirs through their views (2.9).
- **6.8** When this work is done, the kernels over block storage
  (the pattern kernels over `Blocks` and `Blocks32`, `BlockGemvWave`,
  `BlockGemmCoopTile`, `Block32GemmTile`) take their sizes as 9.1 has it,
  state through their pieces (9.3), and have their buffers shown on the cpu
  and on amdgpu. They are measured as 6.2 has it, and llm's models are
  benched before each commit, since these kernels are llm's routes.
- **6.9** When a kernel's launcher was all that stood between it and
  a division by zero (`BlockGemvWave.wave` with a row of no blocks: its
  first loads are outside an empty buffer), the kernel tests for itself
  (5.7).

## 8. Stating a grid

Julian 2026-12-29: "State the grid (Recommended)". Not chosen: "Test in the
kernel", "Leave tiles checked". Found in unit 9: a tile's indexes come from
its workgroup's position, which no test in the kernel bounds; the launch's
grid does. In each of the two block tiles that spill on amdgpu with the
device checks, about 155 of 170 checks are of this kind.

```cajeta
@Kernel
@Grid(x = ((m + 127) / 128) * ((n + 127) / 128) * used)
public static void tile(@Extent(used * m * n) KernelBuffer<E> c, ...,
                        uint32 m, uint32 n, uint32 k, uint32 kChunk, uint32 used, ...) {
    uint32 ntiles = (n + 127) / 128;
    uint32 tilesAll = ((m + 127) / 128) * ntiles;
    uint32 sp = Workgroup.x() / tilesAll;
```

- **8.1** When a kernel carries `@Grid(x = e)`, with `y = e` and `z = e` as
  it needs, it may be launched over at most that many workgroups in each
  stated dimension. A dimension not stated is not held.
- **8.2** When `e` is made of the kernel's integer parameters, a class
  template's integer parameters, integer constants, `+`, `-`, `*`, `/` and
  parentheses, it is accepted. `/` is whole-number division, as in a kernel;
  a grid is a count of tiles, and a count of tiles is a division.
- **8.3** When `e` names anything else, or `@Grid` is on a method that is
  not a kernel, or a dimension is given twice, compilation fails naming it.
- **8.4** When a launch's grid is larger than a stated dimension, or the
  dimension's value does not fit 64 bits, divides by zero or is below zero,
  the launch raises `XpuLaunchException` naming the kernel, the dimension,
  what was stated and the grid passed, and nothing runs. It is worked out
  once, on the host, whatever the backend, with the extents (3.5), and not
  at all when bounds checking is off (3.3).
- **8.4.1** When working a stated dimension out would wrap in the kernel's own
  arithmetic (32 bits for 32-bit sizes), the launch is refused the same way.
  The proof of 8.5 reads the kernel's arithmetic, so the host's number and
  the kernel's have to be one. (Claude 2026-12-29, found building unit 12.)
- **8.5** When a kernel states a grid dimension, the compiler takes the
  workgroup's number in that dimension as under it: `Workgroup.x()` is
  under `x`. The stated expression is worked out as the kernel would work it
  out, so a value the kernel computes the same way is the same value to the
  proof (`tilesAll` above).
- **8.6** When a kernel declares its largest block, `@Occupancy(maxThreads =
  N)`, the compiler takes a thread's number in its block as under `N`. (The
  launch already holds the block to it.)
- **8.7** When an index is shown under its buffer's extent with the help of
  8.5 or 8.6, the access gets no check (4.1), and each has a test of a
  kernel that must stay checked: one that reads a tile past the stated grid,
  and one whose block is not declared.
- **8.8** When a kernel's signature is shown in documentation, to a driver
  or in its manifest, its stated grid is part of it.

## 9. A kernel is given its sizes

Approved 2027-01-01 (Julian: "Approve."). Julian 2026-12-31: "Why can't kernels be
defined for their size? And we can have hierarchical kernels, or at least
parent-child m, where sizing defines the kernel space, and if we have needs to
handle different sizes, that means we break each section of processing into
different sizes and different kernels."; then "Maybe we have different
classes of kernel?"; 2027-01-01: "Agree", to sizes in each buffer's own
units, block pieces supplying their extent, and two classes. Withdrawn
before it: "a piece may decline to state" (Claude's; it left the block
kernels outside any statement, and on amdgpu they hold 13289 of the 20650
checks kept on unstated buffers).

Found in unit 15.3: a kernel over block storage that is given a count of
values reaches its buffer's size only by a division, which 2.2 does not
take. Given its row in blocks, the size is a product and the count of values
is another.

```cajeta
@Kernel(targets = {"cpu"})
public static void rows(@Extent(tokens * nrows * chunks) KernelBuffer<float32> part,
                        @Extent(L.extent(nrows, lUnits)) KernelBuffer<A> w,
                        @Extent(X.extent(tokens, L.values(lUnits))) KernelBuffer<B> x,
                        KernelBuffer<int32> none, uint32 nrows, uint32 lUnits, uint32 chunks, uint32 tokens) {
    uint32 ncols = L.values(lUnits);
```

### 9.1 Sizes in the buffer's own units

- **9.1** When a kernel reads or writes a buffer, its parameters give that
  buffer's size in the buffer's own storage units: rows and columns of
  elements for dense storage, rows and blocks a row for block storage. A
  count the kernel needs in other units (the values in a row) it works out
  from them by multiplying. It is not given the count of values and left to
  divide.
- **9.2** When one of a kernel's counts follows from the others (`blocks`
  from `tokens * nrows * chunks`), the kernel takes the others and works it
  out. Two parameters that must agree are one that can be wrong.
- **9.3** When a block piece (`Q4kBlock` and the rest) is read by a kernel or
  through a view, the piece supplies `extent(rows, units)`, the bytes `rows`
  rows of `units` blocks hold. A view supplies `values(units)`, the values a
  row of `units` holds, and `extent(rows, units)`, what an operand of that
  shape holds; a view over a piece returns the piece's (2.11). All are 2.9
  methods.
- **9.4** When a launcher goes on taking a count of values
  (`runOn(..., rows, cols, ...)`), it works the units out on the host and
  raises `XpuLaunchException`, before anything runs, for a count that is not
  whole units. What calls the launcher does not change.
- **9.5** When a kernel's parameters cannot state a buffer's size as 2.2 and
  2.9 take it, the parameters change (9.1), or the part of the work that
  reads that buffer becomes a kernel of its own, given that size. Leaving
  the buffer unstated is not a way out, and neither is a piece that declines
  to state.

### 9.2 Two classes of access

- **9.6** When an access's index is made of the kernel's parameters, its
  thread's and workgroup's numbers, its own counters and numbers, the access
  is placed by the kernel. When a value read from a buffer or from a shared
  array reaches the index (an index buffer, a gather, a row's start), the
  access is placed by data. The compiler tells the two apart; a kernel does
  not declare which it is.
- **9.7** When every access of a stated buffer is placed by the kernel, each
  is to be shown (4.1). One that is not is reported by the compiler as a
  warning naming the kernel, the argument and the line. It stays checked
  (4.2) meanwhile, so nothing is unsafe; the warning says the kernel is
  written in a way the proof does not follow (5.6 to 5.10), or the proof has
  a gap.
- **9.8** When a stated buffer has an access placed by data, the buffer keeps
  its checks against the stated extent (4.2) and no warning is given. A
  kernel that tests the value it read is shown like any other.
- **9.9** When the kernels library's tests take their census (6.3), the
  stated buffers not shown are listed under their class, beside the unstated
  ones. The run does not fail for either.
- **9.10** When the census lists no stated buffer that is placed by the
  kernel and not shown, on the cpu and on amdgpu, Julian is asked whether
  9.7's warning becomes an error. (Claude's proposal, a warning now and an
  error later; Julian 2027-01-01: "Agree".)

## 7. Open questions

Settled with Julian 2026-12-29, after unit 9: a kernel states its grid (§8);
a view supplies the extent of what it reads (2.9); in a kernel a literal
takes the other operand's reading (open-defects D-32 (3): "Follow the other
operand (Recommended)"; not chosen: "Same, subtraction stays signed", "Leave
it"); and the library goes on stating extents family by family, whole kernels
at a time ("State extents, family by family (Recommended)"; not chosen:
"Teach the loop proof", "Both, loop proof first", "Neither for now"). §8 and
2.9 were Claude's drafts of those decisions; Julian approved them the same
day ("Approve, in plan order (Recommended)"; not chosen: "Approve, tiles
first", "Changes needed"), with a launch held to at most the stated grid
("At most (Recommended)"; not chosen: "Exactly").

Settled with Julian 2026-12-28: the spelling (§2), the index forms (§5),
the kernels library's part (§6), what a kept check compares with (4.2), the
strided extent (5.3), kernels only (2.4) and where the report lives (6.3). The
operators of 2.2 follow from 5.3 and are Claude's proposal, for approval with
the rest.
