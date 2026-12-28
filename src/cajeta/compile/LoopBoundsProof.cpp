#include "LoopBoundsProof.h"

#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/LCSSA.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include "llvm/Transforms/Utils/ScalarEvolutionExpander.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>

using namespace llvm;
using namespace llvm::PatternMatch;

namespace cajeta {

namespace {

// `index < length` on every iteration: an index that moves by a fixed step, or stays at `fixed`, and a
// length the loop does not change.
struct Range {
    const SCEVAddRecExpr* index;
    Value* fixed;
    Value* length;
    // Or `whole`: an index made of the narrow counter `index`, widened (`isSigned`: with its sign), scaled
    // by constants and offset by values the loop does not change, so that it rises and falls with it.
    const SCEV* whole = nullptr;
    bool isSigned = false;
    // Or steps applied to the counter `index`, innermost first, none of which turns a larger value into a
    // smaller one: a division, a shift or a product by a constant, a constant added, low bits cleared.
    SmallVector<std::pair<unsigned, uint64_t>, 4> through;
};

// Puts `to` where an expression has the counter `from`.
struct InPlaceOf : SCEVRewriteVisitor<InPlaceOf> {
    const SCEV *from, *to;
    InPlaceOf(ScalarEvolution& se, const SCEV* from, const SCEV* to) : SCEVRewriteVisitor(se), from(from), to(to) {}
    const SCEV* visitAddRecExpr(const SCEVAddRecExpr* e) { return e == from ? to : e; }
};

// A branch of the loop to a block that ends the program, and the condition value that stays in.
struct Check {
    CondBrInst* branch;
    bool stays;
    SmallVector<Range, 2> ranges;
};

// True when `bb` is where a failed check goes: it falls to `unreachable` without rejoining, or, in a cpu
// kernel's block, reports the access and returns.
bool endsProgram(BasicBlock* bb) {
    // A device kernel's stop: the block that takes the fault record.
    if (any_of(*bb, [](Instruction& in) { return in.getMetadata("cajeta.bounds.stop") != nullptr; })) return true;
    for (unsigned hops = 0; hops < 3; ++hops) {
        if (isa<ReturnInst>(bb->getTerminator()))
            return any_of(*bb, [](Instruction& in) {
                auto* call = dyn_cast<CallInst>(&in);
                if (!call || !call->getCalledFunction()) return false;
                StringRef name = call->getCalledFunction()->getName();
                return name == "__cajeta_xpu_cpu_bounds_fault" || name == "__cajeta_xpu_cpu_extent_fault";
            });
        if (isa<UnreachableInst>(bb->getTerminator())) return true;
        BasicBlock* next = bb->getSingleSuccessor();
        if (!next) return false;
        bb = next;
    }
    return false;
}

class LoopProof {
public:
    LoopProof(Loop& l, LoopInfo& li, DominatorTree& dt, ScalarEvolution& se, AAResults& aa, unsigned largest)
        : largest(largest), loop(l), li(li), dt(dt), se(se), aa(aa),
          entry(l.getLoopPreheader()) {}

    // True when the loop was split; `outcome` says what became of it either way.
    bool run() {
        if (findOptionMDForLoop(&loop, "cajeta.loop.checked")) return leave("the checked copy");
        if (!entry || !loop.isInnermost() || !loop.isLoopSimplifyForm() || !loop.isSafeToClone())
            return leave("not a simple innermost loop");
        unsigned size = 0;
        for (BasicBlock* bb : loop.blocks()) size += bb->size();
        if (size > largest) return leave("too large to copy");
        bool counted = countTurns();
        for (BasicBlock* bb : loop.blocks()) collect(bb);
        if (checks.empty()) return leave(anyCheck ? "no check follows the counter" : "no checks");
        if (!counted) return leave("its length is not known before it starts");
        Value* fits = allFit();
        if (!fits) return leave("its range cannot be worked out before it starts");
        outcome = "split";
        split(fits);
        return true;
    }

    const char* outcome = "";

private:
    bool leave(const char* why) { outcome = why; return false; }

    // A loop that goes on while `counter <= last` or `counter < last`, the counter rising by a constant.
    struct Rising {
        const SCEVAddRecExpr* counter = nullptr;
        Value* last = nullptr;
        bool inclusive = false;
    };

