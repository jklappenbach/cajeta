#include "CpuAccessBounds.h"
#include "ExtentProof.h"

#include "cajeta/xpu/core/DeclarationCheck.h"
#include "cajeta/xpu/core/KernelExtent.h"

#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/SROA.h"
#include "llvm/Transforms/IPO/AlwaysInliner.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/IR/CFG.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/Utils/Local.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/Analysis/VectorUtils.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/IntrinsicsAMDGPU.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Local.h"

#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <optional>
#include <tuple>
#include <vector>

using namespace llvm;

namespace cajeta::xpu::cpu {

unsigned deviceBlockItems(const Function& kernel);

namespace {

// Marks a constant table that openTable made writable for the time its block is optimized.
constexpr const char* kOpenTable = "cajeta.xpu.table.open";

// Makes the tables openTable opened constant again, once the block's checks are placed.
void closeTables(Module& m) {
    for (GlobalVariable& table : m.globals()) {
        if (!table.hasMetadata(kOpenTable)) continue;
        table.setConstant(true);
        table.setMetadata(kOpenTable, nullptr);
    }
}

// What the values in a block can be, worked out when it is built: enough to show that an index into one of
// the kernel's own arrays stays inside it. A read of a slot that was filled with zero before it is zero or one
// of the values stored to the slot. The range of a vector is that of all its lanes.
class Ranges {
public:
    Ranges(Function& f, ScalarEvolution& se, LoopInfo& li, DominatorTree& dt, function_ref<Value*(Value*)> owner)
        : se(se), li(li), dt(dt), owner(owner) {
        for (Instruction& in : instructions(f)) {
            auto slotOf = [&](Value* at) { return dyn_cast_or_null<AllocaInst>(owner(at)); };
            // A pointer that may be into one slot or another hides the stores made through it.
            if ((isa<PHINode>(in) || isa<SelectInst>(in)) && in.getType()->isPtrOrPtrVectorTy()) {
                auto* whole = slotOf(&in);
                for (Value* op : in.operands())
                    if (op->getType()->isPtrOrPtrVectorTy())
                        if (auto* slot = slotOf(op); slot && slot != whole) unknown.insert(slot);
                continue;
            }
            if (isa<PtrToIntInst>(in)) {
                if (auto* slot = slotOf(in.getOperand(0))) unknown.insert(slot);
                continue;
            }
            if (auto* st = dyn_cast<StoreInst>(&in)) {
                if (auto* slot = slotOf(st->getPointerOperand())) stored[slot].push_back(st->getValueOperand());
                else if (auto* deep = dyn_cast<AllocaInst>(getUnderlyingObject(st->getPointerOperand(), 0)))
                    unknown.insert(deep);
                if (st->getValueOperand()->getType()->isPtrOrPtrVectorTy())
                    if (auto* slot = slotOf(st->getValueOperand())) unknown.insert(slot);
                continue;
            }
            if (isa<LoadInst>(in) || isa<GetElementPtrInst>(in) || isa<CastInst>(in) || isa<PHINode>(in)
                    || isa<SelectInst>(in) || isa<ICmpInst>(in)) continue;
            auto* ii = dyn_cast<IntrinsicInst>(&in);
            if (ii && (ii->isLifetimeStartOrEnd() || ii->getIntrinsicID() == Intrinsic::masked_gather
                       || ii->getIntrinsicID() == Intrinsic::masked_load || ii->getIntrinsicID() == Intrinsic::prefetch)) continue;
            if (ii && (ii->getIntrinsicID() == Intrinsic::masked_store || ii->getIntrinsicID() == Intrinsic::masked_scatter)) {
                if (auto* slot = slotOf(ii->getArgOperand(1))) stored[slot].push_back(ii->getArgOperand(0));
                continue;
            }
            if (auto* set = dyn_cast<MemSetInst>(&in)) {
                auto* slot = slotOf(set->getDest());
                auto* zero = dyn_cast<ConstantInt>(set->getValue());
                if (slot && zero && zero->isZero() && set->getDest()->stripPointerCasts() == slot) zeroed[slot].push_back(set);
                else if (slot) unknown.insert(slot);
                continue;
            }
            // Anything else that is handed a slot's address may write it.
            for (Value* op : in.operands())
                if (op->getType()->isPtrOrPtrVectorTy())
                    if (auto* slot = slotOf(op)) unknown.insert(slot);
        }
    }

    ConstantRange of(Value* v, unsigned depth = 0) {
        const unsigned w = v->getType()->getScalarSizeInBits();
        if (!v->getType()->isIntOrIntVectorTy() || w == 0) return ConstantRange::getFull(w ? w : 64);
        if (auto it = known.find(v); it != known.end()) return it->second;
        if (depth > 48 || !open.insert(v).second) return ConstantRange::getFull(w);
        ConstantRange out = compute(v, w, depth);
        open.erase(v);
        known.insert({v, out});
        return out;
    }

    // Prints `v` and what it is made of, each with its range.
    void tell(Value* v, unsigned depth, unsigned most) {
        if (!v->getType()->isIntOrIntVectorTy()) return;
        errs().indent(depth * 4) << of(v) << "  " << *v << "\n";
        auto* in = dyn_cast<Instruction>(v);
        if (!in || depth >= most) return;
        if (isa<LoadInst>(in) || (isa<IntrinsicInst>(in) && cast<IntrinsicInst>(in)->getIntrinsicID() == Intrinsic::masked_gather)) {
            Value* at = isa<LoadInst>(in) ? in->getOperand(0) : cast<IntrinsicInst>(in)->getArgOperand(0);
            auto* slot = dyn_cast_or_null<AllocaInst>(owner(at));
            errs().indent(depth * 4 + 4) << "slot " << (slot ? slot->getName() : "none") << (slot && unknown.count(slot) ? " unknown" : "")
                                         << (slot && zeroed.count(slot) ? " zeroed" : "") << " stores " << (slot ? stored[slot].size() : 0) << "\n";
            if (slot) for (Value* s : stored[slot]) tell(s, depth + 1, most);
            return;
        }
        for (Value* op : in->operands()) tell(op, depth + 1, most);
    }

private:
    ConstantRange compute(Value* v, unsigned w, unsigned depth) {
        const ConstantRange full = ConstantRange::getFull(w);
        if (auto* c = dyn_cast<ConstantInt>(v)) return ConstantRange(c->getValue());
        if (auto* c = dyn_cast<Constant>(v)) {
            auto* vt = dyn_cast<FixedVectorType>(c->getType());
            if (!vt) return full;
            ConstantRange all = ConstantRange::getEmpty(w);
            for (unsigned k = 0; k < vt->getNumElements(); ++k) {
                auto* lane = dyn_cast_or_null<ConstantInt>(c->getAggregateElement(k));
                if (!lane) return full;
                all = all.unionWith(ConstantRange(lane->getValue()));
            }
            return all;
        }
        // What the analysis knows of a scalar: a counter's range from its loop's turns, a value's from its bits.
        ConstantRange out = full;
        if (!v->getType()->isVectorTy() && se.isSCEVable(v->getType())) out = se.getUnsignedRange(se.getSCEV(v));
        auto both = [&](const ConstantRange& more) { return out.intersectWith(more); };
        // `x - (x / c) * c` is what is left of `x` over `c`, also with the quotient read back from a slot.
        {
            using namespace PatternMatch;
            Value *x, *q, *again;
            const APInt *c, *by;
            if (match(v, m_Sub(m_Value(x), m_c_Mul(m_Value(q), m_APInt(by)))) && !by->isZero()
                    && match(kept(q), m_UDiv(m_Value(again), m_APInt(c))) && *c == *by && same(x, again, 0))
                return both(ConstantRange(APInt(w, 0), *c));
        }
        if (auto* bin = dyn_cast<BinaryOperator>(v))
            return both(of(bin->getOperand(0), depth + 1).binaryOp(bin->getOpcode(), of(bin->getOperand(1), depth + 1)));
        if (auto* cast = dyn_cast<CastInst>(v)) {
            if (!isa<TruncInst>(v) && !isa<ZExtInst>(v) && !isa<SExtInst>(v)) return out;
            return both(of(cast->getOperand(0), depth + 1).castOp(cast->getOpcode(), w));
        }
        if (auto* sel = dyn_cast<SelectInst>(v))
            return both(of(sel->getTrueValue(), depth + 1).unionWith(of(sel->getFalseValue(), depth + 1)));
        if (auto* fr = dyn_cast<FreezeInst>(v)) return both(of(fr->getOperand(0), depth + 1));
        if (auto* ex = dyn_cast<ExtractElementInst>(v)) return both(of(ex->getVectorOperand(), depth + 1));
        if (auto* ins = dyn_cast<InsertElementInst>(v)) {
            ConstantRange lane = of(ins->getOperand(1), depth + 1);
            return isa<UndefValue>(ins->getOperand(0)) ? lane : lane.unionWith(of(ins->getOperand(0), depth + 1));
        }
        if (auto* sh = dyn_cast<ShuffleVectorInst>(v)) {
            ConstantRange lanes = of(sh->getOperand(0), depth + 1);
            return isa<UndefValue>(sh->getOperand(1)) ? lanes : lanes.unionWith(of(sh->getOperand(1), depth + 1));
        }
        if (auto* phi = dyn_cast<PHINode>(v)) return both(merged(phi, w, depth));
        if (auto* ld = dyn_cast<LoadInst>(v)) return held(ld, ld->getPointerOperand(), w, depth);
        if (auto* ii = dyn_cast<IntrinsicInst>(v)) {
            switch (ii->getIntrinsicID()) {
                case Intrinsic::masked_gather: case Intrinsic::masked_load:
                    return isa<UndefValue>(ii->getArgOperand(ii->arg_size() - 1)) ? held(ii, ii->getArgOperand(0), w, depth) : full;
                // A work item's place in its block is under the block's size, which the kernel declares and the
                // launch holds a checked kernel to.
                case Intrinsic::amdgcn_workitem_id_x: case Intrinsic::amdgcn_workitem_id_y:
                case Intrinsic::amdgcn_workitem_id_z: {
                    const unsigned most = deviceBlockItems(*ii->getFunction());
                    return most && w >= 11 ? both(ConstantRange(APInt(w, 0), APInt(w, most))) : out;
                }
                // The lanes below a lane in the low half of its wave: under 32 where a wave is 32 wide.
                case Intrinsic::amdgcn_mbcnt_lo: {
                    auto* from = dyn_cast<ConstantInt>(ii->getArgOperand(1));
                    if (!from || !from->isZero() || w < 6 || deviceWaveWidth(*ii->getFunction()) != 32) return out;
                    if (xpuFault("bounds-lanes-loose")) return out;
                    return both(ConstantRange(APInt(w, 0), APInt(w, 32)));
                }
                case Intrinsic::umin: return both(of(ii->getArgOperand(0), depth + 1).umin(of(ii->getArgOperand(1), depth + 1)));
                case Intrinsic::umax: return both(of(ii->getArgOperand(0), depth + 1).umax(of(ii->getArgOperand(1), depth + 1)));
                case Intrinsic::smin: return both(of(ii->getArgOperand(0), depth + 1).smin(of(ii->getArgOperand(1), depth + 1)));
                case Intrinsic::smax: return both(of(ii->getArgOperand(0), depth + 1).smax(of(ii->getArgOperand(1), depth + 1)));
                default: break;
            }
        }
        return out;
    }

    // The slot a store, a fill or a masked store writes, if any.
    const AllocaInst* written(Instruction& in) {
        Value* at = nullptr;
        if (auto* st = dyn_cast<StoreInst>(&in)) at = st->getPointerOperand();
        else if (auto* mi = dyn_cast<MemIntrinsic>(&in)) at = mi->getDest();
        else if (auto* ii = dyn_cast<IntrinsicInst>(&in)) {
            if (ii->getIntrinsicID() == Intrinsic::masked_store || ii->getIntrinsicID() == Intrinsic::masked_scatter)
                at = ii->getArgOperand(1);
        }
        return at ? dyn_cast_or_null<AllocaInst>(owner(at)) : nullptr;
    }

    // What a read holds when the store that wrote its place is earlier in its block with no other write to
    // the slot between; else the value itself.
    Value* kept(Value* v) {
        auto* ld = dyn_cast<LoadInst>(v);
        auto* slot = ld ? dyn_cast_or_null<AllocaInst>(owner(ld->getPointerOperand())) : nullptr;
        if (!slot || unknown.count(slot)) return v;
        for (Instruction* in = ld->getPrevNode(); in; in = in->getPrevNode()) {
            if (written(*in) != slot) continue;
            auto* st = dyn_cast<StoreInst>(in);
            if (st && st->getValueOperand()->getType() == ld->getType() && same(st->getPointerOperand(), ld->getPointerOperand(), 0))
                return st->getValueOperand();
            return v;
        }
        return v;
    }

    // Whether `a` and `b` are one value: the same computation over the same values, or two reads of one place
    // of a slot in one block with no write to the slot between them.
    bool same(Value* a, Value* b, unsigned depth) {
        if (a == b) return true;
        auto *x = dyn_cast<Instruction>(a), *y = dyn_cast<Instruction>(b);
        if (!x || !y || depth > 8 || x->getType() != y->getType()) return false;
        if (auto *lx = dyn_cast<LoadInst>(x), *ly = dyn_cast<LoadInst>(y); lx && ly) {
            auto* slot = dyn_cast_or_null<AllocaInst>(owner(lx->getPointerOperand()));
            if (!slot || unknown.count(slot) || lx->getParent() != ly->getParent() || lx->isVolatile() || ly->isVolatile()) return false;
            if (!same(lx->getPointerOperand(), ly->getPointerOperand(), depth + 1)) return false;
            Instruction *first = lx->comesBefore(ly) ? lx : ly, *last = first == lx ? ly : lx;
            for (Instruction* in = first->getNextNode(); in != last; in = in->getNextNode())
                if (written(*in) == slot) return false;
            return true;
        }
        const bool pure = isa<GetElementPtrInst>(x) || isa<CastInst>(x) || isa<BinaryOperator>(x);
        if (!pure || !x->isSameOperationAs(y)) return false;
        for (unsigned k = 0; k < x->getNumOperands(); ++k)
            if (!same(x->getOperand(k), y->getOperand(k), depth + 1)) return false;
        return true;
    }

