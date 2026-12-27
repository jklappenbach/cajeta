#!/bin/bash
# Run Cajeta tests. No args = full suite (parallel across cores); otherwise
# treat each arg as a test filter pattern (suite name, full test name, or
# wildcard) and run serially with raw gtest output.
#
# Examples:
#   ./cajeta_tests.sh                              # everything (parallel, compact summary)
#   ./cajeta_tests.sh BinaryOpTests                # whole BinaryOpTests suite (serial)
#   ./cajeta_tests.sh BinaryOpTests.intAdd         # one specific test (serial)
#   ./cajeta_tests.sh BinaryOpTests CompareTests   # multiple suites (serial)
#   ./cajeta_tests.sh 'Fp*'                        # gtest wildcard (serial)
#   ./cajeta_tests.sh --gtest_brief=0              # raw passthrough for flags
#   ./cajeta_tests.sh shard=16                     # 16 parallel workers (default 32)
#   ./cajeta_tests.sh stop                         # kill every running test/shard
#
# Anything beginning with `--` is passed straight to the test binary, so any
# gtest flag works. `shard=N` sets the number of parallel workers. The lone arg
# `stop` kills all running cajeta tests.
#
# Execution model (parallel path): N workers each pull tests from their own
# bucket and run EACH test in its OWN process with a per-test timeout. A
# genuinely hung test costs at most TEST_TIMEOUT seconds (then it is killed and
# recorded as a timeout) — it does not stall its whole worker or the run. There
# is no per-shard wall-clock cap, and timed-out tests are NOT re-run.
#
# Knobs:
#   NO_BUILD=1   skip the incremental build step
#   PARALLEL=0   force serial run even without filters
#   PARALLEL=1   force parallel run even with filters
#   PARALLEL=N   use N workers (same as shard=N; shard=N takes precedence)
#   VERBOSE=1    in parallel mode, dump each shard's full gtest output
#   TEST_TIMEOUT=N  per-test wall-clock FLOOR in seconds (default 120). A test
#                that runs longer is killed and reported as a timeout; the rest
#                of its worker's tests continue. This is a HANG bound, not a
#                speed limit: a test with measured history (the durations TSV)
#                gets max(TEST_TIMEOUT, measured * BATCH_SLACK), so a slow-but-
#                healthy test is not reported as a timeout. BATCH_CAP bounds it.
#   BATCH_SLACK=N  multiplier on a test's/chunk's MEASURED duration when deriving
#                its timeout (default 3). Covers sweep contention vs a quiet
#                measurement. WEIGHTED=0 disables the duration-aware path and
#                restores the flat count-based budgets.
#   PROGRESS=N   (parallel, non-interactive) seconds between progress polls
#                (default 5; PROGRESS=0 turns it off). Every finished test is
#                printed as it lands, and a heartbeat names each shard's
#                running test when nothing has finished for HEARTBEAT seconds
#                (default 60). The poll runs in this shell and only reads the
#                shard files, so it does not touch the tests' own timing.
#   KEEP_LOGS=dir  (parallel mode only) persist each shard's raw output —
#                the full per-test gtest text including assertion detail and
#                the synthetic >>> CRASH / >>> TIMEOUT markers — into `dir`
#                before the shard tmpdir is deleted. Relative paths resolve
#                against the repo root (this script cd's there); CI uses
#                KEEP_LOGS=run-logs (gitignored) and uploads it as an
#                artifact so a failing platform leg can be diagnosed from
#                the run page without reproducing on that platform.
#   REUSE=0      every test process compiles the stdlib itself (no shared
#                stdlib dylib, no prime cache); the serial path always does.
#   PRIME=0      skip the prime-once step that fills the stdlib object cache
#                before the shards start (each shard then primes itself).
#   FORK=0       a process per chunk instead of one fork server per shard
#                that primes once and forks a child per chunk (Linux default);
#                FORK=1 forces the server elsewhere.
#   CAJETA_PRIME_CACHE=0    no stdlib object cache at all; CAJETA_PRIME_CACHE_DIR
#                relocates it from .cajeta/cache/prime. Warm/cold: the first
#                sweep after a compiler change is cold (the prime step compiles
#                and stores one ~10 MB object), every later sweep is warm.
#                Wipe it with `rm -rf .cajeta/cache/prime`.

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

# `stop` subcommand: kill every running cajeta test process — the test binary
# (direct runs and `timeout`-wrapped parallel shards) plus any other
# cajeta_tests.sh runner instances — so a hung or runaway run can be cleared
# with `./cajeta_tests.sh stop`. Handled before the build step so it never
# triggers a compile. Matching is deliberately precise: the binary is matched by
# its *process name* (`pgrep -x cajeta_test`) — so a command that merely mentions
# the path (a grep, an editor, this script's own argv) is never hit — and a
# runner only counts if it is a *shell executing this script* — never this `stop`
# invocation, another `stop`, an editor with the file open, or this `pgrep`.
# `stress` — run ONLY the stress battery (test/stress_filter.txt), which the
# default sweep excludes. Reuses the CAJETA_TESTS_FILE injection seam.
if [ "${1:-}" = "stress" ]; then
    shift
    _stress_src="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/test/stress_filter.txt"
    [ -f "$_stress_src" ] || { echo "error: $_stress_src not found" >&2; exit 1; }
    _stress_tmp="$(mktemp)"
    grep -vE '^\s*(#|$)' "$_stress_src" > "$_stress_tmp"
    export CAJETA_TESTS_FILE="$_stress_tmp"
    export PARALLEL="${PARALLEL:-1}"
fi

if [ "${1:-}" = "stop" ]; then
    self=$$
    victims=()
    # 1. The test binary itself (direct + timeout-wrapped shards), matched by
    #    process name so only real running binaries are hit.
    while IFS= read -r pid; do
        [ -n "$pid" ] && [ "$pid" != "$self" ] && victims+=("$pid")
    done < <(pgrep -x cajeta_test 2>/dev/null || true)
    # 2. Other runner-script instances: a shell whose argv runs cajeta_tests.sh
    #    with something other than `stop`. Inspect each candidate's argv so we
    #    don't kill an editor or a second `stop`.
    while IFS= read -r pid; do
        [ -z "$pid" ] || [ "$pid" = "$self" ] && continue
        args=$(ps -o args= -p "$pid" 2>/dev/null) || continue
        # Skip `-c` invocations (a command string that merely mentions the path,
        # e.g. another tool or `bash -c`), and any `stop` invocation. A genuine
        # runner is a shell with the script as its program argument.
        case "$args" in *" -c "*) continue ;; esac
        case "$args" in
            *sh*cajeta_tests.sh*)
                case "$args" in *" stop"|*" stop "*) continue ;; esac
                victims+=("$pid") ;;
        esac
    done < <(pgrep -f 'cajeta_tests\.sh' 2>/dev/null || true)
    # Dedup.
    if [ ${#victims[@]} -gt 0 ]; then
        IFS=$'\n' victims=($(printf '%s\n' "${victims[@]}" | sort -un)); unset IFS
    fi
    if [ ${#victims[@]} -eq 0 ]; then
        echo ">> No running cajeta tests found."
        exit 0
    fi
    echo ">> Stopping ${#victims[@]} cajeta test process(es): ${victims[*]}"
    kill "${victims[@]}" 2>/dev/null || true
    # Give them a moment to unwind, then SIGKILL any straggler that ignored TERM.
    sleep 1
    for p in "${victims[@]}"; do
        if kill -0 "$p" 2>/dev/null; then kill -9 "$p" 2>/dev/null || true; fi
    done
    echo ">> Done."
    exit 0
fi

TEST_BIN="${TEST_BIN:-build/test/cajeta_test}"

# CAJETA_TESTS_FILE injects a pre-discovered test list (one Suite.test per line),
# used by test/harness/suite_split_test.sh to exercise the scheduler without a
# built binary. When set, skip the build guards + the binary-existence check —
# nothing is compiled or executed (the harness tests only run PLAN_ONLY).
if [ -z "${CAJETA_TESTS_FILE:-}" ]; then
    if [ ! -f "build/build.ninja" ]; then
        echo ">> No build/ found, running ./setup.sh"
        ./setup.sh
    fi

    if [ -z "${NO_BUILD:-}" ]; then
        ./build.sh
    fi

    if [ ! -x "$TEST_BIN" ]; then
        echo "error: $TEST_BIN not built" >&2
        exit 1
    fi
fi

# Split args: anything starting with `--` is a gtest flag, the rest are filter
# patterns we join with `:` and hand to --gtest_filter.
flags=()
patterns=()
shard_arg=""
for arg in "$@"; do
    case "$arg" in
        shard=*) shard_arg="${arg#shard=}" ;;
        --*) flags+=("$arg") ;;
        *)   patterns+=("$arg") ;;
    esac
done

# Decide parallel vs serial. Default: parallel when no patterns AND no
# gtest flags that change discovery (e.g. --gtest_list_tests). Filtered
# runs default to serial — typically a small set the user wants to read.
should_parallel=0
if [ ${#patterns[@]} -eq 0 ]; then
    should_parallel=1
fi
for f in "${flags[@]}"; do
    if [[ "$f" == --gtest_list_tests* ]] || [[ "$f" == --gtest_filter=* ]]; then
        should_parallel=0
    fi
done
case "${PARALLEL:-}" in
    0) should_parallel=0 ;;
    1) should_parallel=1 ;;
    [2-9]|[1-9][0-9]*) should_parallel=1 ;;
