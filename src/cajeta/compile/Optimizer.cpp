// Optimization pipeline helpers - see header.
#include "Optimizer.h"
#include "LoopBoundsProof.h"

#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/IntrinsicsX86.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/PassTimingInfo.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/StandardInstrumentations.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/CodeGen/TargetLowering.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/CodeGenTypes/MachineValueType.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/SubtargetFeature.h"
#include "llvm/TargetParser/Triple.h"

#include "llvm/Transforms/IPO/AlwaysInliner.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/LICM.h"
#include "llvm/Transforms/Scalar/LoopPassManager.h"
#include "llvm/Transforms/Scalar/LoopRotation.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/Scalar/SROA.h"
#include "llvm/Transforms/Scalar/ADCE.h"
#include "llvm/Transforms/Scalar/Scalarizer.h"
#include "llvm/Transforms/Utils/LCSSA.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/IR/Dominators.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/ADT/DepthFirstIterator.h"
#include "cajeta/xpu/core/DeclarationCheck.h"
#include "llvm/Transforms/Utils/Mem2Reg.h"
#include "llvm/Transforms/Vectorize/LoopVectorizationLegality.h"
#include "llvm/Transforms/Vectorize/LoopVectorize.h"
#include "llvm/Transforms/Vectorize/SLPVectorizer.h"

#include "llvm/Support/CommandLine.h"

#include <cstdio>
#include <cstdlib>
#include <memory>

