#include "SpirvFloat64Pairs.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsSPIRV.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"

#include <cmath>
#include <utility>

namespace cajeta {
namespace xpu {
namespace vulkan {

namespace {

using Pair = std::pair<llvm::Value*, llvm::Value*>;

enum class Mem { Ieee, Pairs, Unknown };

// True when `t` is or holds an f64.
bool holdsDouble(llvm::Type* t) {
    if (t->isDoubleTy()) return true;
    if (auto* a = llvm::dyn_cast<llvm::ArrayType>(t)) return holdsDouble(a->getElementType());
    if (auto* v = llvm::dyn_cast<llvm::VectorType>(t)) return holdsDouble(v->getElementType());
    if (auto* s = llvm::dyn_cast<llvm::StructType>(t)) {
        for (llvm::Type* e : s->elements())
            if (holdsDouble(e)) return true;
        return false;
    }
    if (auto* x = llvm::dyn_cast<llvm::TargetExtType>(t)) {
        for (llvm::Type* e : x->type_params())
            if (holdsDouble(e)) return true;
        return false;
    }
    if (auto* fn = llvm::dyn_cast<llvm::FunctionType>(t)) {
        if (holdsDouble(fn->getReturnType())) return true;
        for (llvm::Type* p : fn->params())
            if (holdsDouble(p)) return true;
    }
    return false;
}

// `t` with each f64 replaced by `unit` (8 bytes, so every offset holds); null for a vector of f64.
llvm::Type* mapType(llvm::Type* t, llvm::Type* unit) {
    if (t->isDoubleTy()) return unit;
    if (auto* a = llvm::dyn_cast<llvm::ArrayType>(t)) {
        llvm::Type* e = mapType(a->getElementType(), unit);
        return e ? llvm::ArrayType::get(e, a->getNumElements()) : nullptr;
    }
    if (auto* v = llvm::dyn_cast<llvm::VectorType>(t)) return holdsDouble(v) ? nullptr : t;
    if (auto* s = llvm::dyn_cast<llvm::StructType>(t)) {
        if (!holdsDouble(s)) return t;
        if (!s->isLiteral()) return nullptr;
        llvm::SmallVector<llvm::Type*, 8> es;
        for (llvm::Type* e : s->elements()) {
            llvm::Type* m = mapType(e, unit);
            if (!m) return nullptr;
            es.push_back(m);
        }
        return llvm::StructType::get(t->getContext(), es, s->isPacked());
    }
    return t;
}

std::string describe(const llvm::Value* v) {
    std::string s;
    llvm::raw_string_ostream os(s);
    v->print(os);
    size_t at = s.find_first_not_of(' ');
    return at == std::string::npos ? s : s.substr(at);
}

class PairLowering {
public:
    explicit PairLowering(llvm::Function& f)
        : f_(f), m_(*f.getParent()), ctx_(f.getContext()), b_(ctx_), f32_(llvm::Type::getFloatTy(ctx_)),
          i32_(llvm::Type::getInt32Ty(ctx_)), pairTy_(llvm::FixedVectorType::get(f32_, 2)),
          wordsTy_(llvm::FixedVectorType::get(i32_, 2)) {}

    bool run(std::string& whyNot) {
        inlineAndPromote();
        if (!retypeHandles(whyNot) || !retypeMemory(whyNot)) return false;
        llvm::ReversePostOrderTraversal<llvm::Function*> rpo(&f_);
        llvm::SmallVector<llvm::PHINode*, 16> phis;
        for (llvm::BasicBlock* bb : rpo) {
            llvm::SmallVector<llvm::Instruction*, 32> insts;
            for (llvm::Instruction& i : *bb) insts.push_back(&i);
            for (llvm::Instruction* i : insts)
                if (!lowerOne(i, phis, whyNot)) return false;
        }
        for (llvm::PHINode* p : phis) {
            auto [hi, lo] = pairs_[p];
            for (unsigned k = 0; k < p->getNumIncomingValues(); ++k) {
                Pair in;
                if (!pairOf(p->getIncomingValue(k), in, whyNot)) return false;
                llvm::cast<llvm::PHINode>(hi)->addIncoming(in.first, p->getIncomingBlock(k));
                llvm::cast<llvm::PHINode>(lo)->addIncoming(in.second, p->getIncomingBlock(k));
            }
        }
        for (llvm::Instruction* i : dead_)
            if (!i->getType()->isVoidTy()) i->replaceAllUsesWith(llvm::PoisonValue::get(i->getType()));
        for (auto it = dead_.rbegin(); it != dead_.rend(); ++it) (*it)->eraseFromParent();
        for (llvm::Instruction& i : llvm::instructions(f_)) {
            bool d = holdsDouble(i.getType());
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&i)) d = d || holdsDouble(c->getFunctionType());
            for (llvm::Value* o : i.operands()) d = d || holdsDouble(o->getType());
            if (d) {
                whyNot = "an f64 value remains in `" + describe(&i) + "`";
                return false;
            }
        }
        return true;
    }

private:
    llvm::Function& f_;
    llvm::Module& m_;
    llvm::LLVMContext& ctx_;
    llvm::IRBuilder<> b_;
    llvm::Type* f32_;
    llvm::Type* i32_;
    llvm::FixedVectorType* pairTy_;
    llvm::FixedVectorType* wordsTy_;
    llvm::DenseMap<llvm::Value*, Pair> pairs_;
    llvm::SmallVector<llvm::Instruction*, 64> dead_;

