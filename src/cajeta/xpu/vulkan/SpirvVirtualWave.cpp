// A virtual wave on Vulkan — see header.

#include "SpirvVirtualWave.h"
#include "SpirvBackend.h"
#include "../cpu/CpuBarrierFission.h"
#include "cajeta/error/Exception.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Dominators.h"

#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsSPIRV.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/LoopPassManager.h"
#include "llvm/Transforms/Scalar/LoopRotation.h"
#include "llvm/Transforms/Scalar/LoopUnrollPass.h"
#include "llvm/ADT/DepthFirstIterator.h"
#include "llvm/Transforms/Scalar/SROA.h"
#include "llvm/Transforms/Scalar/Scalarizer.h"
#include "llvm/IR/CFG.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/Mem2Reg.h"
#include "llvm/Transforms/Vectorize/LoopVectorize.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Transforms/Utils/LowerSwitch.h"
#include "llvm/Transforms/Utils/UnifyFunctionExitNodes.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/Transforms/Utils/LCSSA.h"
#include "llvm/ADT/PostOrderIterator.h"
#include <set>

#include <cmath>
#include <functional>
#include <map>
#include <cstdlib>
#include "llvm/Support/raw_ostream.h"
#include <limits>

namespace cajeta {
namespace xpu {
namespace vulkan {

namespace {

llvm::Function* variantShell(llvm::Module& m, const std::string& name, llvm::FunctionType* ty) {
    if (auto* f = m.getFunction(name)) return f;
    auto* f = llvm::Function::Create(ty, llvm::GlobalValue::InternalLinkage, name, &m);
    f->addFnAttr(llvm::Attribute::AlwaysInline);
    f->addFnAttr(llvm::Attribute::Convergent);
    f->setDoesNotThrow();
    return f;
}

llvm::Value* sublaneId(llvm::IRBuilder<>& b, llvm::Module& m) {
    return b.CreateCall(llvm::Intrinsic::getOrInsertDeclaration(
                            &m, llvm::Intrinsic::spv_subgroup_local_invocation_id),
                        {}, "sublane");
}

llvm::Value* readLane(llvm::IRBuilder<>& b, llvm::Module& m, llvm::Value* v, llvm::Value* src) {
    llvm::Function* f = llvm::Intrinsic::getOrInsertDeclaration(
        &m, llvm::Intrinsic::spv_wave_readlane, {b.getInt32Ty()});
    return b.CreateCall(f, {v, src}, "rl");
}

llvm::Value* activeInvocations(llvm::IRBuilder<>& b, llvm::Module& m) {
    llvm::Function* f =
        llvm::Intrinsic::getOrInsertDeclaration(&m, llvm::Intrinsic::spv_subgroup_ballot);
    return b.CreateCall(f, {b.getTrue()}, "active");
}

// The `d` bits of ballot `bal` for the aligned block of invocations starting at `base`.
llvm::Value* ballotBlock(llvm::IRBuilder<>& b, llvm::Value* bal, llvm::Value* base, unsigned d) {
    llvm::Value* word = b.CreateExtractElement(bal, b.CreateLShr(base, b.getInt32(5)));
    llvm::Value* bits = b.CreateLShr(word, b.CreateAnd(base, b.getInt32(31)));
    return d >= 32 ? bits : b.CreateAnd(bits, b.getInt32((1u << d) - 1));
}

llvm::Value* firstBitLow(llvm::IRBuilder<>& b, llvm::Module& m, llvm::Value* x) {
    return b.CreateCall(llvm::Intrinsic::getOrInsertDeclaration(
                            &m, llvm::Intrinsic::spv_firstbitlow, {b.getInt32Ty()}), {x});
}

// The first invocation of the logical wave this invocation is in, when a subgroup holds several.
llvm::Value* spanBase(llvm::IRBuilder<>& b, llvm::Value* lane, unsigned w) {
    return b.CreateAnd(lane, b.getInt32(~(w - 1)), "span.base");
}

// A butterfly over the invocations of the logical wave, in the reference order. A partner
// block is read from its first active invocation, or is `ident` when none is active.
llvm::Value* invocationButterfly(llvm::IRBuilder<>& b, llvm::Module& m, llvm::Value* x,
                                 unsigned upTo, llvm::Value* ident,
                                 const std::function<llvm::Value*(llvm::Value*, llvm::Value*)>& op) {
    llvm::Value* lane = sublaneId(b, m);
    llvm::Value* active = activeInvocations(b, m);
    for (unsigned d = 1; d < upTo; d <<= 1) {
        llvm::Value* base = b.CreateAnd(b.CreateXor(lane, b.getInt32(d)), b.getInt32(~(d - 1)));
        llvm::Value* blk = ballotBlock(b, active, base, d);
        llvm::Value* none = b.CreateICmpEQ(blk, b.getInt32(0));
        llvm::Value* src = b.CreateSelect(none, lane, b.CreateAdd(base, firstBitLow(b, m, blk)));
        x = op(x, b.CreateSelect(none, ident, readLane(b, m, x, src)));
    }
    return x;
}

// Shuffle: slot k reads logical lane src[k], held by invocation src % S in slot src / S.
void buildShuffle(llvm::Module& m, llvm::Function* fn, unsigned w, unsigned c, unsigned s) {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(m.getContext(), "entry", fn));
    llvm::Value* val = fn->getArg(0);
    llvm::Value* src = fn->getArg(1);
    const unsigned logS = (unsigned) std::log2(s);
    llvm::Value* res = llvm::PoisonValue::get(val->getType());
    if (c == 1 && s > w) {
        llvm::Value* sk = b.CreateExtractElement(src, uint64_t(0));
        llvm::Value* phys = b.CreateAdd(spanBase(b, sublaneId(b, m), w),
                                        b.CreateAnd(sk, b.getInt32(w - 1)));
        llvm::Value* v0 = b.CreateExtractElement(val, uint64_t(0));
        b.CreateRet(b.CreateInsertElement(res, readLane(b, m, v0, phys), uint64_t(0)));
        return;
    }
    for (unsigned k = 0; k < c; ++k) {
        llvm::Value* sk = b.CreateExtractElement(src, uint64_t(k));
        llvm::Value* inv = b.CreateAnd(sk, b.getInt32(s - 1));
        llvm::Value* sl = b.CreateLShr(sk, b.getInt32(logS));
        llvm::Value* r = b.getInt32(0);
        for (unsigned j = 0; j < c; ++j) {
            llvm::Value* t = readLane(b, m, b.CreateExtractElement(val, uint64_t(j)), inv);
            r = b.CreateSelect(b.CreateICmpEQ(sl, b.getInt32(j)), t, r);
        }
        res = b.CreateInsertElement(res, r, uint64_t(k));
    }
    b.CreateRet(res);
}

// Float reduce in the reference order: an xor butterfly at distance 1, 2 ... W/2. Below S a
// partner block is read from its first active invocation, or is the identity when none is.
void buildReduceF32(llvm::Module& m, llvm::Function* fn, const char* stub, unsigned w,
                    unsigned c, unsigned s, bool masked) {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(m.getContext(), "entry", fn));
    llvm::Type* f32 = b.getFloatTy();
    const bool segmented = std::string(stub) == kVirtualSegSumF32
                        || std::string(stub) == kVirtualSegMaxF32;
    const bool isSum = std::string(stub) == kVirtualReduceSumF32
                    || std::string(stub) == kVirtualSegSumF32;
    const bool isMax = std::string(stub) == kVirtualReduceMaxF32
                    || std::string(stub) == kVirtualSegMaxF32;
    llvm::Value* seg = segmented ? b.CreateExtractElement(fn->getArg(1), uint64_t(0)) : nullptr;
    llvm::Constant* ident = isSum ? llvm::ConstantFP::get(f32, 0.0)
        : llvm::ConstantFP::getInfinity(f32, /*Negative=*/isMax);
    auto combine = [&](llvm::Value* a, llvm::Value* p) -> llvm::Value* {
        if (isSum) return b.CreateFAdd(a, p, "vred.sum");
        return b.CreateBinaryIntrinsic(isMax ? llvm::Intrinsic::maxnum : llvm::Intrinsic::minnum,
                                       a, p, llvm::FMFSource(), "vred.mm");
    };
    llvm::Value* x = fn->getArg(0);
    if (masked)
        x = b.CreateSelect(fn->getArg(segmented ? 2 : 1), x, b.CreateVectorSplat(c, ident),
                           "vred.in");
    llvm::Value* lane = sublaneId(b, m);
    llvm::Value* active = activeInvocations(b, m);
    for (unsigned d = 1; d < w; d <<= 1) {
        llvm::Value* before = x;
        if (d < s) {
            llvm::Value* base = b.CreateAnd(b.CreateXor(lane, b.getInt32(d)), b.getInt32(~(d - 1)));
            llvm::Value* blk = ballotBlock(b, active, base, d);
            llvm::Value* none = b.CreateICmpEQ(blk, b.getInt32(0));
            llvm::Value* first = firstBitLow(b, m, blk);
            llvm::Value* src = b.CreateSelect(none, lane, b.CreateAdd(base, first), "vred.src");
            llvm::Value* next = llvm::PoisonValue::get(x->getType());
            for (unsigned k = 0; k < c; ++k) {
                llvm::Value* xk = b.CreateExtractElement(x, uint64_t(k));
                llvm::Value* got = b.CreateBitCast(
                    readLane(b, m, b.CreateBitCast(xk, b.getInt32Ty()), src), f32);
                llvm::Value* p = b.CreateSelect(none, ident, got);
                next = b.CreateInsertElement(next, combine(xk, p), uint64_t(k));
            }
            x = next;
        } else {
            llvm::SmallVector<int, 16> mask;
            for (unsigned k = 0; k < c; ++k) mask.push_back((int) (k ^ (d / s)));
            x = combine(x, b.CreateShuffleVector(x, mask, "vred.partner"));
        }
        if (seg)
            x = b.CreateSelect(b.CreateICmpULT(b.getInt32(d), seg), x, before, "vred.seg");
    }
    b.CreateRet(x);
}

llvm::Value* sliceMasked(llvm::IRBuilder<>& b, llvm::Function* fn, unsigned maskArg, unsigned k,
                         llvm::Value* x, llvm::Value* ident) {
    if (fn->arg_size() <= maskArg) return x;
    return b.CreateSelect(b.CreateExtractElement(fn->getArg(maskArg), uint64_t(k)), x, ident);
}

// Ballot: slot k's subgroup ballot holds logical lanes k * S to k * S + S - 1.
void buildBallot(llvm::Module& m, llvm::Function* fn, unsigned w, unsigned c, unsigned s) {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(m.getContext(), "entry", fn));
    llvm::Function* ballot =
        llvm::Intrinsic::getOrInsertDeclaration(&m, llvm::Intrinsic::spv_subgroup_ballot);
    if (c == 1 && s > w) {
        llvm::Value* p = sliceMasked(b, fn, 1, 0, b.CreateExtractElement(fn->getArg(0), uint64_t(0)),
                                     b.getFalse());
        llvm::Value* bal = b.CreateCall(ballot, {p});
        llvm::Value* base = spanBase(b, sublaneId(b, m), w);
        llvm::Value* bits = b.CreateZExt(ballotBlock(b, bal, base, w), b.getInt64Ty());
        if (w > 32) {
            llvm::Value* hi = ballotBlock(b, bal, b.CreateAdd(base, b.getInt32(32)), 32);
            bits = b.CreateOr(bits, b.CreateShl(b.CreateZExt(hi, b.getInt64Ty()), b.getInt64(32)));
        }
        b.CreateRet(b.CreateVectorSplat(1, bits));
        return;
    }
    llvm::Value* acc = b.getInt64(0);
    for (unsigned k = 0; k < c; ++k) {
        llvm::Value* p = sliceMasked(b, fn, 1, k, b.CreateExtractElement(fn->getArg(0), uint64_t(k)),
                                     b.getFalse());
        llvm::Value* lo = b.CreateExtractElement(b.CreateCall(ballot, {p}), uint64_t(0));
        llvm::Value* bits = b.CreateZExt(lo, b.getInt64Ty());
        if (s < 32) bits = b.CreateAnd(bits, b.getInt64((1ull << s) - 1));
        acc = b.CreateOr(acc, b.CreateShl(bits, b.getInt64((uint64_t) s * k)));
    }
    b.CreateRet(b.CreateVectorSplat(c, acc));
}

// An integer reduce is exact in any order: each slot reduces across the subgroup, then the slots combine.
void buildIntReduce(llvm::Module& m, llvm::Function* fn, const std::string& op, unsigned w,
                    unsigned c, unsigned s) {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(m.getContext(), "entry", fn));
    llvm::Intrinsic::ID id = op == "sum" ? llvm::Intrinsic::spv_wave_reduce_sum
        : op == "umax" ? llvm::Intrinsic::spv_wave_reduce_umax
        : op == "umin" ? llvm::Intrinsic::spv_wave_reduce_umin
        : op == "smax" ? llvm::Intrinsic::spv_wave_reduce_max
        : op == "smin" ? llvm::Intrinsic::spv_wave_reduce_min
        : op == "and" ? llvm::Intrinsic::spv_wave_reduce_and
        : op == "or" ? llvm::Intrinsic::spv_wave_reduce_or : llvm::Intrinsic::spv_wave_reduce_xor;
    uint32_t ident = (op == "and" || op == "umin") ? 0xFFFFFFFFu : op == "smax" ? 0x80000000u
                   : op == "smin" ? 0x7FFFFFFFu : 0u;
    llvm::Function* red = llvm::Intrinsic::getOrInsertDeclaration(&m, id, {b.getInt32Ty()});
    auto combine = [&](llvm::Value* a, llvm::Value* x) -> llvm::Value* {
        if (op == "sum") return b.CreateAdd(a, x);
        if (op == "and") return b.CreateAnd(a, x);
        if (op == "or") return b.CreateOr(a, x);
        if (op == "xor") return b.CreateXor(a, x);
        llvm::Value* aWins = op == "umax" ? b.CreateICmpUGT(a, x) : op == "umin" ? b.CreateICmpULT(a, x)
                           : op == "smax" ? b.CreateICmpSGT(a, x) : b.CreateICmpSLT(a, x);
        return b.CreateSelect(aWins, a, x);
    };
    if (c == 1 && s > w) {
        llvm::Value* x = sliceMasked(b, fn, 1, 0, b.CreateExtractElement(fn->getArg(0), uint64_t(0)),
                                     b.getInt32(ident));
        b.CreateRet(b.CreateVectorSplat(1, invocationButterfly(b, m, x, w, b.getInt32(ident),
                                                               combine)));
        return;
    }
    llvm::Value* acc = nullptr;
    for (unsigned k = 0; k < c; ++k) {
        llvm::Value* x = sliceMasked(b, fn, 1, k, b.CreateExtractElement(fn->getArg(0), uint64_t(k)),
                                     b.getInt32(ident));
        llvm::Value* r = b.CreateCall(red, {x});
        acc = acc ? combine(acc, r) : r;
    }
    b.CreateRet(b.CreateVectorSplat(c, acc));
}