namespace cajeta {

namespace {

// PARKED probe: forces LLVM's IPSCCP function specialization, which devirtualizes a constant
// non-capturing closure argument. Unused - call it at the top of optimizeModule() (non-LTO
// only) to re-enable; ThinLTO runs funcspec in the ld.lld backend, where it does not fire.
[[maybe_unused]] void tuneFunctionSpecialization() {
    static bool done = false;
    if (done) return;
    done = true;
    auto& opts = llvm::cl::getRegisteredOptions();
    auto setBool = [&](const char* name, bool v) {
        auto it = opts.find(name);
        if (it != opts.end())
            static_cast<llvm::cl::opt<bool>*>(it->second)->setValue(v);
    };
    auto setUInt = [&](const char* name, unsigned v) {
        auto it = opts.find(name);
        if (it != opts.end())
            static_cast<llvm::cl::opt<unsigned>*>(it->second)->setValue(v);
    };
    setBool("force-specialization", true);
    setBool("funcspec-for-literal-constant", true);
    setUInt("funcspec-min-function-size", 1);
    setUInt("funcspec-max-clones", 8);
}

// LoopVectorize must not SPECULATE a unit stride for a wave kernel. LAA
// versions a loop on "stride == 1" for an index `tid * n` with `n` a runtime
// value, and the loop it leaves for every other `n` is the scalar twin,
// where a wave op is its width-1 stub. Off, the access is a gather. The
// switch is a process-global cl::opt, so it is scoped to the wrapper
// pipeline and the host's own code keeps LLVM's default.
struct ScopedNoUnitStrideSpeculation {
    llvm::cl::opt<bool>* opt = nullptr;
    bool was = true;
    ScopedNoUnitStrideSpeculation() {
        auto& opts = llvm::cl::getRegisteredOptions();
        auto it = opts.find("laa-speculate-unit-stride");
        if (it == opts.end()) return;
        opt = static_cast<llvm::cl::opt<bool>*>(it->second);
        was = opt->getValue();
        opt->setValue(false);
    }
    ~ScopedNoUnitStrideSpeculation() { if (opt) opt->setValue(was); }
};

// Holds LoopVectorize to fixed-width vectors while a kernel block is vectorized: its wave width and
// its access checks count lanes when the kernel is built. Scoped like the switch above.
struct ScopedFixedWidthVectors {
    using Kind = llvm::LoopVectorizeHints::ScalableForceKind;
    llvm::cl::opt<Kind>* opt = nullptr;
    Kind was = llvm::LoopVectorizeHints::SK_Unspecified;
    ScopedFixedWidthVectors() {
        auto& opts = llvm::cl::getRegisteredOptions();
        auto it = opts.find("scalable-vectorization");
        if (it == opts.end()) return;
        opt = static_cast<llvm::cl::opt<Kind>*>(it->second);
        was = opt->getValue();
        opt->setValue(llvm::LoopVectorizeHints::SK_FixedWidthOnly);
    }
    ~ScopedFixedWidthVectors() { if (opt) opt->setValue(was); }
};

// Blind the stride analysis to a power-of-two mask on a loop-varying value.
//
// ScalarEvolution reads `x & 15` and `x % 16` as `zext i4 (trunc x)`, and
// when `x` is the work-item induction variable LoopVectorize converts that to
// an affine recurrence under the PREDICATE that the truncation never wraps
// over the loop, which is "block <= 16". The predicate is added by the cost
// model's consecutive-pointer analysis, past the legality threshold, and it
// cannot be refused by option. It becomes a runtime check that sends every
// launch it fails to the scalar twin of the loop, where a wave shuffle is the
// identity and a wave reduce is its own input: `(x & 7) * 4` answered 2 for
// 929, `x & 31` at a two-wave block the same, and fromWords of words loaded
// from a buffer read each lane's own A element for every k (measured
// 2026-10-05, xpu-kernel-independence 4.1.2.4). The same mask written as
// `x - ((x >> k) << k)` is an add of a recurrence and a udiv, which the
// predicate rewriter cannot make affine, so the access is a gather: the right
// answer, with no twin. InstCombine folds the spelling straight back, which
// is why this runs after the last InstCombine before LoopVectorize.
// CAJETA_XPU_CPU_DUMP_PRELV=<dir>: the wrapper exactly as LoopVectorize sees
// it, after every pass of this pipeline that runs before it. The PREOPT dump
// is the module before the pipeline, and an opt replay of the pipeline over it
// is an approximation (two of its passes are the compiler's own, and the LAA
// option scope below is not an opt flag), so a question about what the
// vectorizer saw is answered here, not there (xpu-kernel-adaptor 4.2.1.10).
struct DumpBeforeLoopVectorizePass : llvm::PassInfoMixin<DumpBeforeLoopVectorizePass> {
    std::string dir;
    explicit DumpBeforeLoopVectorizePass(std::string d) : dir(std::move(d)) {}
    llvm::PreservedAnalyses run(llvm::Function& f, llvm::FunctionAnalysisManager&) {
        std::error_code ec;
        llvm::raw_fd_ostream os(dir + "/" + f.getName().str() + ".prelv.ll", ec);
        if (!ec) f.getParent()->print(os, nullptr);
        return llvm::PreservedAnalyses::all();
    }
};

// The caller's own step on the scalar function, just before its loops are vectorized.
struct BeforeLoopsPass : llvm::PassInfoMixin<BeforeLoopsPass> {
    std::function<void(llvm::Function&)> step;
    explicit BeforeLoopsPass(std::function<void(llvm::Function&)> s) : step(std::move(s)) {}
    llvm::PreservedAnalyses run(llvm::Function& f, llvm::FunctionAnalysisManager&) {
        step(f);
        return llvm::PreservedAnalyses::none();
    }
};

// Re-stamp the parallel access groups of the work-item loops.
//
// CpuRegistration tags every memory access of a work-item loop with one
// access group and lists the group in the loop's llvm.loop.parallel_accesses
// (markWorkItemLoopsParallel): that is what lets LoopVectorize widen a forced
// loop whose buffer addresses are not affine in the work-item without
// runtime alias checks. The passes between that stamp and LoopVectorize can
// create a new access from tagged ones and drop the tag: InstCombine merges a
// store issued on two arms of an `if` into one store of a PHI
// (mergeStoreIntoSuccessor), and the merged store carries no access group.
// One untagged access makes Loop::isAnnotatedParallel() false for the whole
// loop, LoopAccessAnalysis then checks every store against every load, the
// epilogue's `y[row] = tot` against `tot + bias[row]` has no computable
// bounds ("cannot identify array bounds"), and the wave reduce in that loop
// is left scalar. The three fused qkv kernels of cajeta-llm were declined on
// cpu by exactly this, and only when the kernel also held a Vector value,
// because the InstCombine rounds that merge the store run only then
// (xpu-kernel-adaptor 4.2.1.10, measured 2026-10-09 on
// CAJETA_XPU_CPU_DUMP_PRELV: one untagged store among 49, none without the
// prefix). The loops are parallel by construction, an access derived from
// tagged accesses is as independent across work-items as they were, so the
// tag is put back on whatever lacks it, right before the vectorizer.
struct RestampParallelAccessGroupsPass
    : llvm::PassInfoMixin<RestampParallelAccessGroupsPass> {
    static llvm::MDNode* parallelGroups(llvm::Loop* L) {
        llvm::MDNode* id = L->getLoopID();
        if (!id) return nullptr;
        for (unsigned i = 1; i < id->getNumOperands(); ++i) {
            auto* md = llvm::dyn_cast<llvm::MDNode>(id->getOperand(i));
            if (!md || md->getNumOperands() < 2) continue;
            auto* name = llvm::dyn_cast<llvm::MDString>(md->getOperand(0));
            if (name && name->getString() == "llvm.loop.parallel_accesses") return md;
        }
        return nullptr;
    }
    static bool hasGroup(llvm::MDNode* existing, llvm::MDNode* group) {
        if (!existing) return false;
        if (existing == group) return true;
        for (const llvm::MDOperand& op : existing->operands())
            if (op.get() == group) return true;
        return false;
    }
    llvm::PreservedAnalyses run(llvm::Function& f, llvm::FunctionAnalysisManager& am) {
        llvm::LLVMContext& ctx = f.getContext();
        llvm::LoopInfo& li = am.getResult<llvm::LoopAnalysis>(f);
        for (llvm::Loop* top : li)
            for (llvm::Loop* L : llvm::depth_first(top)) {
                llvm::MDNode* pa = parallelGroups(L);
                if (!pa) continue;
                for (unsigned gi = 1; gi < pa->getNumOperands(); ++gi) {
                    auto* group = llvm::dyn_cast<llvm::MDNode>(pa->getOperand(gi));
                    if (!group) continue;
                    for (llvm::BasicBlock* bb : L->blocks())
                        for (llvm::Instruction& in : *bb) {
                            if (!in.mayReadOrWriteMemory()) continue;
                            if (auto* c = llvm::dyn_cast<llvm::CallBase>(&in))
                                if (!c->getCalledFunction()
                                        || !(c->getCalledFunction()->isIntrinsic()
                                             || c->getCalledFunction()->hasFnAttribute("cajeta.xpu.lane-read")))
                                    continue;       // an opaque call keeps its own effects
                            llvm::MDNode* have =
                                in.getMetadata(llvm::LLVMContext::MD_access_group);
                            if (hasGroup(have, group)) continue;
                            if (!have) {
                                in.setMetadata(llvm::LLVMContext::MD_access_group, group);
                                continue;
                            }
                            // A list of groups, or one group: add this one.
                            llvm::SmallVector<llvm::Metadata*, 4> list;
                            if (have->getNumOperands() == 0) list.push_back(have);
                            else for (const llvm::MDOperand& op : have->operands())
                                list.push_back(op.get());
                            list.push_back(group);
                            in.setMetadata(llvm::LLVMContext::MD_access_group,
                                           llvm::MDNode::get(ctx, list));
                        }
                }
            }
        return llvm::PreservedAnalyses::all();
    }
};

struct BlindLaneMasksPass : llvm::PassInfoMixin<BlindLaneMasksPass> {
    llvm::PreservedAnalyses run(llvm::Function& f, llvm::FunctionAnalysisManager&) {
        llvm::SmallVector<llvm::BinaryOperator*, 16> masks;
        for (auto& bb : f)
            for (auto& in : bb) {
                auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(&in);
                if (!bo || !bo->getType()->isIntegerTy()) continue;
                auto* c = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1));
                if (!c || !llvm::isa<llvm::Instruction>(bo->getOperand(0))) continue;
                const llvm::APInt& v = c->getValue();
                if (bo->getOpcode() == llvm::Instruction::And) {
                    if (v.isMask() && !v.isZero() && v.countr_one() < v.getBitWidth())
                        masks.push_back(bo);
                } else if (bo->getOpcode() == llvm::Instruction::URem) {
                    if (v.isPowerOf2() && v.logBase2() >= 1) masks.push_back(bo);
                }
            }
        for (auto* bo : masks) {
            auto* c = llvm::cast<llvm::ConstantInt>(bo->getOperand(1));
            const llvm::APInt& v = c->getValue();
            unsigned k = bo->getOpcode() == llvm::Instruction::And ? v.countr_one()
                                                                   : v.logBase2();
            llvm::IRBuilder<> b(bo);
            llvm::Value* x = bo->getOperand(0);
            llvm::Value* hi = b.CreateShl(b.CreateLShr(x, k), k, "lane.hi");
            llvm::Value* lo = b.CreateSub(x, hi, "lane.lo");
            bo->replaceAllUsesWith(lo);
            bo->eraseFromParent();
        }
        return masks.empty() ? llvm::PreservedAnalyses::all()
                             : llvm::PreservedAnalyses::none();
    }
};