    // The turns of such a loop, for the analysis gives none when `counter` could pass the largest
    // integer: worked out here, on the condition that `last` is a step short of it.
    bool rises(BasicBlock* bb) {
        auto* br = dyn_cast<CondBrInst>(bb->getTerminator());
        auto* cmp = br ? dyn_cast<ICmpInst>(br->getCondition()) : nullptr;
        if (!cmp || !cmp->getOperand(0)->getType()->isIntegerTy()
            || cmp->getOperand(0)->getType()->getIntegerBitWidth() > 64) return false;
        CmpInst::Predicate p = loop.contains(br->getSuccessor(0)) ? cmp->getPredicate() : cmp->getInversePredicate();
        Value *a = cmp->getOperand(0), *b = cmp->getOperand(1);
        if (!isa<SCEVAddRecExpr>(se.getSCEV(a))) {
            std::swap(a, b);
            p = CmpInst::getSwappedPredicate(p);
        }
        if (p != CmpInst::ICMP_SLE && p != CmpInst::ICMP_SLT) return false;
        auto* counter = dyn_cast<SCEVAddRecExpr>(se.getSCEV(a));
        auto* step = counter && counter->getLoop() == &loop && counter->isAffine()
            ? dyn_cast<SCEVConstant>(counter->getStepRecurrence(se)) : nullptr;
        if (!step || !step->getAPInt().isStrictlyPositive() || !loop.isLoopInvariant(b)) return false;
        rising = {counter, b, p == CmpInst::ICMP_SLE};
        return true;
    }

    // `rising`'s turns, clearing `fits` when its condition does not hold.
    Value* turnsOf(const Rising& r, SCEVExpander& expand, IRBuilder<>& b, Value*& fits) {
        const APInt& step = cast<SCEVConstant>(r.counter->getStepRecurrence(se))->getAPInt();
        Type* t = r.last->getType();
        Value* from = expand.expandCodeFor(r.counter->getStart(), t, entry->getTerminator());
        fits = b.CreateAnd(fits, b.CreateICmpSLE(
            r.last, ConstantInt::get(t, APInt::getSignedMaxValue(step.getBitWidth()) - step)));
        Value* none = r.inclusive ? b.CreateICmpSLT(r.last, from) : b.CreateICmpSLE(r.last, from);
        Value* span = b.CreateSub(r.last, from);
        if (!r.inclusive) span = b.CreateSub(span, ConstantInt::get(t, 1));
        Value* n = b.CreateAdd(b.CreateUDiv(span, ConstantInt::get(t, step)), ConstantInt::get(t, 1));
        return b.CreateSelect(none, ConstantInt::get(t, 0), n);
    }

    // How many times the loop turns back at most, from an exit that is no check and is passed on every
    // turn: left in `lastTurn` or `rising`.
    bool countTurns() {
        BasicBlock* latch = loop.getLoopLatch();
        SmallVector<BasicBlock*, 8> exiting;
        loop.getExitingBlocks(exiting);
        for (BasicBlock* bb : exiting) {
            if (!dt.dominates(bb, latch)) continue;
            bool check = false;
            for (BasicBlock* s : successors(bb))
                if (!loop.contains(s) && endsProgram(s)) check = true;
            if (check) continue;
            // A count that holds only while a counter does not wrap comes with that as `given`.
            given.clear();
            const SCEV* n = se.getPredicatedExitCount(&loop, bb, &given);
            if (!isa<SCEVCouldNotCompute>(n) && n->getType()->isIntegerTy()
                && n->getType()->getIntegerBitWidth() <= 64) {
                lastTurn = n;
                return true;
            }
            if (rises(bb)) { given.clear(); return true; }
        }
        return false;
    }

