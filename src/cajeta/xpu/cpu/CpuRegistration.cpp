// CPU kernel registration pass — see header. Each @Kernel is lowered into a
// fresh module, linked in under a decorated symbol, and registered by a ctor.

#include "CpuRegistration.h"
#include "cajeta/xpu/cpu/CpuItemHeadZero.h"
#include "cajeta/xpu/cpu/CpuAccessBounds.h"
#include "cajeta/xpu/core/KernelExtent.h"
#include "llvm/IR/InlineAsm.h"
#include <set>
#include <llvm/IR/DiagnosticInfo.h>
#include "CpuKernelLowering.h"
#include "cajeta/xpu/core/DeclarationCheck.h"
#include "../lowering/KernelLowering.h"   // collectKernelParamInfo / KernelParamInfo
#include "CpuBackend.h"
#include "../core/XpuKernelGate.h"
#include "cajeta/xpu/core/KernelManifest.h"
#include "cajeta_xpu_abi.h"   // CAJETA_XPU_ABI_VERSION for the manifest identity
#include "CpuBarrierFission.h"
#include "cajeta/compile/Optimizer.h"

#include "cajeta/method/Method.h"
#include "cajeta/compile/CajetaModule.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/xpu/core/XpuAttributes.h"
#include "cajeta/error/Exception.h"
#include <cctype>
#include <map>

#include "llvm/ADT/DepthFirstIterator.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Linker/Linker.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/ValueMapper.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

#include <chrono>
#include <thread>
#include <future>
#include <cstdlib>

namespace cajeta {
namespace xpu {
namespace cpu {

namespace {

// Debug seam: CAJETA_XPU_CPU_NO_VECTORIZE skips the work-item LoopVectorize pass.
bool cpuVectorizeDisabled() {
    return std::getenv("CAJETA_XPU_CPU_NO_VECTORIZE") != nullptr;
}

// The vectorize DEADLINE. LoopVectorize's VPlan CSE is superlinear in the
// plan, and no size the wrapper shows before the pass predicts it: on the
// cajeta-llm program (2026-10-08, every tile distributed) two 4-block
// work-item loops of 18k and 19k instructions took 135 s and 2 s, a 37k loop
// bailed in 0.4 s, and iq3xxsF16CoopIdN64Kernel's 39k loop sat two hours in
// VPlanTransforms::cse (sampled under gdb). So the bound is wall-clock: the
// pipeline runs on a worker, and a wrapper that passes the deadline ENDS THE
// COMPILE with an error naming the kernel and this lever (the worker owns the
// module and cannot be stopped, and a silent per-kernel decline would make the
// census depend on the machine's speed). The hold the error prescribes,
// @Unlowered(backend = "cpu"), is what refuses the kernel by name afterwards.
// CAJETA_XPU_CPU_VECTORIZE_DEADLINE_S overrides the default of 600; _MS is the
// test seam; 0 removes the deadline.
unsigned long long cpuVectorizeDeadlineMs() {
    if (const char* e = std::getenv("CAJETA_XPU_CPU_VECTORIZE_DEADLINE_MS"))
        return std::strtoull(e, nullptr, 10);
    if (const char* e = std::getenv("CAJETA_XPU_CPU_VECTORIZE_DEADLINE_S"))
        return std::strtoull(e, nullptr, 10) * 1000ULL;
    return 600ULL * 1000ULL;
}

// The most work items a block of this kernel holds: the one block its launch sites pass, else what it
// declares; 0 for neither.
unsigned mostItemsOf(Method& method) {
    if (const auto& pin = method.pinnedLaunchBlock()) return (*pin)[0] * (*pin)[1] * (*pin)[2];
    if (auto attr = XpuKernelAttr::from(method)) return attr->maxThreads().value_or(0);
    return 0;
}

// The step that shows a kernel's own arrays safe before its loops are vectorized, or none with checks off.
std::function<void(llvm::Function&)> ownArrayProof(const MethodPtr& kernel, unsigned nReal,
                                                   const std::set<unsigned>& shownBuffers) {
    Method& method = *kernel;
    BoundsCheck mode = BoundsCheck::On;
    if (auto owner = method.getModule()) mode = owner->getFlags().bounds;
    if (mode == BoundsCheck::Off || std::getenv("CAJETA_XPU_CPU_NO_CHECKS") || std::getenv("CAJETA_XPU_CPU_NO_OWN_CHECKS")
            || std::getenv("CAJETA_XPU_CPU_NO_ARRAY_PROOF"))
        return {};
    const unsigned most = mostItemsOf(method);
    const bool trap = mode == BoundsCheck::Trap;
    return [=](llvm::Function& wrapper) {
        stateExtents(wrapper, kernel);
        for (unsigned k : shownBuffers) wrapper.addFnAttr("cajeta.xpu.extent.shown." + std::to_string(k));
        showOwnArrays(wrapper, nReal, nReal + 3, most, trap);
    };
}

// Runs vectorizeFunction under the deadline (see cpuVectorizeDeadlineMs).
void vectorizeUnderDeadline(llvm::Function& wrapper, llvm::TargetMachine* tm,
                            bool waveKernel, const std::string& entryName,
                            llvm::Value* ntidX, const std::function<void(llvm::Function&)>& beforeLoops) {
    const unsigned long long ms = cpuVectorizeDeadlineMs();
    if (ms == 0) {
        vectorizeFunction(wrapper, tm, waveKernel && !wrapper.hasFnAttribute("cajeta.xpu.keep-vectors"), entryName, ntidX,
                          beforeLoops);
        return;
    }
    std::promise<void> done;
    std::future<void> fut = done.get_future();
    std::thread worker([&]() {
        // CAJETA_XPU_FAULT=vectorize-stall: the test's stand-in for a pass
        // that does not come back, twice the deadline of sleep first.
        if (xpuFault("vectorize-stall"))
            std::this_thread::sleep_for(std::chrono::milliseconds(2 * ms + 50));
        vectorizeFunction(wrapper, tm, waveKernel && !wrapper.hasFnAttribute("cajeta.xpu.keep-vectors"), entryName, ntidX,
                          beforeLoops);
        done.set_value();
    });
    if (fut.wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready) {
        worker.join();
        return;
    }
    // The worker is spinning inside LoopVectorize on this module; nothing
    // after this point may touch the module, so the compile ends here.
    fprintf(stderr,
            "cajeta: error: [xpu-kernel-hung] %s: LoopVectorize did not finish its "
            "cpu work-item loop within %llu ms (CAJETA_XPU_CPU_VECTORIZE_DEADLINE_S, "
            "default 600 s); the compile stops here. Hold the kernel with "
            "@Unlowered(backend = \"cpu\", tracked = \"<plan item>\", hold = true) so it "
            "is skipped before lowering and refused by name, or raise the deadline "
            "(xpu-kernel-adaptor 6.4.16)\n",
            entryName.c_str(), ms);
    fflush(stderr);
    fflush(stdout);
    worker.detach();
    std::_Exit(3);
}

// CAJETA_XPU_CPU_VECTORIZE_TRACE=1: one line per wrapper with its instruction
// count and the vectorize pipeline's wall time, which is how the budget's
// default was set and how it is re-measured.
bool cpuVectorizeTraced() {
    return std::getenv("CAJETA_XPU_CPU_VECTORIZE_TRACE") != nullptr;
}

// --- Increment 5C: wave-op SIMD via the Vector Function ABI ----------------
// A wave op lowers to a scalar `__cajeta_xpu_wave_*` call; these give it a
// SIMD variant and force the work-item loop to the host's width W.

// The host's native i32 vector width, 0 without a TM. This is the wave width.
unsigned cpuVectorWidthI32(llvm::TargetMachine* tm, llvm::Function& f) {
    // Debug seam (the 5C flat-wave spike): force a cooperative wave to a fixed
    // width regardless of the kernel, to prove LoopVectorize takes VF=N at 2x
    // the register width with width-N wave-op variants.
    if (const char* e = std::getenv("CAJETA_XPU_CPU_WAVE_WIDTH")) {
        unsigned w = (unsigned) std::strtoul(e, nullptr, 10);
        if (w >= 2) return w;
    }
    // Per-kernel width: a DISTRIBUTED cooperative-matrix kernel pins the wave
    // width it was laid out for (prepareDistributedCoopMatrix, waveW == Cols) as
    // a `cajeta.xpu.coop-wavew` attribute on the kernel. Force the work-item loop
    // to that exact width rather than the host's. The marker is found in one of
    // two places: on `f` itself (the barrier-fission path clones the body into
    // the wrapper and copies the marker across before erasing the kernel), or on
    // the kernel `f` still calls (the plain single-loop path). Check both.
    auto readMarker = [](llvm::Function& g) -> unsigned {
        if (!g.hasFnAttribute("cajeta.xpu.coop-wavew")) return 0;
        return (unsigned) std::strtoul(
            g.getFnAttribute("cajeta.xpu.coop-wavew")
                .getValueAsString().str().c_str(),
            nullptr, 10);
    };
    if (unsigned w = readMarker(f); w >= 2) return w;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(&in))
                if (auto* cf = call->getCalledFunction())
                    if (unsigned w = readMarker(*cf); w >= 2) return w;
    if (!tm) return 0;
    llvm::TargetTransformInfo tti = tm->getTargetTransformInfo(f);
    llvm::TypeSize bits =
        tti.getRegisterBitWidth(llvm::TargetTransformInfo::RGK_FixedWidthVector);
    if (bits.isScalable() || bits.getFixedValue() < 32) return 0;
    return (unsigned) (bits.getFixedValue() / 32);
}

// The verb a kernel used from the Group surface (`Group.width`, …), left on
// the function by the lowering where that surface folds, or "" when none.
std::string groupSurfaceUse(llvm::Function& f) {
    if (!f.hasFnAttribute("cajeta.xpu.uses-group")) return "";
    return f.getFnAttribute("cajeta.xpu.uses-group").getValueAsString().str();
}

// True iff `f` calls the named runtime wave stub.
bool callsRuntimeFn(llvm::Function& f, llvm::StringRef name) {
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(&in))
                if (auto* cf = call->getCalledFunction())
                    if (cf->getName() == name) return true;
    return false;
}

// The same question asked of the kernel AND the @Device helpers it reaches:
// q4kQ8WaveMatVecColsKernel keeps its eight reduces in colsStore, which is
// inlined only after the fission decision, so the kernel itself showed no
// wave op, fission was skipped, and the reduce the helper brought in sat
// beside an un-scaffolded lane-strided loop (xpu-kernel-adaptor 4.2.1,
// 2026-10-09).
static bool callsRuntimeFnTransitively(llvm::Function& f, llvm::StringRef name) {
    llvm::SmallPtrSet<llvm::Function*, 16> seen;
    llvm::SmallVector<llvm::Function*, 16> work{&f};
    while (!work.empty()) {
        llvm::Function* cur = work.pop_back_val();
        if (!seen.insert(cur).second) continue;
        for (auto& bb : *cur)
            for (auto& in : bb)
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&in))
                    if (auto* cf = call->getCalledFunction()) {
                        if (cf->getName() == name) return true;
                        if (!cf->isDeclaration()) work.push_back(cf);
                    }
    }
    return false;
}

// An empty `internal alwaysinline memory(none)` shell for the caller to fill.
llvm::Function* makeVariantShell(llvm::Module& m, const std::string& name,
                                 llvm::FunctionType* fnTy) {
    if (auto* existing = m.getFunction(name)) return existing;
    auto* fn = llvm::Function::Create(
        fnTy, llvm::GlobalValue::InternalLinkage, name, &m);
    fn->addFnAttr(llvm::Attribute::AlwaysInline);
    fn->setDoesNotThrow();
    fn->setWillReturn();
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    return fn;
}

// One wave op's width-W SIMD variants: an unmasked `_vW` and a masked `_Mv16`.
// A float wave sum in the order every backend uses: an xor butterfly, where
// each lane adds its partner at distance 1, 2, 4 ... W/2 (ReferenceInterpreter.md).
// Addition commutes exactly, so every lane holds the same sum and lane 0 is
// the result. An ordered vector reduce adds the lanes in lane order instead,
// which differs in the last bits; the butterfly is also log2(W) steps, not W.
llvm::Value* xorButterflySum(llvm::IRBuilder<>& b, llvm::Value* v, unsigned W) {
    for (unsigned d = 1; d < W; d <<= 1) {
        llvm::SmallVector<int, 64> mask;
        for (unsigned i = 0; i < W; ++i) mask.push_back((int) (i ^ d));
        v = b.CreateFAdd(v, b.CreateShuffleVector(v, v, mask, "wsum.partner"), "wsum.step");
    }
    return b.CreateExtractElement(v, b.getInt32(0), "wsum");
}