esac
# An explicit shard=N always means "run the parallel path with N workers".
if [[ "$shard_arg" =~ ^[0-9]+$ ]] && [ "$shard_arg" -ge 1 ]; then
    should_parallel=1
fi

# Serial path — preserve the original behavior verbatim.
if [ "$should_parallel" = "0" ]; then
    if [ ${#patterns[@]} -gt 0 ]; then
        filter=""
        for p in "${patterns[@]}"; do
            # Append `.*` to bare suite names so `BinaryOpTests` runs the whole suite.
            if [[ "$p" != *.* && "$p" != *\** ]]; then
                p="${p}.*"
            fi
            if [ -z "$filter" ]; then
                filter="$p"
            else
                filter="${filter}:${p}"
            fi
        done
        flags+=("--gtest_filter=$filter")
    fi
    if ! printf '%s\n' "${flags[@]}" | grep -q '^--gtest_brief'; then
        flags+=(--gtest_brief=1)
    fi
    echo ">> CAJETA_SOURCE_ROOT=\"$SCRIPT_DIR\" $TEST_BIN ${flags[*]}"
    exec env CAJETA_SOURCE_ROOT="$SCRIPT_DIR" "$TEST_BIN" "${flags[@]}"
fi

# --------------------------------------------------------------------------
# Parallel path. Steps:
#   1. List every test via --gtest_list_tests.
#   2. Round-robin into N buckets (N = nproc, or override via PARALLEL=N).
#   3. Spawn each bucket as a child process with its own --gtest_filter.
#   4. Wait, parse each shard's gtest summary, aggregate, print a compact
#      report. Surface crashing shards by name + last test that started.
#   5. Exit non-zero if anything failed or crashed.
# --------------------------------------------------------------------------

# Disable job-control monitoring so bash doesn't print its own
# "Segmentation fault" / "Aborted" lines when a child shard's test binary
# crashes. The aggregator below picks up the non-zero exit code from
# $exit_file and reports the offending shard cleanly.
set +m

# Stdlib reuse (parallel sweep only): prime the stdlib ONCE per suite-process,
# JIT it once into a shared stdlib dylib, and share both across that process's
# tests, instead of re-parsing, re-codegen'ing and re-JITing the stdlib for
# every test. This is the dominant speed lever for a full sweep
# (many-hours -> ~1.3h) and — because each process finishes far sooner — it also
# LOWERS sustained memory pressure vs the non-reuse path. Correct as of the
# per-thread reuse gate (concurrent-compile) + wildcard-array-element fix; the
# harness still auto-falls-back per-test on any reuse hazard. On by default here;
# opt out with REUSE=0. Serial single-suite/-test runs (the debug path, exec'd
# earlier) stay fully isolated — reuse never changes what a dev is debugging.
# Exported so every shard child process inherits it.
# The stdlib dylib's machine code is kept across processes under
# .cajeta/cache/prime/obj (keyed by the stdlib bitcode digest and the host
# target); CAJETA_PRIME_CACHE=0 disables it, CAJETA_PRIME_CACHE_DIR relocates it.
if [ "${REUSE:-1}" != "0" ]; then export CAJETA_STDLIB_REUSE=1; else unset CAJETA_STDLIB_REUSE; fi

# Determine the worker count = the number of concurrent test processes. An
# explicit `shard=N` / PARALLEL=N is honored verbatim (the caller asked for it).
# Otherwise the default is MEMORY-AWARE: use every core, but cap so the
# concurrent suite-processes can't exhaust RAM and swap-thrash / OOM. Each
# suite-process peaks around 0.4-0.9 GB under reuse (measured); budget
# PER_PROC_MB conservatively and size against CURRENTLY-available RAM, so the run
# automatically backs off when the box is already loaded (e.g. a second sweep in
# a sibling repo) and uses full width when it's idle.
if [[ "$shard_arg" =~ ^[0-9]+$ ]] && [ "$shard_arg" -ge 1 ]; then
    shards="$shard_arg"
elif [[ "${PARALLEL:-}" =~ ^[0-9]+$ ]] && [ "${PARALLEL}" -gt 1 ]; then
    shards="${PARALLEL}"
else
    cores=$(nproc 2>/dev/null || echo 8)
    avail_mb=$(awk '/^MemAvailable:/{print int($2/1024)}' /proc/meminfo 2>/dev/null)
    [ -z "$avail_mb" ] && avail_mb=$(( cores * 2048 ))   # /proc absent (macOS): assume ~2GB/core
    per_proc_mb="${PER_PROC_MB:-1300}"
    mem_cap=$(( avail_mb * 3 / 4 / per_proc_mb ))        # spend ~75% of available RAM
    [ "$mem_cap" -lt 1 ] && mem_cap=1
    shards=$cores
    [ "$shards" -gt "$mem_cap" ] && shards=$mem_cap
    echo ">> Auto shards=$shards (cores=$cores, availRAM=${avail_mb}MB, ~${per_proc_mb}MB/proc; override with shard=N or PER_PROC_MB=)" >&2
fi
[ "$shards" -lt 1 ] && shards=1

# Per-test wall-clock timeout. A single test that exceeds this is killed and
# recorded as a timeout; its worker moves on to the next test. There is no
# per-shard cap — a worker runs until its whole bucket is exhausted.
TEST_TIMEOUT="${TEST_TIMEOUT:-120}"

# Duration-weighted scheduling (perf). Persist per-test wall-clock (ms) across
# runs and pack shards by MEASURED time instead of test count, so a cluster of
# slow tests (e.g. device/GPU suites) doesn't become the long pole that bounds
# the whole sweep. The file is a plain `Suite.test<TAB>ms` TSV, gitignored,
# updated after every run (tests not run this time keep their prior value).
# Opt out with WEIGHTED=0.
#
# COLD START: a fresh clone and every CI runner have no local history, which
# silently degraded packing back to count-based (every test = DEFAULT_TEST_MS)
# — the very long-pole imbalance this scheduler exists to remove. So reads fall
# back to a CHECKED-IN seed of measured per-test times. Writes always go to the
# local file, which starts as `seed + this run's timings` and drifts toward the
# host's own measurements. Refresh the seed with scripts/update-test-durations.sh.
DURATIONS_FILE="${CAJETA_TEST_DURATIONS:-$SCRIPT_DIR/.test-durations.tsv}"
DURATIONS_SEED="${CAJETA_TEST_DURATIONS_SEED:-$SCRIPT_DIR/test/test-durations.seed.tsv}"
# Per TEST, and the LARGER of the two — not one file wholesale.
#
# Picking a file looks equivalent and is not. The local file is built from the
# tests a run actually completed, so it is routinely INCOMPLETE, and a
# non-empty one then shadowed the seed for every test it happened to be
# missing. MEASURED: ForkPerTestModeTests.matchesSerialAndPrimesOnce (seed
# 219s), ResampleTests.downsampleAlignmentDynamicFormAndFailLoudMatrix (266s)
# and SortJoinTests.sortOrderJoinFamilyKeyErrorsAndPushdownMatrix (295s) were
# all absent locally, so each fell to the 120s floor, was killed as a TIMEOUT,
# recorded no duration BECAUSE it was killed, and was therefore still absent
# next run. Three healthy tests reported as hangs, every sweep, with the answer
# already checked in one file away.
#
# The max() matters for a second, sneakier case: a local entry can be present
# but far too SMALL, because a test that fails fast records how long it took to
# FAIL. IncrementalBuild.TourSmokeBuildsIncrementally sat at 98s locally (it
# died on its first build) against 632s in the seed; once fixed it runs 297s,
# so a live-wins budget of 98s*BATCH_SLACK would have converted the failure
# straight into a timeout. A budget is a safety bound — taking the larger of
# what we know is the conservative direction, and BATCH_SLACK scales it anyway.
if [ -s "$DURATIONS_FILE" ] && [ -s "$DURATIONS_SEED" ]; then
    _durmerged="${DURATIONS_FILE}.merged.$$"
    if awk -F'\t' '
            FNR==NR { if ($1 != "") d[$1] = $2; next }
            { if (!($1 in d) || $2+0 > d[$1]+0) d[$1] = $2 }
            END { for (k in d) print k "\t" d[k] }
        ' "$DURATIONS_FILE" "$DURATIONS_SEED" > "$_durmerged" 2>/dev/null \
       && [ -s "$_durmerged" ]; then
        mv "$_durmerged" "$DURATIONS_FILE" 2>/dev/null || rm -f "$_durmerged"
    else
        rm -f "$_durmerged"
    fi
    DURATIONS_READ="$DURATIONS_FILE"
elif [ -s "$DURATIONS_FILE" ]; then
    DURATIONS_READ="$DURATIONS_FILE"
elif [ -s "$DURATIONS_SEED" ]; then
    DURATIONS_READ="$DURATIONS_SEED"
else
    DURATIONS_READ="/dev/null"
fi
DEFAULT_TEST_MS="${DEFAULT_TEST_MS:-1500}"
WEIGHTED="${WEIGHTED:-1}"

# Portable per-test timeout wrapper. GNU coreutils `timeout` is standard on
# Linux and MSYS2 but ABSENT on macOS (where coreutils, if brew-installed,
# ships it as `gtimeout`). Without this detection every test invocation on
# macOS failed with exit 127 ("timeout: command not found") and was recorded
# as a crash — silently, because the macOS release-test step is non-fatal.
# Prefer `timeout`, fall back to `gtimeout`, and as a last resort run the test
# directly (no timeout — a hung test could stall its worker, but coverage is
# far more valuable than losing it entirely to a missing wrapper).
if command -v timeout >/dev/null 2>&1; then
    TIMEOUT_CMD="timeout"
elif command -v gtimeout >/dev/null 2>&1; then
    TIMEOUT_CMD="gtimeout"
else
    TIMEOUT_CMD=""
    echo ">> WARNING: no 'timeout'/'gtimeout' found — running tests without a per-test timeout." >&2
fi

# Enumerate tests. gtest emits one line per suite ending in `.`, then indented
# test names. Format example:
#     BinaryOpTests.
#       intAdd
#       intSub
echo ">> Discovering tests..."
# When filter patterns are present (e.g. release_tests.sh delegates a curated
# subset here with PARALLEL forced), restrict discovery to those patterns so
# the shards cover only the selected tests. With no patterns this is empty and
# every test is discovered as before.
list_filter_args=()
if [ ${#patterns[@]} -gt 0 ]; then
    lf=""
    for p in "${patterns[@]}"; do
        # Append `.*` to bare suite names, same as the serial path.
        if [[ "$p" != *.* && "$p" != *\** ]]; then
            p="${p}.*"
        fi
        if [ -z "$lf" ]; then lf="$p"; else lf="${lf}:${p}"; fi
    done
    list_filter_args=("--gtest_filter=$lf")
fi
tests=()
# THE CORPUS IS THE GATE (spec 8.4). No routine filter, no FULL=1: with no
# explicit patterns the sweep runs every test the binary has, less the
# hand-curated stress battery. The old routine filter was DERIVED from the
# coverage index, so refreshing the index without regenerating it left newer
# tests outside the gate and unrun.
if [ -n "${CAJETA_TESTS_FILE:-}" ]; then
    # Injected list (test seam): one fully-qualified Suite.test per line, in the
    # order the suites should group. No binary invoked.
    while IFS= read -r line || [ -n "$line" ]; do
        [ -z "$line" ] && continue
        tests+=("$line")
    done < "$CAJETA_TESTS_FILE"
else
    raw_list=$(CAJETA_SOURCE_ROOT="$SCRIPT_DIR" "$TEST_BIN" --gtest_list_tests "${list_filter_args[@]}" 2>/dev/null || true)
    current_suite=""
    while IFS= read -r line; do
        if [[ "$line" =~ ^([A-Za-z_][A-Za-z0-9_]*)\.[[:space:]]*$ ]]; then
            current_suite="${BASH_REMATCH[1]}"
        elif [[ "$line" =~ ^[[:space:]]+([A-Za-z_][A-Za-z0-9_/]*) ]]; then
            if [ -n "$current_suite" ]; then
                test_name="${BASH_REMATCH[1]}"
                tests+=("${current_suite}.${test_name}")
            fi
        fi
    done <<< "$raw_list"
fi

# Default sweep: exclude the stress battery (test/stress_filter.txt). The
# stress subcommand injects the same file via CAJETA_TESTS_FILE, which skips
# this block (tests came from the file, not discovery).
if [ -z "${CAJETA_TESTS_FILE:-}" ] && [ -f "$SCRIPT_DIR/test/stress_filter.txt" ]; then
    _kept=()
    for _t in "${tests[@]}"; do
        if ! grep -qxF "$_t" "$SCRIPT_DIR/test/stress_filter.txt"; then
            _kept+=("$_t")
        fi
    done
    _excluded=$(( ${#tests[@]} - ${#_kept[@]} ))
    if [ "$_excluded" -gt 0 ]; then
        echo ">> stress battery: excluded $_excluded test(s) (run them with './cajeta_tests.sh stress')"
    fi
    tests=("${_kept[@]}")
fi

num_tests=${#tests[@]}
if [ "$num_tests" -eq 0 ]; then
    echo "error: no tests discovered via --gtest_list_tests" >&2
    exit 1
fi

# BATCH mode (default on): shard by SUITE and run each suite as ONE process so
# the in-process stdlib cache (test/jit/JitTestHelper.cpp StdlibCache) primes
# the stdlib once and reuses it across the suite's tests. That prime — re-parse
# + IR + codegen of the whole cajeta stdlib — is the dominant per-process cost
# (~5s Linux / ~15s macOS / ~40-60s Windows), paid once per process. One
# process per test (BATCH=0) pays it 474×; one per suite pays it ~(#suites)×.
# A suite whose batched process crashes or hangs is automatically re-run
# test-by-test (see run_suite_batch) so crash isolation and per-test attribution
# are preserved. BATCH=0 restores strict one-process-per-test.
BATCH="${BATCH:-1}"
# Upper bound on a single suite's batched wall-clock before it's treated as hung
# and dropped to the per-test fallback. The deadline scales with suite size
# (n * TEST_TIMEOUT) but never exceeds this, so one stuck test can't strand a
# worker for the full n*TEST_TIMEOUT.
BATCH_CAP="${BATCH_CAP:-1800}"
# Multiplier applied to a test's/chunk's MEASURED duration when deriving its
# timeout (see run_one_test / run_suite_batch). Covers the gap between a quiet
# measurement and sweep load: the sweep oversubscribes (32 shards' worth of
# processes on nproc threads), so a test measured at 150s idle legitimately takes
# longer under contention. 3x is empirical headroom, not a hang allowance —
# BATCH_CAP still bounds anything genuinely stuck.
BATCH_SLACK="${BATCH_SLACK:-3}"
# Max tests per batched chunk. A suite with more than this many selected tests is
# split into ceil(n/BATCH_MAX) contiguous chunks that bin-pack across shards and
# run concurrently — so one oversized suite is no longer a single-shard long pole
# (e.g. the 49-test ParallelStreamP1Tests, which alone dominated the ~95min
# Windows release-test leg). Each chunk still runs as ONE process, so the stdlib
# prime is reused within the chunk; splitting pays the prime ceil(n/BATCH_MAX)
# times instead of once, a net win because the extra shards were otherwise idle.
# A suite with <= BATCH_MAX tests is exactly one chunk (unchanged behavior).
BATCH_MAX="${BATCH_MAX:-16}"

# Group discovered tests by suite using INDEXED arrays only — macOS ships bash
# 3.2, which has no `declare -A` associative arrays. gtest --gtest_list_tests
# emits a suite's tests contiguously and discovery preserves that order, so a
# single pass that opens a new group whenever the suite prefix changes captures
# exact membership (a partially-selected suite batches only its selected tests,
# never the whole `Suite.*`). suite_tests_idx[i] / suite_count_idx[i] parallel
# suites[i].
declare -a suites
declare -a suite_tests_idx   # i -> newline-separated "Suite.test" list
declare -a suite_count_idx
_cur_suite=""
_ci=-1
for t in "${tests[@]}"; do
    sname="${t%%.*}"
    if [ "$sname" != "$_cur_suite" ]; then
        _cur_suite="$sname"
        _ci=$(( _ci + 1 ))
        suites[$_ci]="$sname"
        suite_tests_idx[$_ci]=""
        suite_count_idx[$_ci]=0
    fi
    suite_tests_idx[$_ci]+="${t}"$'\n'
    suite_count_idx[$_ci]=$(( suite_count_idx[$_ci] + 1 ))
done
num_suites=${#suites[@]}

# Build the CHUNK list — the scheduling unit. In BATCH mode a suite with more
# than BATCH_MAX selected tests is split into ceil(n/BATCH_MAX) contiguous slices
# (each its own batched process, priming once); a suite <= BATCH_MAX is one chunk.
# In BATCH=0 each test is its own chunk (count 1). Parallel indexed arrays only
# (bash 3.2: no associative arrays). chunk_list[i] is the newline-joined test list.
declare -a chunk_name chunk_list chunk_count
num_chunks=0
if [ "$BATCH" = "1" ]; then
    for ((i=0; i<num_suites; i++)); do
        _sn="${suites[$i]}"; _cnt="${suite_count_idx[$i]}"
        if [ "$_cnt" -le "$BATCH_MAX" ]; then
            chunk_name[$num_chunks]="$_sn"
            chunk_list[$num_chunks]="${suite_tests_idx[$i]}"
            chunk_count[$num_chunks]="$_cnt"
            num_chunks=$(( num_chunks + 1 ))
        else
            _nparts=$(( (_cnt + BATCH_MAX - 1) / BATCH_MAX ))
            _part=1; _incount=0; _slice=""
            while IFS= read -r _t; do
                [ -z "$_t" ] && continue
                _slice+="${_t}"$'\n'
                _incount=$(( _incount + 1 ))
                if [ "$_incount" -eq "$BATCH_MAX" ]; then
                    chunk_name[$num_chunks]="${_sn}[${_part}/${_nparts}]"
                    chunk_list[$num_chunks]="$_slice"
                    chunk_count[$num_chunks]="$_incount"
                    num_chunks=$(( num_chunks + 1 ))
                    _part=$(( _part + 1 )); _incount=0; _slice=""
                fi
            done <<< "${suite_tests_idx[$i]}"
            if [ "$_incount" -gt 0 ]; then
                chunk_name[$num_chunks]="${_sn}[${_part}/${_nparts}]"
                chunk_list[$num_chunks]="$_slice"
                chunk_count[$num_chunks]="$_incount"
                num_chunks=$(( num_chunks + 1 ))
            fi
        fi
    done
else
    for ((i=0; i<num_tests; i++)); do
        chunk_name[$num_chunks]="${tests[$i]}"
        chunk_list[$num_chunks]="${tests[$i]}"$'\n'
        chunk_count[$num_chunks]=1
        num_chunks=$(( num_chunks + 1 ))
    done
fi

# Cap shards at the number of schedulable units (CHUNKS in BATCH mode, else
# tests) — extra shards just sit empty. A split suite has more chunks than the
# one suite, so the cap must count chunks, not suites, or a single large suite
# would pin the run back to one shard.
if [ "$BATCH" = "1" ]; then unit_count=$num_chunks; else unit_count=$num_tests; fi
if [ "$shards" -gt "$unit_count" ]; then shards=$unit_count; fi

# Per-chunk WEIGHT = sum of member tests' last-known durations (ms), the
# quantity the LPT packer balances. With no history a test contributes
# DEFAULT_TEST_MS, so a first run (or WEIGHTED=0) degrades to count-based
# packing (every test equal). One awk pass loads the durations TSV and sums per
# chunk (bash 3.2 has no associative arrays, so the map lives in awk).
declare -a chunk_weight
for ((i=0; i<num_chunks; i++)); do chunk_weight[$i]=0; done
if [ "$WEIGHTED" != "0" ]; then
    _wtmp="$(mktemp)"
    for ((i=0; i<num_chunks; i++)); do
        while IFS= read -r _t; do
            [ -n "$_t" ] && printf '%s\t%s\n' "$i" "$_t"
        done <<< "${chunk_list[$i]}"
    done | awk -v durfile="$DURATIONS_READ" -v def="$DEFAULT_TEST_MS" '
        BEGIN { while ((getline l < durfile) > 0) { if (split(l,a,"\t") >= 2) d[a[1]] = a[2] } }
        { w[$1] += (($2) in d) ? d[$2] : def }
        END { for (c in w) printf "%s\t%s\n", c, w[c] }
    ' > "$_wtmp"
    while IFS=$'\t' read -r _ci _cw; do
        [ -n "$_ci" ] && chunk_weight[$_ci]=$_cw
    done < "$_wtmp"
    rm -f "$_wtmp"
else
    for ((i=0; i<num_chunks; i++)); do chunk_weight[$i]=$(( chunk_count[$i] * DEFAULT_TEST_MS )); done
fi

# Weight-aware re-split. Chunking above is by COUNT and weights are only known
# now, so a chunk of slow tests can want far more wall-clock than BATCH_CAP
# allows. Split it rather than clamp its deadline: budget per chunk is
# BATCH_CAP/BATCH_SLACK seconds. A single test over that budget cannot be split
# and keeps its measured deadline.
if [ "$BATCH" = "1" ] && [ "${WEIGHTED:-1}" != "0" ] && [ "$BATCH_SLACK" -gt 0 ]; then
    _budget_ms=$(( BATCH_CAP * 1000 / BATCH_SLACK ))
    declare -a _nn _nl _nc _nw
    _n=0
    for ((i=0; i<num_chunks; i++)); do
        if [ "${chunk_weight[$i]}" -le "$_budget_ms" ] || [ "${chunk_count[$i]}" -le 1 ]; then
            _nn[$_n]="${chunk_name[$i]}"; _nl[$_n]="${chunk_list[$i]}"
            _nc[$_n]="${chunk_count[$i]}"; _nw[$_n]="${chunk_weight[$i]}"
            _n=$(( _n + 1 )); continue
        fi
        # Greedy fill: accumulate tests until one more would blow the budget.
        # Per-test weights come from the same TSV the packer used.
        _base="${chunk_name[$i]%%[*}"; _part=0; _acc=0; _slice=""; _cnt=0
        while IFS= read -r _t; do
            [ -z "$_t" ] && continue
            _tw=$(awk -F'\t' -v k="$_t" -v def="$DEFAULT_TEST_MS" \
                  '$1==k { print $2; found=1; exit } END { if (!found) print def }' \
                  "$DURATIONS_READ")
            if [ "$_cnt" -gt 0 ] && [ $(( _acc + _tw )) -gt "$_budget_ms" ]; then
                _part=$(( _part + 1 ))
                _nn[$_n]="${_base}<${_part}>"; _nl[$_n]="$_slice"
                _nc[$_n]="$_cnt"; _nw[$_n]="$_acc"
                _n=$(( _n + 1 )); _slice=""; _cnt=0; _acc=0
            fi
            _slice+="${_t}"$'\n'; _cnt=$(( _cnt + 1 )); _acc=$(( _acc + _tw ))
        done <<< "${chunk_list[$i]}"
        if [ "$_cnt" -gt 0 ]; then
            _part=$(( _part + 1 ))
            _nn[$_n]="${_base}<${_part}>"; _nl[$_n]="$_slice"
            _nc[$_n]="$_cnt"; _nw[$_n]="$_acc"
            _n=$(( _n + 1 ))
        fi
    done
    if [ "$_n" -ne "$num_chunks" ]; then
        for ((i=0; i<_n; i++)); do
            chunk_name[$i]="${_nn[$i]}"; chunk_list[$i]="${_nl[$i]}"
            chunk_count[$i]="${_nc[$i]}"; chunk_weight[$i]="${_nw[$i]}"
        done
        for ((i=_n; i<num_chunks; i++)); do
            unset 'chunk_name[i]' 'chunk_list[i]' 'chunk_count[i]' 'chunk_weight[i]'
        done
        num_chunks=$_n
        if [ "$shards" -gt "$num_chunks" ]; then shards=$num_chunks; fi
    fi
fi

# Distribute work into per-shard buckets. shard_weight is the packing load
# (summed ms) the LPT balances; shard_total tracks TEST COUNT (the live-display
# denominator) alongside it.
declare -a shard_list
declare -a shard_total
declare -a shard_weight
for ((s=0; s<shards; s++)); do shard_list[$s]=""; shard_total[$s]=0; shard_weight[$s]=0; done
# Longest-processing-time first over CHUNKS: assign each chunk (heaviest by
# measured time first) to the shard with the least accumulated time, so workers
# get balanced WALL-CLOCK totals — a slow device suite no longer piles onto an
# already-long shard just because another shard has more (fast) tests. Buckets
# carry the chunk INDEX; the worker looks up its test list via chunk_list[].
sorted_chunks=$(for ((i=0; i<num_chunks; i++)); do
    printf '%s\t%s\n' "${chunk_weight[$i]}" "$i"
done | sort -rn -k1,1 -s)
while IFS=$'\t' read -r wt idx; do
    [ -z "$idx" ] && continue
    min_s=0; min_v=${shard_weight[0]}
    for ((s=1; s<shards; s++)); do
        if [ "${shard_weight[$s]}" -lt "$min_v" ]; then min_v=${shard_weight[$s]}; min_s=$s; fi
    done
    shard_list[$min_s]+="${idx}"$'\n'
    shard_weight[$min_s]=$(( shard_weight[$min_s] + wt ))
    shard_total[$min_s]=$(( shard_total[$min_s] + chunk_count[$idx] ))
done <<< "$sorted_chunks"

# Deadline for one chunk, in seconds. One definition shared by run_suite_batch
# and PLAN_ONLY, so the plan reports what the run enforces.
#
# BATCH_CAP bounds a GUESSED cost (count * TEST_TIMEOUT). It must not clamp a
# deadline derived from MEASURED durations below that measurement — that kills a
# chunk we already know needs longer, then re-runs it serially anyway.
chunk_deadline() {
    local idx="$1" n="${chunk_count[$1]}" deadline wsec
    deadline=$(( n * TEST_TIMEOUT ))
    wsec=0
    if [ "${WEIGHTED:-1}" != "0" ]; then
        wsec=$(( ${chunk_weight[$idx]:-0} / 1000 * BATCH_SLACK ))
        [ "$wsec" -gt "$deadline" ] && deadline=$wsec
    fi
    if [ "$deadline" -gt "$BATCH_CAP" ]; then
        # Never below the evidence. Split chunks are already under the cap, so
        # this only fires for a single test measuring longer than it.
        if [ "$wsec" -gt "$BATCH_CAP" ]; then deadline=$wsec; else deadline=$BATCH_CAP; fi
    fi
    [ "$deadline" -lt "$TEST_TIMEOUT" ] && deadline=$TEST_TIMEOUT
    printf '%s' "$deadline"
}

# PLAN_ONLY: emit the chunk->shard assignment and exit before spawning anything.
# Used by test/harness/suite_split_test.sh to assert the scheduling math without
# building or running the binary. Longest-processing-time-first over chunks, the
# same heuristic the executor uses. Output contract (stdout):
#   PLAN shards=<S> batch=<0|1> batch_max=<N> chunks=<C> tests=<T>
#   CHUNK <idx> shard=<s> count=<k> weight=<ms> deadline=<s> name=<display> tests=<...>
if [ -n "${PLAN_ONLY:-}" ]; then
    printf 'PLAN shards=%s batch=%s batch_max=%s chunks=%s tests=%s\n' \
        "$shards" "$BATCH" "$BATCH_MAX" "$num_chunks" "$num_tests"
    for ((s=0; s<shards; s++)); do
        printf 'SHARD %s weight=%s tests=%s\n' "$s" "${shard_weight[$s]}" "${shard_total[$s]}"
        while IFS= read -r ci; do
            [ -z "$ci" ] && continue
            _csv=$(printf '%s' "${chunk_list[$ci]}" | grep -v '^$' | paste -sd, -)
            printf 'CHUNK %s shard=%s count=%s weight=%s deadline=%s name=%s tests=%s\n' \
                "$ci" "$s" "${chunk_count[$ci]}" "${chunk_weight[$ci]}" \
                "$(chunk_deadline "$ci")" "${chunk_name[$ci]}" "$_csv"
        done <<< "${shard_list[$s]}"
    done
    exit 0
fi

tmpdir=$(mktemp -d -t cajeta_test_shards.XXXXXX)
trap 'rm -rf "$tmpdir"' EXIT

# Live progress display: redraw an overall completion bar + one row per shard
# in place using ANSI cursor control. Gated on an interactive stdout; in CI /
# pipes / VERBOSE mode (or with TUI=0) it falls back to a silent wait + the
# end-of-run summary, byte-identical to the non-interactive behavior. The live
# view needs the per-test `[ RUN ]`/`[ OK ]` lines that --gtest_brief=1
# suppresses, so shards emit full output when live — the `[ PASSED ]/[ FAILED ]`
# lines the aggregator parses are printed either way.
live=0
if [ -t 1 ] && [ "${TUI:-1}" != "0" ] && [ "${VERBOSE:-}" != "1" ]; then
    live=1
fi
# Always emit full per-test output (`--gtest_brief=0`) to the shard tmp files:
# the live dashboard needs the `[ RUN ]`/`[ OK ]` lines, and the duration-metrics
# recorder needs the per-test `[ OK ] Suite.test (N ms)` timings (brief=1
# suppresses them). It only enlarges the temp shard logs (deleted at exit); the
# `[ PASSED ]/[ FAILED ]` lines the aggregator counts print either way, and the
# console still shows only the compact summary in non-live mode.
shard_brief="--gtest_brief=0"

# Fork server mode (compile-cache 6.2.2). Each shard worker starts ONE test
# binary under CAJETA_FORK_SERVER=1, which primes the stdlib once and then
# forks a copy-on-write child per chunk (and per test for the crash fallback)
# the worker requests over a FIFO pair, so a sweep pays the prime once per
# shard instead of once per chunk process. The child's output, deadline and
# exit code are what the process path gives, so everything downstream is
# unchanged. Default on Linux; FORK=0 restores a process per chunk, FORK=1
# forces it elsewhere (Windows has no fork, macOS is untried).
if [ -z "${FORK:-}" ]; then
    if [ "$(uname -s 2>/dev/null)" = "Linux" ]; then FORK=1; else FORK=0; fi
fi
SRV_LIVE=0
SRV_PID=""
SRV_SHARD=""

# start_fork_server <shard>: starts the shard's server and waits for READY.
start_fork_server() {
    local s="$1" fin="$tmpdir/srv_${s}.in" fout="$tmpdir/srv_${s}.out" ready t0
    SRV_LIVE=0; SRV_SHARD="$s"
    mkfifo "$fin" "$fout" 2>/dev/null || return 0
    env CAJETA_SOURCE_ROOT="$SCRIPT_DIR" CAJETA_FORK_SERVER=1 "$TEST_BIN" "$shard_brief" \
        < "$fin" > "$fout" 2> "$tmpdir/srv_${s}.err" &
    SRV_PID=$!
    exec 3> "$fin" 4< "$fout"
    t0=$SECONDS
    if IFS= read -r -t 900 -u 4 ready && [ "$ready" = "READY" ]; then
        SRV_LIVE=1
        echo ">> Fork server: shard $s primed ($(( SECONDS - t0 ))s)"
    else
        echo ">> Fork server: shard $s did not prime; running a process per chunk"
        exec 3>&- 4<&-
        kill "$SRV_PID" 2>/dev/null; wait "$SRV_PID" 2>/dev/null
        SRV_PID=""
    fi
}

stop_fork_server() {
    [ "$SRV_LIVE" = "1" ] || return 0
    printf 'QUIT\n' >&3 2>/dev/null
    exec 3>&- 4<&-
    wait "$SRV_PID" 2>/dev/null
    SRV_LIVE=0; SRV_PID=""
}

# Suites that need a fresh process even under the server: see the file.
FRESH_SUITES_FILE="${CAJETA_FRESH_SUITES:-$SCRIPT_DIR/test/fresh_process_suites.txt}"
needs_fresh_process() {
    [ -s "$FRESH_SUITES_FILE" ] && grep -qxF "$1" "$FRESH_SUITES_FILE" 2>/dev/null
}
RUN_FRESH=0

# run_filtered <deadline-s> <filter> <out-file>: runs one gtest filter with a
# deadline, output in the file, through the shard's server when it is live and
# as its own process otherwise. Returns the process path's exit code: 124 past
# the deadline, 128 plus the signal, else gtest's.
run_filtered() {
    local deadline="$1" filter="$2" tf="$3" answer
    if [ "$SRV_LIVE" = "1" ] && [ "$RUN_FRESH" != "1" ]; then
        printf 'RUN %s %s %s\n' "$deadline" "$filter" "$tf" >&3
        if IFS= read -r -t $(( deadline + 30 )) -u 4 answer && [[ "$answer" =~ ^DONE\ [0-9]+$ ]]; then
            return "${answer#DONE }"
        fi
        echo ">> Fork server: shard $SRV_SHARD stopped answering; running a process per chunk"
        exec 3>&- 4<&-
        kill "$SRV_PID" 2>/dev/null; wait "$SRV_PID" 2>/dev/null
        SRV_LIVE=0; SRV_PID=""
    fi
    if [ -n "$TIMEOUT_CMD" ]; then
        "$TIMEOUT_CMD" --kill-after=10 "$deadline" \
            env CAJETA_SOURCE_ROOT="$SCRIPT_DIR" "$TEST_BIN" \
            "--gtest_filter=$filter" "$shard_brief" > "$tf" 2>&1
    else
        env CAJETA_SOURCE_ROOT="$SCRIPT_DIR" "$TEST_BIN" \
            "--gtest_filter=$filter" "$shard_brief" > "$tf" 2>&1
    fi
}

# Run ONE test in its own process, appending its output + a synthetic
# >>> CRASH / >>> TIMEOUT marker (counted by the aggregator) to $1. This is the
# strict-isolation path: BATCH=0 uses it directly, and the batch fallback uses
# it to recover attribution for a suite whose batched process died.
#
# Each test writes a one-line `>> Suite.test ... ` breadcrumb (the name FIRST,
# with NO trailing newline) BEFORE it runs, then completes the line with its
# result + newline AFTER. So a clean log reads one greppable line per test
# (`grep '^>> '` → the whole pass/fail list), and if the process is killed
# mid-test the dangling result-less `>> Suite.test ... ` line pinpoints exactly
# which test was executing when it died. The result words are distinct from the
# gtest [ PASSED ]/[ FAILED ] lines and the >>> markers, so counting is
# unaffected; full gtest output still follows for forensics.
run_one_test() {
    local out_file="$1" t="$2" tf trc tmo
    tf="${out_file}.t"
    # Duration-aware per-test budget, same rationale as run_suite_batch's floor:
    # TEST_TIMEOUT is a HANG bound, not a speed limit, and several real tests
    # measure past it (npyNumpyInteropDtypes ~240s, stressManyConcurrentCompiles
    # ~150s). Give a test with measured history max(TEST_TIMEOUT, measured*SLACK)
    # so a slow-but-healthy test isn't reported as a timeout. One awk per test is
    # noise next to a multi-second test, and keeps this bash-3.2 safe (no assoc
    # arrays — see the durations TSV note above).
    tmo="$TEST_TIMEOUT"
    if [ "${WEIGHTED:-1}" != "0" ] && [ -s "$DURATIONS_READ" ]; then
        local _ms
        _ms=$(awk -F'\t' -v k="$t" '$1==k { print $2; exit }' "$DURATIONS_READ")
        if [ -n "$_ms" ]; then
            local _scaled=$(( _ms / 1000 * BATCH_SLACK ))
            [ "$_scaled" -gt "$tmo" ] && tmo=$_scaled
        fi
    fi
    [ "$tmo" -gt "$BATCH_CAP" ] && tmo=$BATCH_CAP
    printf '>> %s ... ' "$t" >> "$out_file"
    RUN_FRESH=0; needs_fresh_process "${t%%.*}" && RUN_FRESH=1
    run_filtered "$tmo" "$t" "$tf"
    trc=$?
    RUN_FRESH=0
    case "$trc" in
        0)       printf 'PASS\n'              >> "$out_file" ;;
        124|137) printf 'TIMEOUT (%ss)\n' "$tmo" >> "$out_file" ;;
        *) if grep -qE '^\[  FAILED  \]' "$tf"; then
               printf 'FAIL\n'               >> "$out_file"
           else
               printf 'CRASH (exit %s)\n' "$trc" >> "$out_file"
           fi ;;
    esac
    cat "$tf" >> "$out_file"
    if [ "$trc" -ne 0 ]; then
        case "$trc" in
            124|137) printf '>>> TIMEOUT %s (killed after %ss)\n' "$t" "$tmo" >> "$out_file" ;;
            *) if ! grep -qE '^\[  FAILED  \]' "$tf"; then
                   printf '>>> CRASH %s (exit %s)\n' "$t" "$trc" >> "$out_file"
               fi ;;
        esac
    fi
    rm -f "$tf"
}

# Run one CHUNK (a whole suite, or a BATCH_MAX-sized slice of an oversized one) as
# ONE process so the stdlib cache primes once and is reused across the chunk's
# tests. The filter is the exact list of the chunk's tests (not `Suite.*`), so a
# partially-selected suite runs only what was selected. Deadline scales with the
# CHUNK's test count, capped at BATCH_CAP — so a split suite's chunk gets a
# proportional deadline (not the whole suite's), and a killed chunk falls back over
# only its own <=BATCH_MAX tests instead of re-priming the entire suite per test.
#
# Trust the batched output IFF gtest ran to completion — its terminal
# "[==========] N ... ran." line is present (true for a clean pass AND for a run
# with ordinary [ FAILED ] assertions, which the aggregator already counts). If
# that line is absent (segfault/abort mid-chunk) or the process hit its deadline
# (exit 124/137), discard the partial output and re-run every test in the chunk
# individually via run_one_test — restoring exact crash/timeout attribution.
run_suite_batch() {
    local out_file="$1" idx="$2" sname tf brc deadline n filter list
    sname="${chunk_name[$idx]}"
    n="${chunk_count[$idx]}"
    list="${chunk_list[$idx]}"
    deadline="$(chunk_deadline "$idx")"
    filter="${list//$'\n'/:}"; filter="${filter%:}"
    tf="${out_file}.b"
    RUN_FRESH=0; needs_fresh_process "${sname%%[[<]*}" && RUN_FRESH=1
    run_filtered "$deadline" "$filter" "$tf"
    brc=$?
    RUN_FRESH=0
    if [ "$brc" -eq 0 ] || grep -qE '^\[==========\] .* ran\.' "$tf"; then
        cat "$tf" >> "$out_file"
    else
        printf '>>> BATCH-FALLBACK %s (suite process exit %s; re-running %s test(s) individually)\n' \
            "$sname" "$brc" "$n" >> "$out_file"
        local t
        while IFS= read -r t; do
            [ -z "$t" ] && continue
            run_one_test "$out_file" "$t"
        done <<< "$list"
    fi
    rm -f "$tf"
}

# Prime once, then fan out (compile-cache 5.2.1). On a cold prime cache every
# shard would compile the stdlib's machine code itself (~10 s each, all at
# once); instead one process does it here and stores the object, so every
# shard that follows links it (~1.4 s). On a warm cache this is one short
# process reporting the object served. The step is the SharedStdlibPrime test,
# armed by CAJETA_STDLIB_PRIME. Skipped under REUSE=0 or CAJETA_PRIME_CACHE=0
# (nothing to cache) and with PRIME=0.
if [ -z "${CAJETA_TESTS_FILE:-}" ] && [ -n "${CAJETA_STDLIB_REUSE:-}" ] \
        && [ "${PRIME:-1}" != "0" ] && [ "${CAJETA_PRIME_CACHE:-1}" != "0" ]; then
    _p0=$SECONDS
    _pline=$(CAJETA_SOURCE_ROOT="$SCRIPT_DIR" CAJETA_STDLIB_PRIME=1 "$TEST_BIN" \
        --gtest_filter='SharedStdlibPrime.*' 2>/dev/null | grep -m1 '^\[stdlib-prime\]' || true)
    case "$_pline" in
        *" shared "*served=1*)
            echo ">> Stdlib prime: warm, the stdlib object was served from the cache ($(( SECONDS - _p0 ))s)" ;;
        *" shared "*compiled=1*)
            echo ">> Stdlib prime: cold, compiled and stored the stdlib object ($(( SECONDS - _p0 ))s); the shards start warm" ;;
        *" fresh "*)
            echo ">> Stdlib prime: this host takes the fresh path, nothing to cache" ;;
        *)
            echo ">> WARNING: the stdlib prime step reported nothing; each shard primes itself" >&2 ;;
    esac