    void collect(BasicBlock* bb) {
        auto* br = dyn_cast<CondBrInst>(bb->getTerminator());
        if (!br) return;
        bool inFirst = loop.contains(br->getSuccessor(0)), inSecond = loop.contains(br->getSuccessor(1));
        if (inFirst == inSecond || !endsProgram(br->getSuccessor(inFirst ? 1 : 0))) return;
        anyCheck = true;
        Check c{br, inFirst, {}};
        if (affine(br->getCondition(), inFirst, c.ranges, 0) && !c.ranges.empty()) {
            checks.push_back(std::move(c));
            return;
        }
        // CAJETA_BOUNDS_WHY=<part of a function's name>: each check left in its loops, and what it compares.
        static const char* why = std::getenv("CAJETA_BOUNDS_WHY");
        if (!why || !bb->getParent()->getName().contains(why)) return;
        errs() << "[bounds-left] " << *br->getCondition() << "\n";
        if (auto* cmp = dyn_cast<ICmpInst>(br->getCondition()))
            for (Value* op : cmp->operands()) {
                errs() << "    " << *se.getSCEV(op) << "\n";
                Value* v = op;
                for (unsigned hop = 0; hop < 6; ++hop) {
                    auto* in = dyn_cast<Instruction>(v);
                    if (!in || loop.isLoopInvariant(in) || isa<PHINode>(in)) break;
                    errs() << "      " << *in << "\n";
                    v = in->getOperand(0);
                }
            }
    }

    // Collects the ranges that make `cond` equal `want` on every iteration; false when it is not such a condition.
    bool affine(Value* cond, bool want, SmallVectorImpl<Range>& out, unsigned depth) {
        Value *a, *b;
        if (depth > 4) return false;
        if (match(cond, m_Not(m_Value(a)))) return affine(a, !want, out, depth + 1);
        if (want ? match(cond, m_LogicalAnd(m_Value(a), m_Value(b)))
                 : match(cond, m_LogicalOr(m_Value(a), m_Value(b))))
            return affine(a, want, out, depth + 1) && affine(b, want, out, depth + 1);
        auto* cmp = dyn_cast<ICmpInst>(cond);
        if (!cmp || !cmp->getOperand(0)->getType()->isIntegerTy(64)) return false;
        CmpInst::Predicate p = want ? cmp->getPredicate() : cmp->getInversePredicate();
        a = cmp->getOperand(0);
        b = cmp->getOperand(1);
        if (p == CmpInst::ICMP_UGT || p == CmpInst::ICMP_SGT
            || (p == CmpInst::ICMP_NE && !isa<SCEVAddRecExpr>(se.getSCEV(a)))) {
            std::swap(a, b);
            p = CmpInst::getSwappedPredicate(p);
        }
        if ((p == CmpInst::ICMP_ULT || p == CmpInst::ICMP_SLT) && movable(a, 0) && movable(b, 0)) {
            out.push_back({nullptr, a, b});
            return true;
        }
        // An index that starts in range and only counts up meets the length before it passes it, so
        // `index != length` is the same promise as `index < length`, which is what is proven.
        if (p != CmpInst::ICMP_ULT && p != CmpInst::ICMP_SLT && p != CmpInst::ICMP_NE) return false;
        auto* index = dyn_cast<SCEVAddRecExpr>(se.getSCEV(a));
        if (!index && p == CmpInst::ICMP_ULT && movable(b, 0)) {
            bool isSigned = false;
            APInt scale(64, 1);
            if (auto* narrow = widened(se.getSCEV(a), isSigned, scale, 0)) {
                Range r{narrow, nullptr, b};
                r.whole = se.getSCEV(a);
                r.isSigned = isSigned;
                out.push_back(r);
                return true;
            }
        }
        if (!index && p == CmpInst::ICMP_ULT && movable(b, 0)) {
            Range r{nullptr, nullptr, b};
            if ((r.index = through(a, r.through))) {
                out.push_back(r);
                return true;
            }
        }
        if (!index || index->getLoop() != &loop || !index->isAffine()
            || (p == CmpInst::ICMP_NE && !isa<SCEVConstant>(index->getStepRecurrence(se)))
            || !se.isLoopInvariant(index->getStepRecurrence(se), &loop)) return false;
        if (!movable(b, 0)) return false;
        out.push_back({index, nullptr, b});
        return true;
    }