void attachWaveVariants(llvm::Module& m, llvm::StringRef scalarName,
                        unsigned W) {
    llvm::Function* scalar = m.getFunction(scalarName);
    if (!scalar) return;
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
    llvm::Type* i1 = llvm::Type::getInt1Ty(ctx);
    auto* maskTy = llvm::FixedVectorType::get(i1, W);
    const std::string sw = std::to_string(W);

    // The VFABI token string: `_ZGV_LLVM_N<W><tokens>_<scalar>(<unmasked>)`.
    std::string tokens;
    llvm::Function* unmasked = nullptr;
    llvm::Function* masked = nullptr;

    if (scalarName == "__cajeta_xpu_wave_reduce_sum_u32") {
        tokens = "v";
        auto* vTy = llvm::FixedVectorType::get(i32, W);
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, {vTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            llvm::Value* s = b.CreateAddReduce(unmasked->getArg(0));
            b.CreateRet(b.CreateVectorSplat(W, s));
        }
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(vTy, {vTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* sel = b.CreateSelect(masked->getArg(1), masked->getArg(0),
                                              llvm::Constant::getNullValue(vTy));
            llvm::Value* s = b.CreateAddReduce(sel);
            b.CreateRet(b.CreateVectorSplat(W, s));
        }
    } else if (scalarName == "__cajeta_xpu_wave_ballot_sync") {
        tokens = "v";
        auto* pTy = llvm::FixedVectorType::get(i1, W);     // per-lane predicate
        auto* rTy = llvm::FixedVectorType::get(i64, W);    // broadcast mask
        auto* iW = llvm::Type::getIntNTy(ctx, W);
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(rTy, {pTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            llvm::Value* bits = b.CreateBitCast(unmasked->getArg(0), iW);
            llvm::Value* z = b.CreateZExt(bits, i64);
            b.CreateRet(b.CreateVectorSplat(W, z));
        }
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(rTy, {pTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* act = b.CreateAnd(masked->getArg(0), masked->getArg(1));
            llvm::Value* bits = b.CreateBitCast(act, iW);
            llvm::Value* z = b.CreateZExt(bits, i64);
            b.CreateRet(b.CreateVectorSplat(W, z));
        }
    } else if (scalarName == "__cajeta_xpu_wave_shuffle_sync_u32") {
        tokens = "vv";
        auto* vTy = llvm::FixedVectorType::get(i32, W);
        auto build = [&](llvm::Function* fn) {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", fn));
            llvm::Value* val = fn->getArg(0);
            llvm::Value* src = fn->getArg(1);
            llvm::Value* res = llvm::PoisonValue::get(vTy);
            for (unsigned i = 0; i < W; ++i) {
                llvm::Value* lane =
                    b.CreateExtractElement(src, b.getInt32(i));   // i32 src lane
                llvm::Value* picked = b.CreateExtractElement(val, lane);
                res = b.CreateInsertElement(res, picked, b.getInt32(i));
            }
            b.CreateRet(res);
        };
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, {vTy, vTy}, false));
        build(unmasked);
        masked = makeVariantShell(
            m, scalarName.str() + "_Mv" + sw,
            llvm::FunctionType::get(vTy, {vTy, vTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* val = masked->getArg(0);
            llvm::Value* src = masked->getArg(1);
            llvm::Value* res = llvm::PoisonValue::get(vTy);
            for (unsigned i = 0; i < W; ++i) {
                llvm::Value* lane = b.CreateExtractElement(src, b.getInt32(i));
                llvm::Value* picked = b.CreateExtractElement(val, lane);
                res = b.CreateInsertElement(res, picked, b.getInt32(i));
            }
            b.CreateRet(res);
        }
    } else if (scalarName == "__cajeta_xpu_wave_reduce_max_u32" ||
               scalarName == "__cajeta_xpu_wave_reduce_min_u32" ||
               scalarName == "__cajeta_xpu_wave_reduce_smax_u32" ||
               scalarName == "__cajeta_xpu_wave_reduce_smin_u32" ||
               scalarName == "__cajeta_xpu_wave_reduce_and_u32" ||
               scalarName == "__cajeta_xpu_wave_reduce_or_u32" ||
               scalarName == "__cajeta_xpu_wave_reduce_xor_u32") {
        // Beyond sum; the masked form folds inactive lanes to the identity.
        tokens = "v";
        auto* vTy = llvm::FixedVectorType::get(i32, W);
        auto reduceOf = [&](llvm::IRBuilder<>& b, llvm::Value* x) -> llvm::Value* {
            if (scalarName == "__cajeta_xpu_wave_reduce_max_u32")
                return b.CreateIntMaxReduce(x, /*IsSigned=*/false);
            if (scalarName == "__cajeta_xpu_wave_reduce_min_u32")
                return b.CreateIntMinReduce(x, /*IsSigned=*/false);
            if (scalarName == "__cajeta_xpu_wave_reduce_smax_u32")
                return b.CreateIntMaxReduce(x, /*IsSigned=*/true);
            if (scalarName == "__cajeta_xpu_wave_reduce_smin_u32")
                return b.CreateIntMinReduce(x, /*IsSigned=*/true);
            if (scalarName == "__cajeta_xpu_wave_reduce_and_u32")
                return b.CreateAndReduce(x);
            if (scalarName == "__cajeta_xpu_wave_reduce_or_u32")
                return b.CreateOrReduce(x);
            return b.CreateXorReduce(x);
        };
        uint32_t ident =  // AND = all-ones, MIN = UINT_MAX, SMAX = INT_MIN, SMIN = INT_MAX
            (scalarName == "__cajeta_xpu_wave_reduce_and_u32" ||
             scalarName == "__cajeta_xpu_wave_reduce_min_u32") ? 0xFFFFFFFFu
            : scalarName == "__cajeta_xpu_wave_reduce_smax_u32" ? 0x80000000u
            : scalarName == "__cajeta_xpu_wave_reduce_smin_u32" ? 0x7FFFFFFFu : 0u;
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, {vTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            b.CreateRet(b.CreateVectorSplat(W, reduceOf(b, unmasked->getArg(0))));
        }
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(vTy, {vTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* idv = b.CreateVectorSplat(
                W, llvm::ConstantInt::get(i32, ident));
            llvm::Value* sel = b.CreateSelect(masked->getArg(1),
                                              masked->getArg(0), idv);
            b.CreateRet(b.CreateVectorSplat(W, reduceOf(b, sel)));
        }
    } else if (scalarName == "__cajeta_xpu_wave_reduce_sum_f32" ||
               scalarName == "__cajeta_xpu_wave_reduce_max_f32" ||
               scalarName == "__cajeta_xpu_wave_reduce_min_f32") {
        tokens = "v";
        llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
        auto* vTy = llvm::FixedVectorType::get(f32, W);
        const bool isSum = scalarName == "__cajeta_xpu_wave_reduce_sum_f32";
        const bool isMin = scalarName == "__cajeta_xpu_wave_reduce_min_f32";
        auto reduceOf = [&](llvm::IRBuilder<>& b, llvm::Value* x) -> llvm::Value* {
            if (isSum) return xorButterflySum(b, x, W);
            if (isMin) return b.CreateFPMinReduce(x);
            return b.CreateFPMaxReduce(x);
        };
        llvm::Constant* ident = isSum
            ? llvm::ConstantFP::get(f32, 0.0)
            : llvm::ConstantFP::get(f32, isMin ? 3.402823466e38 : -3.402823466e38);
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, {vTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            b.CreateRet(b.CreateVectorSplat(W, reduceOf(b, unmasked->getArg(0))));
        }
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(vTy, {vTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* idv = b.CreateVectorSplat(W, ident);
            llvm::Value* sel = b.CreateSelect(masked->getArg(1),
                                              masked->getArg(0), idv);
            b.CreateRet(b.CreateVectorSplat(W, reduceOf(b, sel)));
        }
    } else if (scalarName == "__cajeta_xpu_wave_reduce_sum_f32_seg" ||
               scalarName == "__cajeta_xpu_wave_reduce_max_f32_seg") {
        // Segmented: each aligned span of `segment` lanes reduces on its own
        // and every lane of a span receives the span's result. The segment
        // rides as a data argument (uniform, so lane 0 of its vector is the
        // value), and the reduce is a butterfly over xor-partners at 1, 2,
        // 4 ... W/2 with each step taken only while the segment is wider
        // than the stride, so a runtime segment costs a select a step. The
        // masked form folds inactive lanes to the identity first.
        tokens = "vv";
        llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
        auto* vTy = llvm::FixedVectorType::get(f32, W);
        auto* segTy = llvm::FixedVectorType::get(i32, W);
        const bool isSum = scalarName == "__cajeta_xpu_wave_reduce_sum_f32_seg";
        llvm::Constant* ident = isSum
            ? llvm::ConstantFP::get(f32, 0.0)
            : llvm::ConstantFP::get(f32, -3.402823466e38);
        auto butterfly = [&](llvm::IRBuilder<>& b, llvm::Value* v, llvm::Value* segV) {
            llvm::Value* seg = b.CreateExtractElement(segV, b.getInt32(0), "seg");
            for (unsigned d = 1; d < W; d <<= 1) {
                llvm::SmallVector<int, 64> mask;
                for (unsigned i = 0; i < W; ++i) mask.push_back((int) (i ^ d));
                llvm::Value* partner = b.CreateShuffleVector(v, v, mask, "seg.partner");
                llvm::Value* cand = isSum
                    ? b.CreateFAdd(v, partner, "seg.sum")
                    : b.CreateMaxNum(v, partner);
                llvm::Value* take = b.CreateICmpUGT(seg, llvm::ConstantInt::get(i32, d), "seg.take");
                v = b.CreateSelect(b.CreateVectorSplat(W, take), cand, v, "seg.step");
            }
            return v;
        };
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, {vTy, segTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            b.CreateRet(butterfly(b, unmasked->getArg(0), unmasked->getArg(1)));
        }
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(vTy, {vTy, segTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* idv = b.CreateVectorSplat(W, ident);
            llvm::Value* sel = b.CreateSelect(masked->getArg(2), masked->getArg(0), idv);
            b.CreateRet(butterfly(b, sel, masked->getArg(1)));
        }
    } else if (scalarName.ends_with("_f32_m") &&
               scalarName.starts_with("__cajeta_xpu_wave_reduce_")) {
        llvm::StringRef base = scalarName.drop_back(2);   // strip "_m"
        tokens = "vv";
        llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
        auto* vTy = llvm::FixedVectorType::get(f32, W);
        const bool isSum = base == "__cajeta_xpu_wave_reduce_sum_f32";
        const bool isMin = base == "__cajeta_xpu_wave_reduce_min_f32";
        auto reduceOf = [&](llvm::IRBuilder<>& b, llvm::Value* x) -> llvm::Value* {
            if (isSum) return xorButterflySum(b, x, W);
            if (isMin) return b.CreateFPMinReduce(x);
            return b.CreateFPMaxReduce(x);
        };
        llvm::Constant* ident = isSum
            ? llvm::ConstantFP::get(f32, 0.0)
            : llvm::ConstantFP::get(f32, isMin ? 3.402823466e38 : -3.402823466e38);
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, {vTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            llvm::Value* idv = b.CreateVectorSplat(W, ident);
            llvm::Value* sel = b.CreateSelect(unmasked->getArg(1),
                                              unmasked->getArg(0), idv);
            b.CreateRet(b.CreateVectorSplat(W, reduceOf(b, sel)));
        }
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(vTy, {vTy, maskTy, maskTy},
                                                          false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* act = b.CreateAnd(masked->getArg(1), masked->getArg(2));
            llvm::Value* idv = b.CreateVectorSplat(W, ident);
            llvm::Value* sel = b.CreateSelect(act, masked->getArg(0), idv);
            b.CreateRet(b.CreateVectorSplat(W, reduceOf(b, sel)));
        }
    } else if (scalarName.ends_with("_u32_m") &&
               scalarName.starts_with("__cajeta_xpu_wave_reduce_")) {
        // Mask-as-data reduce (value, active): the guard rides as a DATA argument,
        // so the call sits in unconditional code and the plain `N` variant IS the
        // guarded op. `M` composes an enclosing residual predicate by AND.
        llvm::StringRef base = scalarName.drop_back(2);   // strip "_m"
        tokens = "vv";
        auto* vTy = llvm::FixedVectorType::get(i32, W);
        auto reduceOf = [&](llvm::IRBuilder<>& b, llvm::Value* x) -> llvm::Value* {
            if (base == "__cajeta_xpu_wave_reduce_sum_u32") return b.CreateAddReduce(x);
            if (base == "__cajeta_xpu_wave_reduce_max_u32")
                return b.CreateIntMaxReduce(x, /*IsSigned=*/false);
            if (base == "__cajeta_xpu_wave_reduce_min_u32")
                return b.CreateIntMinReduce(x, /*IsSigned=*/false);
            if (base == "__cajeta_xpu_wave_reduce_smax_u32")
                return b.CreateIntMaxReduce(x, /*IsSigned=*/true);
            if (base == "__cajeta_xpu_wave_reduce_smin_u32")
                return b.CreateIntMinReduce(x, /*IsSigned=*/true);
            if (base == "__cajeta_xpu_wave_reduce_and_u32") return b.CreateAndReduce(x);
            if (base == "__cajeta_xpu_wave_reduce_or_u32")  return b.CreateOrReduce(x);
            return b.CreateXorReduce(x);
        };
        const uint32_t ident =
            (base == "__cajeta_xpu_wave_reduce_and_u32" ||
             base == "__cajeta_xpu_wave_reduce_min_u32") ? 0xFFFFFFFFu
            : base == "__cajeta_xpu_wave_reduce_smax_u32" ? 0x80000000u
            : base == "__cajeta_xpu_wave_reduce_smin_u32" ? 0x7FFFFFFFu : 0u;
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, {vTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            llvm::Value* idv = b.CreateVectorSplat(
                W, llvm::ConstantInt::get(i32, ident));
            llvm::Value* sel = b.CreateSelect(unmasked->getArg(1),
                                              unmasked->getArg(0), idv);
            b.CreateRet(b.CreateVectorSplat(W, reduceOf(b, sel)));
        }
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(vTy, {vTy, maskTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* idv = b.CreateVectorSplat(
                W, llvm::ConstantInt::get(i32, ident));
            llvm::Value* act = b.CreateAnd(masked->getArg(1), masked->getArg(2));
            llvm::Value* sel = b.CreateSelect(act, masked->getArg(0), idv);
            b.CreateRet(b.CreateVectorSplat(W, reduceOf(b, sel)));
        }
    } else if (scalarName == "__cajeta_xpu_wave_prefix_sum_u32" ||
               scalarName == "__cajeta_xpu_wave_prefix_product_u32") {
        tokens = "v";
        auto* vTy = llvm::FixedVectorType::get(i32, W);
        bool sum = scalarName == "__cajeta_xpu_wave_prefix_sum_u32";
        uint32_t ident = sum ? 0u : 1u;
        auto op = [&](llvm::IRBuilder<>& b, llvm::Value* a, llvm::Value* x) {
            return sum ? b.CreateAdd(a, x) : b.CreateMul(a, x);
        };
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, {vTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            llvm::Value* x = unmasked->getArg(0);
            llvm::Value* res = llvm::PoisonValue::get(vTy);
            llvm::Value* acc = llvm::ConstantInt::get(i32, ident);
            for (unsigned i = 0; i < W; ++i) {
                res = b.CreateInsertElement(res, acc, b.getInt32(i));
                acc = op(b, acc, b.CreateExtractElement(x, b.getInt32(i)));
            }
            b.CreateRet(res);
        }
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(vTy, {vTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* idv = b.CreateVectorSplat(
                W, llvm::ConstantInt::get(i32, ident));
            llvm::Value* x = b.CreateSelect(masked->getArg(1),
                                            masked->getArg(0), idv);
            llvm::Value* res = llvm::PoisonValue::get(vTy);
            llvm::Value* acc = llvm::ConstantInt::get(i32, ident);
            for (unsigned i = 0; i < W; ++i) {
                res = b.CreateInsertElement(res, acc, b.getInt32(i));
                acc = op(b, acc, b.CreateExtractElement(x, b.getInt32(i)));
            }
            b.CreateRet(res);
        }
    } else if (scalarName == "__cajeta_xpu_wave_reduce_sum_i64" ||
               scalarName == "__cajeta_xpu_wave_reduce_smax_i64" ||
               scalarName == "__cajeta_xpu_wave_reduce_smin_i64" ||
               (scalarName.ends_with("_i64_m") &&
                scalarName.starts_with("__cajeta_xpu_wave_reduce_"))) {
        // The int64 reduces, plain and mask-as-data: the 32-bit variants over
        // <W x i64>. The mask-as-data form takes the guard as a second argument.
        const bool asData = scalarName.ends_with("_m");
        const llvm::StringRef base = asData ? scalarName.drop_back(2) : scalarName;
        tokens = asData ? "vv" : "v";
        auto* vTy = llvm::FixedVectorType::get(i64, W);
        auto reduceOf = [&](llvm::IRBuilder<>& b, llvm::Value* x) -> llvm::Value* {
            if (base == "__cajeta_xpu_wave_reduce_smax_i64")
                return b.CreateIntMaxReduce(x, /*IsSigned=*/true);
            if (base == "__cajeta_xpu_wave_reduce_smin_i64")
                return b.CreateIntMinReduce(x, /*IsSigned=*/true);
            return b.CreateAddReduce(x);
        };
        const uint64_t ident = base == "__cajeta_xpu_wave_reduce_smax_i64" ? 0x8000000000000000ull
                             : base == "__cajeta_xpu_wave_reduce_smin_i64" ? 0x7FFFFFFFFFFFFFFFull
                                                                           : 0ull;
        llvm::Constant* idc = llvm::ConstantInt::get(i64, ident);
        std::vector<llvm::Type*> uArgs = {vTy};
        if (asData) uArgs.push_back(maskTy);
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, uArgs, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            llvm::Value* x = unmasked->getArg(0);
            if (asData) x = b.CreateSelect(unmasked->getArg(1), x, b.CreateVectorSplat(W, idc));
            b.CreateRet(b.CreateVectorSplat(W, reduceOf(b, x)));
        }
        std::vector<llvm::Type*> mArgs = uArgs;
        mArgs.push_back(maskTy);
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(vTy, mArgs, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* act = asData ? b.CreateAnd(masked->getArg(1), masked->getArg(2))
                                      : masked->getArg(1);
            llvm::Value* x = b.CreateSelect(act, masked->getArg(0), b.CreateVectorSplat(W, idc));
            b.CreateRet(b.CreateVectorSplat(W, reduceOf(b, x)));
        }
    } else if (scalarName.starts_with("__cajeta_xpu_wave_prefix_smax_") ||
               scalarName.starts_with("__cajeta_xpu_wave_prefix_smin_")) {
        // The signed max and min exclusive scans over <W x i32> or <W x i64>.
        tokens = "v";
        const bool isMax = scalarName.starts_with("__cajeta_xpu_wave_prefix_smax_");
        llvm::Type* eTy = scalarName.ends_with("_i64") ? i64 : i32;
        auto* vTy = llvm::FixedVectorType::get(eTy, W);
        const unsigned bits = eTy->getIntegerBitWidth();
        llvm::Constant* idc = llvm::ConstantInt::get(
            eTy, isMax ? llvm::APInt::getSignedMinValue(bits) : llvm::APInt::getSignedMaxValue(bits));
        auto scan = [&](llvm::IRBuilder<>& b, llvm::Value* x) {
            llvm::Value* res = llvm::PoisonValue::get(vTy);
            llvm::Value* acc = idc;
            for (unsigned i = 0; i < W; ++i) {
                res = b.CreateInsertElement(res, acc, b.getInt32(i));
                acc = b.CreateBinaryIntrinsic(isMax ? llvm::Intrinsic::smax : llvm::Intrinsic::smin,
                                              acc, b.CreateExtractElement(x, b.getInt32(i)));
            }
            return res;
        };
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, {vTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            b.CreateRet(scan(b, unmasked->getArg(0)));
        }
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(vTy, {vTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* x = b.CreateSelect(masked->getArg(1), masked->getArg(0),
                                            b.CreateVectorSplat(W, idc));
            b.CreateRet(scan(b, x));
        }
    } else if (scalarName == "__cajeta_xpu_wave_prefix_sum_i64") {
        // The int64 exclusive prefix sum: the 32-bit variant over <W x i64>.
        tokens = "v";
        auto* vTy = llvm::FixedVectorType::get(i64, W);
        auto scan = [&](llvm::IRBuilder<>& b, llvm::Value* x) {
            llvm::Value* res = llvm::PoisonValue::get(vTy);
            llvm::Value* acc = llvm::ConstantInt::get(i64, 0);
            for (unsigned i = 0; i < W; ++i) {
                res = b.CreateInsertElement(res, acc, b.getInt32(i));
                acc = b.CreateAdd(acc, b.CreateExtractElement(x, b.getInt32(i)));
            }
            return res;
        };
        unmasked = makeVariantShell(m, scalarName.str() + "_v" + sw,
                                    llvm::FunctionType::get(vTy, {vTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", unmasked));
            b.CreateRet(scan(b, unmasked->getArg(0)));
        }
        masked = makeVariantShell(m, scalarName.str() + "_Mv" + sw,
                                  llvm::FunctionType::get(vTy, {vTy, maskTy}, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", masked));
            llvm::Value* x = b.CreateSelect(masked->getArg(1), masked->getArg(0),
                                            llvm::Constant::getNullValue(vTy));
            b.CreateRet(scan(b, x));
        }
    } else {
        return;
    }

    const std::string base = "_ZGV_LLVM_N" + sw + tokens + "_" + scalarName.str();
    const std::string mbase = "_ZGV_LLVM_M" + sw + tokens + "_" + scalarName.str();
    const std::string attr =
        base + "(" + unmasked->getName().str() + ")," +
        mbase + "(" + masked->getName().str() + ")";
    scalar->addFnAttr("vector-function-abi-variant", attr);
}

// A wave kernel's `exp` calls go through a scalar shim with width-W variants that make one scalar call
// when every (active) lane holds the same value, as a wave-uniform score does; otherwise a call a lane.
// Results are the scalar call's, bit for bit. restoreScalarExp undoes what LoopVectorize left scalar.
const char* const kExpShim = "__cajeta_xpu_cpu_exp_f32";
unsigned routeWaveExp(llvm::Function& f, llvm::Module& m, unsigned W) {
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
    llvm::SmallVector<llvm::IntrinsicInst*, 16> calls;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(&in))
                if (ii->getIntrinsicID() == llvm::Intrinsic::exp && ii->getType() == f32) calls.push_back(ii);
    if (calls.empty()) return 0;
    llvm::Function* shim = m.getFunction(kExpShim);
    if (!shim) {
        shim = llvm::Function::Create(llvm::FunctionType::get(f32, {f32}, false),
                                      llvm::GlobalValue::InternalLinkage, kExpShim, &m);
        shim->addFnAttr(llvm::Attribute::NoInline);
        shim->setDoesNotThrow();
        shim->setWillReturn();
        shim->setMemoryEffects(llvm::MemoryEffects::none());
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", shim));
        b.CreateRet(b.CreateUnaryIntrinsic(llvm::Intrinsic::exp, shim->getArg(0)));
    }
    const std::string sw = std::to_string(W);
    auto* vTy = llvm::FixedVectorType::get(f32, W);
    auto* maskTy = llvm::FixedVectorType::get(llvm::Type::getInt1Ty(ctx), W);
    auto body = [&](llvm::Function* fn, bool masked) {
        if (!fn->empty()) return;
        auto* entry = llvm::BasicBlock::Create(ctx, "entry", fn);
        auto* one = llvm::BasicBlock::Create(ctx, "one", fn);
        auto* each = llvm::BasicBlock::Create(ctx, "each", fn);
        llvm::IRBuilder<> b(entry);
        llvm::Value* v = fn->getArg(0);
        llvm::Value* first = llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
        llvm::Value* mask = masked ? fn->getArg(1) : nullptr;
        if (mask) {
            llvm::Type* bitsTy = llvm::IntegerType::get(ctx, W);
            llvm::Value* bits = b.CreateBitCast(mask, bitsTy);
            llvm::Value* tz = b.CreateBinaryIntrinsic(llvm::Intrinsic::cttz, bits, b.getTrue());
            first = b.CreateSelect(b.CreateICmpEQ(bits, llvm::ConstantInt::get(bitsTy, 0)), first,
                                   b.CreateZExtOrTrunc(tz, llvm::Type::getInt32Ty(ctx)));
        }
        llvm::Value* x0 = b.CreateExtractElement(v, first);
        llvm::Value* same = b.CreateFCmpOEQ(v, b.CreateVectorSplat(W, x0));
        if (mask) same = b.CreateOr(same, b.CreateNot(mask));
        b.CreateCondBr(b.CreateAndReduce(same), one, each);
        b.SetInsertPoint(one);
        b.CreateRet(b.CreateVectorSplat(W, b.CreateUnaryIntrinsic(llvm::Intrinsic::exp, x0)));
        b.SetInsertPoint(each);
        b.CreateRet(b.CreateUnaryIntrinsic(llvm::Intrinsic::exp, v));
    };
    llvm::Function* unmasked = makeVariantShell(m, std::string(kExpShim) + "_v" + sw,
                                                llvm::FunctionType::get(vTy, {vTy}, false));
    llvm::Function* masked = makeVariantShell(m, std::string(kExpShim) + "_Mv" + sw,
                                              llvm::FunctionType::get(vTy, {vTy, maskTy}, false));
    body(unmasked, false);
    body(masked, true);
    shim->addFnAttr("vector-function-abi-variant",
                    "_ZGV_LLVM_N" + sw + "v_" + kExpShim + "(" + unmasked->getName().str() + "),"
                    + "_ZGV_LLVM_M" + sw + "v_" + kExpShim + "(" + masked->getName().str() + ")");
    for (llvm::IntrinsicInst* ii : calls) {
        llvm::CallInst* c = llvm::CallInst::Create(shim, {ii->getArgOperand(0)}, "", ii->getIterator());
        c->setFastMathFlags(ii->getFastMathFlags());
        c->takeName(ii);
        ii->replaceAllUsesWith(c);
        ii->eraseFromParent();
    }
    return (unsigned) calls.size();
}

// The arm's first exp shim call, when everything before it in the arm is a read of stack memory or
// arithmetic, so the argument can be computed ahead of the branch.
static llvm::CallInst* leadingArmExp(llvm::BasicBlock* arm, llvm::Function* shim) {
    for (llvm::Instruction& in : *arm) {
        if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
            return c->getCalledFunction() == shim ? c : nullptr;
        if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&in)) {
            if (!ld->isSimple() || !llvm::isa<llvm::AllocaInst>(llvm::getUnderlyingObject(ld->getPointerOperand())))
                return nullptr;
            continue;
        }
        if (llvm::isa<llvm::GetElementPtrInst>(in) || llvm::isa<llvm::CastInst>(in)
                || llvm::isa<llvm::BinaryOperator>(in) || llvm::isa<llvm::UnaryOperator>(in))
            continue;
        return nullptr;
    }
    return nullptr;
}

const char* const kExpPickShim = "__cajeta_xpu_cpu_exp_pick_f32";

// `exp(c ? a : b)` as a scalar shim. Its width-W variants make one scalar call for each arm that has
// lanes, when that arm's lanes hold one value; otherwise a call a lane.
static llvm::Function* expPickShim(llvm::Module& m, unsigned W) {
    if (llvm::Function* have = m.getFunction(kExpPickShim)) return have;
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
    llvm::Type* i1 = llvm::Type::getInt1Ty(ctx);
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    auto* shim = llvm::Function::Create(llvm::FunctionType::get(f32, {i1, f32, f32}, false),
                                        llvm::GlobalValue::InternalLinkage, kExpPickShim, &m);
    shim->addFnAttr(llvm::Attribute::NoInline);
    shim->setDoesNotThrow();
    shim->setWillReturn();
    shim->setMemoryEffects(llvm::MemoryEffects::none());
    {
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", shim));
        b.CreateRet(b.CreateUnaryIntrinsic(llvm::Intrinsic::exp,
            b.CreateSelect(shim->getArg(0), shim->getArg(1), shim->getArg(2))));
    }
    const std::string sw = std::to_string(W);
    auto* vTy = llvm::FixedVectorType::get(f32, W);
    auto* maskTy = llvm::FixedVectorType::get(i1, W);
    llvm::Type* bitsTy = llvm::IntegerType::get(ctx, W);
    auto body = [&](llvm::Function* fn, bool masked) {
        if (!fn->empty()) return;
        auto* entry = llvm::BasicBlock::Create(ctx, "entry", fn);
        auto* callA = llvm::BasicBlock::Create(ctx, "arm.a", fn);
        auto* midB = llvm::BasicBlock::Create(ctx, "mid", fn);
        auto* callB = llvm::BasicBlock::Create(ctx, "arm.b", fn);
        auto* done = llvm::BasicBlock::Create(ctx, "done", fn);
        auto* each = llvm::BasicBlock::Create(ctx, "each", fn);
        llvm::IRBuilder<> b(entry);
        llvm::Value* cond = fn->getArg(0);
        llvm::Value* active = masked ? static_cast<llvm::Value*>(fn->getArg(3))
                                     : llvm::Constant::getAllOnesValue(maskTy);
        llvm::Value* arm[2] = {b.CreateAnd(active, cond), b.CreateAnd(active, b.CreateNot(cond))};
        llvm::Value* any[2];
        llvm::Value* lead[2];
        llvm::Value* same = nullptr;
        for (unsigned i = 0; i < 2; ++i) {
            llvm::Value* bits = b.CreateBitCast(arm[i], bitsTy);
            any[i] = b.CreateICmpNE(bits, llvm::ConstantInt::get(bitsTy, 0));
            llvm::Value* tz = b.CreateBinaryIntrinsic(llvm::Intrinsic::cttz, bits, b.getTrue());
            llvm::Value* at = b.CreateSelect(any[i], b.CreateZExtOrTrunc(tz, i32), llvm::ConstantInt::get(i32, 0));
            lead[i] = b.CreateExtractElement(fn->getArg(1 + i), at);
            llvm::Value* eq = b.CreateOr(b.CreateFCmpOEQ(fn->getArg(1 + i), b.CreateVectorSplat(W, lead[i])),
                                         b.CreateNot(arm[i]));
            same = same ? b.CreateAnd(same, eq) : eq;
        }
        llvm::Value* zero = llvm::ConstantFP::get(f32, 0.0);
        llvm::BasicBlock* test = llvm::BasicBlock::Create(ctx, "test", fn, callA);
        b.CreateCondBr(b.CreateAndReduce(same), test, each);
        b.SetInsertPoint(test);
        b.CreateCondBr(any[0], callA, midB);
        b.SetInsertPoint(callA);
        llvm::Value* ea = b.CreateUnaryIntrinsic(llvm::Intrinsic::exp, lead[0]);
        b.CreateBr(midB);
        b.SetInsertPoint(midB);
        llvm::PHINode* ra = b.CreatePHI(f32, 2);
        ra->addIncoming(zero, test);
        ra->addIncoming(ea, callA);
        b.CreateCondBr(any[1], callB, done);
        b.SetInsertPoint(callB);
        llvm::Value* eb = b.CreateUnaryIntrinsic(llvm::Intrinsic::exp, lead[1]);
        b.CreateBr(done);
        b.SetInsertPoint(done);
        llvm::PHINode* rb = b.CreatePHI(f32, 2);
        rb->addIncoming(zero, midB);
        rb->addIncoming(eb, callB);
        b.CreateRet(b.CreateSelect(cond, b.CreateVectorSplat(W, ra), b.CreateVectorSplat(W, rb)));
        b.SetInsertPoint(each);
        b.CreateRet(b.CreateUnaryIntrinsic(llvm::Intrinsic::exp,
            b.CreateSelect(cond, fn->getArg(1), fn->getArg(2))));
    };
    llvm::Function* unmasked = makeVariantShell(m, std::string(kExpPickShim) + "_v" + sw,
                                                llvm::FunctionType::get(vTy, {maskTy, vTy, vTy}, false));
    llvm::Function* masked = makeVariantShell(m, std::string(kExpPickShim) + "_Mv" + sw,
                                              llvm::FunctionType::get(vTy, {maskTy, vTy, vTy, maskTy}, false));
    body(unmasked, false);
    body(masked, true);
    shim->addFnAttr("vector-function-abi-variant",
                    "_ZGV_LLVM_N" + sw + "vvv_" + kExpPickShim + "(" + unmasked->getName().str() + "),"
                    + "_ZGV_LLVM_M" + sw + "vvv_" + kExpPickShim + "(" + masked->getName().str() + ")");
    return shim;
}

// `if (c) { x = exp(a); .. } else { y = exp(b); .. }` becomes one pick-and-exp call ahead of the
// branch. Each arm reads the value its own call returned. Returns the pairs merged.
unsigned mergeArmExps(llvm::Function& f, unsigned W) {
    llvm::Function* shim = f.getParent()->getFunction(kExpShim);
    if (!shim) return 0;
    unsigned merged = 0;
    for (llvm::BasicBlock& head : f) {
        auto* br = llvm::dyn_cast<llvm::CondBrInst>(head.getTerminator());
        if (!br) continue;
        llvm::BasicBlock* arms[2] = {br->getSuccessor(0), br->getSuccessor(1)};
        if (arms[0] == arms[1]) continue;
        llvm::CallInst* calls[2] = {nullptr, nullptr};
        for (unsigned i = 0; i < 2; ++i)
            if (arms[i]->getSinglePredecessor() == &head) calls[i] = leadingArmExp(arms[i], shim);
        if (!calls[0] || !calls[1]) continue;
        llvm::Value* args[2];
        for (unsigned i = 0; i < 2; ++i) {
            llvm::ValueToValueMapTy map;
            for (llvm::Instruction& in : *arms[i]) {
                if (&in == calls[i]) break;
                llvm::Instruction* copy = in.clone();
                copy->insertBefore(br->getIterator());
                llvm::RemapInstruction(copy, map, llvm::RF_NoModuleLevelChanges | llvm::RF_IgnoreMissingLocals);
                map[&in] = copy;
            }
            llvm::Value* a = calls[i]->getArgOperand(0);
            auto it = map.find(a);
            args[i] = it != map.end() ? static_cast<llvm::Value*>(it->second) : a;
        }
        llvm::IRBuilder<> b(br);
        llvm::CallInst* one = b.CreateCall(expPickShim(*f.getParent(), W), {br->getCondition(), args[0], args[1]});
        llvm::FastMathFlags fmf = calls[0]->getFastMathFlags();
        fmf &= calls[1]->getFastMathFlags();
        one->setFastMathFlags(fmf);
        for (unsigned i = 0; i < 2; ++i) {
            calls[i]->replaceAllUsesWith(one);
            calls[i]->eraseFromParent();
        }
        ++merged;
    }
    return merged;
}

// Turns the exp shim calls LoopVectorize left scalar back into `llvm.exp`.
void restoreScalarExp(llvm::Function& f) {
    llvm::Function* shim = f.getParent()->getFunction(kExpShim);
    if (!shim) return;
    llvm::SmallVector<llvm::CallInst*, 16> calls;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                if (c->getCalledFunction() == shim) calls.push_back(c);
    llvm::Function* pick = f.getParent()->getFunction(kExpPickShim);
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                if (pick && c->getCalledFunction() == pick) calls.push_back(c);
    for (llvm::CallInst* c : calls) {
        llvm::IRBuilder<> b(c);
        llvm::Value* arg = c->getCalledFunction() == shim ? c->getArgOperand(0)
            : b.CreateSelect(c->getArgOperand(0), c->getArgOperand(1), c->getArgOperand(2));
        llvm::Value* e = b.CreateUnaryIntrinsic(llvm::Intrinsic::exp, arg);
        if (auto* ei = llvm::dyn_cast<llvm::Instruction>(e)) ei->setFastMathFlags(c->getFastMathFlags());
        c->replaceAllUsesWith(e);
        c->eraseFromParent();
    }
}

// A wave kernel's float16 reads (`load half` then widen to float32) go through a scalar shim over
// the 16 raw bits, whose width-W variants convert 16 lanes a step. Only reads directly in a work-item
// loop are routed; a read in the kernel's own inner loop widens as before. restoreScalarHalf undoes what stayed scalar.
const char* const kHalfShim = "__cajeta_xpu_cpu_h2f";
unsigned routeWaveHalfLoads(llvm::Function& f, llvm::Module& m, unsigned W,
                            llvm::ArrayRef<llvm::UncondBrInst*> wiLatches) {
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
    llvm::Type* i16 = llvm::Type::getInt16Ty(ctx);
    llvm::Type* half = llvm::Type::getHalfTy(ctx);
    llvm::SmallVector<llvm::FPExtInst*, 32> exts;
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    for (auto& bb : f) {
        llvm::Loop* inner = li.getLoopFor(&bb);
        llvm::BasicBlock* latch = inner ? inner->getLoopLatch() : nullptr;
        if (!latch || llvm::none_of(wiLatches, [&](llvm::UncondBrInst* br) { return br->getParent() == latch; }))
            continue;
        for (auto& in : bb)
            if (auto* fe = llvm::dyn_cast<llvm::FPExtInst>(&in))
                if (fe->getType() == f32 && fe->getOperand(0)->getType() == half)
                    if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(fe->getOperand(0)))
                        if (ld->hasOneUse() && ld->isSimple()) exts.push_back(fe);
    }
    if (exts.empty()) return 0;
    llvm::Function* shim = m.getFunction(kHalfShim);
    if (!shim) {
        shim = llvm::Function::Create(llvm::FunctionType::get(f32, {i16}, false),
                                      llvm::GlobalValue::InternalLinkage, kHalfShim, &m);
        shim->addFnAttr(llvm::Attribute::NoInline);
        shim->setDoesNotThrow();
        shim->setWillReturn();
        shim->setMemoryEffects(llvm::MemoryEffects::none());
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", shim));
        b.CreateRet(b.CreateFPExt(b.CreateBitCast(shim->getArg(0), half), f32));
    }
    std::string variants;
    for (unsigned w : {W}) {
        const std::string sw = std::to_string(w);
        if (m.getFunction(std::string(kHalfShim) + "_v" + sw)) continue;
        auto* vIn = llvm::FixedVectorType::get(i16, w);
        auto* vOut = llvm::FixedVectorType::get(f32, w);
        auto* maskTy = llvm::FixedVectorType::get(llvm::Type::getInt1Ty(ctx), w);
        auto body = [&](llvm::Function* fn) {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", fn));
            const unsigned step = w >= 16 ? 16 : w;
            llvm::Value* out = nullptr;
            for (unsigned at = 0; at < w; at += step) {
                llvm::SmallVector<int, 16> pick;
                for (unsigned i = 0; i < step; ++i) pick.push_back((int) (at + i));
                llvm::Value* wide = b.CreateFPExt(
                    b.CreateBitCast(b.CreateShuffleVector(fn->getArg(0), pick), llvm::FixedVectorType::get(half, step)),
                    llvm::FixedVectorType::get(f32, step));
                if (!out) { out = wide; continue; }
                const unsigned have = llvm::cast<llvm::FixedVectorType>(out->getType())->getNumElements();
                llvm::SmallVector<int, 64> pad, cat;
                for (unsigned i = 0; i < have; ++i) pad.push_back(i < step ? (int) i : -1);
                for (unsigned i = 0; i < have + step; ++i) cat.push_back((int) i);
                out = b.CreateShuffleVector(out, have == step ? wide : b.CreateShuffleVector(wide, pad), cat);
            }
            b.CreateRet(out);
        };
        llvm::Function* unmasked = makeVariantShell(m, std::string(kHalfShim) + "_v" + sw,
                                                    llvm::FunctionType::get(vOut, {vIn}, false));
        llvm::Function* masked = makeVariantShell(m, std::string(kHalfShim) + "_Mv" + sw,
                                                  llvm::FunctionType::get(vOut, {vIn, maskTy}, false));
        body(unmasked);
        body(masked);
        if (!variants.empty()) variants += ",";
        variants += "_ZGV_LLVM_N" + sw + "v_" + kHalfShim + "(" + unmasked->getName().str() + "),"
                  + "_ZGV_LLVM_M" + sw + "v_" + kHalfShim + "(" + masked->getName().str() + ")";
    }
    if (!variants.empty()) shim->addFnAttr("vector-function-abi-variant", variants);
    for (llvm::FPExtInst* fe : exts) {
        auto* ld = llvm::cast<llvm::LoadInst>(fe->getOperand(0));
        auto* raw = new llvm::LoadInst(i16, ld->getPointerOperand(), "", false, ld->getAlign(), ld->getIterator());
        raw->copyMetadata(*ld, {llvm::LLVMContext::MD_access_group, llvm::LLVMContext::MD_tbaa});
        llvm::CallInst* c = llvm::CallInst::Create(shim, {raw}, "", fe->getIterator());
        c->takeName(fe);
        fe->replaceAllUsesWith(c);
        fe->eraseFromParent();
        ld->eraseFromParent();
    }
    return (unsigned) exts.size();
}

// Turns the float16 shim calls LoopVectorize left scalar back into a bitcast and a widen.
void restoreScalarHalf(llvm::Function& f) {
    llvm::Function* shim = f.getParent()->getFunction(kHalfShim);
    if (!shim) return;
    llvm::SmallVector<llvm::CallInst*, 16> calls;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                if (c->getCalledFunction() == shim) calls.push_back(c);
    for (llvm::CallInst* c : calls) {
        llvm::IRBuilder<> b(c);
        c->replaceAllUsesWith(b.CreateFPExt(
            b.CreateBitCast(c->getArgOperand(0), llvm::Type::getHalfTy(f.getContext())), c->getType()));
        c->eraseFromParent();
    }
}

// Splits a float16 element index into its 32-bit root and constant offset, through one sign or
// zero extension. A root read from a stack slot is returned as that load.
static bool halfIndexParts(llvm::Value* idx, llvm::Value** root, int64_t* off, bool* isSigned) {
    auto* cast = llvm::dyn_cast<llvm::CastInst>(idx);
    if (!cast || (!llvm::isa<llvm::SExtInst>(cast) && !llvm::isa<llvm::ZExtInst>(cast))) return false;
    *isSigned = llvm::isa<llvm::SExtInst>(cast);
    llvm::Value* v = cast->getOperand(0);
    *off = 0;
    if (auto* add = llvm::dyn_cast<llvm::BinaryOperator>(v))
        if (add->getOpcode() == llvm::Instruction::Add)
            if (auto* c = llvm::dyn_cast<llvm::ConstantInt>(add->getOperand(1))) {
                *off = c->getSExtValue();
                v = add->getOperand(0);
            }
    *root = v;
    return true;
}

// Whether two index roots are one value: the same SSA value, or two reads of one stack slot.
static bool sameIndexRoot(llvm::Value* a, llvm::Value* b) {
    if (a == b) return true;
    auto* la = llvm::dyn_cast<llvm::LoadInst>(a);
    auto* lb = llvm::dyn_cast<llvm::LoadInst>(b);
    return la && lb && la->getPointerOperand() == lb->getPointerOperand()
        && llvm::isa<llvm::AllocaInst>(la->getPointerOperand());
}

// Whether the index slot keeps its value from the read `root` up to `last`, both in one block.
static bool slotHeld(llvm::LoadInst* root, llvm::Instruction* last) {
    if (root->getParent() != last->getParent()) return false;
    for (llvm::Instruction* in = root; in != last; in = in->getNextNode()) {
        if (!in) return false;
        if (auto* st = llvm::dyn_cast<llvm::StoreInst>(in))
            if (llvm::getUnderlyingObject(st->getPointerOperand()) == root->getPointerOperand()) return false;
        if (auto* c = llvm::dyn_cast<llvm::CallBase>(in)) {
            if (auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(c))
                if (ii->isLifetimeStartOrEnd()) continue;
            if (!c->onlyReadsMemory()) return false;
        }
    }
    return true;
}

// Whether the instructions from `first` up to `last` (one block) leave the buffer untouched:
// stores go to stack memory other than `slot`, calls touch no memory.
static bool quietBetween(llvm::Instruction* first, llvm::Instruction* last, llvm::Value* slot) {
    for (llvm::Instruction* in = first; in != last; in = in->getNextNode()) {
        if (auto* st = llvm::dyn_cast<llvm::StoreInst>(in)) {
            llvm::Value* obj = llvm::getUnderlyingObject(st->getPointerOperand());
            if (!llvm::isa<llvm::AllocaInst>(obj) || obj == slot) return false;
            continue;
        }
        if (auto* c = llvm::dyn_cast<llvm::CallBase>(in)) {
            if (auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(c))
                if (ii->isLifetimeStartOrEnd()) continue;
            if (!c->doesNotAccessMemory() || !c->doesNotThrow()) return false;
            continue;
        }
        if (in->mayWriteToMemory() || in->isTerminator()) return false;
    }
    return true;
}

const char* const kHalfQuadShim = "__cajeta_xpu_cpu_ld4h";

// The four-element read's scalar shim and its width-W variants. A variant takes the lanes' elements
// in one wide read when the lanes are 4 or 8 elements apart in order; otherwise lane by lane.
static llvm::Function* halfQuadShim(llvm::Module& m, unsigned W) {
    if (llvm::Function* have = m.getFunction(kHalfQuadShim)) return have;
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i16 = llvm::Type::getInt16Ty(ctx);
    llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
    llvm::Type* ptr = llvm::PointerType::getUnqual(ctx);
    auto* shim = llvm::Function::Create(llvm::FunctionType::get(i64, {i64, i64, i64, i64, i64}, false),
                                        llvm::GlobalValue::InternalLinkage, kHalfQuadShim, &m);
    shim->addFnAttr(llvm::Attribute::NoInline);
    shim->setDoesNotThrow();
    shim->setWillReturn();
    shim->setMemoryEffects(llvm::MemoryEffects::readOnly());
    shim->addFnAttr("cajeta.xpu.lane-read");
    {
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", shim));
        llvm::Value* base = b.CreateIntToPtr(shim->getArg(0), ptr);
        llvm::Value* out = nullptr;
        for (unsigned j = 0; j < 4; ++j) {
            llvm::Value* e = b.CreateAlignedLoad(i16, b.CreateGEP(i16, base, shim->getArg(1 + j)), llvm::Align(2));
            llvm::Value* w = b.CreateShl(b.CreateZExt(e, i64), 16 * j);
            out = out ? b.CreateOr(out, w) : w;
        }
        b.CreateRet(out);
    }
    const std::string sw = std::to_string(W);
    auto* vIdx = llvm::FixedVectorType::get(i64, W);
    auto* maskTy = llvm::FixedVectorType::get(llvm::Type::getInt1Ty(ctx), W);
    llvm::Type* iW = llvm::IntegerType::get(ctx, W);
    auto* quadTy = llvm::ArrayType::get(vIdx, 4);
    auto* slow = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), {i64, ptr, ptr, iW}, false),
                                        llvm::GlobalValue::InternalLinkage,
                                        std::string(kHalfQuadShim) + "_each" + sw, &m);
    slow->addFnAttr(llvm::Attribute::NoInline);
    slow->setDoesNotThrow();
    slow->setWillReturn();
    {
        auto* entry = llvm::BasicBlock::Create(ctx, "entry", slow);
        auto* head = llvm::BasicBlock::Create(ctx, "head", slow);
        auto* read = llvm::BasicBlock::Create(ctx, "read", slow);
        auto* next = llvm::BasicBlock::Create(ctx, "next", slow);
        auto* done = llvm::BasicBlock::Create(ctx, "done", slow);
        llvm::IRBuilder<> b(entry);
        llvm::Value* base = b.CreateIntToPtr(slow->getArg(0), ptr);
        b.CreateBr(head);
        b.SetInsertPoint(head);
        llvm::PHINode* lane = b.CreatePHI(i64, 2);
        lane->addIncoming(llvm::ConstantInt::get(i64, 0), entry);
        llvm::Value* bit = b.CreateTrunc(b.CreateLShr(slow->getArg(3), b.CreateZExtOrTrunc(lane, iW)),
                                         llvm::Type::getInt1Ty(ctx));
        b.CreateCondBr(bit, read, next);
        b.SetInsertPoint(read);
        llvm::Value* out = nullptr;
        for (unsigned j = 0; j < 4; ++j) {
            llvm::Value* at = b.CreateLoad(i64, b.CreateGEP(i64, slow->getArg(1),
                b.CreateAdd(lane, llvm::ConstantInt::get(i64, (uint64_t) j * W))));
            llvm::Value* e = b.CreateAlignedLoad(i16, b.CreateGEP(i16, base, at), llvm::Align(2));
            llvm::Value* w = b.CreateShl(b.CreateZExt(e, i64), 16 * j);
            out = out ? b.CreateOr(out, w) : w;
        }
        b.CreateStore(out, b.CreateGEP(i64, slow->getArg(2), lane));
        b.CreateBr(next);
        b.SetInsertPoint(next);
        llvm::Value* up = b.CreateAdd(lane, llvm::ConstantInt::get(i64, 1));
        lane->addIncoming(up, next);
        b.CreateCondBr(b.CreateICmpULT(up, llvm::ConstantInt::get(i64, W)), head, done);
        b.SetInsertPoint(done);
        b.CreateRetVoid();
    }
    auto body = [&](llvm::Function* fn, bool masked) {
        if (!fn->empty()) return;
        fn->setMemoryEffects(llvm::MemoryEffects::unknown());
        auto* entry = llvm::BasicBlock::Create(ctx, "entry", fn);
        auto* near = llvm::BasicBlock::Create(ctx, "near", fn);
        auto* far = llvm::BasicBlock::Create(ctx, "far", fn);
        auto* farRead = llvm::BasicBlock::Create(ctx, "far.read", fn);
        auto* each = llvm::BasicBlock::Create(ctx, "each", fn);
        auto* join = llvm::BasicBlock::Create(ctx, "join", fn);
        llvm::IRBuilder<> b(entry);
        llvm::Value* mask = masked ? static_cast<llvm::Value*>(fn->getArg(5))
                                   : llvm::Constant::getAllOnesValue(maskTy);
        llvm::AllocaInst* idxAt = b.CreateAlloca(quadTy);
        llvm::AllocaInst* outAt = b.CreateAlloca(vIdx);
        llvm::Value* idx[4];
        for (unsigned j = 0; j < 4; ++j) idx[j] = b.CreateFreeze(fn->getArg(1 + j));
        llvm::Value* first = b.CreateExtractElement(idx[0], (uint64_t) 0);
        llvm::Value* stride = b.CreateSub(b.CreateExtractElement(idx[0], (uint64_t) 1), first);
        llvm::SmallVector<llvm::Constant*, 64> lanes;
        for (unsigned l = 0; l < W; ++l) lanes.push_back(llvm::ConstantInt::get(i64, l));
        llvm::Value* reach = b.CreateMul(b.CreateVectorSplat(W, stride), llvm::ConstantVector::get(lanes));
        llvm::Value* run = nullptr;
        for (unsigned j = 0; j < 4; ++j) {
            llvm::Value* want = b.CreateAdd(b.CreateVectorSplat(W, b.CreateAdd(first, llvm::ConstantInt::get(i64, j))), reach);
            llvm::Value* eq = b.CreateICmpEQ(idx[j], want);
            run = run ? b.CreateAnd(run, eq) : eq;
        }
        llvm::Value* ok = b.CreateAndReduce(b.CreateOr(b.CreateNot(mask), run));
        llvm::Value* at = b.CreateGEP(i16, b.CreateIntToPtr(fn->getArg(0), ptr), first);
        b.CreateCondBr(b.CreateAnd(ok, b.CreateICmpEQ(stride, llvm::ConstantInt::get(i64, 4))), near, far);
        b.SetInsertPoint(near);
        llvm::Value* w = masked
            ? static_cast<llvm::Value*>(b.CreateMaskedLoad(vIdx, at, llvm::Align(2), mask,
                                                           llvm::Constant::getNullValue(vIdx)))
            : static_cast<llvm::Value*>(b.CreateAlignedLoad(vIdx, at, llvm::Align(2)));
        b.CreateBr(join);
        b.SetInsertPoint(far);
        b.CreateCondBr(b.CreateAnd(ok, b.CreateICmpEQ(stride, llvm::ConstantInt::get(i64, 8))), farRead, each);
        b.SetInsertPoint(farRead);
        llvm::SmallVector<int, 128> spread, evens;
        for (unsigned l = 0; l < W; ++l) { spread.push_back((int) l); spread.push_back((int) W); evens.push_back((int) (2 * l)); }
        auto* vTwice = llvm::FixedVectorType::get(i64, 2 * W);
        llvm::Value* twice = b.CreateMaskedLoad(vTwice, at, llvm::Align(2),
            b.CreateShuffleVector(mask, llvm::Constant::getNullValue(maskTy), spread), llvm::Constant::getNullValue(vTwice));
        llvm::Value* f = b.CreateShuffleVector(twice, evens);
        b.CreateBr(join);
        b.SetInsertPoint(each);
        for (unsigned j = 0; j < 4; ++j)
            b.CreateStore(idx[j], b.CreateConstGEP2_32(quadTy, idxAt, 0, j));
        b.CreateStore(llvm::Constant::getNullValue(vIdx), outAt);
        b.CreateCall(slow, {fn->getArg(0), idxAt, outAt, b.CreateBitCast(mask, iW)});
        llvm::Value* e = b.CreateLoad(vIdx, outAt);
        b.CreateBr(join);
        b.SetInsertPoint(join);
        llvm::PHINode* phi = b.CreatePHI(vIdx, 3);
        phi->addIncoming(w, near);
        phi->addIncoming(f, farRead);
        phi->addIncoming(e, each);
        b.CreateRet(phi);
    };
    llvm::Function* unmasked = makeVariantShell(m, std::string(kHalfQuadShim) + "_v" + sw,
        llvm::FunctionType::get(vIdx, {i64, vIdx, vIdx, vIdx, vIdx}, false));
    llvm::Function* masked = makeVariantShell(m, std::string(kHalfQuadShim) + "_Mv" + sw,
        llvm::FunctionType::get(vIdx, {i64, vIdx, vIdx, vIdx, vIdx, maskTy}, false));
    body(unmasked, false);
    body(masked, true);
    shim->addFnAttr("vector-function-abi-variant",
                    "_ZGV_LLVM_N" + sw + "uvvvv_" + kHalfQuadShim + "(" + unmasked->getName().str() + "),"
                    + "_ZGV_LLVM_M" + sw + "uvvvv_" + kHalfQuadShim + "(" + masked->getName().str() + ")");
    return shim;
}

// A wave kernel's lane that reads four float16 elements in a row (`x[i]` .. `x[i + 3]`) reads them
// through one shim call, so the lanes' elements can be taken in one wide read. Returns the groups.
unsigned groupWaveHalfQuads(llvm::Function& f, llvm::Module& m, unsigned W) {
    llvm::Function* h2f = m.getFunction(kHalfShim);
    if (!h2f) return 0;
    llvm::Type* i64 = llvm::Type::getInt64Ty(m.getContext());
    llvm::Type* i16 = llvm::Type::getInt16Ty(m.getContext());
    struct Read { llvm::LoadInst* load; llvm::Value* base; llvm::Value* root; int64_t off; bool isSigned; };
    unsigned groups = 0;
    for (auto& bb : f) {
        std::vector<Read> reads;
        for (auto& in : bb) {
            auto* ld = llvm::dyn_cast<llvm::LoadInst>(&in);
            if (!ld || ld->getType() != i16 || !ld->isSimple() || !ld->hasOneUse()) continue;
            auto* use = llvm::dyn_cast<llvm::CallInst>(ld->user_back());
            if (!use || use->getCalledFunction() != h2f) continue;
            auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(ld->getPointerOperand());
            if (!gep || gep->getNumIndices() != 1 || !llvm::isa<llvm::Argument>(gep->getPointerOperand())) continue;
            if (m.getDataLayout().getTypeAllocSize(gep->getSourceElementType()) != 2) continue;
            Read r{ld, gep->getPointerOperand(), nullptr, 0, false};
            if (!halfIndexParts(gep->getOperand(1), &r.root, &r.off, &r.isSigned)) continue;
            reads.push_back(r);
        }
        for (size_t at = 0; at + 4 <= reads.size();) {
            const Read& r0 = reads[at];
            bool fits = true;
            for (unsigned j = 1; j < 4 && fits; ++j) {
                const Read& r = reads[at + j];
                fits = r.base == r0.base && r.off == r0.off + (int64_t) j && sameIndexRoot(r.root, r0.root);
            }
            llvm::Value* slot = nullptr;
            if (auto* rl = llvm::dyn_cast<llvm::LoadInst>(r0.root)) {
                slot = rl->getPointerOperand();
                bool reread = false;
                for (unsigned j = 1; j < 4 && fits; ++j) reread = reread || reads[at + j].root != r0.root;
                if (fits && reread) fits = slotHeld(rl, reads[at + 3].load);
            }
            if (fits) fits = quietBetween(r0.load, reads[at + 3].load, slot);
            if (!fits) { ++at; continue; }
            llvm::IRBuilder<> b(r0.load);
            llvm::Value* args[5];
            llvm::Instruction* entryAt = &*f.getEntryBlock().getFirstInsertionPt();
            args[0] = new llvm::PtrToIntInst(r0.base, i64, "", entryAt->getIterator());
            for (unsigned j = 0; j < 4; ++j) {
                const Read& r = reads[at + j];
                llvm::Value* v = r.off ? b.CreateAdd(r0.root, llvm::ConstantInt::get(r0.root->getType(), r.off))
                                       : r0.root;
                args[1 + j] = r.isSigned ? b.CreateSExt(v, i64) : b.CreateZExt(v, i64);
            }
            llvm::Value* quad = b.CreateCall(halfQuadShim(m, W), args);
            for (unsigned j = 0; j < 4; ++j) {
                llvm::LoadInst* ld = reads[at + j].load;
                ld->replaceAllUsesWith(b.CreateTrunc(b.CreateLShr(quad, 16 * j), i16));
            }
            for (unsigned j = 0; j < 4; ++j) reads[at + j].load->eraseFromParent();
            ++groups;
            at += 4;
        }
    }
    return groups;
}

// Puts the four-element reads LoopVectorize left scalar back as four reads.
void restoreScalarHalfQuads(llvm::Function& f) {
    llvm::Function* shim = f.getParent()->getFunction(kHalfQuadShim);
    if (!shim) return;
    llvm::SmallVector<llvm::CallInst*, 16> calls;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                if (c->getCalledFunction() == shim) calls.push_back(c);
    for (llvm::CallInst* c : calls) {
        llvm::InlineFunctionInfo ifi;
        llvm::InlineFunction(*c, ifi);
    }
}

// `width()` takes no argument, so it cannot carry a VFABI variant. The width IS
// W in a vectorized wave kernel, so each call becomes that constant.
unsigned rewriteWaveWidth(llvm::Function& f, unsigned W) {
    llvm::SmallVector<llvm::CallInst*, 4> calls;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                if (auto* cf = c->getCalledFunction())
                    if (cf->getName() == "__cajeta_xpu_wave_width")
                        calls.push_back(c);
    llvm::Value* wConst =
        llvm::ConstantInt::get(llvm::Type::getInt32Ty(f.getContext()), W);
    for (auto* c : calls) {
        c->replaceAllUsesWith(wConst);
        c->eraseFromParent();
    }
    return calls.size();
}

// Force a work-item loop's back-edge to width W via self-referential !llvm.loop.
void forceLoopVectorWidth(llvm::UncondBrInst* latch, unsigned W) {
    llvm::LLVMContext& ctx = latch->getContext();
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    auto md = [&](const char* key, llvm::Constant* val) {
        return llvm::MDNode::get(ctx, {llvm::MDString::get(ctx, key),
                                       llvm::ConstantAsMetadata::get(val)});
    };
    llvm::SmallVector<llvm::Metadata*, 4> ops;
    ops.push_back(nullptr);  // self-reference, patched below
    ops.push_back(md("llvm.loop.vectorize.width", llvm::ConstantInt::get(i32, W)));
    ops.push_back(md("llvm.loop.vectorize.enable", llvm::ConstantInt::getTrue(ctx)));
    // One vector iteration is one wave. Left to its cost model LoopVectorize
    // interleaved some regions four times, so their vector loop needed a
    // 4W-wide block and every smaller block ran the scalar copy instead
    // (measured 2026-10-05 on an 8-wide block: the loop vectorized at width
    // 8, interleaved count 4, min iterations 32).
    ops.push_back(md("llvm.loop.interleave.count", llvm::ConstantInt::get(i32, 1)));
    // Names this loop as a WORK-ITEM loop. LoopVectorize keeps a hint it does
    // not own on both the vector loop and the scalar remainder, so after the
    // pass the left-scalar gate can find the work-item loop a wave call sits
    // in and ask whether THAT loop was widened -- an inner per-lane loop the
    // vectorizer happened to take instead also reads as `isvectorized`, and
    // would otherwise pass a shuffle that still runs as the identity.
    ops.push_back(llvm::MDNode::get(ctx, {llvm::MDString::get(ctx, "cajeta.xpu.wi")}));
    llvm::MDNode* loopId = llvm::MDNode::getDistinct(ctx, ops);
    loopId->replaceOperandWith(0, loopId);
    latch->setMetadata("llvm.loop", loopId);
}

// Tags a work-item loop's back-edge `cajeta.xpu.wi` without forcing a width; `disable` also turns LoopVectorize off for it.
void tagWorkItemLoop(llvm::UncondBrInst* latch, bool disable) {
    llvm::LLVMContext& ctx = latch->getContext();
    auto hint = [&](llvm::StringRef key) { return llvm::MDNode::get(ctx, {llvm::MDString::get(ctx, key)}); };
    llvm::SmallVector<llvm::Metadata*, 6> ops;
    ops.push_back(nullptr);  // self-reference, patched below
    bool tagged = false;
    if (llvm::MDNode* old = latch->getMetadata("llvm.loop"))
        for (unsigned i = 1; i < old->getNumOperands(); ++i) {
            ops.push_back(old->getOperand(i));
            if (auto* md = llvm::dyn_cast<llvm::MDNode>(old->getOperand(i)))
                if (md->getNumOperands() > 0)
                    if (auto* s = llvm::dyn_cast<llvm::MDString>(md->getOperand(0)))
                        tagged |= s->getString() == "cajeta.xpu.wi";
        }
    if (tagged && !disable) return;
    if (!tagged) ops.push_back(hint("cajeta.xpu.wi"));
    if (disable)
        ops.push_back(llvm::MDNode::get(ctx, {llvm::MDString::get(ctx, "llvm.loop.vectorize.enable"),
                                              llvm::ConstantAsMetadata::get(llvm::ConstantInt::getFalse(ctx))}));
    llvm::MDNode* loopId = llvm::MDNode::getDistinct(ctx, ops);
    loopId->replaceOperandWith(0, loopId);
    latch->setMetadata("llvm.loop", loopId);
}

// May a plain kernel's work-items run in any order on the cpu? Yes when it is also built for a GPU,
// where they already do; a cpu-only kernel keeps work-item order.
static bool workItemsAreUnordered(const Method& method) {
    auto attr = XpuKernelAttr::from(method);
    if (!attr) return false;
    if (attr->targets().empty()) return true;
    return attr->isTarget("vulkan") || attr->isTarget("amdgpu") || attr->isTarget("nvptx");
}

// The work-item loops of `f` that hold fixed-vector code and no lane-crossing runtime call: each lane
// already runs SIMD, so they are not widened. Marks `f` cajeta.xpu.keep-vectors when no widened loop holds vectors.
static llvm::SmallPtrSet<llvm::UncondBrInst*, 8> laneSerialLoops(
        llvm::Function& f, llvm::ArrayRef<llvm::UncondBrInst*> latches) {
    llvm::SmallPtrSet<llvm::UncondBrInst*, 8> out;
    if (f.hasFnAttribute("cajeta.xpu.coop-wavew") || std::getenv("CAJETA_XPU_CPU_WIDEN_VECTOR_BODY")) return out;
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    bool widenedHoldsVectors = false;
    for (llvm::UncondBrInst* latch : latches) {
        llvm::Loop* loop = li.getLoopFor(latch->getParent());
        if (!loop) continue;
        bool vectorCode = false, crossesLanes = false;
        for (llvm::BasicBlock* bb : loop->blocks())
            for (llvm::Instruction& in : *bb) {
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&in))
                    if (llvm::Function* cf = call->getCalledFunction())
                        if (cf->getName().starts_with("__cajeta_xpu_")) crossesLanes = true;
                if (llvm::isa<llvm::FixedVectorType>(in.getType())) vectorCode = true;
            }
        if (vectorCode && !crossesLanes) out.insert(latch);
        else if (vectorCode) widenedHoldsVectors = true;
    }
    if (!out.empty() && !widenedHoldsVectors) f.addFnAttr("cajeta.xpu.keep-vectors");
    return out;
}

// A work-item loop is PARALLEL by the kernel model: its iterations are the
// block's work-items, and within one barrier region they are independent (a
// cross-work-item race there is undefined on every backend). LoopVectorize
// does not know that: it runs LoopAccessInfo, which must prove or runtime-
// check every buffer store against every buffer load, and a distributed tile
// stores through addresses like `g + 2*i` with g = lane/16, which is not
// affine in the work-item induction variable -- "cannot identify array
// bounds" -- so the loop stays scalar and the wave op inside runs as the
// width-1 identity stub (measured 2026-09-23 on every distributed probe and
// on q6kWmmaDeqMw4Kernel). Tagging every memory access in the loop with one
// access group and listing that group in llvm.loop.parallel_accesses is the
// `omp simd` contract: independence across THIS loop's iterations only. An
// access inside a nested loop is tagged too -- it is still independent across
// work-items -- but the nested loop's own ID does not list the group, so its
// loop-carried dependences (a k reduction, a scan) are untouched.
static bool loopHasHint(llvm::Loop* L, llvm::StringRef hint);
// An ACQUIRE fence inside a work-item loop's body (Barrier.deviceMemory(Acquire),
// the last-block pattern: the block that finishes last reads what the others
// stored) goes to the loop's preheader. LoopVectorize refuses a fence
// ("instruction cannot be vectorized"), so the wave reduce after it was left
// scalar: routerTopKWaveKernel and rmsnormRouterTopKKernel on cpu
// (xpu-kernel-adaptor 4.2.1, 2026-10-09). One acquire before the loop orders
// every lane's later loads at least as strongly as one per lane inside it; a
// release fence is not symmetric (it must follow the lane's stores) and stays.
static void hoistAcquireFencesOutOfWorkItemLoops(llvm::Function& f) {
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    for (llvm::Loop* top : li)
        for (llvm::Loop* L : llvm::depth_first(top)) {
            if (!loopHasHint(L, "cajeta.xpu.wi")) continue;
            // The x loop sits inside the y and z loops and its only outside
            // predecessor is the y header, which also branches to the y latch:
            // no proper preheader. An acquire fence at the end of that
            // predecessor runs once more per y trip and orders no less.
            llvm::BasicBlock* ph = L->getLoopPreheader();
            if (!ph) ph = L->getLoopPredecessor();
            if (!ph) continue;
            llvm::SmallVector<llvm::FenceInst*, 4> fences;
            for (llvm::BasicBlock* bb : L->blocks())
                for (llvm::Instruction& in : *bb)
                    if (auto* fe = llvm::dyn_cast<llvm::FenceInst>(&in))
                        if (fe->getOrdering() == llvm::AtomicOrdering::Acquire)
                            fences.push_back(fe);
            for (llvm::FenceInst* fe : fences) fe->moveBefore(ph->getTerminator()->getIterator());
        }
}
// Does `L` store through an address that is the same for every iteration (not a local's slot)?
static bool storesToOneLocation(llvm::Loop* L) {
    std::function<bool(llvm::Value*, int)> fixed = [&](llvm::Value* v, int depth) -> bool {
        auto* in = llvm::dyn_cast<llvm::Instruction>(v);
        if (!in || !L->contains(in)) return true;
        if (depth > 6 || !(llvm::isa<llvm::GetElementPtrInst>(in) || llvm::isa<llvm::CastInst>(in))) return false;
        for (llvm::Value* op : in->operands())
            if (!fixed(op, depth + 1)) return false;
        return true;
    };
    for (llvm::BasicBlock* bb : L->blocks())
        for (llvm::Instruction& in : *bb)
            if (auto* st = llvm::dyn_cast<llvm::StoreInst>(&in))
                if (!llvm::isa<llvm::AllocaInst>(llvm::getUnderlyingObject(st->getPointerOperand()))
                    && fixed(st->getPointerOperand(), 0)) return true;
    return false;
}

// Marks each work-item loop's memory accesses independent across work-items. `plain` (a kernel with
// no wave op) leaves a loop that stores to one fixed location in work-item order.
static void markWorkItemLoopsParallel(llvm::Function& f, bool plain = false) {
    llvm::LLVMContext& ctx = f.getContext();
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    llvm::SmallVector<llvm::Loop*, 8> loops;
    for (llvm::Loop* top : li)
        for (llvm::Loop* L : llvm::depth_first(top))
            if (loopHasHint(L, "cajeta.xpu.wi") && !(plain && storesToOneLocation(L))) loops.push_back(L);
    for (llvm::Loop* L : loops) {
        llvm::MDNode* group = llvm::MDNode::getDistinct(ctx, {});
        for (llvm::BasicBlock* bb : L->blocks())
            for (llvm::Instruction& in : *bb) {
                if (!in.mayReadOrWriteMemory()) continue;
                if (auto* c = llvm::dyn_cast<llvm::CallBase>(&in))
                    if (!c->getCalledFunction() || !(c->getCalledFunction()->isIntrinsic()
                            || c->getCalledFunction()->hasFnAttribute("cajeta.xpu.lane-read")))
                        continue;               // an opaque call keeps its own effects
                in.setMetadata(llvm::LLVMContext::MD_access_group, group);
            }
        llvm::MDNode* id = L->getLoopID();
        llvm::SmallVector<llvm::Metadata*, 6> ops;
        ops.push_back(nullptr);
        if (id)
            for (unsigned i = 1; i < id->getNumOperands(); ++i)
                ops.push_back(id->getOperand(i));
        ops.push_back(llvm::MDNode::get(
            ctx, {llvm::MDString::get(ctx, "llvm.loop.parallel_accesses"), group}));
        llvm::MDNode* newId = llvm::MDNode::getDistinct(ctx, ops);
        newId->replaceOperandWith(0, newId);
        L->setLoopID(newId);
    }
}

// The wave stubs that carry a VFABI variant; width() and lane_id are elsewhere.
static const char* const kWaveOps[] = {
    "__cajeta_xpu_wave_reduce_sum_u32",
    "__cajeta_xpu_wave_reduce_max_u32",
    "__cajeta_xpu_wave_reduce_sum_f32",
    "__cajeta_xpu_wave_reduce_max_f32",
    "__cajeta_xpu_wave_reduce_min_f32",
    "__cajeta_xpu_wave_reduce_sum_f32_seg",
    "__cajeta_xpu_wave_reduce_max_f32_seg",
    "__cajeta_xpu_wave_reduce_min_u32",
    "__cajeta_xpu_wave_reduce_smax_u32",
    "__cajeta_xpu_wave_reduce_smin_u32",
    "__cajeta_xpu_wave_reduce_and_u32",
    "__cajeta_xpu_wave_reduce_or_u32",
    "__cajeta_xpu_wave_reduce_xor_u32",
    "__cajeta_xpu_wave_prefix_sum_u32",
    "__cajeta_xpu_wave_prefix_product_u32",
    "__cajeta_xpu_wave_reduce_sum_i64",
    "__cajeta_xpu_wave_reduce_smax_i64",
    "__cajeta_xpu_wave_reduce_smin_i64",
    "__cajeta_xpu_wave_prefix_sum_i64",
    "__cajeta_xpu_wave_prefix_smax_i32",
    "__cajeta_xpu_wave_prefix_smin_i32",
    "__cajeta_xpu_wave_prefix_smax_i64",
    "__cajeta_xpu_wave_prefix_smin_i64",
    "__cajeta_xpu_wave_ballot_sync",
    "__cajeta_xpu_wave_shuffle_sync_u32",
};

// Marks every wave-op call and stub convergent, so no pass sinks one into a branch
// its result is used in, where LoopVectorize would mask it to that branch's lanes.
static void markWaveCallsConvergent(llvm::Function& f) {
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                if (auto* cf = c->getCalledFunction())
                    for (const char* op : kWaveOps)
                        if (cf->getName() == op) {
                            c->setConvergent();
                            cf->setConvergent();
                        }
}

// The runtime's scalar wave stubs are width-1 identities (`return value;`,
// `return predicate ? 1 : 0;`). A module that carries their DEFINITIONS, as
// every in-process JIT module does (the runtime links into the one module
// there, where an exe build keeps it in the stdlib module and sees only
// declarations), also carries what clang inferred from those bodies: a
// `range(i64 0, 2)` return on the ballot, `returned` on every pass-through
// value. Known-bits reads the range off the callee, so Quad.all's
// `(ballot >> base) & 15 == 15` folded to false BEFORE LoopVectorize swapped
// in the width-W variant, which left the ballot dead and the kernel without
// a wave op (XpuCpuWaveSimdTests.quadAllVotesOverTheRealBallot). The stubs
// stay defined (the symbol must still link in every flow), but say nothing
// about their result and are never inlined into the kernel.
static void neutralizeWaveStubs(llvm::Module& m) {
    for (llvm::Function& f : m) {
        llvm::StringRef n = f.getName();
        if (!(n.starts_with("__cajeta_xpu_wave_") || n.starts_with("__cajeta_xpu_quad_")
              || n.starts_with("__cajeta_xpu_group_")))
            continue;
        // The width-W variants built here are internal and always-inline: not stubs.
        if (f.hasLocalLinkage() || f.hasFnAttribute(llvm::Attribute::AlwaysInline)) continue;
        f.removeRetAttr(llvm::Attribute::Range);
        for (llvm::Argument& a : f.args()) f.removeParamAttr(a.getArgNo(), llvm::Attribute::Returned);
        if (!f.isDeclaration()) f.addFnAttr(llvm::Attribute::NoInline);
    }
}

// ── Mask-as-data rewrite (divergent wave calls) ────────────────────────────
// A guarded wave reduce that LoopVectorize SCALARIZES is a width-1 identity, silently
// wrong, so the guard becomes a DATA argument on an unconditional call in the merge block.


// CAJETA_XPU_DEBUG_WAVE: surface LoopVectorize's remarks; no in-process flag.
namespace {
// True iff `header` heads a loop whose back-edge carries the `cajeta.xpu.wi` hint.
bool headsWorkItemLoop(const llvm::BasicBlock* header) {
    for (const llvm::BasicBlock* pred : llvm::predecessors(header)) {
        const llvm::Instruction* t = pred->getTerminator();
        llvm::MDNode* id = t ? t->getMetadata("llvm.loop") : nullptr;
        if (!id) continue;
        for (unsigned i = 1; i < id->getNumOperands(); ++i)
            if (auto* md = llvm::dyn_cast<llvm::MDNode>(id->getOperand(i)))
                if (md->getNumOperands() > 0)
                    if (auto* s = llvm::dyn_cast<llvm::MDString>(md->getOperand(0)))
                        if (s->getString() == "cajeta.xpu.wi") return true;
    }
    return false;
}

// LoopVectorize's verdict on one wrapper's work-item loops (analysis remarks name a block, so they wait for the
// loop's verdict, which names its header); with `print` it echoes every remark (CAJETA_XPU_DEBUG_WAVE).
struct WorkItemVectorizeRecorder final : public llvm::DiagnosticHandler {
    bool print = false;
    llvm::DiagnosticHandler* next = nullptr;
    unsigned widened = 0;
    unsigned width = 0;
    std::string analysis;
    std::string pending;
    bool pendingIsInterleave = false;
    std::string missed;
    bool handleDiagnostics(const llvm::DiagnosticInfo& di) override {
        auto* opt = llvm::dyn_cast<llvm::DiagnosticInfoIROptimization>(&di);
        if (!opt) return next ? next->handleDiagnostics(di) : false;
        if (print)
            fprintf(stderr, "[wave-remark] %s: %s\n", llvm::StringRef(opt->getPassName()).str().c_str(),
                    opt->getMsg().c_str());
        if (llvm::StringRef(opt->getPassName()) != "loop-vectorize") return true;
        if (llvm::isa<llvm::OptimizationRemarkAnalysis>(opt)) {
            const std::string msg = opt->getMsg();
            const bool aboutInterleave = msg.find("interleav") != std::string::npos;
            if (pending.empty() || (pendingIsInterleave && !aboutInterleave)) {
                pending = msg;
                pendingIsInterleave = aboutInterleave;
            }
            return true;
        }
        auto* header = llvm::dyn_cast_or_null<llvm::BasicBlock>(opt->getCodeRegion());
        const bool wi = header && headsWorkItemLoop(header);
        if (wi && llvm::isa<llvm::OptimizationRemark>(opt)) {
            unsigned vf = 0;
            for (const auto& a : opt->getArgs())
                if (a.Key == "VectorizationFactor") vf = (unsigned) std::strtoul(a.Val.c_str(), nullptr, 10);
            if (vf >= 2) { ++widened; width = std::max(width, vf); }
            else if (analysis.empty()) analysis = pending;
        } else if (wi && llvm::isa<llvm::OptimizationRemarkMissed>(opt)) {
            if (analysis.empty()) analysis = pending;
            if (missed.empty()) missed = opt->getMsg();
        }
        pending.clear();
        pendingIsInterleave = false;
        return true;
    }
    bool isAnalysisRemarkEnabled(llvm::StringRef pass) const override { return print || pass == "loop-vectorize"; }
    bool isMissedOptRemarkEnabled(llvm::StringRef pass) const override { return print || pass == "loop-vectorize"; }
    bool isPassedOptRemarkEnabled(llvm::StringRef pass) const override { return print || pass == "loop-vectorize"; }
    bool isAnyRemarkEnabled() const override { return true; }
};

// The work-item loops of `f`: count, whether any has a loop inside it, whether any holds fixed-vector code.
void countWorkItemLoops(llvm::Function& f, unsigned* loops, bool* nested, bool* vectorCode);

// The width a wrapper's work-item loops were built at: the forced wave width, the widest factor when every
// loop was widened, else 1.
unsigned vectorizedWidth(const WorkItemVectorizeRecorder* rec, unsigned loops, unsigned waveW) {
    if (waveW >= 2) return waveW;
    if (!rec || loops == 0 || rec->widened < loops) return 1u;
    return std::max(rec->width, 1u);
}

// Names a kernel whose work-item loops LoopVectorize left scalar, with the reason (gpu-kernel-parity 19.1.1).
void reportScalarWorkItemLoops(const std::string& entryName, unsigned loops, bool nested, bool vectorCode,
                               const WorkItemVectorizeRecorder* rec) {
    const unsigned widened = rec ? rec->widened : 0;
    if (loops == 0 || widened >= loops) return;
    std::string why;
    if (cpuVectorizeDisabled()) why = "CAJETA_XPU_CPU_NO_VECTORIZE is set";
    else if (rec && !rec->analysis.empty()) why = rec->analysis;
    else if (rec && !rec->missed.empty()) why = rec->missed;
    else if (nested) why = "the body has a loop of its own, and LoopVectorize widens only innermost loops";
    else why = "LoopVectorize gave no reason";
    const std::string which = loops == 1 ? std::string("the work-item loop")
        : std::to_string(loops - widened) + " of " + std::to_string(loops) + " work-item loops";
    fprintf(stderr, "cajeta: note: [xpu-cpu-scalar] %s: %s did not vectorize (%s); it runs one "
                    "work-item at a time%s\n", entryName.c_str(), which.c_str(), why.c_str(),
            vectorCode ? ", each running its own vector code" : "");
}
} // namespace

static bool isMaskAsDataReduce(llvm::StringRef name, bool* isMasked) {
    if (!name.starts_with("__cajeta_xpu_wave_reduce_")) return false;
    if (name.ends_with("_u32") || name.ends_with("_f32") || name.ends_with("_i64")) {
        *isMasked = false;
        return true;
    }
    if (name.ends_with("_u32_m") || name.ends_with("_f32_m") || name.ends_with("_i64_m")) {
        *isMasked = true;
        return true;
    }
    return false;
}

static bool rewriteOneGuardedWaveCall(llvm::Function& f, llvm::Module& m,
                                      unsigned waveW) {
    llvm::LLVMContext& ctx = f.getContext();
    llvm::Type* i1 = llvm::Type::getInt1Ty(ctx);
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);

    for (llvm::BasicBlock& bb : f) {
        llvm::CallInst* call = nullptr;
        bool wasMasked = false;
        for (llvm::Instruction& in : bb)
            if (auto* ci = llvm::dyn_cast<llvm::CallInst>(&in))
                if (auto* cf = ci->getCalledFunction())
                    if (isMaskAsDataReduce(cf->getName(), &wasMasked)) {
                        call = ci;
                        break;
                    }
        if (!call) continue;

        // Triangle guard: unique condbr pred P, unique succ J = P's other edge.
        llvm::BasicBlock* pred = bb.getSinglePredecessor();
        if (!pred) continue;
        auto* pbr = llvm::dyn_cast<llvm::BranchInst>(pred->getTerminator());
        if (!pbr || !pbr->isConditional()) continue;
        llvm::BasicBlock* succ = bb.getSingleSuccessor();
        if (!succ) continue;
        const bool onTrue = pbr->getSuccessor(0) == &bb;
        llvm::BasicBlock* other =
            onTrue ? pbr->getSuccessor(1) : pbr->getSuccessor(0);
        if (other != succ) {
            if (getenv("CAJETA_XPU_DEBUG_WAVE"))
                fprintf(stderr, "[wave-msd] %s: guarded wave call not in "
                        "triangle shape — left predicated\n",
                        f.getName().str().c_str());
            continue;
        }
        llvm::Value* cond = pbr->getCondition();

        // Resolve the _m stub BEFORE any surgery: a type mismatch must bail here.
        llvm::Function* calleeF = call->getCalledFunction();
        const std::string mName = wasMasked
            ? calleeF->getName().str()
            : calleeF->getName().str() + "_m";
        // The scalar carrier follows the family: i32, or float for the f32 twins.
        llvm::Type* sTy = call->getType();
        auto* mTy = llvm::FunctionType::get(sTy, {sTy, i1}, false);
        llvm::Function* mf = m.getFunction(mName);
        if (mf && mf->getFunctionType() != mTy) {
            if (getenv("CAJETA_XPU_DEBUG_WAVE"))
                fprintf(stderr, "[wave-msd] %s: unexpected signature on %s — "
                        "left predicated\n",
                        f.getName().str().c_str(), mName.c_str());
            continue;
        }

        // Split: bb keeps the pre-call code (B1); the call and the rest move to B2.
        llvm::BasicBlock* b1 = &bb;
        llvm::BasicBlock* b2 =
            b1->splitBasicBlock(call->getIterator(), b1->getName() + ".wave.tail");

        // Merge block M — every path now runs it.
        llvm::BasicBlock* mblk = llvm::BasicBlock::Create(
            ctx, b1->getName() + ".wave.msd", &f, b2);
        b1->getTerminator()->setSuccessor(0, mblk);          // B1 -> M
        pbr->setSuccessor(onTrue ? 1 : 0, mblk);             // P bypass -> M
        succ->replacePhiUsesWith(pred, mblk);                // J phis: P -> M

        // Lift B1 values used outside B1 through an M phi: B1 no longer dominates.
        for (llvm::Instruction& in : *b1) {
            if (in.isTerminator()) continue;
            llvm::SmallVector<llvm::Use*, 8> outside;
            for (llvm::Use& u : in.uses()) {
                auto* userIn = llvm::cast<llvm::Instruction>(u.getUser());
                if (userIn->getParent() != b1) outside.push_back(&u);
            }
            if (outside.empty()) continue;
            auto* phi = llvm::PHINode::Create(in.getType(), 2,
                                              in.getName() + ".msd", mblk);
            phi->addIncoming(&in, b1);
            phi->addIncoming(llvm::PoisonValue::get(in.getType()), pred);
            for (llvm::Use* u : outside) u->set(phi);
        }

        // The lane-active mask: true down the guarded edge, false down the bypass.
        auto* mask = llvm::PHINode::Create(i1, 2, "wave.mask", mblk);
        llvm::Value* innerActive = llvm::ConstantInt::getTrue(ctx);
        if (wasMasked) {
            llvm::Value* om = call->getArgOperand(1);
            // The operand may already be an M phi; take its value as seen at B1.
            if (auto* omPhi = llvm::dyn_cast<llvm::PHINode>(om))
                if (omPhi->getParent() == mblk)
                    om = omPhi->getIncomingValueForBlock(b1);
            innerActive = om;
        }
        mask->addIncoming(innerActive, b1);
        mask->addIncoming(llvm::ConstantInt::getFalse(ctx), pred);

        // The unconditional masked call. Its type was verified before surgery: a
        // bitcast ConstantExpr callee fails LoopVectorize's legality, which kills
        // vectorization of the whole wrapper.
        llvm::FunctionCallee mCallee =
            mf ? llvm::FunctionCallee(mf) : m.getOrInsertFunction(mName, mTy);
        if (auto* mfn = llvm::dyn_cast<llvm::Function>(mCallee.getCallee())) {
            mfn->setDoesNotThrow();
            mfn->setWillReturn();
            mfn->setMemoryEffects(llvm::MemoryEffects::none());
            attachWaveVariants(m, mName, waveW);
        }
        llvm::IRBuilder<> b(mblk);
        auto* newCall = b.CreateCall(mCallee,
                                     {call->getArgOperand(0), mask},
                                     call->getName() + ".msd");
        newCall->setDoesNotThrow();
        // Match the C definition's `_Bool` ABI: a zero-extended mask register.
        newCall->addParamAttr(1, llvm::Attribute::ZExt);

        // Re-guard the remainder of the original block.
        llvm::Value* enter = cond;
        if (!onTrue) enter = b.CreateNot(cond, "wave.msd.not");
        b.CreateCondBr(enter, b2, succ);

        call->replaceAllUsesWith(newCall);
        call->eraseFromParent();
        return true;
    }
    return false;
}

static void waveMaskAsData(llvm::Function& f, llvm::Module& m, unsigned waveW) {
    // Fixpoint: each rewrite may expose the new call to an enclosing guard.
    for (unsigned i = 0; i < 64; ++i)
        if (!rewriteOneGuardedWaveCall(f, m, waveW)) break;
}

// Attach SIMD variants for every wave op `f` uses; reports a wave kernel.

// CAJETA_XPU_DEBUG_WAVE=1: dump the wrapper IR after vectorization and folding.
static void maybeDumpWaveWrapper(const llvm::Function& f, unsigned waveW) {
    if (!getenv("CAJETA_XPU_DEBUG_WAVE")) return;
    std::string out;
    llvm::raw_string_ostream os(out);
    f.print(os);
    // Also show every wave-stub declaration and its VFABI attribute.
    for (const llvm::Function& g : *f.getParent())
        if (g.getName().contains("__cajeta_xpu_wave_")) {
            auto attr = g.getFnAttribute("vector-function-abi-variant");
            fprintf(stderr, "[wave-decl] %s -> %s\n", g.getName().str().c_str(),
                    attr.isValid() ? attr.getValueAsString().str().c_str()
                                   : "(no VFABI attr)");
        }
    fprintf(stderr, "[wave-dump] %s (W=%u)\n%s\n[wave-dump-end] %s\n",
            f.getName().str().c_str(), waveW, os.str().c_str(),
            f.getName().str().c_str());
}

bool setupWaveVariants(llvm::Function& f, llvm::Module& m, unsigned waveW) {
    bool waveKernel = false;
    for (const char* op : kWaveOps)
        if (callsRuntimeFn(f, op)) {
            // In a JIT build the runtime bitcode is linked in BEFORE this
            // runs, so the width-1 stub arrives as a DEFINITION whose value
            // parameter clang marked `returned` (`return value;`). LLVM then
            // folds every call to its argument -- the identity shuffle --
            // and deletes the dead call before LoopVectorize can widen it or
            // the gate can see it (measured 2026-09-23: every JIT probe was
            // silently identity while the same kernel was right in an exe
            // build, where the stub is a declaration until LTO). Strip the
            // attribute from the stub and its call sites so both builds see
            // an opaque scalar call.
            if (llvm::Function* stub = m.getFunction(op)) {
                for (unsigned i = 0; i < stub->arg_size(); ++i)
                    stub->removeParamAttr(i, llvm::Attribute::Returned);
                for (llvm::User* u : stub->users())
                    if (auto* c = llvm::dyn_cast<llvm::CallBase>(u))
                        for (unsigned i = 0; i < c->arg_size(); ++i)
                            c->removeParamAttr(i, llvm::Attribute::Returned);
            }
            attachWaveVariants(m, op, waveW);
            waveKernel = true;
        }
    if (callsRuntimeFn(f, "__cajeta_xpu_wave_width")) waveKernel = true;
    return waveKernel;
}

// LoopVectorize refuses any loop holding a callsite it cannot widen: a call to
// a cajeta method the kernel body still names (QuantKernel.scaleAtDev,
// GgufFile.halfBitsToF32) has no vector variant and is not an intrinsic, so the
// work-item loop stays scalar and every wave op in it runs its width-1 stub.
// That is how the whole wave mat-vec family came to register on the CPU with
// no vector body at all (measured 2026-09-23: f16F32WaveMatVecKernel, eight
// halfBitsToF32 calls, one scalar wave_reduce_sum_f32). Inline every device
// callee with a body into the wrapper, to a fixpoint, before vectorizing.
static unsigned inlineDeviceCallees(llvm::Function& wrapper) {
    unsigned inlined = 0;
    for (unsigned round = 0; round < 32; ++round) {
        llvm::SmallVector<llvm::CallInst*, 16> calls;
        for (auto& bb : wrapper)
            for (auto& in : bb)
                if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                    if (auto* cf = c->getCalledFunction())
                        if (!cf->isDeclaration() && !cf->isIntrinsic()
                            && cf->getName().starts_with("__cajeta_xpu_dev."))
                            calls.push_back(c);
        if (calls.empty()) break;
        for (llvm::CallInst* c : calls) {
            llvm::InlineFunctionInfo ifi;
            if (llvm::InlineFunction(*c, ifi).isSuccess()) ++inlined;
        }
    }
    return inlined;
}

// A wave op LoopVectorize left as its scalar stub runs with width-1 semantics:
// a shuffle is the identity, a reduce is its own input. That is silently wrong
// for a wave of W and is how q6kWmmaDeqMw4Kernel's mma came to read each
// lane's own A element for every k on the CPU (2026-09-23). Every work-item
// loop is forced to width W; the ones LoopVectorize widened carry
// llvm.loop.isvectorized, their scalar remainder loops too. A scalar wave call
// under no such loop is a region that did not vectorize, and the kernel must
// be refused rather than registered.
static bool loopHasHint(llvm::Loop* L, llvm::StringRef hint) {
    llvm::MDNode* id = L->getLoopID();
    if (!id) return false;
    for (unsigned i = 1; i < id->getNumOperands(); ++i)
        if (auto* md = llvm::dyn_cast<llvm::MDNode>(id->getOperand(i)))
            if (md->getNumOperands() > 0)
                if (auto* str = llvm::dyn_cast<llvm::MDString>(md->getOperand(0)))
                    if (str->getString() == hint) return true;
    return false;
}

// The instructions inside the largest WORK-ITEM loop (cajeta.xpu.wi), which
// is the loop LoopVectorize widens and the size its VPlan work grows with.
// The wrapper's whole instruction count is not it: a 21k-instruction
// CoopX3 wrapper vectorizes in 2 s where a 21k WmmaDeqMw8 wrapper takes
// 135 s (traced 2026-10-08), the difference being how much of each sits
// inside the work-item loop.
static unsigned workItemLoopInstructionCount(llvm::Function& f, unsigned* blocksOut = nullptr) {
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    unsigned best = 0, bestBlocks = 0;
    for (llvm::Loop* top : li)
        for (llvm::Loop* L : llvm::depth_first(top)) {
            if (!loopHasHint(L, "cajeta.xpu.wi")) continue;
            unsigned n = 0;
            for (llvm::BasicBlock* bb : L->blocks()) n += (unsigned) bb->size();
            if (n > best) { best = n; bestBlocks = (unsigned) L->getNumBlocks(); }
        }
    if (blocksOut) *blocksOut = bestBlocks;
    return best;
}

namespace {
void countWorkItemLoops(llvm::Function& f, unsigned* loops, bool* nested, bool* vectorCode) {
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    *loops = 0;
    *nested = false;
    *vectorCode = false;
    for (llvm::Loop* top : li)
        for (llvm::Loop* L : llvm::depth_first(top))
            if (loopHasHint(L, "cajeta.xpu.wi")) {
                ++*loops;
                *nested |= !L->isInnermost();
                for (llvm::BasicBlock* bb : L->blocks())
                    for (llvm::Instruction& in : *bb)
                        *vectorCode |= llvm::isa<llvm::FixedVectorType>(in.getType());
            }
}
} // namespace
// The WORK-ITEM loop this call sits in (the nearest enclosing loop tagged
// cajeta.xpu.wi) must itself carry llvm.loop.isvectorized. An inner loop the
// vectorizer widened instead does not count, and a wave call under no
// work-item loop at all is scaffold code that never had a wave.
//
// And it must be the SCALAR REMAINDER of that widening, not the vector loop.
// LoopVectorize marks both loops it leaves `isvectorized`, and a scalar stub
// call that survives inside the vector loop (header `vector.body`, or the
// epilogue's `vec.epilog.vector.body`) is a call the vectorizer SCALARIZED:
// one scalar call per lane under a `pred.call.if` mask, or a "uniform" call
// replicated once per vector iteration. Either is the width-1 identity.
// blockReduce ran eight of them past the old test and answered 3968 for
// 32640 (measured 2026-09-25, xpu-kernel-adaptor 4.2.1.2). The scalar
// remainder keeps the original call and runs the tail iterations only.
static bool isVectorLoopOf(llvm::Loop* L) {
    llvm::BasicBlock* h = L->getHeader();
    return h->hasName() && h->getName().contains("vector.body");
}
static bool loopChainVectorized(llvm::Loop* L) {
    for (; L; L = L->getParentLoop())
        if (loopHasHint(L, "cajeta.xpu.wi"))
            return loopHasHint(L, "llvm.loop.isvectorized") && !isVectorLoopOf(L);
    return false;
}
} // namespace

