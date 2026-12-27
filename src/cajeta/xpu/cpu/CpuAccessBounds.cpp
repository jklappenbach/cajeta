#include "CpuAccessBounds.h"

#include "llvm/Analysis/Utils/Local.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/Analysis/VectorUtils.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Local.h"

#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <tuple>
#include <vector>

using namespace llvm;

namespace cajeta::xpu::cpu {

namespace {

// Memory an instruction touches: `bytes` at `at`, or at each lane of it whose `mask` is set.
// `fork`: the choice between two arguments that `at` rests on, when it rests on no single one.
struct Access { Instruction* in; Value* at; uint64_t bytes; Value* mask; SelectInst* fork = nullptr; };

class AccessBounds {
public:
    AccessBounds(Function& f, unsigned realArgs, bool trap, bool ownMemory, bool note)
        : f(f), realArgs(std::min(realArgs, 64u)), trap(trap), ownMemory(ownMemory), noted(note),
          dl(f.getParent()->getDataLayout()) {}

    unsigned run() {
        SmallVector<Access, 64> all;
        for (Instruction& in : instructions(f)) collect(in, all);
        if (all.empty()) return unnamed;
        IRBuilder<> b(&*f.getEntryBlock().getFirstInsertionPt());
        Module& m = *f.getParent();
        FunctionCallee where = m.getOrInsertFunction("__cajeta_xpu_cpu_block_lengths", b.getPtrTy());
        if (auto* fn = dyn_cast<Function>(where.getCallee())) {
            fn->setDoesNotThrow();
            fn->setOnlyReadsMemory();
            fn->setWillReturn();
        }
        lengths = b.CreateCall(where, {}, "lengths");
        for (const Group& g : grouped(all)) check(g);
        return unnamed;
    }

private:
    // Lane `lane` of `v`, where `v` is arithmetic, lane by lane, on constants and on one value in every lane.
    Value* laneOf(Value* v, unsigned lane, IRBuilder<>& b, unsigned depth) {
        if (depth > 6) return nullptr;
        if (auto* c = dyn_cast<Constant>(v)) return c->getAggregateElement(lane);
        if (Value* same = const_cast<Value*>(getSplatValue(v))) return same;
        auto* bin = dyn_cast<BinaryOperator>(v);
        if (!bin) return nullptr;
        Value* x = laneOf(bin->getOperand(0), lane, b, depth + 1);
        Value* y = x ? laneOf(bin->getOperand(1), lane, b, depth + 1) : nullptr;
        if (!y) return nullptr;
        Value* out = b.CreateBinOp(bin->getOpcode(), x, y);
        if (auto* in = dyn_cast<Instruction>(out)) in->copyIRFlags(bin);
        return out;
    }

    // Accesses of one block, some fixed bytes apart: all of them are made or none is, so one check of the
    // whole stretch, before the first, does for them all.
    // The stretch is `[low, high)` bytes from `ptr + scale * var`.
    struct Group { Access first; Value* ptr; Value* var; APInt scale, low, high; };

    // `at` as `ptr + scale * var + fixed`, with the constants inside a 64-bit index counted as fixed.
    void place(Value* at, Value*& ptr, Value*& var, APInt& scale, APInt& fixed) {
        fixed = APInt(64, 0);
        scale = APInt(64, 0);
        var = nullptr;
        ptr = at->stripAndAccumulateConstantOffsets(dl, fixed, /*AllowNonInbounds=*/true);
        auto* gep = dyn_cast<GEPOperator>(ptr);
        SmallMapVector<Value*, APInt, 4> steps;
        APInt own(64, 0);
        if (!gep || !gep->collectOffset(dl, 64, steps, own) || steps.size() != 1) return;
        Value* v = steps.begin()->first;
        if (!v->getType()->isIntegerTy(64)) return;
        // An index taken out of a vector of them is worked out here without the vector.
        if (auto* lane = dyn_cast<ExtractElementInst>(v))
            if (auto* which = dyn_cast<ConstantInt>(lane->getIndexOperand())) {
                IRBuilder<> b(lane);
                if (Value* alone = laneOf(lane->getVectorOperand(), (unsigned) which->getZExtValue(), b, 0)) v = alone;
            }
        APInt inside(64, 0);
        for (;;) {
            auto* bin = dyn_cast<BinaryOperator>(v);
            auto* c = bin ? dyn_cast<ConstantInt>(bin->getOperand(1)) : nullptr;
            auto* apart = dyn_cast_or_null<PossiblyDisjointInst>(bin);
            if (!c || (bin->getOpcode() != Instruction::Add && !(apart && apart->isDisjoint()))) break;
            inside += c->getValue();
            v = bin->getOperand(0);
        }
        scale = steps.begin()->second;
        var = v;
        fixed += own + scale * inside;
        APInt below(64, 0);
        ptr = gep->getPointerOperand()->stripAndAccumulateConstantOffsets(dl, below, /*AllowNonInbounds=*/true);
        fixed += below;
    }