    // The 64-bit counter under `v` and, in `steps`, what is done to it; null when `v` is not such a value.
    // The steps add at most 16 bits and 8 constants below 2^40, so a counter below 2^40 cannot wrap in them.
    const SCEVAddRecExpr* through(Value* v, SmallVectorImpl<std::pair<unsigned, uint64_t>>& steps) {
        unsigned grown = 0;
        for (unsigned depth = 0; depth < 8; ++depth) {
            if (auto* n = dyn_cast<SCEVAddRecExpr>(se.getSCEV(v))) {
                if (steps.empty() || n->getLoop() != &loop || !n->isAffine()
                    || !isa<SCEVConstant>(n->getStepRecurrence(se)) || !n->getType()->isIntegerTy(64)) return nullptr;
                std::reverse(steps.begin(), steps.end());
                return n;
            }
            auto* bin = dyn_cast<BinaryOperator>(v);
            auto* c = bin ? dyn_cast<ConstantInt>(bin->getOperand(1)) : nullptr;
            if (!c || c->getBitWidth() != 64) return nullptr;
            const APInt& k = c->getValue();
            // Bits set where the other operand has none are added.
            if (auto* apart = dyn_cast<PossiblyDisjointInst>(bin); apart && apart->isDisjoint()) {
                if (k.isNegative() || k.getActiveBits() > 40) return nullptr;
                steps.push_back({Instruction::Add, k.getZExtValue()});
                v = bin->getOperand(0);
                continue;
            }
            switch (bin->getOpcode()) {
                case Instruction::Add: if (k.isNegative() || k.getActiveBits() > 40) return nullptr; break;
                case Instruction::Mul:
                    if (!k.isStrictlyPositive() || k.getActiveBits() > 16) return nullptr;
                    grown += k.getActiveBits();
                    break;
                case Instruction::Shl: if (k.uge(16)) return nullptr; grown += (unsigned) k.getZExtValue(); break;
                case Instruction::SDiv: case Instruction::UDiv: if (!k.isStrictlyPositive()) return nullptr; break;
                case Instruction::LShr: case Instruction::AShr: if (k.uge(63)) return nullptr; break;
                case Instruction::And: if (!k.isNegatedPowerOf2()) return nullptr; break;
                default: return nullptr;
            }
            if (grown > 16) return nullptr;
            steps.push_back({bin->getOpcode(), k.getZExtValue()});
            v = bin->getOperand(0);
        }
        return nullptr;
    }

    // The counter inside `e`, when `e` is that counter of 32 bits or fewer, widened once, times constants
    // below 2^28 in all, plus values the loop does not change. Null otherwise.
    const SCEVAddRecExpr* widened(const SCEV* e, bool& isSigned, APInt& scale, unsigned depth) {
        if (depth > 8) return nullptr;
        if (auto* wide = dyn_cast<SCEVIntegralCastExpr>(e)) {
            if (isa<SCEVTruncateExpr>(e)) return nullptr;
            isSigned = isa<SCEVSignExtendExpr>(e);
            auto* n = dyn_cast<SCEVAddRecExpr>(wide->getOperand());
            if (!n || n->getLoop() != &loop || !n->isAffine() || n->getType()->getIntegerBitWidth() > 32) return nullptr;
            auto* step = dyn_cast<SCEVConstant>(n->getStepRecurrence(se));
            return step && !step->isZero() ? n : nullptr;
        }
        if (!isa<SCEVAddExpr>(e) && !isa<SCEVMulExpr>(e)) return nullptr;
        const SCEV* moving = nullptr;
        for (const SCEV* op : cast<SCEVNAryExpr>(e)->operands()) {
            if (se.isLoopInvariant(op, &loop)) {
                if (isa<SCEVAddExpr>(e)) continue;
                auto* c = dyn_cast<SCEVConstant>(op);
                if (!c || !c->getAPInt().isStrictlyPositive() || c->getAPInt().getActiveBits() > 28) return nullptr;
                scale *= c->getAPInt().zextOrTrunc(64);
                if (scale.getActiveBits() > 28) return nullptr;
                continue;
            }
            if (moving) return nullptr;
            moving = op;
        }
        return moving ? widened(moving, isSigned, scale, depth + 1) : nullptr;
    }

    // Whether `v` can be worked out before the loop. An array's count can: a load, from a fixed array,
    // that nothing in the loop writes.
    bool movable(Value* v, unsigned depth) {
        if (loop.isLoopInvariant(v)) return true;
        auto* in = dyn_cast<Instruction>(v);
        if (!in || depth > 4) return false;
        if (auto* ld = dyn_cast<LoadInst>(in))
            return ld->isSimple() && isCount(*ld) && loop.isLoopInvariant(ld->getPointerOperand())
                && firstTurnReaches(*ld) && !written(*ld);
        if (!isa<BinaryOperator>(in) && !isa<CastInst>(in)) return false;
        if (!isSafeToSpeculativelyExecute(in)) return false;
        return all_of(in->operands(), [&](Value* o) { return movable(o, depth + 1); });
    }

