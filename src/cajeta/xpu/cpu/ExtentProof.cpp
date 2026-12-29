#include "ExtentProof.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/PatternMatch.h"

#include <algorithm>
#include <map>
#include <optional>
#include <vector>

using namespace llvm;

namespace cajeta::xpu::cpu {

namespace {

    // A sum of products of values, each product with a whole number. The values are taken as the unsigned
    // numbers they hold. `nullopt` wherever a number would leave 64 bits.
    using Product = std::vector<Value*>;
    using Sum = std::map<Product, int64_t>;

    std::optional<int64_t> times(int64_t a, int64_t b) {
        int64_t out = 0;
        if (__builtin_mul_overflow(a, b, &out)) return std::nullopt;
        return out;
    }

    std::optional<Sum> added(Sum a, const Sum& b, int64_t sign) {
        for (auto& [names, n] : b) {
            auto scaled = times(n, sign);
            int64_t out = 0;
            if (!scaled || __builtin_add_overflow(a[names], *scaled, &out)) return std::nullopt;
            a[names] = out;
        }
        for (auto it = a.begin(); it != a.end();) it = it->second == 0 ? a.erase(it) : std::next(it);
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
        for (auto it = out.begin(); it != out.end();) it = it->second == 0 ? out.erase(it) : std::next(it);
        return out;
    }

    Sum number(int64_t n) { return n ? Sum{{{}, n}} : Sum{}; }

    // `a` divided by the value `by`, when every product of it holds `by`.
    std::optional<Sum> dividedBy(const Sum& a, Value* by) {
        Sum out;
        for (auto& [names, n] : a) {
            auto at = std::find(names.begin(), names.end(), by);
            if (at == names.end()) return std::nullopt;
            Product rest = names;
            rest.erase(rest.begin() + (at - names.begin()));
            out[rest] = n;
        }
        return out;
    }

    // One thing a test on the way to an access says: `left pred right`.
    struct Fact { CmpInst::Predicate pred; Value* left; Value* right; };

}

struct ExtentProof::Impl {
    Function& f;
    DominatorTree& dt;
    LoopInfo& li;
    ScalarEvolution& se;
    std::map<const BasicBlock*, std::vector<Fact>> known;
    // The arguments the extent in hand names.
    SmallPtrSet<Value*, 8> stated;

    Impl(Function& f, DominatorTree& dt, LoopInfo& li, ScalarEvolution& se) : f(f), dt(dt), li(li), se(se) {}

    // A size: a whole-number argument, the same for every item of a launch, taken as the unsigned number it holds.
    static bool isSize(const Value* v) { return isa<Argument>(v) && v->getType()->isIntegerTy(); }

    // What `buffer` states, in elements, as a sum of products of the function's arguments; none when it
    // states nothing or names a signed argument, whose number the proof could not take as it reads.
    std::optional<Sum> extentOf(Argument* buffer, uint64_t& elementBytes) {
        const std::string key = "cajeta.xpu.extent." + std::to_string(buffer->getArgNo());
        if (!f.hasFnAttribute(key)) return std::nullopt;
        auto [each, sum] = f.getFnAttribute(key).getValueAsString().split(':');
        if (each.getAsInteger(10, elementBytes)) return std::nullopt;
        SmallVector<StringRef, 8> terms;
        sum.split(terms, ';', -1, /*KeepEmpty=*/false);
        Sum out;
        for (StringRef term : terms) {
            SmallVector<StringRef, 8> parts;
            term.split(parts, ',');
            int64_t factor = 0;
            if (parts.empty() || parts[0].getAsInteger(10, factor)) return std::nullopt;
            Product names;
            for (size_t k = 1; k < parts.size(); ++k) {
                unsigned from = 0;
                if (!parts[k].ends_with("u") || parts[k].drop_back(1).getAsInteger(10, from) || from >= f.arg_size())
                    return std::nullopt;
                names.push_back(f.getArg(from));
            }
            std::sort(names.begin(), names.end());
            out[names] = factor;
        }
        return out;
    }

    // What holds on entry to `bb`: the tests of the branches it can only be reached through.
    const std::vector<Fact>& factsAt(const BasicBlock* bb) {
        auto [it, fresh] = known.try_emplace(bb);
        if (!fresh) return it->second;
        std::vector<Fact>& out = it->second;
        for (auto* node = dt.getNode(bb); node && node->getIDom(); node = node->getIDom()) {
            BasicBlock* above = node->getIDom()->getBlock();
            auto* br = dyn_cast<CondBrInst>(above->getTerminator());
            if (!br || br->getSuccessor(0) == br->getSuccessor(1)) continue;
            for (unsigned side = 0; side < 2; ++side)
                if (dt.dominates(BasicBlockEdge(above, br->getSuccessor(side)), bb)) holds(br->getCondition(), side == 0, out, 0);
        }
        return out;
    }