fi

if [ "$BATCH" = "1" ]; then
    echo ">> Running $num_tests tests across $shards shards (BATCH: $num_suites suites -> $num_chunks chunks of <=$BATCH_MAX, one process each + per-test crash fallback)..."
else
    echo ">> Running $num_tests tests across $shards shards (one process per test)..."
fi
start_time=$SECONDS

pids=()
for ((s=0; s<shards; s++)); do
    out_file="$tmpdir/shard_${s}.out"
    exit_file="$tmpdir/shard_${s}.exit"
    # Wrapping in `{ ...; } 2>/dev/null &` rather than `( ...; ) 2>/dev/null &`
    # is load-bearing: when the backgrounded child dies by signal, bash prints
    # the "Segmentation fault (core dumped)" diagnostic at the parent's
    # reap-the-job step, NOT from inside the child. With a `()` subshell, the
    # redirect lives only inside the subshell — the parent's stderr (where the
    # diagnostic actually goes) is unchanged. With a `{}` group, the redirect
    # is owned by the parent shell for the duration of the job, so the diag
    # lands on /dev/null. The set +m a few lines above is necessary but not
    # sufficient on bash 5.x; this redirect is the actual suppression.
    {
        # Disable set -e so a crashing/failing/timed-out unit still falls
        # through to the next one (set -e would terminate the worker mid-bucket).
        # In BATCH mode each unit is a SUITE run as one process (stdlib primed
        # once, reused across its tests) with an automatic per-test fallback on
        # crash/hang; in BATCH=0 each unit is a single test in its own process.
        # Either way a crash/timeout is bounded and recorded with a synthetic
        # marker the aggregator counts — no whole-shard stall.
        set +e
        if [ "$FORK" = "1" ]; then start_fork_server "$s"; fi
        while IFS= read -r unit; do
            [ -z "$unit" ] && continue
            if [ "$BATCH" = "1" ]; then
                run_suite_batch "$out_file" "$unit"
            else
                # BATCH=0: the unit is a chunk index whose list is a single test.
                _t0="${chunk_list[$unit]}"; _t0="${_t0%$'\n'}"
                run_one_test "$out_file" "$_t0"
            fi
        done <<< "${shard_list[$s]}"
        stop_fork_server
        echo 0 > "$exit_file"
    } 2>/dev/null &
    pids+=($!)