// Any call to a wave stub or to one of its width-W VFABI variants
// (`__cajeta_xpu_wave_reduce_sum_f32_v8`, `..._Mv8`). Counted before and
// after vectorization: a wave op that VANISHES has had its cross-lane
// semantics optimized away, which is exactly as wrong as one left scalar and
// is not visible to the left-scalar gate, because there is no call left to
// look at. Measured 2026-09-26 (xpu-kernel-adaptor 4.2.1.3): in
// `while (j < n) { acc = acc + Wave.reduceSumF32(1.0f); }` the accumulator is
// workgroup-uniform, so every work-item of the region re-read the same start
// value, every iteration's result but the last was dead, LLVM deleted the
// region's whole vector body, and the kernel REGISTERED and answered 0 where
// W is right. A silent wrong answer is the one outcome this unit exists to
// remove, so the kernel is refused until the accumulator is per work-item.
unsigned waveOpCallCount(llvm::Function& f) {
    unsigned n = 0;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                if (auto* cf = c->getCalledFunction())
                    if (cf->getName().starts_with("__cajeta_xpu_wave_")
                        && cf->getName() != "__cajeta_xpu_wave_width")
                        ++n;
    return n;
}

bool waveOpLeftScalar(llvm::Function& f, std::string* which) {
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    const bool dbg = getenv("CAJETA_XPU_DEBUG_WAVE") != nullptr;
    unsigned scalarCalls = 0;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                if (auto* cf = c->getCalledFunction())
                    for (const char* op : kWaveOps)
                        if (cf->getName() == op) {
                            ++scalarCalls;
                            llvm::Loop* L = li.getLoopFor(&bb);
                            bool ok = loopChainVectorized(L);
                            if (dbg && scalarCalls <= 4) {
                                std::string chain;
                                for (llvm::Loop* P = L; P; P = P->getParentLoop())
                                    chain += (P->getHeader()->hasName()
                                                  ? P->getHeader()->getName().str()
                                                  : std::string("<hdr>"))
                                           + (loopHasHint(P, "cajeta.xpu.wi") ? "[wi" : "[")
                                           + (loopHasHint(P, "llvm.loop.isvectorized")
                                                  ? ",vec] " : "] ");
                                fprintf(stderr, "[wave-gate] %s: scalar %s in %s -> loops %s=> %s\n",
                                        f.getName().str().c_str(), op,
                                        bb.hasName() ? bb.getName().str().c_str() : "<bb>",
                                        chain.c_str(), ok ? "widened wi loop" : "LEFT SCALAR");
                            }
                            if (!ok) { if (which) *which = op; return true; }
                        }
    if (dbg) fprintf(stderr, "[wave-gate] %s: %u scalar wave calls, all under widened work-item loops\n",
                     f.getName().str().c_str(), scalarCalls);
    return false;
}