    void holds(Value* cond, bool truth, std::vector<Fact>& out, unsigned depth) {
        using namespace PatternMatch;
        Value *a, *b;
        if (depth > 8) return;
        if (match(cond, m_Not(m_Value(a)))) return holds(a, !truth, out, depth + 1);
        if (truth ? match(cond, m_LogicalAnd(m_Value(a), m_Value(b))) : match(cond, m_LogicalOr(m_Value(a), m_Value(b)))) {
            holds(a, truth, out, depth + 1);
            holds(b, truth, out, depth + 1);
            return;
        }
        if (auto* cmp = dyn_cast<ICmpInst>(cond))
            out.push_back({truth ? cmp->getPredicate() : cmp->getInversePredicate(), cmp->getOperand(0), cmp->getOperand(1)});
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
            const std::vector<Fact> there = factsAt(phi->getIncomingBlock(only));
            out.insert(out.end(), there.begin(), there.end());
            holds(phi->getIncomingValue(only), truth, out, depth + 1);
        }
    }

    // `v` as a sum of products that is at least the unsigned number `v` holds: sums, products, shifts and
    // widenings of unsigned numbers are taken apart, down to what a test on the way to `at` speaks of.
    std::optional<Sum> atMost(Value* v, Instruction* at, unsigned depth) {
        if (auto* c = dyn_cast<ConstantInt>(v)) {
            if (c->getValue().getActiveBits() > 62) return std::nullopt;
            return number((int64_t) c->getZExtValue());
        }
        auto* in = dyn_cast<Instruction>(v);
        if (in && depth < 32 && !isTested(v, at)) {
            if (isa<ZExtInst>(in) || isa<TruncInst>(in) || isa<FreezeInst>(in)) return atMost(in->getOperand(0), at, depth + 1);
            if (in->getOpcode() == Instruction::Add || in->getOpcode() == Instruction::Mul) {
                auto a = atMost(in->getOperand(0), at, depth + 1), b = atMost(in->getOperand(1), at, depth + 1);
                if (!a || !b) return std::nullopt;
                return in->getOpcode() == Instruction::Add ? added(*a, *b, 1) : multiplied(*a, *b);
            }
            if (in->getOpcode() == Instruction::Shl)
                if (auto* by = dyn_cast<ConstantInt>(in->getOperand(1)); by && by->getValue().ult(30)) {
                    auto a = atMost(in->getOperand(0), at, depth + 1);
                    return a ? multiplied(*a, number(int64_t(1) << by->getZExtValue())) : std::nullopt;
                }
        }
        return Sum{{{v}, 1}};
    }

    // Whether a test on the way to `at` puts `v` under or at something.
    bool isTested(Value* v, Instruction* at) {
        for (const Fact& fact : factsAt(at->getParent())) {
            const bool left = fact.left == v, right = fact.right == v;
            if (!left && !right) continue;
            const CmpInst::Predicate pred = left ? fact.pred : CmpInst::getSwappedPredicate(fact.pred);
            if (pred == CmpInst::ICMP_ULT || pred == CmpInst::ICMP_ULE || pred == CmpInst::ICMP_SLT || pred == CmpInst::ICMP_SLE)
                return true;
        }
        return false;
    }

    // Whether `v`, read as a signed number, is tested at least zero on the way to `at`.
    bool testedNotNegative(Value* v, Instruction* at) {
        for (const Fact& fact : factsAt(at->getParent())) {
            auto* c = dyn_cast<ConstantInt>(fact.right);
            if (fact.left != v || !c) continue;
            if (fact.pred == CmpInst::ICMP_SGE && c->isZero()) return true;
            if (fact.pred == CmpInst::ICMP_SGT && c->isMinusOne()) return true;
        }
        return false;
    }