// The scalar twin of a widened work-item loop never runs in a wave kernel.
//
// LoopVectorize leaves a scalar copy of every loop it widens, for the
// remainder when the trip count is not a multiple of the width and for every
// launch a runtime check it added turns away. In a wave kernel that copy
// runs the wave ops as their width-1 stubs, which is a wrong answer with no
// diagnostic. After widening, the twin's preheader becomes a call to the
// runtime's `__cajeta_xpu_cpu_scalar_twin(kernel)` and a return from the
// block: the launcher counts it, refuses the launch by name, and
// Device.checkLaunch raises. The twin is then unreachable and deleted.
struct RetireScalarTwinsPass : llvm::PassInfoMixin<RetireScalarTwinsPass> {
    std::string kernelName;
    llvm::Value* blockX;
    RetireScalarTwinsPass(llvm::StringRef name, llvm::Value* blockX)
        : kernelName(name.str()), blockX(blockX) {}
    llvm::PreservedAnalyses run(llvm::Function& f, llvm::FunctionAnalysisManager& am);
};

llvm::PreservedAnalyses RetireScalarTwinsPass::run(llvm::Function& f,
                                                   llvm::FunctionAnalysisManager& am) {
    llvm::LoopInfo& li = am.getResult<llvm::LoopAnalysis>(f);
    auto hasHint = [](llvm::Loop* L, llvm::StringRef hint) {
        llvm::MDNode* id = L->getLoopID();
        if (!id) return false;
        for (unsigned i = 1; i < id->getNumOperands(); ++i)
            if (auto* md = llvm::dyn_cast<llvm::MDNode>(id->getOperand(i)))
                if (md->getNumOperands() > 0)
                    if (auto* str = llvm::dyn_cast<llvm::MDString>(md->getOperand(0)))
                        if (str->getString() == hint) return true;
        return false;
    };
    llvm::SmallVector<llvm::Loop*, 4> twins;
    for (llvm::Loop* top : li)
        for (llvm::Loop* L : llvm::depth_first(top)) {
            if (!hasHint(L, "cajeta.xpu.wi") || !hasHint(L, "llvm.loop.isvectorized"))
                continue;
            llvm::BasicBlock* h = L->getHeader();
            if (h->hasName() && h->getName().starts_with("vector.body")) continue;
            // A twin with no wave op in it is ordinary scalar code and stays:
            // a barrier region that only loops over a row has a right answer
            // at width 1, for a block of any size.
            bool wave = false;
            for (llvm::BasicBlock* bb : L->blocks())
                for (auto& in : *bb)
                    if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                        if (auto* cf = c->getCalledFunction())
                            if (cf->getName().starts_with("__cajeta_xpu_wave_")
                                && cf->getName() != "__cajeta_xpu_wave_width")
                                wave = true;
            if (wave) twins.push_back(L);
        }
    if (twins.empty()) return llvm::PreservedAnalyses::all();
    llvm::Module& m = *f.getParent();
    llvm::LLVMContext& ctx = f.getContext();
    llvm::FunctionCallee hook = m.getOrInsertFunction(
        "__cajeta_xpu_cpu_scalar_twin",
        llvm::FunctionType::get(llvm::Type::getVoidTy(ctx),
                                {llvm::PointerType::get(ctx, 0)}, false));
    unsigned retired = 0;
    for (llvm::Loop* L : twins) {
        llvm::BasicBlock* pre = L->getLoopPreheader();
        if (!pre) continue;
        // The refusal block: the hook, then out of the wrapper.
        auto* refuse = llvm::BasicBlock::Create(ctx, "wi.twin.refused", &f);
        {
            llvm::IRBuilder<> b(refuse);
            b.CreateCall(hook, {b.CreateGlobalString(kernelName, "cajeta.twin.kernel")});
            if (f.getReturnType()->isVoidTy()) b.CreateRetVoid();
            else b.CreateUnreachable();
        }
        llvm::Instruction* term = pre->getTerminator();
        llvm::IRBuilder<> b(term);
        if (blockX) {
            // A block of one work-item along x is a one-lane wave, and every
            // wave op on one lane IS its width-1 stub: a reduce is its input,
            // a shuffle its own value, a ballot one bit. That twin may run.
            // Any wider block that reaches the twin is a partial wave or a
            // failed runtime check, and is refused.
            llvm::Value* one = b.CreateICmpEQ(
                blockX, llvm::ConstantInt::get(blockX->getType(), 1), "wi.one.lane");
            b.CreateCondBr(one, L->getHeader(), refuse);
        } else {
            b.CreateBr(refuse);
        }
        term->eraseFromParent();
        ++retired;
    }
    if (!retired) return llvm::PreservedAnalyses::all();
    llvm::removeUnreachableBlocks(f);
    return llvm::PreservedAnalyses::none();
}

// Does `f` hold a fixed-vector value anywhere? The scalarize prefix has
// nothing to do when it does not, and running it anyway is not free: the
// InstCombine it used to carry after mem2reg made LoopVectorize PREDICATE and
// scalarize the wave call in a barrier kernel that had no vector value at all
// (XpuCpuBarrierExecTests.waveReduceWithBarrierBlockSum answered 3968 instead
// of 32640 -- one lane per wave, the width-1 identity, measured 2026-09-25).
// Scope is the cheapest correctness margin available here: a kernel with
// nothing to scalarize sees the pipeline it saw before.
bool holdsVectorValue(llvm::Function& f) {
    for (auto& bb : f)
        for (auto& in : bb) {
            if (in.getType()->isVectorTy()) return true;
            for (llvm::Value* op : in.operands())
                if (op->getType()->isVectorTy()) return true;
        }
    return false;
}

