# Kernel buffer extents

Status: **approved** 2026-12-28 (Julian, "Approve, write the plan"); §8, 2.9,
6.6 and 6.7 added and approved 2026-12-29. Origin:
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
