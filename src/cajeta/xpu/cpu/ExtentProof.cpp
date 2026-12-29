#include "ExtentProof.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/IntrinsicsAMDGPU.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

using namespace llvm;

namespace cajeta::xpu::cpu {

namespace {

    // A sum of products of parts, each product with a whole number. A part is a value of the kernel, taken as
    // the unsigned number it holds, and named by the order it was first met. `nullopt` wherever a number would
    // leave 64 bits.
    using Product = std::vector<unsigned>;
    using Sum = std::map<Product, int64_t>;

    std::optional<int64_t> times(int64_t a, int64_t b) {
        int64_t out = 0;
        if (__builtin_mul_overflow(a, b, &out)) return std::nullopt;
        return out;
    }

    void tidy(Sum& sum) {
        for (auto it = sum.begin(); it != sum.end();) it = it->second == 0 ? sum.erase(it) : std::next(it);
    }

    std::optional<Sum> added(Sum a, const Sum& b, int64_t sign) {
        for (auto& [names, n] : b) {
            auto scaled = times(n, sign);
            int64_t out = 0;
            if (!scaled || __builtin_add_overflow(a[names], *scaled, &out)) return std::nullopt;
            a[names] = out;
        }
        tidy(a);
        return a;
    }

    std::optional<Sum> multiplied(const Sum& a, const Sum& b) {
        Sum out;
        for (auto& [left, m] : a)
            for (auto& [right, n] : b) {
                Product names = left;
                names.insert(names.end(), right.begin(), right.end());
                std::sort(names.begin(), names.end());
                auto mn = times(m, n);
                int64_t sum = 0;
                if (!mn || __builtin_add_overflow(out[names], *mn, &sum)) return std::nullopt;
                out[names] = sum;
            }
        tidy(out);
        return out;
    }

    Sum number(int64_t n) { return n ? Sum{{{}, n}} : Sum{}; }

    // One thing a test on the way to an access says: `left pred right`.
    struct Fact { CmpInst::Predicate pred; Value* left; Value* right; };

    // What holds on entry to a block: its tests as comparisons, and each tested value with what it came to.
    struct Known {
        std::vector<Fact> facts;
        std::vector<std::pair<Value*, bool>> truths;
    };

}

struct ExtentProof::Impl {
    Function& f;
    DominatorTree& dt;
    LoopInfo& li;
    ScalarEvolution& se;
    std::map<const BasicBlock*, Known> known;
    std::vector<Value*> parts;
    std::map<Value*, unsigned> numbers;
    // The values something is divided by. Each stays one part, so that what is divided holds the very divisor.
    SmallPtrSet<Value*, 16> divisors;
    // The arguments the extent in hand names.
    SmallPtrSet<Value*, 8> stated;
    // The access in hand, and what was worked out for it.
    Instruction* at = nullptr;
    std::map<unsigned, std::vector<Sum>> bounded;
    std::set<unsigned> bounding;
    std::set<Sum> tried;
    unsigned budget = 0;
    std::optional<Sum> stuck;

    // Values worked out the same way from the same values are one value: the first of them stands for all.
    std::map<Value*, Value*> stands;
    std::map<std::tuple<unsigned, Type*, Value*, Value*>, Value*> shapes;

    // What holds everywhere in the kernel: the workgroup's number under the stated grid, and a thread's number
    // and the block's size within the block the launch holds the kernel to.
    std::vector<Fact> always;
    // The first read of each of a device's coordinates stands for every read of it.
    std::map<Intrinsic::ID, Value*> coordinates;

