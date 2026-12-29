# CompilerModes

Specification for cajeta's two-flavor compilation model. Debug
mode gives maximum diagnostics, hand-holding for newcomers, and
runtime visibility. Release mode gives maximum throughput, minimum
footprint, and zero overhead for safety nets we can prove correct.

This doc is the contract for what each mode means. It states what
invariants you can rely on, what costs you are paying, and which
individual features can be toggled. The low-level flag plumbing,
such as how flavors expand into compiler flags and the order of
optimization passes, lives in `Compilation.md`. This doc defines
the semantic envelope each flavor inhabits.

## Table of contents

1. [Philosophy](#philosophy)
2. [Mode selection](#mode-selection)
3. [Mode profiles](#mode-profiles)
4. [Feature catalog](#feature-catalog)
5. [Source-tagged drop-chain entries (debug feature #1)](#source-tagged-drop-chain-entries-debug-feature-1)
6. [Mode-conditional codegen](#mode-conditional-codegen)
7. [Phasing](#phasing)
8. [Open questions](#open-questions)

---

## Philosophy

There are two audiences and two postures:

- **Debug mode.** Caress the new user. Every runtime failure should
  point at the source line that caused it. Every drop, every
  borrow, every dangling reference, every overflow comes with
  source positions, a clear English description, and a suggested
  fix where one exists. Performance is irrelevant, because the
  user is diagnosing. Memory cost is fine, because debug builds
  run on developer machines.

- **Release mode.** Maximize throughput and minimize footprint.
  Strip everything that's not load-bearing for correctness once
  the program is known to work. Trust the compiler's static
  analysis where it's sound, so there is no use-after-move
  tracking at runtime. Rely on the OS / glibc / hardware for the
  rest, so there is no poison-on-free, no live-set claim, etc.
  Crashes are acceptable diagnostics in production. The production
  team has cores + symbol files + stacktraces from another layer
  (Sentry, glog, etc.) and doesn't need the language to also hold
  their hand.

**No mode is ever a correctness gate.** Code that runs correctly
in debug must run correctly in release. The only differences are
diagnostic surface, runtime checks that the compiler couldn't
prove safe to elide, and source position metadata. If something
behaves differently across modes, it's a bug in mode handling.

**Every debug feature has a toggle.** If you want one specific
debug feature in production, or want to skip one specific feature
in development, reach for `--<feature>=on|off`. The flavor flags
(`--debug`, `--release`) are conveniences that expand into feature
toggle combinations, and individual toggles override.

---

## Mode selection

The compiler binary (`src/main.cpp`) supports two layers, applied
left-to-right so later args override earlier ones:

1. Flavor selection is
   `--mode=debug|debug-release|release|fast|minimal`, or its alias
   flags `--debug` / `--debug-release` / `--release` / `--fast` /
   `--minimal`. This expands to a `CompilerFlags` struct via
   `CompilerFlags::defaultsForMode` (`src/cajeta/compile/CompilerMode.h`).
2. Per-feature overrides are `--source-tags=on`, `--bounds=off`,
   etc., and each mutates one field of that struct after
   expansion.

The built-in default when no flavor flag is given is `debug`,
because we don't want a new user to ship a stripped binary by
accident.

> The compiler's own `--profile=<name>` flag is not a mode
> selector. It sets the active `@Profile` for component gating.
> Build-flavor profiles keyed in `cajeta.json` (a build-tool concept,
> `[profile.<name>]`-style, and any `CAJETA_MODE`-style env selection)
> are resolved by the build tool, which then passes the chosen
> `--mode`/`--<feature>` flags down to the compiler. See
> [`BuildTool.md`](BuildTool.md).

Example (compiler binary):

```sh
cajeta --release    demo.App.run src build/stdlib   # release flavor
cajeta --release --source-tags=on  demo.App.run src build/stdlib
                                                    # release + one debug feature opted in
cajeta --debug   --bounds=off      demo.App.run src build/stdlib
                                                    # debug + one feature opted out
```

---

## Mode profiles

The flavor flags expand into feature-toggle combinations.
Individual flags override.

| Feature                 | `--debug`  | `--debug-release` | `--release` | `--fast`   | `--minimal` |
|-------------------------|-----------|-------------------|-------------|-----------|-------------|
| `--bounds`              | on        | on                | on          | off       | off         |
| `--null-checks`         | on        | on                | on          | on        | off         |
| `--source-tags`         | on        | on                | off         | off       | off         |
| `--poison-free`         | on        | off               | off         | off       | off         |
| `--live-set`            | strict    | strict            | bounded     | bounded   | off         |
| `--drop-chain-validate` | on        | on                | off         | off       | off         |
| `--ub-traps`            | on        | on                | off         | off       | off         |
| `--use-after-move-rt`   | on        | on                | off         | off       | off         |
| `--overflow-checks`     | on        | on                | wrapping    | wrapping  | wrapping    |
| `--stack-trace-capture` | on        | on                | off         | off       | off         |
| `--diag-verbosity`      | verbose   | verbose           | normal      | normal    | terse       |
| `--diag-hints`          | on        | on                | off         | off       | off         |
| `--profile-counters`    | off       | on                | off         | off       | off         |

The IR optimization level (`--opt=O0|O1|O2|O3`) is a separate
axis. Each mode picks a default, `O0` for debug, `O2` for release
/ debug-release, and `O3` for fast (see
`CompilerFlags::defaultsForMode`). Debug-info emission is a
mode-driven internal toggle. LTO, PGO, and frame-pointer flags are
planned (see [`Compilation.md`](Compilation.md#optimization)), and
they would layer on top of the feature toggles here.

---

## Feature catalog

Each feature lists what it does, its debug + release defaults, its
toggle flag, and the runtime cost paid when enabled.

### `--bounds=on|off|trap`

Array bounds-check generation. `on` emits a comparison + branch
before every array index access. An index out of bounds is reported
with the array's size and ends the program. It is not an exception
a program can catch. `trap` ends the program with no message, through
an LLVM `@llvm.trap`, for the fastest possible bail-out. That is
still SIGILL and never silent UB. `off` elides the check.

`Cajeta.loadU64`, `Cajeta.storeU64` and `Cajeta.hashBytes` follow the
same setting. Their whole byte range has to lie in the array.

A `@Kernel` on the cpu backend follows it too, for every access to a
`KernelBuffer` argument. An access that would pass the buffer's end is
not made. The launch raises `XpuLaunchException`, which names the
kernel, the argument, the buffer's bytes and where the access starts,
and the next launch runs as usual. Under `trap` the program stops at
the access. A slice is checked against its own end. A kernel's own
`shared` arrays and local arrays are checked the same way against
their declared size, and a fill or copy is checked over its whole
length. An array whose every index is shown to stay inside it when the
kernel is built gets no check. That proof rests on the kernel's largest
block, `@Occupancy(maxThreads = N)` or the one block its launch sites
pass, so a launch with a larger block raises and runs nothing. The GPU
backends do not check by default. On amdgpu, building with
`CAJETA_XPU_GPU_CHECKS=1` in the environment checks every access the
same way: an access past an end is not made, the kernel goes on, and
the next `KernelStream.sync()` raises naming the kernel. The cpu
backend names the argument and the place as well.

A kernel's buffer parameter can state what it holds, `@Extent(n * m)`.
Under `on` and `trap` a launch works the extent out once, on the host,
whatever the backend, and a buffer that holds fewer elements raises
`XpuLaunchException` before anything runs. An access to that buffer is
then held to the extent, not to the buffer's length: an index inside the
buffer and past the extent is refused too. A buffer whose every index the
compiler shows under its extent gets no check, on the cpu and on amdgpu
with `CAJETA_XPU_GPU_CHECKS=1`. Under `off` an extent is not worked out.
`CAJETA_XPU_UNSTATED=1` at build lists each buffer that states no extent
and is checked at each access.

A kernel can state its grid the same way, `@Grid(x = (m / 4) * (n / 4))`.
Under `on` and `trap` a launch works it out with the extents, and a grid
larger than stated in a dimension, or one that cannot be worked out,
raises `XpuLaunchException` before anything runs. Under `off` it is not
worked out.

- Debug default: `on`. It is the most user-visible source of "why
  did my program crash?", so keep it loud.
- Release default: `on`. Bounds violations are real bugs even in
  production, and the cost (a compare + predictable branch) is
  amortized below the cache-line cost of the read anyway.
- Cost: one CMP + conditional branch per index access. At `-O2` and
  above an innermost loop whose indexes follow its counter tests its
  first and last index once, before it starts, and then runs without
  those checks. When the range does not fit, the loop runs as written
  and stops at the bad index. An index read from data is checked at
  every access.
- `CAJETA_BOUNDS_NOTE=1` in the compiler's environment prints a line
  per loop: whether its checks were proven before it, or why not.

### `--null-checks=on|off|trap`

Null-receiver checks before virtual dispatch + field load. `on`
raises `NullReferenceException`. `trap` branches to `@llvm.trap`
(SIGILL, no unwind) like `--bounds=trap`. `off` elides the check.

- Debug default: `on`.
- Release default: `on`. Same logic as `--bounds`.
- Off-default lives in `--minimal` where you've accepted that
  null receivers SEGV.
- Cost: one CMP per virtual call site that the compiler can't
  prove non-null. It is often elidable after an allocation site.

### `--source-tags=on|off`

Carry per-allocation source positions (file + line) on every
drop-chain entry and every live-allocation set record.
Diagnostics ("double-free attempted", "drop-chain assertion
failed") then print the alloc-site AND drop-site rather than only
an address. This is the first debug feature. See § Source-tagged
drop-chain entries below for the design.

- Debug default: `on`.
- Release default: `off`.
- Cost in debug: 16-24 extra bytes per chain entry (alloc-site +
  drop-site, file pointer + line). One extra arg per
  `__cajeta_drop_push` call (passed at codegen time). For typical
  programs with thousands of live drop entries, ~few hundred KB.
- Cost in release: zero. The extra fields aren't in the struct,
  and the debug-flavored helpers aren't linked.

### `--poison-free=on|off`

After every heap free, scribble the freed body with a recognizable
sentinel, `0xDEADBEEF` for words or `0xDB` for bytes. Pick one.
Use-after-free reads then return garbage instead of stale-but-
plausible data, and the sentinel is fast to recognize in a core
dump.

- Debug default: `on`.
- Release default: `off`. It doubles the memory bandwidth on every
  free, which is not worth it in production.
- Cost: one memset per `free()`. Width = allocation size.
- Optional escalation: track a "should-be-poisoned" flag in the
  live-set and assert on read (via a runtime `__cajeta_load_check`
  helper). That requires every field load to gate on the helper,
  so defer it to a later doc.

### `--live-set=strict|bounded|off`

The per-thread live-allocation set from `docs/specification/lang/FieldOwnership.md`
§ Solution B. It has three states:

- `strict` (debug): unbounded growth + rehash when load passes
  threshold. It never silently stops tracking. It asserts on
  suspicious states (e.g., adding an already-present address).
- `bounded` (release): fixed-capacity table (current 64K slots).
  Over the cap, warn once and stop tracking. Subsequent
  double-frees in that regime fall through to glibc's heap
  checker.
- `off` (minimal): the set isn't allocated, the auto-drop helpers
  don't check it, and free is unconditional. Aliased fields will
  double-free. The user has guaranteed via reasoning that no
  aliased fields exist, or has accepted the cost of glibc abort in
  production.
- Cost (strict / bounded): one `pthread_mutex_lock` + hash op +
  unlock per alloc and free. It is a single global bottleneck (see
  `docs/specification/lang/FieldOwnership.md` § Cost). Strict additionally
  pays rehash cost amortized across allocations.
- Cost (off): zero. But you'd better know what you're doing.

### `--drop-chain-validate=on|off`

Validate the drop chain at every push and pop with a linked-list
integrity check (prev pointer != obj address, no cycle, active
flag is 0 or 1, drop_fn is non-null when active). These are cheap
O(1) checks. On failure, log the entry's source tags and abort.

- Debug default: `on`.
- Release default: `off`.
- Cost: ~3 conditional branches per push/pop. They are mostly
  free, since the branches are predictable.

### `--ub-traps=on|off`

Generate `@llvm.assume` / explicit trap instructions for
operations the compiler knows are UB if their preconditions are
violated (signed overflow, shift-by-≥-width, divide by zero,
unaligned atomic). In release the compiler trusts the UB and
optimizes around it. In debug the trap fires before the optimizer
would have wrong-coded.

- Debug default: `on`. Catches the "compiler made my code do
  something weird" mystery early.
- Release default: `off`. Trust the spec.
- Cost: per operation, one CMP + branch.

### `--use-after-move-rt=on|off`

The compile-time use-after-move tracker (`MemoryModel.md` § Path-
based borrow tracking) catches most of these. The runtime backup
marks moved slots with a sentinel (`MOVED_OUT_BIT` in the slot's
header word) and traps if anything reads through them. It catches
indirection cases the static checker misses (e.g., moves
through a stored function pointer).

- Debug default: `on`.
- Release default: `off`. The static check is trusted.
- Cost: one CMP per read from a tracked slot.

### `--overflow-checks=on|off|wrapping`

Integer overflow behavior. `on` traps. `wrapping` is
two's-complement modular arithmetic. `off` is undefined behavior,
and the compiler may assume no overflow and optimize accordingly.

- Debug default: `on`.
- Release default: `wrapping`. Trapping in production is a
  reliability risk, since a single bad arithmetic op kills the
  process. Wrapping is well-defined.
- Cost: one branch per arithmetic op (compiler combines for
  fused checks).

### `--stack-trace-capture=on|off`

When an exception is thrown, capture the fiber's stack via
`backtrace(3)` and attach it to the exception. The system default
catch (`ErrorModel.md` § System default catch) symbolizes the
addresses via DWARF + cajeta source maps and prints
`com.example.Foo::bar (Foo.cajeta:42)` instead of `0x55a3...`.

- Debug default: `on`.
- Release default: `off`. Backtrace is ~1µs per throw, and that
  matters in latency-bound code. Tooling like Sentry / glog
  captures stacks at a higher layer for production.
- Cost: ~30 frame walks per throw + symbolization on print.

### `--diag-verbosity=terse|normal|verbose`

Compile-time diagnostic verbosity. `verbose` prints code samples
with the offending span underlined, suggests fixes when one
exists, and links to the relevant doc URL. `normal` is the
default. `terse` is one line per diagnostic for CI parsing.

- Debug default: `verbose`.
- Release default: `normal`.
- Affects the compiler's output. The runtime is unaffected.
- Cost: build-time only.

### `--diag-hints=on|off`

Whether the compiler offers "did you mean..." suggestions for
typos in identifiers, recommends `#`-transfer when a borrow
violates lifetime, suggests `@SuppressLint("...")` for repeated
ignored warnings, etc.

- Debug default: `on`.
- Release default: `off`. This suppresses noise on CI.
- Affects the compiler's output.

### `--diag-format=text|json`

The format of the compiler's diagnostics. It is independent of
`--diag-verbosity`, which controls their detail. `text` is the
human-readable default, unchanged free-text on stderr. `json`
emits NDJSON, one self-contained JSON object per line on stderr,
so tools consume structured diagnostics instead of regex-scraping.
The IntelliJ plugin and build tool are the consumers (see
`specs/archive/idea-build-toolwindow-spec.md` §1.5.1).

Each line is one diagnostic:

```json
{"severity":"error","code":"CAJETA_ERROR_UNRESOLVED_TYPE","message":"unresolved type 'Foo' in local variable declaration","file":null,"line":null,"column":null}
{"severity":"error","code":"syntax","message":"mismatched input ';' expecting ...","file":"/abs/path/Test.cajeta","line":4,"column":17}
```

- `severity`: `"error"` \| `"warning"` \| `"note"`.
- `code`: the compiler error id (semantic errors) or `"syntax"` (parser/lexer). May be null.
- `message`: the human message. `file` / `line` / `column`: source location when
  known (1-based line/column), else JSON null. Syntax errors carry
  a precise location. Semantic errors carry one once their site is
  migrated, and the flagship unresolved type does. Un-migrated
  sites still report null location.
- **Collect-and-continue** (`--lint` and full compile;
  `docs/specs/diagnostic-engine-spec.md`,
  `docs/specs/collect-continue-compile-spec.md`): recoverable
  semantic errors are reported to a diagnostic engine and
  recovered, and the compiler does not abort on the first. The
  failed resolution yields an error type so analysis continues. A
  file surfaces all its migrated pre-codegen semantic errors at
  once, sorted by span and deduped. Full compile gates the codegen
  loop + artifact emit on the engine being error-free. A broken
  tree reports every error and writes no artifact, and a clean
  tree compiles unchanged. Migration is incremental. An
  un-migrated site still throws and is folded into the engine as
  one fatal diagnostic.
- The remaining sub-phase is codegen-in-collect-mode. It runs
  codegen over error types with per-site absorption, where an
  operation on an error type yields an error type and no secondary
  diagnostic, plus IR-safe error values, so use-site /
  type-mismatch / unknown-method errors are collected too. It is
  per-codegen-site work, since there is no central assignability
  predicate, and it needs IR that survives error subtrees. It is
  its own effort.
- Mode-independent (unchanged by `--debug`/`--release`/etc.). The default is `text`.
- A clean compile emits nothing. Consumers should skip any non-`{` line defensively.

#### Where a diagnostic points (compiler-jsonl 1.2)

`file`, `line` and `column` are always the place to show the user,
the nearest source text a person can open. Since 1.2 a diagnostic also says what kind of place
that is, in `at`, and generated code and non-source subjects say what produced
them. A reader that ignores the new fields sees exactly what it saw under 1.1.

| `at` | `file` holds | Extra fields |
|---|---|---|
| `source` | a project file | none |
| `stdlib` | `<stdlib>/cajeta/...` | none |
| `archive` | `name-1.2.3.cja!pkg/File.cajeta` | `archive`, the `.cja` |
| `generated` | the declaration that asked for the code | `via`, `from` |
| `artifact` | the subject's source declaration, or null | `artifact` |
| null | null | none |

Generated code points at what asked for it. A template instantiation points at
the line that instantiated it. A codec (JSON, CSV, Protobuf, Ion, Avro, a frame's
CSV loader) points at its record. A generated default constructor points at its
class. When generated code is nested, the location is the outermost request.
`via` names the generator and is free text. The compiler writes
`template`, `default-constructor` and `<label>-synthesizer`. `from` is the generator's own
source position, such as the template line where the error is:

```json
{"kind":"diagnostic","severity":"error","code":"CAJETA_ERROR_MEMBER_NOT_FOUND","message":"no member 'weight' on 'test.Cell'","file":"src/test/Use.cajeta","line":16,"column":9,"origin":"project","at":"generated","via":"template","from":{"file":"src/test/Use.cajeta","line":11,"column":35}}
{"kind":"diagnostic","severity":"error","code":"CAJETA_ERROR_NO_MATCHING_CONSTRUCTOR","message":"no matching constructor `Weird()` on `test.Weird`. ...","file":"src/test/Use.cajeta","line":10,"column":14,"origin":"project","at":"generated","via":"json-synthesizer","from":{"file":"<stdlib>/cajeta/codec/json/Json.cajeta","line":266,"column":21}}
```

A subject that is not source carries an `artifact` naming its `kind`, its `name`
and, for a kernel, its `target`. A kernel the gate refuses points at the
kernel's declaration. A wrong `cajeta.json` field names its key path. A failed
build step names the step and has no location:

```json
{"kind":"diagnostic","severity":"error","code":"CAJETA_ERROR_XPU_KERNEL_GATE","message":"[xpu-kernel-skipped] bad: no cpu device code — ...","file":"src/test/M.cajeta","line":6,"column":24,"origin":"project","at":"artifact","artifact":{"kind":"kernel","name":"bad","target":"cpu"}}
{"kind":"diagnostic","severity":"error","code":"CAJETA_ERROR_MANIFEST","message":"field 'version' must be a string","file":"./cajeta.json","line":null,"column":null,"origin":"project","at":"artifact","artifact":{"kind":"manifest","name":"details.version","target":null}}
{"kind":"diagnostic","severity":"error","code":"CAJETA_ERROR_BUILD_STEP","message":"build: compiler exited 1","file":null,"line":null,"column":null,"origin":"project","at":"artifact","artifact":{"kind":"build-step","name":"task 'build' actions[0] (build)","target":null}}
```

Text diagnostics carry one trailing clause for generated code, and none for
source:

```
cajeta: src/test/Use.cajeta:16:9: CAJETA_ERROR_MEMBER_NOT_FOUND: no member 'weight' on 'test.Cell' (in code generated by template from src/test/Use.cajeta:11)
```

The schema is `specs/schemas/compiler-jsonl.schema.json`.

### `--lint <file>`

Run the diagnostic passes over one source file and report
diagnostics, without a build. There is no codegen, no linking, no
artifact, and no entry-method. It is a distinct mode (like
`archive` / `jit-run`). `<file>` is the sole positional, and the
three-positional `<entry-method> <source-root> <archive-root>`
compile path does not apply.

```
cajeta --lint path/to/File.cajeta                     # text diagnostics
cajeta --lint path/to/File.cajeta --diag-format=json  # NDJSON (IDE editor tier)
cajeta --lint /tmp/buf.cajeta --source-root proj/src --shadow proj/src/app/File.cajeta --diag-format=json
```

- Runs stdlib load → parse → placeholder/prototype/advice/dependency-graph passes, then
  stops before codegen. It surfaces the same diagnostics a full
  compile's front-end does, syntax with precise locations and
  semantic via error id + message.
- Honors `--diag-format` exactly as a full compile (text default; `json` = NDJSON on
  stderr, nothing on stdout).
- Exit code: `0` iff no error-severity diagnostic, and non-zero
  otherwise. A missing `<file>` fails with a clear message and
  never the compile usage banner.
- The IntelliJ plugin's editor-annotation tier (`CajetacRunner`) drives this mode.

**`--source-root <root>`** (optional) resolves `<file>`'s
references against the whole project. Every `.cajeta` under
`<root>` is parsed for its signatures only, front-end with no
codegen, which is the same work `--classpath` does for `.cja`
deps, and registered as context. Only `<file>`'s diagnostics are
reported. A broken sibling is skipped, and it never aborts or
pollutes the linted file. This is what makes `foo.bar()` on a sibling-file type resolve
instead of squiggling. A non-directory `--source-root` fails clearly.

**`--shadow <realpath>`** (optional, with `--source-root`) skips
`<realpath>` in the root walk so the linted `<file>` (a staged,
unsaved editor buffer) replaces its on-disk twin. The edited
content is analyzed, with no duplicate-definition clash. It is a
no-op if `<realpath>` is not under `<root>`.

- **Remaining follow-up (separate effort):** semantic diagnostics
  are still `throw`-based, single-shot and location-less, so the
  linted file still yields one semantic diagnostic at no precise
  offset. Making them collect-and-continue with spans (multiple,
  located semantic squigglies) is its own diagnostics-architecture
  rework (see `docs/specs/lint-source-root-spec.md` §1.4).
  `--source-root` removes false cross-file positives. It does not
  change that.

### `--profile-counters=on|off`

Emit per-method invocation counters + per-method total wall-time
tallies. They are sampled and low-overhead, bumped on entry, with
time read on exit, never serialized at runtime, and dumped via
`Cajeta.profileSnapshot()`. They are used to drive `--pgo=use` in
a later release-flavor build.

- Debug default: `off` (perturbs timing).
- Release default: `off`.
- `--debug-release` default: `on` (the canonical "instrument to
  collect PGO" build).
- Cost: ~2 instructions per method entry. A per-method atomic on
  hot paths can dominate, so use it only when collecting profiles.

---

## Source-tagged drop-chain entries (debug feature #1)

This is the first concrete debug-mode feature. The goal is that
when ANYTHING goes wrong with a drop, the runtime can print
exactly which source allocation and which source drop site are
involved. That covers a chain assertion failure, a double-free
detected by glibc, a poison-byte tripped by a use-after-free read,
and an abort inside a destructor.

### Today (release-shape)

```c
struct cajeta_drop_entry {
    void* obj;
    void (*drop_fn)(void*);
    struct cajeta_drop_entry* prev;
    int8_t active;
    /* 7 bytes pad to 32 */
};
```

`__cajeta_drop_push(entry, obj, drop_fn)` records the first
three. Pop runs `drop_fn` if `active` is set.

When something fails, the only thing the runtime can print is
the address. That is not useful.

### Debug-shape

```c
struct cajeta_drop_entry_debug {
    void* obj;                      /* +0  */
    void (*drop_fn)(void*);         /* +8  */
    struct cajeta_drop_entry_debug* prev; /* +16 */
    int8_t active;                  /* +24 */
    int8_t _pad[3];                 /* +25 */
    int32_t alloc_line;             /* +28 */
    const char* alloc_file;         /* +32 */
    int32_t drop_line;              /* +40 */
    int32_t _pad2;                  /* +44 */
    const char* drop_file;          /* +48 */
    /* 56 bytes */
};
```

That is 24 extra bytes per entry, which doubles the chain entry storage.

`__cajeta_drop_push_debug(entry, obj, drop_fn, alloc_file,
alloc_line)` records alloc-site at push time.

`__cajeta_drop_pop_run_debug(entry, drop_file, drop_line)`
records drop-site at pop time, then fires drop_fn.

### Compiler-side codegen

Each AST node carries a source position (file, line, column).
The codegen sites for chain pushes are:

- `LocalVariableDeclaration::emitDropEntryFor` passes the LVD
  expression's file/line.
- `LocalVariableDeclaration::emitDropEntryForFn` passes the same.
- The `Expression.cpp` task-spawn drop push passes the spawn site.
- Aggregate-init move-deactivation paths pass the same.

In debug mode each emits `__cajeta_drop_push_debug` with two extra
args. In release mode each emits `__cajeta_drop_push` with the
original three.

For pops, the codegen sites are inside `Statement.cpp` (block-
exit pop emission) and `Expression.cpp` (early-return /
exception-unwind pops). Each passes the closing-brace position
(for block exit) or the return position (for early returns).

### Runtime-side use of the tags

The tags are queried only on failure. There are three diagnostic sites:

1. **Live-set assertion.** `live_set_add` on a strict (debug)
   build sees an already-present address. Print:

   ```
   cajeta debug: live-allocation set saw duplicate address 0x55a3...
     First registered at: src/main/cajeta/com/example/Foo.cajeta:42
     This registration:   src/main/cajeta/com/example/Foo.cajeta:68
   ```

2. **Drop-chain integrity check.** `drop_pop_run_debug` checks
   `prev` integrity and active-flag values. On failure:

   ```
   cajeta debug: drop-chain entry corrupted at pop.
     Entry alloc'd at:  src/main/cajeta/com/example/Foo.cajeta:42
     Drop attempted at: src/main/cajeta/com/example/Foo.cajeta:67
     Address:           0x55a3a8...
     Likely cause:      stack frame ran past entry's lifetime.
   ```

3. **Glibc abort handler.** Install a SIGABRT handler that walks
   the per-thread chain backwards and prints the head entry's
   tags. It catches the common case of "glibc detected
   heap corruption mid-destructor."

### Storage cost summary

| Mode    | Entry size | Per-1000-entries |
|---------|------------|------------------|
| Release | 32 B       | 32 KB            |
| Debug   | 56 B       | 56 KB            |

Add the `const char*` table, one entry per source file used, held
as a module-global LLVM constant. It is negligible.

### Implementation phasing

1. Add `cajeta_drop_entry_debug` struct to runtime.
2. Add `__cajeta_drop_push_debug` / `__cajeta_drop_pop_run_debug`
   variants.
3. Compiler-side, a single `debugMode` bool on `CajetaModule`
   reads `--source-tags=on|off` (default per flavor).
4. Each `emitDropEntry*` codegen site picks the variant + struct
   size based on `debugMode`.
5. Add the SIGABRT handler in debug-only runtime init.
6. Tests: a `DebugDiagnosticsTests` suite that intentionally
   triggers each diagnostic site and asserts the printed output
   contains the expected file:line.

---

## Mode-conditional codegen

How the same compiler emits different IR per mode:

- A single `CompilerMode` enum on the top-level `Compiler` (and
  threaded onto `CajetaModule`).
- Per-feature toggles (a struct or hash of bools) computed from
  the flavor flag + per-feature overrides at CLI parse time.
- Codegen sites that vary by mode check the toggle and emit
  different IR / different runtime helper names. Each toggle is
  one branch in the codegen, and the emitted IR has zero overhead
  from the toggle itself.
- Runtime helpers come in matched pairs where they differ
  (`__cajeta_drop_push` / `__cajeta_drop_push_debug`,
  `__cajeta_free` / `__cajeta_free_poisoning`). Both live in the
  runtime bitcode, and only the one the codegen calls gets linked
  in. The other is dead-stripped from the final binary in
  `--release` builds.

There is one runtime. The compiler picks which
symbols to reference. This keeps the runtime maintainable and
guarantees the debug + release paths share underlying state
(e.g., the live-set struct layout) where it matters.

---

## Phasing

Implementation order, smallest first:

1. **Source-tagged drop-chain entries** (this doc § above). It is
   the foundation that all other diagnostics build on.
2. **SIGABRT handler** that walks the chain and prints head
   entry's source tags. It is immediately useful, because it turns
   every glibc abort into something diagnosable.
3. **`--live-set=strict`** with assert-on-duplicate behavior.
   It catches a class of compiler-codegen bugs in the live-set hook.
4. **`--poison-free`**. It is a simple memset-on-free.
5. **`--drop-chain-validate`**. It is cheap and high-value.
6. **`--diag-hints`** (compile-time only). It is quality of life
   for the diagnostic verbosity work.
7. **Stack-trace capture on throw**. It requires symbol-map
   plumbing.
8. **`--use-after-move-rt`**. It is niche, and static analysis
   catches most.
9. **`--profile-counters`**. It is the foundation for PGO and is
   independent of the rest.

The flavor-flag plumbing in `Compilation.md` exists already, and
each feature here gets a CLI flag wired in as it lands. Flavor
defaults aren't binding until enough features land to give the
flavor meaningful semantics. Until then, individual flags are the
supported surface.

---

## Open questions

- **Per-feature flag scoping.** Are toggles per-module (you can
  build one source file with `--source-tags=on` and link with
  release modules) or whole-program? The lean is whole-program,
  because module granularity would mean the runtime needs both
  struct shapes coexisting, which is the complexity we're
  explicitly avoiding.
- **`cajeta.json` profile syntax.** The manifest is JSONC and not
  TOML. A `settings.profiles` block mirroring Cargo's
  `[profile.dev]` / `[profile.release]` shape is the lean. It is
  resolved by the build tool, which passes the chosen `--mode` to
  the compiler.
- **Trap vs throw on `--bounds=on`.** Today the bounds check
  raises an exception. Should debug mode trap (faster, shows in
  a debugger as a clean SIGILL with a source map entry) while
  release throws (so user code can catch)? The lean is to keep
  both as throws and introduce `--bounds=trap` as the explicit "I
  want a trap" knob. Document it under the feature.
- **Cross-mode archive linking.** A library compiled in
  `--release` is consumed by a `--debug` app build. Today the
  archive includes pre-compiled IR. The consumer's mode wins on
  consumer-side codegen, but the library's `__cajeta_drop_push`
  calls were emitted in release shape and can't grow to debug. The
  lean is to document that source tags + poison + similar features
  cover only code compiled in the same invocation. Library code
  remains in its own mode and crosses the boundary "blind." A
  later mechanism could re-compile library bitcode in the
  consumer's mode at link time, but that's a v2 concern.
- **Should `--minimal` exist?** "No safety nets, smallest
  possible binary" is a real audience (embedded, microservices,
  WASM) but the surface is wide. The lean is to keep it, with the
  defaults shown in § Mode profiles. Document it as "you have
  guaranteed correctness via reasoning."