    // Whether the loop's first turn is certain to read `ld` unless a check stops the program before it.
    // Read any earlier otherwise, it could touch an array that the program knew not to.
    bool firstTurnReaches(const LoadInst& ld) {
        const BasicBlock* at = ld.getParent();
        if (!dt.dominates(at, loop.getLoopLatch())) return false;
        for (BasicBlock* bb : loop.blocks()) {
            if (bb != at && dt.dominates(at, bb)) continue;
            for (Instruction& in : *bb) {
                if (&in == &ld) break;
                if (!in.isTerminator() && !isGuaranteedToTransferExecutionToSuccessor(&in)) return false;
            }
            if (bb == at) continue;
            for (BasicBlock* next : successors(bb))
                if (!loop.contains(next) && !endsProgram(next)) return false;
        }
        return true;
    }

    static bool isCount(const LoadInst& ld) {
        MDNode* tag = ld.getMetadata(LLVMContext::MD_tbaa);
        if (!tag || tag->getNumOperands() < 2) return false;
        auto* type = dyn_cast<MDNode>(tag->getOperand(0));
        auto* name = type && type->getNumOperands() ? dyn_cast<MDString>(type->getOperand(0)) : nullptr;
        return name && name->getString() == "cajeta array count";
    }

    bool written(const LoadInst& ld) {
        MemoryLocation at = MemoryLocation::get(&ld);
        for (BasicBlock* bb : loop.blocks())
            for (Instruction& in : *bb)
                if (in.mayWriteToMemory() && isModSet(aa.getModRefInfo(&in, at))) return true;
        return false;
    }

    // `v` before the loop. A null array has no elements here; the loop as written then meets it.
    Value* moved(Value* v, IRBuilder<>& b) {
        if (loop.isLoopInvariant(v)) return v;
        auto [it, isNew] = made.try_emplace(v, nullptr);
        if (!isNew) return it->second;
        auto* in = cast<Instruction>(v);
        Value* out;
        if (auto* ld = dyn_cast<LoadInst>(in)) {
            Module* m = entry->getModule();
            auto* none = m->getGlobalVariable("__cajeta_no_elements", /*AllowInternal=*/true);
            if (!none)
                none = new GlobalVariable(*m, b.getInt64Ty(), /*isConstant=*/true, GlobalValue::PrivateLinkage,
                                          b.getInt64(0), "__cajeta_no_elements");
            Value* from = ld->getPointerOperand();
            from = b.CreateSelect(b.CreateIsNull(from), none, from);
            out = b.CreateAlignedLoad(ld->getType(), from, Align(8), "count.before");
        } else {
            Instruction* copy = in->clone();
            for (Use& u : copy->operands()) u.set(moved(u.get(), b));
            copy->dropPoisonGeneratingFlags();
            out = b.Insert(copy);
        }
        return made[v] = out;
    }

    // Indexes against one length that differ from `first`'s by constants, `low` to `high`: where the lowest
    // and the highest are in range at both ends of the loop, all of them are, all the way.
    struct Family { Range first; APInt low, high; };

    bool inFamily(const Range& r) {
        return !r.fixed && r.through.empty() && (r.whole || isa<SCEVConstant>(r.index->getStepRecurrence(se)));
    }
    const SCEV* keyOf(const Range& r) { return r.whole ? r.whole : static_cast<const SCEV*>(r.index); }

    SmallVector<Family, 8> families() {
        SmallVector<Family, 8> out;
        for (const Check& c : checks)
            for (const Range& r : c.ranges) {
                if (!inFamily(r)) continue;
                bool placed = false;
                for (Family& f : out) {
                    if (f.first.length != r.length || (f.first.whole == nullptr) != (r.whole == nullptr)
                        || keyOf(f.first)->getType() != keyOf(r)->getType()) continue;
                    auto* apart = dyn_cast<SCEVConstant>(se.getMinusSCEV(keyOf(r), keyOf(f.first)));
                    if (!apart || apart->getAPInt().abs().getActiveBits() > 40) continue;
                    const APInt d = apart->getAPInt().sextOrTrunc(64);
                    f.low = APIntOps::smin(f.low, d);
                    f.high = APIntOps::smax(f.high, d);
                    placed = true;
                    break;
                }
                if (!placed) out.push_back({r, APInt(64, 0), APInt(64, 0)});
            }
        return out;
    }