    Impl(Function& f, DominatorTree& dt, LoopInfo& li, ScalarEvolution& se) : f(f), dt(dt), li(li), se(se) {
        static const Intrinsic::ID groups[3] = {Intrinsic::amdgcn_workgroup_id_x, Intrinsic::amdgcn_workgroup_id_y,
                                                Intrinsic::amdgcn_workgroup_id_z};
        static const Intrinsic::ID items[3] = {Intrinsic::amdgcn_workitem_id_x, Intrinsic::amdgcn_workitem_id_y,
                                               Intrinsic::amdgcn_workitem_id_z};
        Value* statedGrid[3] = {nullptr, nullptr, nullptr};
        // A device's reads of its block's size: the 16-bit fields at 4, 6 and 8 of the dispatch packet.
        SmallVector<LoadInst*, 4> blockSizes;
        const DataLayout& dl = f.getParent()->getDataLayout();
        for (Instruction& in : instructions(f)) {
            if (auto* ld = dyn_cast<LoadInst>(&in); ld && ld->getType()->isIntegerTy(16)) {
                APInt at(dl.getIndexTypeSizeInBits(ld->getPointerOperandType()), 0);
                auto* packet = dyn_cast<IntrinsicInst>(ld->getPointerOperand()->stripAndAccumulateConstantOffsets(dl, at, true));
                if (packet && packet->getIntrinsicID() == Intrinsic::amdgcn_dispatch_ptr && at.uge(4) && at.ule(8)) blockSizes.push_back(ld);
            }
            const unsigned op = in.getOpcode();
            if (op == Instruction::UDiv || op == Instruction::URem || op == Instruction::SDiv || op == Instruction::SRem)
                if (!isa<Constant>(in.getOperand(1))) divisors.insert(same(in.getOperand(1)));
            if (auto* call = dyn_cast<CallInst>(&in); call && call->getCalledFunction()
                    && call->getCalledFunction()->getName() == "__cajeta_xpu_grid_held")
                if (auto* d = dyn_cast<ConstantInt>(call->getArgOperand(0)); d && d->getZExtValue() < 3)
                    statedGrid[d->getZExtValue()] = call->getArgOperand(1);
            if (auto* id = dyn_cast<IntrinsicInst>(&in)) {
                coordinates.try_emplace(id->getIntrinsicID(), id);
                // A thread's lane in its wave, counted from the wave's mask: under the wave's width.
                if (id->getIntrinsicID() == Intrinsic::amdgcn_mbcnt_hi && id->arg_size() == 2)
                    if (auto* low = dyn_cast<IntrinsicInst>(id->getArgOperand(1)); low && low->getIntrinsicID() == Intrinsic::amdgcn_mbcnt_lo) {
                        StringRef features = f.getFnAttribute("target-features").getValueAsString();
                        unsigned wave = features.contains("+wavefrontsize32") && !features.contains("+wavefrontsize64") ? 32 : 64;
                        if (f.hasFnAttribute("cajeta.xpu.wave") && !features.contains("wavefrontsize"))
                            if (f.getFnAttribute("cajeta.xpu.wave").getValueAsString().getAsInteger(10, wave) || wave == 0) wave = 64;
                        always.push_back({CmpInst::ICMP_ULT, id, ConstantInt::get(id->getType(), wave)});
                    }
            }
        }
        // On the cpu a kernel's coordinates are arguments: its threads' numbers, its workgroup's, then the block's sizes.
        unsigned coords = 0;
        const bool onCpu = f.hasFnAttribute("cajeta.xpu.coords")
            && !f.getFnAttribute("cajeta.xpu.coords").getValueAsString().getAsInteger(10, coords) && coords + 9 <= f.arg_size();
        unsigned most = 0;
        if (f.hasFnAttribute("cajeta.xpu.block.most"))
            f.getFnAttribute("cajeta.xpu.block.most").getValueAsString().getAsInteger(10, most);
        else if (f.hasFnAttribute("amdgpu-flat-work-group-size"))
            if (f.getFnAttribute("amdgpu-flat-work-group-size").getValueAsString().split(',').second.getAsInteger(10, most)) most = 0;
        for (unsigned d = 0; d < 3; ++d) {
            Value* group = onCpu ? (Value*) f.getArg(coords + 3 + d) : coordinates.count(groups[d]) ? coordinates[groups[d]] : nullptr;
            Value* item = onCpu ? (Value*) f.getArg(coords + d) : coordinates.count(items[d]) ? coordinates[items[d]] : nullptr;
            if (group && statedGrid[d]) always.push_back({CmpInst::ICMP_ULT, group, same(statedGrid[d])});
            if (item && most && most <= 1024) always.push_back({CmpInst::ICMP_ULT, item, ConstantInt::get(item->getType(), most)});
            if (onCpu && most && most <= 1024)
                always.push_back({CmpInst::ICMP_ULE, f.getArg(coords + 6 + d), ConstantInt::get(f.getArg(coords + 6 + d)->getType(), most)});
        }
        if (most && most <= 1024)
            for (LoadInst* size : blockSizes) always.push_back({CmpInst::ICMP_ULE, size, ConstantInt::get(size->getType(), most)});
    }

    // The value that stands for `v`: arithmetic and casts are the same value wherever their operands are, since
    // an operand that is not arithmetic is one value at the access and at every test the access is under.
    Value* same(Value* v) {
        if (auto* id = dyn_cast<IntrinsicInst>(v))
            if (auto first = coordinates.find(id->getIntrinsicID()); first != coordinates.end() && id->arg_size() == 0)
                return first->second;
        auto* in = dyn_cast<Instruction>(v);
        if (!in || (!isa<BinaryOperator>(in) && !isa<CastInst>(in))) return v;
        if (auto it = stands.find(v); it != stands.end()) return it->second;
        Value* a = same(in->getOperand(0));
        Value* b = in->getNumOperands() > 1 ? same(in->getOperand(1)) : nullptr;
        if (in->isCommutative() && std::less<Value*>()(b, a)) std::swap(a, b);
        auto [it, fresh] = shapes.try_emplace({in->getOpcode(), in->getType(), a, b}, v);
        return stands[v] = it->second;
    }

    Sum part(Value* v) {
        v = same(v);
        auto [it, fresh] = numbers.try_emplace(v, (unsigned) parts.size());
        if (fresh) parts.push_back(v);
        return Sum{{{it->second}, 1}};
    }

    std::string said(const Sum& sum) const {
        std::string out;
        raw_string_ostream os(out);
        for (auto& [names, n] : sum) {
            os << (out.empty() ? "" : " + ") << n;
            for (unsigned name : names) {
                os << " * ";
                parts[name]->printAsOperand(os, false);
            }
        }
        return out.empty() ? "0" : out;
    }

