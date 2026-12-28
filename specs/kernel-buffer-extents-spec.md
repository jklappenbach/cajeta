# Kernel buffer extents

Status: **draft** 2026-12-28. Origin: open-defects D-22 (kernel bounds checks).
Julian 2026-12-28, asked what to work on next: "Spec: kernels state their sizes
(Recommended)". Decided with Julian the same day: the extent is spelled on the
parameter; the first version shows the two measured index forms and the
strided one; the kernels library adopts it and reports what it has not
covered. §7 lists what is still open.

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
  template's integer parameters, integer constants, `+`, `*` and parentheses,
  it is accepted. (Other operators: §7.6.)
- **2.3** When `e` names anything else, such as a buffer, a local or a
  floating-point parameter, compilation fails naming it.
- **2.4** When `@Extent` is on a parameter that is not a `KernelBuffer`, or on
  a method that is not a kernel, compilation fails naming the parameter.
  (`@Device` helpers: §7.7.)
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
- **3.2** When the product that makes up an extent does not fit 64 bits, the
  launch raises the same way.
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
  checked as it is today, against the buffer's length.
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
- **5.3** Strided. When an index is `offset + i * stride`, `i` is shown under
  a count, and the extent is the matching expression of the same offset,
  stride and count, the index is under the extent. (Its spelling: §7.5.)
- **5.4** When a size appears in the extent under one name and in the index
  under another that the kernel computed from it, the form is not shown. The
  proof matches the kernel's parameters, not values equal to them.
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
- **6.3** When the library is built, each of its kernels that still has a
  check inside a loop, on a buffer with no stated extent, is named in a build
  note with the buffer. (What the note is part of: §7.8.)
- **6.4** When the two 128-wide block tiles that spill with the device checks
  run without a spill, the amdgpu default can be asked of Julian again.

## 6. The kernels library

*To be written with §7.3.*

## 7. Open questions

Settled 2026-12-28: how an extent is spelled (§2), the index forms of the first
version (§5), and the kernels library's part (§6).

- **7.4** Whether a check that remains compares with the stated extent, which
  is made of the kernel's own scalars, or with the buffer's length as today.
- **7.5** How a strided extent is written. The exact one is
  `offset + (count - 1) * stride + 1`, which needs subtraction and has no
  sensible value at a count of zero; `offset + count * stride` needs neither
  and asks for up to `stride - 1` elements the kernel never touches, so a
  buffer that ends on its last strided element would be refused.
- **7.6** Which operators an extent may use beyond `+` and `*`: `-`, `/`,
  `min` and `max`.
- **7.7** Whether a `@Device` helper's buffer parameter may carry an extent,
  or only a kernel's.
- **7.8** Where the note of 6.3 lives: the compiler's build output for every
  project, or the kernels library's own census.