    // A phi is one of what reaches it; a vector that a loop steps by a constant goes as far as the loop turns.
    ConstantRange merged(PHINode* phi, unsigned w, unsigned depth) {
        const ConstantRange full = ConstantRange::getFull(w);
        if (phi->getType()->isVectorTy() && phi->getNumIncomingValues() == 2) {
            Loop* loop = li.getLoopFor(phi->getParent());
            for (unsigned side = 0; loop && loop->getHeader() == phi->getParent() && side < 2; ++side) {
                auto* step = dyn_cast<BinaryOperator>(phi->getIncomingValue(side));
                if (!step || step->getOpcode() != Instruction::Add || step->getOperand(0) != phi) continue;
                const unsigned turns = se.getSmallConstantMaxTripCount(loop);
                ConstantRange by = of(step->getOperand(1), depth + 1);
                if (turns == 0 || by.isFullSet() || by.isWrappedSet()) return full;
                ConstantRange way(APInt(w, 0), by.getUnsignedMax() * APInt(w, turns - 1) + 1);
                bool over = false;
                (void) by.getUnsignedMax().umul_ov(APInt(w, turns), over);
                return over ? full : of(phi->getIncomingValue(1 - side), depth + 1).add(way);
            }
        }
        ConstantRange all = ConstantRange::getEmpty(w);
        for (Value* in : phi->incoming_values()) {
            if (in == phi) continue;
            all = all.unionWith(of(in, depth + 1));
            if (all.isFullSet()) break;
        }
        return all.isEmptySet() ? full : all;
    }

    // What `reader` gets at `at`: zero, or one of the values stored to the slot, where the slot was filled
    // with zero before the read.
    ConstantRange held(Instruction* reader, Value* at, unsigned w, unsigned depth) {
        const ConstantRange full = ConstantRange::getFull(w);
        auto* slot = dyn_cast_or_null<AllocaInst>(owner(at));
        auto fill = slot ? zeroed.find(slot) : zeroed.end();
        if (fill == zeroed.end() || unknown.count(slot)) return full;
        if (llvm::none_of(fill->second, [&](Instruction* set) { return dt.dominates(set, reader); })) return full;
        if (!reading.insert(slot).second) return full;
        ConstantRange all(APInt(w, 0));
        for (Value* v : stored[slot]) {
            if (v->getType()->getScalarSizeInBits() != w || !v->getType()->isIntOrIntVectorTy()) { all = full; break; }
            all = all.unionWith(of(v, depth + 1));
            if (all.isFullSet()) break;
        }
        reading.erase(slot);
        return all;
    }

    ScalarEvolution& se;
    LoopInfo& li;
    DominatorTree& dt;
    function_ref<Value*(Value*)> owner;
    std::map<const AllocaInst*, SmallVector<Value*, 8>> stored;
    std::map<const AllocaInst*, SmallVector<Instruction*, 2>> zeroed;
    SmallPtrSet<const AllocaInst*, 8> unknown, reading;
    std::map<const Value*, ConstantRange> known;
    SmallPtrSet<const Value*, 32> open;
};

// Memory an instruction touches: `bytes` at `at`, or at each lane of it whose `mask` is set.
// `fork`: where branches or a choice join the owners `at` may rest on, when it rests on no single one.
// `kept`: the read of a per-item slot that gives back the address `at` rests on, when it rests on one.
// `lanes`: `at` is a vector of addresses put together lane by lane, each lane with an owner of its own.
// `fixed`: the constant part of `at`, once it is placed within its group.
struct Access {
    Instruction* in; Value* at; uint64_t bytes; Value* mask;
    Value* fork = nullptr; Instruction* kept = nullptr; bool lanes = false;
    int64_t fixed = 0;
    // The read of a buffer's address out of an array of buffers that `at` rests on, when it rests on one.
    Instruction* handle = nullptr;
};

class AccessBounds {
public:
    AccessBounds(Function& f, unsigned realArgs, unsigned blockSizes, unsigned mostItems, bool trap, bool ownMemory,
                 bool note)
        : f(f), allArgs(realArgs), blockSizes(blockSizes), mostItems(mostItems), realArgs(std::min(realArgs, 64u)),
          trap(trap), ownMemory(ownMemory), noted(note), dl(f.getParent()->getDataLayout()) {}

    // A device kernel: `lengths[i]` is argument i's bytes, or null for one that is no buffer.
    void onDevice(ArrayRef<Value*> lengths, Value* faultRecord, Value* kernelTag) {
        deviceLengths.assign(lengths.begin(), lengths.end());
        record = faultRecord;
        tag = kernelTag;
    }

    void withHandles(uint64_t arrays, uint64_t words) {
        arrayArgs = arrays;
        wordArgs = words;
    }

private:
    struct Group;

public:
    unsigned run() {
        SmallVector<Access, 64> all;
        for (Instruction& in : instructions(f)) collect(in, all);
        if (ownMemory) holdBlockToItsLimit();
        if (all.empty() && runs.empty()) { refuseUntied(); return unnamed; }
        std::vector<Group> groups = grouped(all);
        if (ownMemory) {
            // Analyses of the block as it stands; nothing below changes its shape until they are done with.
            PassBuilder pb;
            LoopAnalysisManager lam; FunctionAnalysisManager fam; CGSCCAnalysisManager cam; ModuleAnalysisManager mam;
            pb.registerModuleAnalyses(mam); pb.registerCGSCCAnalyses(cam); pb.registerFunctionAnalyses(fam);
            pb.registerLoopAnalyses(lam); pb.crossRegisterProxies(lam, fam, cam, mam);
            auto owns = [&](Value* at) { return owner(at); };
            Ranges ranges(f, fam.getResult<ScalarEvolutionAnalysis>(f), fam.getResult<LoopAnalysis>(f),
                          fam.getResult<DominatorTreeAnalysis>(f), owns);
            const size_t before = groups.size();
            const char* why = std::getenv("CAJETA_XPU_CPU_BOUNDS_WHY");
            const bool told = why && f.getName().contains(why);
            if (told && std::getenv("CAJETA_XPU_CPU_BOUNDS_IR")) {
                std::error_code ec;
                raw_fd_ostream out(std::getenv("CAJETA_XPU_CPU_BOUNDS_IR"), ec);
                if (!ec) f.print(out);
            }
            llvm::erase_if(groups, [&](const Group& g) {
                const bool shown = inside(g, ranges);
                if (told && !shown && g.root.value && ownBytes(owner(g.first.at))) {
                    errs() << "[access-bounds-left] " << *g.first.in << "\n    of " << *ownBytes(owner(g.first.at))
                           << " bytes, from " << g.low << " to " << g.high << ", by " << g.scale << ", form " << (int) g.root.form
                           << ", lane " << g.root.lane << (g.ptr->stripPointerCasts() == owner(g.first.at) ? "" : ", not from its start")
                           << "\n";
                    ranges.tell(g.root.value, 1, 7);
                    tellSteps(g.ptr, owner(g.first.at), ranges);
                }
                return shown;
            });
            if (noted) errs() << "[access-bounds] " << f.getName() << ": " << (before - groups.size()) << " of " << before
                              << " checks shown when built\n";
        }
        IRBuilder<> b(&*f.getEntryBlock().getFirstNonPHIOrDbgOrAlloca());
        Module& m = *f.getParent();
        if (record) {
            // Only a place in the entry block for what the checks work out once.
            lengths = b.CreateIntrinsic(Intrinsic::donothing, {});
            faultWord = b.CreateAlloca(b.getInt1Ty(), nullptr, "bounds.fault");
            b.CreateStore(b.getFalse(), faultWord);
            sink = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), record, 64, "bounds.sink");
        } else {
            FunctionCallee where = m.getOrInsertFunction("__cajeta_xpu_cpu_block_lengths", b.getPtrTy());
            if (auto* fn = dyn_cast<Function>(where.getCallee())) {
                fn->setDoesNotThrow();
                fn->setOnlyReadsMemory();
                fn->setWillReturn();
            }
            lengths = b.CreateCall(where, {}, "lengths");
        }
        // What a kernel states its buffers hold, in bytes, worked out once at the entry.
        after = cast<Instruction>(lengths);
        for (Argument& arg : f.args())
            if (Value* bytes = statedBytes(f, arg.getArgNo(), after->getNextNode())) {
                stated[&arg] = bytes;
                // What the checks work out once goes after what they are worked out from.
                if (auto* last = dyn_cast<Instruction>(bytes)) after = last;
            }
        for (const Group& g : groups) check(g);
        for (const Run& r : runs) checkRun(r);
        // How many checks each buffer argument and the kernel's own arrays were left with, for the build's reader.
        std::map<unsigned, unsigned> kept;
        unsigned own = 0;
        for (const Group& g : groups) {
            if (g.first.fork || g.first.kept || g.first.lanes || g.first.handle) continue;
            Value* of = owner(g.first.at);
            if (auto* arg = dyn_cast_or_null<Argument>(of)) kept[arg->getArgNo()] += !itemSlots(arg);
            else if (of && ownBytes(of)) ++own;
        }
        for (auto& [arg, n] : kept)
            if (n) f.addFnAttr("cajeta.xpu.checks." + std::to_string(arg), std::to_string(n));
        if (own) f.addFnAttr("cajeta.xpu.checks.own", std::to_string(own));
        if (record) {
            cast<Instruction>(lengths)->eraseFromParent();
            reportAtReturns();
            if (noted)
                errs() << "[access-bounds] " << f.getName() << ": device checks by index " << movedByIndex << ", by address "
                       << movedByAddress << ", by mask " << movedByMask << ", ending the work item " << stopped << "\n";
        }
        refuseUntied();
        return unnamed;
    }

    // Marks each own array whose every access is shown inside it, for blocks within the kernel's limit. An array
    // is passed over when anything but a load, a store or a fill of fixed length reaches it.
    unsigned showArrays() {
        SmallVector<Access, 64> all;
        // What this pass cannot name is said by the checks themselves, later.
        const bool said = noted;
        noted = false;
        for (Instruction& in : instructions(f))
            if (!isa<IntrinsicInst>(in) || !isMaskedLoadOrStore(cast<IntrinsicInst>(&in))) collect(in, all);
        noted = said;
        // The block's sizes are held to the limit for the proof alone: the loops reach the vectorizer as they
        // were, and checkBufferAccesses puts in the test that makes the limit true.
        SmallVector<std::pair<Instruction*, Argument*>, 3> heldSizes;
        if (mostItems != 0 && blockSizes + 3 <= f.arg_size()) {
            IRBuilder<> b(&*f.getEntryBlock().getFirstNonPHIOrDbgOrAlloca());
            for (unsigned d = 0; d < 3; ++d) {
                Argument* size = f.getArg(blockSizes + d);
                auto* held = cast<Instruction>(b.CreateBinaryIntrinsic(Intrinsic::umin, size, b.getInt32(mostItems)));
                size->replaceUsesWithIf(held, [&](Use& u) { return isa<Instruction>(u.getUser()) && u.getUser() != held; });
                heldSizes.push_back({held, size});
            }
        }
        const unsigned shown = showArraysHeld(all);
        for (auto& [held, size] : heldSizes) {
            held->replaceAllUsesWith(size);
            held->eraseFromParent();
        }
        return shown;
    }

    // A constant table with an access not shown inside it stops being constant until closeTables: a pass that
    // reads a table's values takes every access as in range, and would fold the access away before its check.
    void openTable(const Group& g, Ranges& ranges) {
        auto* table = dyn_cast_or_null<GlobalVariable>(owner(g.first.at));
        if (!table || !table->isConstant() || !table->hasLocalLinkage() || inside(g, ranges)) return;
        table->setConstant(false);
        table->setMetadata(kOpenTable, MDNode::get(f.getContext(), {}));
        if (noted) errs() << "[access-bounds] " << f.getName() << ": table " << table->getName() << " is not read as constant until its checks are placed\n";
    }

    unsigned showArraysHeld(ArrayRef<Access> all) {
        PassBuilder pb;
        LoopAnalysisManager lam; FunctionAnalysisManager fam; CGSCCAnalysisManager cam; ModuleAnalysisManager mam;
        pb.registerModuleAnalyses(mam); pb.registerCGSCCAnalyses(cam); pb.registerFunctionAnalyses(fam);
        pb.registerLoopAnalyses(lam); pb.crossRegisterProxies(lam, fam, cam, mam);
        auto owns = [&](Value* at) { return owner(at); };
        Ranges ranges(f, fam.getResult<ScalarEvolutionAnalysis>(f), fam.getResult<LoopAnalysis>(f),
                      fam.getResult<DominatorTreeAnalysis>(f), owns);
        const char* why = std::getenv("CAJETA_XPU_CPU_BOUNDS_WHY");
        const bool told = why && f.getName().contains(why);
        std::map<AllocaInst*, bool> arrays;
        for (const Group& g : grouped(all)) {
            openTable(g, ranges);
            auto* slot = dyn_cast_or_null<AllocaInst>(g.first.fork || g.first.kept || g.first.handle ? nullptr : owner(g.first.at));
            if (!slot || itemSlots(slot) || !ownBytes(slot)) continue;
            auto [it, fresh] = arrays.try_emplace(slot, reachedOnlyByAccesses(slot));
            if (!it->second) continue;
            it->second = inside(g, ranges);
            if (told && !it->second) {
                errs() << "[own-array-left] " << slot->getName() << ": " << *g.first.in << "\n";
                if (g.root.value) ranges.tell(g.root.value, 1, 7);
            }
        }
        unsigned shown = 0;
        for (auto& [slot, ok] : arrays) {
            if (!ok) continue;
            slot->setMetadata("cajeta.xpu.shown", MDNode::get(f.getContext(), {}));
            ++shown;
        }
        showExtentsHeld(all, fam, told);
        if (noted && !arrays.empty())
            errs() << "[access-bounds] " << f.getName() << ": " << shown << " of " << arrays.size() << " own arrays shown when built\n";
        return shown;
    }