// Exclusive scan in logical lane order: every lane of earlier slots, then the earlier
// invocations of this slot.
void buildScan(llvm::Module& m, llvm::Function* fn, bool product, unsigned w, unsigned c,
               unsigned s) {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(m.getContext(), "entry", fn));
    llvm::Function* pre = llvm::Intrinsic::getOrInsertDeclaration(
        &m, product ? llvm::Intrinsic::spv_wave_prefix_product : llvm::Intrinsic::spv_wave_prefix_sum,
        {b.getInt32Ty()});
    auto op = [&](llvm::Value* a, llvm::Value* x) {
        return product ? b.CreateMul(a, x) : b.CreateAdd(a, x);
    };
    if (c == 1 && s > w) {
        llvm::Value* x = sliceMasked(b, fn, 1, 0, b.CreateExtractElement(fn->getArg(0), uint64_t(0)),
                                     b.getInt32(product ? 1 : 0));
        llvm::Value* lane = sublaneId(b, m);
        llvm::Value* base = spanBase(b, lane, w);
        llvm::Value* act = activeInvocations(b, m);
        llvm::Value* r;
        if (!product) {
            llvm::Value* excl = b.CreateCall(pre, {x});
            llvm::Value* first = b.CreateAdd(base, firstBitLow(b, m, ballotBlock(b, act, base, w)));
            r = b.CreateSub(excl, readLane(b, m, excl, first));
        } else {
            llvm::Value* mine = b.CreateSub(lane, base);
            r = b.getInt32(1);
            for (unsigned j = 0; j < w; ++j) {
                llvm::Value* at = b.CreateAdd(base, b.getInt32(j));
                llvm::Value* on = b.CreateICmpNE(ballotBlock(b, act, at, 1), b.getInt32(0));
                llvm::Value* take = b.CreateAnd(on, b.CreateICmpULT(b.getInt32(j), mine));
                r = b.CreateSelect(take, b.CreateMul(r, readLane(b, m, x, at)), r);
            }
        }
        b.CreateRet(b.CreateVectorSplat(1, r));
        return;
    }
    llvm::Value* before = b.getInt32(product ? 1 : 0);
    llvm::Value* res = llvm::PoisonValue::get(fn->getReturnType());
    for (unsigned k = 0; k < c; ++k) {
        llvm::Value* x = sliceMasked(b, fn, 1, k, b.CreateExtractElement(fn->getArg(0), uint64_t(k)),
                                     b.getInt32(product ? 1 : 0));
        llvm::Value* excl = b.CreateCall(pre, {x});
        res = b.CreateInsertElement(res, op(before, excl), uint64_t(k));
        before = op(before, readLane(b, m, op(excl, x), b.getInt32(s - 1)));
    }
    b.CreateRet(res);
}

// The int64 forms keep to the 32-bit subgroup ops, so they need no 64-bit subgroup feature.
// A sum splits each value into three pieces of at most 22 bits: no piece's sum over a wave
// carries out of 32 bits, so each piece goes through the native 32-bit reduce or prefix sum
// (which skips inactive invocations) and the three recombine exactly, modulo 2^64.
const unsigned kPieceShift[3] = {0, 21, 42};
const uint64_t kPieceMask[3] = {(1ull << 21) - 1, (1ull << 21) - 1, (1ull << 22) - 1};

llvm::Value* piece64(llvm::IRBuilder<>& b, llvm::Value* x, unsigned p) {
    llvm::Value* v = b.CreateLShr(x, b.getInt64(kPieceShift[p]));
    return b.CreateTrunc(b.CreateAnd(v, b.getInt64(kPieceMask[p])), b.getInt32Ty(), "piece");
}

llvm::Value* joinPieces(llvm::IRBuilder<>& b, llvm::Value* const* sums) {
    llvm::Value* r = b.getInt64(0);
    for (unsigned p = 0; p < 3; ++p)
        r = b.CreateAdd(r, b.CreateShl(b.CreateZExt(sums[p], b.getInt64Ty()),
                                       b.getInt64(kPieceShift[p])));
    return r;
}

llvm::Value* readLane64(llvm::IRBuilder<>& b, llvm::Module& m, llvm::Value* v, llvm::Value* src) {
    llvm::Value* lo = readLane(b, m, b.CreateTrunc(v, b.getInt32Ty()), src);
    llvm::Value* hi = readLane(b, m, b.CreateTrunc(b.CreateLShr(v, b.getInt64(32)),
                                                   b.getInt32Ty()), src);
    return b.CreateOr(b.CreateZExt(lo, b.getInt64Ty()),
                      b.CreateShl(b.CreateZExt(hi, b.getInt64Ty()), b.getInt64(32)), "rl64");
}

// invocationButterfly over an int64, both halves read from the partner block's first active
// invocation.
llvm::Value* invocationButterfly64(llvm::IRBuilder<>& b, llvm::Module& m, llvm::Value* x,
                                   unsigned upTo, llvm::Value* ident,
                                   const std::function<llvm::Value*(llvm::Value*, llvm::Value*)>& op) {
    llvm::Value* lane = sublaneId(b, m);
    llvm::Value* active = activeInvocations(b, m);
    for (unsigned d = 1; d < upTo; d <<= 1) {
        llvm::Value* base = b.CreateAnd(b.CreateXor(lane, b.getInt32(d)), b.getInt32(~(d - 1)));
        llvm::Value* blk = ballotBlock(b, active, base, d);
        llvm::Value* none = b.CreateICmpEQ(blk, b.getInt32(0));
        llvm::Value* src = b.CreateSelect(none, lane, b.CreateAdd(base, firstBitLow(b, m, blk)));
        x = op(x, b.CreateSelect(none, ident, readLane64(b, m, x, src)));
    }
    return x;
}

void buildIntReduce64(llvm::Module& m, llvm::Function* fn, const std::string& op, unsigned w,
                      unsigned c, unsigned s) {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(m.getContext(), "entry", fn));
    llvm::Value* ident = b.getInt64(op == "smax" ? 0x8000000000000000ull
                                    : op == "smin" ? 0x7FFFFFFFFFFFFFFFull : 0ull);
    const bool narrow = c == 1 && s > w;
    std::vector<llvm::Value*> xs;
    for (unsigned k = 0; k < c; ++k)
        xs.push_back(sliceMasked(b, fn, 1, k, b.CreateExtractElement(fn->getArg(0), uint64_t(k)),
                                 ident));
    llvm::Value* r;
    if (op == "sum") {
        llvm::Function* red = llvm::Intrinsic::getOrInsertDeclaration(
            &m, llvm::Intrinsic::spv_wave_reduce_sum, {b.getInt32Ty()});
        auto add = [&](llvm::Value* a, llvm::Value* x) { return b.CreateAdd(a, x); };
        llvm::Value* sums[3];
        for (unsigned p = 0; p < 3; ++p) {
            if (narrow) {
                sums[p] = invocationButterfly(b, m, piece64(b, xs[0], p), w, b.getInt32(0), add);
            } else {
                llvm::Value* acc = nullptr;
                for (llvm::Value* x : xs) {
                    llvm::Value* t = b.CreateCall(red, {piece64(b, x, p)});
                    acc = acc ? b.CreateAdd(acc, t) : t;
                }
                sums[p] = acc;
            }
        }
        r = joinPieces(b, sums);
    } else {
        auto combine = [&](llvm::Value* a, llvm::Value* x) -> llvm::Value* {
            llvm::Value* aWins = op == "smax" ? b.CreateICmpSGT(a, x) : b.CreateICmpSLT(a, x);
            return b.CreateSelect(aWins, a, x);
        };
        llvm::Value* acc = xs[0];
        for (unsigned k = 1; k < c; ++k) acc = combine(acc, xs[k]);
        r = invocationButterfly64(b, m, acc, narrow ? w : s, ident, combine);
    }
    b.CreateRet(b.CreateVectorSplat(c, r));
}

// The int64 exclusive scan: buildScan's sum, piece by piece.
void buildScan64(llvm::Module& m, llvm::Function* fn, unsigned w, unsigned c, unsigned s) {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(m.getContext(), "entry", fn));
    llvm::Function* pre = llvm::Intrinsic::getOrInsertDeclaration(
        &m, llvm::Intrinsic::spv_wave_prefix_sum, {b.getInt32Ty()});
    if (c == 1 && s > w) {
        llvm::Value* x = sliceMasked(b, fn, 1, 0, b.CreateExtractElement(fn->getArg(0), uint64_t(0)),
                                     b.getInt64(0));
        llvm::Value* lane = sublaneId(b, m);
        llvm::Value* base = spanBase(b, lane, w);
        llvm::Value* first = b.CreateAdd(
            base, firstBitLow(b, m, ballotBlock(b, activeInvocations(b, m), base, w)));
        llvm::Value* sums[3];
        for (unsigned p = 0; p < 3; ++p) {
            llvm::Value* excl = b.CreateCall(pre, {piece64(b, x, p)});
            sums[p] = b.CreateSub(excl, readLane(b, m, excl, first));
        }
        b.CreateRet(b.CreateVectorSplat(1, joinPieces(b, sums)));
        return;
    }
    llvm::Value* before[3] = {b.getInt32(0), b.getInt32(0), b.getInt32(0)};
    llvm::Value* res = llvm::PoisonValue::get(fn->getReturnType());
    for (unsigned k = 0; k < c; ++k) {
        llvm::Value* x = sliceMasked(b, fn, 1, k, b.CreateExtractElement(fn->getArg(0), uint64_t(k)),
                                     b.getInt64(0));
        llvm::Value* sums[3];
        for (unsigned p = 0; p < 3; ++p) {
            llvm::Value* xp = piece64(b, x, p);
            llvm::Value* excl = b.CreateCall(pre, {xp});
            sums[p] = b.CreateAdd(before[p], excl);
            before[p] = b.CreateAdd(before[p],
                                    readLane(b, m, b.CreateAdd(excl, xp), b.getInt32(s - 1)));
        }
        res = b.CreateInsertElement(res, joinPieces(b, sums), uint64_t(k));
    }
    b.CreateRet(res);
}

// The signed max and min exclusive scans, for Workgroup.scan, which every lane reaches: an
// inclusive Hillis-Steele scan reads only lower lanes, which are present, then each lane takes
// its neighbour below's inclusive value. Slots combine in logical lane order, as buildScan's do.
void buildScanMinMax(llvm::Module& m, llvm::Function* fn, bool isMax, bool is64, unsigned w,
                     unsigned c, unsigned s) {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(m.getContext(), "entry", fn));
    llvm::Type* ty = is64 ? b.getInt64Ty() : b.getInt32Ty();
    const unsigned bits = is64 ? 64 : 32;
    llvm::Value* ident = llvm::ConstantInt::get(
        ty, isMax ? llvm::APInt::getSignedMinValue(bits) : llvm::APInt::getSignedMaxValue(bits));
    auto combine = [&](llvm::Value* a, llvm::Value* x) {
        return b.CreateBinaryIntrinsic(isMax ? llvm::Intrinsic::smax : llvm::Intrinsic::smin, a, x);
    };
    auto rl = [&](llvm::Value* v, llvm::Value* src) {
        return is64 ? readLane64(b, m, v, src) : readLane(b, m, v, src);
    };
    llvm::Value* lane = sublaneId(b, m);
    const bool narrow = c == 1 && s > w;
    const unsigned span = narrow ? w : s;
    llvm::Value* pos = narrow ? b.CreateSub(lane, spanBase(b, lane, w)) : lane;
    auto exclusiveOf = [&](llvm::Value* x, llvm::Value** total) {
        llvm::Value* incl = x;
        for (unsigned d = 1; d < span; d <<= 1) {
            llvm::Value* has = b.CreateICmpUGE(pos, b.getInt32(d));
            llvm::Value* src = b.CreateSelect(has, b.CreateSub(lane, b.getInt32(d)), lane);
            incl = b.CreateSelect(has, combine(incl, rl(incl, src)), incl);
        }
        llvm::Value* has = b.CreateICmpUGE(pos, b.getInt32(1));
        llvm::Value* below = rl(incl, b.CreateSelect(has, b.CreateSub(lane, b.getInt32(1)), lane));
        if (total) *total = rl(incl, b.getInt32(s - 1));
        return b.CreateSelect(has, below, ident);
    };
    if (narrow) {
        llvm::Value* x = sliceMasked(b, fn, 1, 0, b.CreateExtractElement(fn->getArg(0), uint64_t(0)),
                                     ident);
        b.CreateRet(b.CreateVectorSplat(1, exclusiveOf(x, nullptr)));
        return;
    }
    llvm::Value* before = ident;
    llvm::Value* res = llvm::PoisonValue::get(fn->getReturnType());
    for (unsigned k = 0; k < c; ++k) {
        llvm::Value* x = sliceMasked(b, fn, 1, k, b.CreateExtractElement(fn->getArg(0), uint64_t(k)),
                                     ident);
        llvm::Value* total = nullptr;
        llvm::Value* ex = exclusiveOf(x, &total);
        res = b.CreateInsertElement(res, combine(before, ex), uint64_t(k));
        before = combine(before, total);
    }
    b.CreateRet(res);
}

void attachVariants(llvm::Module& m, llvm::Function* stub, unsigned w, unsigned c, unsigned s) {
    llvm::LLVMContext& ctx = m.getContext();
    const std::string name = stub->getName().str();
    const std::string sc = std::to_string(c);
    auto* maskTy = llvm::FixedVectorType::get(llvm::Type::getInt1Ty(ctx), c);
    std::vector<llvm::Type*> vargs;
    for (llvm::Type* t : stub->getFunctionType()->params())
        vargs.push_back(llvm::FixedVectorType::get(t, c));
    llvm::Type* vret = llvm::FixedVectorType::get(stub->getReturnType(), c);
    std::vector<llvm::Type*> margs = vargs;
    margs.push_back(maskTy);
    llvm::Function* un = variantShell(m, name + "_v" + sc, llvm::FunctionType::get(vret, vargs, false));
    llvm::Function* mk = variantShell(m, name + "_Mv" + sc, llvm::FunctionType::get(vret, margs, false));
    if (name == kVirtualShuffle) {
        buildShuffle(m, un, w, c, s);
        buildShuffle(m, mk, w, c, s);
    } else if (name == kVirtualBallot) {
        buildBallot(m, un, w, c, s);
        buildBallot(m, mk, w, c, s);
    } else if (name.rfind(kVirtualIntReduce64, 0) == 0) {
        const std::string op = name.substr(std::string(kVirtualIntReduce64).size());
        buildIntReduce64(m, un, op, w, c, s);
        buildIntReduce64(m, mk, op, w, c, s);
    } else if (name.rfind(kVirtualScanMinMax, 0) == 0) {
        const std::string tail = name.substr(std::string(kVirtualScanMinMax).size());
        const bool isMax = tail.rfind("smax", 0) == 0, is64 = tail.size() > 2
                           && tail.compare(tail.size() - 2, 2, "64") == 0;
        buildScanMinMax(m, un, isMax, is64, w, c, s);
        buildScanMinMax(m, mk, isMax, is64, w, c, s);
    } else if (name == kVirtualScanSum64) {
        buildScan64(m, un, w, c, s);
        buildScan64(m, mk, w, c, s);
    } else if (name.rfind(kVirtualIntReduce, 0) == 0) {
        const std::string op = name.substr(std::string(kVirtualIntReduce).size());
        buildIntReduce(m, un, op, w, c, s);
        buildIntReduce(m, mk, op, w, c, s);
    } else if (name == kVirtualScanSum || name == kVirtualScanProduct) {
        buildScan(m, un, name == kVirtualScanProduct, w, c, s);
        buildScan(m, mk, name == kVirtualScanProduct, w, c, s);
    } else {
        buildReduceF32(m, un, name.c_str(), w, c, s, false);
        buildReduceF32(m, mk, name.c_str(), w, c, s, true);
    }
    std::string tokens(stub->arg_size(), 'v');
    stub->addFnAttr("vector-function-abi-variant",
                    "_ZGV_LLVM_N" + sc + tokens + "_" + name + "(" + un->getName().str() + "),"
                    + "_ZGV_LLVM_M" + sc + tokens + "_" + name + "(" + mk->getName().str() + ")");
}