    void inlineAndPromote() {
        for (bool again = true; again;) {
            again = false;
            llvm::SmallVector<llvm::CallInst*, 16> calls;
            for (llvm::Instruction& in : llvm::instructions(f_))
                if (auto* cl = llvm::dyn_cast<llvm::CallInst>(&in))
                    if (llvm::Function* cf = cl->getCalledFunction())
                        if (!cf->isDeclaration() && cf != &f_) calls.push_back(cl);
            for (llvm::CallInst* cl : calls) {
                llvm::InlineFunctionInfo ifi;
                if (llvm::InlineFunction(*cl, ifi).isSuccess()) again = true;
            }
        }
        llvm::SmallVector<llvm::AllocaInst*, 16> allocas;
        for (llvm::Instruction& in : f_.getEntryBlock())
            if (auto* a = llvm::dyn_cast<llvm::AllocaInst>(&in))
                if (llvm::isAllocaPromotable(a)) allocas.push_back(a);
        if (!allocas.empty()) {
            llvm::DominatorTree dt(f_);
            llvm::PromoteMemToReg(allocas, dt);
        }
    }

    // Every storage-buffer handle over f64 becomes one over two-word units, the same binding and stride.
    bool retypeHandles(std::string& whyNot) {
        llvm::SmallVector<llvm::CallInst*, 8> handles;
        for (llvm::Instruction& in : llvm::instructions(f_))
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                if (c->getIntrinsicID() == llvm::Intrinsic::spv_resource_handlefrombinding && holdsDouble(c->getType()))
                    handles.push_back(c);
        for (llvm::CallInst* h : handles) {
            auto* tet = llvm::cast<llvm::TargetExtType>(h->getType());
            llvm::SmallVector<llvm::Type*, 2> params;
            for (llvm::Type* p : tet->type_params()) {
                llvm::Type* q = mapType(p, wordsTy_);
                if (!q) {
                    whyNot = "a buffer of f64 vectors or named structs (`" + describe(h) + "`)";
                    return false;
                }
                params.push_back(q);
            }
            llvm::Type* viewTy = llvm::TargetExtType::get(ctx_, tet->getName(), params, tet->int_params());
            llvm::Function* hfb = llvm::Intrinsic::getOrInsertDeclaration(
                &m_, llvm::Intrinsic::spv_resource_handlefrombinding, {viewTy});
            b_.SetInsertPoint(h);
            llvm::SmallVector<llvm::Value*, 5> args(h->arg_begin(), h->arg_end());
            llvm::CallInst* nh = b_.CreateCall(hfb, args, h->getName() + ".w");
            llvm::SmallVector<llvm::CallInst*, 8> users;
            for (llvm::User* u : h->users()) {
                auto* c = llvm::dyn_cast<llvm::CallInst>(u);
                if (!c || !c->getCalledFunction() || !c->getCalledFunction()->isIntrinsic()) {
                    whyNot = "an f64 buffer handle used by `" + describe(u) + "`";
                    return false;
                }
                users.push_back(c);
            }
            for (llvm::CallInst* c : users) {
                llvm::SmallVector<llvm::Type*, 4> tys;
                if (!llvm::Intrinsic::isSignatureValid(c->getCalledFunction(), tys)) {
                    whyNot = "an f64 buffer handle used by `" + describe(c) + "`";
                    return false;
                }
                for (llvm::Type*& t : tys)
                    if (t == tet) t = viewTy;
                llvm::Function* nf = llvm::Intrinsic::getOrInsertDeclaration(&m_, c->getIntrinsicID(), tys);
                llvm::SmallVector<llvm::Value*, 4> cargs;
                for (llvm::Value* a : c->args()) cargs.push_back(a == h ? (llvm::Value*) nh : a);
                b_.SetInsertPoint(c);
                llvm::CallInst* nc = b_.CreateCall(nf, cargs);
                nc->takeName(c);
                c->replaceAllUsesWith(nc);
                c->eraseFromParent();
            }
            h->eraseFromParent();
        }
        return true;
    }

    Mem memOf(llvm::Value* p, llvm::SmallPtrSetImpl<llvm::Value*>& seen) {
        if (!seen.insert(p).second) return Mem::Unknown;
        if (auto* g = llvm::dyn_cast<llvm::GEPOperator>(p)) return memOf(g->getPointerOperand(), seen);
        if (auto* c = llvm::dyn_cast<llvm::CallInst>(p))
            return c->getIntrinsicID() == llvm::Intrinsic::spv_resource_getpointer ? Mem::Ieee : Mem::Unknown;
        if (llvm::isa<llvm::AllocaInst>(p) || llvm::isa<llvm::GlobalVariable>(p)) return Mem::Pairs;
        if (auto* c = llvm::dyn_cast<llvm::CastInst>(p)) return memOf(c->getOperand(0), seen);
        llvm::SmallVector<llvm::Value*, 4> ins;
        if (auto* ph = llvm::dyn_cast<llvm::PHINode>(p)) ins.append(ph->incoming_values().begin(), ph->incoming_values().end());
        else if (auto* s = llvm::dyn_cast<llvm::SelectInst>(p)) ins = {s->getTrueValue(), s->getFalseValue()};
        else return Mem::Unknown;
        Mem m = Mem::Unknown;
        for (llvm::Value* v : ins) {
            Mem k = memOf(v, seen);
            if (k == Mem::Unknown) continue;
            if (m != Mem::Unknown && k != m) return Mem::Unknown;
            m = k;
        }
        return m;
    }