    // Marks each buffer argument whose every access is shown under the extent the kernel states of it
    // (kernel-buffer-extents 5), and gives how many.
    unsigned showExtents() {
        SmallVector<Access, 64> all;
        const bool said = noted;
        noted = false;
        for (Instruction& in : instructions(f))
            if (!isa<IntrinsicInst>(in) || !isMaskedLoadOrStore(cast<IntrinsicInst>(&in))) collect(in, all);
        noted = said;
        PassBuilder pb;
        LoopAnalysisManager lam; FunctionAnalysisManager fam; CGSCCAnalysisManager cam; ModuleAnalysisManager mam;
        pb.registerModuleAnalyses(mam); pb.registerCGSCCAnalyses(cam); pb.registerFunctionAnalyses(fam);
        pb.registerLoopAnalyses(lam); pb.crossRegisterProxies(lam, fam, cam, mam);
        const char* why = std::getenv("CAJETA_XPU_CPU_BOUNDS_WHY");
        const bool told = why && f.getName().contains(why);
        if (told && std::getenv("CAJETA_XPU_CPU_BOUNDS_IR")) {
            std::error_code ec;
            raw_fd_ostream out(std::getenv("CAJETA_XPU_CPU_BOUNDS_IR"), ec);
            if (!ec) f.print(out);
        }
        return showExtentsHeld(all, fam, told);
    }

    // The blocks the kernel can reach: a branch or a switch on a number goes one way only, and so does one on a
    // join that every way in found so far hands the same number.
    SmallPtrSet<BasicBlock*, 32> reachedBlocks() {
        SmallPtrSet<BasicBlock*, 32> out;
        std::set<std::pair<BasicBlock*, BasicBlock*>> taken;
        SmallVector<BasicBlock*, 32> work{&f.getEntryBlock()};
        auto fixed = [&](Value* on, BasicBlock* in) -> ConstantInt* {
            if (auto* number = dyn_cast<ConstantInt>(on)) return number;
            auto* join = dyn_cast<PHINode>(on);
            if (!join || join->getParent() != in) return nullptr;
            ConstantInt* one = nullptr;
            for (unsigned k = 0; k < join->getNumIncomingValues(); ++k) {
                if (!taken.count({join->getIncomingBlock(k), in})) continue;
                auto* number = dyn_cast<ConstantInt>(join->getIncomingValue(k));
                if (!number || (one && one->getValue() != number->getValue())) return nullptr;
                one = number;
            }
            return one;
        };
        while (!work.empty()) {
            BasicBlock* bb = work.pop_back_val();
            out.insert(bb);
            Instruction* end = bb->getTerminator();
            SmallVector<BasicBlock*, 4> next;
            auto* br = dyn_cast<BranchInst>(end);
            auto* sw = dyn_cast<SwitchInst>(end);
            ConstantInt* on = br && br->isConditional() ? fixed(br->getCondition(), bb) : sw ? fixed(sw->getCondition(), bb) : nullptr;
            if (on && br) next.push_back(br->getSuccessor(on->isZero() ? 1 : 0));
            else if (on && sw) next.push_back(sw->findCaseValue(on)->getCaseSuccessor());
            else next.append(succ_begin(bb), succ_end(bb));
            for (BasicBlock* to : next)
                if (taken.insert({bb, to}).second) work.push_back(to);
        }
        return out;
    }

    unsigned showExtentsHeld(ArrayRef<Access> all, FunctionAnalysisManager& fam, bool told) {
        ExtentProof proof(f, fam.getResult<DominatorTreeAnalysis>(f), fam.getResult<LoopAnalysis>(f),
                          fam.getResult<ScalarEvolutionAnalysis>(f));
        std::map<Argument*, bool> buffers;
        const SmallPtrSet<BasicBlock*, 32> reached = reachedBlocks();
        for (const Access& a : all) {
            auto* arg = dyn_cast_or_null<Argument>(a.fork || a.kept || a.lanes || a.handle ? nullptr : owner(a.at));
            if (!arg || !f.hasFnAttribute("cajeta.xpu.extent." + std::to_string(arg->getArgNo()))) continue;
            if (!reached.count(a.in->getParent())) continue;
            auto [it, fresh] = buffers.try_emplace(arg, reachedOnlyByAccesses(arg));
            if (!it->second) continue;
            std::string why;
            it->second = !a.mask && proof.shows(a.in, a.at, a.bytes, arg, told ? &why : nullptr);
            if (told && !it->second)
                errs() << "[extent-left] " << f.getName() << " argument " << arg->getArgNo() << ": " << *a.in << "\n    "
                       << (a.mask ? "under a mask" : why) << "\n";
        }
        unsigned shown = 0;
        for (auto& [arg, ok] : buffers) {
            if (ok) f.addFnAttr("cajeta.xpu.extent.shown." + std::to_string(arg->getArgNo()));
            shown += ok;
            if (noted)
                errs() << "[access-bounds] " << f.getName() << ": argument " << arg->getArgNo()
                       << (ok ? " is shown under its stated extent" : " is not shown under its stated extent") << "\n";
        }
        return shown;
    }

    static bool isMaskedLoadOrStore(const IntrinsicInst* ii) {
        return ii->getIntrinsicID() == Intrinsic::masked_load || ii->getIntrinsicID() == Intrinsic::masked_store;
    }

    // Whether every use of `slot` is the address of a load, a store or a fill or copy of fixed length, through
    // offsets and casts alone. A masked access, a choice between pointers or a call leaves the array checked.
    bool reachedOnlyByAccesses(Value* slot) {
        SmallVector<Value*, 16> work{slot};
        SmallPtrSet<Value*, 16> seen;
        while (!work.empty()) {
            Value* p = work.pop_back_val();
            if (!seen.insert(p).second) continue;
            for (User* u : p->users()) {
                if (isa<GetElementPtrInst>(u) || isa<BitCastInst>(u) || isa<AddrSpaceCastInst>(u)) {
                    if (u->getType()->isVectorTy()) return false;
                    work.push_back(u);
                } else if (auto* ld = dyn_cast<LoadInst>(u)) {
                    if (ld->getPointerOperand() != p) return false;
                } else if (auto* st = dyn_cast<StoreInst>(u)) {
                    if (st->getPointerOperand() != p || st->getValueOperand() == p) return false;
                } else if (auto* ii = dyn_cast<IntrinsicInst>(u)) {
                    if (ii->isLifetimeStartOrEnd()) continue;
                    auto* mi = dyn_cast<MemIntrinsic>(ii);
                    if (!mi || !isa<ConstantInt>(mi->getLength())) return false;
                } else if (!isa<ICmpInst>(u)) {
                    return false;
                }
            }
        }
        return true;
    }

    // A block with more work items than the kernel declares runs nothing, so that what is shown of its own
    // arrays when it is built holds for every block that runs.
    void holdBlockToItsLimit() {
        if (mostItems == 0 || blockSizes + 3 > f.arg_size() || f.hasFnAttribute("cajeta.xpu.block-held")) return;
        f.addFnAttr("cajeta.xpu.block-held");
        Instruction* at = &*f.getEntryBlock().getFirstNonPHIOrDbgOrAlloca();
        IRBuilder<> b(at);
        Value* most = b.getInt32(mostItems);
        Value *items = b.getInt64(1), *over = b.getFalse();
        for (unsigned d = 0; d < 3; ++d) {
            Value* size = f.getArg(blockSizes + d);
            over = b.CreateOr(over, b.CreateICmpUGT(size, most));
            items = b.CreateMul(items, b.CreateZExt(size, b.getInt64Ty()));
        }
        over = b.CreateOr(over, b.CreateICmpUGT(items, b.getInt64(mostItems)));
        stopWhen(over, at, b.getInt32(-2), [&](IRBuilder<>&) { return items; });
        b.SetInsertPoint(at);
        for (unsigned d = 0; d < 3; ++d) {
            Argument* size = f.getArg(blockSizes + d);
            Value* held = b.CreateBinaryIntrinsic(Intrinsic::umin, size, most, {}, "items");
            size->replaceUsesWithIf(held, [&](Use& u) {
                auto* in = dyn_cast<Instruction>(u.getUser());
                return in && in != held && in->getParent() != &f.getEntryBlock();
            });
        }
    }

    // Whether every access of `g` is shown to stay inside the kernel's own array it points into.
    bool inside(const Group& g, Ranges& ranges) {
        const Access& a = g.first;
        if (a.fork || a.kept || a.lanes || a.handle || a.at->getType()->isVectorTy()) return false;
        Value* base = owner(a.at);
        auto size = ownBytes(base);
        if (!size) return false;
        const APInt span = g.high - g.low;
        if (span.isNegative() || span.ugt(*size)) return false;
        // What lies between the owner's start and the group's pointer: offsets by values of known ranges.
        auto under = offsetRange(g.ptr, base, ranges);
        if (!under) return false;
        ConstantRange part(APInt(64, 0));
        if (Value* v = g.root.value) {
            ConstantRange narrow = ranges.of(v);
            if (g.root.form == Form::Wide && narrow.getBitWidth() != 64) return false;
            part = g.root.form == Form::Signed ? narrow.signExtend(64) : narrow.zextOrTrunc(64);
        }
        // Each sum is one that cannot wrap, so that the highest value the result gives is the highest there is.
        bool wraps = false;
        auto sum = [&](const ConstantRange& x, const ConstantRange& y) {
            if (x.isFullSet() || y.isFullSet() || x.isSignWrappedSet() || y.isSignWrappedSet()) { wraps = true; return x; }
            bool lowOver = false, highOver = false;
            (void) x.getSignedMin().sadd_ov(y.getSignedMin(), lowOver);
            (void) x.getSignedMax().sadd_ov(y.getSignedMax(), highOver);
            wraps = wraps || lowOver || highOver;
            return x.add(y);
        };
        ConstantRange scaled = part.multiply(ConstantRange(g.scale));
        ConstantRange off = sum(sum(*under, scaled), ConstantRange(g.low));
        if (wraps || off.isEmptySet() || off.isFullSet() || off.getSignedMin().isNegative()) return false;
        return off.getUnsignedMax().ult(APInt(64, *size) - span + 1);
    }

    // Prints each step between `base` and `p` with its range, for whoever asks why an access stays checked.
    void tellSteps(Value* p, Value* base, Ranges& ranges) {
        for (unsigned hops = 0; hops < 16 && p != base; ++hops) {
            auto* gep = dyn_cast<GEPOperator>(p);
            if (!gep) { errs() << "    step" << *p << "\n"; return; }
            errs() << "    step" << *gep << "\n";
            for (Value* v : gep->indices()) if (!isa<Constant>(v)) ranges.tell(v, 2, 8);
            p = gep->getPointerOperand();
        }
    }