bool isSlotInvariant(llvm::Instruction& in) {
    for (llvm::Value* op : in.operands())
        if (llvm::isa<llvm::Instruction>(op) || llvm::isa<llvm::Argument>(op)) return false;
    if (auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(&in)) {
        switch (ii->getIntrinsicID()) {
            case llvm::Intrinsic::spv_resource_handlefrombinding:
            case llvm::Intrinsic::spv_thread_id_in_group:
            case llvm::Intrinsic::spv_thread_id:
            case llvm::Intrinsic::spv_group_id:
            case llvm::Intrinsic::spv_num_workgroups:
            case llvm::Intrinsic::spv_subgroup_local_invocation_id:
            case llvm::Intrinsic::spv_subgroup_size:
                return true;
            default:
                return false;
        }
    }
    if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&in))
        if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(ld->getPointerOperand()))
            return gv->getName().starts_with(kWorkgroupDimWitness)
                || gv->getName().starts_with("cajeta_spec_");
    return false;
}

// Each read of a handle, a builtin or a launch witness is redone at its use, so none is live
// across a barrier and fission never parks one in a slot.
void rematerializeInvariants(llvm::Function& f) {
    llvm::SmallVector<llvm::Instruction*, 16> defs;
    for (llvm::BasicBlock& bb : f)
        for (llvm::Instruction& in : bb)
            if (isSlotInvariant(in)) defs.push_back(&in);
    for (llvm::Instruction* def : defs) {
        for (llvm::Use& u : llvm::make_early_inc_range(def->uses())) {
            auto* user = llvm::cast<llvm::Instruction>(u.getUser());
            llvm::Instruction* at = user;
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(user))
                at = phi->getIncomingBlock(u)->getTerminator();
            llvm::Instruction* copy = def->clone();
            copy->insertBefore(at->getIterator());
            u.set(copy);
        }
        def->eraseFromParent();
    }
}

// The element a constant memset over all `n` elements of `elemTy` writes, or null.
llvm::Constant* memsetElement(llvm::MemSetInst* ms, llvm::Type* elemTy, uint64_t n) {
    if (!ms) return nullptr;
    auto* v = llvm::dyn_cast<llvm::ConstantInt>(ms->getValue());
    auto* len = llvm::dyn_cast<llvm::ConstantInt>(ms->getLength());
    const llvm::DataLayout& dl = ms->getModule()->getDataLayout();
    if (!v || !len || len->getZExtValue() != n * dl.getTypeAllocSize(elemTy)) return nullptr;
    if (v->isZero()) return llvm::Constant::getNullValue(elemTy);
    if (!elemTy->isIntegerTy() && !elemTy->isFloatingPointTy()) return nullptr;
    unsigned bits = elemTy->getPrimitiveSizeInBits();
    if (bits % 8 != 0) return nullptr;
    llvm::APInt splat = llvm::APInt::getSplat(bits, v->getValue().trunc(8));
    llvm::Constant* c = llvm::ConstantInt::get(ms->getContext(), splat);
    return elemTy->isIntegerTy() ? c : llvm::ConstantExpr::getBitCast(c, elemTy);
}

// SPIR-V has no array allocation: a context array of N slots becomes one [N x T] local.
bool fixArrayAllocas(llvm::Function& f, std::string* whyNot) {
    llvm::SmallVector<llvm::AllocaInst*, 8> arrays;
    for (llvm::BasicBlock& bb : f)
        for (llvm::Instruction& in : bb)
            if (auto* a = llvm::dyn_cast<llvm::AllocaInst>(&in); a && a->isArrayAllocation())
                arrays.push_back(a);
    for (llvm::AllocaInst* a : arrays) {
        auto* n = llvm::dyn_cast<llvm::ConstantInt>(a->getArraySize());
        if (!n) {
            *whyNot = "a per-slot local whose size is not a constant";
            return false;
        }
        llvm::IRBuilder<> b(a);
        llvm::Type* elemTy = a->getAllocatedType();
        auto* arrTy = llvm::ArrayType::get(elemTy, n->getZExtValue());
        llvm::AllocaInst* fixed = b.CreateAlloca(arrTy, nullptr, a->getName());
        fixed->setAlignment(a->getAlign());
        for (llvm::User* u : llvm::make_early_inc_range(a->users())) {
            auto* ui = llvm::cast<llvm::Instruction>(u);
            llvm::IRBuilder<> ub(ui);
            if (auto* g = llvm::dyn_cast<llvm::GetElementPtrInst>(ui);
                    g && g->getSourceElementType() == elemTy && g->getNumIndices() == 1) {
                llvm::Value* idx = g->getOperand(1);
                g->replaceAllUsesWith(ub.CreateInBoundsGEP(
                    arrTy, fixed, {llvm::ConstantInt::get(idx->getType(), 0), idx}, g->getName()));
                g->eraseFromParent();
            } else if (llvm::Constant* fill = memsetElement(llvm::dyn_cast<llvm::MemSetInst>(ui),
                                                             elemTy, n->getZExtValue())) {
                auto* ms = llvm::cast<llvm::MemSetInst>(ui);
                for (uint64_t k = 0; k < n->getZExtValue(); ++k)
                    ub.CreateStore(fill,
                                   ub.CreateConstInBoundsGEP2_32(arrTy, fixed, 0, (unsigned) k));
                ms->eraseFromParent();
            } else if (llvm::isa<llvm::LoadInst>(ui) || llvm::isa<llvm::StoreInst>(ui)) {
                ui->replaceUsesOfWith(a, ub.CreateConstInBoundsGEP2_32(arrTy, fixed, 0, 0));
            } else {
                std::string what = ui->getOpcodeName();
                if (auto* cb = llvm::dyn_cast<llvm::CallBase>(ui); cb && cb->getCalledFunction())
                    what += " " + cb->getCalledFunction()->getName().str();
                *whyNot = "a per-slot local addressed in a way a SPIR-V array cannot be (" + what + ")";
                return false;
            }
        }
        a->eraseFromParent();
    }
    return true;
}

// `gep T, (gep [N x T], a, 0, i), j` is `gep [N x T], a, 0, i + j`: SPIR-V cannot step a
// pointer to one element of a local array onto the next.
void foldElementGeps(llvm::Function& f) {
    for (bool again = true; again;) {
        again = false;
        for (llvm::BasicBlock& bb : f)
            for (llvm::Instruction& in : llvm::make_early_inc_range(bb)) {
                auto* g = llvm::dyn_cast<llvm::GetElementPtrInst>(&in);
                if (!g || g->getNumIndices() != 1) continue;
                auto* p = llvm::dyn_cast<llvm::GetElementPtrInst>(g->getPointerOperand());
                if (!p || p->getNumIndices() != 2) continue;
                auto* arr = llvm::dyn_cast<llvm::ArrayType>(p->getSourceElementType());
                if (!arr || arr->getElementType() != g->getSourceElementType()) continue;
                auto* z = llvm::dyn_cast<llvm::ConstantInt>(p->getOperand(1));
                if (!z || !z->isZero()) continue;
                llvm::IRBuilder<> b(g);
                llvm::Value* i = p->getOperand(2);
                llvm::Value* j = b.CreateSExtOrTrunc(g->getOperand(1), i->getType());
                llvm::Value* flat = b.CreateInBoundsGEP(arr, p->getPointerOperand(),
                                                        {z, b.CreateAdd(i, j)}, g->getName());
                g->replaceAllUsesWith(flat);
                g->eraseFromParent();
                again = true;
            }
    }
}

// Fission's work-item loops run a known C, 1 and 1 times: each is unrolled in full, so every
// context-array index becomes a constant and SROA can keep the slots in registers.
void markSlotLoopsForUnroll(llvm::Function& f) {
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    llvm::LLVMContext& ctx = f.getContext();
    for (llvm::Loop* top : li)
        for (llvm::Loop* l : llvm::depth_first(top)) {
            if (!l->getHeader()->getName().starts_with("wi.")) continue;
            llvm::BasicBlock* latch = l->getLoopLatch();
            if (!latch) continue;
            llvm::MDNode* id = llvm::MDNode::getDistinct(
                ctx, {nullptr, llvm::MDNode::get(ctx, {llvm::MDString::get(ctx, "llvm.loop.unroll.full")})});
            id->replaceOperandWith(0, id);
            latch->getTerminator()->setMetadata(llvm::LLVMContext::MD_loop, id);
        }
}

// A dynamic index into a local or workgroup array gains a zero loaded at the access, so loop
// strength reduction cannot turn it into a pointer induction variable SPIR-V cannot express.
void launderArrayIndices(llvm::Function& f) {
    llvm::Module& m = *f.getParent();
    llvm::Type* i32 = llvm::Type::getInt32Ty(f.getContext());
    llvm::Value* zero = nullptr;
    for (llvm::BasicBlock& bb : f)
        for (llvm::Instruction& in : bb) {
            auto* g = llvm::dyn_cast<llvm::GetElementPtrInst>(&in);
            if (!g || g->getNumIndices() < 2) continue;
            llvm::Value* base = g->getPointerOperand()->stripPointerCasts();
            auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(base);
            if (!llvm::isa<llvm::AllocaInst>(base) && !(gv && gv->getAddressSpace() == 3)) continue;
            llvm::Use& last = g->getOperandUse(g->getNumOperands() - 1);
            if (llvm::isa<llvm::Constant>(last.get())) continue;
            if (!zero)
                zero = new llvm::GlobalVariable(m, i32, false, llvm::GlobalValue::InternalLinkage,
                                                llvm::ConstantInt::get(i32, 0), "cajeta_vk_zero",
                                                nullptr, llvm::GlobalValue::NotThreadLocal, 10);
            llvm::IRBuilder<> b(g);
            llvm::LoadInst* z = b.CreateLoad(i32, zero, "vzero");
            z->setVolatile(true);
            last.set(b.CreateAdd(last.get(), b.CreateZExtOrTrunc(z, last.get()->getType())));
        }
}
// Builtin coordinates, descriptor handles and launch witnesses are the same for every slot.
void hoistInvariants(llvm::Function& f) {
    llvm::BasicBlock* entry = &f.getEntryBlock();
    llvm::SmallVector<llvm::Instruction*, 16> moves;
    for (llvm::BasicBlock& bb : f) {
        if (&bb == entry) continue;
        for (llvm::Instruction& in : bb) {
            bool invariantOperands = true;
            for (llvm::Value* op : in.operands())
                if (auto* oi = llvm::dyn_cast<llvm::Instruction>(op))
                    if (oi->getParent() != entry) invariantOperands = false;
            if (!invariantOperands) continue;
            if (auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(&in)) {
                switch (ii->getIntrinsicID()) {
                    case llvm::Intrinsic::spv_resource_handlefrombinding:
                    case llvm::Intrinsic::spv_thread_id_in_group:
                    case llvm::Intrinsic::spv_thread_id:
                    case llvm::Intrinsic::spv_group_id:
                    case llvm::Intrinsic::spv_num_workgroups:
                    case llvm::Intrinsic::spv_subgroup_local_invocation_id:
                    case llvm::Intrinsic::spv_subgroup_size:
                        moves.push_back(&in);
                        break;
                    default:
                        break;
                }
            } else if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&in)) {
                if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(ld->getPointerOperand()))
                    if (gv->getName().starts_with(kWorkgroupDimWitness)
                            || gv->getName().starts_with("cajeta_spec_"))
                        moves.push_back(&in);
            }
        }
    }
    for (llvm::Instruction* in : moves) in->moveBefore(entry->getTerminator()->getIterator());
}

struct BufferBase {
    llvm::CallInst* base;
    llvm::Value* handle;
    llvm::Function* getptr;
};

// Each descriptor element pointer becomes a GEP off one base in the entry block, so the
// vectorizer sees plain memory; restoreBufferAccesses turns each back after it has run.
std::vector<BufferBase> baseBufferAccesses(llvm::Function& f) {
    llvm::BasicBlock* entry = &f.getEntryBlock();
    std::vector<BufferBase> bases;
    llvm::SmallVector<llvm::CallInst*, 16> gps;
    for (llvm::BasicBlock& bb : f) {
        if (&bb == entry) continue;
        for (llvm::Instruction& in : bb)
            if (auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(&in))
                if (ii->getIntrinsicID() == llvm::Intrinsic::spv_resource_getpointer)
                    gps.push_back(ii);
    }
    for (llvm::CallInst* gp : gps) {
        llvm::Value* h = gp->getArgOperand(0);
        auto* hi = llvm::dyn_cast<llvm::Instruction>(h);
        if (hi && hi->getParent() != entry) continue;
        auto* tt = llvm::dyn_cast<llvm::TargetExtType>(h->getType());
        auto* arr = tt && tt->getNumTypeParameters() > 0
            ? llvm::dyn_cast<llvm::ArrayType>(tt->getTypeParameter(0)) : nullptr;
        if (!arr) continue;
        BufferBase* bb = nullptr;
        for (auto& x : bases)
            if (x.handle == h && x.getptr == gp->getCalledFunction()) bb = &x;
        if (!bb) {
            llvm::IRBuilder<> b(entry->getTerminator());
            llvm::CallInst* base = b.CreateCall(gp->getCalledFunction(),
                                                {h, b.getInt32(0)}, "vbuf.base");
            bases.push_back({base, h, gp->getCalledFunction()});
            bb = &bases.back();
        }
        llvm::IRBuilder<> b(gp);
        llvm::Value* g = b.CreateGEP(arr->getElementType(), bb->base, gp->getArgOperand(1),
                                     "vbuf.elem");
        gp->replaceAllUsesWith(g);
        gp->eraseFromParent();
    }
    return bases;
}