    Mem memOf(llvm::Value* p) {
        llvm::SmallPtrSet<llvm::Value*, 8> seen;
        return memOf(p, seen);
    }

    // Private and shared f64 storage holds pairs; a GEP over buffer f64 walks two-word units.
    bool retypeMemory(std::string& whyNot) {
        for (llvm::Instruction& in : llvm::instructions(f_)) {
            if (auto* a = llvm::dyn_cast<llvm::AllocaInst>(&in)) {
                if (!holdsDouble(a->getAllocatedType())) continue;
                llvm::Type* t = mapType(a->getAllocatedType(), pairTy_);
                if (!t) { whyNot = "a local of f64 vectors (`" + describe(a) + "`)"; return false; }
                a->setAllocatedType(t);
            } else if (auto* g = llvm::dyn_cast<llvm::GetElementPtrInst>(&in)) {
                if (!holdsDouble(g->getSourceElementType())) continue;
                Mem k = memOf(g->getPointerOperand());
                if (k == Mem::Unknown) { whyNot = "an f64 address of unknown memory (`" + describe(g) + "`)"; return false; }
                llvm::Type* unit = k == Mem::Ieee ? (llvm::Type*) wordsTy_ : (llvm::Type*) pairTy_;
                llvm::Type* s = mapType(g->getSourceElementType(), unit);
                llvm::Type* r = mapType(g->getResultElementType(), unit);
                if (!s || !r) { whyNot = "an f64 vector address (`" + describe(g) + "`)"; return false; }
                g->setSourceElementType(s);
                g->setResultElementType(r);
            }
        }
        llvm::SmallVector<llvm::GlobalVariable*, 4> globals;
        for (llvm::GlobalVariable& g : m_.globals())
            if (holdsDouble(g.getValueType())) globals.push_back(&g);
        for (llvm::GlobalVariable* g : globals) {
            llvm::Type* t = mapType(g->getValueType(), pairTy_);
            if (!t || (g->hasInitializer() && !llvm::isa<llvm::UndefValue>(g->getInitializer())
                       && !g->getInitializer()->isNullValue())) {
                whyNot = "an f64 global (`" + g->getName().str() + "`)";
                return false;
            }
            llvm::Constant* init = !g->hasInitializer() ? nullptr
                : llvm::isa<llvm::PoisonValue>(g->getInitializer()) ? (llvm::Constant*) llvm::PoisonValue::get(t)
                : llvm::isa<llvm::UndefValue>(g->getInitializer()) ? (llvm::Constant*) llvm::UndefValue::get(t)
                : llvm::Constant::getNullValue(t);
            auto* ng = new llvm::GlobalVariable(m_, t, g->isConstant(), g->getLinkage(), init, g->getName() + ".pairs",
                                                g, g->getThreadLocalMode(), g->getAddressSpace());
            ng->setAlignment(g->getAlign());
            g->replaceAllUsesWith(ng);
            g->eraseFromParent();
        }
        return true;
    }

    llvm::Value* fc(float v) { return llvm::ConstantFP::get(f32_, v); }
    llvm::Value* ic(uint32_t v) { return llvm::ConstantInt::get(i32_, v); }
    llvm::Value* add(llvm::Value* a, llvm::Value* c) { return b_.CreateFAdd(a, c); }
    llvm::Value* sub(llvm::Value* a, llvm::Value* c) { return b_.CreateFSub(a, c); }
    llvm::Value* mul(llvm::Value* a, llvm::Value* c) { return b_.CreateFMul(a, c); }
    llvm::Value* call1(llvm::Intrinsic::ID id, llvm::Value* x) { return b_.CreateUnaryIntrinsic(id, x); }

    // Knuth's exact sum: s + e == a + c.
    Pair twoSum(llvm::Value* a, llvm::Value* c) {
        llvm::Value* s = add(a, c);
        llvm::Value* bb = sub(s, a);
        llvm::Value* e = add(sub(a, sub(s, bb)), sub(c, bb));
        return {s, e};
    }
    // Exact when |a| >= |c| or a is 0.
    Pair quickTwoSum(llvm::Value* a, llvm::Value* c) {
        llvm::Value* s = add(a, c);
        return {s, sub(c, sub(s, a))};
    }
    // a split into its top 12 significant bits and an exact remainder.
    Pair split(llvm::Value* a) {
        llvm::Value* hi = b_.CreateBitCast(b_.CreateAnd(b_.CreateBitCast(a, i32_), ic(0xFFFFF000u)), f32_);
        return {hi, sub(a, hi)};
    }
    // Dekker's exact product: p + e == a * c, with no fused step.
    Pair twoProd(llvm::Value* a, llvm::Value* c) {
        llvm::Value* p = mul(a, c);
        auto [ah, al] = split(a);
        auto [ch, cl] = split(c);
        llvm::Value* e = add(add(add(sub(mul(ah, ch), p), mul(ah, cl)), mul(al, ch)), mul(al, cl));
        return {p, e};
    }
    llvm::Value* finite(llvm::Value* x) {
        return b_.CreateFCmpOLT(call1(llvm::Intrinsic::fabs, x), fc(INFINITY));
    }
    // The pair, or (x, 0) where the leading f32 result x is not finite.
    Pair guard(Pair r, llvm::Value* x) {
        llvm::Value* ok = finite(x);
        return {b_.CreateSelect(ok, r.first, x), b_.CreateSelect(ok, r.second, fc(0.0f))};
    }