// Is `in` a compare of a lane read out of a vector?
bool comparesALane(llvm::Instruction& in) {
    return llvm::isa<llvm::FCmpInst>(in) && !in.getType()->isVectorTy()
           && llvm::any_of(in.operands(), [](llvm::Value* op) { return llvm::isa<llvm::ExtractElementInst>(op); });
}

// Does `in` put a chosen value beside another chosen value? A splat repeats one.
bool putsChosenLanes(llvm::Instruction& in) {
    auto chosen = [](llvm::Value* v) { return llvm::isa<llvm::PHINode>(v) || llvm::isa<llvm::SelectInst>(v); };
    auto* put = llvm::dyn_cast<llvm::InsertElementInst>(&in);
    auto* beside = put ? llvm::dyn_cast<llvm::InsertElementInst>(put->getOperand(0)) : nullptr;
    return beside && chosen(put->getOperand(1)) && chosen(beside->getOperand(1))
           && put->getOperand(1) != beside->getOperand(1);
}

// Does `f` compute on lanes read out of a vector and put a result back into one lane of
// another, or compare them and put what they chose side by side? Reading lanes out to
// store, to broadcast or to choose one number does not count.
bool computesLaneByLane(llvm::Function& f) {
    auto arithmetic = [](llvm::Value* v) {
        auto* in = llvm::dyn_cast<llvm::Instruction>(v);
        return in && !in->getType()->isVectorTy()
               && (llvm::isa<llvm::BinaryOperator>(in) || llvm::isa<llvm::IntrinsicInst>(in));
    };
    if (llvm::any_of(llvm::instructions(f), comparesALane) && llvm::any_of(llvm::instructions(f), putsChosenLanes))
        return true;
    for (auto& in : llvm::instructions(f)) {
        if (!arithmetic(&in)) continue;
        if (llvm::none_of(in.operands(), [](llvm::Value* op) { return llvm::isa<llvm::ExtractElementInst>(op); }))
            continue;
        llvm::InsertElementInst* put = nullptr;
        unsigned puts = 0;
        for (llvm::User* u : in.users())
            if (auto* i = llvm::dyn_cast<llvm::InsertElementInst>(u)) { put = i; ++puts; }
        if (puts != 1) continue;
        const bool broadcast = llvm::any_of(put->users(), [](llvm::User* u) {
            auto* sh = llvm::dyn_cast<llvm::ShuffleVectorInst>(u);
            return sh && sh->isZeroEltSplat();
        });
        if (!broadcast) return true;
    }
    return false;
}

// Lower the two scalar<->vector bitcast idioms cajeta's kernel lowering emits
// for `Vector.asWords` / `Vector.asBytes` and for `dotAccum`'s per-lane seam.
//
// The Scalarizer breaks ELEMENTWISE vector ops into lanes, but a bitcast
// between a small integer vector and an integer of the same width is not
// elementwise, so it survives -- and one surviving `<4 x i8>` value is all
// LoopVectorize needs to refuse the whole work-item loop ("instruction return
// type cannot be vectorized"). Measured 2026-09-25: after two Scalarizer plus
// InstCombine rounds the q4k quant shape still carried 80 vector-typed
// instructions in its wrapper, every one of them from these two idioms.
//
// Both rewrites are the little-endian identity, so they are guarded on the
// DataLayout rather than assumed:
//   extractelement (bitcast iN %x to <K x iM>), C   ->  trunc (lshr %x, M*C)
//   bitcast (insertelement chain) to iN             ->  or of shl of zext
// A lane the insertelement chain never sets reads poison or zero from the
// chain's base, and 0 refines both.
bool lowerSmallVectorCasts(llvm::Function& f) {
    const llvm::DataLayout& dl = f.getParent()->getDataLayout();
    if (!dl.isLittleEndian()) return false;
    bool changed = false;
    llvm::SmallVector<llvm::BitCastInst*, 32> work;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* bc = llvm::dyn_cast<llvm::BitCastInst>(&in))
                work.push_back(bc);
    for (llvm::BitCastInst* bc : work) {
        llvm::Type* srcTy = bc->getSrcTy();
        llvm::Type* dstTy = bc->getDestTy();

        // iN -> <K x iM>, read back only by constant-index extractelement.
        if (srcTy->isIntegerTy()) {
            auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(dstTy);
            if (!vt || !vt->getElementType()->isIntegerTy()) continue;
            llvm::SmallVector<llvm::ExtractElementInst*, 8> reads;
            bool ok = !bc->use_empty();
            for (llvm::User* u : bc->users()) {
                auto* ee = llvm::dyn_cast<llvm::ExtractElementInst>(u);
                if (!ee || !llvm::isa<llvm::ConstantInt>(ee->getIndexOperand())) {
                    ok = false; break;
                }
                reads.push_back(ee);
            }
            if (!ok) continue;
            const unsigned m = vt->getElementType()->getIntegerBitWidth();
            llvm::Value* whole = bc->getOperand(0);
            for (llvm::ExtractElementInst* ee : reads) {
                const uint64_t idx = llvm::cast<llvm::ConstantInt>(
                    ee->getIndexOperand())->getZExtValue();
                llvm::IRBuilder<> b(ee);
                llvm::Value* v = whole;
                if (idx)
                    v = b.CreateLShr(v, llvm::ConstantInt::get(srcTy, idx * m));
                ee->replaceAllUsesWith(b.CreateTrunc(v, vt->getElementType()));
                ee->eraseFromParent();
            }
            bc->eraseFromParent();
            changed = true;
            continue;
        }

        // <K x iM> -> iN, built by an insertelement chain off poison/zero.
        auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(srcTy);
        if (!vt || !vt->getElementType()->isIntegerTy() || !dstTy->isIntegerTy())
            continue;
        const unsigned k = vt->getNumElements();
        const unsigned m = vt->getElementType()->getIntegerBitWidth();
        llvm::SmallVector<llvm::Value*, 8> lanes(k, nullptr);
        llvm::Value* cur = bc->getOperand(0);
        bool ok = true;
        while (auto* ie = llvm::dyn_cast<llvm::InsertElementInst>(cur)) {
            auto* ci = llvm::dyn_cast<llvm::ConstantInt>(ie->getOperand(2));
            if (!ci || ci->getZExtValue() >= k) { ok = false; break; }
            const unsigned i = static_cast<unsigned>(ci->getZExtValue());
            if (!lanes[i]) lanes[i] = ie->getOperand(1);   // a later insert wins
            cur = ie->getOperand(0);
        }
        if (!ok) continue;
        if (!llvm::isa<llvm::PoisonValue>(cur) && !llvm::isa<llvm::UndefValue>(cur)
            && !llvm::isa<llvm::ConstantAggregateZero>(cur))
            continue;
        llvm::Value* chain = bc->getOperand(0);
        llvm::IRBuilder<> b(bc);
        llvm::Value* acc = llvm::ConstantInt::get(dstTy, 0);
        for (unsigned i = 0; i < k; ++i) {
            if (!lanes[i]) continue;
            llvm::Value* z = b.CreateZExt(lanes[i], dstTy);
            if (i)
                z = b.CreateShl(z, llvm::ConstantInt::get(
                                       dstTy, static_cast<uint64_t>(i) * m));
            acc = b.CreateOr(acc, z);
        }
        bc->replaceAllUsesWith(acc);
        bc->eraseFromParent();
        if (auto* ci = llvm::dyn_cast<llvm::Instruction>(chain))
            llvm::RecursivelyDeleteTriviallyDeadInstructions(ci);
        changed = true;
    }
    return changed;
}