// Every address the vectorizer left off a base becomes a descriptor element pointer again.
bool restoreBufferAccesses(std::vector<BufferBase>& bases, std::string* whyNot) {
    for (BufferBase& bb : bases) {
        for (llvm::User* u : llvm::make_early_inc_range(bb.base->users())) {
            auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(u);
            if (!gep) continue;
            if (gep->getNumIndices() != 1 || gep->getType()->isVectorTy()) {
                *whyNot = "a buffer address the slot vectorizer widened";
                return false;
            }
            llvm::IRBuilder<> b(gep);
            llvm::Value* idx = b.CreateZExtOrTrunc(gep->getOperand(1), b.getInt32Ty());
            llvm::Value* p = b.CreateCall(bb.getptr, {bb.handle, idx}, "vbuf.ptr");
            gep->replaceAllUsesWith(p);
            gep->eraseFromParent();
        }
        for (llvm::User* u : bb.base->users())
            if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(u); ld && ld->getType()->isVectorTy()) {
                *whyNot = "a buffer load the slot vectorizer widened";
                return false;
            } else if (auto* st = llvm::dyn_cast<llvm::StoreInst>(u);
                       st && st->getValueOperand()->getType()->isVectorTy()) {
                *whyNot = "a buffer store the slot vectorizer widened";
                return false;
            }
        if (bb.base->use_empty()) bb.base->eraseFromParent();
    }
    return true;
}

// A scalar twin runs only when its index-overflow check fails, which needs an element index
// past 2^31, out of bounds on any buffer. Every path into one goes to its vector loop.
void retireScalarTwins(llvm::Function& f) {
    llvm::SmallVector<llvm::BasicBlock*, 4> twins;
    for (llvm::BasicBlock& bb : f)
        if (bb.getName().starts_with("scalar.ph")) twins.push_back(&bb);
    for (llvm::BasicBlock* twin : twins)
        for (llvm::BasicBlock* pred : llvm::to_vector(llvm::predecessors(twin))) {
            auto* br = llvm::dyn_cast<llvm::BranchInst>(pred->getTerminator());
            if (!br || !br->isConditional()) continue;
            llvm::BasicBlock* other = br->getSuccessor(0) == twin ? br->getSuccessor(1)
                                                                  : br->getSuccessor(0);
            twin->removePredecessor(pred);
            llvm::BranchInst::Create(other, br->getIterator());
            br->eraseFromParent();
        }
    llvm::removeUnreachableBlocks(f);
}

// The slot loop ending at `latch` vectorizes at exactly C, its slots independent.
void forceSlotLoop(llvm::Instruction* latch, unsigned c, llvm::LoopInfo& li) {
    llvm::LLVMContext& ctx = latch->getContext();
    llvm::Loop* loop = li.getLoopFor(latch->getParent());
    if (!loop) return;
    llvm::MDNode* group = llvm::MDNode::getDistinct(ctx, {});
    for (llvm::BasicBlock* bb : loop->blocks())
        for (llvm::Instruction& in : *bb)
            if (in.mayReadOrWriteMemory())
                in.setMetadata(llvm::LLVMContext::MD_access_group, group);
    auto md = [&](const char* key, llvm::Constant* v) {
        return llvm::MDNode::get(ctx, {llvm::MDString::get(ctx, key),
                                       llvm::ConstantAsMetadata::get(v)});
    };
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::SmallVector<llvm::Metadata*, 6> ops = {
        nullptr,
        md("llvm.loop.vectorize.width", llvm::ConstantInt::get(i32, c)),
        md("llvm.loop.vectorize.enable", llvm::ConstantInt::getTrue(ctx)),
        md("llvm.loop.interleave.count", llvm::ConstantInt::get(i32, 1)),
        llvm::MDNode::get(ctx, {llvm::MDString::get(ctx, "llvm.loop.parallel_accesses"), group}),
    };
    llvm::MDNode* id = llvm::MDNode::getDistinct(ctx, ops);
    id->replaceOperandWith(0, id);
    latch->setMetadata(llvm::LLVMContext::MD_loop, id);
}

void inlineHelpers(llvm::Function& f) {
    for (bool again = true; again;) {
        again = false;
        llvm::SmallVector<llvm::CallInst*, 16> calls;
        for (llvm::BasicBlock& bb : f)
            for (llvm::Instruction& in : bb)
                if (auto* cl = llvm::dyn_cast<llvm::CallInst>(&in))
                    if (llvm::Function* cf = cl->getCalledFunction())
                        if (!cf->isDeclaration() && cf != &f) calls.push_back(cl);
        for (llvm::CallInst* cl : calls) {
            llvm::InlineFunctionInfo ifi;
            if (llvm::InlineFunction(*cl, ifi).isSuccess()) again = true;
        }
    }
}

bool hasLoop(llvm::Function& f) {
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    return !li.empty();
}

bool reachesLoop(llvm::Function& f, llvm::SmallPtrSetImpl<llvm::Function*>& seen) {
    if (!seen.insert(&f).second) return false;
    if (hasLoop(f)) return true;
    for (llvm::BasicBlock& bb : f)
        for (llvm::Instruction& in : bb)
            if (auto* cl = llvm::dyn_cast<llvm::CallInst>(&in))
                if (llvm::Function* cf = cl->getCalledFunction())
                    if (!cf->isDeclaration() && reachesLoop(*cf, seen)) return true;
    return false;
}

bool isVirtualStub(llvm::Function* f) {
    return f->getName().starts_with(kVirtualPrefix);
}

// Rewrite each `vector.extract.last.active` as a select chain the scalarizer can split.
void expandLastActive(llvm::Function& f) {
    llvm::SmallVector<llvm::IntrinsicInst*, 4> found;
    for (llvm::BasicBlock& bb : f)
        for (llvm::Instruction& in : bb)
            if (auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(&in))
                if (ii->getIntrinsicID() == llvm::Intrinsic::experimental_vector_extract_last_active)
                    found.push_back(ii);
    for (llvm::IntrinsicInst* ii : found) {
        llvm::IRBuilder<> b(ii);
        llvm::Value* data = ii->getArgOperand(0);
        llvm::Value* mask = ii->getArgOperand(1);
        llvm::Value* r = ii->getArgOperand(2);
        unsigned n = llvm::cast<llvm::FixedVectorType>(data->getType())->getNumElements();
        for (unsigned i = 0; i < n; ++i)
            r = b.CreateSelect(b.CreateExtractElement(mask, uint64_t(i)),
                               b.CreateExtractElement(data, uint64_t(i)), r);
        ii->replaceAllUsesWith(r);
        ii->eraseFromParent();
    }
}

} // namespace

void finishNarrowKernel(llvm::Module& m, unsigned waveWidth, unsigned subgroup) {
    for (llvm::Function& stub : llvm::make_early_inc_range(m)) {
        if (!isVirtualStub(&stub) || !stub.isDeclaration()) continue;
        attachVariants(m, &stub, waveWidth, 1, subgroup);
        llvm::Function* one = m.getFunction(stub.getName().str() + "_v1");
        stub.removeFnAttr("vector-function-abi-variant");
        stub.setLinkage(llvm::GlobalValue::InternalLinkage);
        stub.addFnAttr(llvm::Attribute::AlwaysInline);
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(m.getContext(), "entry", &stub));
        std::vector<llvm::Value*> args;
        for (llvm::Argument& a : stub.args())
            args.push_back(b.CreateInsertElement(
                llvm::PoisonValue::get(llvm::FixedVectorType::get(a.getType(), 1)), &a, uint64_t(0)));
        b.CreateRet(b.CreateExtractElement(b.CreateCall(one, args), uint64_t(0)));
    }
}

llvm::Function* virtualWaveStub(llvm::Module& m, const char* name, llvm::Type* ret,
                                const std::vector<llvm::Type*>& args) {
    if (auto* f = m.getFunction(name)) return f;
    auto* f = llvm::Function::Create(llvm::FunctionType::get(ret, args, false),
                                     llvm::GlobalValue::ExternalLinkage, name, &m);
    f->setDoesNotThrow();
    f->setWillReturn();
    f->addFnAttr(llvm::Attribute::Convergent);
    f->setMemoryEffects(llvm::MemoryEffects::none());
    return f;
}

// True when a value of `f` (an argument, block or instruction) is used outside `f`.
static bool usedOutside(const llvm::Function& f) {
    auto outside = [&](const llvm::Value& v) {
        for (const llvm::User* u : v.users())
            if (auto* i = llvm::dyn_cast<llvm::Instruction>(u))
                if (i->getFunction() != &f) return true;
        return false;
    };
    for (const llvm::Argument& a : f.args())
        if (outside(a)) return true;
    for (const llvm::BasicBlock& bb : f) {
        if (outside(bb)) return true;
        for (const llvm::Instruction& i : bb)
            if (outside(i)) return true;
    }
    return false;
}

// True when `g`, or a function it calls, uses a value of `slot` (the virtual lane reads its argument).
static bool readsSlot(const llvm::Function& g, const llvm::Function& slot,
                      llvm::SmallPtrSetImpl<const llvm::Function*>& seen) {
    if (&g == &slot || g.isDeclaration() || !seen.insert(&g).second) return false;
    for (const llvm::BasicBlock& bb : g)
        for (const llvm::Instruction& in : bb) {
            for (const llvm::Value* op : in.operands()) {
                if (auto* a = llvm::dyn_cast<llvm::Argument>(op); a && a->getParent() == &slot) return true;
                if (auto* i = llvm::dyn_cast<llvm::Instruction>(op); i && i->getFunction() == &slot) return true;
            }
            if (auto* cl = llvm::dyn_cast<llvm::CallInst>(&in))
                if (const llvm::Function* cf = cl->getCalledFunction())
                    if (readsSlot(*cf, slot, seen)) return true;
        }
    return false;
}

// Inlines into `slot` every helper that reads its values, then erases those helpers once uncalled.
static void inlineSlotReaders(llvm::Function& slot) {
    auto reads = [&](const llvm::Function& g) {
        llvm::SmallPtrSet<const llvm::Function*, 8> seen;
        return readsSlot(g, slot, seen);
    };
    for (bool again = true; again;) {
        again = false;
        llvm::SmallVector<llvm::CallInst*, 8> calls;
        for (llvm::BasicBlock& bb : slot)
            for (llvm::Instruction& in : bb)
                if (auto* cl = llvm::dyn_cast<llvm::CallInst>(&in))
                    if (llvm::Function* cf = cl->getCalledFunction())
                        if (reads(*cf)) calls.push_back(cl);
        for (llvm::CallInst* cl : calls) {
            llvm::InlineFunctionInfo ifi;
            if (llvm::InlineFunction(*cl, ifi).isSuccess()) again = true;
        }
    }
    llvm::Module& m = *slot.getParent();
    for (bool again = true; again;) {
        again = false;
        for (llvm::Function& g : llvm::make_early_inc_range(m))
            if (&g != &slot && g.use_empty() && reads(g)) {
                g.eraseFromParent();
                again = true;
            }
    }
}

llvm::Function* buildVirtualEntry(llvm::Function* slotFn, llvm::Module& m,
                                  llvm::TargetMachine& tm, const std::string& entryName,
                                  unsigned waveWidth, unsigned subgroup, std::string* whyNot) {
    llvm::LLVMContext& ctx = m.getContext();
    const unsigned c = waveWidth / subgroup;
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    auto* entry = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false),
                                         llvm::Function::ExternalLinkage, entryName, &m);
    llvm::AttributeSet slotAttrs = slotFn->getAttributes().getFnAttrs();
    llvm::SmallPtrSet<llvm::Function*, 8> seen;
    const bool fission = cpu::usesBarrier(*slotFn) || reachesLoop(*slotFn, seen);
    if (fission) cpu::inlineAllocaTakingCallees(*slotFn);
    else inlineHelpers(*slotFn);
    inlineSlotReaders(*slotFn);
    rematerializeInvariants(*slotFn);
    auto fail = [&](const std::string& why) -> llvm::Function* {
        *whyNot = why;
        entry->eraseFromParent();
        if (slotFn->getParent() && !usedOutside(*slotFn)) slotFn->eraseFromParent();
        return nullptr;
    };

    std::vector<llvm::Instruction*> latches;
    llvm::Value* zero = llvm::ConstantInt::get(i32, 0);
    llvm::Value* one = llvm::ConstantInt::get(i32, 1);
    llvm::Value* cv = llvm::ConstantInt::get(i32, c);
    if (fission) {
        std::vector<llvm::UncondBrInst*> wi;
        std::vector<llvm::BasicBlock*> bars;
        cpu::FissionHooks hooks;
        hooks.keepSharedMemory = true;
        hooks.barrierBlocks = &bars;
        try {
            cpu::fissionBarrierKernel(slotFn, entry, 0, {zero, zero, zero}, {cv, one, one},
                                      {one, one, one}, m, &wi, nullptr,
                                      /*scaffoldUniformLoops=*/true, hooks);
        } catch (cajeta::Exception& e) {
            return fail("slot fission: " + e.getMessage());
        }
        llvm::Function* bar = llvm::Intrinsic::getOrInsertDeclaration(
            &m, llvm::Intrinsic::spv_group_memory_barrier_with_group_sync);
        for (llvm::BasicBlock* bb : bars) {
            llvm::IRBuilder<> b(&*bb->getFirstInsertionPt());
            b.CreateCall(bar, {});
        }
        latches.assign(wi.begin(), wi.end());
        if (usedOutside(*slotFn)) return fail("a helper still reads the slot function after fission");
        slotFn->eraseFromParent();
        inlineHelpers(*entry);
        std::string why;
        if (!fixArrayAllocas(*entry, &why)) {
            *whyNot = why;
            entry->eraseFromParent();
            return nullptr;
        }
    } else {
        llvm::BasicBlock* pre = llvm::BasicBlock::Create(ctx, "entry", entry);
        llvm::BasicBlock* loop = llvm::BasicBlock::Create(ctx, "slot", entry);
        llvm::BasicBlock* exit = llvm::BasicBlock::Create(ctx, "done", entry);
        llvm::IRBuilder<> b(pre);
        b.CreateBr(loop);
        b.SetInsertPoint(loop);
        llvm::PHINode* k = b.CreatePHI(i32, 2, "k");
        k->addIncoming(b.getInt32(0), pre);
        llvm::CallInst* call = b.CreateCall(slotFn, {k, zero, zero, zero, zero, zero, cv, one,
                                                     one, one, one, one});
        llvm::Value* next = b.CreateAdd(k, b.getInt32(1), "k.next");
        k->addIncoming(next, loop);
        latches.push_back(b.CreateCondBr(b.CreateICmpULT(next, b.getInt32(c)), loop, exit));
        b.SetInsertPoint(exit);
        b.CreateRetVoid();
        llvm::InlineFunctionInfo ifi;
        if (!llvm::InlineFunction(*call, ifi).isSuccess())
            return fail("the per-slot body could not be inlined into the slot loop");
        if (usedOutside(*slotFn)) return fail("a helper still reads the slot function after inlining");
        slotFn->eraseFromParent();
    }
    entry->setAttributes(llvm::AttributeList());
    for (const llvm::Attribute& a : slotAttrs) entry->addFnAttr(a);
    entry->addFnAttr("hlsl.shader", "compute");
    entry->addFnAttr("hlsl.numthreads", std::to_string(kVulkanLocalSizeX) + ",1,1");

    llvm::PassBuilder pb(&tm);
    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);
    {
        llvm::FunctionPassManager fpm;
        fpm.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
        fpm.addPass(llvm::PromotePass());
        llvm::ScalarizerPassOptions pre;
        pre.ScalarizeLoadStore = true;
        fpm.addPass(llvm::ScalarizerPass(pre));
        fpm.addPass(llvm::EarlyCSEPass());
        fpm.run(*entry, fam);
    }
    hoistInvariants(*entry);
    {
        llvm::FunctionPassManager cse;
        cse.addPass(llvm::EarlyCSEPass());
        cse.run(*entry, fam);
    }
    std::vector<BufferBase> bases = baseBufferAccesses(*entry);
    for (llvm::Function& stub : llvm::make_early_inc_range(m))
        if (isVirtualStub(&stub) && stub.isDeclaration())
            attachVariants(m, &stub, waveWidth, c, subgroup);
    {
        llvm::DominatorTree dt(*entry);
        llvm::LoopInfo li(dt);
        for (llvm::Instruction* latch : latches) forceSlotLoop(latch, c, li);
    }
    fam.clear();
    if (const char* dir = std::getenv("CAJETA_XPU_VK_VIRTUAL_DUMP")) {
        std::error_code ec;
        llvm::raw_fd_ostream os(std::string(dir) + "/" + entryName + ".prelv.ll", ec);
        if (!ec) m.print(os, nullptr);
    }

    llvm::FunctionPassManager fpm;
    fpm.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::LoopRotatePass()));
    fpm.addPass(llvm::LoopVectorizePass());
    fpm.run(*entry, fam);
    retireScalarTwins(*entry);
    expandLastActive(*entry);

    const std::string vsuf = "_v" + std::to_string(c), msuf = "_Mv" + std::to_string(c);
    for (llvm::BasicBlock& bb : *entry)
        for (llvm::Instruction& in : bb)
            if (auto* cl = llvm::dyn_cast<llvm::CallInst>(&in))
                if (llvm::Function* cf = cl->getCalledFunction())
                    if (isVirtualStub(cf) && !cf->getName().ends_with(vsuf)
                            && !cf->getName().ends_with(msuf)) {
                        *whyNot = cf->getName().str() + " was left per lane (the slot loop "
                                  "did not vectorize at " + std::to_string(c) + ")";
                        return nullptr;
                    }
    {
        llvm::SmallVector<llvm::CallInst*, 16> calls;
        for (llvm::BasicBlock& bb : *entry)
            for (llvm::Instruction& in : bb)
                if (auto* cl = llvm::dyn_cast<llvm::CallInst>(&in))
                    if (llvm::Function* cf = cl->getCalledFunction())
                        if (isVirtualStub(cf) && !cf->isDeclaration()) calls.push_back(cl);
        for (llvm::CallInst* cl : calls) {
            llvm::InlineFunctionInfo vi;
            llvm::InlineFunction(*cl, vi);
        }
        llvm::ScalarizerPassOptions so;
        so.ScalarizeMinBits = 0;
        so.ScalarizeLoadStore = true;
        llvm::FunctionPassManager split;
        split.addPass(llvm::ScalarizerPass(so));
        fam.clear();
        split.run(*entry, fam);
        foldElementGeps(*entry);
        if (!restoreBufferAccesses(bases, whyNot)) return nullptr;
        markSlotLoopsForUnroll(*entry);
        llvm::FunctionPassManager tidy;
        tidy.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::LoopFullUnrollPass(2)));
        tidy.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
        tidy.addPass(llvm::PromotePass());
        tidy.addPass(llvm::EarlyCSEPass());
        fam.clear();
        tidy.run(*entry, fam);
    }
    launderArrayIndices(*entry);
    return entry;
}