    // A plain counter's family: its first and last value, each with the lowest and the highest constant.
    Value* countedFits(const Range& r, Value* turns, SCEVExpander& expand, IRBuilder<>& b,
                       const APInt& low, const APInt& high) {
        Instruction* at = entry->getTerminator();
        Type* i64 = b.getInt64Ty();
        const APInt& step = cast<SCEVConstant>(r.index->getStepRecurrence(se))->getAPInt();
        Value* first = expand.expandCodeFor(r.index->getStart(), i64, at);
        b.SetInsertPoint(at);
        Value* way = b.CreateBinaryIntrinsic(Intrinsic::umul_with_overflow, turns, b.getInt64(step.abs().getZExtValue()));
        Value* ok = b.CreateNot(b.CreateExtractValue(way, 1));
        Value* far = b.CreateExtractValue(way, 0);
        ok = b.CreateAnd(ok, b.CreateICmpULE(far, b.getInt64(uint64_t(1) << 62)));
        Value* last = step.isNegative() ? b.CreateSub(first, far) : b.CreateAdd(first, far);
        Value* length = moved(r.length, b);
        ok = b.CreateAnd(ok, b.CreateICmpSGE(length, b.getInt64(0)));
        for (Value* end : {first, last})
            for (const APInt* by : {&low, &high}) {
                ok = b.CreateAnd(ok, b.CreateICmpULT(b.CreateAdd(end, b.getInt(*by)), length));
                if (low == high) break;
            }
        return ok;
    }

    // Whether a widened counter's index is in range at the counter's first and last value, the counter not
    // having wrapped between them. The index then moves less than 2^60 from its first value without passing
    // the top, so every value between is in range too. Null when it cannot be worked out here.
    Value* widenedFits(const Range& r, Value* turns, SCEVExpander& expand, IRBuilder<>& b,
                       const APInt& low, const APInt& high) {
        Instruction* at = entry->getTerminator();
        Type *i64 = b.getInt64Ty(), *narrow = r.index->getType();
        const unsigned w = narrow->getIntegerBitWidth();
        if (!expand.isSafeToExpandAt(r.index->getStart(), at)) return nullptr;
        const SCEV* atStart = InPlaceOf(se, r.index, r.index->getStart()).visit(r.whole);
        if (!expand.isSafeToExpandAt(atStart, at)) return nullptr;
        Value* start = expand.expandCodeFor(r.index->getStart(), narrow, at);
        b.SetInsertPoint(at);
        Value* from = r.isSigned ? b.CreateSExt(start, i64) : b.CreateZExt(start, i64);
        const APInt& step = cast<SCEVConstant>(r.index->getStepRecurrence(se))->getAPInt();
        Value* way = b.CreateBinaryIntrinsic(Intrinsic::umul_with_overflow, turns, b.getInt64(step.abs().getZExtValue()));
        Value* ok = b.CreateNot(b.CreateExtractValue(way, 1));
        Value* far = b.CreateExtractValue(way, 0);
        ok = b.CreateAnd(ok, b.CreateICmpULE(far, b.getInt64(uint64_t(1) << 33)));
        Value* last = step.isNegative() ? b.CreateSub(from, far) : b.CreateAdd(from, far);
        const int64_t least = r.isSigned ? -(int64_t(1) << (w - 1)) : 0;
        const int64_t most = r.isSigned ? (int64_t(1) << (w - 1)) - 1 : (int64_t) ((uint64_t(1) << w) - 1);
        ok = b.CreateAnd(ok, b.CreateAnd(b.CreateICmpSGE(last, b.getInt64(least)), b.CreateICmpSLE(last, b.getInt64(most))));
        Value* lastNarrow = b.CreateTrunc(last, narrow, "counter.last");
        const SCEV* atLast = InPlaceOf(se, r.index, se.getUnknown(lastNarrow)).visit(r.whole);
        Value* first = expand.expandCodeFor(atStart, i64, at);
        Value* end = expand.expandCodeFor(atLast, i64, at);
        b.SetInsertPoint(at);
        Value* length = moved(r.length, b);
        ok = b.CreateAnd(ok, b.CreateICmpSGE(length, b.getInt64(0)));
        for (Value* at2 : {first, end})
            for (const APInt* by : {&low, &high}) {
                ok = b.CreateAnd(ok, b.CreateICmpULT(b.CreateAdd(at2, b.getInt(*by)), length));
                if (low == high) break;
            }
        return ok;
    }