done

# --- Live progress dashboard (interactive only) ----------------------------
# A full-screen dashboard on the terminal's ALTERNATE screen: an overall bar
# plus one row per shard showing its mini-bar, done/assigned, the test it is
# currently running, and how long that test has been going (flagged `!` past
# 30s so a hang is obvious). Each shard's "done" count = its emitted `[ OK ]` +
# inline `[ FAILED ] ... (N ms)` lines; its current test = the last `[ RUN ]`.
# Absolute cursor positioning (home + clear-to-EOL) repaints in place, so all
# shards render regardless of count. Loops until every shard drops its .exit
# sentinel; the `wait` below then reaps the already-finished jobs instantly. The
# alternate screen leaves no scrollback — the end-of-run summary prints normally.
# --- Streaming progress (non-interactive) ------------------------------------
# A log must never say nothing until the end: on 2026-09-27 a run whose log
# stayed silent for its whole life was indistinguishable from a hung one, and
# a three-hour hang elsewhere went unseen behind a frozen count. So when there
# is no dashboard, this loop prints each finished test the moment gtest writes
# its result (gtest flushes after every test), numbered against the total, and
# a heartbeat when nothing has finished for HEARTBEAT seconds naming the test
# every busy shard is on and how long that shard has been silent. It reads
# the shard files from this shell only; the test processes never see it.
progress_loop() {
    local every="${PROGRESS:-5}" beat="${HEARTBEAT:-60}" seen="$tmpdir/progress.seen"
    local last_new=$SECONDS s f now new cur age busy
    : > "$seen"
    while :; do
        local all_done=1
        for ((s=0; s<shards; s++)); do
            [ -f "$tmpdir/shard_${s}.exit" ] || { all_done=0; break; }
        done
        new=$(cat "$tmpdir"/shard_*.out "$tmpdir"/shard_*.out.b "$tmpdir"/shard_*.out.t 2>/dev/null \
            | awk '
                /^\[       OK \] [^ ]+ \([0-9]+ ms\)/     { print "OK\t" $4 "\t" $5 " " $6; next }
                /^\[  FAILED  \] [^ ]+ \([0-9]+ ms\)/     { print "FAIL\t" $4 "\t" $5 " " $6; next }
                /^\[  SKIPPED \] [^ ]+ \([0-9]+ ms\)/     { print "SKIP\t" $4 "\t" $5 " " $6; next }
                /^>>> TIMEOUT /                           { print "TIMEOUT\t" $3 "\t" ; next }
                /^>>> CRASH /                             { print "CRASH\t" $3 "\t" ; next }' \
            | LC_ALL=C sort -u | LC_ALL=C comm -13 "$seen" -)
        if [ -n "$new" ]; then
            local ndone
            ndone=$(cut -f2 "$seen" | sort -u | wc -l | tr -d ' ')
            printf '%s\n' "$new" >> "$seen"
            LC_ALL=C sort -u -o "$seen" "$seen"
            printf '%s\n' "$new" | while IFS=$'\t' read -r st name dur; do
                ndone=$((ndone + 1))
                printf '[%4s/%-4s %4ds] %-7s %s %s\n' "$ndone" "$num_tests" \
                    "$((SECONDS - start_time))" "$st" "$name" "$dur"
            done
            last_new=$SECONDS
        elif [ "$all_done" = "0" ] && [ $((SECONDS - last_new)) -ge "$beat" ]; then
            now=$(date +%s)
            busy=""
            for ((s=0; s<shards; s++)); do
                [ -f "$tmpdir/shard_${s}.exit" ] && continue
                f=""
                for cur in "$tmpdir/shard_${s}.out.t" "$tmpdir/shard_${s}.out.b"; do
                    [ -f "$cur" ] && f="$cur"
                done
                [ -n "$f" ] || continue
                name=$(awk '/^\[ RUN      \] /{r=$4} /^\[       OK \] |^\[  FAILED  \] |^\[  SKIPPED \] /{if ($4==r) r=""} END{print r}' "$f")
                age=$(( now - $(stat -c %Y "$f" 2>/dev/null || stat -f %m "$f" 2>/dev/null || echo "$now") ))
                busy+=$(printf '\n    shard %2d: %s (silent %ds)' "$s" "${name:-<starting>}" "$age")
            done
            printf '[%4ss] heartbeat: nothing finished in %ds%s\n' \
                "$((SECONDS - start_time))" "$((SECONDS - last_new))" "$busy"
            last_new=$SECONDS
        fi
        [ "$all_done" = "1" ] && break
        sleep "$every"
    done
}
if [ "$live" = "0" ] && [ "${PROGRESS:-5}" != "0" ] && [ "${VERBOSE:-}" != "1" ]; then
    progress_loop
fi

if [ "$live" = "1" ]; then
    draw_bar() {  # draw_bar <done> <total> <width>
        local d=$1 t=$2 w=$3 filled i
        if [ "$t" -le 0 ]; then filled=0; else filled=$(( d * w / t )); fi
        [ "$filled" -gt "$w" ] && filled=$w
        printf '['
        for ((i=0; i<filled; i++)); do printf '#'; done
        for ((i=filled; i<w; i++)); do printf '-'; done
        printf ']'
    }
    # Per-shard current-test tracking, so the dashboard can show how long the
    # running test has been going (and flag a stuck one).
    declare -a cur_name cur_since
    for ((s=0; s<shards; s++)); do cur_name[$s]=""; cur_since[$s]=$start_time; done
    term_lines=$(tput lines 2>/dev/null || echo 40)
    avail=$(( term_lines - 3 ))   # rows for shards = height minus header + blank + margin
    [ "$avail" -lt 1 ] && avail=1
    # Enter the alternate screen, hide the cursor, clear. Augment the EXIT trap
    # (and add INT/TERM) so a normal finish OR a Ctrl-C both restore the
    # screen/cursor and still clean the shard tmpdir.
    printf '\033[?1049h\033[?25l\033[2J'
    trap 'printf "\033[?25h\033[?1049l" 2>/dev/null; rm -rf "$tmpdir" 2>/dev/null' EXIT
    trap 'exit 130' INT TERM
    while :; do
        all_done=1
        total_done=0
        block=""
        shown=0
        for ((s=0; s<shards; s++)); do
            o="$tmpdir/shard_${s}.out"
            d=$(grep -cE '^\[ *OK *\]|^\[  FAILED  \] [A-Za-z_].*\([0-9]+ ms\)$|^>>> (TIMEOUT|CRASH) ' "$o" 2>/dev/null || true)
            d=${d:-0}
            total_done=$((total_done + d))
            asg=${shard_total[$s]:-0}
            if [ -f "$tmpdir/shard_${s}.exit" ]; then
                cur="done"; tel=0; flag=" "
            else
                all_done=0
                cur=$(grep -E '^\[ *RUN *\]' "$o" 2>/dev/null | tail -1 | sed -E 's/^\[ *RUN *\] //')
                cur=${cur:-<starting>}
                if [ "$cur" != "${cur_name[$s]}" ]; then cur_name[$s]="$cur"; cur_since[$s]=$SECONDS; fi
                tel=$(( SECONDS - cur_since[$s] ))
                if [ "$tel" -ge 30 ]; then flag="!"; else flag=" "; fi
            fi
            if [ "$shown" -lt "$avail" ]; then
                # No per-shard progress bar: gtest gives no progress inside a
                # single test, and a shard runs one test at a time, so a
                # completion bar barely moves. Show the running test and how
                # long it has been going (the live, second-by-second feedback),
                # with the shard's done/assigned count alongside.
                if [ "$cur" = "done" ]; then
                    block+=$(printf 'shard %2d  %4d/%-4d  done' "$s" "$d" "$asg")
                else
                    block+=$(printf 'shard %2d  %4d/%-4d  %s%-44s %4ds' \
                        "$s" "$d" "$asg" "$flag" "${cur:0:44}" "$tel")
                fi
                block+=$'\n'
                shown=$((shown + 1))
            fi
        done
        if [ "$shards" -gt "$avail" ]; then
            block+=$(printf '... %d more shard(s) not shown (terminal too short)' "$((shards - avail))")
            block+=$'\n'
        fi
        el=$((SECONDS - start_time))
        header=$(printf 'Cajeta tests  %s  %5d/%-5d   %d shards   %ds' \
            "$(draw_bar "$total_done" "$num_tests" 34)" "$total_done" "$num_tests" "$shards" "$el")
        # Home the cursor, paint header + a blank spacer + the shard rows (each
        # cleared to end-of-line), then clear the rest of the screen below.
        printf '\033[H%s\033[K\n\033[K\n' "$header"
        printf '%s' "${block%$'\n'}" | while IFS= read -r ln; do printf '%s\033[K\n' "$ln"; done
        printf '\033[J'
        [ "$all_done" = "1" ] && break
        sleep 0.4
    done
    # Leave the alternate screen so the summary prints normally; restore the
    # plain tmpdir-only EXIT trap and drop the INT/TERM handlers.
    printf '\033[?25h\033[?1049l'
    trap 'rm -rf "$tmpdir"' EXIT
    trap - INT TERM
fi

# Wait for every shard. Use plain `wait` so a single shard's nonzero exit
# doesn't trip `set -e` before the others finish.
for pid in "${pids[@]}"; do
    wait "$pid" || true
done

elapsed=$((SECONDS - start_time))

# Aggregate across every shard's output. Chunk-transparent: splitting a suite into
# k chunks just yields k `[ PASSED ] N` lines (which sum) and the same per-test
# `[ FAILED ]`/`>>> TIMEOUT`/`>>> CRASH` markers, so the tallies are identical
# whether or not a suite was split. Each test ran in its own process, so the
# per-process gtest summary lines are what we count:
#   passed   = sum of N over `[  PASSED  ] N test(s).` lines (one per process;
#              N is 1 for a passing test, 0 for a failing one — so summing is
#              correct regardless of --gtest_brief).
#   failed   = per-test `[  FAILED  ] Suite.test (N ms)` lines (the identifier
#              form, not the `[  FAILED  ] N test,` count-summary which begins
#              with a digit).
#   suites   = `[  FAILED  ] Suite: SetUpTestSuite or TearDownTestSuite`, which
#              gtest prints beside a SKIPPED line for each of the suite's tests.
#   timeouts = synthetic `>>> TIMEOUT Suite.test ...` markers the worker wrote
#              when `timeout` killed a test (exit 124/137).
#   crashes  = synthetic `>>> CRASH Suite.test ...` markers for any other
#              non-zero test exit with no gtest report (segfault / abort).
# Timed-out tests are NOT re-run — a timeout is reported as a failure.
total_passed=0
total_failed=0
failure_lines=()
timeout_lines=()
crash_lines=()
broken_suites=()

for ((s=0; s<shards; s++)); do
    out_file="$tmpdir/shard_${s}.out"

    passed=$(grep -oE '^\[  PASSED  \] [0-9]+ test' "$out_file" 2>/dev/null \
                | grep -oE '[0-9]+' | awk '{n+=$1} END{print n+0}')
    passed=${passed:-0}
    failed=$(grep -cE '^\[  FAILED  \] [A-Za-z_].*\([0-9]+ ms\)$' "$out_file" 2>/dev/null || true)
    failed=${failed:-0}

    total_passed=$((total_passed + passed))
    total_failed=$((total_failed + failed))

    if [ "$failed" -gt 0 ]; then
        while IFS= read -r line; do
            failure_lines+=("$line")
        done < <(grep -E '^\[  FAILED  \] [A-Za-z_].*\([0-9]+ ms\)$' "$out_file")
    fi
    while IFS= read -r line; do
        [ -n "$line" ] && timeout_lines+=("$line")
    done < <(grep -E '^>>> TIMEOUT ' "$out_file" 2>/dev/null || true)
    while IFS= read -r line; do
        [ -n "$line" ] && crash_lines+=("$line")
    done < <(grep -E '^>>> CRASH ' "$out_file" 2>/dev/null || true)
done

# Record per-test durations for the next run's weighted packing. Pull the
# `[ OK ] Suite.test (N ms)` / `[ FAILED ] Suite.test (N ms)` lines from every
# shard (the `[^ ]+ (N ms)` shape excludes gtest's count-summary lines), then
# MERGE onto the existing TSV: tests run this time get their fresh time, tests
# NOT run (a filtered invocation) keep their prior value, so the history
# accumulates across partial runs. Best-effort — a metrics hiccup never changes
# the run's verdict.
if [ "$WEIGHTED" != "0" ]; then
    _newdur="$tmpdir/durations.new"
    : > "$_newdur" 2>/dev/null || true
    for ((s=0; s<shards; s++)); do
        # `|| true` honors the best-effort contract below: GNU sed exits 4
        # on an I/O error (tmpfs momentarily full), and under `set -e` that
        # killed the whole driver AFTER the shards finished but BEFORE the
        # summary printed — a full sweep's verdict lost to a metrics write
        # (three times, 2026-07-16).
        sed -nE 's/^\[ *OK *\] ([^ ]+) \(([0-9]+) ms\)$/\1\t\2/p; s/^\[  FAILED  \] ([^ ]+) \(([0-9]+) ms\)$/\1\t\2/p' \
            "$tmpdir/shard_${s}.out" 2>/dev/null >> "$_newdur" || true
    done
    if [ -s "$_newdur" ]; then
        _merged="$tmpdir/durations.merged"
        # dedup new (last wins per test), then overlay onto whatever we READ from
        # (local history, else the checked-in seed). Overlaying onto DURATIONS_FILE
        # would be wrong on a cold start: a filtered run would replace the seed with
        # just the handful of tests it ran, and the next run would pack those few by
        # time and everything else by count.
        if awk -F'\t' '
                NR==FNR { n[$1] = $2; next }                 # new durations
                { if ($1 in n) { print $1"\t"n[$1]; delete n[$1] } else print }
                END { for (k in n) print k"\t"n[k] }
            ' "$_newdur" "$DURATIONS_READ" > "$_merged" 2>/dev/null; then
            mv "$_merged" "$DURATIONS_FILE" 2>/dev/null || true
        fi
    fi
fi

while IFS= read -r line; do
    [ -n "$line" ] && broken_suites+=("$line")
done < <(sed -nE 's/^\[  FAILED  \] ([^ ]+): SetUpTestSuite or TearDownTestSuite$/\1/p' "$tmpdir"/shard_*.out 2>/dev/null | sort -u || true)

num_timeouts=${#timeout_lines[@]}
num_crashes=${#crash_lines[@]}
# Anything discovered that neither passed, failed, timed out, nor crashed was
# not actually run: a DISABLED_-prefixed test (gtest lists but skips it) or a
# runtime GTEST_SKIP (e.g. a device test with no usable GPU). Derive it so the
# tally always reconciles to Discovered.
num_skipped=$(( num_tests - total_passed - total_failed - num_timeouts - num_crashes ))
[ "$num_skipped" -lt 0 ] && num_skipped=0

echo
echo "=== Test summary ==="
echo "Discovered: $num_tests   Workers: $shards   Elapsed: ${elapsed}s"
echo "Passed: $total_passed   Failed: $total_failed   Timed out: $num_timeouts   Crashed: $num_crashes   Skipped/disabled: $num_skipped"

if [ ${#failure_lines[@]} -gt 0 ]; then
    echo
    echo "Failed tests:"
    for line in "${failure_lines[@]}"; do
        echo "  $line"
    done
fi

if [ ${#broken_suites[@]} -gt 0 ]; then
    echo
    echo "Suites that failed to set up or tear down (their tests count as skipped above):"
    for line in "${broken_suites[@]}"; do
        echo "  $line"
    done
fi

if [ "$num_timeouts" -gt 0 ]; then
    echo
    echo "Timed out (killed after ${TEST_TIMEOUT}s, not re-run):"
    for line in "${timeout_lines[@]}"; do
        echo "  ${line#>>> TIMEOUT }"
    done
fi

if [ "$num_crashes" -gt 0 ]; then
    echo
    echo "Crashed:"
    for line in "${crash_lines[@]}"; do
        echo "  ${line#>>> CRASH }"
    done
    echo
    echo "Re-run a crashing test in isolation with:"
    echo "  PARALLEL=0 ./cajeta_tests.sh <SuiteName.testName>"
fi

if [ "${VERBOSE:-}" = "1" ]; then
    echo
    echo "=== Per-shard output ==="
    for ((s=0; s<shards; s++)); do
        echo "----- shard ${s} -----"
        cat "$tmpdir/shard_${s}.out"
    done
fi

# KEEP_LOGS: persist the raw shard outputs (full per-test gtest text +
# crash/timeout markers) before the EXIT trap deletes the shard tmpdir.
# Best-effort — a log-copy failure must never change the run's verdict.
if [ -n "${KEEP_LOGS:-}" ]; then
    if mkdir -p "$KEEP_LOGS" 2>/dev/null \
        && cp "$tmpdir"/shard_*.out "$KEEP_LOGS"/ 2>/dev/null; then
        cp "$tmpdir"/srv_*.err "$KEEP_LOGS"/ 2>/dev/null || true
        echo
        echo ">> Shard logs kept in: $KEEP_LOGS"
    else
        echo ">> WARNING: KEEP_LOGS=$KEEP_LOGS — could not persist shard logs" >&2
    fi
fi

if [ "$total_failed" -gt 0 ] || [ ${#broken_suites[@]} -gt 0 ] || [ "$num_timeouts" -gt 0 ] || [ "$num_crashes" -gt 0 ]; then
    exit 1
fi

# Docstring example lint (docs-refactor 2.2.3): doc-comment examples in
# the stdlib/samples must be valid syntax — guards the `#Type local =`
# regression class. Fast (one grep) and tree-clean, so it gates the
# full suite. The broader docs checks (scripts/check-docs.sh) join once
# the tree's known link/snippet violations are fixed.
if ! "$SCRIPT_DIR/scripts/check-docstring-examples.sh"; then
    exit 1
fi

# The language tour builds, runs and passes its self-checks (about 70 s). Its
# demos are the end-to-end use of each feature; nothing else ran them.
if ! "$SCRIPT_DIR/scripts/check-tour.sh"; then
    exit 1
fi

# Release download surface (release-download-surface 1.1.x): the README table
# is generated at release time from what the run actually published, so no
# ordinary build exercises it. Render a fixture release instead. Fast and
# tree-clean, and it is the only thing between an asset-naming change and a
# table of links that 404 on the day of a release.
if ! "$SCRIPT_DIR/scripts/check-release-docs.sh"; then
    exit 1
fi

# The Windows JIT symbol bridge: the runtime bitcode's winpthread, 64-bit
# time and emutls imports must be bound in CajetaJitWinSymbols.cpp or the
# static release cajeta.exe runs no program in its JIT. Caught here on Linux.
if ! "$SCRIPT_DIR/scripts/check-jit-win-symbols.sh"; then
    exit 1
fi

# The driver's JIT resolves OpenSSL from its own process for library shims
# (dev.cajeta.crypto). The stdlib's TLS object used to hold the driver's only
# libssl reference; this checks libssl still resolves without it.
if [[ -x "$SCRIPT_DIR/build/src/cajeta" && "$(uname -s)" != MINGW* && "$(uname -s)" != MSYS* ]]; then
    if ! "$SCRIPT_DIR/scripts/check-jit-openssl.sh" "$SCRIPT_DIR/build/src/cajeta" >/dev/null; then
        "$SCRIPT_DIR/scripts/check-jit-openssl.sh" "$SCRIPT_DIR/build/src/cajeta"
        exit 1
    fi
fi

# The cajeta.dev downloads section, same reasoning: it is built from a file
# only a release writes, so nothing else exercises it. Skips itself where
# the site toolchain is absent, which is every C++-only host.
if ! "$SCRIPT_DIR/scripts/check-site-downloads.sh"; then
    exit 1
fi

# cvm's native package (cvm-installer 1.1.x): builds the .deb from an
# already-built cvm and inspects it without installing. Skips itself where
# dpkg-deb or a built cvm is absent.
# cvm declares its version twice and nothing joins them (cvm-installer 0.1.2).
if ! "$SCRIPT_DIR/scripts/check-cvm-version.sh"; then
    exit 1
fi

if ! "$SCRIPT_DIR/scripts/check-cvm-package.sh"; then
    exit 1
fi
exit 0