    // What `buffer` states, in elements, as a sum of products of the function's arguments; none when it
    // states nothing or names a signed argument, whose number the proof could not take as it reads.
    std::optional<Sum> extentOf(Argument* buffer, uint64_t& elementBytes) {
        const std::string key = "cajeta.xpu.extent." + std::to_string(buffer->getArgNo());
        if (!f.hasFnAttribute(key)) return std::nullopt;
        auto [each, sum] = f.getFnAttribute(key).getValueAsString().split(':');
        if (each.getAsInteger(10, elementBytes) || elementBytes == 0) return std::nullopt;
        SmallVector<StringRef, 8> terms;
        sum.split(terms, ';', -1, /*KeepEmpty=*/false);
        Sum out;
        stated.clear();
        for (StringRef term : terms) {
            SmallVector<StringRef, 8> factors;
            term.split(factors, ',');
            int64_t factor = 0;
            if (factors.empty() || factors[0].getAsInteger(10, factor)) return std::nullopt;
            Sum product = number(factor);
            for (size_t k = 1; k < factors.size(); ++k) {
                unsigned from = 0;
                if (!factors[k].ends_with("u") || factors[k].drop_back(1).getAsInteger(10, from) || from >= f.arg_size())
                    return std::nullopt;
                if (!f.getArg(from)->getType()->isIntegerTy()) return std::nullopt;
                stated.insert(f.getArg(from));
                auto next = multiplied(product, part(f.getArg(from)));
                if (!next) return std::nullopt;
                product = *next;
            }
            auto sum2 = added(out, product, 1);
            if (!sum2) return std::nullopt;
            out = *sum2;
        }
        return out;
    }

    // What holds on entry to `bb`: the tests of the branches it can only be reached through.
    const Known& knownAt(const BasicBlock* bb) {
        auto [it, fresh] = known.try_emplace(bb);
        if (!fresh) return it->second;
        Known out;
        for (auto* node = dt.getNode(bb); node && node->getIDom(); node = node->getIDom()) {
            BasicBlock* above = node->getIDom()->getBlock();
            auto* br = dyn_cast<CondBrInst>(above->getTerminator());
            if (!br || br->getSuccessor(0) == br->getSuccessor(1)) continue;
            for (unsigned side = 0; side < 2; ++side)
                if (dt.dominates(BasicBlockEdge(above, br->getSuccessor(side)), bb)) holds(br->getCondition(), side == 0, out, 0);
        }
        out.facts.insert(out.facts.end(), always.begin(), always.end());
        return known[bb] = std::move(out);
    }

    void holds(Value* cond, bool truth, Known& out, unsigned depth) {
        using namespace PatternMatch;
        Value *a, *b;
        if (depth > 8) return;
        out.truths.push_back({cond, truth});
        if (match(cond, m_Not(m_Value(a)))) return holds(a, !truth, out, depth + 1);
        if (truth ? match(cond, m_LogicalAnd(m_Value(a), m_Value(b))) : match(cond, m_LogicalOr(m_Value(a), m_Value(b)))) {
            holds(a, truth, out, depth + 1);
            holds(b, truth, out, depth + 1);
            return;
        }
        if (auto* cmp = dyn_cast<ICmpInst>(cond))
            out.facts.push_back({truth ? cmp->getPredicate() : cmp->getInversePredicate(), same(cmp->getOperand(0)),
                                 same(cmp->getOperand(1))});
        // A joined test (`a && b` true, `a || b` false) that only one way in can give, and not round a loop:
        // that way was taken, so what held there holds, and its own value is the one asked about.
        if (auto* phi = dyn_cast<PHINode>(cond)) {
            int only = -1;
            for (unsigned k = 0; k < phi->getNumIncomingValues(); ++k) {
                auto* fixed = dyn_cast<ConstantInt>(phi->getIncomingValue(k));
                if (fixed && fixed->isOne() != truth) continue;
                if (only >= 0) return;
                only = (int) k;
            }
            if (only < 0 || dt.dominates(phi->getParent(), phi->getIncomingBlock(only))) return;
            const Known there = knownAt(phi->getIncomingBlock(only));
            out.facts.insert(out.facts.end(), there.facts.begin(), there.facts.end());
            out.truths.insert(out.truths.end(), there.truths.begin(), there.truths.end());
            holds(phi->getIncomingValue(only), truth, out, depth + 1);
        }
    }

    // What holds once `from` has gone on to `to`: what held in `from`, and its branch's test.
    Known knownOn(BasicBlock* from, BasicBlock* to) {
        Known out = knownAt(from);
        if (auto* br = dyn_cast<CondBrInst>(from->getTerminator()); br && br->getSuccessor(0) != br->getSuccessor(1))
            holds(br->getCondition(), br->getSuccessor(0) == to, out, 0);
        return out;
    }