    // One condition, before the loop, that every check's first and last index is in range.
    Value* allFit() {
        IRBuilder<> b(entry->getTerminator());
        SCEVExpander expand(se, "range");
        const SCEV* from = lastTurn;
        if (!from) from = rising.counter->getStart();
        if (!expand.isSafeToExpandAt(from, entry->getTerminator())) return nullptr;
        for (const Check& c : checks)
            for (const Range& r : c.ranges)
                if (r.index && (!expand.isSafeToExpandAt(r.index->getStart(), entry->getTerminator())
                                || !expand.isSafeToExpandAt(r.index->getStepRecurrence(se), entry->getTerminator())))
                    return nullptr;
        Type* i64 = b.getInt64Ty();
        Value* fits = b.getTrue();
        Value* turns = lastTurn ? expand.expandCodeFor(lastTurn, lastTurn->getType(), entry->getTerminator())
                                : turnsOf(rising, expand, b, fits);
        turns = b.CreateZExt(turns, i64);
        for (const SCEVPredicate* p : given) {
            if (p->isAlwaysTrue()) continue;
            Value* broken = expand.expandCodeForPredicate(p, entry->getTerminator());
            b.SetInsertPoint(entry->getTerminator());
            fits = b.CreateAnd(fits, b.CreateNot(broken));
        }
        SmallVector<Range, 8> seen;
        for (const Family& family : families()) {
            Value* ok = family.first.whole ? widenedFits(family.first, turns, expand, b, family.low, family.high)
                                           : countedFits(family.first, turns, expand, b, family.low, family.high);
            if (!ok) return nullptr;
            fits = b.CreateAnd(fits, ok, "in.range");
        }
        for (const Check& c : checks)
            for (const Range& r : c.ranges) {
                if (inFamily(r)) continue;
                if (any_of(seen, [&](const Range& s) {
                        return s.index == r.index && s.fixed == r.fixed && s.length == r.length && s.whole == r.whole
                            && s.through == r.through; })) continue;
                seen.push_back(r);
                if (r.fixed) {
                    Value* length = moved(r.length, b);
                    Value* ok = b.CreateAnd(b.CreateICmpULT(moved(r.fixed, b), length),
                                            b.CreateICmpSGE(length, b.getInt64(0)));
                    fits = b.CreateAnd(fits, ok, "in.range");
                    continue;
                }
                // A step known only when the program runs must count up; the loop as written takes the rest.
                auto* known = dyn_cast<SCEVConstant>(r.index->getStepRecurrence(se));
                int64_t step = known ? known->getAPInt().getSExtValue() : 1;
                Value* first = expand.expandCodeFor(r.index->getStart(), i64, entry->getTerminator());
                Value* length = moved(r.length, b);
                uint64_t stride = step < 0 ? 0 - (uint64_t) step : (uint64_t) step;
                Value* by = known ? b.getInt64(stride)
                                  : expand.expandCodeFor(r.index->getStepRecurrence(se), i64, entry->getTerminator());
                if (!known) fits = b.CreateAnd(fits, b.CreateICmpSGE(by, b.getInt64(0)));
                Value* way = b.CreateBinaryIntrinsic(Intrinsic::umul_with_overflow, turns, by);
                Value* end = b.CreateBinaryIntrinsic(
                    step < 0 ? Intrinsic::usub_with_overflow : Intrinsic::uadd_with_overflow,
                    first, b.CreateExtractValue(way, 0));
                // Unsigned, so a negative first index is out of range; a count never has its top bit set.
                Value *low = first, *high = b.CreateExtractValue(end, 0), *ok = b.getTrue();
                if (!r.through.empty()) {
                    Value* small = b.getInt64(uint64_t(1) << 40);
                    ok = b.CreateAnd(b.CreateICmpULT(low, small), b.CreateICmpULT(high, small));
                    for (auto& [op, k] : r.through) {
                        low = b.CreateBinOp((Instruction::BinaryOps) op, low, b.getInt64(k));
                        high = b.CreateBinOp((Instruction::BinaryOps) op, high, b.getInt64(k));
                    }
                }
                ok = b.CreateAnd(ok, b.CreateICmpULT(low, length));
                ok = b.CreateAnd(ok, b.CreateICmpULT(high, length));
                ok = b.CreateAnd(ok, b.CreateNot(b.CreateOr(b.CreateExtractValue(way, 1), b.CreateExtractValue(end, 1))));
                ok = b.CreateAnd(ok, b.CreateICmpSGE(length, b.getInt64(0)));
                fits = b.CreateAnd(fits, ok, "in.range");
            }
        return b.CreateFreeze(fits);
    }