    Pair pairAdd(Pair a, Pair c) {
        auto [s1, s2] = twoSum(a.first, c.first);
        auto [t1, t2] = twoSum(a.second, c.second);
        s2 = add(s2, t1);
        std::tie(s1, s2) = quickTwoSum(s1, s2);
        s2 = add(s2, t2);
        return guard(quickTwoSum(s1, s2), add(a.first, c.first));
    }
    Pair neg(Pair a) { return {b_.CreateFNeg(a.first), b_.CreateFNeg(a.second)}; }
    Pair pairMul(Pair a, Pair c) {
        auto [p1, p2] = twoProd(a.first, c.first);
        p2 = add(p2, add(mul(a.first, c.second), mul(a.second, c.first)));
        return guard(quickTwoSum(p1, p2), mul(a.first, c.first));
    }
    Pair mulF(Pair a, llvm::Value* q) {
        auto [p1, p2] = twoProd(a.first, q);
        return quickTwoSum(p1, add(p2, mul(a.second, q)));
    }
    Pair addF(Pair a, llvm::Value* q) {
        auto [s1, s2] = twoSum(a.first, q);
        return quickTwoSum(s1, add(s2, a.second));
    }
    Pair pairDiv(Pair a, Pair c) {
        llvm::Value* q1 = b_.CreateFDiv(a.first, c.first);
        Pair r = pairAdd(a, neg(mulF(c, q1)));
        llvm::Value* q2 = b_.CreateFDiv(r.first, c.first);
        r = pairAdd(r, neg(mulF(c, q2)));
        llvm::Value* q3 = b_.CreateFDiv(r.first, c.first);
        Pair q = addF(quickTwoSum(q1, q2), q3);
        return guard(q, q1);
    }
    Pair pairSqrt(Pair a) {
        llvm::Value* s = call1(llvm::Intrinsic::sqrt, a.first);
        llvm::Value* x = b_.CreateFDiv(fc(1.0f), s);
        llvm::Value* half = mul(x, fc(0.5f));
        Pair y = {mul(a.first, x), fc(0.0f)};
        for (int step = 0; step < 2; ++step) {
            Pair d = pairAdd(a, neg(pairMul(y, y)));
            y = addF(y, mul(d.first, half));
        }
        llvm::Value* ok = b_.CreateFCmpOGT(a.first, fc(0.0f));
        return guard({b_.CreateSelect(ok, y.first, s), b_.CreateSelect(ok, y.second, fc(0.0f))}, s);
    }

    llvm::Value* oeq(Pair a, Pair c) {
        return b_.CreateAnd(b_.CreateFCmpOEQ(a.first, c.first), b_.CreateFCmpOEQ(a.second, c.second));
    }
    llvm::Value* olt(Pair a, Pair c, bool orEqual) {
        llvm::Value* tail = orEqual ? b_.CreateFCmpOLE(a.second, c.second) : b_.CreateFCmpOLT(a.second, c.second);
        return b_.CreateOr(b_.CreateFCmpOLT(a.first, c.first),
                           b_.CreateAnd(b_.CreateFCmpOEQ(a.first, c.first), tail));
    }
    llvm::Value* compare(llvm::CmpInst::Predicate p, Pair a, Pair c) {
        using P = llvm::CmpInst::Predicate;
        llvm::Value* ord = b_.CreateFCmpORD(a.first, c.first);
        switch (p) {
            case P::FCMP_FALSE: return b_.getFalse();
            case P::FCMP_TRUE: return b_.getTrue();
            case P::FCMP_OEQ: return oeq(a, c);
            case P::FCMP_ONE: return b_.CreateAnd(ord, b_.CreateNot(oeq(a, c)));
            case P::FCMP_OLT: return olt(a, c, false);
            case P::FCMP_OLE: return olt(a, c, true);
            case P::FCMP_OGT: return olt(c, a, false);
            case P::FCMP_OGE: return olt(c, a, true);
            case P::FCMP_ORD: return ord;
            case P::FCMP_UNO: return b_.CreateNot(ord);
            case P::FCMP_UEQ: return b_.CreateOr(b_.CreateNot(ord), oeq(a, c));
            case P::FCMP_UNE: return b_.CreateNot(oeq(a, c));
            case P::FCMP_ULT: return b_.CreateNot(olt(c, a, true));
            case P::FCMP_ULE: return b_.CreateNot(olt(c, a, false));
            case P::FCMP_UGT: return b_.CreateNot(olt(a, c, true));
            case P::FCMP_UGE: return b_.CreateNot(olt(a, c, false));
            default: return nullptr;
        }
    }