    // Whether `facts` say `low` is at most `high`, both read unsigned.
    bool atMost(const std::vector<Fact>& facts, Value* low, Value* high) {
        low = same(low);
        high = same(high);
        for (const Fact& fact : facts) {
            if (fact.left == low && fact.right == high && (fact.pred == CmpInst::ICMP_ULT || fact.pred == CmpInst::ICMP_ULE))
                return true;
            if (fact.left == high && fact.right == low && (fact.pred == CmpInst::ICMP_UGT || fact.pred == CmpInst::ICMP_UGE))
                return true;
        }
        return false;
    }

    // Whether a test on the way to the access puts `v` under or at something.
    bool isTested(Value* v) {
        v = same(v);
        for (const Fact& fact : knownAt(at->getParent()).facts) {
            const bool left = fact.left == v, right = fact.right == v;
            if (!left && !right) continue;
            const CmpInst::Predicate pred = left ? fact.pred : CmpInst::getSwappedPredicate(fact.pred);
            if (pred == CmpInst::ICMP_ULT || pred == CmpInst::ICMP_ULE || pred == CmpInst::ICMP_SLT || pred == CmpInst::ICMP_SLE)
                return true;
        }
        return false;
    }

    // Whether `v`, read as a signed number, is tested at least zero on the way to the access.
    bool testedNotNegative(Value* v) {
        v = same(v);
        for (const Fact& fact : knownAt(at->getParent()).facts) {
            auto* c = dyn_cast<ConstantInt>(fact.right);
            if (fact.left != v || !c) continue;
            if (fact.pred == CmpInst::ICMP_SGE && c->isZero()) return true;
            if (fact.pred == CmpInst::ICMP_SGT && c->isMinusOne()) return true;
        }
        return false;
    }

    // Whether the way from `from` to `to` cannot have been taken, by what is known at the access.
    bool notTaken(BasicBlock* from, BasicBlock* to, unsigned depth) {
        if (auto* br = dyn_cast<CondBrInst>(from->getTerminator()); br && br->getSuccessor(0) != br->getSuccessor(1)) {
            for (auto& [cond, truth] : knownAt(at->getParent()).truths)
                if (cond == br->getCondition()) return br->getSuccessor(truth ? 0 : 1) != to;
            return false;
        }
        BasicBlock* before = from->getSinglePredecessor();
        return before && from->getSingleSuccessor() == to && depth < 4 && notTaken(before, from, depth + 1);
    }

    // The one value a join that is not a loop's holds at the access, when the tests on the way rule out the
    // others. The tests are the same ones the join was reached by: nothing between is gone round again.
    Value* onlyLive(PHINode* phi) {
        if (li.isLoopHeader(phi->getParent())) return nullptr;
        Value* live = nullptr;
        for (unsigned k = 0; k < phi->getNumIncomingValues(); ++k) {
            BasicBlock* from = phi->getIncomingBlock(k);
            if (dt.dominates(phi->getParent(), from)) return nullptr;
            if (notTaken(from, phi->getParent(), 0)) continue;
            if (live && live != phi->getIncomingValue(k)) return nullptr;
            live = phi->getIncomingValue(k);
        }
        return live;
    }

    // Whether `sub`'s second operand is at most its first where it is worked out, so that it does not wrap.
    bool neverBelow(BinaryOperator* sub) {
        Value *from = sub->getOperand(0), *taken = sub->getOperand(1);
        if (atMost(knownAt(sub->getParent()).facts, taken, from)) return true;
        return se.isSCEVable(from->getType())
            && se.isKnownPredicateAt(CmpInst::ICMP_ULE, se.getSCEV(taken), se.getSCEV(from), sub);
    }

    // `v` itself as a sum, through what does not change its number; one part otherwise.
    std::optional<Sum> exactly(Value* v, unsigned depth) {
        if (auto* c = dyn_cast<ConstantInt>(v)) {
            if (c->getValue().getActiveBits() > 62) return std::nullopt;
            return number((int64_t) c->getZExtValue());
        }
        auto* in = dyn_cast<Instruction>(v);
        if (in && depth < 40) {
            if (isa<ZExtInst>(in) || isa<FreezeInst>(in)) return exactly(in->getOperand(0), depth + 1);
            if (isa<SExtInst>(in) && testedNotNegative(in->getOperand(0))) return exactly(in->getOperand(0), depth + 1);
            if (auto* phi = dyn_cast<PHINode>(in))
                if (Value* live = onlyLive(phi)) return exactly(live, depth + 1);
        }
        return part(v);
    }

    // `v` as a sum that is at least the unsigned number `v` holds. Sums, products, shifts and widenings are
    // taken apart, down to what a test speaks of or something is divided by; an unsigned sum or product that
    // wraps only falls. A difference is taken apart where it cannot wrap, with what is taken away kept exact.
    std::optional<Sum> atMostOf(Value* v, unsigned depth) {
        if (isa<ConstantInt>(v)) return exactly(v, depth);
        auto* in = dyn_cast<Instruction>(v);
        if (!in || depth >= 40) return part(v);
        if (isa<ZExtInst>(in) || isa<FreezeInst>(in) || isa<TruncInst>(in)) return atMostOf(in->getOperand(0), depth + 1);
        if (isa<SExtInst>(in) && testedNotNegative(in->getOperand(0))) return atMostOf(in->getOperand(0), depth + 1);
        if (auto* phi = dyn_cast<PHINode>(in)) {
            if (Value* live = onlyLive(phi)) return atMostOf(live, depth + 1);
            return part(v);
        }
        if (isTested(v) || divisors.count(same(v))) return part(v);
        return apart(in, depth);
    }