    // Copies the loop, enters the copy with the checks when `fits` is false, and drops them from the original.
    void split(Value* fits) {
        SmallVector<BasicBlock*, 8> exits;
        loop.getUniqueExitBlocks(exits);
        BasicBlock* fastEntry = SplitBlock(entry, entry->getTerminator(), &dt, &li, nullptr, "in.range.ph");
        ValueToValueMapTy map;
        SmallVector<BasicBlock*, 16> copied;
        Loop* checked = cloneLoopWithPreheader(fastEntry, entry, &loop, map, ".checked", &li, &dt, copied);
        remapInstructionsInBlocks(copied, map);
        Instruction* old = entry->getTerminator();
        CondBrInst::Create(fits, fastEntry, cast<BasicBlock>(map[fastEntry]), old->getIterator());
        old->eraseFromParent();
        for (BasicBlock* exit : exits)
            for (PHINode& phi : exit->phis())
                for (unsigned i = 0, n = phi.getNumIncomingValues(); i < n; ++i) {
                    BasicBlock* from = phi.getIncomingBlock(i);
                    if (!loop.contains(from)) continue;
                    Value* v = phi.getIncomingValue(i);
                    auto it = map.find(v);
                    phi.addIncoming(it == map.end() ? v : (Value*) it->second, cast<BasicBlock>(map[from]));
                }
        for (const Check& c : checks)
            c.branch->setCondition(ConstantInt::getBool(entry->getContext(), c.stays));
        addStringMetadataToLoop(checked, "llvm.loop.unroll.disable");
        addStringMetadataToLoop(checked, "cajeta.loop.checked");
        addStringMetadataToLoop(checked, "llvm.loop.vectorize.enable", 0);
    }

    unsigned largest;
    Loop& loop;
    LoopInfo& li;
    DominatorTree& dt;
    ScalarEvolution& se;
    AAResults& aa;
    BasicBlock* entry;
    const SCEV* lastTurn = nullptr;
    SmallVector<const SCEVPredicate*, 4> given;
    Rising rising;
    bool anyCheck = false;
    SmallVector<Check, 8> checks;
    DenseMap<Value*, Value*> made;
};

} // namespace

PreservedAnalyses LoopBoundsProofPass::run(Function& f, FunctionAnalysisManager& am) {
    if (f.hasOptSize() || f.hasOptNone()) return PreservedAnalyses::all();
    // CAJETA_BOUNDS_NOTE=1: one line a loop, whether its checks were proven before it or why not.
    static const bool note = std::getenv("CAJETA_BOUNDS_NOTE") != nullptr;
    bool changed = false;
    SmallPtrSet<BasicBlock*, 16> done;
    // A split invalidates what the analyses hold, so each one starts from fresh ones.
    for (bool again = true; again;) {
        again = false;
        auto& li = am.getResult<LoopAnalysis>(f);
        auto& dt = am.getResult<DominatorTreeAnalysis>(f);
        auto& se = am.getResult<ScalarEvolutionAnalysis>(f);
        auto& aa = am.getResult<AAManager>(f);
        for (Loop* l : li.getLoopsInPreorder()) {
            if (!l->isInnermost() || !done.insert(l->getHeader()).second) continue;
            if (!l->isLCSSAForm(dt)) continue;
            SmallPtrSet<BasicBlock*, 32> before;
            for (BasicBlock& bb : f) before.insert(&bb);
            LoopProof proof(*l, li, dt, se, aa, largest);
            bool splitIt = proof.run();
            if (note) errs() << "[bounds] " << f.getName() << ": " << proof.outcome << "\n";
            if (!splitIt) continue;
            for (BasicBlock& bb : f) if (!before.count(&bb)) done.insert(&bb);
            changed = again = true;
            am.invalidate(f, PreservedAnalyses::none());
            break;
        }
    }
    return changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace cajeta