    // A sum of products of sizes that `part` is under on the way to `at`: from a test, a loop's bound, a
    // remainder or a division. None when nothing says.
    std::optional<Sum> under(Value* part, Instruction* at, unsigned depth) {
        if (depth > 12) return std::nullopt;
        // A test `part < bound`, unsigned, or signed with `part` tested at least zero as well: the bound is
        // then above zero, and both read the same either way.
        for (const Fact& fact : factsAt(at->getParent())) {
            CmpInst::Predicate pred = fact.pred;
            Value *left = fact.left, *right = fact.right;
            if (right == part) { std::swap(left, right); pred = CmpInst::getSwappedPredicate(pred); }
            if (left != part) continue;
            const bool strict = pred == CmpInst::ICMP_ULT || pred == CmpInst::ICMP_SLT;
            if (!strict && pred != CmpInst::ICMP_ULE && pred != CmpInst::ICMP_SLE) continue;
            if (CmpInst::isSigned(pred) && !testedNotNegative(part, at)) continue;
            auto bound = most(right, at, depth + 1);
            if (!bound) continue;
            return strict ? bound : added(*bound, number(1), 1);
        }
        auto* in = dyn_cast<Instruction>(part);
        if (!in) return std::nullopt;
        // A signed number widened, tested at least zero: the same number as before it was widened.
        if (isa<SExtInst>(in) && testedNotNegative(in->getOperand(0), at)) return under(in->getOperand(0), at, depth + 1);
        if (in->getOpcode() == Instruction::URem) return most(in->getOperand(1), at, depth + 1);
        // `whole / by` is under `bound / by` where `whole` is under `bound` and `by` is one of its sizes.
        if (in->getOpcode() == Instruction::UDiv && isSize(in->getOperand(1))) {
            auto whole = most(in->getOperand(0), at, depth + 1);
            auto bound = whole ? added(*whole, number(1), 1) : std::nullopt;
            return bound ? dividedBy(*bound, in->getOperand(1)) : std::nullopt;
        }
        // A loop's counter, under the bound its loop tests it against, where the analysis agrees.
        if (auto* phi = dyn_cast<PHINode>(in))
            if (Loop* loop = li.getLoopFor(phi->getParent()); loop && loop->getHeader() == phi->getParent()) {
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
                        if (auto out = most(bound, at, depth + 1)) return out;
                    }
                }
            }
        return std::nullopt;
    }

    // The most `v` can be on the way to `at`, in sizes alone: each part of it at one under what it is under.
    std::optional<Sum> most(Value* v, Instruction* at, unsigned depth) {
        auto whole = atMost(v, at, 0);
        if (!whole) return std::nullopt;
        Sum out;
        for (auto& [names, n] : *whole) {
            Sum product = number(n);
            for (Value* name : names) {
                // One of the extent's own names stands as itself. Anything else is taken at the most a test
                // allows it, and an argument no test speaks of stands as itself too.
                std::optional<Sum> factor;
                if (stated.count(name)) {
                    factor = Sum{{{name}, 1}};
                } else if (auto bound = under(name, at, depth + 1)) {
                    factor = added(*bound, number(1), -1);
                } else if (isSize(name)) {
                    factor = Sum{{{name}, 1}};
                }
                auto next = factor ? multiplied(product, *factor) : std::nullopt;
                if (!next) return std::nullopt;
                product = *next;
            }
            auto sum = added(out, product, 1);
            if (!sum) return std::nullopt;
            out = *sum;
        }
        return out;
    }
};

ExtentProof::ExtentProof(Function& f, DominatorTree& dt, LoopInfo& li, ScalarEvolution& se)
    : impl(std::make_unique<Impl>(f, dt, li, se)) {}

ExtentProof::~ExtentProof() = default;

bool ExtentProof::shows(Instruction* in, Value* at, uint64_t bytes, Argument* buffer) {
    uint64_t elementBytes = 0;
    auto extent = impl->extentOf(buffer, elementBytes);
    if (!extent || bytes != elementBytes) return false;
    // The access is one element at an index: `buffer + index * elementBytes`.
    const DataLayout& dl = impl->f.getParent()->getDataLayout();
    auto* gep = dyn_cast<GEPOperator>(at);
    if (!gep || gep->getPointerOperand()->stripPointerCasts() != buffer) return false;
    SmallMapVector<Value*, APInt, 4> steps;
    APInt fixed(64, 0);
    if (dl.getIndexTypeSizeInBits(gep->getType()) != 64 || !gep->collectOffset(dl, 64, steps, fixed)) return false;
    if (!fixed.isZero() || steps.size() != 1 || steps.begin()->second != elementBytes) return false;
    if (!steps.begin()->first->getType()->isIntegerTy(64)) return false;
    impl->stated.clear();
    for (auto& [names, n] : *extent)
        for (Value* name : names) impl->stated.insert(name);
    auto most = impl->most(steps.begin()->first, in, 0);
    if (!most) return false;
    // Under the extent whatever the sizes: the extent less one less the most is no product taken away.
    auto room = added(*extent, number(1), -1);
    auto left = room ? added(*room, *most, -1) : std::nullopt;
    if (!left) return false;
    return std::all_of(left->begin(), left->end(), [](const auto& term) { return term.second >= 0; });
}

}