    std::vector<Group> grouped(ArrayRef<Access> all) {
        std::vector<Group> out;
        std::map<std::tuple<const Value*, const Value*, uint64_t>, size_t> open;
        const BasicBlock* block = nullptr;
        for (const Access& a : all) {
            APInt at(64, 0), scale(64, 0);
            Value *ptr = a.at, *var = nullptr;
            if (!a.at->getType()->isVectorTy()) place(a.at, ptr, var, scale, at);
            APInt end = at + a.bytes;
            if (a.in->getParent() != block) { block = a.in->getParent(); open.clear(); }
            auto [it, fresh] = open.try_emplace({ptr, var, scale.getZExtValue()}, out.size());
            bool apart = a.fork || a.at->getType()->isVectorTy() || (!fresh && between(out[it->second].first.in, a.in));
            // A stretch stays far below 2^63 bytes, so that its ends cannot meet around the top.
            if (!fresh && !apart) {
                const Group& g = out[it->second];
                APInt span = APIntOps::smax(g.high, end) - APIntOps::smin(g.low, at);
                apart = span.isNegative() || span.ugt(APInt(64, uint64_t(1) << 40));
            }
            if (fresh || apart) { it->second = out.size(); out.push_back({a, ptr, var, scale, at, end}); continue; }
            Group& g = out[it->second];
            g.low = APIntOps::smin(g.low, at);
            g.high = APIntOps::smax(g.high, end);
        }
        return out;
    }

    // Whether something between two instructions of a block could end it there.
    static bool between(const Instruction* from, const Instruction* to) {
        for (const Instruction* in = from; in != to; in = in->getNextNode())
            if (!isGuaranteedToTransferExecutionToSuccessor(in)) return true;
        return false;
    }

    void collect(Instruction& in, SmallVectorImpl<Access>& all) {
        Access a{&in, nullptr, 0, nullptr};
        auto size = [&](Type* t) { return dl.getTypeStoreSize(t).getFixedValue(); };
        if (auto* ld = dyn_cast<LoadInst>(&in)) a = {&in, ld->getPointerOperand(), size(ld->getType()), nullptr};
        else if (auto* st = dyn_cast<StoreInst>(&in)) a = {&in, st->getPointerOperand(), size(st->getValueOperand()->getType()), nullptr};
        else if (auto* rmw = dyn_cast<AtomicRMWInst>(&in)) a = {&in, rmw->getPointerOperand(), size(rmw->getType()), nullptr};
        else if (auto* cx = dyn_cast<AtomicCmpXchgInst>(&in)) a = {&in, cx->getPointerOperand(), size(cx->getCompareOperand()->getType()), nullptr};
        else if (auto* ii = dyn_cast<IntrinsicInst>(&in)) {
            switch (ii->getIntrinsicID()) {
                case Intrinsic::masked_load: masked(ii, 0, 1, ii->getType(), all); return;
                case Intrinsic::masked_store: masked(ii, 1, 2, ii->getArgOperand(0)->getType(), all); return;
                case Intrinsic::masked_gather: a = {&in, ii->getArgOperand(0), size(ii->getType()->getScalarType()), ii->getArgOperand(1)}; break;
                case Intrinsic::masked_scatter: a = {&in, ii->getArgOperand(1), size(ii->getArgOperand(0)->getType()->getScalarType()), ii->getArgOperand(2)}; break;
                case Intrinsic::memcpy: case Intrinsic::memmove: case Intrinsic::memset: {
                    auto* n = dyn_cast<ConstantInt>(ii->getArgOperand(2));
                    for (unsigned k = 0; k < (ii->getIntrinsicID() == Intrinsic::memset ? 1u : 2u); ++k) {
                        if (n) add({&in, ii->getArgOperand(k), n->getZExtValue(), nullptr}, all);
                        else if (owner(ii->getArgOperand(k))) ++unnamed;
                    }
                    return;
                }
                default: return;
            }
        }
        if (a.at) add(a, all);
    }

