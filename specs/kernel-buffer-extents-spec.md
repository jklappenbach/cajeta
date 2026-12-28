# Kernel buffer extents

Status: **draft** 2026-12-28. Origin: open-defects D-22 (kernel bounds checks).
Julian 2026-12-28, asked what to work on next: "Spec: kernels state their sizes
(Recommended)".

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

*To be written once §7.1 is settled.*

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

*To be written with §7.2. The two measured above are a mixed-radix index whose
digits are each under their size by a test in the kernel (`(p * h + i) * w + j`
with `i < h`, `j < w`, `p < n * c`), and a digit taken from a counter by
division or remainder (`t / ow % oh`, with `t < n * c * oh * ow`).*

## 6. The kernels library

*To be written with §7.3.*

## 7. Open questions

- **7.1** How an extent is spelled: on the parameter, in the body, or as a
  named argument.
- **7.2** Which index forms §5 lists for the first version, and which wait.
- **7.3** Whether the kernels library's kernels state their extents as part of
  this work, and whether a library kernel with checks left in a loop and no
  statement is reported.
- **7.4** Whether a remaining check compares with the stated extent, which is
  made of the kernel's own scalars, or with the buffer's length as today.
