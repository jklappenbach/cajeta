// LLVM optimization pipeline helpers. Cajeta's codegen path otherwise runs ONLY
// instruction selection, with no IR optimization over generated user code.

#pragma once

#include <functional>
#include <cstdint>
#include <vector>

#include "CompilerMode.h"   // OptLevel

#include "llvm/ADT/StringRef.h"

namespace llvm {
    class Value;
    class Module;
    class Function;
    class TargetMachine;
}

namespace cajeta {

    // CAJETA_TIME_PASSES: set (and not "0"), every pipeline run and every
    // codegen run prints LLVM's per-pass timing report to stderr, the answer
    // to "which pass is this hour in" when a debugger cannot attach. Reading
    // it also turns LLVM's timers on for the legacy codegen pass manager.
    bool timePassesWanted();

    // Run the standard per-module pipeline at `level` over `m`; a no-op at O0.
    // `tm` may be null, but O2/O3 vectorization cannot cost-model without it.
    void optimizeModule(llvm::Module& m, llvm::TargetMachine* tm, OptLevel level);

    // host-vector-width: replace each call of __cajeta_host_vector_bits in `m` with
    // the fixed-width vector register width its function is compiled for under `tm`,
    // or under a host TargetMachine when `tm` is null (the JIT compiles for the host).
    // Both optimize entry points run it; an archive never reaches them, so it keeps
    // the call for its consumer to answer.
    void resolveHostVectorBits(llvm::Module& m, llvm::TargetMachine* tm);

    // The same answer for a host-targeted JIT that never runs the optimizer: the width
    // a function compiled for this machine's CPU and features has. Cached.
    int32_t hostVectorBitsOfHost();

    // The symbol name the Cajeta.hostVectorBits() intrinsic calls.
    inline constexpr const char* kHostVectorBitsSymbol = "__cajeta_host_vector_bits";
}

// The JIT hosts' definition of kHostVectorBitsSymbol: hostVectorBitsOfHost().
extern "C" int32_t cajeta_jit_host_vector_bits();

namespace cajeta {

    // Run the ThinLTO PRE-LINK half at `level`: local optimization only, plus
    // AlwaysInliner even at O0. Pair with a bitcode-with-summary write.
    void optimizeModuleThinLTOPreLink(llvm::Module& m, llvm::TargetMachine* tm, OptLevel level);

    // Run the O2 function-simplification pipeline over one function — the "fusion"
    // a Tier-A Jit(f) applies to a specialized body. `tm` may be null here.
    void fuseFunction(llvm::Function& f, llvm::TargetMachine* tm);

    // fuseFunction over each of `fns`, sharing one pass environment.
    void fuseFunctions(const std::vector<llvm::Function*>& fns, llvm::TargetMachine* tm);

// Simplifies a cpu kernel's finished block as a later build of its module would, so that the bounds checks
// see each address worked out once. No vectorizer: one run after this pipeline breaks a workgroup reduce
// (open-defects D-30).
void settleFunction(llvm::Function& f, llvm::TargetMachine* tm);

// After a device kernel's bounds checks are in: the word each lane keeps becomes a value, and what the
// checks made foldable is folded.
void settleDeviceChecks(llvm::Function& f, llvm::TargetMachine* tm);

// After checks went into a cpu kernel's block: takes those that can be proven before a loop out of it.
void proveBlockBounds(llvm::Function& f, llvm::TargetMachine* tm);

    // Marks every loop of `f` as vectorized, so a later pipeline (an O3 or LTO link) does not vectorize a
    // finished kernel block again: a wave op's cross-lane meaning does not survive it (open-defects D-30).
    void sealLoops(llvm::Function& f);

    // Vectorize a single function, always and independent of `--opt`: the CPU
    // backend turns its per-block kernel wrapper's work-item loop into SIMD.
    //
    // `scalarizeVectorValues` is for a WAVE kernel wrapper and nothing else.
    // LoopVectorize refuses a loop holding an instruction whose result type is
    // not a valid vector ELEMENT type, and a fixed vector type is not one, so a
    // single cajeta `Vector<T,N>` value (vload, asWords, asBytes, dotAccum) in
    // the region refuses the whole work-item loop with "instruction return type
    // cannot be vectorized" and the wave op is left scalar. Breaking those
    // values into scalars first lets the work-item loop widen at the wave
    // width, and the wave op is what the lanes are FOR. An ordinary
    // data-parallel cpu kernel keeps its vector values, where a
    // `Vector<float32,4>` is deliberate host SIMD.
    // `kernelName` names the kernel in the scalar-twin refusal; empty means the
    // function's own name. `blockX` is the wrapper's block width (ntid.x), an
    // argument of `f`: a block of one work-item is a one-lane wave, and its
    // scalar twin is allowed to run.
    void vectorizeFunction(llvm::Function& f, llvm::TargetMachine* tm,
                           bool scalarizeVectorValues = false,
                           llvm::StringRef kernelName = {},
                           llvm::Value* blockX = nullptr,
                           const std::function<void(llvm::Function&)>& beforeLoops = {});

} // namespace cajeta