    // `in` from its operands, one level; one part when it is not a form taken apart.
    std::optional<Sum> apart(Instruction* in, unsigned depth) {
        const unsigned op = in->getOpcode();
        if (op == Instruction::Add || op == Instruction::Mul) {
            auto a = atMostOf(in->getOperand(0), depth + 1), b = atMostOf(in->getOperand(1), depth + 1);
            if (!a || !b) return std::nullopt;
            return op == Instruction::Add ? added(*a, *b, 1) : multiplied(*a, *b);
        }
        if (op == Instruction::Shl)
            if (auto* by = dyn_cast<ConstantInt>(in->getOperand(1)); by && by->getValue().ult(30)) {
                auto a = atMostOf(in->getOperand(0), depth + 1);
                return a ? multiplied(*a, number(int64_t(1) << by->getZExtValue())) : std::nullopt;
            }
        // Asked of the difference the access is reached through, not of one that stands for it elsewhere.
        if (op == Instruction::Sub && neverBelow(cast<BinaryOperator>(in))) {
            auto a = atMostOf(in->getOperand(0), depth + 1), b = exactly(in->getOperand(1), depth + 1);
            return a && b ? added(*a, *b, -1) : std::nullopt;
        }
        return part(in);
    }

    // `sum` divided by `by`, when every product of it holds `by`: a whole number, or the very part.
    std::optional<Sum> dividedBy(const Sum& sum, Value* by) {
        Sum out;
        if (auto* c = dyn_cast<ConstantInt>(by)) {
            if (c->getValue().getActiveBits() > 62 || c->isZero()) return std::nullopt;
            const int64_t n = (int64_t) c->getZExtValue();
            for (auto& [names, k] : sum) {
                if (k % n != 0) return std::nullopt;
                out[names] = k / n;
            }
            return out;
        }
        auto whole = exactly(by, 0);
        if (!whole || whole->size() != 1 || whole->begin()->second != 1 || whole->begin()->first.size() != 1) return std::nullopt;
        const unsigned name = whole->begin()->first[0];
        for (auto& [names, k] : sum) {
            auto found = std::find(names.begin(), names.end(), name);
            if (found == names.end()) return std::nullopt;
            Product rest = names;
            rest.erase(rest.begin() + (found - names.begin()));
            out[rest] = k;
        }
        return out;
    }

    // Whether `v` is above zero at the access: a number that is, or a factor of every product of something a
    // value is tested under, which at zero would be zero and under which nothing is.
    bool aboveZero(Value* v) {
        if (auto* c = dyn_cast<ConstantInt>(v)) return !c->isZero();
        for (const Fact& fact : knownAt(at->getParent()).facts) {
            Value* high = nullptr;
            if (fact.pred == CmpInst::ICMP_ULT) high = fact.right;
            if (fact.pred == CmpInst::ICMP_UGT) high = fact.left;
            if (!high) continue;
            auto bound = atMostOf(high, 0);
            if (bound && !bound->empty() && dividedBy(*bound, v)) return true;
        }
        return false;
    }

    // The divisor, when `sub` is `whole - (whole / by) * by`.
    Value* remainderBy(BinaryOperator* sub) {
        auto* product = dyn_cast<BinaryOperator>(sub->getOperand(1));
        if (!product || product->getOpcode() != Instruction::Mul) return nullptr;
        for (unsigned side = 0; side < 2; ++side) {
            auto* quotient = dyn_cast<BinaryOperator>(product->getOperand(side));
            Value* by = product->getOperand(1 - side);
            if (quotient && quotient->getOpcode() == Instruction::UDiv && same(quotient->getOperand(0)) == same(sub->getOperand(0))
                    && same(quotient->getOperand(1)) == same(by))
                return by;
        }
        return nullptr;
    }

    // `sum` with each part that is a sum or a product, kept whole so far, replaced by what it is made of; none
    // when nothing was replaced or a replaced part is taken away somewhere, where a larger value would not bound.
    std::optional<Sum> madeOf(const Sum& sum) {
        std::optional<Sum> out = Sum{};
        bool any = false;
        for (auto& [names, n] : sum) {
            Sum product = number(n);
            for (unsigned name : names) {
                auto* in = dyn_cast<Instruction>(parts[name]);
                const bool made = in && (in->getOpcode() == Instruction::Add || in->getOpcode() == Instruction::Mul
                                         || in->getOpcode() == Instruction::Shl);
                std::optional<Sum> factor = made ? apart(in, 0) : std::optional<Sum>(Sum{{{name}, 1}});
                if (made && (!factor || *factor == Sum{{{name}, 1}})) factor = Sum{{{name}, 1}};
                else if (made) { if (n < 0) return std::nullopt; any = true; }
                auto next = factor ? multiplied(product, *factor) : std::nullopt;
                if (!next) return std::nullopt;
                product = *next;
            }
            out = added(*out, product, 1);
            if (!out) return std::nullopt;
        }
        return any ? out : std::nullopt;
    }