    // x * 2^k for an i32 k anywhere in f64's range, as two in-range power-of-two factors.
    llvm::Value* scale(llvm::Value* x, llvm::Value* k) {
        llvm::Value* k1 = b_.CreateAShr(k, ic(1));
        llvm::Value* k2 = b_.CreateSub(k, k1);
        auto pow2 = [&](llvm::Value* e) {
            llvm::Value* c = b_.CreateSelect(b_.CreateICmpSLT(e, ic((uint32_t) -126)), ic((uint32_t) -126), e);
            c = b_.CreateSelect(b_.CreateICmpSGT(c, ic(127)), ic(127), c);
            return b_.CreateBitCast(b_.CreateShl(b_.CreateAdd(c, ic(127)), ic(23)), f32_);
        };
        return mul(mul(x, pow2(k1)), pow2(k2));
    }

    // The IEEE double in words (w0 low, w1 high) as a pair; out of f32's range it is 0 or inf.
    Pair fromWords(llvm::Value* w0, llvm::Value* w1) {
        llvm::Value* e = b_.CreateAnd(b_.CreateLShr(w1, ic(20)), ic(0x7FF));
        llvm::Value* mh = b_.CreateAnd(w1, ic(0xFFFFF));
        llvm::Value* a = b_.CreateUIToFP(b_.CreateOr(mh, ic(0x100000)), f32_);
        llvm::Value* b1 = b_.CreateUIToFP(b_.CreateLShr(w0, ic(16)), f32_);
        llvm::Value* b0 = b_.CreateUIToFP(b_.CreateAnd(w0, ic(0xFFFF)), f32_);
        llvm::Value* k = b_.CreateSub(e, ic(1043));
        llvm::Value* t1 = scale(a, k);
        llvm::Value* t2 = scale(b1, b_.CreateSub(k, ic(16)));
        llvm::Value* t3 = scale(b0, b_.CreateSub(k, ic(32)));
        auto [s, er] = quickTwoSum(t1, t2);
        auto [hi, lo] = guard(quickTwoSum(s, add(er, t3)), t1);
        llvm::Value* zero = b_.CreateICmpEQ(e, ic(0));
        llvm::Value* special = b_.CreateICmpEQ(e, ic(0x7FF));
        llvm::Value* nan = b_.CreateICmpNE(b_.CreateOr(mh, w0), ic(0));
        llvm::Value* sv = b_.CreateSelect(nan, fc(NAN), fc(INFINITY));
        hi = b_.CreateSelect(zero, fc(0.0f), b_.CreateSelect(special, sv, hi));
        lo = b_.CreateSelect(b_.CreateOr(zero, special), fc(0.0f), lo);
        llvm::Value* neg = b_.CreateICmpSLT(w1, ic(0));
        return {b_.CreateSelect(neg, b_.CreateFNeg(hi), hi), b_.CreateSelect(neg, b_.CreateFNeg(lo), lo)};
    }

    // The pair as the nearest IEEE double's words {w0, w1}, rounding lo to the double's last bit.
    std::pair<llvm::Value*, llvm::Value*> toWords(Pair p) {
        llvm::Value* bits = b_.CreateBitCast(p.first, i32_);
        llvm::Value* sign = b_.CreateAnd(bits, ic(0x80000000u));
        llvm::Value* negp = b_.CreateICmpNE(sign, ic(0));
        llvm::Value* al = b_.CreateSelect(negp, b_.CreateFNeg(p.second), p.second);
        llvm::Value* eb = b_.CreateAnd(b_.CreateLShr(bits, ic(23)), ic(0xFF));
        llvm::Value* h = b_.CreateOr(b_.CreateAnd(bits, ic(0x7FFFFF)), ic(0x800000));
        llvm::Value* lf = call1(llvm::Intrinsic::roundeven, scale(al, b_.CreateSub(ic(179), eb)));
        llvm::Value* l = b_.CreateFPToSI(lf, i32_);
        llvm::Value* nlo = b_.CreateShl(b_.CreateAnd(h, ic(7)), ic(29));
        llvm::Value* nhi = b_.CreateLShr(h, ic(3));
        llvm::Value* slo = b_.CreateAdd(nlo, l);
        llvm::Value* carry = b_.CreateZExt(b_.CreateICmpULT(slo, nlo), i32_);
        llvm::Value* shi = b_.CreateAdd(b_.CreateAdd(nhi, b_.CreateAShr(l, ic(31))), carry);
        llvm::Value* e = b_.CreateAdd(eb, ic(896));
        llvm::Value* low = b_.CreateICmpULT(shi, ic(0x100000));
        llvm::Value* lshi = b_.CreateOr(b_.CreateShl(shi, ic(1)), b_.CreateLShr(slo, ic(31)));
        shi = b_.CreateSelect(low, lshi, shi);
        slo = b_.CreateSelect(low, b_.CreateShl(slo, ic(1)), slo);
        e = b_.CreateSelect(low, b_.CreateSub(e, ic(1)), e);
        llvm::Value* high = b_.CreateICmpUGE(shi, ic(0x200000));
        llvm::Value* rslo = b_.CreateOr(b_.CreateLShr(slo, ic(1)), b_.CreateShl(shi, ic(31)));
        slo = b_.CreateSelect(high, rslo, slo);
        shi = b_.CreateSelect(high, b_.CreateLShr(shi, ic(1)), shi);
        e = b_.CreateSelect(high, b_.CreateAdd(e, ic(1)), e);
        llvm::Value* w1 = b_.CreateOr(b_.CreateOr(sign, b_.CreateShl(e, ic(20))), b_.CreateAnd(shi, ic(0xFFFFF)));
        llvm::Value* w0 = slo;
        llvm::Value* zero = b_.CreateICmpEQ(eb, ic(0));
        llvm::Value* special = b_.CreateICmpEQ(eb, ic(0xFF));
        llvm::Value* nan = b_.CreateICmpNE(b_.CreateAnd(bits, ic(0x7FFFFF)), ic(0));
        llvm::Value* sw1 = b_.CreateSelect(nan, ic(0x7FF80000u), b_.CreateOr(sign, ic(0x7FF00000u)));
        w1 = b_.CreateSelect(zero, sign, b_.CreateSelect(special, sw1, w1));
        w0 = b_.CreateSelect(b_.CreateOr(zero, special), ic(0), w0);
        return {w0, w1};
    }