// Rewrite x86 `vpdpbusd` (u8 x s8, four adjacent products into each i32 lane,
// wrapping) as generic IR the Scalarizer can split. A target intrinsic with a
// vector result survives scalarizing and refuses the work-item loop on a VNNI host.
bool expandTargetIntDots(llvm::Function& f) {
    llvm::SmallVector<llvm::CallInst*, 8> work;
    for (auto& bb : f)
        for (auto& in : bb)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                switch (c->getIntrinsicID()) {
                    case llvm::Intrinsic::x86_avx512_vpdpbusd_128:
                    case llvm::Intrinsic::x86_avx512_vpdpbusd_256:
                    case llvm::Intrinsic::x86_avx512_vpdpbusd_512:
                        work.push_back(c);
                        break;
                    default:
                        break;
                }
    for (llvm::CallInst* c : work) {
        llvm::IRBuilder<> b(c);
        llvm::Value* acc = c->getArgOperand(0);
        auto* accTy = llvm::cast<llvm::FixedVectorType>(acc->getType());
        const unsigned n = accTy->getNumElements();
        auto* bytesTy = llvm::FixedVectorType::get(b.getInt8Ty(), n * 4);
        auto* wideTy = llvm::FixedVectorType::get(b.getInt32Ty(), n * 4);
        llvm::Value* u = b.CreateZExt(
            b.CreateBitCast(c->getArgOperand(1), bytesTy), wideTy, "dot.u");
        llvm::Value* s = b.CreateSExt(
            b.CreateBitCast(c->getArgOperand(2), bytesTy), wideTy, "dot.s");
        llvm::Value* prod = b.CreateMul(u, s, "dot.p");
        llvm::Value* sum = acc;
        for (unsigned k = 0; k < 4; ++k) {
            llvm::SmallVector<int, 16> mask(n);
            for (unsigned j = 0; j < n; ++j) mask[j] = static_cast<int>(4 * j + k);
            sum = b.CreateAdd(sum, b.CreateShuffleVector(prod, mask, "dot.k"),
                              "dot.acc");
        }
        c->replaceAllUsesWith(sum);
        c->eraseFromParent();
    }
    return !work.empty();
}

// The helper above as a function pass, so it can sit between the Scalarizer
// rounds in vectorizeFunction's pipeline.
struct SmallVectorCastLoweringPass
    : llvm::PassInfoMixin<SmallVectorCastLoweringPass> {
    llvm::PreservedAnalyses run(llvm::Function& f, llvm::FunctionAnalysisManager&) {
        return lowerSmallVectorCasts(f) ? llvm::PreservedAnalyses::none()
                                        : llvm::PreservedAnalyses::all();
    }
};

// Build + cross-register the four analysis managers a new-PM run needs.
// With CAJETA_TIME_PASSES the run is instrumented and its per-pass timing
// report is printed when the environment is torn down (`ctx` names the
// context the instrumentation attaches to; the report needs one).
struct PassEnv {
    llvm::PassInstrumentationCallbacks pic;
    std::unique_ptr<llvm::StandardInstrumentations> si;
    llvm::PassBuilder pb;
    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;

    explicit PassEnv(llvm::TargetMachine* tm, llvm::LLVMContext* ctx = nullptr)
        : pb(tm, llvm::PipelineTuningOptions(), std::nullopt,
             (ctx && timePassesWanted()) ? &pic : nullptr) {
        pb.registerModuleAnalyses(mam);
        pb.registerCGSCCAnalyses(cgam);
        pb.registerFunctionAnalyses(fam);
        pb.registerLoopAnalyses(lam);
        pb.crossRegisterProxies(lam, fam, cgam, mam);
        if (ctx && timePassesWanted()) {
            si = std::make_unique<llvm::StandardInstrumentations>(
                *ctx, /*DebugLogging=*/false);
            si->registerCallbacks(pic, &mam);
        }
    }
    ~PassEnv() {
        if (si) si->getTimePasses().print();
    }
};

} // namespace

bool timePassesWanted() {
    // Read every time, not cached: a process that sets the variable, runs a
    // pipeline and unsets it (the tests do) must fall silent again.
    const char* env = std::getenv("CAJETA_TIME_PASSES");
    bool on = env != nullptr && env[0] != 0 && !(env[0] == '0' && env[1] == 0);
    if (on) llvm::TimePassesIsEnabled = true;
    return on;
}