namespace {

// Fold the substituted variant calls into the loop; no inliner runs at -O0.
void foldWaveVariants(llvm::Function& f) {
    llvm::SmallVector<llvm::CallInst*, 16> vcalls;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                if (auto* cf = c->getCalledFunction())
                    if (cf->hasFnAttribute(llvm::Attribute::AlwaysInline)
                        && cf->getName().contains("__cajeta_xpu_wave_"))
                        vcalls.push_back(c);
    for (auto* c : vcalls) {
        llvm::InlineFunctionInfo vifi;
        llvm::InlineFunction(*c, vifi);
    }
}

} // namespace

    int emitKernelRegistration(const std::vector<MethodPtr>& kernels,
                               llvm::Module& hostModule,
                               const std::string& arch,
                               std::vector<KernelManifest>* manifests) {
        if (kernels.empty()) return 0;

        llvm::LLVMContext& ctx = hostModule.getContext();
        llvm::Type* voidTy = llvm::Type::getVoidTy(ctx);
        llvm::PointerType* ptrTy = llvm::PointerType::get(ctx, 0);
        llvm::IRBuilder<> b(ctx);

        // void __cajeta_xpu_register_cpu_kernel(i8* name, i8* fn)
        llvm::FunctionType* regTy =
            llvm::FunctionType::get(voidTy, {ptrTy, ptrTy}, false);
        llvm::FunctionCallee regFn = hostModule.getOrInsertFunction(
            "__cajeta_xpu_register_cpu_kernel", regTy);
        // void __cajeta_xpu_set_cpu_wave(i32 lanes)
        llvm::FunctionCallee setWaveFn = hostModule.getOrInsertFunction(
            "__cajeta_xpu_set_cpu_wave",
            llvm::FunctionType::get(voidTy, {llvm::Type::getInt32Ty(ctx)}, false));
        // The per-level forms (cpu-isa-variants 2.1): register_cpu_kernel_at(name, level, fn),
        // set_cpu_wave_at(level, lanes).
        llvm::FunctionCallee regAtFn = hostModule.getOrInsertFunction(
            "__cajeta_xpu_register_cpu_kernel_at",
            llvm::FunctionType::get(voidTy, {ptrTy, llvm::Type::getInt32Ty(ctx), ptrTy}, false));
        llvm::FunctionCallee setWaveAtFn = hostModule.getOrInsertFunction(
            "__cajeta_xpu_set_cpu_wave_at",
            llvm::FunctionType::get(voidTy, {llvm::Type::getInt32Ty(ctx), llvm::Type::getInt32Ty(ctx)}, false));
        // `arch` names the levels of a portable build ("levels:v3,v4,..."); empty is
        // today's one copy for the build host, written as level "host".
        std::vector<std::string> levels;
        if (arch.rfind("levels:", 0) == 0) {
            std::string rest = arch.substr(7);
            size_t p = 0;
            while (p <= rest.size()) {
                size_t q = rest.find(',', p);
                if (q == std::string::npos) q = rest.size();
                if (q > p) levels.push_back(rest.substr(p, q - p));
                p = q + 1;
            }
        }
        if (levels.empty()) levels.push_back("host");

        // The level's TargetMachine, for LoopVectorize's TTI and the integer-dot
        // tier; the build host's for level "host". Null is tolerated. Set per level.
        std::shared_ptr<llvm::TargetMachine> hostTm;
        // The host's own wave, for @Unlowered(hostWaveBelow = N) and for
        // Device.waveSize(): the native f32 vector width with no per-kernel
        // marker in play. The probe is TUNED LIKE A KERNEL WRAPPER
        // (tuneKernelWrapper, tune-cpu=generic since 6.4.12), because the
        // width is a tuning question: on an AVX-512 part whose own tuning
        // prefers 256-bit vectors (Intel Ice Lake, GitHub's ubuntu-latest)
        // an untuned probe answered 8 while every wave kernel, read off its
        // tuned wrapper, vectorized at 16. A launcher sizing its block from
        // the 8 then launched 8 threads of a 16-wide kernel, which the scalar
        // twin refusal reports (cajeta-cabra CI 37495815557, 2026-10-06) and
        // which before it silently ran the wave ops at width 1.
        unsigned hostW = 0;
        auto probeHostWave = [&]() {
            hostW = 0;
            if (hostTm) {
                llvm::Function* probe = llvm::Function::Create(
                    llvm::FunctionType::get(voidTy, false),
                    llvm::GlobalValue::InternalLinkage, "__cajeta_host_wave_probe", &hostModule);
                tuneKernelWrapper(*probe);
                hostW = cpuVectorWidthI32(hostTm.get(), *probe);
                probe->eraseFromParent();
            }
            setKernelGateHostWave(hostW);
        };

        // The wrapper's 9 coordinate params; nctaid rides through for gridSize().
        const unsigned kNumBlockCoordParams = 9;

        // A kernel's LLVM symbols must be unique per PROGRAM while the runtime
        // registry is keyed by the SIMPLE name, so symbols are qualified by the
        // declaring class and the registry collision is diagnosed here.
        auto symSuffix = [](const cajeta::MethodPtr& m) {
            std::string full = qualifiedKernelName(m);
            for (char& c : full)
                if (!std::isalnum((unsigned char) c) && c != '.' && c != '_')
                    c = '_';
            return full;
        };
        // Only a collision WITHIN one unit; cross-file shadowing stays open.
        std::map<std::string, std::string> simpleNameOwner;
        for (auto& method : kernels) {
            if (!method || !isKernel(*method)) continue;
            std::string owner = method->getParent()
                ? method->getParent()->toCanonical() : std::string("<none>");
            auto ins = simpleNameOwner.emplace(kernelRegistryName(method), owner);
            if (!ins.second && ins.first->second != owner) {
                throw cajeta::Exception(
                    "two @Kernel methods share the simple name '"
                    + kernelRegistryName(method) + "' (" + ins.first->second + " and "
                    + owner + "). Kernel launches resolve by simple name, so "
                    "one would silently shadow the other; rename one.",
                    "CAJETA_ERROR_XPU_KERNEL_NAME_COLLISION");
            }
        }

        int emitted = 0;
        for (const std::string& level : levels) {
        const bool leveled = level != "host";
        const int levelIndex = leveled ? cpuLevelIndex(level) : -1;
        if (leveled && levelIndex < 0) {
            llvm::errs() << "cajeta.xpu.cpu: unknown ISA level '" << level << "'\n";
            continue;
        }
        const std::string lvl = leveled ? "." + level : std::string();
        hostTm = createCpuTargetMachine(level);
        probeHostWave();
        // Every function of a level's copy carries the level's target, so the
        // host module's own baseline never reaches it and codegen picks the
        // level's subtarget (cpu-isa-variants 2.1).
        auto stampLevel = [&](llvm::Function* f) {
            if (!leveled || !hostTm || !f) return;
            f->addFnAttr("target-cpu", hostTm->getTargetCPU());
            f->addFnAttr("target-features", hostTm->getTargetFeatureString());
        };
        for (auto& method : kernels) {
            if (!method || !isKernel(*method)) continue;
            const std::string entryName = kernelRegistryName(method);
            const std::string sym = "__cajeta_xpu_cpu." + symSuffix(method) + lvl;
            if (auto attr = XpuKernelAttr::from(*method); attr && !attr->isTarget("cpu")) {
                if (&level == &levels.front())
                    emitOffTargetRegistration(hostModule, entryName, /*CAJ_XPU_CPU=*/3);
                continue;
            }

            // hold = true: not attempted. The only lever for a kernel whose
            // lowering does not end (the vectorize deadline below names it);
            // a plain @Unlowered tracks a decline, it does not prevent one.
            if (unloweredHoldsBeforeLowering(*method, "cpu")) {
                reportUnloweredKernel(*method, entryName, "cpu",
                                      "held before lowering (@Unlowered hold = true)");
                continue;
            }

            // A fresh module sharing the host context; a throw leaves host clean.
            auto mod = std::make_unique<llvm::Module>("xpu.cpu." + entryName, ctx);
            mod->setDataLayout(hostModule.getDataLayout());
            mod->setTargetTriple(hostModule.getTargetTriple());
            llvm::Function* kfn = nullptr;
            try {
                kfn = leveled ? lowerKernel(method, *mod, hostTm) : lowerKernel(method, *mod);
            } catch (cajeta::Exception& e) {
                // A contradicted @Access is the author's error: a compile error.
                if (e.getErrorId() == "CAJETA_ERROR_XPU_ACCESS_CONTRADICTED"
                        || e.getErrorId() == "CAJETA_ERROR_XPU_ACCESS_UNKNOWN") throw;
                // XPU-N01: this kernel gets NO CPU code, and a @Kernel has no host
                // fallback — the launch finds nothing and every output reads ZERO.
                // Say so at build time, as the other backends already do.
                reportUnloweredKernel(*method, entryName, "cpu",
                                      e.getMessage() + " (" + e.getErrorId() + ")");
                continue;
            }
            if (!kfn) continue;
            kfn->setName(sym);
            kfn->setLinkage(llvm::GlobalValue::WeakODRLinkage);

            // The buffers shown under their stated extents, on the kernel as written (kernel-buffer-extents 4.1).
            std::set<unsigned> shownBuffers;
            {
                BoundsCheck mode = BoundsCheck::On;
                if (auto owner = method->getModule()) mode = owner->getFlags().bounds;
                if (mode != BoundsCheck::Off && !std::getenv("CAJETA_XPU_CPU_NO_CHECKS")) {
                    stateExtents(*kfn, method);
                    // Where the kernel's coordinates start among its arguments, and the block the launch holds it to.
                    kfn->addFnAttr("cajeta.xpu.coords", std::to_string(kernelArguments(method, ctx).size()));
                    if (!std::getenv("CAJETA_XPU_CPU_NO_OWN_CHECKS") && mostItemsOf(*method))
                        kfn->addFnAttr("cajeta.xpu.block.most", std::to_string(mostItemsOf(*method)));
                    if (showModuleExtents(*mod))
                        for (unsigned k = 0; k < kfn->arg_size(); ++k)
                            if (kfn->hasFnAttribute("cajeta.xpu.extent.shown." + std::to_string(k))) shownBuffers.insert(k);
                }
            }

            // Identity only: the CPU has no VGPR or LDS footprint to report.
            KernelManifest manifest;
            {
                std::string ir;
                llvm::raw_string_ostream os(ir);
                mod->print(os, nullptr);
                os.flush();
                manifest.kernel = qualifiedKernelName(method);
                manifest.block = method->pinnedLaunchBlock();
                manifest.target = "cpu/" + (leveled ? level
                                            : hostTm ? hostTm->getTargetCPU().str()
                                                     : std::string("unknown"));
                manifest.codeHash = sha256Hex(
                    reinterpret_cast<const uint8_t*>(ir.data()), ir.size());
                manifest.compilerVersion = compilerVersionString();
                manifest.xpuAbiVersion = CAJETA_XPU_ABI_VERSION;
                // Access modes off the lowered body, before fission rewrites it.
                applyAccess(manifest, classifyKernelAccess(*kfn, method));
                applyNativeOps(manifest, kfn);
            }

            if (llvm::Linker::linkModules(hostModule, std::move(mod))) {
                continue;  // link error (logged by the linker)
            }
            llvm::Function* linked = hostModule.getFunction(sym);
            if (!linked) continue;
            linked->addFnAttr(llvm::Attribute::AlwaysInline);   // inline into loop
            stampLevel(linked);
            neutralizeWaveStubs(hostModule);

            llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
            llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
            unsigned wavePre = 0;        // wave calls before vectorization
            llvm::FunctionType* kfnTy = linked->getFunctionType();
            const unsigned total = kfnTy->getNumParams();
            const unsigned nReal = total - kNumCoordParams;     // buffers + scalars

            // --- Per-block wrapper (POCL model) -----------------------------
            // Loops tid.x over [0, ntid.x) calling the per-work-item kernel, which is
            // then inlined and handed to LoopVectorize; the launch ABI is 1-D.
            std::vector<llvm::Type*> wtys;
            wtys.reserve(nReal + kNumBlockCoordParams + 1);
            for (unsigned i = 0; i < nReal; ++i)
                wtys.push_back(kfnTy->getParamType(i));
            for (unsigned i = 0; i < kNumBlockCoordParams; ++i)
                wtys.push_back(i32);
            wtys.push_back(i32);            // dynamic shared-memory byte count
            llvm::Function* wrapper = llvm::Function::Create(
                llvm::FunctionType::get(voidTy, wtys, false),
                llvm::GlobalValue::WeakODRLinkage,
                "__cajeta_xpu_cpu_block." + symSuffix(method) + lvl, hostModule);
            // Tuned as generic x86-64 for codegen, ISA untouched: the host
            // machine's post-RA list scheduler is quadratic in the block the
            // fission wrappers become (6.4.12). CpuBackend.h says why.
            tuneKernelWrapper(*wrapper);
            stampLevel(wrapper);
            // The kernel is inlined here, so the wrapper is where its float32 denormal mode
            // must hold: a @FastMath kernel's lets x86 keep the bf16 convert.
            if (linked->hasFnAttribute(llvm::Attribute::DenormalFPEnv))
                wrapper->addFnAttr(linked->getFnAttribute(llvm::Attribute::DenormalFPEnv));
            // The trailing wrapper param is the dynamic shared byte count.
            llvm::Value* dynSharedBytes = wrapper->getArg(nReal + kNumBlockCoordParams);

            llvm::Value* ctaidX = wrapper->getArg(nReal + 0);
            llvm::Value* ctaidY = wrapper->getArg(nReal + 1);
            llvm::Value* ctaidZ = wrapper->getArg(nReal + 2);
            llvm::Value* ntidX  = wrapper->getArg(nReal + 3);
            llvm::Value* ntidY  = wrapper->getArg(nReal + 4);
            llvm::Value* ntidZ  = wrapper->getArg(nReal + 5);
            llvm::Value* nctaidX = wrapper->getArg(nReal + 6);
            llvm::Value* nctaidY = wrapper->getArg(nReal + 7);
            llvm::Value* nctaidZ = wrapper->getArg(nReal + 8);

            // A kernel calling Barrier.workgroup() cannot be one work-item loop:
            // it is split at each barrier into regions, each looped over the block
            // as a 3-D nest. XPU-N02 discards and falls back to the host stub.
            // A wave kernel with a loop in its body takes the fission path as
            // well, barrier or not: its cross-lane ops widen only when the
            // work-item loop is innermost, and fission makes each workgroup-
            // uniform loop scaffold so that it is (CpuBarrierFission.cpp 4b).
            // A @Device helper that receives a pointer INTO ONE OF THE KERNEL'S
            // ALLOCAS (a fragment by reference, TileOps.scaledAccumI32) is
            // inlined into the kernel BEFORE fission. Fission rewrites the
            // kernel's per-work-item allocas into context arrays by following
            // each alloca's loads, stores and GEPs; behind a call those were
            // invisible, so the pointer the helper wrote through named a slot
            // no longer anyone's, and every wave read the same value where the
            // built-in verb in the same place was right
            // (XpuLibraryEpilogue.theLibraryFoldSurvivesBarrierFissionOnCpu,
            // cajeta-llm's TcTile tiles on cpu, xpu-kernel-adaptor 6.4.18).
            // ONLY those: inlining every helper here (the per-format subs with
            // their own short loops) left 37 llm kernels' wave reduces scalar,
            // because fission then qualified the helpers' loops as the kernel's.
            // The other helpers are inlined into the wrapper after fission, as
            // before.
            inlineAllocaTakingCallees(*linked);
            bool waveOpsUsed = false;
            for (const char* op : kWaveOps)
                if (callsRuntimeFnTransitively(*linked, op)) { waveOpsUsed = true; break; }
            bool bodyHasLoop = false;
            {
                llvm::DominatorTree ldt(*linked);
                llvm::LoopInfo lli(ldt);
                bodyHasLoop = !lli.empty();
            }
            if (usesBarrier(*linked) || (waveOpsUsed && bodyHasLoop)) {
                std::vector<llvm::UncondBrInst*> wiLatches;
                std::vector<llvm::Value*> ctaidV = {ctaidX, ctaidY, ctaidZ};
                std::vector<llvm::Value*> ntidV  = {ntidX,  ntidY,  ntidZ};
                std::vector<llvm::Value*> nctaidV = {nctaidX, nctaidY, nctaidZ};
                // Uniform-loop scaffolding is what lets a wave kernel's loops
                // vectorize; a shape it cannot region is retried the plain
                // way, on a fresh wrapper, and the left-scalar gate below then
                // decides whether that plain lowering may register.
                bool scaffold = waveOpsUsed;
                bool fissioned = false;
                while (!fissioned) {
                    try {
                        // The block every launch site passes, when they agree
                        // on one (workgroup-reduce 6.8): the runtime refuses
                        // any other block for this kernel (reason 4), so
                        // fission may read `globalIdX() / B` as the workgroup
                        // index (step 2b). Only the rewrite sees it: a
                        // constant ntid made a block-32 work-item loop's trip
                        // count constant and LoopVectorize left its wave
                        // shuffle scalar (XpuCpuDistCoopVerb, 2026-10-10).
                        FissionHooks fh;
                        if (const auto& pin = method->pinnedLaunchBlock())
                            fh.pinnedBlockX = (*pin)[0];
                        fissionBarrierKernel(linked, wrapper, nReal, ctaidV, ntidV,
                                             nctaidV, hostModule, &wiLatches,
                                             dynSharedBytes,
                                             /*scaffoldUniformLoops=*/scaffold, fh);
                        fissioned = true;
                    } catch (cajeta::Exception& e) {
                        if (scaffold) {
                            fprintf(stderr,
                                    "cajeta: note: [xpu-kernel-fission] %s: uniform-"
                                    "loop scaffolding declined (%s); retrying the "
                                    "plain fission\n",
                                    entryName.c_str(), e.getMessage().c_str());
                            scaffold = false;
                            wiLatches.clear();
                            wrapper->eraseFromParent();
                            wrapper = llvm::Function::Create(
                                llvm::FunctionType::get(voidTy, wtys, false),
                                llvm::GlobalValue::WeakODRLinkage,
                                "__cajeta_xpu_cpu_block." + symSuffix(method) + lvl,
                                hostModule);
                            tuneKernelWrapper(*wrapper);
                            stampLevel(wrapper);
                            // The kernel is inlined here, so the wrapper is where its float32 denormal mode
                            // must hold: a @FastMath kernel's lets x86 keep the bf16 convert.
                            if (linked->hasFnAttribute(llvm::Attribute::DenormalFPEnv))
                                wrapper->addFnAttr(linked->getFnAttribute(llvm::Attribute::DenormalFPEnv));
                            dynSharedBytes = wrapper->getArg(nReal + kNumBlockCoordParams);
                            ctaidX = wrapper->getArg(nReal + 0);
                            ctaidY = wrapper->getArg(nReal + 1);
                            ctaidZ = wrapper->getArg(nReal + 2);
                            ntidX  = wrapper->getArg(nReal + 3);
                            ntidY  = wrapper->getArg(nReal + 4);
                            ntidZ  = wrapper->getArg(nReal + 5);
                            nctaidX = wrapper->getArg(nReal + 6);
                            nctaidY = wrapper->getArg(nReal + 7);
                            nctaidZ = wrapper->getArg(nReal + 8);
                            ctaidV = {ctaidX, ctaidY, ctaidZ};
                            ntidV  = {ntidX,  ntidY,  ntidZ};
                            nctaidV = {nctaidX, nctaidY, nctaidZ};
                            continue;
                        }
                        // Say so at build time: a swallowed fission failure
                        // leaves a kernel with no CPU code, in silence.
                        reportUnloweredKernel(*method, entryName, "cpu",
                                              "barrier fission: " + e.getMessage()
                                              + " (" + e.getErrorId() + ")");
                        wrapper->eraseFromParent();
                        linked->eraseFromParent();    // has barrier markers; unusable
                        break;
                    }
                }
                if (!fissioned) continue;             // host-stub fallback
                // A safety net, not a formality: malformed fission output does
                // NOT reliably fail here and then crashed LLVM's LiveVariables
                // pass during codegen instead (cajeta-llm test binary,
                // 2026-09-26). A verify failure is reported as an unlowered
                // kernel, which is a diagnostic the gate can hold, rather than
                // a segfault thousands of lines later.
                {
                    std::string vmsg;
                    llvm::raw_string_ostream vos(vmsg);
                    if (llvm::verifyFunction(*wrapper, &vos)) {
                        vos.flush();
                        if (const char* dumpDir =
                                std::getenv("CAJETA_XPU_CPU_DUMP_PREOPT")) {
                            std::error_code ec;
                            llvm::raw_fd_ostream os(
                                std::string(dumpDir) + "/" +
                                    wrapper->getName().str() + ".invalid.ll",
                                ec);
                            if (!ec) wrapper->print(os);
                        }
                        reportUnloweredKernel(*method, entryName, "cpu",
                                              "barrier fission produced invalid IR: "
                                              + vmsg.substr(0, 300));
                        wrapper->eraseFromParent();
                        linked->eraseFromParent();
                        continue;
                    }
                }
                // The distributed-coop wave-width marker rides the kernel; the
                // body has been cloned into the wrapper and the kernel is about
                // to be erased, so carry the marker onto the wrapper (cloning
                // does not copy the callee's fn-attrs) or cpuVectorWidthI32 would
                // lose it and force the fission regions to the host width.
                if (linked->hasFnAttribute("cajeta.xpu.coop-wavew"))
                    wrapper->addFnAttr(
                        linked->getFnAttribute("cajeta.xpu.coop-wavew"));
                if (linked->hasFnAttribute("cajeta.xpu.uses-group"))
                    wrapper->addFnAttr(linked->getFnAttribute("cajeta.xpu.uses-group"));
                // The clone REPLACED the wrapper's function attributes with the
                // kernel's: the tune set at creation is gone, and the kernel's
                // `alwaysinline` (meant for inlining it INTO the wrapper) is now
                // on the wrapper itself, so the always-inliner copied every
                // fission wrapper into its launch thunk and the host codegen
                // compiled each one twice: a 275k-instruction distributed coop
                // tile, 550k. Measured 2026-09-29 in the WmmaKernel module of
                // the cajeta-llm test binary, an hour of codegen (6.4.12).
                wrapper->removeFnAttr(llvm::Attribute::AlwaysInline);
                tuneKernelWrapper(*wrapper);
                linked->eraseFromParent();        // body cloned into the wrapper
                // Fission redirected only the wrapper's uses of the kernel's
                // `shared` globals (so a declined attempt could be retried);
                // with the kernel gone, a global nothing names comes out.
                for (llvm::GlobalVariable& gv :
                     llvm::make_early_inc_range(hostModule.globals()))
                    if (gv.getAddressSpace() == 3 && gv.use_empty())
                        gv.eraseFromParent();

                // Wave + barrier composition: each fission region is a clean
                // counted work-item loop, so each vectorizes at width W exactly as
                // the 5C path does, with the barriers delimiting the regions.
                inlineDeviceCallees(*wrapper);
                const unsigned waveW = cpuVectorWidthI32(hostTm.get(), *wrapper);
                bool waveKernel = false;
                if (waveW >= 2) {
                    waveKernel = setupWaveVariants(*wrapper, hostModule, waveW);
                    // The width this kernel is built at, for the HOST to read
                    // (`Group.laneBlockOf(kernel)`): the host SIMD width for a wave
                    // kernel, the forced width of a distributed coop tile
                    // (cajeta.xpu.coop-wavew) where one is present. That reading is
                    // what lets a Group kernel carry such a tile: the refusal that
                    // stood here (2026-09-28) assumed the host could only launch at
                    // Device.waveSize() lanes per group.
                    manifest.waveWidth = waveKernel ? waveW : 1u;
                    if (auto attr = XpuKernelAttr::from(*method))
                        checkWaveWidthBuilt(*attr, entryName, "cpu", *manifest.waveWidth);
                    if (waveKernel) {
                        rewriteWaveWidth(*wrapper, waveW);
                        waveMaskAsData(*wrapper, hostModule, waveW);
                        if (!std::getenv("CAJETA_XPU_CPU_EXP_PER_LANE") && routeWaveExp(*wrapper, hostModule, waveW)
                                && !std::getenv("CAJETA_XPU_CPU_EXP_PER_ARM"))
                            mergeArmExps(*wrapper, waveW);
                        if (!std::getenv("CAJETA_XPU_CPU_HALF_PER_LANE")) {
                            routeWaveHalfLoads(*wrapper, hostModule, waveW, wiLatches);
                            if (!std::getenv("CAJETA_XPU_CPU_HALF_QUAD_PER_LANE")) groupWaveHalfQuads(*wrapper, hostModule, waveW);
                        }
                        const auto laneSerial = laneSerialLoops(*wrapper, wiLatches);
                        for (llvm::UncondBrInst* latch : wiLatches) {
                            if (laneSerial.count(latch)) tagWorkItemLoop(latch, true);
                            else forceLoopVectorWidth(latch, waveW);
                        }
                    }
                }
                // CAJETA_XPU_CPU_DUMP_PREOPT=<dir>: the module before vectorize.
                if (const char* dumpDir =
                        std::getenv("CAJETA_XPU_CPU_DUMP_PREOPT")) {
                    std::error_code ec;
                    llvm::raw_fd_ostream os(
                        std::string(dumpDir) + "/" +
                            wrapper->getName().str() + ".preopt.ll",
                        ec);
                    if (!ec) hostModule.print(os, nullptr);
                }
                if (!waveKernel)
                    for (llvm::UncondBrInst* latch : wiLatches) tagWorkItemLoop(latch, false);
                unsigned wiLoops = 0;
                bool wiNested = false, wiVectorCode = false;
                countWorkItemLoops(*wrapper, &wiLoops, &wiNested, &wiVectorCode);
                if (!cpuVectorizeDisabled()) {
                    // CAJETA_XPU_DEBUG_WAVE: LoopVectorize's own remarks say
                    // WHY a region stayed scalar (a callsite with no vector
                    // variant, an inner loop, a dependence), which the dump
                    // after the fact cannot.
                    std::unique_ptr<llvm::DiagnosticHandler> saved = ctx.getDiagnosticHandler();
                    const bool dbg = getenv("CAJETA_XPU_DEBUG_WAVE") && waveKernel;
                    auto recOwned = std::make_unique<WorkItemVectorizeRecorder>();
                    WorkItemVectorizeRecorder* rec = recOwned.get();
                    rec->print = dbg;
                    rec->next = saved.get();
                    ctx.setDiagnosticHandler(std::move(recOwned));
                    if (dbg) fprintf(stderr, "[wave-remarks] %s\n", entryName.c_str());
                    if (waveKernel) markWaveCallsConvergent(*wrapper);
                    if (waveKernel) hoistAcquireFencesOutOfWorkItemLoops(*wrapper);
                    if (waveKernel || workItemsAreUnordered(*method)) markWorkItemLoopsParallel(*wrapper, !waveKernel);
                    wavePre = waveOpCallCount(*wrapper);
                    {
                        const unsigned instrs = wrapper->getInstructionCount();
                        unsigned wiBlocks = 0;
                        const unsigned wi = workItemLoopInstructionCount(*wrapper, &wiBlocks);
                        if (cpuVectorizeTraced())
                            fprintf(stderr, "[vectorize-begin] %s instrs=%u wi=%u blocks=%u wave=%d\n",
                                    entryName.c_str(), instrs, wi, wiBlocks, waveKernel ? 1 : 0);
                        const auto t0 = std::chrono::steady_clock::now();
                        vectorizeUnderDeadline(*wrapper, hostTm.get(), waveKernel, entryName, ntidX, ownArrayProof(method, nReal, shownBuffers));
                        restoreScalarExp(*wrapper);
                        restoreScalarHalfQuads(*wrapper);
                        restoreScalarHalf(*wrapper);
                        if (cpuVectorizeTraced()) {
                            const double ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t0).count();
                            fprintf(stderr, "[vectorize] %s instrs=%u wi=%u wave=%d ms=%.1f\n",
                                    entryName.c_str(), instrs, wi, waveKernel ? 1 : 0, ms);
                        }
                    }
                    if (!waveKernel) reportScalarWorkItemLoops(entryName, wiLoops, wiNested, wiVectorCode, rec);
                    manifest.vectorWidth = vectorizedWidth(rec, wiLoops, waveKernel ? waveW : 0);
                    ctx.setDiagnosticHandler(std::move(saved));
                } else {
                    if (!waveKernel) reportScalarWorkItemLoops(entryName, wiLoops, wiNested, wiVectorCode, nullptr);
                    manifest.vectorWidth = 1u;
                }
                if (waveKernel) {
                    // The gate runs BEFORE the variants are folded: in a JIT
                    // build the scalar stubs arrive with bodies (the runtime
                    // bitcode is linked in first) and folding would inline a
                    // never-widened stub -- an identity shuffle -- and erase
                    // the very call the gate looks for (measured 2026-09-23).
                    std::string op;
                    if (!cpuVectorizeDisabled() && waveOpLeftScalar(*wrapper, &op)) {
                        reportUnloweredKernel(*method, entryName, "cpu",
                                              op + " was left scalar (a work-item loop did not "
                                              "vectorize at the wave width " + std::to_string(waveW)
                                              + "), which would run the wave op with width-1 semantics");
                        wrapper->eraseFromParent();
                        continue;                     // host-stub fallback
                    }
                    if (!cpuVectorizeDisabled() && wavePre > 0
                            && waveOpCallCount(*wrapper) == 0) {
                        reportUnloweredKernel(*method, entryName, "cpu",
                                              "every wave op was optimized away before it was "
                                              "widened (a workgroup-uniform value carrying a wave "
                                              "result is re-read by each work-item of the region, "
                                              "so the region's work is dead), which would answer "
                                              "the width-1 identity");
                        wrapper->eraseFromParent();
                        continue;                     // host-stub fallback
                    }
                    foldWaveVariants(*wrapper);
                    maybeDumpWaveWrapper(*wrapper, waveW);
                }
            } else {
            // 3-D work-item loop nest over (tid.z, tid.y, tid.x). The innermost
            // tid.x loop is the vectorizable one, so a 1-D block runs as before
            // (z/y single-trip) and a 2-D/3-D block runs the whole nest.
            llvm::BasicBlock* wEntry =
                llvm::BasicBlock::Create(ctx, "entry", wrapper);
            llvm::BasicBlock* zHead =
                llvm::BasicBlock::Create(ctx, "wi.z.head", wrapper);
            llvm::BasicBlock* yHead =
                llvm::BasicBlock::Create(ctx, "wi.y.head", wrapper);
            llvm::BasicBlock* wHead =
                llvm::BasicBlock::Create(ctx, "wi.head", wrapper);
            llvm::BasicBlock* wBody =
                llvm::BasicBlock::Create(ctx, "wi.body", wrapper);
            llvm::BasicBlock* yLatch =
                llvm::BasicBlock::Create(ctx, "wi.y.latch", wrapper);
            llvm::BasicBlock* zLatch =
                llvm::BasicBlock::Create(ctx, "wi.z.latch", wrapper);
            llvm::BasicBlock* wExit =
                llvm::BasicBlock::Create(ctx, "wi.exit", wrapper);
            llvm::Constant* zero = llvm::ConstantInt::get(i32, 0);
            llvm::Constant* one  = llvm::ConstantInt::get(i32, 1);

            b.SetInsertPoint(wEntry);
            b.CreateBr(zHead);

            b.SetInsertPoint(zHead);
            llvm::PHINode* tz = b.CreatePHI(i32, 2, "tid.z");
            tz->addIncoming(zero, wEntry);
            b.CreateCondBr(b.CreateICmpSLT(tz, ntidZ, "wi.z.cond"), yHead, wExit);

            b.SetInsertPoint(yHead);
            llvm::PHINode* ty = b.CreatePHI(i32, 2, "tid.y");
            ty->addIncoming(zero, zHead);
            b.CreateCondBr(b.CreateICmpSLT(ty, ntidY, "wi.y.cond"), wHead, zLatch);

            b.SetInsertPoint(wHead);
            llvm::PHINode* tid = b.CreatePHI(i32, 2, "tid.x");
            tid->addIncoming(zero, yHead);
            b.CreateCondBr(b.CreateICmpSLT(tid, ntidX, "wi.cond"), wBody, yLatch);

            b.SetInsertPoint(wBody);
            // A work-item loop that stays scalar (its body has a loop): mark each item's start for the
            // head-zeroing pass (CpuItemHeadZero.h). CAJETA_XPU_CPU_NO_WI_ZERO turns it off.
            if (std::getenv("CAJETA_XPU_CPU_NO_WI_ZERO") == nullptr && bodyHasLoop
                    && llvm::Triple(hostModule.getTargetTriple()).isX86()) {
                if (std::getenv("CAJETA_XPU_DEBUG_WI_ZERO"))
                    fprintf(stderr, "[xpu-cpu-wi-zero] %s\n", entryName.c_str());
                registerItemHeadZero();
                b.CreateCall(llvm::InlineAsm::get(llvm::FunctionType::get(voidTy, false), kItemHeadMarker, "",
                                                  /*hasSideEffects=*/true));
            }
            std::vector<llvm::Value*> kArgs;
            kArgs.reserve(total);
            for (unsigned i = 0; i < nReal; ++i) kArgs.push_back(wrapper->getArg(i));
            kArgs.push_back(tid);                     // tid.x
            kArgs.push_back(ty);                      // tid.y
            kArgs.push_back(tz);                      // tid.z
            kArgs.push_back(ctaidX); kArgs.push_back(ctaidY); kArgs.push_back(ctaidZ);
            kArgs.push_back(ntidX);  kArgs.push_back(ntidY);  kArgs.push_back(ntidZ);
            kArgs.push_back(nctaidX); kArgs.push_back(nctaidY); kArgs.push_back(nctaidZ);
            llvm::CallInst* kcall = b.CreateCall(linked, kArgs);
            tid->addIncoming(b.CreateAdd(tid, one, "tid.next"), wBody);
            llvm::UncondBrInst* latchBr = b.CreateBr(wHead);   // inner (x) back-edge

            b.SetInsertPoint(yLatch);
            ty->addIncoming(b.CreateAdd(ty, one, "tid.y.next"), yLatch);
            b.CreateBr(yHead);

            b.SetInsertPoint(zLatch);
            tz->addIncoming(b.CreateAdd(tz, one, "tid.z.next"), zLatch);
            b.CreateBr(zHead);

            b.SetInsertPoint(wExit);
            b.CreateRetVoid();

            // --- Wave-op SIMD setup ----------------------------------------
            // VFABI variants and the forced loop width W both go in BEFORE inlining.
            const unsigned waveW = cpuVectorWidthI32(hostTm.get(), *wrapper);
            bool waveKernel = false;
            if (waveW >= 2) {
                waveKernel = setupWaveVariants(*linked, hostModule, waveW);
                if (waveKernel) forceLoopVectorWidth(latchBr, waveW);
            }
            // The width the kernel is built at, for Group.laneBlockOf (see the
            // fission path's note).
            manifest.waveWidth = waveKernel ? waveW : 1u;
            if (auto attr = XpuKernelAttr::from(*method))
                checkWaveWidthBuilt(*attr, entryName, "cpu", *manifest.waveWidth);

            // Inline the kernel into the loop body, then mem2reg + LoopVectorize.
            llvm::InlineFunctionInfo ifi;
            llvm::InlineFunction(*kcall, ifi);
            inlineDeviceCallees(*wrapper);
            // A wave op that arrived from an inlined helper needs its variants
            // and the forced width as much as one the kernel named directly.
            if (waveW >= 2) {
                bool more = setupWaveVariants(*wrapper, hostModule, waveW);
                if (more && !waveKernel) {
                    waveKernel = true;
                    forceLoopVectorWidth(latchBr, waveW);
                }
            }

            // The width IS W in a vectorized wave kernel, so width() is rewritten
            // to the constant before vectorizing and folds cleanly.
            if (waveKernel) {
                rewriteWaveWidth(*wrapper, waveW);
                waveMaskAsData(*wrapper, hostModule, waveW);
                if (!std::getenv("CAJETA_XPU_CPU_EXP_PER_LANE") && routeWaveExp(*wrapper, hostModule, waveW)
                                && !std::getenv("CAJETA_XPU_CPU_EXP_PER_ARM"))
                            mergeArmExps(*wrapper, waveW);
                        if (!std::getenv("CAJETA_XPU_CPU_HALF_PER_LANE")) {
                            routeWaveHalfLoads(*wrapper, hostModule, waveW, {latchBr});
                            if (!std::getenv("CAJETA_XPU_CPU_HALF_QUAD_PER_LANE")) groupWaveHalfQuads(*wrapper, hostModule, waveW);
                        }
                if (getenv("CAJETA_XPU_DEBUG_WAVE"))
                    fprintf(stderr, "[wave-pre]\n");
                maybeDumpWaveWrapper(*wrapper, waveW);
            }

            // CAJETA_XPU_CPU_DUMP_PREOPT=<dir>: the module before vectorize,
            // on this path too (the fission path had it first).
            if (const char* dumpDir = std::getenv("CAJETA_XPU_CPU_DUMP_PREOPT")) {
                std::error_code ec;
                llvm::raw_fd_ostream os(
                    std::string(dumpDir) + "/" + wrapper->getName().str()
                        + ".preopt.ll", ec);
                if (!ec) hostModule.print(os, nullptr);
            }
            if (!waveKernel) tagWorkItemLoop(latchBr, cpuVectorizeDisabled());
            {
                unsigned wiLoops = 0;
                bool wiNested = false, wiVectorCode = false;
                countWorkItemLoops(*wrapper, &wiLoops, &wiNested, &wiVectorCode);
                std::unique_ptr<llvm::DiagnosticHandler> saved = ctx.getDiagnosticHandler();
                const bool dbg = getenv("CAJETA_XPU_DEBUG_WAVE") && waveKernel;
                auto recOwned = std::make_unique<WorkItemVectorizeRecorder>();
                WorkItemVectorizeRecorder* rec = recOwned.get();
                rec->print = dbg;
                rec->next = saved.get();
                ctx.setDiagnosticHandler(std::move(recOwned));
                if (dbg) fprintf(stderr, "[wave-remarks] %s\n", entryName.c_str());
                if (waveKernel) markWaveCallsConvergent(*wrapper);
                if (waveKernel) hoistAcquireFencesOutOfWorkItemLoops(*wrapper);
                    if (waveKernel || workItemsAreUnordered(*method)) markWorkItemLoopsParallel(*wrapper, !waveKernel);
                wavePre = waveOpCallCount(*wrapper);
                {
                    const unsigned instrs = wrapper->getInstructionCount();
                    unsigned wiBlocks = 0;
                    const unsigned wi = workItemLoopInstructionCount(*wrapper, &wiBlocks);
                    if (cpuVectorizeTraced())
                        fprintf(stderr, "[vectorize-begin] %s instrs=%u wi=%u blocks=%u wave=%d\n",
                                entryName.c_str(), instrs, wi, wiBlocks, waveKernel ? 1 : 0);
                    const auto t0 = std::chrono::steady_clock::now();
                    vectorizeUnderDeadline(*wrapper, hostTm.get(), waveKernel, entryName, ntidX, ownArrayProof(method, nReal, shownBuffers));
                        restoreScalarExp(*wrapper);
                        restoreScalarHalfQuads(*wrapper);
                        restoreScalarHalf(*wrapper);
                    if (cpuVectorizeTraced()) {
                        const double ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0).count();
                        fprintf(stderr, "[vectorize] %s instrs=%u wi=%u wave=%d ms=%.1f\n",
                                entryName.c_str(), instrs, wi, waveKernel ? 1 : 0, ms);
                    }
                }
                if (!waveKernel) reportScalarWorkItemLoops(entryName, wiLoops, wiNested, wiVectorCode, rec);
                manifest.vectorWidth = cpuVectorizeDisabled() && !waveKernel
                    ? 1u : vectorizedWidth(rec, wiLoops, waveKernel ? waveW : 0);
                ctx.setDiagnosticHandler(std::move(saved));
            }

            // Fold the substituted variant calls in; no inliner runs at -O0.
            if (waveKernel) {
                std::string op;
                if (!cpuVectorizeDisabled() && wavePre > 0
                        && waveOpCallCount(*wrapper) == 0) {
                    reportUnloweredKernel(*method, entryName, "cpu",
                                          "every wave op was optimized away before it was "
                                          "widened (a workgroup-uniform value carrying a wave "
                                          "result is re-read by each work-item of the region, "
                                          "so the region's work is dead), which would answer "
                                          "the width-1 identity");
                    wrapper->eraseFromParent();
                    if (linked->use_empty()) linked->eraseFromParent();
                    continue;                         // host-stub fallback
                }
                if (!cpuVectorizeDisabled() && waveOpLeftScalar(*wrapper, &op)) {
                    reportUnloweredKernel(*method, entryName, "cpu",
                                          op + " was left scalar (the work-item loop did not "
                                          "vectorize at the wave width " + std::to_string(waveW)
                                          + "), which would run the wave op with width-1 semantics");
                    wrapper->eraseFromParent();
                    if (linked->use_empty()) linked->eraseFromParent();
                    continue;                         // host-stub fallback
                }
                foldWaveVariants(*wrapper);
                maybeDumpWaveWrapper(*wrapper, waveW);
            }
            }   // end of the barrier-free single-loop wrapper build

            // Every access to a buffer and to the kernel's own shared and local arrays is checked where array
            // indexes are (open-defects D-22), after the block is vectorized. To measure against:
            // CAJETA_XPU_CPU_NO_CHECKS leaves all of them out, CAJETA_XPU_CPU_NO_OWN_CHECKS the kernel's own.
            {
                BoundsCheck mode = BoundsCheck::On;
                if (auto owner = method->getModule()) mode = owner->getFlags().bounds;
                if (mode != BoundsCheck::Off && !std::getenv("CAJETA_XPU_CPU_NO_CHECKS")) {
                    stateExtents(*wrapper, method);
                    for (unsigned k : shownBuffers) wrapper->addFnAttr("cajeta.xpu.extent.shown." + std::to_string(k));
                    settleFunction(*wrapper, hostTm.get());
                    uint64_t arrayArgs = 0, wordArgs = 0;
                    {
                        auto kinds = collectKernelParamInfo(method, ctx, hostModule.getDataLayout());
                        for (size_t i = 0; i < kinds.size() && i < 64; ++i) {
                            if (kinds[i].kind == KernelParamInfo::BufferArray) arrayArgs |= uint64_t(1) << i;
                            if (kinds[i].kind == KernelParamInfo::AccelStruct) wordArgs |= uint64_t(1) << i;
                        }
                    }
                    unsigned loose = checkBufferAccesses(*wrapper, nReal, nReal + 3, mostItemsOf(*method),
                                                         mode == BoundsCheck::Trap,
                                                         std::getenv("CAJETA_XPU_CPU_NO_OWN_CHECKS") == nullptr,
                                                         arrayArgs, wordArgs);
                    // A block left with no check has nothing to prove before its loops, and is built as it stands.
                    if (mode == BoundsCheck::Trap || holdsChecks(*wrapper)) proveBlockBounds(*wrapper, hostTm.get());
                    for (auto& [param, n] : unstatedBuffers(method, ctx, checksLeftInLoops(*wrapper), manifest.target))
                        manifest.unstated.push_back({param, n});
                    if (loose)
                        fprintf(stderr, "cajeta: warning: [xpu-kernel-unchecked] %s: %u memory access%s on the cpu rest%s on "
                                "nothing whose size is known here and cannot be bounds-checked; a launch that reaches "
                                "one is refused (CAJETA_XPU_CPU_BOUNDS_NOTE=1 prints each)\n",
                                entryName.c_str(), loose, loose == 1 ? "" : "es", loose == 1 ? "s" : "");
                }
            }
            if (!xpu::xpuFault("unsealed-block-loops")) sealLoops(*wrapper);
            // --- Uniform launcher thunk → the per-block wrapper -------------
            // void __cajeta_xpu_cpu_launch.<name>(ptr argv, ptr coord), called ONCE PER
            // BLOCK: of coord's 12 i32s it takes ctaid[3..5], ntid[6..8], nctaid[9..11].
            // Weak ODR, like the kernel and its block wrapper: a kernel instantiated in a
            // library and again in a consumer that inlines it is one definition.
            llvm::FunctionType* thunkTy =
                llvm::FunctionType::get(voidTy, {ptrTy, ptrTy}, false);
            llvm::Function* thunk = llvm::Function::Create(
                thunkTy, llvm::GlobalValue::WeakODRLinkage,
                "__cajeta_xpu_cpu_launch." + symSuffix(method) + lvl, hostModule);
            stampLevel(thunk);
            thunk->getArg(0)->setName("argv");
            thunk->getArg(1)->setName("coord");
            llvm::Value* argvArg = thunk->getArg(0);
            llvm::Value* coordArg = thunk->getArg(1);

            // A bindless Buffer<T>[] param passes the [count, h…] slot POINTER.
            auto pinfo = collectKernelParamInfo(method, ctx,
                                                hostModule.getDataLayout());
            llvm::BasicBlock* tb = llvm::BasicBlock::Create(ctx, "entry", thunk);
            b.SetInsertPoint(tb);
            std::vector<llvm::Value*> callArgs;
            callArgs.reserve(nReal + kNumBlockCoordParams);
            for (unsigned i = 0; i < nReal; ++i) {
                llvm::Value* slotPtr = b.CreateInBoundsGEP(
                    ptrTy, argvArg, llvm::ConstantInt::get(i64, i), "argv.slot");
                llvm::Value* slot = b.CreateLoad(ptrTy, slotPtr, "argv.ptr");
                if (i < pinfo.size() &&
                    pinfo[i].kind == KernelParamInfo::BufferArray) {
                    // argv[i] already points at [i64 count, i64 h0 …].
                    callArgs.push_back(slot);
                } else {
                    callArgs.push_back(
                        b.CreateLoad(kfnTy->getParamType(i), slot, "arg"));
                }
            }
            for (unsigned j = 3; j < kNumCoordParams; ++j) {   // ctaid+ntid+nctaid xyz
                llvm::Value* cPtr = b.CreateInBoundsGEP(
                    i32, coordArg, llvm::ConstantInt::get(i64, j), "coord.slot");
                callArgs.push_back(b.CreateLoad(i32, cPtr, "coord.val"));
            }
            // coord[12]: the dynamic shared-memory byte count, the trailing param.
            llvm::Value* dynPtr = b.CreateInBoundsGEP(
                i32, coordArg, llvm::ConstantInt::get(i64, kNumCoordParams),
                "coord.dyn.slot");
            callArgs.push_back(b.CreateLoad(i32, dynPtr, "coord.dyn"));
            b.CreateCall(wrapper, callArgs);
            b.CreateRetVoid();

            // ctor: __cajeta_xpu_register_cpu_kernel(entryName, &launchThunk)
            llvm::FunctionType* ctorTy = llvm::FunctionType::get(voidTy, false);
            llvm::Function* ctor = llvm::Function::Create(
                ctorTy, llvm::GlobalValue::InternalLinkage,
                "__cajeta_xpu_cpu_reg_ctor." + symSuffix(method) + lvl, hostModule);
            llvm::BasicBlock* bb = llvm::BasicBlock::Create(ctx, "entry", ctor);
            b.SetInsertPoint(bb);
            llvm::Value* nameStr =
                b.CreateGlobalString(entryName, "xpu.cpu.kname." + entryName + lvl);
            if (leveled) {
                b.CreateCall(regAtFn, {nameStr,
                    llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), levelIndex), thunk});
            } else {
                b.CreateCall(regFn, {nameStr, thunk});
            }
            // The parameter kinds and sizes, as nvptx, amdgpu and vulkan
            // register them. The cpu launch reads none of it; the launch
            // recorder (CAJETA_XPU_RECORD) needs it to tell a buffer argument
            // from a scalar.
            {
                std::vector<KernelParamInfo> info =
                    collectKernelParamInfo(method, ctx, hostModule.getDataLayout());
                if (!info.empty()) {
                    std::vector<uint8_t> kinds;
                    std::vector<uint32_t> sizes;
                    for (auto& pi : info) {
                        kinds.push_back(pi.kind);
                        sizes.push_back(pi.byteSize);
                    }
                    llvm::Constant* kindInit = llvm::ConstantDataArray::get(
                        ctx, llvm::ArrayRef<uint8_t>(kinds.data(), kinds.size()));
                    auto* kindGV = new llvm::GlobalVariable(
                        hostModule, kindInit->getType(), /*isConstant=*/true,
                        llvm::GlobalValue::PrivateLinkage, kindInit,
                        "xpu.cpu.kpkind." + entryName);
                    llvm::Constant* szInit = llvm::ConstantDataArray::get(
                        ctx, llvm::ArrayRef<uint32_t>(sizes.data(), sizes.size()));
                    auto* szGV = new llvm::GlobalVariable(
                        hostModule, szInit->getType(), /*isConstant=*/true,
                        llvm::GlobalValue::PrivateLinkage, szInit,
                        "xpu.cpu.kpsz." + entryName);
                    llvm::Type* i32Ty = llvm::Type::getInt32Ty(ctx);
                    llvm::PointerType* ptrTy = llvm::PointerType::get(ctx, 0);
                    llvm::FunctionCallee kpFn = hostModule.getOrInsertFunction(
                        "__cajeta_xpu_register_kernel_params",
                        llvm::FunctionType::get(voidTy, {ptrTy, i32Ty, ptrTy, ptrTy}, false));
                    b.CreateCall(kpFn, {nameStr,
                                        llvm::ConstantInt::get(i32Ty, (uint32_t) info.size()),
                                        kindGV, szGV});
                }
            }
            // The host wave these kernels were BUILT at, so Device.waveSize()
            // answers the compiler's width rather than a fresh CPUID read.
            // They differ on an AVX-512 part tuned to prefer 256-bit vectors
            // (compiled 8, CPUID 16), and a launcher sizing geometry from the
            // runtime would map rows onto a wave that does not exist.
            if (hostW > 0 && leveled) {
                b.CreateCall(setWaveAtFn,
                             {llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), levelIndex),
                              llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), hostW)});
            } else if (hostW > 0) {
                b.CreateCall(setWaveFn,
                             {llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), hostW)});
            }
            applyCost(manifest, method);
            // A leveled copy registers under its level, so the resolved copy's manifest is found.
            emitManifestRegistration(hostModule, b, nameStr, /*CAJ_XPU_CPU=*/3,
                                     leveled ? level : "", manifest);
            b.CreateRetVoid();

            llvm::appendToGlobalCtors(hostModule, ctor, /*priority=*/65535);
            if (manifests) manifests->push_back(manifest);
            noteKernelLowered(*method, entryName, "cpu");
            ++emitted;
        }
        }
        return emitted;
    }

} // namespace cpu
} // namespace xpu
} // namespace cajeta