    // The range of `p`'s distance from `base`, reached through offsets and casts; none when it is not known.
    std::optional<ConstantRange> offsetRange(Value* p, Value* base, Ranges& ranges) {
        ConstantRange total(APInt(64, 0));
        for (unsigned hops = 0; hops < 16; ++hops) {
            if (p == base) return total;
            auto* op = dyn_cast<Operator>(p);
            if (op && (op->getOpcode() == Instruction::AddrSpaceCast || op->getOpcode() == Instruction::BitCast)) {
                p = op->getOperand(0);
                continue;
            }
            auto* gep = dyn_cast<GEPOperator>(p);
            if (!gep || gep->getType()->isVectorTy()) return std::nullopt;
            const unsigned w = dl.getIndexTypeSizeInBits(gep->getType());
            SmallMapVector<Value*, APInt, 4> steps;
            APInt fixed(w, 0);
            if (!gep->collectOffset(dl, w, steps, fixed)) return std::nullopt;
            total = total.add(ConstantRange(fixed.sext(64)));
            for (auto& [v, scale] : steps) {
                ConstantRange of = ranges.of(v);
                if (of.isFullSet() || of.getBitWidth() > 64) return std::nullopt;
                // An index is taken with its sign; a range that wraps as a signed value says nothing.
                if (of.isSignWrappedSet()) return std::nullopt;
                total = total.add(of.signExtend(64).multiply(ConstantRange(scale.sext(64))));
            }
            if (total.isFullSet()) return std::nullopt;
            p = gep->getPointerOperand();
        }
        return std::nullopt;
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
    // How a stretch's varying part is read: a 64-bit value as it is, or a 32-bit one widened with or without
    // its sign. With `lane` set, `value` is a vector of 32-bit values and the part is that lane of it.
    enum class Form { Wide, Signed, Unsigned };
    struct Root { Value* value = nullptr; Form form = Form::Wide; int lane = -1; };

    // The stretch is `[low, high)` bytes from `ptr + scale * root`; `lanes` has a bit for each lane read.
    struct Group {
        Access first; Value* ptr; Root root; APInt scale, low, high; uint64_t lanes = 0;
        SmallVector<Access, 2> rest;   // the accesses after the first that its check covers
    };

    // `at` as `ptr + scale * root + fixed`, with the constants inside the index counted as fixed. `small`: what
    // `at` points into is under 2^31 bytes, so a signed 32-bit index that wraps is out of range either way.
    void place(Value* at, bool small, Value*& ptr, Root& root, APInt& scale, APInt& fixed) {
        fixed = APInt(64, 0);
        scale = APInt(64, 0);
        root = Root();
        ptr = at;
        // A device's workgroup memory is addressed in 32 bits, which a small array's index cannot wrap.
        const unsigned w = dl.getIndexTypeSizeInBits(at->getType());
        if (w != 64 && !(w == 32 && small)) return;
        APInt direct(w, 0);
        ptr = at->stripAndAccumulateConstantOffsets(dl, direct, /*AllowNonInbounds=*/true);
        fixed = direct.sext(64);
        auto* gep = dyn_cast<GEPOperator>(ptr);
        SmallMapVector<Value*, APInt, 4> steps;
        APInt own(w, 0);
        if (!gep || !gep->collectOffset(dl, w, steps, own) || steps.size() != 1) return;
        Value* v = steps.begin()->first;
        if (!v->getType()->isIntegerTy(w)) return;
        APInt inside(64, 0);
        auto constantAdded = [](Value* x) -> BinaryOperator* {
            auto* bin = dyn_cast<BinaryOperator>(x);
            if (!bin || !isa<ConstantInt>(bin->getOperand(1))) return nullptr;
            auto* apart = dyn_cast<PossiblyDisjointInst>(bin);
            return bin->getOpcode() == Instruction::Add || (apart && apart->isDisjoint()) ? bin : nullptr;
        };
        // The 32-bit value the index is made of, and whether it is widened with its sign.
        Value* narrow = nullptr;
        bool isSigned = true;
        if (w == 64) {
            // An index taken out of a vector of them is worked out here without the vector.
            if (auto* lane = dyn_cast<ExtractElementInst>(v))
                if (auto* which = dyn_cast<ConstantInt>(lane->getIndexOperand())) {
                    IRBuilder<> b(lane);
                    if (Value* alone = laneOf(lane->getVectorOperand(), (unsigned) which->getZExtValue(), b, 0)) v = alone;
                }
            while (BinaryOperator* bin = constantAdded(v)) {
                inside += cast<ConstantInt>(bin->getOperand(1))->getValue();
                v = bin->getOperand(0);
            }
            root.value = v;
            auto* widened = dyn_cast<CastInst>(v);
            if (widened && (isa<SExtInst>(v) || isa<ZExtInst>(v)) && widened->getSrcTy()->isIntegerTy(32)) {
                isSigned = isa<SExtInst>(v);
                narrow = widened->getOperand(0);
            }
        } else {
            narrow = v;
        }
        if (narrow) {
            root.form = isSigned ? Form::Signed : Form::Unsigned;
            if (auto* lane = dyn_cast<ExtractElementInst>(narrow))
                if (auto* which = dyn_cast<ConstantInt>(lane->getIndexOperand())) {
                    IRBuilder<> b(lane);
                    auto* vt = dyn_cast<FixedVectorType>(lane->getVectorOperandType());
                    if (Value* alone = laneOf(lane->getVectorOperand(), (unsigned) which->getZExtValue(), b, 0)) narrow = alone;
                    else if (vt && vt->getNumElements() <= 64) root.lane = (int) which->getZExtValue();
                }
            if (root.lane >= 0) {
                root.value = cast<ExtractElementInst>(narrow)->getVectorOperand();
            } else {
                // `ext(x + c)` is `ext(x) + c` where the sum cannot wrap.
                while (BinaryOperator* bin = constantAdded(narrow)) {
                    const bool whole = isa<PossiblyDisjointInst>(bin)
                        || (isSigned ? small || bin->hasNoSignedWrap() : bin->hasNoUnsignedWrap());
                    if (!whole) break;
                    const APInt& c = cast<ConstantInt>(bin->getOperand(1))->getValue();
                    inside += isSigned ? c.sext(64) : c.zext(64);
                    narrow = bin->getOperand(0);
                }
                root.value = narrow;
            }
        }
        scale = steps.begin()->second.sext(64);
        fixed += own.sext(64) + scale * inside;
        APInt below(w, 0);
        ptr = gep->getPointerOperand()->stripAndAccumulateConstantOffsets(dl, below, /*AllowNonInbounds=*/true);
        fixed += below.sext(64);
    }

    // The bytes of the kernel's own memory `base`, when they are known here.
    std::optional<uint64_t> ownBytes(const Value* base) {
        if (auto* gv = dyn_cast_or_null<GlobalVariable>(base)) return dl.getTypeAllocSize(gv->getValueType()).getFixedValue();
        auto* slot = dyn_cast_or_null<AllocaInst>(base);
        auto* n = slot ? dyn_cast<ConstantInt>(slot->getArraySize()) : nullptr;
        if (!n) return std::nullopt;
        return dl.getTypeAllocSize(slot->getAllocatedType()).getFixedValue() * n->getZExtValue();
    }

    std::vector<Group> grouped(ArrayRef<Access> all) {
        std::vector<Group> out;
        std::map<std::tuple<const Value*, const Value*, uint64_t, int, int64_t>, size_t> open;
        const BasicBlock* block = nullptr;
        for (const Access& a : all) {
            APInt at(64, 0), scale(64, 0);
            Value* ptr = a.at;
            Root root;
            if (!a.at->getType()->isVectorTy() && !a.kept && !a.handle) {
                auto bytes = ownBytes(owner(a.at));
                place(a.at, bytes && *bytes < (uint64_t(1) << 31), ptr, root, scale, at);
            }
            APInt end = at + a.bytes;
            if (a.in->getParent() != block) { block = a.in->getParent(); open.clear(); }
            // The lanes of one vector share a check only at one place and width; other stretches grow.
            const bool laned = root.lane >= 0;
            auto [it, fresh] = open.try_emplace({ptr, root.value, scale.getZExtValue(),
                                                 (int) root.form * 2 + (laned ? 1 : 0),
                                                 laned ? at.getSExtValue() * 64 + (int64_t) a.bytes : 0}, out.size());
            bool apart = a.fork || a.kept || a.handle || a.at->getType()->isVectorTy() || (!fresh && between(out[it->second].first.in, a.in));
            // A stretch stays far below 2^63 bytes, so that its ends cannot meet around the top.
            if (!fresh && !apart) {
                const Group& g = out[it->second];
                APInt span = APIntOps::smax(g.high, end) - APIntOps::smin(g.low, at);
                apart = span.isNegative() || span.ugt(APInt(64, uint64_t(1) << 40));
            }
            Access placed = a;
            placed.fixed = at.getSExtValue();
            if (fresh || apart) {
                it->second = out.size();
                out.push_back({placed, ptr, root, scale, at, end, laned ? uint64_t(1) << root.lane : 0});
                continue;
            }
            Group& g = out[it->second];
            g.rest.push_back(placed);
            g.low = APIntOps::smin(g.low, at);
            g.high = APIntOps::smax(g.high, end);
            if (laned) g.lanes |= uint64_t(1) << root.lane;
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
                case Intrinsic::memcpy: case Intrinsic::memmove: case Intrinsic::memset:
                case Intrinsic::memcpy_inline: case Intrinsic::memset_inline: {
                    auto* n = dyn_cast<ConstantInt>(ii->getArgOperand(2));
                    const bool fill = ii->getIntrinsicID() == Intrinsic::memset || ii->getIntrinsicID() == Intrinsic::memset_inline;
                    for (unsigned k = 0; k < (fill ? 1u : 2u); ++k) {
                        if (n) add({&in, ii->getArgOperand(k), n->getZExtValue(), nullptr}, all);
                        else addRun({ii, ii->getArgOperand(k), ii->getArgOperand(2), 1});
                    }
                    return;
                }
                case Intrinsic::experimental_memset_pattern:
                    addRun({ii, ii->getArgOperand(0), ii->getArgOperand(2), size(ii->getArgOperand(1)->getType())});
                    return;
                default: handed(*ii); return;
            }
        } else if (auto* call = dyn_cast<CallBase>(&in)) {
            handed(*call);
        }
        if (a.at) add(a, all);
    }

    // A masked access touches each lane alone, so it is checked as a gather of consecutive places.
    void masked(IntrinsicInst* ii, unsigned ptr, unsigned mask, Type* type, SmallVectorImpl<Access>& all) {
        Value* base = ii->getArgOperand(ptr);
        if (!owner(base)) {
            auto* lanes = cast<FixedVectorType>(type);
            const uint64_t each = dl.getTypeStoreSize(lanes->getElementType()).getFixedValue();
            if (Value* fork = forkOf(base)) { all.push_back({ii, base, each, ii->getArgOperand(mask), fork}); return; }
            Instruction* kept = keptOf(base);
            if (!kept) { note(ii, base); return; }
            IRBuilder<> b(ii);
            SmallVector<Constant*, 16> steps;
            for (unsigned k = 0; k < lanes->getNumElements(); ++k) steps.push_back(b.getInt64(k));
            all.push_back({ii, b.CreateGEP(lanes->getElementType(), base, ConstantVector::get(steps)), each,
                           ii->getArgOperand(mask), nullptr, kept});
            return;
        }
        if (itemSlots(owner(base))) return;
        IRBuilder<> b(ii);
        auto* vt = cast<FixedVectorType>(type);
        SmallVector<Constant*, 16> lanes;
        for (unsigned k = 0; k < vt->getNumElements(); ++k) lanes.push_back(b.getInt64(k));
        Value* each = b.CreateGEP(vt->getElementType(), base, ConstantVector::get(lanes));
        all.push_back({ii, each, dl.getTypeStoreSize(vt->getElementType()).getFixedValue(), ii->getArgOperand(mask)});
    }

    // Notes a call that is given the address of a buffer or of an own array: what it reaches is not checked here.
    void handed(CallBase& call) {
        if (!noted) return;
        if (auto* ii = dyn_cast<IntrinsicInst>(&call); ii && (ii->isLifetimeStartOrEnd() || ii->getIntrinsicID() == Intrinsic::prefetch)) return;
        for (Value* arg : call.args())
            if (arg->getType()->isPtrOrPtrVectorTy() && owner(arg)) {
                Function* to = call.getCalledFunction();
                errs() << "[access-bounds-handed] " << f.getName() << ": " << (to ? to->getName() : "an indirect call") << "\n";
                return;
            }
    }

    // A fill or copy whose length is known only when it runs: `count` elements of `each` bytes at `at`.
    struct Run { IntrinsicInst* in; Value* at; Value* count; uint64_t each; };

    void addRun(Run r) {
        Value* base = owner(r.at);
        if (base && itemSlots(base)) return;
        if (!base && !forkOf(r.at)) { note(r.in, r.at); return; }
        runs.push_back(r);
    }

    // The pointer a walk back through offsets and casts ends at.
    static Value* rootOf(Value* at) {
        Value* p = at;
        for (unsigned hops = 0; hops < 64; ++hops) {
            auto* op = dyn_cast<Operator>(p);
            Value* same = p->getType()->isVectorTy() ? const_cast<Value*>(getSplatValue(p)) : nullptr;
            if (same) p = same;
            else if (auto* gep = dyn_cast<GEPOperator>(p)) p = gep->getPointerOperand();
            else if (auto* held = dyn_cast<FreezeInst>(p)) p = held->getOperand(0);
            else if (op && (op->getOpcode() == Instruction::AddrSpaceCast || op->getOpcode() == Instruction::BitCast)) p = op->getOperand(0);
            else break;
        }
        return p;
    }

    // The pointers a join of branches or a choice takes its value from; none for anything else.
    static SmallVector<Value*, 4> joined(Value* join) {
        SmallVector<Value*, 4> from;
        if (auto* phi = dyn_cast<PHINode>(join)) from.append(phi->incoming_values().begin(), phi->incoming_values().end());
        else if (auto* sel = dyn_cast<SelectInst>(join)) from = {sel->getTrueValue(), sel->getFalseValue()};
        return from;
    }

    // Whether `at` rests on owners alone, through joins of branches and choices.
    bool restsOnOwners(Value* at, SmallPtrSetImpl<Value*>& seen, unsigned depth) {
        if (depth > 16) return false;
        if (owner(at)) return true;
        Value* join = rootOf(at);
        SmallVector<Value*, 4> from = joined(join);
        if (from.empty() || join->getType()->isVectorTy()) return false;
        if (!seen.insert(join).second) return true;
        return llvm::all_of(from, [&](Value* v) { return restsOnOwners(v, seen, depth + 1); });
    }

    // The join that `at` rests on when it rests on no single owner and every way into the join is an owner's.
    Value* forkOf(Value* at) {
        SmallPtrSet<Value*, 8> seen;
        return !owner(at) && restsOnOwners(at, seen, 0) ? rootOf(at) : nullptr;
    }

    // The per-item slot of addresses that the read `in` reads, if it reads one.
    AllocaInst* addressSlot(Instruction* in) {
        Value* from = nullptr;
        if (auto* ld = dyn_cast<LoadInst>(in)) from = ld->getPointerOperand();
        else if (auto* ii = dyn_cast<IntrinsicInst>(in)) {
            if (ii->getIntrinsicID() == Intrinsic::masked_load || ii->getIntrinsicID() == Intrinsic::masked_gather)
                from = ii->getArgOperand(0);
        }
        if (!from || !in->getType()->isPtrOrPtrVectorTy()) return nullptr;
        auto* slot = dyn_cast_or_null<AllocaInst>(owner(from));
        return slot && slot->getMetadata("cajeta.xpu.item_slots") ? slot : nullptr;
    }