    // Sums `v` is under on the way to the access.
    std::vector<Sum> above(Value* v) {
        std::vector<Sum> out;
        auto sum = atMostOf(v, 0);
        if (!sum) return out;
        if (auto one = added(*sum, number(1), 1)) out.push_back(*one);
        if (sum->size() == 1 && sum->begin()->second == 1 && sum->begin()->first.size() == 1) {
            for (const Sum& bound : under(sum->begin()->first[0])) out.push_back(bound);
            return out;
        }
        // A sum of several parts, each at the most its first bound allows: `group * size + thread` under
        // `grid * block`. Only where nothing is taken away, so that a larger part is a larger sum.
        std::optional<Sum> most = Sum{};
        bool any = false;
        for (auto& [names, n] : *sum) {
            if (n < 0) return out;
            Sum product = number(n);
            for (unsigned name : names) {
                std::optional<Sum> factor = Sum{{{name}, 1}};
                if (!stated.count(parts[name]))
                    if (const std::vector<Sum>& bounds = under(name); !bounds.empty()) {
                        factor = added(bounds.front(), number(1), -1);
                        any = true;
                    }
                auto next = factor ? multiplied(product, *factor) : std::nullopt;
                if (!next) return out;
                product = *next;
            }
            most = added(*most, product, 1);
            if (!most) return out;
        }
        if (any)
            if (auto one = added(*most, number(1), 1)) out.push_back(*one);
        return out;
    }

    // Sums the part `name` is under on the way to the access: from a test, a loop's bound, a remainder, a
    // division, the smaller of two, or what it is made of.
    const std::vector<Sum>& under(unsigned name) {
        static const std::vector<Sum> none;
        if (auto it = bounded.find(name); it != bounded.end()) return it->second;
        if (!bounding.insert(name).second) return none;
        std::vector<Sum> out;
        Value* v = parts[name];
        auto take = [&](std::optional<Sum> bound, bool strict) {
            if (bound && !strict) bound = added(*bound, number(1), 1);
            if (bound && std::find(out.begin(), out.end(), *bound) == out.end()) out.push_back(*bound);
        };
        // A test `v < bound`, unsigned, or signed with `v` tested at least zero as well: the bound is then
        // above zero, and both read the same either way.
        for (const Fact& fact : knownAt(at->getParent()).facts) {
            CmpInst::Predicate pred = fact.pred;
            Value *left = fact.left, *right = fact.right;
            if (right == v) { std::swap(left, right); pred = CmpInst::getSwappedPredicate(pred); }
            if (left != v) continue;
            const bool strict = pred == CmpInst::ICMP_ULT || pred == CmpInst::ICMP_SLT;
            if (!strict && pred != CmpInst::ICMP_ULE && pred != CmpInst::ICMP_SLE) continue;
            if (CmpInst::isSigned(pred) && !testedNotNegative(v)) continue;
            take(atMostOf(right, 0), strict);
        }
        // What the value's own making allows it: a lane's number, a masked or shifted value, a counted loop.
        if (se.isSCEVable(v->getType())) {
            const APInt most = se.getUnsignedRange(se.getSCEV(v)).getUnsignedMax();
            if (most.getActiveBits() <= 31 && most.getActiveBits() < v->getType()->getIntegerBitWidth())
                take(number((int64_t) most.getZExtValue()), false);
        }
        if (auto* in = dyn_cast<Instruction>(v)) {
            const unsigned op = in->getOpcode();
            // A remainder is under its divisor where the divisor is not zero. Nothing stops at a zero divisor on
            // a device, so that has to be shown.
            if (op == Instruction::URem && aboveZero(in->getOperand(1))) take(atMostOf(in->getOperand(1), 0), true);
            // `whole / by` is under `bound / by` where `whole` is under `bound` and every product of it holds
            // `by`. With `by` zero no such bound holds, so the access is not reached.
            // A remainder written out, `whole - (whole / by) * by`.
            if (op == Instruction::Sub)
                if (Value* by = remainderBy(cast<BinaryOperator>(in)); by && aboveZero(by)) take(atMostOf(by, 0), true);
            // A shift down by a number is a division by a power of two.
            if (op == Instruction::LShr)
                if (auto* by = dyn_cast<ConstantInt>(in->getOperand(1)); by && by->getValue().ult(30)) {
                    Constant* power = ConstantInt::get(in->getType(), uint64_t(1) << by->getZExtValue());
                    for (const Sum& bound : above(in->getOperand(0))) take(dividedBy(bound, power), true);
                }
            if (op == Instruction::UDiv) {
                for (const Sum& bound : above(in->getOperand(0))) {
                    take(dividedBy(bound, in->getOperand(1)), true);
                    // The bound through what its parts are made of, where that is what holds the divisor.
                    if (auto made = madeOf(bound)) take(dividedBy(*made, in->getOperand(1)), true);
                }
                // By a number: at most `whole`, and `number - 1` less where the quotient is not zero, since
                // `number` times it is at most `whole`.
                if (auto* by = dyn_cast<ConstantInt>(in->getOperand(1)); by && !by->isZero() && by->getValue().getActiveBits() < 31) {
                    const int64_t less = aboveZero(in) ? (int64_t) by->getZExtValue() - 1 : 0;
                    for (const Sum& bound : above(in->getOperand(0))) take(added(bound, number(less), -1), true);
                }
            }
            if (op == Instruction::Add || op == Instruction::Mul || op == Instruction::Shl) {
                auto made = apart(in, 0);
                if (made && *made != part(in)) take(made, false);
            }
            if (auto* least = dyn_cast<IntrinsicInst>(in); least && least->getIntrinsicID() == Intrinsic::umin) {
                take(atMostOf(least->getArgOperand(0), 0), false);
                take(atMostOf(least->getArgOperand(1), 0), false);
            }
            if (auto* pick = dyn_cast<SelectInst>(in)) {
                Known yes, no;
                holds(pick->getCondition(), true, yes, 0);
                holds(pick->getCondition(), false, no, 0);
                Value *a = pick->getTrueValue(), *b = pick->getFalseValue();
                if (atMost(yes.facts, a, b)) take(atMostOf(b, 0), false);
                if (atMost(no.facts, b, a)) take(atMostOf(a, 0), false);
            }
            if (auto* phi = dyn_cast<PHINode>(in)) {
                Loop* loop = li.getLoopFor(phi->getParent());
                if (loop && loop->getHeader() == phi->getParent()) {
                    // A loop's counter, under the bound its loop tests it against, where the analysis agrees.
                    SmallVector<BasicBlock*, 4> exiting;
                    loop->getExitingBlocks(exiting);
                    for (BasicBlock* bb : exiting) {
                        auto* br = dyn_cast<CondBrInst>(bb->getTerminator());
                        auto* cmp = br ? dyn_cast<ICmpInst>(br->getCondition()) : nullptr;
                        if (!cmp) continue;
                        for (unsigned side = 0; side < 2; ++side) {
                            Value* bound = cmp->getOperand(side);
                            if (!loop->isLoopInvariant(bound) || bound->getType() != phi->getType()) continue;
                            if (!se.isSCEVable(phi->getType())) continue;
                            if (!se.isKnownPredicateAt(CmpInst::ICMP_ULT, se.getSCEV(phi), se.getSCEV(bound), at)) continue;
                            take(atMostOf(bound, 0), true);
                        }
                    }
                } else if (phi->getNumIncomingValues() == 2) {
                    // The smaller of two: each way in brings its value only where it is at most the other.
                    for (unsigned k = 0; k < 2; ++k) {
                        Value *mine = phi->getIncomingValue(k), *other = phi->getIncomingValue(1 - k);
                        if (dt.dominates(phi->getParent(), phi->getIncomingBlock(k))) continue;
                        if (atMost(knownOn(phi->getIncomingBlock(k), phi->getParent()).facts, mine, other))
                            take(atMostOf(other, 0), false);
                    }
                }
            }
        }
        bounding.erase(name);
        // Of the bounds that are numbers only the least is worth trying, and it first.
        std::optional<int64_t> least;
        std::vector<Sum> kept;
        for (const Sum& bound : out) {
            const bool isNumber = bound.empty() || (bound.size() == 1 && bound.begin()->first.empty());
            if (!isNumber) { kept.push_back(bound); continue; }
            const int64_t n = bound.empty() ? 0 : bound.begin()->second;
            if (!least || n < *least) least = n;
        }
        if (least) kept.insert(kept.begin(), number(*least));
        return bounded[name] = std::move(kept);
    }