    // A signed or unsigned i32 as an exact pair.
    Pair fromI32(llvm::Value* i, bool isSigned) {
        llvm::Value* top = b_.CreateAnd(i, ic(0xFFFFFF00u));
        llvm::Value* hi = isSigned ? b_.CreateSIToFP(top, f32_) : b_.CreateUIToFP(top, f32_);
        llvm::Value* lo = b_.CreateUIToFP(b_.CreateAnd(i, ic(0xFF)), f32_);
        return twoSum(hi, lo);
    }

    bool fromInt(llvm::Value* v, bool isSigned, Pair& out, std::string& whyNot) {
        unsigned w = v->getType()->getIntegerBitWidth();
        if (w < 32) v = isSigned ? b_.CreateSExt(v, i32_) : b_.CreateZExt(v, i32_);
        if (w <= 32) { out = fromI32(v, isSigned); return true; }
        if (w != 64) { whyNot = "an i" + std::to_string(w) + " to f64 conversion"; return false; }
        llvm::Value* hiw = b_.CreateTrunc(isSigned ? b_.CreateAShr(v, 32) : b_.CreateLShr(v, 32), i32_);
        Pair h = fromI32(hiw, isSigned);
        h = {mul(h.first, fc(4294967296.0f)), mul(h.second, fc(4294967296.0f))};
        out = pairAdd(h, fromI32(b_.CreateTrunc(v, i32_), false));
        return true;
    }

    // Toward zero, as fptosi/fptoui of the double the pair holds.
    llvm::Value* toInt(Pair p, llvm::Type* ty, bool isSigned) {
        auto cvt = [&](llvm::Value* x) { return isSigned ? b_.CreateFPToSI(x, ty) : b_.CreateFPToUI(x, ty); };
        llvm::Value* th = call1(llvm::Intrinsic::trunc, p.first);
        llvm::Value* whole = b_.CreateFCmpOEQ(th, p.first);
        llvm::Value* pos = b_.CreateFCmpOGT(p.first, fc(0.0f));
        llvm::Value* adj = b_.CreateSelect(pos, call1(llvm::Intrinsic::floor, p.second),
                                           call1(llvm::Intrinsic::ceil, p.second));
        llvm::Value* exact = b_.CreateAdd(cvt(p.first), b_.CreateFPToSI(adj, ty));
        return b_.CreateSelect(whole, exact, cvt(th));
    }

    // floor (down) or ceil of the pair.
    Pair round(Pair p, bool down) {
        llvm::Intrinsic::ID id = down ? llvm::Intrinsic::floor : llvm::Intrinsic::ceil;
        llvm::Value* rh = call1(id, p.first);
        Pair whole = quickTwoSum(p.first, call1(id, p.second));
        llvm::Value* same = b_.CreateFCmpOEQ(rh, p.first);
        return {b_.CreateSelect(same, whole.first, rh), b_.CreateSelect(same, whole.second, fc(0.0f))};
    }

    bool pairOf(llvm::Value* v, Pair& out, std::string& whyNot) {
        if (auto* c = llvm::dyn_cast<llvm::ConstantFP>(v)) {
            double d = c->getValueAPF().convertToDouble();
            float hi = (float) d;
            float lo = std::isfinite(hi) ? (float) (d - (double) hi) : 0.0f;
            out = {llvm::ConstantFP::get(f32_, hi), llvm::ConstantFP::get(f32_, lo)};
            return true;
        }
        if (llvm::isa<llvm::PoisonValue>(v)) {
            out = {llvm::PoisonValue::get(f32_), llvm::PoisonValue::get(f32_)};
            return true;
        }
        if (llvm::isa<llvm::UndefValue>(v)) {
            out = {llvm::UndefValue::get(f32_), llvm::UndefValue::get(f32_)};
            return true;
        }
        auto it = pairs_.find(v);
        if (it == pairs_.end()) {
            whyNot = "an f64 value it cannot follow (`" + describe(v) + "`)";
            return false;
        }
        out = it->second;
        return true;
    }