    // The owners of the addresses stored to a per-item slot; none when one of them has no single owner.
    const SmallVector<Value*, 2>& storedOwners(AllocaInst* slot) {
        auto [it, fresh] = slotOwners.try_emplace(slot);
        if (!fresh) return it->second;
        SmallVector<Value*, 2> found;
        for (Instruction& in : instructions(f)) {
            Value *to = nullptr, *what = nullptr;
            if (auto* st = dyn_cast<StoreInst>(&in)) { to = st->getPointerOperand(); what = st->getValueOperand(); }
            else if (auto* ii = dyn_cast<IntrinsicInst>(&in)) {
                if (ii->getIntrinsicID() == Intrinsic::masked_store || ii->getIntrinsicID() == Intrinsic::masked_scatter) {
                    to = ii->getArgOperand(1);
                    what = ii->getArgOperand(0);
                }
            }
            if (!to || !what->getType()->isPtrOrPtrVectorTy() || owner(to) != slot) continue;
            Value* base = owner(what);
            if (!base) return it->second;
            if (!llvm::is_contained(found, base)) found.push_back(base);
        }
        return it->second = found;
    }

    // The read that gives back the address `at` rests on, when the address was kept in a per-item slot and
    // every address stored there has an owner. `at` may be one lane of a vector of such addresses.
    Instruction* keptOf(Value* at) {
        Value* root = rootOf(at);
        if (auto* lane = dyn_cast<ExtractElementInst>(root); lane && lane->getType()->isPointerTy())
            root = rootOf(lane->getVectorOperand());
        auto* read = dyn_cast<Instruction>(root);
        AllocaInst* slot = read ? addressSlot(read) : nullptr;
        return slot && !storedOwners(slot).empty() ? read : nullptr;
    }

    // The lane `at` rests on, when it is one lane of a vector of addresses and that lane has an owner: where a
    // host has no masked store, each lane's store is made through its own address. Checked as a kept address.
    Instruction* ownedLane(Value* at) {
        auto* lane = dyn_cast<ExtractElementInst>(rootOf(at));
        auto* which = lane && lane->getType()->isPointerTy() ? dyn_cast<ConstantInt>(lane->getIndexOperand()) : nullptr;
        SmallVector<Value*, 16> owners;
        if (!which || !laneOwners(lane->getVectorOperand(), owners, 0)) return nullptr;
        if (which->getZExtValue() >= owners.size() || !owners[which->getZExtValue()]) return nullptr;
        laneOwner[lane] = {owners[which->getZExtValue()]};
        return lane;
    }

    // An access at an address read back from a per-item slot, or at a lane ownedLane found: it has to be inside
    // one of the owners the address can have, whatever it holds.
    void checkKept(const Access& a) {
        auto found = laneOwner.find(a.kept);
        const SmallVector<Value*, 2>& owners = found != laneOwner.end() ? found->second : storedOwners(addressSlot(a.kept));
        SmallVector<Value*, 2> rooms;
        for (Value* base : owners) rooms.push_back(limit(base, a.bytes));
        IRBuilder<> b(a.in);
        auto* vt = dyn_cast<VectorType>(a.at->getType());
        Type* i64 = b.getInt64Ty();
        auto wide = [&](Value* v) { return vt ? b.CreateVectorSplat(vt->getElementCount(), v) : v; };
        Value* where = b.CreatePtrToInt(a.at, vt ? (Type*) VectorType::get(i64, vt->getElementCount()) : i64);
        Value *bad = nullptr, *off = nullptr;
        for (unsigned k = 0; k < owners.size(); ++k) {
            Value* from = b.CreateSub(where, wide(addressOf(owners[k], b)));
            Value* past = b.CreateICmpUGE(from, wide(rooms[k]));
            bad = bad ? b.CreateAnd(bad, past) : past;
            if (!off) off = from;
        }
        Value* each = nullptr;
        if (vt) {
            each = a.mask ? b.CreateAnd(bad, a.mask) : bad;
            bad = b.CreateOrReduce(each);
        }
        stopAccesses(bad, each, a, {}, b.getInt32(numberOf(owners[0])), [&](IRBuilder<>& at) -> Value* {
            if (!each) return off;
            return at.CreateUnaryIntrinsic(Intrinsic::vector_reduce_umin,
                                           at.CreateSelect(each, off, Constant::getAllOnesValue(off->getType())));
        });
    }

    // The owner of each lane of a vector of addresses, where every lane has one. `out` is sized here.
    bool laneOwners(Value* at, SmallVectorImpl<Value*>& out, unsigned depth) {
        auto* vt = dyn_cast<FixedVectorType>(at->getType());
        if (!vt || depth > 8) return false;
        const unsigned n = vt->getNumElements();
        out.assign(n, nullptr);
        if (Value* base = owner(at)) { out.assign(n, base); return true; }
        if (auto* gep = dyn_cast<GEPOperator>(at)) return laneOwners(gep->getPointerOperand(), out, depth + 1);
        if (auto* mix = dyn_cast<ShuffleVectorInst>(at)) {
            SmallVector<Value*, 16> left, right;
            const unsigned from = cast<FixedVectorType>(mix->getOperand(0)->getType())->getNumElements();
            const bool hasLeft = laneOwners(mix->getOperand(0), left, depth + 1);
            const bool hasRight = laneOwners(mix->getOperand(1), right, depth + 1);
            for (unsigned k = 0; k < n; ++k) {
                const int m = mix->getMaskValue(k);
                if (m < 0) return false;
                const bool low = (unsigned) m < from;
                if (!(low ? hasLeft : hasRight)) return false;
                out[k] = low ? left[m] : right[m - from];
            }
            return true;
        }
        Value* rest = at;
        while (auto* put = dyn_cast<InsertElementInst>(rest)) {
            auto* lane = dyn_cast<ConstantInt>(put->getOperand(2));
            if (!lane || lane->getZExtValue() >= n) return false;
            Value*& slot = out[lane->getZExtValue()];
            if (!slot && !(slot = owner(put->getOperand(1)))) return false;
            rest = put->getOperand(0);
        }
        if (rest == at) return false;
        if (llvm::all_of(out, [](Value* v) { return v != nullptr; })) return true;
        SmallVector<Value*, 16> under;
        if (!laneOwners(rest, under, depth + 1)) return false;
        for (unsigned k = 0; k < n; ++k) if (!out[k]) out[k] = under[k];
        return true;
    }

    // A gather or scatter at addresses put together lane by lane: each lane against its own owner.
    void checkLanes(const Access& a) {
        SmallVector<Value*, 16> owners;
        laneOwners(a.at, owners, 0);
        if (noted) errs() << "[access-bounds] " << f.getName() << ": checked by lane" << *a.in << "\n";
        SmallVector<Value*, 16> rooms;
        for (Value* base : owners) rooms.push_back(limit(base, a.bytes));
        IRBuilder<> b(a.in);
        Type* i64 = b.getInt64Ty();
        auto* vt = cast<FixedVectorType>(a.at->getType());
        Type* wide = FixedVectorType::get(i64, vt->getNumElements());
        Value *bases = PoisonValue::get(wide), *room = PoisonValue::get(wide);
        SmallVector<Constant*, 16> numbers;
        for (unsigned k = 0; k < owners.size(); ++k) {
            bases = b.CreateInsertElement(bases, addressOf(owners[k], b), k);
            room = b.CreateInsertElement(room, rooms[k], k);
            numbers.push_back(b.getInt32(numberOf(owners[k])));
        }
        Value* off = b.CreateSub(b.CreatePtrToInt(a.at, wide), bases);
        Value* each = b.CreateICmpUGE(off, room);
        if (a.mask) each = b.CreateAnd(each, a.mask);
        // The first lane past its owner's end is the one reported.
        Value* bits = b.CreateBitCast(each, b.getIntNTy(vt->getNumElements()));
        Value* first = b.CreateZExtOrTrunc(b.CreateBinaryIntrinsic(Intrinsic::cttz, bits, b.getTrue()), i64);
        Value* bad = b.CreateOrReduce(each);
        Value* number = b.CreateExtractElement(ConstantVector::get(numbers), first);
        stopAccesses(bad, each, a, {}, number, [&](IRBuilder<>& at) -> Value* { return at.CreateExtractElement(off, first); });
    }

    // The read that gives the address `at` rests on, when it is one buffer's out of an array of buffers: the
    // array holds its count, sixteen addresses and then each buffer's bytes.
    Instruction* handleOf(Value* at) {
        auto* made = dyn_cast<IntToPtrInst>(rootOf(at));
        Value* word = made ? made->getOperand(0) : nullptr;
        // One buffer's address spread over the lanes is that address.
        if (word && word->getType()->isVectorTy())
            if (Value* same = const_cast<Value*>(getSplatValue(word))) word = same;
        auto* read = dyn_cast_or_null<Instruction>(word);
        if (!read) return nullptr;
        Value* from = nullptr;
        if (auto* ld = dyn_cast<LoadInst>(read)) from = ld->getPointerOperand();
        else if (auto* ii = dyn_cast<IntrinsicInst>(read); ii && ii->getIntrinsicID() == Intrinsic::masked_gather)
            from = ii->getArgOperand(0);
        auto* arg = from ? dyn_cast_or_null<Argument>(owner(from)) : nullptr;
        if (!arg || arg->getArgNo() >= 64 || !((arrayArgs >> arg->getArgNo()) & 1)) return nullptr;
        return read->getType()->getScalarType()->isIntegerTy(64) ? read : nullptr;
    }

    // An access into one buffer of an array of buffers, against that buffer's bytes, which the array holds
    // sixteen words after its address.
    void checkHandle(const Access& a) {
        IRBuilder<> b(a.in);
        Type* i64 = b.getInt64Ty();
        Value* bytes = nullptr;
        Value* number = nullptr;
        if (auto* ld = dyn_cast<LoadInst>(a.handle)) {
            Value* at = b.CreateConstGEP1_64(b.getInt8Ty(), ld->getPointerOperand(), 8 * kArrayBuffers);
            bytes = b.CreateLoad(ld->getType(), at, "buffer.bytes");
            number = b.getInt32(numberOf(owner(ld->getPointerOperand())));
        } else {
            auto* ii = cast<IntrinsicInst>(a.handle);
            Value* at = b.CreateGEP(b.getInt8Ty(), ii->getArgOperand(0), b.getInt64(8 * kArrayBuffers));
            bytes = b.CreateMaskedGather(ii->getType(), at, Align(8), ii->getArgOperand(1), PoisonValue::get(ii->getType()));
            number = b.getInt32(numberOf(owner(ii->getArgOperand(0))));
        }
        auto* vt = dyn_cast<VectorType>(a.at->getType());
        Type* wide = vt ? (Type*) VectorType::get(i64, vt->getElementCount()) : i64;
        auto lanes = [&](Value* v) {
            return vt && !v->getType()->isVectorTy() ? b.CreateVectorSplat(vt->getElementCount(), v) : v;
        };
        Value* off = b.CreateSub(b.CreatePtrToInt(a.at, wide), lanes(a.handle));
        Value* room = b.CreateBinaryIntrinsic(Intrinsic::usub_sat, lanes(bytes),
                                              lanes(b.getInt64(a.bytes ? a.bytes - 1 : 0)));
        Value* each = b.CreateICmpUGE(off, room);
        Value* bad = each;
        if (vt) {
            if (a.mask) each = b.CreateAnd(each, a.mask);
            bad = b.CreateOrReduce(each);
        }
        stopWhen(bad, a.in, number, [&](IRBuilder<>& at) -> Value* {
            if (!vt) return off;
            return at.CreateUnaryIntrinsic(Intrinsic::vector_reduce_umin,
                                           at.CreateSelect(each, off, Constant::getAllOnesValue(off->getType())));
        });
    }

    // The owner a pointer rests on when it runs: its address, one more than its bytes, and its number.
    struct Held { Value* base; Value* past; Value* number; };

    Held heldOf(Value* at) {
        Type* i64 = Type::getInt64Ty(f.getContext());
        Type* i32 = Type::getInt32Ty(f.getContext());
        if (Value* base = owner(at)) {
            auto [it, fresh] = helds.try_emplace(base);
            if (fresh) {
                Value* past = limit(base, 0);
                auto* slot = dyn_cast<AllocaInst>(base);
                IRBuilder<> b(slot ? slot->getNextNode() : after->getNextNode());
                it->second = {addressOf(base, b), past, b.getInt32(numberOf(base))};
            }
            return it->second;
        }
        Value* join = rootOf(at);
        if (auto it = helds.find(join); it != helds.end()) return it->second;
        if (auto* phi = dyn_cast<PHINode>(join)) {
            IRBuilder<> b(phi);
            const unsigned n = phi->getNumIncomingValues();
            PHINode *base = b.CreatePHI(i64, n), *past = b.CreatePHI(i64, n), *number = b.CreatePHI(i32, n);
            helds[join] = {base, past, number};
            for (unsigned k = 0; k < n; ++k) {
                Held h = heldOf(phi->getIncomingValue(k));
                base->addIncoming(h.base, phi->getIncomingBlock(k));
                past->addIncoming(h.past, phi->getIncomingBlock(k));
                number->addIncoming(h.number, phi->getIncomingBlock(k));
            }
            return helds[join];
        }
        auto* sel = cast<SelectInst>(join);
        Held yes = heldOf(sel->getTrueValue()), no = heldOf(sel->getFalseValue());
        IRBuilder<> b(sel->getNextNode());
        Value* which = sel->getCondition();
        return helds[join] = {b.CreateSelect(which, yes.base, no.base), b.CreateSelect(which, yes.past, no.past),
                              b.CreateSelect(which, yes.number, no.number)};
    }