namespace {

// Whether stub `name`'s result is the same for every lane of the wave (a reduce or a ballot).
bool stubResultUniform(llvm::StringRef name) {
    return name == kVirtualReduceSumF32 || name == kVirtualReduceMaxF32 || name == kVirtualReduceMinF32
        || name == kVirtualBallot || name.starts_with(kVirtualIntReduce64) || name.starts_with(kVirtualIntReduce);
}

bool isBarrierMarker(llvm::Function* f) {
    return f && f->getName() == "__cajeta_xpu_cpu_barrier";
}

// The per-slot function run as C lanes in lockstep (gpu-kernel-parity 9.2.7): uniform values once, slot-varying
// ones once a lane; a lane-divergent region with no wave op and no barrier runs lane by lane.
class Lockstep {
public:
    Lockstep(llvm::Function& src, llvm::Function& dst, llvm::Module& m, unsigned w, unsigned c, unsigned s)
        : src_(src), dst_(dst), m_(m), ctx_(m.getContext()), w_(w), c_(c), s_(s) {}

    bool run(std::string* whyNot) {
        llvm::DominatorTree dt(src_);
        llvm::PostDominatorTree pdt(src_);
        llvm::LoopInfo li(dt);
        li_ = &li;
        for (llvm::Loop* l : li.getLoopsInPreorder())
            if (!l->isLCSSAForm(dt)) {
                *whyNot = "a loop whose values leave it other than through its exit phis (" + l->getHeader()->getName().str()
                          + ")";
                return false;
            }
        analyse(dt, pdt, li);
        if (!findRegions(dt, pdt, li, whyNot)) return false;
        if (!emit(whyNot)) return false;
        if (maskedTerminator_) {
            *whyNot = std::string("a ") + maskedTerminator_->getOpcodeName() + " in a masked region, or a loop with "
                      "no single latch";
            return false;
        }
        if (regionEscape_) {
            *whyNot = "a lane-divergent region with an edge out other than at its exit" + escapeWhere_;
            return false;
        }
        if (unmappedValue_ && !unmapped_) {
            std::string t;
            llvm::raw_string_ostream os(t);
            unmappedValue_->print(os);
            *whyNot = "a wave op input with no lockstep value: `" + t + "`";
            return false;
        }
        if (unmapped_) {
            std::string t;
            llvm::raw_string_ostream os(t);
            unmapped_->print(os);
            os << "` (operand ";
            if (unmappedOp_) unmappedOp_->printAsOperand(os, false);
            if (auto* oi = llvm::dyn_cast_or_null<llvm::Instruction>(unmappedOp_))
                os << " in " << oi->getParent()->getName();
            os << ")";
            *whyNot = "an operand with no lockstep value in `" + t;
            return false;
        }
        return true;
    }

private:
    struct Region {
        llvm::BasicBlock* from;                   // its terminator enters the region
        std::vector<llvm::BasicBlock*> entries;   // the region blocks `from` branches to
        llvm::BasicBlock* exit;                   // the immediate post-dominator; not in the region
        std::set<llvm::BasicBlock*> blocks;
        bool masked = false;                      // holds a wave op or barrier: linearized under lane masks
    };
    using Mask = std::vector<llvm::Value*>;

    bool varies(const llvm::Value* v) const { return varying_.count(v) != 0; }

    // The alloca a pointer is derived from through GEPs and casts, or null.
    static llvm::AllocaInst* rootAlloca(llvm::Value* p) {
        for (int i = 0; i < 16 && p; ++i) {
            if (auto* a = llvm::dyn_cast<llvm::AllocaInst>(p)) return a;
            if (auto* g = llvm::dyn_cast<llvm::GetElementPtrInst>(p)) { p = g->getPointerOperand(); continue; }
            if (auto* c = llvm::dyn_cast<llvm::CastInst>(p)) { p = c->getOperand(0); continue; }
            return nullptr;
        }
        return nullptr;
    }

    // The blocks reachable from `starts` before `stop`.
    static std::set<llvm::BasicBlock*> reach(const std::vector<llvm::BasicBlock*>& starts, llvm::BasicBlock* stop) {
        std::set<llvm::BasicBlock*> out;
        std::vector<llvm::BasicBlock*> work(starts.begin(), starts.end());
        while (!work.empty()) {
            llvm::BasicBlock* b = work.back();
            work.pop_back();
            if (b == stop || !out.insert(b).second) continue;
            for (llvm::BasicBlock* sb : llvm::successors(b)) work.push_back(sb);
        }
        return out;
    }

    static llvm::BasicBlock* ipdom(llvm::PostDominatorTree& pdt, llvm::BasicBlock* b) {
        auto* n = pdt.getNode(b);
        return n && n->getIDom() ? n->getIDom()->getBlock() : nullptr;
    }

    // Values that depend on the slot argument by data alone.
    void slotDependence(const std::vector<llvm::Instruction*>& order) {
        slotDep_.insert(src_.getArg(0));
        for (bool changed = true; changed;) {
            changed = false;
            for (llvm::Instruction* in : order) {
                if (slotDep_.count(in)) continue;
                for (llvm::Value* op : in->operands())
                    if (slotDep_.count(op)) { slotDep_.insert(in); changed = true; break; }
            }
        }
    }

    static bool isConstMultipleOf(llvm::Value* v, uint64_t w) {
        auto* c = llvm::dyn_cast<llvm::ConstantInt>(v);
        return c && c->getZExtValue() % w == 0;
    }

    // A slot-independent multiple of the wave width: a constant one, a product with one, a shift by at least its log,
    // or the logical block's x extent (a multiple of the wave in every virtual launch).
    bool waveMultiple(llvm::Value* v) const {
        if (slotDep_.count(v)) return false;
        if (isConstMultipleOf(v, w_)) return true;
        auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(v);
        if (!bo) return false;
        const unsigned logW = (unsigned) std::log2(w_);
        if (bo->getOpcode() == llvm::Instruction::Mul)
            return isConstMultipleOf(bo->getOperand(0), w_) || isConstMultipleOf(bo->getOperand(1), w_)
                || isBlockX(bo->getOperand(0)) || isBlockX(bo->getOperand(1));
        if (bo->getOpcode() == llvm::Instruction::Shl)
            if (auto* sh = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) return sh->getZExtValue() >= logW;
        return false;
    }