    // Whether `left` is at least zero whatever its parts are: each product taken away is replaced by what it
    // is at most, one part at a time, until nothing is taken away. Which part first matters, so each is tried.
    bool neverBelowZero(const Sum& left) {
        if (std::all_of(left.begin(), left.end(), [](const auto& term) { return term.second >= 0; })) return true;
        if (budget == 0 || !tried.insert(left).second) return false;
        --budget;
        bool moved = false;
        for (auto& [names, n] : left) {
            if (n >= 0) continue;
            // A quotient times its divisor is at most what was divided: `(whole / by) * by` gives way to `whole`.
            for (size_t k = 0; k < names.size(); ++k) {
                auto* quotient = dyn_cast<BinaryOperator>(parts[names[k]]);
                if (!quotient || quotient->getOpcode() != Instruction::UDiv) continue;
                Product rest = names;
                rest.erase(rest.begin() + k);
                int64_t times = n;
                if (auto* by = dyn_cast<ConstantInt>(quotient->getOperand(1))) {
                    if (by->isZero() || by->getValue().getActiveBits() > 31 || n % (int64_t) by->getZExtValue() != 0) continue;
                    times = n / (int64_t) by->getZExtValue();
                } else {
                    auto divisor = numbers.find(same(quotient->getOperand(1)));
                    auto held = divisor == numbers.end() ? rest.end() : std::find(rest.begin(), rest.end(), divisor->second);
                    if (held == rest.end()) continue;
                    rest.erase(held);
                }
                auto whole = atMostOf(quotient->getOperand(0), 0);
                auto swapped = whole ? multiplied(*whole, Sum{{rest, times}}) : std::nullopt;
                auto without = added(left, Sum{{names, n}}, -1);
                auto next = swapped && without ? added(*without, *swapped, 1) : std::nullopt;
                if (!next) continue;
                moved = true;
                if (neverBelowZero(*next)) return true;
            }
            unsigned last = ~0u;
            for (size_t k = 0; k < names.size(); ++k) {
                const unsigned name = names[k];
                if (name == last || stated.count(parts[name])) continue;
                last = name;
                Product rest = names;
                rest.erase(rest.begin() + k);
                for (const Sum& bound : std::vector<Sum>(under(name))) {
                    // name <= bound - 1, the rest is at least zero and n is below it: n * name * rest is at
                    // least n * (bound - 1) * rest.
                    auto most = added(bound, number(1), -1);
                    auto swapped = most ? multiplied(*most, Sum{{rest, n}}) : std::nullopt;
                    auto without = added(left, Sum{{names, n}}, -1);
                    auto next = swapped && without ? added(*without, *swapped, 1) : std::nullopt;
                    if (!next) continue;
                    moved = true;
                    if (neverBelowZero(*next)) return true;
                }
            }
        }
        if (!moved && !stuck) stuck = left;
        return false;
    }
};

ExtentProof::ExtentProof(Function& f, DominatorTree& dt, LoopInfo& li, ScalarEvolution& se)
    : impl(std::make_unique<Impl>(f, dt, li, se)) {}

ExtentProof::~ExtentProof() = default;

bool ExtentProof::shows(Instruction* in, Value* at, uint64_t bytes, Argument* buffer, std::string* why) {
    Impl& my = *impl;
    uint64_t elementBytes = 0;
    auto extent = my.extentOf(buffer, elementBytes);
    if (!extent) return false;
    if (why) *why = "an access of " + std::to_string(bytes) + " bytes of elements of " + std::to_string(elementBytes);
    if (bytes == 0 || bytes % elementBytes != 0) return false;
    my.at = in;
    my.bounded.clear();
    my.bounding.clear();
    my.tried.clear();
    my.stuck.reset();
    my.budget = 20000;
    // The access is whole elements from an index: `buffer + index * elementBytes`, the index a sum of steps.
    if (why) {
        *why = "not whole elements at an index from the buffer's start:";
        raw_string_ostream os(*why);
        Value* step = at;
        for (unsigned k = 0; k < 4 && step; ++k) {
            os << "\n      " << *step;
            auto* gep = dyn_cast<GEPOperator>(step->stripPointerCasts());
            step = gep ? gep->getPointerOperand() : nullptr;
        }
    }
    const DataLayout& dl = my.f.getParent()->getDataLayout();
    Sum index;
    // Each step from the buffer's start, through as many offsets as the address takes.
    for (Value* from = at->stripPointerCasts(); from != buffer;) {
        auto* gep = dyn_cast<GEPOperator>(from);
        if (!gep) return false;
        SmallMapVector<Value*, APInt, 4> steps;
        APInt fixed(64, 0);
        if (dl.getIndexTypeSizeInBits(gep->getType()) != 64 || !gep->collectOffset(dl, 64, steps, fixed)) return false;
        if (fixed.isNegative() || fixed.urem(elementBytes) != 0 || fixed.getActiveBits() > 62) return false;
        auto sum = added(index, number((int64_t) (fixed.getZExtValue() / elementBytes)), 1);
        for (auto& [step, scale] : steps) {
            if (!sum || !step->getType()->isIntegerTy(64) || scale.isNegative() || scale.urem(elementBytes) != 0) return false;
            if (scale.getActiveBits() > 62) return false;
            auto stepped = my.atMostOf(step, 0);
            auto scaled = stepped ? multiplied(*stepped, number((int64_t) (scale.getZExtValue() / elementBytes))) : std::nullopt;
            sum = scaled ? added(*sum, *scaled, 1) : std::nullopt;
        }
        if (!sum) return false;
        index = *sum;
        from = gep->getPointerOperand()->stripPointerCasts();
    }
    if (why) why->clear();
    // Shown when the extent, less the index, less the elements the access takes, is never below zero.
    auto room = added(*extent, index, -1);
    auto left = room ? added(*room, number((int64_t) (bytes / elementBytes)), -1) : std::nullopt;
    const bool shown = left && my.neverBelowZero(*left);
    if (!shown && why) {
        raw_string_ostream os(*why);
        os << "index " << my.said(index) << "; extent " << my.said(*extent);
        if (my.budget == 0) os << "; the search ran out";
        else if (my.stuck) os << "; nothing bounds what is left: " << my.said(*my.stuck);
        // Each part of the index as it is made, and the bounds found for it.
        std::set<unsigned> named;
        for (auto& [names, n] : index)
            for (unsigned name : names)
                if (named.insert(name).second && !my.stated.count(my.parts[name])) {
                    os << "\n      " << *my.parts[name] << "  under";
                    for (const Sum& bound : my.under(name)) os << " [" << my.said(bound) << "]";
                }
    }
    return shown;
}

}