    // The whole run is inside its owner, or none of it is made.
    void checkRun(const Run& r) {
        IRBuilder<> b(r.in);
        Type* i64 = b.getInt64Ty();
        Value *off, *past, *number;
        if (Value* base = owner(r.at)) {
            off = offsetOf(r.at, base, b);
            past = limit(base, 0);
            number = b.getInt32(numberOf(base));
        } else {
            Held h = heldOf(r.at);
            b.SetInsertPoint(r.in);
            off = b.CreateSub(b.CreatePtrToInt(r.at, i64), h.base);
            past = h.past;
            number = h.number;
        }
        // `past` is one more than the owner's bytes.
        Value* bytes = b.CreateZExtOrTrunc(r.count, i64);
        Value* bad = b.CreateICmpUGE(off, past);
        if (r.each != 1) {
            Value* wide = b.CreateBinaryIntrinsic(Intrinsic::umul_with_overflow, bytes, b.getInt64(r.each));
            bytes = b.CreateExtractValue(wide, 0);
            bad = b.CreateOr(bad, b.CreateExtractValue(wide, 1));
        }
        bad = b.CreateOr(bad, b.CreateICmpUGT(bytes, b.CreateSub(b.CreateSub(past, b.getInt64(1)), off)), "past");
        if (record) {
            // On a device a run past an end is one of no bytes.
            if (auto* c = dyn_cast<ConstantInt>(bad); c && c->isZero()) return;
            IRBuilder<> at(r.in);
            keepFault(at, bad);
            r.in->setArgOperand(2, at.CreateSelect(bad, Constant::getNullValue(r.count->getType()), r.count));
            return;
        }
        stopWhen(bad, r.in, number, [&](IRBuilder<>&) { return off; });
    }

    void add(Access a, SmallVectorImpl<Access>& all) {
        // CAJETA_XPU_FAULT=bounds-untied: the tests' way to an access tied to no buffer.
        if (xpuFault("bounds-untied")) { note(a.in, a.at); return; }
        if (Value* base = owner(a.at)) {
            // CAJETA_XPU_FAULT=bounds-by-lane: the tests' way to send every gather through the per-lane check.
            a.lanes = a.at->getType()->isVectorTy() && xpuFault("bounds-by-lane");
            if (!itemSlots(base)) all.push_back(a);
            return;
        }
        if (Value* fork = forkOf(a.at)) {
            a.fork = fork;
            all.push_back(a);
            return;
        }
        if (Instruction* kept = keptOf(a.at)) {
            a.kept = kept;
            all.push_back(a);
            return;
        }
        if (Instruction* lane = ownedLane(a.at)) {
            a.kept = lane;
            all.push_back(a);
            return;
        }
        SmallVector<Value*, 16> owners;
        if (laneOwners(a.at, owners, 0)) {
            a.lanes = true;
            all.push_back(a);
            return;
        }
        if (Instruction* handle = handleOf(a.at)) {
            a.handle = handle;
            all.push_back(a);
            return;
        }
        note(a.in, a.at);
    }
    // Memory that needs no check: the fission's own slots, one of a scalar a work item, which it reaches by the
    // item's number alone, and an array every access to which was shown inside it before the loops were vectorized.
    static bool itemSlots(const Value* base) {
        // A buffer every access to which was shown under its stated extent.
        if (auto* arg = dyn_cast<Argument>(base))
            return arg->getParent()->hasFnAttribute("cajeta.xpu.extent.shown." + std::to_string(arg->getArgNo()));
        auto* slot = dyn_cast<AllocaInst>(base);
        if (!slot) return false;
        if (slot->getMetadata("cajeta.xpu.shown")) return true;
        return slot->getMetadata("cajeta.xpu.item_slots") && !slot->getAllocatedType()->isArrayTy();
    }

    // Counts an access that rests on nothing whose size is known here, and keeps it for refuseUntied.
    void note(Instruction* in, Value* at) {
        const Value* under = getUnderlyingObject(at, 20);
        // The runtime's own device globals, the launch's constants and the fault records, and the device's
        // own packet for the dispatch: none of them is the program's memory.
        if (auto* gv = dyn_cast<GlobalVariable>(under); gv && record && gv->getName().starts_with("__cajeta_xpu_")) return;
        if (auto* ii = dyn_cast<IntrinsicInst>(under); ii && record
                && (ii->getIntrinsicID() == Intrinsic::amdgcn_dispatch_ptr || ii->getIntrinsicID() == Intrinsic::amdgcn_implicitarg_ptr
                    || ii->getIntrinsicID() == Intrinsic::amdgcn_kernarg_segment_ptr || ii->getIntrinsicID() == Intrinsic::amdgcn_queue_ptr))
            return;
        if (!ownMemory && (isa<AllocaInst>(under) || isa<GlobalVariable>(under)
                || at->getType()->getScalarType()->getPointerAddressSpace() == 3)) return;
        ++unnamed;
        untied.push_back(in);
        if (noted) errs() << "[access-bounds] " << f.getName() << ": no argument under" << *at << "\n    which rests on" << *under << "\n";
    }