    // A masked access touches each lane alone, so it is checked as a gather of consecutive places.
    void masked(IntrinsicInst* ii, unsigned ptr, unsigned mask, Type* type, SmallVectorImpl<Access>& all) {
        Value* base = ii->getArgOperand(ptr);
        if (!owner(base)) { note(base); return; }
        IRBuilder<> b(ii);
        auto* vt = cast<FixedVectorType>(type);
        SmallVector<Constant*, 16> lanes;
        for (unsigned k = 0; k < vt->getNumElements(); ++k) lanes.push_back(b.getInt64(k));
        Value* each = b.CreateGEP(vt->getElementType(), base, ConstantVector::get(lanes));
        all.push_back({ii, each, dl.getTypeStoreSize(vt->getElementType()).getFixedValue(), ii->getArgOperand(mask)});
    }

    void add(Access a, SmallVectorImpl<Access>& all) {
        if (owner(a.at)) { all.push_back(a); return; }
        auto* fork = dyn_cast<SelectInst>(const_cast<Value*>(getUnderlyingObject(a.at, 20)));
        if (fork && !a.at->getType()->isVectorTy() && !fork->getType()->isVectorTy()
                && owner(fork->getTrueValue()) && owner(fork->getFalseValue())) {
            a.fork = fork;
            all.push_back(a);
            return;
        }
        note(a.at);
    }
    // Counts an access that rests on nothing whose size is known here.
    void note(Value* at) {
        const Value* under = getUnderlyingObject(at, 20);
        if (!ownMemory && (isa<AllocaInst>(under) || isa<GlobalVariable>(under)
                || at->getType()->getScalarType()->getPointerAddressSpace() == 3)) return;
        ++unnamed;
        if (noted) errs() << "[access-bounds] " << f.getName() << ": no argument under" << *at << "\n    which rests on" << *under << "\n";
    }

    // What `at` points into: an argument, whose bytes the launch gives, or memory of the kernel's own, a slot
    // or a global (its shared and local arrays), whose bytes are its allocation. Null when neither.
    Value* owner(Value* at) {
        Value* p = at;
        for (unsigned hops = 0; hops < 64; ++hops) {
            if (Value* mine = owned(p)) return mine;
            if (isa<Argument>(p) || isa<AllocaInst>(p) || isa<GlobalVariable>(p)) return nullptr;
            if (auto* gep = dyn_cast<GEPOperator>(p)) { p = gep->getPointerOperand(); continue; }
            if (auto* op = dyn_cast<Operator>(p); op && (op->getOpcode() == Instruction::AddrSpaceCast
                                                         || op->getOpcode() == Instruction::BitCast)) {
                p = op->getOperand(0);
                continue;
            }
            if (Value* same = p->getType()->isVectorTy() ? const_cast<Value*>(getSplatValue(p)) : nullptr) { p = same; continue; }
            if (isa<PHINode>(p) || isa<SelectInst>(p)) return owned(const_cast<Value*>(getUnderlyingObject(p, 20)));
            return nullptr;
        }
        return nullptr;
    }
    Value* owned(Value* p) {
        if (auto* arg = dyn_cast<Argument>(p)) return arg->getArgNo() < realArgs ? p : nullptr;
        if (!ownMemory) return nullptr;
        if (auto* slot = dyn_cast<AllocaInst>(p)) return slot->getAllocatedType()->isSized() ? p : nullptr;
        if (auto* gv = dyn_cast<GlobalVariable>(p))
            return gv->hasInitializer() && dl.getTypeAllocSize(gv->getValueType()) != 0 ? p : nullptr;
        return nullptr;
    }
    // The number a fault is reported under: the argument's, or -1 for the kernel's own memory.
    static int numberOf(const Value* base) {
        auto* arg = dyn_cast<Argument>(base);
        return arg ? (int) arg->getArgNo() : -1;
    }