    bool lowerOne(llvm::Instruction* i, llvm::SmallVectorImpl<llvm::PHINode*>& phis, std::string& whyNot) {
        bool touches = holdsDouble(i->getType());
        for (llvm::Value* o : i->operands()) touches = touches || holdsDouble(o->getType());
        if (!touches) return true;
        b_.SetInsertPoint(i);
        b_.clearFastMathFlags();
        auto done = [&](Pair p) { pairs_[i] = p; dead_.push_back(i); return true; };
        auto lacks = [&](const std::string& what) {
            whyNot = "the f32-pair rung has no form of " + what + " (`" + describe(i) + "`)";
            return false;
        };
        if (i->getType()->isVectorTy() || i->getType()->isAggregateType()) return lacks("an f64 vector or aggregate");
        Pair a, c;
        switch (i->getOpcode()) {
            case llvm::Instruction::PHI: {
                auto* p = llvm::cast<llvm::PHINode>(i);
                phis.push_back(p);
                return done({b_.CreatePHI(f32_, p->getNumIncomingValues(), p->getName() + ".hi"),
                             b_.CreatePHI(f32_, p->getNumIncomingValues(), p->getName() + ".lo")});
            }
            case llvm::Instruction::Select: {
                auto* s = llvm::cast<llvm::SelectInst>(i);
                if (!pairOf(s->getTrueValue(), a, whyNot) || !pairOf(s->getFalseValue(), c, whyNot)) return false;
                return done({b_.CreateSelect(s->getCondition(), a.first, c.first),
                             b_.CreateSelect(s->getCondition(), a.second, c.second)});
            }
            case llvm::Instruction::Freeze:
                if (!pairOf(i->getOperand(0), a, whyNot)) return false;
                return done({b_.CreateFreeze(a.first), b_.CreateFreeze(a.second)});
            case llvm::Instruction::FNeg:
                if (!pairOf(i->getOperand(0), a, whyNot)) return false;
                return done(neg(a));
            case llvm::Instruction::FAdd:
            case llvm::Instruction::FSub:
            case llvm::Instruction::FMul:
            case llvm::Instruction::FDiv:
                if (!pairOf(i->getOperand(0), a, whyNot) || !pairOf(i->getOperand(1), c, whyNot)) return false;
                switch (i->getOpcode()) {
                    case llvm::Instruction::FAdd: return done(pairAdd(a, c));
                    case llvm::Instruction::FSub: return done(pairAdd(a, neg(c)));
                    case llvm::Instruction::FMul: return done(pairMul(a, c));
                    default: return done(pairDiv(a, c));
                }
            case llvm::Instruction::FCmp: {
                if (!pairOf(i->getOperand(0), a, whyNot) || !pairOf(i->getOperand(1), c, whyNot)) return false;
                llvm::Value* r = compare(llvm::cast<llvm::FCmpInst>(i)->getPredicate(), a, c);
                if (!r) return lacks("this comparison");
                i->replaceAllUsesWith(r);
                dead_.push_back(i);
                return true;
            }
            case llvm::Instruction::SIToFP:
            case llvm::Instruction::UIToFP:
                if (!fromInt(i->getOperand(0), i->getOpcode() == llvm::Instruction::SIToFP, a, whyNot)) return false;
                return done(a);
            case llvm::Instruction::FPToSI:
            case llvm::Instruction::FPToUI: {
                if (!pairOf(i->getOperand(0), a, whyNot)) return false;
                llvm::Value* r = toInt(a, i->getType(), i->getOpcode() == llvm::Instruction::FPToSI);
                i->replaceAllUsesWith(r);
                dead_.push_back(i);
                return true;
            }
            case llvm::Instruction::FPExt: {
                llvm::Value* x = i->getOperand(0);
                if (!x->getType()->isFloatTy()) x = b_.CreateFPExt(x, f32_);
                return done({x, fc(0.0f)});
            }
            case llvm::Instruction::FPTrunc: {
                if (!pairOf(i->getOperand(0), a, whyNot)) return false;
                llvm::Value* r = add(a.first, a.second);
                if (!i->getType()->isFloatTy()) r = b_.CreateFPTrunc(r, i->getType());
                i->replaceAllUsesWith(r);
                dead_.push_back(i);
                return true;
            }
            case llvm::Instruction::BitCast: {
                if (i->getType()->isDoubleTy() && i->getOperand(0)->getType()->isIntegerTy(64)) {
                    llvm::Value* v = i->getOperand(0);
                    return done(fromWords(b_.CreateTrunc(v, i32_), b_.CreateTrunc(b_.CreateLShr(v, 32), i32_)));
                }
                if (i->getType()->isIntegerTy(64)) {
                    if (!pairOf(i->getOperand(0), a, whyNot)) return false;
                    auto [w0, w1] = toWords(a);
                    llvm::Type* i64 = i->getType();
                    llvm::Value* r = b_.CreateOr(b_.CreateZExt(w0, i64), b_.CreateShl(b_.CreateZExt(w1, i64), 32));
                    i->replaceAllUsesWith(r);
                    dead_.push_back(i);
                    return true;
                }
                return lacks("this bit cast");
            }
            case llvm::Instruction::Load: {
                auto* ld = llvm::cast<llvm::LoadInst>(i);
                Mem k = memOf(ld->getPointerOperand());
                if (k == Mem::Ieee) {
                    llvm::LoadInst* w = b_.CreateLoad(wordsTy_, ld->getPointerOperand(), ld->getName() + ".w");
                    w->setAlignment(ld->getAlign());
                    w->setVolatile(ld->isVolatile());
                    return done(fromWords(b_.CreateExtractElement(w, (uint64_t) 0),
                                          b_.CreateExtractElement(w, (uint64_t) 1)));
                }
                if (k == Mem::Pairs) {
                    llvm::LoadInst* w = b_.CreateLoad(pairTy_, ld->getPointerOperand(), ld->getName() + ".p");
                    w->setAlignment(ld->getAlign());
                    w->setVolatile(ld->isVolatile());
                    return done({b_.CreateExtractElement(w, (uint64_t) 0), b_.CreateExtractElement(w, (uint64_t) 1)});
                }
                return lacks("a load from memory it cannot trace");
            }
            case llvm::Instruction::Store: {
                auto* st = llvm::cast<llvm::StoreInst>(i);
                if (!pairOf(st->getValueOperand(), a, whyNot)) return false;
                Mem k = memOf(st->getPointerOperand());
                llvm::Value* v;
                if (k == Mem::Ieee) {
                    auto [w0, w1] = toWords(a);
                    v = b_.CreateInsertElement(b_.CreateInsertElement(llvm::PoisonValue::get(wordsTy_), w0, (uint64_t) 0),
                                               w1, (uint64_t) 1);
                } else if (k == Mem::Pairs) {
                    v = b_.CreateInsertElement(b_.CreateInsertElement(llvm::PoisonValue::get(pairTy_), a.first, (uint64_t) 0),
                                               a.second, (uint64_t) 1);
                } else {
                    return lacks("a store to memory it cannot trace");
                }
                llvm::StoreInst* ns = b_.CreateStore(v, st->getPointerOperand(), st->isVolatile());
                ns->setAlignment(st->getAlign());
                dead_.push_back(i);
                return true;
            }
            case llvm::Instruction::Call: {
                auto* cl = llvm::cast<llvm::CallInst>(i);
                llvm::Function* callee = cl->getCalledFunction();
                if (!callee || !callee->isIntrinsic()) return lacks("a call");
                llvm::SmallVector<Pair, 3> args;
                for (llvm::Value* v : cl->args()) {
                    if (!v->getType()->isDoubleTy()) continue;
                    Pair p;
                    if (!pairOf(v, p, whyNot)) return false;
                    args.push_back(p);
                }
                switch (cl->getIntrinsicID()) {
                    case llvm::Intrinsic::sqrt: return done(pairSqrt(args[0]));
                    case llvm::Intrinsic::fabs: {
                        llvm::Value* n = b_.CreateFCmpOLT(args[0].first, fc(0.0f));
                        Pair m = neg(args[0]);
                        return done({b_.CreateSelect(n, m.first, args[0].first),
                                     b_.CreateSelect(n, m.second, args[0].second)});
                    }
                    case llvm::Intrinsic::fma:
                    case llvm::Intrinsic::fmuladd: return done(pairAdd(pairMul(args[0], args[1]), args[2]));
                    case llvm::Intrinsic::minnum:
                    case llvm::Intrinsic::maxnum: {
                        bool mn = cl->getIntrinsicID() == llvm::Intrinsic::minnum;
                        llvm::Value* pickA = b_.CreateOr(mn ? olt(args[0], args[1], false) : olt(args[1], args[0], false),
                                                         b_.CreateFCmpUNO(args[1].first, args[1].first));
                        return done({b_.CreateSelect(pickA, args[0].first, args[1].first),
                                     b_.CreateSelect(pickA, args[0].second, args[1].second)});
                    }
                    case llvm::Intrinsic::floor: return done(round(args[0], true));
                    case llvm::Intrinsic::ceil: return done(round(args[0], false));
                    case llvm::Intrinsic::trunc: {
                        Pair d = round(args[0], true), u = round(args[0], false);
                        llvm::Value* pos = b_.CreateFCmpOGE(args[0].first, fc(0.0f));
                        return done({b_.CreateSelect(pos, d.first, u.first), b_.CreateSelect(pos, d.second, u.second)});
                    }
                    case llvm::Intrinsic::copysign: {
                        llvm::Value* flip = b_.CreateICmpNE(
                            b_.CreateAnd(b_.CreateXor(b_.CreateBitCast(args[0].first, i32_),
                                                      b_.CreateBitCast(args[1].first, i32_)), ic(0x80000000u)), ic(0));
                        Pair m = neg(args[0]);
                        return done({b_.CreateSelect(flip, m.first, args[0].first),
                                     b_.CreateSelect(flip, m.second, args[0].second)});
                    }
                    default: return lacks(callee->getName().str());
                }
            }
            default:
                return lacks(i->getOpcodeName());
        }
    }
};

} // namespace

bool lowerFloat64ToPairs(llvm::Function& f, std::string& whyNot) {
    PairLowering p(f);
    return p.run(whyNot);
}

} // namespace vulkan
} // namespace xpu
} // namespace cajeta