    // What `at` points into: an argument, whose bytes the launch gives, or memory of the kernel's own, a slot
    // or a global (its shared and local arrays), whose bytes are its allocation. Null when neither.
    Value* owner(Value* at, unsigned depth = 0) {
        Value* p = at;
        for (unsigned hops = 0; hops < 64; ++hops) {
            if (Value* mine = owned(p)) return mine;
            if (isa<Argument>(p) || isa<AllocaInst>(p) || isa<GlobalVariable>(p)) return nullptr;
            if (auto* gep = dyn_cast<GEPOperator>(p)) { p = gep->getPointerOperand(); continue; }
            if (auto* held = dyn_cast<FreezeInst>(p)) { p = held->getOperand(0); continue; }
            // A software acceleration structure reaches the kernel as the address of its block, in a word.
            if (auto* made = dyn_cast<IntToPtrInst>(p)) {
                auto* arg = dyn_cast<Argument>(made->getOperand(0));
                return arg && arg->getArgNo() < 64 && ((wordArgs >> arg->getArgNo()) & 1) ? arg : nullptr;
            }
            if (auto* op = dyn_cast<Operator>(p); op && (op->getOpcode() == Instruction::AddrSpaceCast
                                                         || op->getOpcode() == Instruction::BitCast)) {
                p = op->getOperand(0);
                continue;
            }
            if (Value* same = p->getType()->isVectorTy() ? const_cast<Value*>(getSplatValue(p)) : nullptr) { p = same; continue; }
            if (isa<PHINode>(p) || isa<SelectInst>(p)) {
                if (Value* mine = owned(const_cast<Value*>(getUnderlyingObject(p, 20)))) return mine;
                return depth < 4 ? joinedOwner(p, depth) : nullptr;
            }
            return nullptr;
        }
        return nullptr;
    }
    // The one owner every way into a join of branches or a choice rests on; null when they differ or one has none.
    Value* joinedOwner(Value* join, unsigned depth) {
        Value* one = nullptr;
        for (Value* from : joined(join)) {
            if (from == join) continue;
            Value* mine = owner(from, depth + 1);
            if (!mine || (one && mine != one)) return nullptr;
            one = mine;
        }
        return one;
    }
    Value* owned(Value* p) {
        if (auto* arg = dyn_cast<Argument>(p)) {
            if (record) return arg->getArgNo() < deviceLengths.size() && deviceLengths[arg->getArgNo()] ? p : nullptr;
            return arg->getArgNo() < realArgs ? p : nullptr;
        }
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
    // An owner's address as a word: an argument that is the word already is taken as it is.
    static Value* addressOf(Value* base, IRBuilder<>& b) {
        return base->getType()->isIntegerTy() ? base : b.CreatePtrToInt(base, b.getInt64Ty());
    }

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
            if (step->getType()->getScalarSizeInBits() != 64)
                step = b.CreateSExt(step, step->getType()->getWithNewBitWidth(64));
            if (step->getType() != i64) step = b.CreateVectorSplat(cast<VectorType>(i64)->getElementCount(), step);
            sum = b.CreateAdd(step, sum);
            p = gep->getPointerOperand();
            if (Value* same = p->getType()->isVectorTy() ? const_cast<Value*>(getSplatValue(p)) : nullptr) p = same;
        }
        if (p == base) return sum;
        Value* from = addressOf(base, b);
        Value* there = b.CreatePtrToInt(at, i64);
        if (i64->isVectorTy()) from = b.CreateVectorSplat(cast<VectorType>(i64)->getElementCount(), from);
        return b.CreateSub(there, from);
    }

    // The first offset at which `bytes` no longer fit in `base`; 0 when they never do.
    Value* limit(Value* base, uint64_t bytes) {
        auto [it, fresh] = limits.try_emplace({base, bytes}, nullptr);
        if (!fresh) return it->second;
        Value* length = nullptr;
        IRBuilder<> b(after->getNextNode());
        if (auto* arg = dyn_cast<Argument>(base); arg && stated.count(arg)) {
            // The launch held the buffer to what the kernel states of it, so that is the limit here.
            length = stated[arg];
        } else if (arg && record) {
            length = deviceLengths[arg->getArgNo()];
        } else if (arg && arg->getArgNo() < 64 && ((arrayArgs >> arg->getArgNo()) & 1)) {
            // An array of buffers: its count, then that many addresses, are what a kernel may read of it.
            Value* count = b.CreateLoad(b.getInt64Ty(), arg, "buffers");
            cast<Instruction>(count)->setMetadata(LLVMContext::MD_invariant_load, MDNode::get(b.getContext(), {}));
            count = b.CreateBinaryIntrinsic(Intrinsic::umin, count, b.getInt64(kArrayBuffers));
            length = b.CreateMul(b.CreateAdd(count, b.getInt64(1)), b.getInt64(8), "buffers.bytes");
        } else if (arg) {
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
        if (a.kept) return checkKept(a);
        if (a.lanes) return checkLanes(a);
        if (a.handle) return checkHandle(a);
        Value* base = owner(a.at);
        const bool one = a.at->getType()->isVectorTy();
        Value* most = limit(base, one ? a.bytes : (g.high - g.low).getZExtValue());
        IRBuilder<> b(a.in);
        Value *off = nullptr, *read = a.mask;
        if (one) off = offsetOf(a.at, base, b);
        else {
            off = b.CreateAdd(offsetOf(g.ptr, base, b), b.getInt(g.low));
            if (Value* part = g.root.value) {
                // A lane group widens the whole vector; only the lanes that are read count.
                Type* wide = b.getInt64Ty();
                if (auto* vt = dyn_cast<FixedVectorType>(part->getType())) {
                    wide = FixedVectorType::get(wide, vt->getNumElements());
                    SmallVector<Constant*, 16> lanes;
                    for (unsigned k = 0; k < vt->getNumElements(); ++k) lanes.push_back(b.getInt1((g.lanes >> k) & 1));
                    read = ConstantVector::get(lanes);
                    off = b.CreateVectorSplat(vt->getElementCount(), off);
                }
                if (g.root.form == Form::Signed) part = b.CreateSExt(part, wide);
                if (g.root.form == Form::Unsigned) part = b.CreateZExt(part, wide);
                Value* by = ConstantInt::get(wide, g.scale);
                off = b.CreateAdd(off, b.CreateMul(part, by));
            }
        }
        Value *bad, *each = nullptr;
        if (auto* vt = dyn_cast<VectorType>(off->getType())) {
            each = b.CreateICmpUGE(off, b.CreateVectorSplat(vt->getElementCount(), most));
            if (read) each = b.CreateAnd(each, read);
            bad = b.CreateOrReduce(each);
        } else {
            bad = b.CreateICmpUGE(off, most, "past");
        }
        if (record && !each && moveGroup(g, bad, base, most, b)) return;
        // Of several lanes, the lowest place past the end is the one reported.
        stopAccesses(bad, each, a, g.rest, b.getInt32(numberOf(base)), [&](IRBuilder<>& at) -> Value* {
            if (!each) return off;
            return at.CreateUnaryIntrinsic(Intrinsic::vector_reduce_umin,
                                           at.CreateSelect(each, off, Constant::getAllOnesValue(off->getType())));
        });
    }

    // An access through a join of owners, against the one it rests on when it runs. A gather is held a lane at
    // a time; a masked access is that many consecutive elements of `bytes` each, of which the masked ones are made.
    void checkFork(const Access& a) {
        if (noted) errs() << "[access-bounds] " << f.getName() << ": checked through a join" << *a.in << "\n";
        Held h = heldOf(a.at);
        IRBuilder<> b(a.in);
        Type* i64 = b.getInt64Ty();
        if (auto* lanes = dyn_cast<FixedVectorType>(a.at->getType())) {
            const ElementCount n = lanes->getElementCount();
            Value* each = b.CreateSub(b.CreatePtrToInt(a.at, VectorType::get(i64, n)), b.CreateVectorSplat(n, h.base));
            Value* room = b.CreateBinaryIntrinsic(Intrinsic::usub_sat, h.past, b.getInt64(a.bytes));
            Value* over = b.CreateICmpUGE(each, b.CreateVectorSplat(n, room));
            if (a.mask) over = b.CreateAnd(over, a.mask);
            stopAccesses(b.CreateOrReduce(over), over, a, {}, h.number, [&](IRBuilder<>& at) -> Value* {
                return at.CreateUnaryIntrinsic(Intrinsic::vector_reduce_umin,
                                               at.CreateSelect(over, each, Constant::getAllOnesValue(each->getType())));
            });
            return;
        }
        Value* off = b.CreateSub(b.CreatePtrToInt(a.at, i64), h.base);
        if (!a.mask) {
            Value* bad = b.CreateOr(b.CreateICmpUGE(off, h.past),
                                    b.CreateICmpUGT(b.getInt64(a.bytes), b.CreateSub(b.CreateSub(h.past, b.getInt64(1)), off)), "past");
            stopAccesses(bad, nullptr, a, {}, h.number, [&](IRBuilder<>&) { return off; });
            return;
        }
        auto* vt = cast<FixedVectorType>(a.mask->getType());
        SmallVector<Constant*, 16> steps;
        for (unsigned k = 0; k < vt->getNumElements(); ++k) steps.push_back(b.getInt64(k * a.bytes));
        Value* each = b.CreateAdd(b.CreateVectorSplat(vt->getElementCount(), off), ConstantVector::get(steps));
        Value* room = b.CreateBinaryIntrinsic(Intrinsic::usub_sat, h.past, b.getInt64(a.bytes));
        Value* over = b.CreateAnd(b.CreateICmpUGE(each, b.CreateVectorSplat(vt->getElementCount(), room)), a.mask);
        stopAccesses(b.CreateOrReduce(over), over, a, {}, h.number, [&](IRBuilder<>& at) -> Value* {
            return at.CreateUnaryIntrinsic(Intrinsic::vector_reduce_umin,
                                           at.CreateSelect(over, each, Constant::getAllOnesValue(each->getType())));
        });
    }


    // Spare bytes in address space `space` that hold `bytes`, where an access that would pass an end is sent:
    // after the fault record for a buffer's, and for the kernel's own memory a small array of its own, so
    // that a write lands in nothing the program reads. Null when `bytes` is more than they hold.
    Value* sinkFor(unsigned space, uint64_t bytes) {
        if (space == record->getType()->getPointerAddressSpace()) return bytes <= kSinkBytes ? sink : nullptr;
        if (bytes > kOwnSinkBytes) return nullptr;
        Value*& mine = ownSinks[space];
        if (mine) return mine;
        Type* spare = ArrayType::get(Type::getInt8Ty(f.getContext()), kOwnSinkBytes);
        if (space == dl.getAllocaAddrSpace()) {
            auto* slot = new AllocaInst(spare, space, "bounds.sink.own", f.getEntryBlock().getFirstInsertionPt());
            slot->setAlignment(Align(16));
            return mine = slot;
        }
        auto* gv = new GlobalVariable(*f.getParent(), spare, false, GlobalValue::InternalLinkage, UndefValue::get(spare),
                                      f.getName() + "_bounds_sink", nullptr, GlobalValue::NotThreadLocal, space);
        gv->setAlignment(Align(16));
        return mine = gv;
    }

    Value* safePlace(const Access& a) { return sinkFor(a.at->getType()->getPointerAddressSpace(), a.bytes); }

    static int maskOperand(const Instruction* in) {
        auto* ii = dyn_cast<IntrinsicInst>(in);
        if (!ii) return -1;
        switch (ii->getIntrinsicID()) {
            case Intrinsic::masked_load: case Intrinsic::masked_gather: return 1;
            case Intrinsic::masked_store: case Intrinsic::masked_scatter: return 2;
            default: return -1;
        }
    }

    // Keeps that a lane would have passed an end. One bit is a mask register on a device, where a word a lane
    // would take one of the registers its tiles are tuned to.
    void keepFault(IRBuilder<>& b, Value* bad) {
        b.CreateStore(b.CreateOr(b.CreateLoad(b.getInt1Ty(), faultWord), bad), faultWord);
    }

    // A check's accesses when it fails: on the cpu the block reports and returns. On a device the lane goes on
    // with each access sent where it can do no harm, or left out of its mask; `each` has the lanes that failed.
    void stopAccesses(Value* bad, Value* each, const Access& first, ArrayRef<Access> rest, Value* arg,
                      function_ref<Value*(IRBuilder<>&)> shown) {
        if (!record) return stopWhen(bad, first.in, arg, shown);
        if (auto* c = dyn_cast<ConstantInt>(bad); c && c->isZero()) return;
        SmallVector<const Access*, 4> all{&first};
        for (const Access& a : rest) all.push_back(&a);
        auto held = [&](const Access* a) {
            if (maskOperand(a->in) >= 0) return true;
            return !isa<MemIntrinsic>(a->in) && safePlace(*a) != nullptr;
        };
        if (!llvm::all_of(all, held)) { ++stopped; return stopWhen(bad, first.in, arg, shown); }
        ++(maskOperand(first.in) >= 0 ? movedByMask : movedByAddress);
        IRBuilder<> b(first.in);
        keepFault(b, bad);
        for (const Access* a : all) {
            b.SetInsertPoint(a->in);
            if (int at = maskOperand(a->in); at >= 0) {
                Value* mask = a->in->getOperand(at);
                const bool byLane = each && each->getType() == mask->getType();
                a->in->setOperand(at, byLane ? b.CreateAnd(mask, b.CreateNot(each))
                                             : b.CreateSelect(bad, Constant::getNullValue(mask->getType()), mask));
                continue;
            }
            Value* safe = safePlace(*a);
            for (Use& u : a->in->operands())
                if (u.get() == a->at) u.set(b.CreateSelect(bad, safe, a->at));
        }
    }

    // On a device, a group of plain reads and writes a constant apart is sent away together, at the check, so
    // that the check's result is not kept to the last of them. Where the group's index is one 32-bit value it
    // is that value which is chosen, the lane's own or one that lands the group at the start of its owner, and
    // the base is the owner or, for a buffer too short for the group, the sink. Otherwise the address the
    // group shares is chosen, theirs or a safe one. False where the group is of neither kind.
    bool moveGroup(const Group& g, Value* bad, Value* base, Value* most, IRBuilder<>& b) {
        if (auto* c = dyn_cast<ConstantInt>(bad); c && c->isZero()) return true;
        if (g.root.lane >= 0 || (g.root.value && g.root.value->getType()->isVectorTy())) return false;
        const APInt span = g.high - g.low;
        const unsigned space = g.ptr->getType()->getPointerAddressSpace();
        const bool buffer = space == record->getType()->getPointerAddressSpace();
        SmallVector<const Access*, 8> all{&g.first};
        for (const Access& a : g.rest) all.push_back(&a);
        auto plain = [](const Access* a) {
            return (isa<LoadInst>(a->in) || isa<StoreInst>(a->in)) && !a->at->getType()->isVectorTy();
        };
        if (!llvm::all_of(all, plain) || span.ugt(kSinkBytes)) return false;
        // Only reads may be sent to the start of what they read: a write there would change the program's data.
        const bool reads = llvm::all_of(all, [](const Access* a) { return isa<LoadInst>(a->in); });
        auto ownedBytes = ownBytes(base);
        const bool fitsOwn = buffer || (ownedBytes && span.ule(*ownedBytes));
        Type* index = dl.getIndexType(g.ptr->getType());
        const unsigned w = index->getIntegerBitWidth();
        auto widened = [&](Value* part) {
            if (part->getType() == index) return part;
            return g.root.form == Form::Unsigned ? b.CreateZExt(part, index) : b.CreateSExtOrTrunc(part, index);
        };
        auto retarget = [&](const Access* a, Value* at) {
            for (Use& u : a->in->operands())
                if (u.get() == a->at) u.set(at);
        };
        // The index that lands the group's lowest constant on its owner's first byte.
        Value* part = g.root.value;
        // A whole 64-bit index is chosen the same way: against a number, where an address needs the sink's.
        const bool wide = part && part->getType()->isIntegerTy(64) && g.root.form == Form::Wide
            && !xpuFault("bounds-wide-by-address");
        bool narrow = reads && fitsOwn && part && ((part->getType()->isIntegerTy(32) && g.root.form != Form::Wide) || wide)
            && !g.scale.isZero() && g.ptr->stripPointerCasts() == base && (-g.low).srem(g.scale).isZero();
        if (narrow) {
            const APInt home = (-g.low).sdiv(g.scale);
            narrow = wide ? home.isSignedIntN(64)
                          : g.root.form == Form::Signed ? home.isSignedIntN(32) : !home.isNegative() && home.isIntN(32);
        }
        // Reads from an address made in several steps, a buffer's or the kernel's own memory's: the bytes from the
        // owner's start are chosen, theirs or the ones that land the group at the start, so no second address is held.
        if (!narrow && reads && (buffer ? isa<Argument>(base) : fitsOwn) && !xpuFault("bounds-wide-by-address")) {
            ++movedByIndex;
            keepFault(b, bad);
            Value* shared = g.ptr;
            if (part) shared = b.CreateGEP(b.getInt8Ty(), g.ptr, b.CreateMul(widened(part), ConstantInt::get(index, g.scale.sextOrTrunc(w))));
            Value* bytes = b.CreateSub(b.CreatePtrToInt(shared, index), b.CreatePtrToInt(base, index));
            Value* chosen = b.CreateSelect(bad, ConstantInt::get(index, (-g.low).sextOrTrunc(w)), bytes, "bounds.bytes");
            Value* from = buffer ? b.CreateSelect(b.CreateICmpNE(most, b.getInt64(0)), base, sink, "bounds.base") : base;
            for (const Access* a : all)
                retarget(a, b.CreateGEP(b.getInt8Ty(), from, b.CreateAdd(chosen, ConstantInt::get(index, a->fixed, /*IsSigned=*/true))));
            return true;
        }
        Value* safe = narrow ? nullptr : sinkFor(space, span.getZExtValue());
        if (!narrow && !safe) return false;
        ++(narrow ? movedByIndex : movedByAddress);
        keepFault(b, bad);
        if (narrow) {
            Value* home = ConstantInt::get(part->getType(), (uint64_t) (-g.low).sdiv(g.scale).getSExtValue(), /*IsSigned=*/true);
            Value* chosen = b.CreateSelect(bad, home, part, "bounds.index");
            // A buffer with no room for the group at all: every lane is sent away, and to the sink.
            Value* from = g.ptr;
            if (buffer) from = b.CreateSelect(b.CreateICmpNE(most, b.getInt64(0)), g.ptr, sink, "bounds.base");
            Value* scaled = b.CreateMul(widened(chosen), ConstantInt::get(index, g.scale.sextOrTrunc(w)));
            for (const Access* a : all)
                retarget(a, b.CreateGEP(b.getInt8Ty(), from, b.CreateAdd(scaled, ConstantInt::get(index, a->fixed, /*IsSigned=*/true))));
            return true;
        }
        Value* shared = g.ptr;
        if (part) shared = b.CreateGEP(b.getInt8Ty(), g.ptr, b.CreateMul(widened(part), ConstantInt::get(index, g.scale.sextOrTrunc(w))));
        // The safe address is such that the group's lowest constant lands on its first byte.
        Value* away = b.CreateGEP(b.getInt8Ty(), safe, ConstantInt::get(index, (-g.low).sextOrTrunc(w)));
        Value* chosen = b.CreateSelect(bad, away, shared, "bounds.at");
        for (const Access* a : all)
            retarget(a, b.CreateGEP(b.getInt8Ty(), chosen, ConstantInt::get(index, a->fixed, /*IsSigned=*/true)));
        return true;
    }

    // At each return of a device kernel: a lane that kept an access past an end takes the record if it is free.
    void reportAtReturns() {
        SmallVector<ReturnInst*, 4> rets;
        for (BasicBlock& bb : f)
            if (auto* ret = dyn_cast<ReturnInst>(bb.getTerminator())) rets.push_back(ret);
        for (ReturnInst* ret : rets) {
            IRBuilder<> b(ret);
            Value* kept = b.CreateLoad(b.getInt1Ty(), faultWord);
            Instruction* tell = SplitBlockAndInsertIfThen(kept, ret, /*Unreachable=*/false,
                                                          MDBuilder(f.getContext()).createUnlikelyBranchWeights());
            b.SetInsertPoint(tell);
            b.CreateAtomicCmpXchg(record, b.getInt64(0), tag, MaybeAlign(8), AtomicOrdering::Monotonic,
                                  AtomicOrdering::Monotonic);
        }
    }

    // An access tied to no buffer cannot be checked, so it is never made: the block reports it and returns.
    void refuseUntied() {
        for (Instruction* in : untied)
            stopWhen(ConstantInt::getTrue(f.getContext()), in, ConstantInt::getSigned(Type::getInt32Ty(f.getContext()), kUntied),
                     [](IRBuilder<>& b) -> Value* { return b.getInt64(0); });
        untied.clear();
    }

    // Before `in`: when `bad`, the access is reported as argument `arg`'s at `shown`'s place and the block returns.
    void stopWhen(Value* bad, Instruction* in, Value* arg, function_ref<Value*(IRBuilder<>&)> shown) {
        if (auto* c = dyn_cast<ConstantInt>(bad); c && c->isZero()) return;
        Instruction* stop = SplitBlockAndInsertIfThen(bad, in, /*Unreachable=*/true,
                                                      MDBuilder(in->getContext()).createUnlikelyBranchWeights());
        IRBuilder<> b(stop);
        if (record) {
            // The first fault of the process takes the record; this work item ends here either way.
            auto* take = b.CreateAtomicCmpXchg(record, b.getInt64(0), tag, MaybeAlign(8), AtomicOrdering::Monotonic,
                                               AtomicOrdering::Monotonic);
            take->setMetadata("cajeta.bounds.stop", MDNode::get(f.getContext(), {}));
            b.CreateRetVoid();
        } else if (trap) {
            b.CreateIntrinsic(Intrinsic::trap, {});
            b.CreateUnreachable();
        } else {
            // An argument with a stated extent is reported against it.
            auto* number = dyn_cast<ConstantInt>(arg);
            Argument* named = number && !number->isNegative() && number->getZExtValue() < f.arg_size()
                ? f.getArg((unsigned) number->getZExtValue()) : nullptr;
            if (named && stated.count(named)) {
                FunctionCallee fault = f.getParent()->getOrInsertFunction(
                    "__cajeta_xpu_cpu_extent_fault", b.getVoidTy(), b.getInt32Ty(), b.getInt64Ty(), b.getInt64Ty());
                b.CreateCall(fault, {arg, shown(b), stated[named]});
            } else {
                FunctionCallee fault = f.getParent()->getOrInsertFunction(
                    "__cajeta_xpu_cpu_bounds_fault", b.getVoidTy(), b.getInt32Ty(), b.getInt64Ty());
                b.CreateCall(fault, {arg, shown(b)});
            }
            b.CreateRetVoid();
        }
        stop->eraseFromParent();
    }

    Function& f;
    unsigned allArgs, blockSizes, mostItems;
    unsigned realArgs;
    bool trap, ownMemory, noted;
    const DataLayout& dl;
    Value* lengths = nullptr;
    unsigned unnamed = 0;
    // The owner of each lane ownedLane found.
    std::map<const Instruction*, SmallVector<Value*, 2>> laneOwner;
    // The accesses note counted, and the number a fault reports them under.
    std::vector<Instruction*> untied;
    static constexpr int kUntied = -4;
    // The bytes each argument with a stated extent holds (`cajeta.xpu.extent.*` on the function).
    std::map<Argument*, Value*> stated;
    // The instruction of the entry block that what the checks work out once is put after.
    Instruction* after = nullptr;
    // The arguments that are arrays of buffers, and those that are a block's address in a word.
    uint64_t arrayArgs = 0, wordArgs = 0;
    static constexpr uint64_t kArrayBuffers = 16;
    // On a device: each buffer argument's bytes by its number, the fault record and the kernel's tag.
    SmallVector<Value*, 16> deviceLengths;
    Value *record = nullptr, *tag = nullptr;
    // On a device a lane that would pass an end goes on: its access is sent to `sink`, spare bytes after the
    // record, and that it happened is kept in `faultWord`, one bit a lane, and told to the record at the end.
    Value* sink = nullptr;
    AllocaInst* faultWord = nullptr;
    static constexpr uint64_t kSinkBytes = 2048;
    static constexpr uint64_t kOwnSinkBytes = 256;
    unsigned movedByIndex = 0, movedByAddress = 0, movedByMask = 0, stopped = 0;
    std::map<unsigned, Value*> ownSinks;
    SmallVector<Run, 4> runs;
    std::map<Value*, Held> helds;
    std::map<AllocaInst*, SmallVector<Value*, 2>> slotOwners;
    std::map<std::pair<Value*, uint64_t>, Value*> limits;
};

} // namespace