namespace {
// A TargetMachine for this machine's CPU and features, what the JIT compiles for.
std::unique_ptr<llvm::TargetMachine> hostTargetMachine() {
    llvm::Triple triple(llvm::sys::getProcessTriple());
    std::string err;
    const llvm::Target* t = llvm::TargetRegistry::lookupTarget(triple, err);
    if (!t) return nullptr;
    llvm::SubtargetFeatures feats;
    for (auto& kv : llvm::sys::getHostCPUFeatures()) feats.AddFeature(kv.getKey(), kv.getValue());
    return std::unique_ptr<llvm::TargetMachine>(t->createTargetMachine(
        triple, llvm::sys::getHostCPUName(), feats.getString(),
        llvm::TargetOptions(), std::nullopt));
}

// The widest vector the function's build holds in a register: the width explicit
// Vector<T,N> code is lowered to. Not TTI's register width, which answers the
// auto-vectorizer's preference: generic x86-64-v4 prefers 256-bit vectors there,
// yet a 16-lane float32 fma under it is one zmm vfmadd (host-vector-width 2.1a).
int32_t fixedVectorBits(llvm::TargetMachine& tm, const llvm::Function& f) {
    const llvm::TargetSubtargetInfo* st = tm.getSubtargetImpl(f);
    const llvm::TargetLowering* tli = st ? st->getTargetLowering() : nullptr;
    if (tli) {
        for (unsigned bits = 2048; bits >= 64; bits /= 2) {
            llvm::MVT f32 = llvm::MVT::getVectorVT(llvm::MVT::f32, bits / 32);
            llvm::MVT i32 = llvm::MVT::getVectorVT(llvm::MVT::i32, bits / 32);
            if ((f32.isValid() && tli->isTypeLegal(f32)) || (i32.isValid() && tli->isTypeLegal(i32))) {
                return (int32_t) bits;
            }
        }
    }
    llvm::TargetTransformInfo tti = tm.getTargetTransformInfo(f);
    return (int32_t) tti.getRegisterBitWidth(
        llvm::TargetTransformInfo::RGK_FixedWidthVector).getFixedValue();
}
} // namespace

void resolveHostVectorBits(llvm::Module& m, llvm::TargetMachine* tm) {
    llvm::Function* q = m.getFunction(kHostVectorBitsSymbol);
    if (!q || q->use_empty()) return;
    std::unique_ptr<llvm::TargetMachine> host;
    if (!tm) {
        host = hostTargetMachine();
        tm = host.get();
        if (!tm) return;
    }
    for (llvm::User* u : llvm::make_early_inc_range(q->users())) {
        auto* call = llvm::dyn_cast<llvm::CallInst>(u);
        if (!call || call->getCalledFunction() != q) continue;
        int32_t bits = fixedVectorBits(*tm, *call->getFunction());
        call->replaceAllUsesWith(llvm::ConstantInt::get(call->getType(), bits));
        call->eraseFromParent();
    }
    if (q->use_empty()) q->eraseFromParent();
}

int32_t hostVectorBitsOfHost() {
    static int32_t cached = [] {
        std::unique_ptr<llvm::TargetMachine> tm = hostTargetMachine();
        if (!tm) return (int32_t) 128;
        llvm::LLVMContext ctx;
        llvm::Module mod("host-vector-bits", ctx);
        mod.setDataLayout(tm->createDataLayout());
        auto* fty = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false);
        auto* f = llvm::Function::Create(fty, llvm::Function::ExternalLinkage, "probe", mod);
        return fixedVectorBits(*tm, *f);
    }();
    return cached;
}

} // namespace cajeta

extern "C" int32_t cajeta_jit_host_vector_bits() { return cajeta::hostVectorBitsOfHost(); }