    // The logical block's x extent: the workgroup-size witness times C, as the virtual target forms it.
    bool isBlockX(llvm::Value* v) const {
        auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(v);
        if (!bo || bo->getOpcode() != llvm::Instruction::Mul) return false;
        for (unsigned i = 0; i < 2; ++i)
            if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(bo->getOperand(i)))
                if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(ld->getPointerOperand()))
                    if (gv->getName().starts_with(kWorkgroupDimWitness) && isConstMultipleOf(bo->getOperand(1 - i), c_))
                        return true;
        return false;
    }

    // Values of the form (a multiple of W) + (the logical lane): the slots of one invocation share the multiple.
    void alignedLanes(const std::vector<llvm::Instruction*>& order) {
        auto isSubLane = [&](llvm::Value* v) {
            auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(v);
            return bo && (bo->getOpcode() == llvm::Instruction::URem || bo->getOpcode() == llvm::Instruction::And)
                && !slotDep_.count(bo->getOperand(0))
                && ((bo->getOpcode() == llvm::Instruction::URem && isConstMultipleOf(bo->getOperand(1), s_)
                     && llvm::cast<llvm::ConstantInt>(bo->getOperand(1))->getZExtValue() == s_)
                    || (bo->getOpcode() == llvm::Instruction::And && llvm::isa<llvm::ConstantInt>(bo->getOperand(1))
                        && llvm::cast<llvm::ConstantInt>(bo->getOperand(1))->getZExtValue() == s_ - 1));
        };
        auto isSlotTimesS = [&](llvm::Value* v) {
            auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(v);
            if (!bo || bo->getOpcode() != llvm::Instruction::Mul) return false;
            for (unsigned i = 0; i < 2; ++i)
                if (bo->getOperand(i) == src_.getArg(0)) {
                    auto* c = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1 - i));
                    return c && c->getZExtValue() == s_;
                }
            return false;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (llvm::Instruction* in : order) {
                if (aligned_.count(in)) continue;
                bool al = false;
                if (auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(in); bo && bo->getOpcode() == llvm::Instruction::Add) {
                    llvm::Value* a = bo->getOperand(0);
                    llvm::Value* b = bo->getOperand(1);
                    al = (isSubLane(a) && isSlotTimesS(b)) || (isSubLane(b) && isSlotTimesS(a))
                      || (aligned_.count(a) && waveMultiple(b)) || (aligned_.count(b) && waveMultiple(a));
                } else if (llvm::isa<llvm::ZExtInst>(in) || llvm::isa<llvm::SExtInst>(in)) {
                    al = aligned_.count(in->getOperand(0)) != 0;
                }
                if (al) { aligned_.insert(in); changed = true; }
            }
        }
    }

    // `in` is the same for every slot although its operand is an aligned lane: a quotient by a multiple of W.
    bool waveQuotient(llvm::Instruction* in) const {
        auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(in);
        if (!bo || !aligned_.count(bo->getOperand(0)) || slotDep_.count(bo->getOperand(1))) return false;
        const unsigned logW = (unsigned) std::log2(w_);
        switch (bo->getOpcode()) {
            case llvm::Instruction::UDiv:
            case llvm::Instruction::SDiv:
                return isConstMultipleOf(bo->getOperand(1), w_);
            case llvm::Instruction::LShr:
            case llvm::Instruction::AShr:
                if (auto* c = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) return c->getZExtValue() >= logW;
                return false;
            case llvm::Instruction::And:
                if (auto* c = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) return (c->getZExtValue() & (w_ - 1)) == 0;
                return false;
            default:
                return false;
        }
    }

    // Slot-varying values: the slot argument and what depends on it by data, by a lane-divergent branch's join, or
    // by memory a lane-divergent region writes.
    void analyse(llvm::DominatorTree&, llvm::PostDominatorTree& pdt, llvm::LoopInfo&) {
        varying_.insert(src_.getArg(0));
        {
            std::vector<llvm::Instruction*> all;
            for (llvm::BasicBlock& bb : src_)
                for (llvm::Instruction& in : bb) all.push_back(&in);
            slotDependence(all);
            alignedLanes(all);
        }
        std::vector<llvm::Instruction*> order;
        llvm::ReversePostOrderTraversal<llvm::Function*> rpo(&src_);
        for (llvm::BasicBlock* bb : rpo)
            for (llvm::Instruction& in : *bb) order.push_back(&in);
        for (bool changed = true; changed;) {
            changed = false;
            std::set<llvm::BasicBlock*> joins, inDivergent;
            for (llvm::BasicBlock* bb : rpo) {
                auto* br = llvm::dyn_cast<llvm::BranchInst>(bb->getTerminator());
                if (!br || !br->isConditional() || !varies(br->getCondition())) continue;
                llvm::BasicBlock* p = ipdom(pdt, bb);
                if (p) joins.insert(p);
                std::vector<llvm::BasicBlock*> succ(llvm::succ_begin(bb), llvm::succ_end(bb));
                for (llvm::BasicBlock* r : reach(succ, p)) inDivergent.insert(r);
            }
            auto mark = [&](const llvm::Value* v) { if (varying_.insert(v).second) changed = true; };
            for (llvm::BasicBlock* b : inDivergent)
                for (llvm::Instruction& in : *b)
                    for (llvm::User* u : in.users())
                        if (auto* ui = llvm::dyn_cast<llvm::Instruction>(u); ui && !inDivergent.count(ui->getParent()))
                            mark(&in);
            for (llvm::Instruction* in : order) {
                if (auto* st = llvm::dyn_cast<llvm::StoreInst>(in)) {
                    if (llvm::AllocaInst* a = rootAlloca(st->getPointerOperand()))
                        if (varies(st->getValueOperand()) || varies(st->getPointerOperand())
                                || inDivergent.count(st->getParent()))
                            mark(a);
                    continue;
                }
                if (llvm::isa<llvm::AtomicRMWInst>(in) || llvm::isa<llvm::AtomicCmpXchgInst>(in)) { mark(in); continue; }
                if (auto* phi = llvm::dyn_cast<llvm::PHINode>(in)) {
                    bool v = joins.count(phi->getParent()) != 0;
                    for (llvm::Value* x : phi->incoming_values()) v = v || varies(x);
                    if (v) mark(phi);
                    continue;
                }
                if (auto* cl = llvm::dyn_cast<llvm::CallInst>(in)) {
                    llvm::Function* cf = cl->getCalledFunction();
                    if (cf && isVirtualStub(cf)) {
                        if (!stubResultUniform(cf->getName())) mark(cl);
                        continue;
                    }
                    if (cf && !cf->isIntrinsic() && !isBarrierMarker(cf)) { mark(cl); continue; }
                }
                if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(in)) {
                    llvm::AllocaInst* a = rootAlloca(ld->getPointerOperand());
                    if (varies(ld->getPointerOperand()) || (a && varies(a))) mark(ld);
                    continue;
                }
                if (auto* a = llvm::dyn_cast<llvm::AllocaInst>(in)) { (void) a; continue; }
                if (waveQuotient(in)) continue;
                for (llvm::Value* op : in->operands())
                    if (varies(op)) { mark(in); break; }
            }
            for (llvm::Instruction* in : order)
                if (llvm::isa<llvm::GetElementPtrInst>(in) || llvm::isa<llvm::CastInst>(in))
                    if (llvm::AllocaInst* a = rootAlloca(in))
                        if (varies(a)) mark(in);
        }
    }

    bool regionHasWaveOrBarrier(const std::set<llvm::BasicBlock*>& blocks) const {
        for (llvm::BasicBlock* b : blocks)
            for (llvm::Instruction& in : *b)
                if (auto* cl = llvm::dyn_cast<llvm::CallInst>(&in))
                    if (llvm::Function* cf = cl->getCalledFunction())
                        if (isVirtualStub(cf) || isBarrierMarker(cf)) return true;
        return false;
    }

    // The outermost lane-divergent regions, each to run lane by lane. A region whose exit edge loops back (a loop
    // with a lane-dependent exit) widens to the loop, entered from its preheader.
    bool findRegions(llvm::DominatorTree& dt, llvm::PostDominatorTree& pdt, llvm::LoopInfo& li, std::string* whyNot) {
        llvm::ReversePostOrderTraversal<llvm::Function*> rpo(&src_);
        for (llvm::BasicBlock* bb : rpo) {
            if (inRegion_.count(bb)) continue;
            auto* br = llvm::dyn_cast<llvm::BranchInst>(bb->getTerminator());
            if (!br || !br->isConditional() || !varies(br->getCondition())) continue;
            Region r;
            r.from = bb;
            r.exit = ipdom(pdt, bb);
            r.entries.assign(llvm::succ_begin(bb), llvm::succ_end(bb));
            r.blocks = reach(r.entries, r.exit);
            bool sese = !r.blocks.count(bb);
            for (llvm::BasicBlock* b : r.blocks) sese = sese && dt.dominates(bb, b);
            if (!sese) {
                llvm::Loop* l = li.getLoopFor(bb);
                while (l && !r.blocks.count(l->getHeader())) l = l->getParentLoop();
                while (l && l->getParentLoop() && r.blocks.count(l->getParentLoop()->getHeader()))
                    l = l->getParentLoop();
                llvm::BasicBlock* pre = l ? l->getLoopPreheader() : nullptr;
                if (!pre || inRegion_.count(pre)) {
                    *whyNot = "a lane-dependent branch whose region has no single entry";
                    return false;
                }
                r.from = pre;
                r.exit = ipdom(pdt, l->getHeader());
                r.entries = {l->getHeader()};
                r.blocks = reach(r.entries, r.exit);
                for (llvm::BasicBlock* b : r.blocks)
                    if (!dt.dominates(l->getHeader(), b)) {
                        *whyNot = "a lane-dependent loop whose region has no single entry";
                        return false;
                    }
            }
            if (!r.exit) {
                *whyNot = "a lane-dependent branch with no common exit";
                return false;
            }
            r.masked = regionHasWaveOrBarrier(r.blocks);
            for (llvm::BasicBlock* b : r.blocks) inRegion_.insert(b);
            regionFrom_[r.from] = regions_.size();
            regions_.push_back(std::move(r));
        }
        return true;
    }

    llvm::Value* uni(llvm::Value* v) {
        if (llvm::isa<llvm::Constant>(v) || llvm::isa<llvm::BasicBlock>(v) || llvm::isa<llvm::InlineAsm>(v)
                || llvm::isa<llvm::MetadataAsValue>(v))
            return v;
        if (auto* a = llvm::dyn_cast<llvm::Argument>(v)) return argValue(a, 0);
        auto it = uni_.find(v);
        return it == uni_.end() ? nullptr : it->second;
    }

    llvm::Value* lane(llvm::Value* v, unsigned k) {
        if (auto* a = llvm::dyn_cast<llvm::Argument>(v)) return argValue(a, k);
        auto it = lanes_.find(v);
        if (it != lanes_.end()) return it->second[k];
        return uni(v);
    }

    // The slot function's coordinates: (slot, tid.y, tid.z, ctaid xyz, ntid xyz, nctaid xyz) as the slot loop passed.
    llvm::Value* argValue(llvm::Argument* a, unsigned k) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx_);
        switch (a->getArgNo()) {
            case 0: return llvm::ConstantInt::get(i32, k);
            case 6: return llvm::ConstantInt::get(i32, c_);
            case 7: case 8: case 9: case 10: case 11: return llvm::ConstantInt::get(i32, 1);
            default: return llvm::ConstantInt::get(i32, 0);
        }
    }

    // `in` cloned at `b` with operands taken from lane `k` (or the uniform map when `k` < 0).
    llvm::Instruction* cloneAt(llvm::IRBuilder<>& b, llvm::Instruction* in, int k) {
        llvm::Instruction* c = in->clone();
        for (unsigned i = 0; i < c->getNumOperands(); ++i) {
            llvm::Value* op = in->getOperand(i);
            if (llvm::isa<llvm::BasicBlock>(op)) continue;
            llvm::Value* nv = k < 0 ? uni(op) : lane(op, (unsigned) k);
            if (!nv) {
                unmapped_ = in;
                unmappedOp_ = op;
                nv = llvm::PoisonValue::get(op->getType());
            }
            c->setOperand(i, nv);
        }
        b.Insert(c);
        if (in->hasName()) c->setName(in->getName() + (k < 0 ? "" : ".l" + std::to_string(k)));
        return c;
    }

    llvm::Value* vectorOf(llvm::IRBuilder<>& b, llvm::Value* v) {
        auto* vt = llvm::FixedVectorType::get(v->getType(), c_);
        llvm::Value* r = llvm::PoisonValue::get(vt);
        for (unsigned k = 0; k < c_; ++k) {
            llvm::Value* x = lane(v, k);
            if (!x) {
                unmappedValue_ = v;
                x = llvm::PoisonValue::get(v->getType());
            }
            r = b.CreateInsertElement(r, x, uint64_t(k));
        }
        return r;
    }

    llvm::Function* variantOf(llvm::Function* stub) {
        const std::string vn = stub->getName().str() + "_v" + std::to_string(c_);
        llvm::Function* v = m_.getFunction(vn);
        if (!v || v->empty()) {
            attachVariants(m_, stub, w_, c_, s_);
            v = m_.getFunction(vn);
        }
        return v;
    }

    void emitLockstep(llvm::IRBuilder<>& b, llvm::Instruction* in) {
        if (auto* cl = llvm::dyn_cast<llvm::CallInst>(in)) {
            llvm::Function* cf = cl->getCalledFunction();
            if (cf && isVirtualStub(cf)) {
                std::vector<llvm::Value*> args;
                for (llvm::Value* a : cl->args()) args.push_back(vectorOf(b, a));
                llvm::Value* r = b.CreateCall(variantOf(cf), args, cl->getName());
                if (varies(cl)) {
                    std::vector<llvm::Value*> ls;
                    for (unsigned k = 0; k < c_; ++k) ls.push_back(b.CreateExtractElement(r, uint64_t(k)));
                    lanes_[cl] = ls;
                } else {
                    uni_[cl] = b.CreateExtractElement(r, uint64_t(0));
                }
                return;
            }
            if (isBarrierMarker(cf)) {
                b.CreateCall(llvm::Intrinsic::getOrInsertDeclaration(
                    &m_, llvm::Intrinsic::spv_group_memory_barrier_with_group_sync), {});
                return;
            }
        }
        if (auto* a = llvm::dyn_cast<llvm::AllocaInst>(in)) {
            llvm::BasicBlock& eBB = dst_.getEntryBlock();
            llvm::IRBuilder<> eb(&eBB, eBB.getFirstInsertionPt());
            if (!varies(a)) { uni_[a] = cloneAt(eb, a, -1); return; }
            std::vector<llvm::Value*> ls;
            for (unsigned k = 0; k < c_; ++k) ls.push_back(cloneAt(eb, a, (int) k));
            lanes_[a] = ls;
            return;
        }
        bool anyLaned = false, onlyAnalysed = true;
        for (llvm::Value* op : in->operands())
            if (laned(op)) {
                anyLaned = true;
                onlyAnalysed = onlyAnalysed && varies(op);
            }
        if (!varies(in) && !anyLaned) {
            llvm::Instruction* c = cloneAt(b, in, -1);
            if (!in->getType()->isVoidTy()) uni_[in] = c;
            return;
        }
        if (!varies(in) && onlyAnalysed && !in->getType()->isVoidTy() && !in->mayHaveSideEffects()) {
            uni_[in] = cloneAt(b, in, 0);
            return;
        }
        std::vector<llvm::Value*> ls;
        for (unsigned k = 0; k < c_; ++k) ls.push_back(cloneAt(b, in, (int) k));
        if (!in->getType()->isVoidTy()) lanes_[in] = ls;
    }

    // Lane `k`'s copy of region `r`, entered from `enter` and leaving to `out`; the values of `r.exit`'s phis on
    // this lane's way out are recorded for the exit.
    void emitRegionLane(Region& r, unsigned k, llvm::BasicBlock* enter, llvm::BasicBlock* out) {
        std::map<llvm::BasicBlock*, llvm::BasicBlock*> bmap;
        for (llvm::BasicBlock* b : r.blocks)
            bmap[b] = llvm::BasicBlock::Create(ctx_, b->getName() + ".l" + std::to_string(k), &dst_);
        llvm::BasicBlock* exitK = llvm::BasicBlock::Create(ctx_, "region.out.l" + std::to_string(k), &dst_);
        llvm::ValueToValueMapTy vm;
        auto resolve = [&](llvm::Value* v) -> llvm::Value* {
            auto it = vm.find(v);
            if (it != vm.end()) return it->second;
            if (llvm::isa<llvm::Constant>(v) || llvm::isa<llvm::MetadataAsValue>(v)) return v;
            return lane(v, k);
        };
        auto target = [&](llvm::BasicBlock* s) {
            auto it = bmap.find(s);
            if (s == r.exit) return exitK;
            if (it == bmap.end()) {
                if (!regionEscape_) escapeWhere_ = " (to " + s->getName().str() + ", region from "
                                                   + r.from->getName().str() + ")";
                regionEscape_ = true;
                return exitK;
            }
            return it->second;
        };
        {
            llvm::IRBuilder<> b(enter);
            llvm::Instruction* term = r.from->getTerminator();
            if (auto* br = llvm::dyn_cast<llvm::BranchInst>(term); br && br->isConditional()
                    && r.blocks.count(br->getSuccessor(0)) + r.blocks.count(br->getSuccessor(1))
                           + (br->getSuccessor(0) == r.exit) + (br->getSuccessor(1) == r.exit) == 2)
                b.CreateCondBr(resolve(br->getCondition()), target(br->getSuccessor(0)), target(br->getSuccessor(1)));
            else
                b.CreateBr(target(r.entries.front()));
        }
        llvm::ReversePostOrderTraversal<llvm::Function*> rpo(&src_);
        std::vector<llvm::PHINode*> phis;
        for (llvm::BasicBlock* sb : rpo) {
            if (!r.blocks.count(sb)) continue;
            llvm::IRBuilder<> b(bmap[sb]);
            for (llvm::Instruction& in : *sb) {
                llvm::Instruction* c = in.clone();
                if (in.hasName()) c->setName(in.getName() + ".l" + std::to_string(k));
                b.Insert(c);
                vm[&in] = c;
                if (auto* phi = llvm::dyn_cast<llvm::PHINode>(c)) phis.push_back(phi);
            }
        }
        for (llvm::BasicBlock* sb : r.blocks) {
            for (llvm::Instruction& c : *bmap[sb]) {
                if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&c)) {
                    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
                        llvm::BasicBlock* ib = phi->getIncomingBlock(i);
                        auto bi = bmap.find(ib);
                        if (ib != r.from && bi == bmap.end()) { regionEscape_ = true; continue; }
                        phi->setIncomingBlock(i, ib == r.from ? enter : bi->second);
                        phi->setIncomingValue(i, resolve(phi->getIncomingValue(i)));
                    }
                    continue;
                }
                for (unsigned i = 0; i < c.getNumOperands(); ++i) {
                    llvm::Value* op = c.getOperand(i);
                    if (auto* ob = llvm::dyn_cast<llvm::BasicBlock>(op)) { c.setOperand(i, target(ob)); continue; }
                    c.setOperand(i, resolve(op));
                }
            }
        }
        llvm::IRBuilder<> xb(exitK);
        for (llvm::PHINode& p : r.exit->phis()) {
            llvm::PHINode* np = xb.CreatePHI(p.getType(), 2, p.getName() + ".l" + std::to_string(k));
            for (unsigned i = 0; i < p.getNumIncomingValues(); ++i) {
                llvm::BasicBlock* ib = p.getIncomingBlock(i);
                if (ib == r.from) np->addIncoming(resolve(p.getIncomingValue(i)), enter);
                else if (r.blocks.count(ib)) np->addIncoming(resolve(p.getIncomingValue(i)), bmap[ib]);
            }
            exitVals_[&p].resize(c_);
            exitVals_[&p][k] = np;
        }
        xb.CreateBr(out);
        for (llvm::BasicBlock* sb : r.blocks)
            for (llvm::Instruction& in : *sb)
                for (llvm::User* u : in.users())
                    if (auto* ui = llvm::dyn_cast<llvm::Instruction>(u); ui && !r.blocks.count(ui->getParent())) {
                        auto& ls = lanes_[&in];
                        ls.resize(c_);
                        ls[k] = vm[&in];
                        break;
                    }
    }

    // ---- lane masks (9.2.7.4) ---------------------------------------- //
    Mask allOn() const { return Mask(c_, llvm::ConstantInt::getTrue(ctx_)); }

    Mask lanesOf(llvm::Value* cond) {
        Mask m(c_);
        for (unsigned k = 0; k < c_; ++k) {
            llvm::Value* v = lane(cond, k);
            if (!v) { unmappedValue_ = cond; v = llvm::ConstantInt::getFalse(ctx_); }
            m[k] = v;
        }
        return m;
    }

    Mask andM(llvm::IRBuilder<>& b, const Mask& x, const Mask& y) {
        Mask m(c_);
        for (unsigned k = 0; k < c_; ++k) m[k] = b.CreateAnd(x[k], y[k]);
        return m;
    }
    Mask orM(llvm::IRBuilder<>& b, const Mask& x, const Mask& y) {
        Mask m(c_);
        for (unsigned k = 0; k < c_; ++k) m[k] = b.CreateOr(x[k], y[k]);
        return m;
    }
    Mask notM(llvm::IRBuilder<>& b, const Mask& x) {
        Mask m(c_);
        for (unsigned k = 0; k < c_; ++k) m[k] = b.CreateNot(x[k]);
        return m;
    }
    llvm::Value* anyOf(llvm::IRBuilder<>& b, const Mask& x) {
        llvm::Value* r = x[0];
        for (unsigned k = 1; k < c_; ++k) r = b.CreateOr(r, x[k]);
        return r;
    }

    // `body` once a lane whose mask bit is set, in lane order; each result (poison where the lane is off).
    std::vector<llvm::Value*> guardedLanes(llvm::IRBuilder<>& b, const Mask& m, llvm::Type* ty,
                                           const std::function<llvm::Value*(llvm::IRBuilder<>&, unsigned)>& body) {
        std::vector<llvm::Value*> out(c_, nullptr);
        for (unsigned k = 0; k < c_; ++k) {
            llvm::BasicBlock* cur = b.GetInsertBlock();
            llvm::BasicBlock* on = llvm::BasicBlock::Create(ctx_, "m.on", &dst_);
            llvm::BasicBlock* join = llvm::BasicBlock::Create(ctx_, "m.join", &dst_);
            b.CreateCondBr(m[k], on, join);
            b.SetInsertPoint(on);
            llvm::Value* r = body(b, k);
            llvm::BasicBlock* onEnd = b.GetInsertBlock();
            b.CreateBr(join);
            b.SetInsertPoint(join);
            if (!ty->isVoidTy()) {
                llvm::PHINode* phi = b.CreatePHI(ty, 2);
                phi->addIncoming(r, onEnd);
                phi->addIncoming(llvm::PoisonValue::get(ty), cur);
                out[k] = phi;
            }
        }
        return out;
    }

    // `body` once when any lane's mask bit is set; its result (poison when none is).
    llvm::Value* guardedOnce(llvm::IRBuilder<>& b, const Mask& m, llvm::Type* ty,
                             const std::function<llvm::Value*(llvm::IRBuilder<>&)>& body) {
        llvm::BasicBlock* cur = b.GetInsertBlock();
        llvm::BasicBlock* on = llvm::BasicBlock::Create(ctx_, "m.any", &dst_);
        llvm::BasicBlock* join = llvm::BasicBlock::Create(ctx_, "m.anyjoin", &dst_);
        b.CreateCondBr(anyOf(b, m), on, join);
        b.SetInsertPoint(on);
        llvm::Value* r = body(b);
        llvm::BasicBlock* onEnd = b.GetInsertBlock();
        b.CreateBr(join);
        b.SetInsertPoint(join);
        if (ty->isVoidTy()) return nullptr;
        llvm::PHINode* phi = b.CreatePHI(ty, 2);
        phi->addIncoming(r, onEnd);
        phi->addIncoming(llvm::PoisonValue::get(ty), cur);
        return phi;
    }

    void setLanes(llvm::Value* v, std::vector<llvm::Value*> ls) { lanes_[v] = std::move(ls); }

    // Whether `v` was emitted once a slot (the slot argument always is).
    bool laned(const llvm::Value* v) const { return v == src_.getArg(0) || lanes_.count(v) != 0; }

    // `in` under mask `m`: memory, atomics and calls only on set lanes; wave ops through their masked variants.
    void emitMaskedInst(llvm::IRBuilder<>& b, llvm::Instruction* in, const Mask& m) {
        auto anyVaries = [&]() {
            for (llvm::Value* op : in->operands())
                if (laned(op)) return true;
            return false;
        };
        if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(in)) {
            if (laned(ld->getPointerOperand()) || varies(ld)) {
                setLanes(ld, guardedLanes(b, m, ld->getType(), [&](llvm::IRBuilder<>& lb, unsigned k) {
                    return cloneAt(lb, ld, (int) k);
                }));
            } else {
                uni_[ld] = guardedOnce(b, m, ld->getType(), [&](llvm::IRBuilder<>& lb) {
                    return cloneAt(lb, ld, -1);
                });
            }
            return;
        }
        if (llvm::isa<llvm::StoreInst>(in) || llvm::isa<llvm::AtomicRMWInst>(in)
                || llvm::isa<llvm::AtomicCmpXchgInst>(in)) {
            const bool perLane = anyVaries() || !llvm::isa<llvm::StoreInst>(in);
            if (perLane) {
                auto r = guardedLanes(b, m, in->getType(), [&](llvm::IRBuilder<>& lb, unsigned k) {
                    return cloneAt(lb, in, (int) k);
                });
                if (!in->getType()->isVoidTy()) setLanes(in, r);
            } else {
                guardedOnce(b, m, in->getType(), [&](llvm::IRBuilder<>& lb) { return cloneAt(lb, in, -1); });
            }
            return;
        }
        if (auto* cl = llvm::dyn_cast<llvm::CallInst>(in)) {
            llvm::Function* cf = cl->getCalledFunction();
            if (cf && isVirtualStub(cf)) {
                std::vector<llvm::Value*> args;
                for (llvm::Value* a : cl->args()) args.push_back(vectorOf(b, a));
                auto* mt = llvm::FixedVectorType::get(llvm::Type::getInt1Ty(ctx_), c_);
                llvm::Value* mv = llvm::PoisonValue::get(mt);
                for (unsigned k = 0; k < c_; ++k) mv = b.CreateInsertElement(mv, m[k], uint64_t(k));
                args.push_back(mv);
                variantOf(cf);
                llvm::Function* mk = m_.getFunction(cf->getName().str() + "_Mv" + std::to_string(c_));
                llvm::Value* r = b.CreateCall(mk, args, cl->getName());
                std::vector<llvm::Value*> ls;
                for (unsigned k = 0; k < c_; ++k) ls.push_back(b.CreateExtractElement(r, uint64_t(k)));
                setLanes(cl, ls);
                return;
            }
            if (isBarrierMarker(cf)) {
                emitLockstep(b, in);
                return;
            }
            if (cf && !cf->isIntrinsic()) {
                auto r = guardedLanes(b, m, in->getType(), [&](llvm::IRBuilder<>& lb, unsigned k) {
                    return cloneAt(lb, in, (int) k);
                });
                if (!in->getType()->isVoidTy()) setLanes(in, r);
                return;
            }
        }
        emitLockstep(b, in);
    }

    void addEdge(llvm::IRBuilder<>& b, llvm::BasicBlock* y, llvm::BasicBlock* x, const Mask& m) {
        edgeM_[{y, x}] = m;
        if (!loopStack_.empty() && loopStack_.back()->contains(y) && !loopStack_.back()->contains(x)) return;
        auto it = blockM_.find(x);
        blockM_[x] = it == blockM_.end() ? m : orM(b, it->second, m);
    }

    // The lane values of `phi` in block `x`: for each lane, the incoming value along the edge that lane took.
    std::vector<llvm::Value*> joinLanes(llvm::IRBuilder<>& b, llvm::PHINode* phi, llvm::BasicBlock* x) {
        std::vector<llvm::Value*> out(c_);
        for (unsigned k = 0; k < c_; ++k) {
            llvm::Value* r = llvm::PoisonValue::get(phi->getType());
            for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
                llvm::BasicBlock* y = phi->getIncomingBlock(i);
                auto em = edgeM_.find({y, x});
                if (em == edgeM_.end()) continue;
                auto ov = edgeVal_.find({phi, y});
                llvm::Value* v = ov != edgeVal_.end() ? ov->second[k] : lane(phi->getIncomingValue(i), k);
                if (!v) { unmappedValue_ = phi->getIncomingValue(i); continue; }
                r = b.CreateSelect(em->second[k], v, r);
            }
            out[k] = r;
        }
        return out;
    }

    void emitMaskedBlock(llvm::IRBuilder<>& b, llvm::BasicBlock* x, const std::set<llvm::BasicBlock*>& scope,
                         llvm::BasicBlock* exit) {
        Mask m = blockM_.count(x) ? blockM_[x] : Mask(c_, llvm::ConstantInt::getFalse(ctx_));
        for (llvm::Instruction& in : *x) {
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&in)) {
                if (!lanes_.count(phi)) setLanes(phi, joinLanes(b, phi, x));
                continue;
            }
            if (in.isTerminator()) break;
            emitMaskedInst(b, &in, m);
        }
        auto* br = llvm::dyn_cast<llvm::BranchInst>(x->getTerminator());
        if (!br) { maskedTerminator_ = x->getTerminator(); return; }
        if (!br->isConditional()) {
            addEdge(b, x, br->getSuccessor(0), m);
            return;
        }
        Mask c = lanesOf(br->getCondition());
        addEdge(b, x, br->getSuccessor(0), andM(b, m, c));
        addEdge(b, x, br->getSuccessor(1), andM(b, m, notM(b, c)));
        (void) scope;
        (void) exit;
    }

    void emitMaskedSeq(llvm::IRBuilder<>& b, const std::set<llvm::BasicBlock*>& scope, llvm::BasicBlock* exit,
                       llvm::Loop* within) {
        llvm::ReversePostOrderTraversal<llvm::Function*> rpo(&src_);
        std::set<llvm::BasicBlock*> done;
        for (llvm::BasicBlock* x : rpo) {
            if (!scope.count(x) || done.count(x)) continue;
            llvm::Loop* outer = nullptr;
            for (llvm::Loop* l = li_->getLoopFor(x); l && l != within; l = l->getParentLoop())
                if (scope.count(l->getHeader())) outer = l;
            if (outer && outer->getHeader() == x) {
                emitMaskedLoop(b, outer, scope, exit);
                for (llvm::BasicBlock* lb : outer->blocks()) done.insert(lb);
                continue;
            }
            if (outer) continue;
            emitMaskedBlock(b, x, scope, exit);
            done.insert(x);
        }
    }

    // Loop `l` under masks: it runs while any lane is active; a lane's exit and the values it leaves with are kept
    // from the iteration it left.
    void emitMaskedLoop(llvm::IRBuilder<>& b, llvm::Loop* l, const std::set<llvm::BasicBlock*>& scope,
                        llvm::BasicBlock* exit) {
        llvm::BasicBlock* header = l->getHeader();
        llvm::BasicBlock* latch = l->getLoopLatch();
        if (!latch) { maskedTerminator_ = header->getTerminator(); return; }
        Mask entry = blockM_.count(header) ? blockM_[header] : Mask(c_, llvm::ConstantInt::getFalse(ctx_));
        llvm::BasicBlock* pre = b.GetInsertBlock();
        llvm::BasicBlock* hd = llvm::BasicBlock::Create(ctx_, "ml.head", &dst_);
        b.CreateBr(hd);
        b.SetInsertPoint(hd);
        llvm::Type* i1 = llvm::Type::getInt1Ty(ctx_);
        Mask active(c_);
        std::vector<llvm::PHINode*> activePhi(c_);
        for (unsigned k = 0; k < c_; ++k) {
            activePhi[k] = b.CreatePHI(i1, 2, "ml.active");
            activePhi[k]->addIncoming(entry[k], pre);
            active[k] = activePhi[k];
        }
        struct HeaderPhi { llvm::PHINode* src; std::vector<llvm::PHINode*> lanes; };
        std::vector<HeaderPhi> hphis;
        for (llvm::PHINode& p : header->phis()) {
            HeaderPhi h{&p, {}};
            for (unsigned k = 0; k < c_; ++k) {
                llvm::PHINode* np = b.CreatePHI(p.getType(), 2, p.getName());
                for (unsigned i = 0; i < p.getNumIncomingValues(); ++i)
                    if (!l->contains(p.getIncomingBlock(i))) {
                        llvm::Value* v = lane(p.getIncomingValue(i), k);
                        np->addIncoming(v ? v : llvm::PoisonValue::get(p.getType()), pre);
                    }
                h.lanes.push_back(np);
            }
            setLanes(&p, std::vector<llvm::Value*>(h.lanes.begin(), h.lanes.end()));
            hphis.push_back(h);
        }
        llvm::SmallVector<std::pair<llvm::BasicBlock*, llvm::BasicBlock*>, 4> exits;
        l->getExitEdges(exits);
        struct ExitAcc { llvm::BasicBlock* y; llvm::BasicBlock* e; std::vector<llvm::PHINode*> mask;
                         std::vector<std::pair<llvm::PHINode*, std::vector<llvm::PHINode*>>> vals; };
        std::vector<ExitAcc> accs;
        for (auto& [y, e] : exits) {
            ExitAcc a{y, e, {}, {}};
            for (unsigned k = 0; k < c_; ++k) {
                llvm::PHINode* pm = b.CreatePHI(i1, 2, "ml.left");
                pm->addIncoming(llvm::ConstantInt::getFalse(ctx_), pre);
                a.mask.push_back(pm);
            }
            for (llvm::PHINode& p : e->phis()) {
                std::vector<llvm::PHINode*> v;
                for (unsigned k = 0; k < c_; ++k) {
                    llvm::PHINode* pv = b.CreatePHI(p.getType(), 2, p.getName() + ".left");
                    pv->addIncoming(llvm::PoisonValue::get(p.getType()), pre);
                    v.push_back(pv);
                }
                a.vals.push_back({&p, v});
            }
            accs.push_back(std::move(a));
        }
        blockM_[header] = active;
        loopStack_.push_back(l);
        std::set<llvm::BasicBlock*> body(l->block_begin(), l->block_end());
        for (llvm::BasicBlock* bb : body) if (bb != header) blockM_.erase(bb);
        emitMaskedSeq(b, body, header, l);
        loopStack_.pop_back();
        Mask cont = edgeM_.count({latch, header}) ? edgeM_[{latch, header}] : Mask(c_, llvm::ConstantInt::getFalse(ctx_));
        llvm::BasicBlock* tail = b.GetInsertBlock();
        for (unsigned k = 0; k < c_; ++k) activePhi[k]->addIncoming(cont[k], tail);
        for (HeaderPhi& h : hphis)
            for (unsigned k = 0; k < c_; ++k) {
                llvm::Value* v = lane(h.src->getIncomingValueForBlock(latch), k);
                h.lanes[k]->addIncoming(v ? v : llvm::PoisonValue::get(h.src->getType()), tail);
            }
        std::vector<Mask> finalMask;
        std::vector<std::vector<std::vector<llvm::Value*>>> finalVals;
        for (ExitAcc& a : accs) {
            Mask now = edgeM_.count({a.y, a.e}) ? edgeM_[{a.y, a.e}] : Mask(c_, llvm::ConstantInt::getFalse(ctx_));
            Mask fm(c_);
            for (unsigned k = 0; k < c_; ++k) {
                fm[k] = b.CreateOr(a.mask[k], now[k]);
                a.mask[k]->addIncoming(fm[k], tail);
            }
            std::vector<std::vector<llvm::Value*>> fv;
            for (auto& [p, v] : a.vals) {
                std::vector<llvm::Value*> lanesNow(c_);
                for (unsigned k = 0; k < c_; ++k) {
                    llvm::Value* x = lane(p->getIncomingValueForBlock(a.y), k);
                    if (!x) x = llvm::PoisonValue::get(p->getType());
                    lanesNow[k] = b.CreateSelect(now[k], x, v[k]);
                    v[k]->addIncoming(lanesNow[k], tail);
                }
                fv.push_back(lanesNow);
            }
            finalMask.push_back(fm);
            finalVals.push_back(fv);
        }
        llvm::BasicBlock* after = llvm::BasicBlock::Create(ctx_, "ml.done", &dst_);
        b.CreateCondBr(anyOf(b, cont), hd, after);
        b.SetInsertPoint(after);
        for (size_t i = 0; i < accs.size(); ++i) {
            ExitAcc& a = accs[i];
            edgeM_[{a.y, a.e}] = finalMask[i];
            auto it = blockM_.find(a.e);
            blockM_[a.e] = it == blockM_.end() ? finalMask[i] : orM(b, it->second, finalMask[i]);
            for (size_t j = 0; j < a.vals.size(); ++j) edgeVal_[{a.vals[j].first, a.y}] = finalVals[i][j];
        }
        (void) scope;
        (void) exit;
    }

    // Region `r` linearized under lane masks, from the current block; the lane values of its exit's phis recorded.
    void emitMaskedRegion(llvm::IRBuilder<>& b, Region& r) {
        Mask on = allOn();
        auto* br = llvm::dyn_cast<llvm::BranchInst>(r.from->getTerminator());
        if (br && br->isConditional() && r.entries.size() == 2 && r.entries[0] != r.entries[1]
                && !(r.entries.size() == 1)) {
            Mask c = lanesOf(br->getCondition());
            addEdge(b, r.from, br->getSuccessor(0), andM(b, on, c));
            addEdge(b, r.from, br->getSuccessor(1), andM(b, on, notM(b, c)));
        } else {
            addEdge(b, r.from, r.entries.front(), on);
        }
        emitMaskedSeq(b, r.blocks, r.exit, nullptr);
        for (llvm::PHINode& p : r.exit->phis()) exitVals_[&p] = joinLanes(b, &p, r.exit);
    }

    bool emit(std::string* whyNot) {
        llvm::ReversePostOrderTraversal<llvm::Function*> rpo(&src_);
        bool missing = false;
        std::string missingWhere;
        llvm::BasicBlock* emitting = nullptr;
        auto dstOf = [&](llvm::BasicBlock* b) -> llvm::BasicBlock* {
            auto it = bb_.find(b);
            if (it != bb_.end()) return it->second;
            if (!missing)
                missingWhere = " (" + (emitting ? emitting->getName().str() : std::string("?")) + " -> "
                               + b->getName().str() + ")";
            missing = true;
            return bb_.begin()->second;
        };
        llvm::BasicBlock* entryBB = llvm::BasicBlock::Create(ctx_, "entry", &dst_);
        for (llvm::BasicBlock* sb : rpo)
            if (!inRegion_.count(sb))
                bb_[sb] = sb == &src_.getEntryBlock() ? entryBB : llvm::BasicBlock::Create(ctx_, sb->getName(), &dst_);
        std::map<llvm::BasicBlock*, llvm::BasicBlock*> lastOf;
        std::map<llvm::BasicBlock*, llvm::BasicBlock*> regionEnd;
        std::vector<std::pair<llvm::PHINode*, std::vector<llvm::PHINode*>>> pendingPhis;
        for (llvm::BasicBlock* sb : rpo) {
            if (inRegion_.count(sb)) continue;
            emitting = sb;
            llvm::IRBuilder<> b(bb_[sb]);
            for (llvm::Instruction& in : *sb) {
                if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&in)) {
                    std::vector<llvm::PHINode*> made;
                    const unsigned n = varies(phi) ? c_ : 1;
                    for (unsigned k = 0; k < n; ++k)
                        made.push_back(b.CreatePHI(phi->getType(), phi->getNumIncomingValues(),
                                                   phi->getName() + (n > 1 ? ".l" + std::to_string(k) : "")));
                    if (n > 1) lanes_[phi] = std::vector<llvm::Value*>(made.begin(), made.end());
                    else uni_[phi] = made[0];
                    pendingPhis.push_back({phi, made});
                    continue;
                }
                if (in.isTerminator()) break;
                emitLockstep(b, &in);
            }
            llvm::Instruction* term = sb->getTerminator();
            auto rit = regionFrom_.find(sb);
            if (rit != regionFrom_.end() && regions_[rit->second].masked) {
                Region& r = regions_[rit->second];
                emitMaskedRegion(b, r);
                llvm::BasicBlock* end = b.GetInsertBlock();
                b.CreateBr(dstOf(r.exit));
                regionEnd[r.exit] = end;
                lastOf[sb] = end;
                continue;
            }
            if (rit != regionFrom_.end()) {
                Region& r = regions_[rit->second];
                llvm::BasicBlock* cur = b.GetInsertBlock();
                llvm::BasicBlock* after = llvm::BasicBlock::Create(ctx_, "region.done", &dst_);
                for (unsigned k = 0; k < c_; ++k) {
                    llvm::BasicBlock* enter = llvm::BasicBlock::Create(ctx_, "region.in.l" + std::to_string(k), &dst_);
                    llvm::IRBuilder<>(cur).CreateBr(enter);
                    llvm::BasicBlock* next = k + 1 < c_
                        ? llvm::BasicBlock::Create(ctx_, "region.next.l" + std::to_string(k + 1), &dst_) : after;
                    emitRegionLane(r, k, enter, next);
                    cur = next;
                }
                llvm::IRBuilder<>(after).CreateBr(dstOf(r.exit));
                regionEnd[r.exit] = after;
                lastOf[sb] = after;
                continue;
            }
            lastOf[sb] = b.GetInsertBlock();
            if (auto* br = llvm::dyn_cast<llvm::BranchInst>(term)) {
                if (br->isConditional()) {
                    if (varies(br->getCondition())) { *whyNot = "an unregioned lane-dependent branch"; return false; }
                    b.CreateCondBr(uni(br->getCondition()), dstOf(br->getSuccessor(0)), dstOf(br->getSuccessor(1)));
                } else {
                    b.CreateBr(dstOf(br->getSuccessor(0)));
                }
            } else if (llvm::isa<llvm::ReturnInst>(term)) {
                b.CreateRetVoid();
            } else if (llvm::isa<llvm::UnreachableInst>(term)) {
                b.CreateUnreachable();
            } else {
                *whyNot = std::string("a ") + term->getOpcodeName() + " terminator";
                return false;
            }
        }
        for (auto& [phi, made] : pendingPhis) {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
                llvm::BasicBlock* ib = phi->getIncomingBlock(i);
                if (inRegion_.count(ib) || regionFrom_.count(ib)) continue;
                auto lo = lastOf.find(ib);
                if (lo == lastOf.end()) { *whyNot = "a phi input from a block lockstep did not emit"; return false; }
                llvm::BasicBlock* from = lo->second;
                for (unsigned k = 0; k < made.size(); ++k) {
                    llvm::Value* v = made.size() > 1 ? lane(phi->getIncomingValue(i), k) : uni(phi->getIncomingValue(i));
                    if (!v) {
                        *whyNot = "a phi input defined after its use (" + phi->getName().str() + " in "
                                  + phi->getParent()->getName().str() + " from " + ib->getName().str() + ")";
                        return false;
                    }
                    made[k]->addIncoming(v, from);
                }
            }
            auto re = regionEnd.find(phi->getParent());
            if (re != regionEnd.end()) {
                auto ev = exitVals_.find(phi);
                for (unsigned k = 0; k < made.size(); ++k)
                    made[k]->addIncoming(ev != exitVals_.end() && ev->second[k] ? ev->second[k]
                                                                                : llvm::PoisonValue::get(phi->getType()),
                                         re->second);
            }
        }
        if (missing) {
            *whyNot = "a branch into a lane-divergent region other than at its entry" + missingWhere;
            return false;
        }
        return true;
    }

    llvm::Function& src_;
    llvm::Function& dst_;
    llvm::Module& m_;
    llvm::LLVMContext& ctx_;
    unsigned w_, c_, s_;
    std::set<const llvm::Value*> varying_;
    std::set<const llvm::Value*> slotDep_;
    std::set<const llvm::Value*> aligned_;
    std::set<llvm::BasicBlock*> inRegion_;
    std::map<llvm::BasicBlock*, size_t> regionFrom_;
    std::vector<Region> regions_;
    std::map<const llvm::Value*, llvm::Value*> uni_;
    std::map<const llvm::Value*, std::vector<llvm::Value*>> lanes_;
    std::map<llvm::BasicBlock*, llvm::BasicBlock*> bb_;
    std::map<const llvm::PHINode*, std::vector<llvm::Value*>> exitVals_;
    llvm::Instruction* unmapped_ = nullptr;
    llvm::Value* unmappedValue_ = nullptr;
    llvm::Value* unmappedOp_ = nullptr;
    bool regionEscape_ = false;
    std::string escapeWhere_;
    llvm::Instruction* maskedTerminator_ = nullptr;
    llvm::LoopInfo* li_ = nullptr;
    std::map<std::pair<llvm::BasicBlock*, llvm::BasicBlock*>, Mask> edgeM_;
    std::map<llvm::BasicBlock*, Mask> blockM_;
    std::map<std::pair<const llvm::PHINode*, llvm::BasicBlock*>, std::vector<llvm::Value*>> edgeVal_;
    std::vector<llvm::Loop*> loopStack_;
};

} // namespace