unsigned showOwnArrays(Function& wrapper, unsigned realArgs, unsigned blockSizes, unsigned mostItems, bool trap) {
    static const bool note = std::getenv("CAJETA_XPU_CPU_BOUNDS_NOTE") != nullptr;
    return AccessBounds(wrapper, realArgs, blockSizes, mostItems, trap, /*ownMemory=*/true, note).showArrays();
}

bool holdsChecks(const Function& block) {
    for (const Instruction& in : instructions(block))
        if (auto* call = dyn_cast<CallInst>(&in); call && call->getCalledFunction()) {
            StringRef name = call->getCalledFunction()->getName();
            if (name == "__cajeta_xpu_cpu_bounds_fault" || name == "__cajeta_xpu_cpu_extent_fault") return true;
        }
    return false;
}

std::map<unsigned, unsigned> checksLeftInLoops(Function& block) {
    std::map<unsigned, unsigned> out;
    DominatorTree dt(block);
    LoopInfo li(dt);
    for (Instruction& in : instructions(block)) {
        auto* call = dyn_cast<CallInst>(&in);
        if (!call || !call->getCalledFunction() || call->getCalledFunction()->getName() != "__cajeta_xpu_cpu_bounds_fault")
            continue;
        auto* arg = dyn_cast<ConstantInt>(call->getArgOperand(0));
        if (!arg || arg->isNegative()) continue;
        for (BasicBlock* from : predecessors(call->getParent())) {
            bool counted = li.getLoopFor(from) != nullptr;
            for (Loop* loop = li.getLoopFor(from); loop; loop = loop->getParentLoop())
                if (findOptionMDForLoop(loop, "cajeta.loop.checked")) counted = false;
            if (counted) ++out[(unsigned) arg->getZExtValue()];
        }
    }
    return out;
}

unsigned showStatedExtents(Function& kernel) {
    static const bool note = std::getenv("CAJETA_XPU_CPU_BOUNDS_NOTE") != nullptr;
    return AccessBounds(kernel, (unsigned) kernel.arg_size(), 0, 0, /*trap=*/false, /*ownMemory=*/true, note).showExtents();
}

namespace {

    // One value of a stated grid, read from `text` at `at` and worked out before `b`'s point, numbers and
    // narrower values widened to the wider operand's bits and to 32 at least, as the launch's check assumes.
    Value* gridValue(StringRef text, size_t& at, Function& f, IRBuilder<>& b) {
        auto skip = [&] { while (at < text.size() && text[at] == ' ') ++at; };
        skip();
        if (at >= text.size()) return nullptr;
        if (text[at] == '#' || text[at] == 'a') {
            const bool number = text[at] == '#';
            size_t end = ++at;
            while (end < text.size() && isDigit(text[end])) ++end;
            uint64_t n = 0;
            if (text.substr(at, end - at).getAsInteger(10, n)) return nullptr;
            at = end;
            if (number) return b.getInt32((uint32_t) n);
            if (n >= f.arg_size() || !f.getArg((unsigned) n)->getType()->isIntegerTy()) return nullptr;
            Value* v = f.getArg((unsigned) n);
            return v->getType()->getIntegerBitWidth() < 32 ? b.CreateZExt(v, b.getInt32Ty()) : v;
        }
        if (text[at] != '(' || at + 1 >= text.size()) return nullptr;
        const char op = text[at + 1];
        at += 2;
        Value* l = gridValue(text, at, f, b);
        Value* r = l ? gridValue(text, at, f, b) : nullptr;
        skip();
        if (!r || at >= text.size() || text[at] != ')') return nullptr;
        ++at;
        // A number takes the other operand's bits; two values meet at the wider.
        if (isa<ConstantInt>(l) && !isa<ConstantInt>(r)) l = ConstantInt::get(r->getType(), cast<ConstantInt>(l)->getZExtValue());
        if (isa<ConstantInt>(r) && !isa<ConstantInt>(l)) r = ConstantInt::get(l->getType(), cast<ConstantInt>(r)->getZExtValue());
        if (l->getType() != r->getType()) {
            Type* wide = l->getType()->getIntegerBitWidth() > r->getType()->getIntegerBitWidth() ? l->getType() : r->getType();
            l = b.CreateZExt(l, wide);
            r = b.CreateZExt(r, wide);
        }
        switch (op) {
            case '+': return b.CreateAdd(l, r);
            case '-': return b.CreateSub(l, r);
            case '*': return b.CreateMul(l, r);
            case '/': return b.CreateUDiv(l, r);
        }
        return nullptr;
    }

    // Works each stated grid dimension of `kernel` out at its entry and hands it to the proof by a call of
    // `__cajeta_xpu_grid_held(dimension, value)`. Only ever on the proof's own copy of a kernel.
    void holdStatedGrid(Function& kernel) {
        for (unsigned d = 0; d < 3; ++d) {
            const std::string key = std::string("cajeta.xpu.grid.") + "xyz"[d];
            if (!kernel.hasFnAttribute(key)) continue;
            IRBuilder<> b(&*kernel.getEntryBlock().getFirstNonPHIOrDbgOrAlloca());
            size_t at = 0;
            Value* stated = gridValue(kernel.getFnAttribute(key).getValueAsString(), at, kernel, b);
            if (!stated) continue;
            FunctionCallee held = kernel.getParent()->getOrInsertFunction(
                "__cajeta_xpu_grid_held", b.getVoidTy(), b.getInt32Ty(), b.getInt64Ty());
            b.CreateCall(held, {b.getInt32(d), b.CreateZExt(stated, b.getInt64Ty())});
        }
    }

}

unsigned showModuleExtents(Module& m) {
    auto states = [](const Function& f) {
        for (unsigned k = 0; k < f.arg_size(); ++k)
            if (f.hasFnAttribute("cajeta.xpu.extent." + std::to_string(k))) return true;
        return false;
    };
    if (none_of(m, states)) return 0;
    std::unique_ptr<Module> copy = CloneModule(m);
    PassBuilder pb;
    LoopAnalysisManager lam; FunctionAnalysisManager fam; CGSCCAnalysisManager cam; ModuleAnalysisManager mam;
    pb.registerModuleAnalyses(mam); pb.registerCGSCCAnalyses(cam); pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam); pb.crossRegisterProxies(lam, fam, cam, mam);
    ModulePassManager mpm;
    mpm.addPass(AlwaysInlinerPass());
    FunctionPassManager fpm;
    fpm.addPass(SROAPass(SROAOptions::ModifyCFG));
    fpm.addPass(EarlyCSEPass());
    mpm.addPass(createModuleToFunctionPassAdaptor(std::move(fpm)));
    mpm.run(*copy, mam);
    unsigned marked = 0;
    for (Function& shown : *copy) {
        if (shown.isDeclaration() || !states(shown)) continue;
        holdStatedGrid(shown);
        if (!showStatedExtents(shown)) continue;
        Function* kernel = m.getFunction(shown.getName());
        for (unsigned k = 0; kernel && k < shown.arg_size(); ++k) {
            const std::string mark = "cajeta.xpu.extent.shown." + std::to_string(k);
            if (!shown.hasFnAttribute(mark)) continue;
            kernel->addFnAttr(mark);
            ++marked;
        }
    }
    return marked;
}

unsigned deviceBlockItems(const Function& kernel) {
    if (!kernel.hasFnAttribute("amdgpu-flat-work-group-size")) return 0;
    StringRef range = kernel.getFnAttribute("amdgpu-flat-work-group-size").getValueAsString();
    unsigned most = 0;
    if (range.split(',').second.getAsInteger(10, most) || most > 1024) return 0;
    return most;
}

uint64_t deviceLengthMask(const Function& kernel) {
    uint64_t mask = 0;
    for (const Argument& a : kernel.args())
        if (a.getArgNo() < 64 && a.getType()->isPointerTy() && a.getType()->getPointerAddressSpace() == 1)
            mask |= uint64_t(1) << a.getArgNo();
    return mask;
}

Function* checkDeviceKernel(Function& kernel, unsigned& unnamed) {
    static const bool note = std::getenv("CAJETA_XPU_CPU_BOUNDS_NOTE") != nullptr;
    LLVMContext& ctx = kernel.getContext();
    Type* i64 = Type::getInt64Ty(ctx);
    const uint64_t mask = deviceLengthMask(kernel);
    FunctionType* was = kernel.getFunctionType();
    SmallVector<Type*, 32> params(was->param_begin(), was->param_end());
    const unsigned own = (unsigned) params.size();
    for (unsigned k = 0; k < own && k < 64; ++k)
        if ((mask >> k) & 1) params.push_back(i64);
    params.push_back(PointerType::get(ctx, 1));
    params.push_back(i64);
    Function* made = Function::Create(FunctionType::get(was->getReturnType(), params, false), kernel.getLinkage(),
                                      kernel.getAddressSpace(), "", kernel.getParent());
    made->copyAttributesFrom(&kernel);
    // It now reads and writes the fault record as well.
    made->removeFnAttr(Attribute::Memory);
    made->takeName(&kernel);
    made->splice(made->begin(), &kernel);
    SmallVector<std::pair<unsigned, MDNode*>, 4> mds;
    kernel.getAllMetadata(mds);
    for (auto& [kind, md] : mds) made->addMetadata(kind, *md);
    SmallVector<Value*, 16> lengths(own, nullptr);
    unsigned next = own;
    for (unsigned k = 0; k < own; ++k) {
        made->getArg(k)->takeName(kernel.getArg(k));
        kernel.getArg(k)->replaceAllUsesWith(made->getArg(k));
        if (k < 64 && ((mask >> k) & 1)) {
            lengths[k] = made->getArg(next++);
            lengths[k]->setName("bytes." + Twine(k));
        }
    }
    kernel.replaceAllUsesWith(made);
    kernel.eraseFromParent();
    // The mark the launch looks for before it hands the kernel its extra arguments.
    Module& m = *made->getParent();
    if (!m.getNamedGlobal(kDeviceBoundsMark))
        new GlobalVariable(m, i64, false, GlobalValue::ExternalLinkage, ConstantInt::get(i64, 0), kDeviceBoundsMark,
                           nullptr, GlobalValue::NotThreadLocal, 1);
    AccessBounds bounds(*made, own, 0, 0, /*trap=*/false, /*ownMemory=*/true, note);
    bounds.onDevice(lengths, made->getArg(next), made->getArg(next + 1));
    unnamed = bounds.run();
    return made;
}

unsigned checkBufferAccesses(Function& wrapper, unsigned realArgs, unsigned blockSizes, unsigned mostItems,
                             bool trap, bool ownMemory, uint64_t arrayArgs, uint64_t wordArgs) {
    static const bool note = std::getenv("CAJETA_XPU_CPU_BOUNDS_NOTE") != nullptr;
    AccessBounds bounds(wrapper, realArgs, blockSizes, mostItems, trap, ownMemory, note);
    bounds.withHandles(arrayArgs, wordArgs);
    const unsigned loose = bounds.run();
    closeTables(*wrapper.getParent());
    return loose;
}

} // namespace cajeta::xpu::cpu