    // The bytes from `base` to `at`: summed over the steps where they are plain, so a loop's counter shows.
    Value* offsetOf(Value* at, Value* base, IRBuilder<>& b) {
        Type* i64 = at->getType()->isVectorTy()
            ? (Type*) VectorType::get(b.getInt64Ty(), cast<VectorType>(at->getType())->getElementCount()) : b.getInt64Ty();
        Value* sum = Constant::getNullValue(i64);
        Value* p = at;
        while (p != base) {
            if (auto* op = dyn_cast<Operator>(p); op && (op->getOpcode() == Instruction::AddrSpaceCast
                                                         || op->getOpcode() == Instruction::BitCast)) {
                p = op->getOperand(0);
                continue;
            }
            auto* gep = dyn_cast<GEPOperator>(p);
            if (!gep) break;
            Value* step = emitGEPOffset(&b, dl, gep, /*NoAssumptions=*/true);
            if (step->getType() != i64) step = b.CreateVectorSplat(cast<VectorType>(i64)->getElementCount(), step);
            sum = b.CreateAdd(step, sum);
            p = gep->getPointerOperand();
            if (Value* same = p->getType()->isVectorTy() ? const_cast<Value*>(getSplatValue(p)) : nullptr) p = same;
        }
        if (p == base) return sum;
        Value* from = b.CreatePtrToInt(base, b.getInt64Ty());   // any address space
        Value* there = b.CreatePtrToInt(at, i64);
        if (i64->isVectorTy()) from = b.CreateVectorSplat(cast<VectorType>(i64)->getElementCount(), from);
        return b.CreateSub(there, from);
    }

    // The first offset at which `bytes` no longer fit in `base`; 0 when they never do.
    Value* limit(Value* base, uint64_t bytes) {
        auto [it, fresh] = limits.try_emplace({base, bytes}, nullptr);
        if (!fresh) return it->second;
        Value* length = nullptr;
        IRBuilder<> b(cast<Instruction>(lengths)->getNextNode());
        if (auto* arg = dyn_cast<Argument>(base)) {
            length = b.CreateLoad(b.getInt64Ty(), b.CreateConstInBoundsGEP1_32(b.getInt64Ty(), lengths, arg->getArgNo()), "length");
            cast<Instruction>(length)->setMetadata(LLVMContext::MD_invariant_load, MDNode::get(b.getContext(), {}));
        } else if (auto* gv = dyn_cast<GlobalVariable>(base)) {
            length = b.getInt64(dl.getTypeAllocSize(gv->getValueType()));
        } else {
            auto* slot = cast<AllocaInst>(base);
            const uint64_t each = dl.getTypeAllocSize(slot->getAllocatedType());
            if (auto* n = dyn_cast<ConstantInt>(slot->getArraySize())) {
                length = b.getInt64(each * n->getZExtValue());
            } else {
                b.SetInsertPoint(slot->getNextNode());
                length = b.CreateMul(b.CreateZExt(slot->getArraySize(), b.getInt64Ty()), b.getInt64(each), "slot.bytes");
            }
        }
        if (auto* known = dyn_cast<ConstantInt>(length)) {
            const uint64_t n = known->getZExtValue();
            return it->second = b.getInt64(n >= bytes ? n - bytes + 1 : 0);
        }
        Value* room = b.CreateSub(length, b.getInt64(bytes - 1));
        return it->second = b.CreateBinaryIntrinsic(Intrinsic::smax, room, b.getInt64(0), {}, "room");
    }