llvm::Function* buildLockstepEntry(llvm::Function* slotFn, llvm::Module& m, const std::string& entryName,
                                   unsigned waveWidth, unsigned subgroup, std::string* whyNot) {
    llvm::LLVMContext& ctx = m.getContext();
    const unsigned c = waveWidth / subgroup;
    inlineSlotReaders(*slotFn);
    if (usedOutside(*slotFn)) {
        *whyNot = "a helper still reads the slot function";
        return nullptr;
    }
    llvm::ValueToValueMapTy vm;
    llvm::Function* work = llvm::CloneFunction(slotFn, vm);
    work->setName(slotFn->getName() + ".wfv");
    inlineHelpers(*work);
    rematerializeInvariants(*work);
    {
        llvm::PassBuilder pb;
        llvm::LoopAnalysisManager lam;
        llvm::FunctionAnalysisManager fam;
        llvm::CGSCCAnalysisManager cgam;
        llvm::ModuleAnalysisManager mam;
        pb.registerModuleAnalyses(mam);
        pb.registerCGSCCAnalyses(cgam);
        pb.registerFunctionAnalyses(fam);
        pb.registerLoopAnalyses(lam);
        pb.crossRegisterProxies(lam, fam, cgam, mam);
        llvm::FunctionPassManager fpm;
        fpm.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
        fpm.addPass(llvm::PromotePass());
        fpm.addPass(llvm::LowerSwitchPass());
        fpm.addPass(llvm::UnifyFunctionExitNodesPass());
        fpm.addPass(llvm::LoopSimplifyPass());
        fpm.addPass(llvm::EarlyCSEPass());
        fpm.addPass(llvm::LCSSAPass());
        fpm.run(*work, fam);
    }
    if (const char* dir = std::getenv("CAJETA_XPU_VK_WFV_DUMP")) {
        std::error_code ec;
        llvm::raw_fd_ostream os(std::string(dir) + "/" + entryName + ".wfv-in.ll", ec);
        if (!ec) work->print(os);
    }
    auto* entry = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false),
                                         llvm::Function::ExternalLinkage, entryName, &m);
    Lockstep ls(*work, *entry, m, waveWidth, c, subgroup);
    if (!ls.run(whyNot)) {
        entry->dropAllReferences();
        entry->eraseFromParent();
        work->eraseFromParent();
        return nullptr;
    }
    {
        std::string t;
        llvm::raw_string_ostream os(t);
        if (llvm::verifyFunction(*entry, &os)) {
            *whyNot = "the lockstep entry does not verify: " + t.substr(0, 300);
            entry->dropAllReferences();
            entry->eraseFromParent();
            work->eraseFromParent();
            return nullptr;
        }
    }
    work->eraseFromParent();
    for (const llvm::Attribute& a : slotFn->getAttributes().getFnAttrs()) entry->addFnAttr(a);
    slotFn->eraseFromParent();
    entry->addFnAttr("hlsl.shader", "compute");
    entry->addFnAttr("hlsl.numthreads", std::to_string(kVulkanLocalSizeX) + ",1,1");
    {
        llvm::SmallVector<llvm::CallInst*, 16> calls;
        for (llvm::BasicBlock& bb : *entry)
            for (llvm::Instruction& in : bb)
                if (auto* cl = llvm::dyn_cast<llvm::CallInst>(&in))
                    if (llvm::Function* cf = cl->getCalledFunction())
                        if (isVirtualStub(cf) && !cf->isDeclaration()) calls.push_back(cl);
        for (llvm::CallInst* cl : calls) {
            llvm::InlineFunctionInfo ifi;
            llvm::InlineFunction(*cl, ifi);
        }
        llvm::PassBuilder pb;
        llvm::LoopAnalysisManager lam;
        llvm::FunctionAnalysisManager fam;
        llvm::CGSCCAnalysisManager cgam;
        llvm::ModuleAnalysisManager mam;
        pb.registerModuleAnalyses(mam);
        pb.registerCGSCCAnalyses(cgam);
        pb.registerFunctionAnalyses(fam);
        pb.registerLoopAnalyses(lam);
        pb.crossRegisterProxies(lam, fam, cgam, mam);
        llvm::ScalarizerPassOptions so;
        so.ScalarizeMinBits = 0;
        so.ScalarizeLoadStore = true;
        llvm::FunctionPassManager fpm;
        fpm.addPass(llvm::ScalarizerPass(so));
        fpm.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
        fpm.addPass(llvm::PromotePass());
        fpm.addPass(llvm::EarlyCSEPass());
        fpm.run(*entry, fam);
    }
    foldElementGeps(*entry);
    launderArrayIndices(*entry);
    return entry;
}
} // namespace vulkan
} // namespace xpu
} // namespace cajeta