namespace cajeta {

// Bounds checks are proven before a loop where they can be, once inlining has shown what it indexes and
// before the vectorizer, which a check left in the loop would stop.
static void proveBoundsBeforeLoops(llvm::PassBuilder& pb) {
    if (std::getenv("CAJETA_NO_BOUNDS_PROOF")) return;
    pb.registerScalarOptimizerLateEPCallback(
        [](llvm::FunctionPassManager& fpm, llvm::OptimizationLevel level) {
            if (level == llvm::OptimizationLevel::O1) return;
            fpm.addPass(llvm::LoopSimplifyPass());
            fpm.addPass(llvm::LCSSAPass());
            // Twice: a check gone from a loop lets the loads behind it move out, and an index made of
            // those loads can be proven only then.
            for (int round = 0; round < 2; ++round) {
                fpm.addPass(LoopBoundsProofPass());
                fpm.addPass(llvm::SimplifyCFGPass());
                fpm.addPass(llvm::InstCombinePass());
                if (round == 0) {
                    fpm.addPass(llvm::createFunctionToLoopPassAdaptor(
                        llvm::LICMPass(llvm::LICMOptions()), /*UseMemorySSA=*/true));
                    fpm.addPass(llvm::LoopSimplifyPass());
                    fpm.addPass(llvm::LCSSAPass());
                }
            }
        });
}

void optimizeModule(llvm::Module& m, llvm::TargetMachine* tm, OptLevel level) {
    resolveHostVectorBits(m, tm);
    if (level == OptLevel::O0) {
        // Still honor `alwaysinline` at O0: it is an attribute, not a transform, and takes
        // effect only when an AlwaysInlinerPass runs, which the O0 pipeline otherwise skips.
        PassEnv env(tm);
        llvm::ModulePassManager mpm;
        mpm.addPass(llvm::AlwaysInlinerPass());
        mpm.run(m, env.mam);
        return;
    }
    llvm::OptimizationLevel lv;
    switch (level) {
        case OptLevel::O1: lv = llvm::OptimizationLevel::O1; break;
        case OptLevel::O2: lv = llvm::OptimizationLevel::O2; break;
        case OptLevel::O3: lv = llvm::OptimizationLevel::O3; break;
        default:           return;
    }
    PassEnv env(tm, &m.getContext());
    proveBoundsBeforeLoops(env.pb);
    llvm::ModulePassManager mpm = env.pb.buildPerModuleDefaultPipeline(lv);
    mpm.run(m, env.mam);
}

void optimizeModuleThinLTOPreLink(llvm::Module& m, llvm::TargetMachine* tm, OptLevel level) {
    resolveHostVectorBits(m, tm);
    if (level == OptLevel::O0) {
        // Same as optimizeModule's O0 branch: run only the AlwaysInlinerPass.
        PassEnv env(tm);
        llvm::ModulePassManager mpm;
        mpm.addPass(llvm::AlwaysInlinerPass());
        mpm.run(m, env.mam);
        return;
    }
    llvm::OptimizationLevel lv;
    switch (level) {
        case OptLevel::O1: lv = llvm::OptimizationLevel::O1; break;
        case OptLevel::O2: lv = llvm::OptimizationLevel::O2; break;
        case OptLevel::O3: lv = llvm::OptimizationLevel::O3; break;
        default:           return;
    }
    PassEnv env(tm, &m.getContext());
    // Pre-link half: optimize locally but leave import and cross-module inlining to the
    // linker's ThinLTO backend; optimizing fully here strips symbols the importer needs.
    proveBoundsBeforeLoops(env.pb);
    llvm::ModulePassManager mpm = env.pb.buildThinLTOPreLinkDefaultPipeline(lv);
    mpm.run(m, env.mam);
}

void fuseFunction(llvm::Function& f, llvm::TargetMachine* tm) {
    if (f.isDeclaration()) return;
    PassEnv env(tm);
    llvm::FunctionPassManager fpm = env.pb.buildFunctionSimplificationPipeline(
        llvm::OptimizationLevel::O2, llvm::ThinOrFullLTOPhase::None);
    fpm.run(f, env.fam);
}

void fuseFunctions(const std::vector<llvm::Function*>& fns, llvm::TargetMachine* tm) {
    if (fns.empty()) return;
    PassEnv env(tm, &fns.front()->getContext());
    llvm::FunctionPassManager fpm = env.pb.buildFunctionSimplificationPipeline(
        llvm::OptimizationLevel::O2, llvm::ThinOrFullLTOPhase::None);
    for (llvm::Function* f : fns)
        if (!f->isDeclaration()) fpm.run(*f, env.fam);
}

void vectorizeFunction(llvm::Function& f, llvm::TargetMachine* tm,
                       bool scalarizeVectorValues, llvm::StringRef kernelName,
                       llvm::Value* blockX, const std::function<void(llvm::Function&)>& beforeLoops) {
    if (f.isDeclaration()) return;
    PassEnv env(tm, &f.getContext());

    // Nothing to scalarize, nothing to do: a wave kernel with no vector value
    // keeps exactly the pipeline it had before this parameter existed.
    const bool askedToScalarize = scalarizeVectorValues;
    if (scalarizeVectorValues && !holdsVectorValue(f)) scalarizeVectorValues = false;
    // CAJETA_XPU_CPU_OPT_NOTE=1: one line per wrapper saying whether the
    // scalarize prefix was asked for and whether it ran. Which side of that
    // scope a kernel falls on is the whole question when a kernel stops or
    // starts lowering, and reading it off a 60 MB wave dump is not a way to
    // answer it.
    if (askedToScalarize && std::getenv("CAJETA_XPU_CPU_OPT_NOTE"))
        fprintf(stderr, "[wave-opt] %s: wave kernel, vector values %s\n",
                f.getName().str().c_str(),
                scalarizeVectorValues ? "PRESENT (scalarize prefix runs)"
                                      : "none (prefix skipped)");

    llvm::FunctionPassManager fpm;
    // A cajeta Vector value refuses the whole work-item loop: LoopVectorize's
    // canVectorizeInstrs rejects any instruction whose result type is not a
    // valid vector ELEMENT type, and a fixed vector type is not, so `<4 x
    // float>` cannot widen to the wave width and the remark is "instruction
    // return type cannot be vectorized". ONE vload<4> feeding one
    // Wave.reduceSumF32, with no loop in the kernel at all, is enough to be
    // refused (measured 2026-09-25 with CAJETA_XPU_DEBUG_WAVE=1); the same
    // kernel with scalar loads registers. Scalarizing first turns the vector
    // value into lanes the work-item loop can widen over.
    //
    // TWO rounds, measured: the first leaves the `bitcast i32 to <4 x i8>`
    // chains asWords and asBytes emit, and InstCombine has to fold those
    // before the second round can finish the job.
    const llvm::ScalarizerPassOptions scalarOpts = [] {
        llvm::ScalarizerPassOptions o;
        o.ScalarizeLoadStore = true;
        return o;
    }();
    if (scalarizeVectorValues) {
        expandTargetIntDots(f);
        fpm.addPass(llvm::ScalarizerPass(scalarOpts));
        fpm.addPass(llvm::InstCombinePass());
        fpm.addPass(SmallVectorCastLoweringPass());
        fpm.addPass(llvm::InstCombinePass());
        fpm.addPass(llvm::ScalarizerPass(scalarOpts));
        fpm.addPass(llvm::InstCombinePass());
    }
    // SROA before mem2reg, and it is a SOUNDNESS prerequisite for the
    // parallel work-item loop, not a tuning: a distributed cooperative-matrix
    // tile keeps its per-lane slots in small constant-indexed array allocas
    // at loop-INVARIANT addresses. Under llvm.loop.parallel_accesses
    // LoopVectorize widens a store to such an address as a uniform store
    // (last lane wins) and the load as a broadcast, so 32 lanes share one
    // slot and q6kWmmaDeqMw4Kernel computed garbage (measured 2026-09-23,
    // cycle 8: registered and wrong; with SROA, cycle 6: 0.23 of the 3% host
    // bar). Scalar replacement puts each lane's slot in its own SSA value.
    fpm.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
    fpm.addPass(llvm::PromotePass());                 // mem2reg → SSA
    // Dead PHI cycles out of mem2reg: a per-work-item temporary stored under
    // one arm of a work-item loop's body (`if (lane < 16) { d0 = ...; }`) is
    // one alloca for every work-item, so mem2reg threads its value around the
    // x, y and z loop headers and any enclosing scaffold loop as loop-carried
    // PHIs that nothing reads. LoopVectorize's legality refuses a header PHI
    // that is neither an induction nor a reduction ("value that could not be
    // identified as reduction is used outside the loop"): q4kWmmaIdMwKernel
    // carried 212 of them and lost its reduce. A wrapper that holds a Vector
    // value never showed it, because the InstCombine rounds below delete the
    // cycles; one that holds none reaches the vectorizer with them. ADCE
    // removes dead webs and nothing else, so it runs for every wrapper
    // (xpu-kernel-adaptor 4.2.1.5, 2026-10-09).
    fpm.addPass(llvm::ADCEPass());
    // After scalarizing, mem2reg promotes a per-work-item local slot into a
    // loop-carried PHI that LoopVectorize reports as "value that could not be
    // identified as reduction is used outside the loop". EarlyCSE clears it.
    //
    // EarlyCSE then InstCombine, and the SCOPE above is what makes the
    // InstCombine safe. In this slot InstCombine makes LoopVectorize predicate
    // and scalarize the wave call -- pred.call.if, one scalar call per lane,
    // the width-1 identity -- on the block-reduce barrier kernel, which holds
    // no vector value and therefore never reaches this branch now. It is also
    // load bearing: q4kWmmaIdMwKernel is the one cajeta-llm kernel this whole
    // change lifts, and with EarlyCSE alone it goes back to being declined
    // (measured 2026-09-25, a full cpu sweep each way). SimplifyCFG here is
    // wrong under any scope: it costs the nested-loop shape a whole vectorized
    // region.
    //
    // The pass bisection was run under opt -mcpu=native over the compiler's
    // own CAJETA_XPU_CPU_DUMP_PREOPT dump. Naming the host CPU is load
    // bearing: without -mcpu the predication does not reproduce at all,
    // because the choice is the vectorizer's cost model. Any future
    // reordering here must be re-measured, not argued.
    if (scalarizeVectorValues) {
        fpm.addPass(llvm::EarlyCSEPass());
        fpm.addPass(llvm::InstCombinePass());
    }
    // Only a wave kernel has a twin that must not run; an ordinary kernel's
    // remainder loop is right, and its masks stay as written.
    const bool waveKernel = askedToScalarize;
    if (waveKernel && !xpu::xpuFault("keep-lane-masks"))
        fpm.addPass(BlindLaneMasksPass());
    fpm.addPass(llvm::createFunctionToLoopPassAdaptor(
        llvm::LoopRotatePass()));                     // rotate for LV
    // CAJETA_XPU_FAULT=keep-dropped-access-groups shows the defect: the
    // merged store stays untagged and the epilogue's reduce is left scalar.
    if (!xpu::xpuFault("keep-dropped-access-groups"))
        fpm.addPass(RestampParallelAccessGroupsPass());  // 4.2.1.10
    if (beforeLoops) fpm.addPass(BeforeLoopsPass(beforeLoops));
    if (const char* preLv = std::getenv("CAJETA_XPU_CPU_DUMP_PRELV"))
        fpm.addPass(DumpBeforeLoopVectorizePass(preLv));
    fpm.addPass(llvm::LoopVectorizePass());           // the work-item loop → SIMD
    {
        ScopedNoUnitStrideSpeculation noSpeculation;
        ScopedFixedWidthVectors fixedWidth;
        fpm.run(f, env.fam);
    }
    llvm::FunctionPassManager post;
    if (waveKernel)
        post.addPass(RetireScalarTwinsPass(kernelName.empty() ? f.getName() : kernelName,
                                           blockX));
    // The packer must see lane arithmetic folded out of its vectors, one block a step.
    // CAJETA_XPU_FAULT=pack-before-folding shows the defect: it packs each value instead.
    if (!waveKernel && !xpu::xpuFault("pack-before-folding") && computesLaneByLane(f)) {
        post.addPass(llvm::InstCombinePass());
        post.addPass(llvm::SimplifyCFGPass());
    }
    post.addPass(llvm::SLPVectorizerPass());
    post.addPass(llvm::InstCombinePass());
    post.addPass(llvm::SimplifyCFGPass());
    post.run(f, env.fam);
}

void settleFunction(llvm::Function& f, llvm::TargetMachine* tm) {
    if (f.isDeclaration()) return;
    PassEnv env(tm, &f.getContext());
    llvm::FunctionPassManager fpm = env.pb.buildFunctionSimplificationPipeline(
        llvm::OptimizationLevel::O3, llvm::ThinOrFullLTOPhase::None);
    fpm.addPass(llvm::InstCombinePass());
    fpm.addPass(llvm::SimplifyCFGPass());
    fpm.addPass(llvm::createFunctionToLoopPassAdaptor(
        llvm::LICMPass(llvm::LICMOptions()), /*UseMemorySSA=*/true));
    fpm.run(f, env.fam);
}

void sealLoops(llvm::Function& f) {
    if (f.isDeclaration()) return;
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    for (llvm::Loop* loop : li.getLoopsInPreorder())
        if (!llvm::getBooleanLoopAttribute(loop, "llvm.loop.isvectorized"))
            llvm::addStringMetadataToLoop(loop, "llvm.loop.isvectorized", 1);
}

void settleDeviceChecks(llvm::Function& f, llvm::TargetMachine* tm) {
    PassEnv env(tm, &f.getContext());
    llvm::FunctionPassManager fpm;
    fpm.addPass(llvm::PromotePass());
    fpm.addPass(llvm::EarlyCSEPass());
    fpm.addPass(llvm::InstCombinePass());
    fpm.addPass(llvm::SimplifyCFGPass());
    fpm.run(f, env.fam);
}

void proveBlockBounds(llvm::Function& f, llvm::TargetMachine* tm) {
    PassEnv env(tm, &f.getContext());
    // A quotient is one value from here on: as an expression it could not be worked out before a loop, in case
    // its divisor is zero there, though the block has worked it out already.
    llvm::SmallVector<llvm::BinaryOperator*, 16> quotients;
    for (llvm::Instruction& in : llvm::instructions(f))
        if (auto* bin = llvm::dyn_cast<llvm::BinaryOperator>(&in))
            if (bin->isIntDivRem() && bin->getType()->isIntegerTy() && !llvm::isa<llvm::Constant>(bin->getOperand(1)))
                quotients.push_back(bin);
    for (llvm::BinaryOperator* bin : quotients) {
        auto* held = new llvm::FreezeInst(bin, "quotient", std::next(bin->getIterator()));
        bin->replaceUsesWithIf(held, [&](llvm::Use& u) { return u.getUser() != held; });
    }
    llvm::FunctionPassManager fpm;
    fpm.addPass(llvm::EarlyCSEPass(/*UseMemorySSA=*/true));
    for (int round = 0; round < 2; ++round) {
        fpm.addPass(llvm::createFunctionToLoopPassAdaptor(
            llvm::LICMPass(llvm::LICMOptions()), /*UseMemorySSA=*/true));
        fpm.addPass(llvm::LoopSimplifyPass());
        fpm.addPass(llvm::LCSSAPass());
        fpm.addPass(LoopBoundsProofPass(6000));
        fpm.addPass(llvm::SimplifyCFGPass());
        fpm.addPass(llvm::InstCombinePass());
    }
    fpm.run(f, env.fam);
}

} // namespace cajeta