    void check(const Group& g) {
        const Access& a = g.first;
        if (a.fork) return checkFork(a);
        Value* base = owner(a.at);
        const bool one = a.at->getType()->isVectorTy();
        Value* most = limit(base, one ? a.bytes : (g.high - g.low).getZExtValue());
        IRBuilder<> b(a.in);
        Value* off = nullptr;
        if (one) off = offsetOf(a.at, base, b);
        else {
            off = b.CreateAdd(offsetOf(g.ptr, base, b), b.getInt(g.low));
            if (g.var) off = b.CreateAdd(off, b.CreateMul(g.var, b.getInt(g.scale)));
        }
        Value *bad, *each = nullptr;
        if (auto* vt = dyn_cast<VectorType>(off->getType())) {
            each = b.CreateICmpUGE(off, b.CreateVectorSplat(vt->getElementCount(), most));
            if (a.mask) each = b.CreateAnd(each, a.mask);
            bad = b.CreateOrReduce(each);
        } else {
            bad = b.CreateICmpUGE(off, most, "past");
        }
        // Of several lanes, the lowest place past the end is the one reported.
        stopWhen(bad, a.in, b.getInt32(numberOf(base)), [&](IRBuilder<>& at) -> Value* {
            if (!each) return off;
            return at.CreateUnaryIntrinsic(Intrinsic::vector_reduce_umin,
                                           at.CreateSelect(each, off, Constant::getAllOnesValue(off->getType())));
        });
    }

    // An access through a choice between two arguments, against the one chosen.
    void checkFork(const Access& a) {
        Value *yes = owner(a.fork->getTrueValue()), *no = owner(a.fork->getFalseValue());
        Value *roomYes = limit(yes, a.bytes), *roomNo = limit(no, a.bytes);
        IRBuilder<> b(a.in);
        Value* which = a.fork->getCondition();
        Value* off = b.CreateSub(b.CreatePtrToInt(a.at, b.getInt64Ty()),
                                 b.CreateSelect(which, b.CreatePtrToInt(yes, b.getInt64Ty()), b.CreatePtrToInt(no, b.getInt64Ty())));
        Value* bad = b.CreateICmpUGE(off, b.CreateSelect(which, roomYes, roomNo), "past");
        stopWhen(bad, a.in, b.CreateSelect(which, b.getInt32(numberOf(yes)), b.getInt32(numberOf(no))),
                 [&](IRBuilder<>&) { return off; });
    }

    // Before `in`: when `bad`, the access is reported as argument `arg`'s at `shown`'s place and the block returns.
    void stopWhen(Value* bad, Instruction* in, Value* arg, function_ref<Value*(IRBuilder<>&)> shown) {
        if (auto* c = dyn_cast<ConstantInt>(bad); c && c->isZero()) return;
        Instruction* stop = SplitBlockAndInsertIfThen(bad, in, /*Unreachable=*/true,
                                                      MDBuilder(in->getContext()).createUnlikelyBranchWeights());
        IRBuilder<> b(stop);
        if (trap) {
            b.CreateIntrinsic(Intrinsic::trap, {});
            b.CreateUnreachable();
        } else {
            FunctionCallee fault = f.getParent()->getOrInsertFunction(
                "__cajeta_xpu_cpu_bounds_fault", b.getVoidTy(), b.getInt32Ty(), b.getInt64Ty());
            b.CreateCall(fault, {arg, shown(b)});
            b.CreateRetVoid();
        }
        stop->eraseFromParent();
    }

    Function& f;
    unsigned realArgs;
    bool trap, ownMemory, noted;
    const DataLayout& dl;
    Value* lengths = nullptr;
    unsigned unnamed = 0;
    std::map<std::pair<Value*, uint64_t>, Value*> limits;
};

} // namespace

unsigned checkBufferAccesses(Function& wrapper, unsigned realArgs, bool trap, bool ownMemory) {
    static const bool note = std::getenv("CAJETA_XPU_CPU_BOUNDS_NOTE") != nullptr;
    return AccessBounds(wrapper, realArgs, trap, ownMemory, note).run();
}

} // namespace cajeta::xpu::cpu
