// SPIR-V backend — see header.

#include "SpirvBackend.h"
#include "../lowering/AlignmentProof.h"
#include "cajeta/xpu/core/CodegenGuard.h"

#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/CFG.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/ReplaceConstant.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Transforms/IPO/AlwaysInliner.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/IntrinsicsSPIRV.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/StructurizeCFG.h"
#include "llvm/Transforms/Utils/FixIrreducible.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/Mem2Reg.h"
#include "llvm/Transforms/Utils/UnifyFunctionExitNodes.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <functional>
#include <cstring>
#include <map>
#include <set>
#include <mutex>
#include <vector>

namespace cajeta {
namespace xpu {
namespace vulkan {

namespace {

// Enables the SPIR-V extensions cajeta emits. The in-tree backend gates extension
// opcodes behind the `spirv-ext` cl::opt, and in-process emission has no command line,
// so the registered option is driven directly.
void enableSpirvExtensions() {
    // An explicit allowlist, not "khr" or "all", so only tested extensions are enabled;
    // vulkan_memory_model rides with cooperative_matrix because spirv-val demands it.
    static const char* kExtensions =
        "+SPV_KHR_ray_query,+SPV_KHR_cooperative_matrix,"
        "+SPV_KHR_vulkan_memory_model,+SPV_KHR_bfloat16,"
        "+SPV_KHR_integer_dot_product,+SPV_EXT_shader_atomic_float_add,"
        "+SPV_EXT_shader_atomic_float_min_max,+SPV_KHR_shader_clock,"
        "+SPV_KHR_maximal_reconvergence,+SPV_KHR_subgroup_rotate,"
        "+SPV_KHR_quad_control";
    auto& opts = llvm::cl::getRegisteredOptions();
    auto it = opts.find("spirv-ext");
    if (it != opts.end())
        it->second->addOccurrence(0, "spirv-ext", kExtensions);
}

void ensureTargetsInitialized() {
    static std::once_flag once;
    std::call_once(once, [] {
        llvm::InitializeAllTargets();
        llvm::InitializeAllTargetMCs();
        llvm::InitializeAllAsmPrinters();
        llvm::InitializeAllAsmParsers();
        enableSpirvExtensions();
    });
}

// The driver's OpFConvert to bfloat16 truncates (RADV gfx1151, 2026-11-07) where every
// other backend and the host round to nearest even, so a narrowing to bf16 becomes the
// integer form of that rounding: a float32 or integer source is widened to float32 first.
void expandBf16Narrowing(llvm::Module& m) {
    auto toBf16 = [](llvm::Type* t) {
        return t->isBFloatTy() || (t->isVectorTy() && t->getScalarType()->isBFloatTy());
    };
    llvm::SmallVector<llvm::CastInst*, 8> casts;
    for (auto& f : m)
        for (auto& bb : f)
            for (auto& inst : bb)
                if (auto* ci = llvm::dyn_cast<llvm::CastInst>(&inst))
                    if (toBf16(ci->getType())
                        && (ci->getOpcode() == llvm::Instruction::FPTrunc
                            || ci->getOpcode() == llvm::Instruction::UIToFP
                            || ci->getOpcode() == llvm::Instruction::SIToFP))
                        casts.push_back(ci);
    for (llvm::CastInst* ci : casts) {
        llvm::IRBuilder<> b(ci);
        llvm::Type* bfTy = ci->getType();
        llvm::Type* fTy = bfTy->getWithNewType(b.getFloatTy());
        llvm::Type* i32Ty = bfTy->getWithNewType(b.getInt32Ty());
        llvm::Type* i16Ty = bfTy->getWithNewType(b.getInt16Ty());
        llvm::Value* src = ci->getOperand(0);
        llvm::Value* f;
        if (ci->getOpcode() == llvm::Instruction::UIToFP) f = b.CreateUIToFP(src, fTy, "bf16.wf");
        else if (ci->getOpcode() == llvm::Instruction::SIToFP) f = b.CreateSIToFP(src, fTy, "bf16.wf");
        else if (src->getType()->getScalarType()->isFloatTy()) f = src;
        else f = b.CreateFPTrunc(src, fTy, "bf16.wf");
        llvm::Value* u = b.CreateBitCast(f, i32Ty, "bf16.u");
        llvm::Value* lsb = b.CreateAnd(b.CreateLShr(u, llvm::ConstantInt::get(i32Ty, 16)),
                                       llvm::ConstantInt::get(i32Ty, 1));
        llvm::Value* rounded = b.CreateLShr(
            b.CreateAdd(b.CreateAdd(u, llvm::ConstantInt::get(i32Ty, 0x7fff)), lsb),
            llvm::ConstantInt::get(i32Ty, 16));
        llvm::Value* quietNan = b.CreateOr(b.CreateLShr(u, llvm::ConstantInt::get(i32Ty, 16)),
                                           llvm::ConstantInt::get(i32Ty, 0x40));
        llvm::Value* isNan = b.CreateICmpUGT(
            b.CreateAnd(u, llvm::ConstantInt::get(i32Ty, 0x7fffffff)),
            llvm::ConstantInt::get(i32Ty, 0x7f800000));
        llvm::Value* bits = b.CreateTrunc(b.CreateSelect(isNan, quietNan, rounded), i16Ty);
        ci->replaceAllUsesWith(b.CreateBitCast(bits, bfTy, "bf16.rne"));
        ci->eraseFromParent();
    }
}

// Vulkan SPIR-V carries vectors of at most four components. The backend splits a wider
// vector at a load, a store or arithmetic, but a wider phi came out as `OpPhi %v4half`
// over an incoming of another type (v4ushort): spirv-val refused the module and RADV
// crashed compiling it (cajeta-ml-gpu 23.2.7, SpirvWideVectorPhiTests). Each phi of more
// than four lanes becomes four-lane phis: every incoming value is split by shuffles at
// the end of its block, and the pieces are joined again after the phis.
static void splitWidePhis(llvm::Module& m) {
    for (llvm::Function& f : m) {
        llvm::SmallVector<llvm::PHINode*, 8> wide;
        for (llvm::BasicBlock& bb : f)
            for (llvm::PHINode& p : bb.phis())
                if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(p.getType()))
                    if (vt->getNumElements() > 4) wide.push_back(&p);
        for (llvm::PHINode* p : wide) {
            auto* vt = llvm::cast<llvm::FixedVectorType>(p->getType());
            const unsigned n = vt->getNumElements();
            const unsigned parts = (n + 3) / 4;
            std::vector<llvm::PHINode*> pieces;
            std::vector<llvm::SmallVector<int, 4>> masks;
            for (unsigned q = 0; q < parts; ++q) {
                const unsigned w = std::min(4u, n - 4 * q);
                llvm::SmallVector<int, 4> mask;
                for (unsigned e = 0; e < w; ++e) mask.push_back((int) (4 * q + e));
                masks.push_back(mask);
                pieces.push_back(llvm::PHINode::Create(
                    llvm::FixedVectorType::get(vt->getElementType(), w),
                    p->getNumIncomingValues(), p->getName() + ".q" + std::to_string(q),
                    p->getIterator()));
            }
            // A block may reach the phi on more than one edge; its pieces are made once.
            llvm::DenseMap<llvm::BasicBlock*, std::vector<llvm::Value*>> made;
            for (unsigned e = 0; e < p->getNumIncomingValues(); ++e) {
                llvm::BasicBlock* from = p->getIncomingBlock(e);
                auto it = made.find(from);
                if (it == made.end()) {
                    llvm::IRBuilder<> b(from->getTerminator());
                    std::vector<llvm::Value*> vals;
                    for (unsigned q = 0; q < parts; ++q)
                        vals.push_back(b.CreateShuffleVector(p->getIncomingValue(e), masks[q],
                                                             "wphi.split"));
                    it = made.insert({from, vals}).first;
                }
                for (unsigned q = 0; q < parts; ++q) pieces[q]->addIncoming(it->second[q], from);
            }
            llvm::IRBuilder<> b(&*p->getParent()->getFirstInsertionPt());
            llvm::Value* joined = pieces[0];
            for (unsigned q = 1; q < parts; ++q) {
                // Widen the running vector and the next piece to the joined width, then blend.
                const unsigned have = 4 * q;
                const unsigned w = std::min(4u, n - have);
                llvm::SmallVector<int, 16> mask;
                for (unsigned e = 0; e < have + w; ++e) mask.push_back((int) e);
                llvm::SmallVector<int, 16> widenNext;
                for (unsigned e = 0; e < have + w; ++e)
                    widenNext.push_back(e < w ? (int) e : -1);
                llvm::Value* next = b.CreateShuffleVector(pieces[q], widenNext, "wphi.wide");
                llvm::SmallVector<int, 16> blend;
                for (unsigned e = 0; e < have + w; ++e)
                    blend.push_back(e < have ? (int) e : (int) (have + w + (e - have)));
                llvm::SmallVector<int, 16> widenRun;
                for (unsigned e = 0; e < have + w; ++e)
                    widenRun.push_back(e < have ? (int) e : -1);
                llvm::Value* run = b.CreateShuffleVector(joined, widenRun, "wphi.run");
                joined = b.CreateShuffleVector(run, next, blend, "wphi.join");
            }
            p->replaceAllUsesWith(joined);
            p->eraseFromParent();
        }
    }
}

// Joins four-lane `parts` (the last may be narrower) into one vector of `n` lanes of `vt`.
static llvm::Value* joinQuads(llvm::IRBuilderBase& b, llvm::FixedVectorType* vt,
                              llvm::ArrayRef<llvm::Value*> parts, unsigned n) {
    llvm::Value* whole = llvm::PoisonValue::get(vt);
    for (unsigned q = 0, at = 0; q < parts.size(); ++q, at += 4) {
        const unsigned w = std::min(4u, n - at);
        llvm::SmallVector<int, 16> grow(n, -1);
        for (unsigned l = 0; l < w; ++l) grow[at + l] = (int) l;
        llvm::Value* wide = b.CreateShuffleVector(parts[q], grow, "wcast.wide");
        llvm::SmallVector<int, 16> merge(n);
        for (unsigned l = 0; l < n; ++l)
            merge[l] = (l >= at && l < at + w) ? (int) (n + l) : (int) l;
        whole = b.CreateShuffleVector(whole, wide, merge, "wcast.join");
    }
    return whole;
}

// Booleans in a storage buffer are bytes (SPIR-V forbids OpTypeBool there): an i1 load
// becomes a byte load and a compare, an i1 store a widened byte store.
static void widenBooleanStorage(llvm::Module& m) {
    constexpr unsigned kStorageBufferAS = 11;
    for (llvm::Function& f : m) {
        llvm::SmallVector<llvm::Instruction*, 16> work;
        for (llvm::BasicBlock& bb : f)
            for (llvm::Instruction& i : bb) {
                if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&i)) {
                    if (ld->getType()->isIntegerTy(1)
                        && ld->getPointerAddressSpace() == kStorageBufferAS)
                        work.push_back(ld);
                } else if (auto* st = llvm::dyn_cast<llvm::StoreInst>(&i)) {
                    if (st->getValueOperand()->getType()->isIntegerTy(1)
                        && st->getPointerAddressSpace() == kStorageBufferAS)
                        work.push_back(st);
                }
            }
        for (llvm::Instruction* i : work) {
            llvm::IRBuilder<> b(i);
            llvm::Type* i8 = b.getInt8Ty();
            if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(i)) {
                auto* nl = b.CreateAlignedLoad(i8, ld->getPointerOperand(), ld->getAlign(),
                                               ld->isVolatile(), ld->getName() + ".byte");
                ld->replaceAllUsesWith(b.CreateICmpNE(nl, b.getInt8(0), ld->getName()));
            } else {
                auto* st = llvm::cast<llvm::StoreInst>(i);
                b.CreateAlignedStore(b.CreateZExt(st->getValueOperand(), i8), st->getPointerOperand(),
                                     st->getAlign(), st->isVolatile());
            }
            i->eraseFromParent();
        }
    }
}

// Splits every lane-preserving cast of more than four lanes (sext, zext, trunc, the float
// and int conversions) into four-lane casts, which the legalizer can select.
static void splitWideCasts(llvm::Module& m) {
    for (llvm::Function& f : m) {
        llvm::SmallVector<llvm::CastInst*, 16> wide;
        for (llvm::BasicBlock& bb : f)
            for (llvm::Instruction& i : bb) {
                auto* c = llvm::dyn_cast<llvm::CastInst>(&i);
                if (c == nullptr || c->getOpcode() == llvm::Instruction::BitCast
                    || c->getOpcode() == llvm::Instruction::AddrSpaceCast)
                    continue;
                auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(c->getType());
                auto* st = llvm::dyn_cast<llvm::FixedVectorType>(c->getSrcTy());
                if (vt && st && vt->getNumElements() > 4
                    && st->getNumElements() == vt->getNumElements())
                    wide.push_back(c);
            }
        for (llvm::CastInst* c : wide) {
            auto* vt = llvm::cast<llvm::FixedVectorType>(c->getType());
            const unsigned n = vt->getNumElements();
            llvm::IRBuilder<> b(c);
            llvm::SmallVector<llvm::Value*, 4> parts;
            for (unsigned at = 0; at < n; at += 4) {
                const unsigned w = std::min(4u, n - at);
                llvm::SmallVector<int, 4> mask;
                for (unsigned l = 0; l < w; ++l) mask.push_back((int) (at + l));
                llvm::Value* x = b.CreateShuffleVector(c->getOperand(0), mask, "wcast.part");
                llvm::Value* p = b.CreateCast(c->getOpcode(), x,
                    llvm::FixedVectorType::get(vt->getElementType(), w), c->getName());
                if (auto* pi = llvm::dyn_cast<llvm::Instruction>(p)) pi->copyIRFlags(c);
                parts.push_back(p);
            }
            c->replaceAllUsesWith(joinQuads(b, vt, parts, n));
            c->eraseFromParent();
        }
    }
}

// GLSL Round leaves the direction at .5 to the driver: llvm.round becomes trunc plus a
// half-away step, exact for every finite float, so Vulkan rounds as the other backends do.
void expandRoundHalfAway(llvm::Module& m) {
    llvm::SmallVector<llvm::IntrinsicInst*, 8> rounds;
    for (auto& f : m)
        for (auto& bb : f)
            for (auto& inst : bb)
                if (auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(&inst))
                    if (ii->getIntrinsicID() == llvm::Intrinsic::round) rounds.push_back(ii);
    for (llvm::IntrinsicInst* ii : rounds) {
        llvm::IRBuilder<> b(ii);
        llvm::Value* x = ii->getArgOperand(0);
        llvm::Type* ty = x->getType();
        llvm::Value* t = b.CreateUnaryIntrinsic(llvm::Intrinsic::trunc, x);
        llvm::Value* d = b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, b.CreateFSub(x, t));
        llvm::Type* ity = ty->getWithNewType(b.getInt32Ty());
        llvm::Value* step = b.CreateSIToFP(
            b.CreateSelect(b.CreateFCmpOLT(x, llvm::ConstantFP::get(ty, 0.0)),
                           llvm::ConstantInt::getSigned(ity, -1), llvm::ConstantInt::get(ity, 1)),
            ty);
        llvm::Value* half = b.CreateFCmpOGE(d, llvm::ConstantFP::get(ty, 0.5));
        ii->replaceAllUsesWith(b.CreateSelect(half, b.CreateFAdd(t, step), t));
        ii->eraseFromParent();
    }
}

// A buffer element index, now promoted, takes the alignment the shared proof
// gives its lane group in the one form Mesa reads, so a proven int8 vload<16>
// stops being realigned with v_alignbyte/v_perm (kernel-load-alignment Unit 3,
// spec 2.1). The lowering reads lane j of a vector access at
// getpointer(handle, trunc(X + j)); X, the group's first index, is what is
// proven. Each lane's index is rebuilt in 32 bits as `(V & -k) + C + j`, where
// X = V + C with C a constant multiple of the mask and k is one word of
// elements. Measured on Mesa 25.2.8 (gfx1151, RADV null device, 2026-10-28):
// any 64-bit index arithmetic, `i * 16L + 16L`, masked or not, left the load
// realigned, and so did a mask over a constant add, `(V + C) & -4`, and a mask
// wider than a word; the 32-bit `(V & -4) + C` read clean. One word is all
// RADV's b128 buffer load needs. The access index is 32 bits, so narrowing is
// exact, and masking a value the proof shows is a multiple of k changes
// nothing it computes. A hand mask `(a + C) & -4` is the same value as
// `(a & -4) + C` when C is a multiple of 4, and is rebuilt the same way. An
// index nothing proves passes through unchanged (2.2). This runs after the
// pipeline, on the IR every earlier pass (the virtual-wave rewrite included)
// has finished with. CAJETA_XPU_VK_ALIGN_MASK=0 is the A/B arm.
void maskProvenLaneIndices(llvm::Module& m) {
    const char* off = std::getenv("CAJETA_XPU_VK_ALIGN_MASK");
    if (off && std::strcmp(off, "0") == 0) return;
    constexpr uint64_t kMaskBytes = 4;
    const llvm::DataLayout& dl = m.getDataLayout();
    for (llvm::Function& f : m) {
        if (f.isDeclaration()) continue;
        // Each access: the pointer and its element bytes.
        struct Access { llvm::IntrinsicInst* gp; uint64_t elemBytes; };
        llvm::SmallVector<Access, 32> accesses;
        for (llvm::BasicBlock& bb : f)
            for (llvm::Instruction& inst : bb) {
                auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(&inst);
                if (!ii || ii->getIntrinsicID() != llvm::Intrinsic::spv_resource_getpointer)
                    continue;
                if (!ii->getArgOperand(1)->getType()->isIntegerTy(32)) continue;
                // Element bytes from the access through the pointer.
                uint64_t elemBytes = 0;
                for (llvm::User* u : ii->users()) {
                    llvm::Type* t = nullptr;
                    if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(u)) t = ld->getType();
                    else if (auto* st = llvm::dyn_cast<llvm::StoreInst>(u))
                        t = st->getValueOperand()->getType();
                    if (!t || !t->isSized()) { elemBytes = 0; break; }
                    const uint64_t sz = dl.getTypeStoreSize(t).getFixedValue();
                    if (elemBytes && elemBytes != sz) { elemBytes = 0; break; }
                    elemBytes = sz;
                }
                if (!elemBytes || elemBytes >= kMaskBytes) continue;
                accesses.push_back({ii, elemBytes});
            }
        auto peelTrunc = [](llvm::Value* v) {
            if (auto* tr = llvm::dyn_cast<llvm::TruncInst>(v)) return tr->getOperand(0);
            return v;
        };
        auto laneAdd = [](llvm::Value* v) -> llvm::BinaryOperator* {
            auto* add = llvm::dyn_cast<llvm::BinaryOperator>(v);
            if (add && add->getOpcode() == llvm::Instruction::Add
                && llvm::isa<llvm::ConstantInt>(add->getOperand(1)))
                return add;
            return nullptr;
        };
        // The group bases: every X some lane reads as X + j. Lane 0 reads X
        // itself, and X may end in a constant add of its own (`i * 32 + 16`);
        // taking that add for a lane offset would rebuild lane 0 on a different
        // base than lanes 1..j, and Mesa could not merge it (Proton, 2026-10-28).
        llvm::SmallPtrSet<llvm::Value*, 32> bases;
        for (const Access& a : accesses)
            if (auto* add = laneAdd(peelTrunc(a.gp->getArgOperand(1))))
                bases.insert(add->getOperand(0));
        llvm::Type* i32 = llvm::Type::getInt32Ty(m.getContext());
        llvm::DenseMap<llvm::Value*, llvm::Value*> rebuilt;   // X -> its 32-bit masked base, or null
        llvm::SmallVector<llvm::WeakTrackingVH, 16> maybeDead;
        for (const Access& a : accesses) {
            llvm::IntrinsicInst* ii = a.gp;
            const unsigned capTz = llvm::Log2_64(kMaskBytes / a.elemBytes);
            // Split the index into its group base X and lane offset j.
            llvm::Value* idx = ii->getArgOperand(1);
            llvm::Value* x = peelTrunc(idx);
            llvm::APInt lane(32, 0);
            if (!bases.count(x))
                if (auto* add = laneAdd(x)) {
                    lane = llvm::cast<llvm::ConstantInt>(add->getOperand(1))->getValue().trunc(32);
                    x = add->getOperand(0);
                }
            if (llvm::isa<llvm::Constant>(x)) continue;
            auto found = rebuilt.find(x);
            if (found == rebuilt.end()) {
                llvm::Value* base = nullptr;
                const unsigned tz = std::min(cajeta::xpu::provenIndexTrailingZeros(x, dl), capTz);
                if (tz > 0) {
                    // X = V + C, C a multiple of the mask.
                    llvm::Value* v = x;
                    llvm::APInt tail(x->getType()->getIntegerBitWidth(), 0);
                    auto peelTail = [&](unsigned bits) {
                        while (auto* add = laneAdd(v)) {
                            const llvm::APInt& c = llvm::cast<llvm::ConstantInt>(add->getOperand(1))->getValue();
                            if (c.countr_zero() < bits) break;
                            tail += c.sextOrTrunc(tail.getBitWidth());
                            v = add->getOperand(0);
                        }
                    };
                    peelTail(tz);
                    // A hand mask `(a + C') & -2^n`, n >= tz, is `(a & -2^n) + C'`.
                    unsigned maskTz = tz;
                    if (auto* own = llvm::dyn_cast<llvm::BinaryOperator>(v))
                        if (own->getOpcode() == llvm::Instruction::And)
                            if (auto* c = llvm::dyn_cast<llvm::ConstantInt>(own->getOperand(1)))
                                if (c->getValue().isNegatedPowerOf2() && c->getValue().countr_zero() >= tz) {
                                    maskTz = c->getValue().countr_zero();
                                    v = own->getOperand(0);
                                    peelTail(maskTz);
                                }
                    if (!llvm::isa<llvm::Constant>(v)) {
                        llvm::IRBuilder<> b(m.getContext());
                        if (auto* xi = llvm::dyn_cast<llvm::Instruction>(x)) {
                            if (llvm::isa<llvm::PHINode>(xi))
                                b.SetInsertPoint(xi->getParent()->getFirstNonPHIIt());
                            else
                                b.SetInsertPoint(std::next(xi->getIterator()));
                        } else {
                            b.SetInsertPoint(f.getEntryBlock().getFirstInsertionPt());
                        }
                        // V in 32 bits: through the operations whose low 32 bits
                        // depend only on their operands' low 32 bits.
                        llvm::DenseMap<llvm::Value*, llvm::Value*> narrowed;
                        std::function<llvm::Value*(llvm::Value*, int)> narrow =
                            [&](llvm::Value* w, int depth) -> llvm::Value* {
                            if (w->getType()->isIntegerTy(32)) return w;
                            if (auto* c = llvm::dyn_cast<llvm::ConstantInt>(w))
                                return llvm::ConstantInt::get(i32, c->getValue().trunc(32));
                            auto hit = narrowed.find(w);
                            if (hit != narrowed.end()) return hit->second;
                            llvm::Value* r = nullptr;
                            if (auto* ext = llvm::dyn_cast<llvm::CastInst>(w)) {
                                llvm::Value* src = ext->getOperand(0);
                                if (llvm::isa<llvm::ZExtInst>(ext) && src->getType()->getIntegerBitWidth() <= 32)
                                    r = src->getType()->isIntegerTy(32) ? src : b.CreateZExt(src, i32);
                                else if (llvm::isa<llvm::SExtInst>(ext) && src->getType()->getIntegerBitWidth() <= 32)
                                    r = src->getType()->isIntegerTy(32) ? src : b.CreateSExt(src, i32);
                            } else if (auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(w); bo && depth < 8) {
                                const auto op = bo->getOpcode();
                                const bool shlOk = op == llvm::Instruction::Shl
                                    && llvm::isa<llvm::ConstantInt>(bo->getOperand(1))
                                    && llvm::cast<llvm::ConstantInt>(bo->getOperand(1))->getZExtValue() < 32;
                                if (op == llvm::Instruction::Add || op == llvm::Instruction::Sub
                                    || op == llvm::Instruction::Mul || op == llvm::Instruction::And
                                    || op == llvm::Instruction::Or || op == llvm::Instruction::Xor || shlOk)
                                    r = b.CreateBinOp(op, narrow(bo->getOperand(0), depth + 1),
                                                      narrow(bo->getOperand(1), depth + 1));
                            }
                            if (!r) r = b.CreateTrunc(w, i32);
                            narrowed[w] = r;
                            return r;
                        };
                        base = b.CreateAnd(narrow(v, 0), llvm::ConstantInt::get(
                            i32, ~((uint64_t(1) << maskTz) - 1), /*isSigned=*/false), "lane.aligned");
                        const llvm::APInt t32 = tail.trunc(32);
                        if (!t32.isZero()) base = b.CreateAdd(base, llvm::ConstantInt::get(i32, t32), "lane.tail");
                    }
                }
                found = rebuilt.insert({x, base}).first;
            }
            llvm::Value* base = found->second;
            if (!base) continue;
            llvm::Value* index = base;
            if (!lane.isZero()) {
                llvm::IRBuilder<> b(ii);
                index = b.CreateAdd(base, llvm::ConstantInt::get(i32, lane), "lane.index");
            }
            if (auto* old = llvm::dyn_cast<llvm::Instruction>(idx)) maybeDead.push_back(old);
            ii->setArgOperand(1, index);
        }
        // The 64-bit chains the lanes no longer read.
        llvm::RecursivelyDeleteTriviallyDeadInstructionsPermissive(maybeDead);
    }
}

// An undefined cooperative matrix (an operand loaded on one path only, merged by
// mem2reg as phi(load, undef)) reaches the backend as an undef of a target type, and
// the backend lowers it as an OpUndef of another type: spirv-val rejects the phi and
// RADV faulted creating the pipeline (cajeta-llm 15.2.19.6.1). The path that reads
// the undef never uses the value, so any matrix serves: a zero splat built once per
// type at the top of the function.
// Expands the lowering's wide-access markers once helpers are inlined: a handle that is now a binding reads and
// writes through a view of it in the marker's units; any other handle takes one access per lane (16.2.4.3).
void expandWideAccesses(llvm::Module& m) {
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::PointerType* sbPtr = llvm::PointerType::get(ctx, 11);
    auto pointer = [&](llvm::IRBuilder<>& b, llvm::Value* h, llvm::Value* index) {
        llvm::Function* gp = llvm::Intrinsic::getOrInsertDeclaration(
            &m, llvm::Intrinsic::spv_resource_getpointer, {sbPtr, h->getType(), i32});
        return b.CreateCall(gp, {h, index}, "elem.ptr");
    };
    auto viewOf = [&](llvm::CallInst* h, llvm::Type* unit) -> llvm::Value* {
        auto* tet = llvm::cast<llvm::TargetExtType>(h->getType());
        llvm::Type* viewTy = llvm::TargetExtType::get(ctx, "spirv.VulkanBuffer", {llvm::ArrayType::get(unit, 0)},
                                                      tet->int_params());
        for (llvm::Instruction& i : *h->getParent()) {
            auto* c = llvm::dyn_cast<llvm::CallInst>(&i);
            if (c && c->getType() == viewTy && c->getIntrinsicID() == h->getIntrinsicID()
                    && c->getArgOperand(1) == h->getArgOperand(1) && c->getArgOperand(0) == h->getArgOperand(0))
                return c;
        }
        llvm::Function* hfb = llvm::Intrinsic::getOrInsertDeclaration(
            &m, llvm::Intrinsic::spv_resource_handlefrombinding, {viewTy});
        llvm::IRBuilder<> vb(h->getNextNode());
        llvm::SmallVector<llvm::Value*, 5> args(h->arg_begin(), h->arg_end());
        return vb.CreateCall(hfb, args, h->getName() + ".wide");
    };
    llvm::SmallVector<llvm::Function*, 4> markers;
    for (llvm::Function& f : m)
        if (f.isDeclaration() && f.getName().starts_with("cajeta.vk.wide.")) markers.push_back(&f);
    for (llvm::Function* f : markers) {
        const bool store = f->getName().starts_with("cajeta.vk.wide.store.");
        llvm::SmallVector<llvm::CallInst*, 16> calls;
        for (llvm::User* u : f->users())
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(u)) calls.push_back(c);
        for (llvm::CallInst* c : calls) {
            llvm::IRBuilder<> b(c);
            llvm::Value* h = c->getArgOperand(0);
            llvm::Value* idx = c->getArgOperand(1);
            const unsigned per = (unsigned) llvm::cast<llvm::ConstantInt>(c->getArgOperand(2))->getZExtValue();
            const unsigned count = (unsigned) llvm::cast<llvm::ConstantInt>(c->getArgOperand(3))->getZExtValue();
            llvm::Value* value = store ? c->getArgOperand(4) : nullptr;
            auto* vecTy = llvm::cast<llvm::FixedVectorType>(store ? value->getType() : c->getType());
            llvm::Type* elemTy = vecTy->getElementType();
            const unsigned lanes = vecTy->getNumElements();
            const uint64_t eb = m.getDataLayout().getTypeStoreSize(elemTy).getFixedValue();
            auto* hc = llvm::dyn_cast<llvm::CallInst>(h);
            if (!hc || hc->getIntrinsicID() != llvm::Intrinsic::spv_resource_handlefrombinding) {
                llvm::Value* vec = llvm::PoisonValue::get(vecTy);
                for (unsigned j = 0; j < lanes; ++j) {
                    llvm::Value* p = pointer(b, h, b.CreateAdd(idx, b.getInt32(j), "", true, true));
                    if (store) b.CreateStore(b.CreateExtractElement(value, b.getInt32(j), "vs.lane"), p);
                    else vec = b.CreateInsertElement(vec, b.CreateLoad(elemTy, p, "vl.lane"), b.getInt32(j), "vl.ins");
                }
                if (!store) c->replaceAllUsesWith(vec);
                c->eraseFromParent();
                continue;
            }
            llvm::Type* scalar = eb == 4 ? elemTy : i32;
            llvm::Type* unit = per == 1 ? scalar : (llvm::Type*) llvm::FixedVectorType::get(scalar, per);
            llvm::Type* wordsTy = per * count == 1 ? scalar : (llvm::Type*) llvm::FixedVectorType::get(scalar, per * count);
            llvm::Value* view = viewOf(hc, unit);
            const llvm::Align a(per * 4);
            llvm::Value* ui = b.CreateLShr(b.CreateMul(idx, b.getInt32((uint32_t) eb), "vbyte"),
                                           b.getInt32(per == 4 ? 4 : 2), "vidx");
            auto unitPtr = [&](unsigned k) { return pointer(b, view, k ? b.CreateAdd(ui, b.getInt32(k)) : ui); };
            if (store) {
                llvm::Value* words = wordsTy == vecTy ? value : b.CreateBitCast(value, wordsTy, "vs.words");
                for (unsigned k = 0; k < count; ++k) {
                    llvm::Value* u = words;
                    if (count > 1) {
                        u = per == 1 ? nullptr : (llvm::Value*) llvm::PoisonValue::get(unit);
                        for (unsigned j = 0; j < per; ++j) {
                            llvm::Value* x = b.CreateExtractElement(words, b.getInt32(k * per + j));
                            u = per == 1 ? x : b.CreateInsertElement(u, x, b.getInt32(j));
                        }
                    }
                    b.CreateAlignedStore(u, unitPtr(k), a);
                }
            } else {
                llvm::Value* words = count == 1 ? nullptr : (llvm::Value*) llvm::PoisonValue::get(wordsTy);
                for (unsigned k = 0; k < count; ++k) {
                    llvm::Value* u = b.CreateAlignedLoad(unit, unitPtr(k), a, "vl.wide");
                    if (count == 1) { words = u; break; }
                    for (unsigned j = 0; j < per; ++j)
                        words = b.CreateInsertElement(
                            words, per == 1 ? u : b.CreateExtractElement(u, b.getInt32(j)), b.getInt32(k * per + j));
                }
                c->replaceAllUsesWith(wordsTy == vecTy ? words : b.CreateBitCast(words, vecTy, "vl.lanes"));
            }
            c->eraseFromParent();
        }
        f->eraseFromParent();
    }
}

// One binding has one SPIR-V variable: a buffer reached through wide views and as lanes takes the widest view when
// every other access is a plain load (or word store), else the lane type, its views split into lanes (16.2.4.3).
void unifyWideBufferViews(llvm::Module& m) {
    auto bindingOf = [](llvm::CallInst* c) -> int64_t {
        auto* set = llvm::dyn_cast<llvm::ConstantInt>(c->getArgOperand(0));
        auto* bind = llvm::dyn_cast<llvm::ConstantInt>(c->getArgOperand(1));
        if (!set || !bind) return -1;
        return (int64_t) (set->getZExtValue() << 32 | bind->getZExtValue());
    };
    auto runtimeElem = [](llvm::Type* t) -> llvm::Type* {
        auto* tet = llvm::dyn_cast<llvm::TargetExtType>(t);
        if (!tet || tet->getName() != "spirv.VulkanBuffer" || tet->getNumTypeParameters() < 1) return nullptr;
        auto* arr = llvm::dyn_cast<llvm::ArrayType>(tet->getTypeParameter(0));
        return arr ? arr->getElementType() : nullptr;
    };
    auto pointerUsers = [](llvm::Value* h, llvm::SmallVectorImpl<llvm::IntrinsicInst*>& out) {
        for (llvm::User* u : h->users()) {
            auto* gp = llvm::dyn_cast<llvm::IntrinsicInst>(u);
            if (!gp || gp->getIntrinsicID() != llvm::Intrinsic::spv_resource_getpointer
                    || gp->getArgOperand(0) != h)
                return false;
            out.push_back(gp);
        }
        return true;
    };
    auto plainAccess = [](llvm::IntrinsicInst* gp, llvm::Type* ty, bool storesToo) {
        for (llvm::User* u : gp->users()) {
            if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(u)) {
                if (ld->isVolatile() || ld->isAtomic() || ld->getType() != ty) return false;
            } else if (auto* st = llvm::dyn_cast<llvm::StoreInst>(u)) {
                if (!storesToo || st->isVolatile() || st->isAtomic() || st->getPointerOperand() != gp
                        || st->getValueOperand()->getType() != ty)
                    return false;
            } else {
                return false;
            }
        }
        return true;
    };
    const llvm::DataLayout& dl = m.getDataLayout();
    auto bytesOf = [&](llvm::Type* t) { return dl.getTypeStoreSize(t).getFixedValue(); };
    llvm::Type* i32 = llvm::Type::getInt32Ty(m.getContext());
    for (llvm::Function& f : m) {
        if (f.isDeclaration()) continue;
        std::map<int64_t, llvm::SmallVector<llvm::CallInst*, 2>> byBinding;
        for (llvm::BasicBlock& bb : f)
            for (llvm::Instruction& inst : bb)
                if (auto* c = llvm::dyn_cast<llvm::CallInst>(&inst))
                    if (c->getIntrinsicID() == llvm::Intrinsic::spv_resource_handlefrombinding
                            && bindingOf(c) >= 0 && runtimeElem(c->getType()))
                        byBinding[bindingOf(c)].push_back(c);
        for (auto& [binding, calls] : byBinding) {
            if (calls.size() < 2) continue;
            llvm::CallInst* target = nullptr;
            llvm::CallInst* lanes = nullptr;
            for (llvm::CallInst* c : calls) {
                llvm::Type* e = runtimeElem(c->getType());
                if (!target || e->isVectorTy()
                        || (!runtimeElem(target->getType())->isVectorTy() && bytesOf(e) > bytesOf(runtimeElem(target->getType()))))
                    target = c;
                if (!lanes || (!e->isVectorTy() && bytesOf(e) < bytesOf(runtimeElem(lanes->getType()))))
                    lanes = c;
            }
            llvm::Type* targetElem = runtimeElem(target->getType());
            auto* vecTy = llvm::dyn_cast<llvm::FixedVectorType>(targetElem);
            llvm::Type* word = targetElem->getScalarType();
            if (target == lanes || bytesOf(word) != 4) continue;
            bool movable = true;
            std::vector<std::pair<llvm::CallInst*, llvm::SmallVector<llvm::IntrinsicInst*, 16>>> others;
            for (llvm::CallInst* c : calls) {
                if (c == target) continue;
                llvm::Type* e = runtimeElem(c->getType());
                others.push_back({c, {}});
                if (!pointerUsers(c, others.back().second)) { movable = false; continue; }
                const bool asWord = e == word && vecTy;
                const bool asLane = !e->isVectorTy() && bytesOf(e) < 4 && word->isIntegerTy(32);
                if (!asWord && !asLane) { movable = false; continue; }
                for (llvm::IntrinsicInst* gp : others.back().second)
                    movable = movable && plainAccess(gp, e, asWord);
            }
            auto wordPtr = [&](llvm::IRBuilder<>& b, llvm::Type* ptrTy, llvm::Value* off) -> llvm::Value* {
                llvm::Function* decl = llvm::Intrinsic::getOrInsertDeclaration(
                    &m, llvm::Intrinsic::spv_resource_getpointer, {ptrTy, target->getType(), i32});
                if (!vecTy) return b.CreateCall(decl, {target, b.CreateLShr(off, b.getInt32(2))}, "wgp");
                llvm::Value* vp = b.CreateCall(decl, {target, b.CreateLShr(off, b.getInt32(4))}, "vgp");
                return b.CreateInBoundsGEP(vecTy, vp,
                                           {b.getInt32(0), b.CreateAnd(b.CreateLShr(off, b.getInt32(2)), b.getInt32(3))},
                                           "vlane");
            };
            if (movable) {
                for (auto& [c, ptrs] : others) {
                    llvm::Type* e = runtimeElem(c->getType());
                    const uint64_t eb = bytesOf(e);
                    for (llvm::IntrinsicInst* gp : ptrs) {
                        llvm::IRBuilder<> b(gp);
                        llvm::Value* off = b.CreateMul(b.CreateZExtOrTrunc(gp->getArgOperand(1), i32),
                                                       b.getInt32((uint32_t) eb), "boff");
                        llvm::Value* wp = wordPtr(b, gp->getType(), off);
                        if (eb == 4) {
                            gp->replaceAllUsesWith(wp);
                            gp->eraseFromParent();
                            continue;
                        }
                        llvm::Value* sh = b.CreateShl(b.CreateAnd(off, b.getInt32(3)), b.getInt32(3), "bsh");
                        for (llvm::User* u : llvm::make_early_inc_range(gp->users())) {
                            auto* ld = llvm::cast<llvm::LoadInst>(u);
                            llvm::IRBuilder<> lb(ld);
                            llvm::Value* w = lb.CreateLoad(word, wp, "wlane");
                            llvm::Value* v = lb.CreateTrunc(lb.CreateLShr(w, sh), lb.getIntNTy((unsigned) eb * 8));
                            if (v->getType() != e) v = lb.CreateBitCast(v, e);
                            ld->replaceAllUsesWith(v);
                            ld->eraseFromParent();
                        }
                        gp->eraseFromParent();
                    }
                    if (c->use_empty()) c->eraseFromParent();
                }
                continue;
            }
            llvm::Type* laneTy = runtimeElem(lanes->getType());
            const uint64_t lb = bytesOf(laneTy);
            for (llvm::CallInst* c : calls) {
                if (c == lanes) continue;
                llvm::Type* u = runtimeElem(c->getType());
                llvm::SmallVector<llvm::IntrinsicInst*, 16> viewPtrs;
                if (!pointerUsers(c, viewPtrs)) continue;   // left as is: spirv-val names it
                const unsigned n = (unsigned) (bytesOf(u) / lb);
                llvm::Type* partsTy = n == 1 ? laneTy : (llvm::Type*) llvm::FixedVectorType::get(laneTy, n);
                for (llvm::IntrinsicInst* gp : viewPtrs) {
                    llvm::Value* vi = gp->getArgOperand(1);
                    for (llvm::User* us : llvm::make_early_inc_range(gp->users())) {
                        auto* inst = llvm::cast<llvm::Instruction>(us);
                        llvm::IRBuilder<> b(inst);
                        llvm::Value* first = b.CreateMul(b.CreateZExtOrTrunc(vi, i32), b.getInt32(n));
                        llvm::Function* decl = llvm::Intrinsic::getOrInsertDeclaration(
                            &m, llvm::Intrinsic::spv_resource_getpointer, {gp->getType(), lanes->getType(), i32});
                        auto lanePtr = [&](unsigned j) {
                            return b.CreateCall(decl, {lanes, b.CreateAdd(first, b.getInt32(j))}, "lgp");
                        };
                        if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(inst)) {
                            llvm::Value* v = n == 1 ? (llvm::Value*) b.CreateLoad(laneTy, lanePtr(0)) : llvm::PoisonValue::get(partsTy);
                            for (unsigned j = 0; n > 1 && j < n; ++j)
                                v = b.CreateInsertElement(v, b.CreateLoad(laneTy, lanePtr(j)), b.getInt32(j));
                            if (v->getType() != ld->getType()) v = b.CreateBitCast(v, ld->getType());
                            ld->replaceAllUsesWith(v);
                            ld->eraseFromParent();
                        } else if (auto* st = llvm::dyn_cast<llvm::StoreInst>(inst)) {
                            llvm::Value* v = st->getValueOperand();
                            if (v->getType() != partsTy) v = b.CreateBitCast(v, partsTy);
                            for (unsigned j = 0; j < n; ++j)
                                b.CreateStore(n == 1 ? v : b.CreateExtractElement(v, b.getInt32(j)), lanePtr(j));
                            st->eraseFromParent();
                        }
                    }
                    if (gp->use_empty()) gp->eraseFromParent();
                }
                if (c->use_empty()) c->eraseFromParent();
            }
        }
    }
}

void defineUndefCooperativeMatrices(llvm::Module& m) {
#if CAJETA_HAS_SPV_COOP_MATRIX
    for (llvm::Function& f : m) {
        if (f.isDeclaration()) continue;
        std::map<llvm::Type*, llvm::Value*> zeros;
        auto zeroOf = [&](llvm::TargetExtType* ty) -> llvm::Value* {
            auto it = zeros.find(ty);
            if (it != zeros.end()) return it->second;
            llvm::IRBuilder<> b(&*f.getEntryBlock().getFirstInsertionPt());
            llvm::Type* elem = ty->getTypeParameter(0);
            llvm::Function* splat = llvm::Intrinsic::getOrInsertDeclaration(
                &m, llvm::Intrinsic::spv_cooperative_matrix_splat, {ty, elem});
            llvm::Value* z = b.CreateCall(splat, {llvm::Constant::getNullValue(elem)},
                                          "cm.undef.zero");
            zeros[ty] = z;
            return z;
        };
        for (llvm::BasicBlock& bb : f)
            for (llvm::Instruction& inst : bb)
                for (llvm::Use& u : inst.operands()) {
                    auto* uv = llvm::dyn_cast<llvm::UndefValue>(u.get());
                    if (!uv) continue;
                    auto* tet = llvm::dyn_cast<llvm::TargetExtType>(uv->getType());
                    if (!tet || tet->getName() != "spirv.CooperativeMatrixKHR") continue;
                    u.set(zeroOf(tet));
                }
    }
#else
    (void) m;
#endif
}

// A type with every bfloat in it (scalar, vector, array, literal struct, buffer handle) as i16; the type itself when
// it holds none, nullptr when it holds one the rewrite cannot remap (a named struct).
llvm::Type* bf16AsInt(llvm::Type* t) {
    llvm::LLVMContext& ctx = t->getContext();
    if (t->isBFloatTy()) return llvm::Type::getInt16Ty(ctx);
    if (auto* v = llvm::dyn_cast<llvm::FixedVectorType>(t)) {
        llvm::Type* e = bf16AsInt(v->getElementType());
        if (e == nullptr) return nullptr;
        return e == v->getElementType() ? t : llvm::FixedVectorType::get(e, v->getNumElements());
    }
    if (auto* a = llvm::dyn_cast<llvm::ArrayType>(t)) {
        llvm::Type* e = bf16AsInt(a->getElementType());
        if (e == nullptr) return nullptr;
        return e == a->getElementType() ? t : llvm::ArrayType::get(e, a->getNumElements());
    }
    if (auto* s = llvm::dyn_cast<llvm::StructType>(t)) {
        llvm::SmallVector<llvm::Type*, 8> el;
        bool changed = false;
        for (llvm::Type* e : s->elements()) {
            llvm::Type* r = bf16AsInt(e);
            if (r == nullptr) return nullptr;
            changed = changed || r != e;
            el.push_back(r);
        }
        if (!changed) return t;
        if (!s->isLiteral()) return nullptr;
        return llvm::StructType::get(ctx, el, s->isPacked());
    }
    if (auto* te = llvm::dyn_cast<llvm::TargetExtType>(t)) {
        llvm::SmallVector<llvm::Type*, 4> ps;
        bool changed = false;
        for (llvm::Type* p : te->type_params()) {
            llvm::Type* r = bf16AsInt(p);
            if (r == nullptr) return nullptr;
            changed = changed || r != p;
            ps.push_back(r);
        }
        if (!changed) return t;
        llvm::SmallVector<unsigned, 4> is(te->int_params().begin(), te->int_params().end());
        return llvm::TargetExtType::get(ctx, te->getName(), ps, is);
    }
    return t;
}

bool holdsBf16(llvm::Type* t) { return bf16AsInt(t) != t; }

// Whether the bf16 rewrite handles `inst`: every bfloat it produces, reads or addresses is of a kind it remaps.
bool bf16Rewritable(llvm::Instruction& inst) {
    bool touches = holdsBf16(inst.getType());
    for (llvm::Value* op : inst.operands())
        if (holdsBf16(op->getType())) touches = true;
    if (auto* g = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst))
        touches = touches || holdsBf16(g->getSourceElementType());
    if (auto* al = llvm::dyn_cast<llvm::AllocaInst>(&inst))
        touches = touches || holdsBf16(al->getAllocatedType());
    if (!touches) return true;
    if (bf16AsInt(inst.getType()) == nullptr) return false;
    switch (inst.getOpcode()) {
    case llvm::Instruction::Load:
    case llvm::Instruction::Store:
    case llvm::Instruction::GetElementPtr:
    case llvm::Instruction::Alloca:
    case llvm::Instruction::FPExt:
    case llvm::Instruction::FCmp:
    case llvm::Instruction::BitCast:
    case llvm::Instruction::PHI:
    case llvm::Instruction::Select:
    case llvm::Instruction::ExtractElement:
    case llvm::Instruction::InsertElement:
    case llvm::Instruction::ShuffleVector:
    case llvm::Instruction::Freeze:
        return true;
    case llvm::Instruction::Call: {
        auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(&inst);
        if (ii == nullptr) return false;
        llvm::Intrinsic::ID id = ii->getIntrinsicID();
        return id == llvm::Intrinsic::spv_resource_handlefrombinding
            || id == llvm::Intrinsic::spv_resource_getpointer;
    }
    default:
        return false;
    }
}

// RADV advertises no VK_KHR_shader_bfloat16 (gfx1151, Mesa 26.2.6), so bfloat16 is stored and moved as i16 and widened
// explicitly (zext, shl 16, bitcast); a module with a bfloat use outside the handled kinds is left unchanged.
bool lowerBf16Storage(llvm::Module& m) {
    bool any = false;
    for (auto& g : m.globals()) {
        if (holdsBf16(g.getValueType())) {
            if (bf16AsInt(g.getValueType()) == nullptr) return false;
            if (g.hasInitializer() && !llvm::isa<llvm::UndefValue>(g.getInitializer())
                && !g.getInitializer()->isNullValue())
                return false;
            any = true;
        }
    }
    for (auto& f : m) {
        if (f.isDeclaration()) continue;
        for (llvm::Argument& arg : f.args())
            if (holdsBf16(arg.getType())) return false;
        if (holdsBf16(f.getReturnType())) return false;
        for (auto& bb : f)
            for (auto& inst : bb) {
                if (!bf16Rewritable(inst)) return false;
                if (holdsBf16(inst.getType())) any = true;
                for (llvm::Value* op : inst.operands())
                    if (holdsBf16(op->getType())) any = true;
            }
    }
    if (!any) return false;

    llvm::SmallVector<llvm::GlobalVariable*, 4> oldGlobals;
    for (auto& g : m.globals())
        if (holdsBf16(g.getValueType())) oldGlobals.push_back(&g);
    for (llvm::GlobalVariable* g : oldGlobals) {
        llvm::Type* nt = bf16AsInt(g->getValueType());
        llvm::Constant* init = nullptr;
        if (g->hasInitializer())
            init = llvm::isa<llvm::PoisonValue>(g->getInitializer()) ? llvm::PoisonValue::get(nt)
                : llvm::isa<llvm::UndefValue>(g->getInitializer()) ? llvm::UndefValue::get(nt)
                : llvm::Constant::getNullValue(nt);
        auto* ng = new llvm::GlobalVariable(m, nt, g->isConstant(), g->getLinkage(), init, g->getName() + ".i16",
                                            g, g->getThreadLocalMode(), g->getAddressSpace(),
                                            g->isExternallyInitialized());
        ng->setAlignment(g->getAlign());
        g->replaceAllUsesWith(ng);
        std::string name = g->getName().str();
        g->eraseFromParent();
        ng->setName(name);
    }

    for (auto& f : m) {
        if (f.isDeclaration()) continue;
        llvm::DenseMap<llvm::Value*, llvm::Value*> map;
        llvm::SmallVector<llvm::Instruction*, 32> dead;
        llvm::SmallVector<llvm::PHINode*, 8> phis;
        auto get = [&](llvm::Value* v) -> llvm::Value* {
            if (!holdsBf16(v->getType())) return v;
            auto it = map.find(v);
            if (it != map.end()) return it->second;
            llvm::Type* nt = bf16AsInt(v->getType());
            if (llvm::isa<llvm::PoisonValue>(v)) return llvm::PoisonValue::get(nt);
            if (llvm::isa<llvm::UndefValue>(v)) return llvm::UndefValue::get(nt);
            if (auto* c = llvm::dyn_cast<llvm::Constant>(v)) {
                if (c->isNullValue()) return llvm::Constant::getNullValue(nt);
                return llvm::ConstantExpr::getBitCast(c, nt);
            }
            return nullptr;
        };
        auto widen = [&](llvm::IRBuilder<>& b, llvm::Value* bits, llvm::Type* to) -> llvm::Value* {
            llvm::Type* i32 = b.getInt32Ty();
            llvm::Type* f32 = b.getFloatTy();
            if (auto* v = llvm::dyn_cast<llvm::FixedVectorType>(bits->getType())) {
                i32 = llvm::FixedVectorType::get(i32, v->getNumElements());
                f32 = llvm::FixedVectorType::get(f32, v->getNumElements());
            }
            llvm::Value* w = b.CreateBitCast(b.CreateShl(b.CreateZExt(bits, i32, "bf16.z"), 16, "bf16.s"), f32,
                                             "bf16.f");
            return to == f32 ? w : b.CreateFPExt(w, to, "bf16.d");
        };
        llvm::ReversePostOrderTraversal<llvm::Function*> rpot(&f);
        for (llvm::BasicBlock* bb : rpot)
            for (llvm::PHINode& p : bb->phis())
                if (holdsBf16(p.getType())) {
                    llvm::PHINode* np = llvm::PHINode::Create(bf16AsInt(p.getType()), p.getNumIncomingValues(),
                                                              p.getName() + ".i", p.getIterator());
                    map[&p] = np;
                    phis.push_back(&p);
                    dead.push_back(&p);
                }
        for (llvm::BasicBlock* bb : rpot) {
            for (llvm::Instruction& inst : llvm::make_early_inc_range(*bb)) {
                if (llvm::isa<llvm::PHINode>(inst)) continue;
                llvm::IRBuilder<> b(&inst);
                llvm::Value* rep = nullptr;
                llvm::Value* mapped = nullptr;
                if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
                    if (!holdsBf16(ld->getType())) continue;
                    llvm::LoadInst* n = b.CreateAlignedLoad(bf16AsInt(ld->getType()), ld->getPointerOperand(),
                                                            ld->getAlign(), ld->isVolatile(), ld->getName());
                    n->setOrdering(ld->getOrdering());
                    n->setSyncScopeID(ld->getSyncScopeID());
                    mapped = n;
                } else if (auto* st = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
                    if (!holdsBf16(st->getValueOperand()->getType())) continue;
                    llvm::StoreInst* n = b.CreateAlignedStore(get(st->getValueOperand()), st->getPointerOperand(),
                                                              st->getAlign(), st->isVolatile());
                    n->setOrdering(st->getOrdering());
                    n->setSyncScopeID(st->getSyncScopeID());
                    dead.push_back(st);
                    continue;
                } else if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
                    if (!holdsBf16(gep->getSourceElementType())) continue;
                    llvm::SmallVector<llvm::Value*, 4> idx(gep->indices());
                    auto* n = llvm::GetElementPtrInst::Create(bf16AsInt(gep->getSourceElementType()),
                                                              gep->getPointerOperand(), idx, gep->getName(),
                                                              gep->getIterator());
                    n->setNoWrapFlags(gep->getNoWrapFlags());
                    rep = n;
                } else if (auto* al = llvm::dyn_cast<llvm::AllocaInst>(&inst)) {
                    if (!holdsBf16(al->getAllocatedType())) continue;
                    auto* n = new llvm::AllocaInst(bf16AsInt(al->getAllocatedType()), al->getAddressSpace(),
                                                   al->getArraySize(), al->getAlign(), al->getName(),
                                                   al->getIterator());
                    rep = n;
                } else if (inst.getOpcode() == llvm::Instruction::FPExt) {
                    if (!holdsBf16(inst.getOperand(0)->getType())) continue;
                    rep = widen(b, get(inst.getOperand(0)), inst.getType());
                } else if (auto* fc = llvm::dyn_cast<llvm::FCmpInst>(&inst)) {
                    if (!holdsBf16(fc->getOperand(0)->getType())) continue;
                    llvm::Type* ft = b.getFloatTy();
                    if (auto* v = llvm::dyn_cast<llvm::FixedVectorType>(fc->getOperand(0)->getType()))
                        ft = llvm::FixedVectorType::get(ft, v->getNumElements());
                    rep = b.CreateFCmp(fc->getPredicate(), widen(b, get(fc->getOperand(0)), ft),
                                       widen(b, get(fc->getOperand(1)), ft), fc->getName());
                } else if (inst.getOpcode() == llvm::Instruction::BitCast) {
                    llvm::Value* src = inst.getOperand(0);
                    bool srcBf = holdsBf16(src->getType());
                    bool dstBf = holdsBf16(inst.getType());
                    if (!srcBf && !dstBf) continue;
                    llvm::Value* s = get(src);
                    llvm::Type* to = dstBf ? bf16AsInt(inst.getType()) : inst.getType();
                    llvm::Value* v = s->getType() == to ? s : b.CreateBitCast(s, to, inst.getName());
                    if (dstBf) mapped = v; else rep = v;
                } else if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
                    if (!holdsBf16(sel->getType())) continue;
                    mapped = b.CreateSelect(sel->getCondition(), get(sel->getTrueValue()), get(sel->getFalseValue()),
                                            sel->getName());
                } else if (auto* ee = llvm::dyn_cast<llvm::ExtractElementInst>(&inst)) {
                    if (!holdsBf16(ee->getVectorOperandType())) continue;
                    mapped = b.CreateExtractElement(get(ee->getVectorOperand()), ee->getIndexOperand(), ee->getName());
                } else if (auto* ie = llvm::dyn_cast<llvm::InsertElementInst>(&inst)) {
                    if (!holdsBf16(ie->getType())) continue;
                    mapped = b.CreateInsertElement(get(ie->getOperand(0)), get(ie->getOperand(1)), ie->getOperand(2),
                                                   ie->getName());
                } else if (auto* sv = llvm::dyn_cast<llvm::ShuffleVectorInst>(&inst)) {
                    if (!holdsBf16(sv->getType())) continue;
                    mapped = b.CreateShuffleVector(get(sv->getOperand(0)), get(sv->getOperand(1)),
                                                   sv->getShuffleMask(), sv->getName());
                } else if (auto* fr = llvm::dyn_cast<llvm::FreezeInst>(&inst)) {
                    if (!holdsBf16(fr->getType())) continue;
                    mapped = b.CreateFreeze(get(fr->getOperand(0)), fr->getName());
                } else if (auto* ii = llvm::dyn_cast<llvm::IntrinsicInst>(&inst)) {
                    llvm::Intrinsic::ID id = ii->getIntrinsicID();
                    if (id == llvm::Intrinsic::spv_resource_handlefrombinding && holdsBf16(ii->getType())) {
                        llvm::Function* d = llvm::Intrinsic::getOrInsertDeclaration(
                            &m, id, {bf16AsInt(ii->getType())});
                        llvm::SmallVector<llvm::Value*, 5> args(ii->args());
                        mapped = b.CreateCall(d, args, ii->getName());
                    } else if (id == llvm::Intrinsic::spv_resource_getpointer
                               && holdsBf16(ii->getArgOperand(0)->getType())) {
                        llvm::Value* h = get(ii->getArgOperand(0));
                        llvm::Function* d = llvm::Intrinsic::getOrInsertDeclaration(
                            &m, id, {ii->getType(), h->getType(), ii->getArgOperand(1)->getType()});
                        rep = b.CreateCall(d, {h, ii->getArgOperand(1)}, ii->getName());
                    } else {
                        continue;
                    }
                } else {
                    continue;
                }
                if (rep != nullptr) {
                    inst.replaceAllUsesWith(rep);
                    if (llvm::isa<llvm::Instruction>(rep) && !rep->hasName()) rep->takeName(&inst);
                }
                if (mapped != nullptr) map[&inst] = mapped;
                dead.push_back(&inst);
            }
        }
        for (llvm::PHINode* p : phis) {
            auto* np = llvm::cast<llvm::PHINode>(map[p]);
            for (unsigned i = 0; i < p->getNumIncomingValues(); ++i)
                np->addIncoming(get(p->getIncomingValue(i)), p->getIncomingBlock(i));
        }
        for (llvm::Instruction* d : dead) d->dropAllReferences();
        for (llvm::Instruction* d : dead) {
            if (!d->use_empty()) d->replaceAllUsesWith(llvm::PoisonValue::get(d->getType()));
            d->eraseFromParent();
        }
    }
    for (llvm::Function& f : llvm::make_early_inc_range(m))
        if (f.isDeclaration() && f.use_empty() && f.isIntrinsic()
            && (holdsBf16(f.getReturnType()) || std::any_of(f.arg_begin(), f.arg_end(),
                    [](llvm::Argument& a) { return holdsBf16(a.getType()); })))
            f.eraseFromParent();
    return true;
}

// Runs the codegen pipeline into an in-memory buffer, as SPIR-V text for Assembly or
// binary for Object. False on failure, with an LLVM fatal error's reason in `failure`.
// On vulkan the driver compiles the SPIR-V, and it fuses a multiply into an add on its
// own unless the instruction is decorated NoContraction; leaving LLVM's `contract` flag
// off says nothing to it. So every float multiply, add and subtract a compute kernel
// keeps unfused (@Unfused, or a helper of an @Unfused class) is decorated, and so is every
// conversion that rounds, which a driver may otherwise drop against a widening one. LLVM 23's
// SPIR-V pre-legalizer drops a NoContraction decoration from `spirv.Decorations`, so the
// instruction carries a UserSemantic marker through codegen and the word stream turns
// it into NoContraction (kNoContractMarker). Measured 2026-11-11 on proton: Mesa 26.0.8
// to 26.2.6 moved cajeta-llm's bit-identical @Unfused results by a few ulps with
// byte-identical SPIR-V. Graphics stages are left to the driver as before.
constexpr const char* kNoContractMarker = "cajeta.nocontract";
constexpr uint32_t kDecoUserSemantic = 5635, kDecoNoContraction = 42;

void markUncontractedArithmetic(llvm::Module& m) {
    if (m.getTargetTriple().getEnvironment() != llvm::Triple::Compute) return;
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Metadata* deco[] = {
        llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
            llvm::Type::getInt32Ty(ctx), kDecoUserSemantic)),
        llvm::MDString::get(ctx, kNoContractMarker)};
    llvm::MDNode* decos = llvm::MDNode::get(ctx, {llvm::MDNode::get(ctx, deco)});
    llvm::SmallVector<llvm::Instruction*, 64> ops;
    for (auto& f : m)
        for (auto& bb : f)
            for (auto& inst : bb) {
                unsigned op = inst.getOpcode();
                if (op != llvm::Instruction::FMul && op != llvm::Instruction::FAdd
                    && op != llvm::Instruction::FSub && op != llvm::Instruction::FPTrunc)
                    continue;
                if (inst.hasAllowContract()) continue;
                ops.push_back(&inst);
            }
    for (llvm::Instruction* inst : ops) {
        auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst->getType());
        if (!vt || vt->getNumElements() <= 4) {
            inst->setMetadata("spirv.Decorations", decos);
            continue;
        }
        // A decorated value wider than four lanes reaches the legalizer whole, which
        // cannot concatenate the halves it splits it into (G_CONCAT_VECTORS, cajeta-llm's
        // q4kMatVecKernel on 2026-11-12). The op is done here in four-lane parts, each
        // decorated, and the parts shuffled back together.
        unsigned n = vt->getNumElements();
        llvm::IRBuilder<> b(inst);
        llvm::Value* lhs = inst->getOperand(0);
        auto* cast = llvm::dyn_cast<llvm::CastInst>(inst);
        llvm::Value* rhs = cast ? nullptr : inst->getOperand(1);
        llvm::SmallVector<llvm::Value*, 4> parts;
        for (unsigned at = 0; at < n; at += 4) {
            unsigned w = std::min(4u, n - at);
            llvm::SmallVector<int, 4> mask;
            for (unsigned l = 0; l < w; ++l) mask.push_back((int) (at + l));
            llvm::Value* x = b.CreateShuffleVector(lhs, mask);
            llvm::Value* p = cast
                ? b.CreateCast(cast->getOpcode(), x,
                               llvm::FixedVectorType::get(vt->getElementType(), w))
                : b.CreateBinOp((llvm::Instruction::BinaryOps) inst->getOpcode(), x,
                                b.CreateShuffleVector(rhs, mask));
            if (auto* pi = llvm::dyn_cast<llvm::Instruction>(p)) {
                pi->copyIRFlags(inst);
                pi->setMetadata("spirv.Decorations", decos);
            }
            parts.push_back(p);
        }
        // Widen each part to n lanes and merge them in, part by part.
        llvm::Value* whole = llvm::PoisonValue::get(vt);
        for (unsigned pi = 0, at = 0; pi < parts.size(); ++pi, at += 4) {
            unsigned w = std::min(4u, n - at);
            llvm::SmallVector<int, 16> grow(n, -1);
            for (unsigned l = 0; l < w; ++l) grow[at + l] = (int) l;
            llvm::Value* wide = b.CreateShuffleVector(parts[pi], grow);
            llvm::SmallVector<int, 16> merge(n);
            for (unsigned l = 0; l < n; ++l)
                merge[l] = (l >= at && l < at + w) ? (int) (n + l) : (int) l;
            whole = b.CreateShuffleVector(whole, wide, merge);
        }
        inst->replaceAllUsesWith(whole);
        inst->eraseFromParent();
    }
}

// Rewrites every `OpDecorate[String] %id UserSemantic "cajeta.nocontract"` into
// `OpDecorate %id NoContraction`. True if anything changed.
bool decorateNoContraction(std::vector<uint8_t>& bytes) {
    if (bytes.size() < 20 || (bytes.size() % 4) != 0) return false;
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), bytes.size());
    if (w[0] != 0x07230203u) return false;
    constexpr uint32_t kOpDecorate = 71, kOpDecorateString = 5632;
    const size_t markLen = std::strlen(kNoContractMarker);
    std::vector<uint32_t> out(w.begin(), w.begin() + 5);
    bool changed = false;
    for (size_t i = 5; i < w.size();) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
        if (wc == 0 || i + wc > w.size()) return false;
        if ((op == kOpDecorate || op == kOpDecorateString) && wc >= 4
            && w[i + 2] == kDecoUserSemantic) {
            const char* str = reinterpret_cast<const char*>(&w[i + 3]);
            size_t maxLen = (wc - 3) * 4;
            if (strnlen(str, maxLen) == markLen
                && std::strncmp(str, kNoContractMarker, markLen) == 0) {
                out.insert(out.end(), {(3u << 16) | kOpDecorate, w[i + 1],
                                       kDecoNoContraction});
                changed = true;
                i += wc;
                continue;
            }
        }
        out.insert(out.end(), w.begin() + i, w.begin() + i + wc);
        i += wc;
    }
    if (!changed) return false;
    bytes.resize(out.size() * 4);
    std::memcpy(bytes.data(), out.data(), bytes.size());
    return true;
}

// A scalar load or store through an element GEP on a workgroup array, or a chain of them, takes
// one access rooted at the array, as sharedAt does at lowering: a helper's Shared<T> parameter is
// not the array until it inlines, and an element offset off the array's pointer does not step on
// spirv. Vector accesses keep their GEPs; the pointer-cast legalizer reads them as they are.
void rootWorkgroupGeps(llvm::Module& m) {
    const llvm::DataLayout& dl = m.getDataLayout();
    for (auto& f : m) {
        llvm::SmallVector<llvm::GetElementPtrInst*, 32> geps;
        for (auto& bb : f)
            for (auto& inst : bb)
                if (auto* g = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst))
                    if (g->getAddressSpace() == 3 && g->getNumIndices() == 1) geps.push_back(g);
        for (llvm::GetElementPtrInst* g : geps) {
            // The chain's links as (index, elements of the root's type per index step).
            llvm::SmallVector<std::pair<llvm::Value*, int64_t>, 4> links;
            llvm::Value* at = g;
            llvm::GlobalVariable* root = nullptr;
            llvm::Type* ety = nullptr;
            while (true) {
                if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(at)) {
                    if (auto* arr = llvm::dyn_cast<llvm::ArrayType>(gv->getValueType())) {
                        root = gv;
                        ety = arr->getElementType();
                    }
                    break;
                }
                auto* p = llvm::dyn_cast<llvm::GEPOperator>(at);
                if (p == nullptr) break;
                llvm::Type* st = p->getSourceElementType();
                if (p->getNumIndices() == 1) {
                    links.push_back({p->getOperand(1), (int64_t) dl.getTypeAllocSize(st)});
                } else if (p->getNumIndices() == 2 && st->isArrayTy()) {
                    auto* z = llvm::dyn_cast<llvm::ConstantInt>(p->getOperand(1));
                    if (z == nullptr || !z->isZero()) break;
                    llvm::Type* inner = llvm::cast<llvm::ArrayType>(st)->getElementType();
                    links.push_back({p->getOperand(2), (int64_t) dl.getTypeAllocSize(inner)});
                } else {
                    break;
                }
                at = p->getPointerOperand();
            }
            if (root == nullptr || links.empty()) continue;
            bool scalarUse = !g->use_empty();
            for (llvm::User* u : g->users()) {
                if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(u)) {
                    if (ld->getType() != ety) scalarUse = false;
                } else if (auto* st = llvm::dyn_cast<llvm::StoreInst>(u)) {
                    if (st->getPointerOperand() != g || st->getValueOperand()->getType() != ety) scalarUse = false;
                } else {
                    scalarUse = false;
                }
            }
            if (!scalarUse) continue;
            const int64_t esz = (int64_t) dl.getTypeAllocSize(ety);
            bool exact = esz > 0;
            for (auto& l : links) {
                if (l.second % esz == 0) continue;
                auto* c = llvm::dyn_cast<llvm::ConstantInt>(l.first);
                if (c == nullptr || (c->getSExtValue() * l.second) % esz != 0) exact = false;
            }
            if (!exact) continue;
            llvm::IRBuilder<> b(g);
            llvm::Value* off = nullptr;
            for (auto& l : links) {
                llvm::Value* term;
                if (l.second % esz == 0) {
                    term = b.CreateZExtOrTrunc(l.first, b.getInt32Ty());
                    if (l.second != esz) term = b.CreateMul(term, b.getInt32((uint32_t) (l.second / esz)));
                } else {
                    auto* c = llvm::cast<llvm::ConstantInt>(l.first);
                    term = b.getInt32((uint32_t) (c->getSExtValue() * l.second / esz));
                }
                off = off == nullptr ? term : b.CreateAdd(off, term);
            }
            llvm::Value* rooted = b.CreateInBoundsGEP(root->getValueType(), root, {b.getInt32(0), off});
            g->replaceAllUsesWith(rooted);
            g->eraseFromParent();
        }
    }
}

bool emitToBuffer(llvm::Module& m, llvm::TargetMachine& tm,
                  llvm::CodeGenFileType type, llvm::SmallVectorImpl<char>& out,
                  std::string* failure) {
    std::string reason;
    // A SPIR-V Buffer<T> is a descriptor HANDLE, and the instruction selector traces a
    // load's handle back to its handlefrombinding WITHIN one function: a handle crossing
    // a call boundary crashes selectStore, so every @Device helper is inlined first.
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
    llvm::ModulePassManager mpm;
    mpm.addPass(llvm::AlwaysInlinerPass());
    // The backend's structurizer rejects the CFG that inlining the software ray-query
    // walk produces, so the passes below hand it single-exit structured regions instead.
    {
        llvm::FunctionPassManager fpm;
        // Mem2reg must run BEFORE codegen: a wide vector local left in memory reaches
        // the backend as spv_load/spv_store, which bypass the legalizer's wide-vector
        // splitting entirely, and on a shader target that is a hard failure.
        fpm.addPass(llvm::PromotePass());
        // Without this the builder's literal instruction stream reaches the backend,
        // where every LDS index add is a fresh i64 chain.
        fpm.addPass(llvm::EarlyCSEPass());
        // NOT InstCombine: its FP narrowing and GEP reshaping crash
        // SPIRVLegalizePointerCast and trip the bfloat16-arithmetic guard.
        fpm.addPass(llvm::FixIrreduciblePass());
        fpm.addPass(llvm::UnifyFunctionExitNodesPass());
        fpm.addPass(llvm::StructurizeCFGPass());
        mpm.addPass(llvm::createModuleToFunctionPassAdaptor(std::move(fpm)));
    }
    if (!runGuardedCodegen([&] { mpm.run(m, mam); }, reason)) {
        if (failure != nullptr) *failure = reason;
        return false;
    }
    expandWideAccesses(m);
    maskProvenLaneIndices(m);
    unifyWideBufferViews(m);
    defineUndefCooperativeMatrices(m);

    // FP narrowing canonicalizes fptrunc(op(fpext a, fpext b)) into direct bfloat
    // arithmetic, which needs SPV_INTEL_bfloat16_arithmetic, not a Vulkan extension.
    // Re-expand it: a bf16 op is DEFINED here as a round-trip through f32.
    {
        llvm::SmallVector<llvm::Instruction*, 8> bf16Ops;
        for (auto& f : m)
            for (auto& bb : f)
                for (auto& inst : bb) {
                    if (!inst.getType()->isBFloatTy()
                        && !(inst.getType()->isVectorTy()
                             && inst.getType()->getScalarType()->isBFloatTy()))
                        continue;
                    if (inst.isBinaryOp() || inst.getOpcode() == llvm::Instruction::FNeg)
                        bf16Ops.push_back(&inst);
                }
        for (llvm::Instruction* inst : bf16Ops) {
            llvm::IRBuilder<> b(inst);
            llvm::Type* fTy = inst->getType()->isVectorTy()
                ? (llvm::Type*) llvm::FixedVectorType::get(
                      b.getFloatTy(),
                      llvm::cast<llvm::FixedVectorType>(inst->getType())
                          ->getNumElements())
                : (llvm::Type*) b.getFloatTy();
            llvm::Value* wide;
            if (inst->getOpcode() == llvm::Instruction::FNeg) {
                wide = b.CreateFNeg(
                    b.CreateFPExt(inst->getOperand(0), fTy, "bf16.x"));
            } else {
                wide = b.CreateBinOp(
                    (llvm::Instruction::BinaryOps) inst->getOpcode(),
                    b.CreateFPExt(inst->getOperand(0), fTy, "bf16.x"),
                    b.CreateFPExt(inst->getOperand(1), fTy, "bf16.y"),
                    "bf16.w");
            }
            // The widened op keeps the original's flags, so an unfused one stays unfused.
            if (auto* wi = llvm::dyn_cast<llvm::Instruction>(wide)) wi->copyIRFlags(inst);
            llvm::Value* back = b.CreateFPTrunc(wide, inst->getType(),
                                                "bf16.t");
            inst->replaceAllUsesWith(back);
            inst->eraseFromParent();
        }
    }

    expandBf16Narrowing(m);
    expandRoundHalfAway(m);
    splitWidePhis(m);
    splitWideCasts(m);
    widenBooleanStorage(m);

    rootWorkgroupGeps(m);
    // SPIRVLegalizePointerCast crashes on an address that is a constant-expression GEP, a
    // shared array read at a constant index, so every such address becomes an instruction.
    {
        llvm::SmallVector<llvm::Constant*, 16> globals;
        for (auto& g : m.globals()) globals.push_back(&g);
        llvm::convertUsersOfConstantsToInstructions(globals);
    }

    lowerBf16Storage(m);
    markUncontractedArithmetic(m);

    // CAJETA_XPU_DUMP_BC=<dir>: the post-structurize, pre-codegen bitcode, so a legalizer
    // failure can be reproduced under a standalone `llc -global-isel`.
    if (const char* dumpDir = std::getenv("CAJETA_XPU_DUMP_BC")) {
        std::string name = "module";
        for (auto& f : m) {
            if (!f.isDeclaration()) { name = f.getName().str(); break; }
        }
        std::error_code ec;
        llvm::raw_fd_ostream bcOut(
            std::string(dumpDir) + "/" + name + ".vulkan.bc", ec);
        if (!ec) llvm::WriteBitcodeToFile(m, bcOut);
    }

    llvm::raw_svector_ostream os(out);
    auto* pm = new llvm::legacy::PassManager();
    if (tm.addPassesToEmitFile(*pm, os, /*DwoOut=*/nullptr, type)) {
        llvm::errs() << "cajeta.xpu.vulkan: SPIR-V TargetMachine cannot emit "
                     << (type == llvm::CodeGenFileType::AssemblyFile
                             ? "assembly" : "object") << "\n";
        delete pm;
        return false;
    }
    // A fatal error leaves passes mid-run, so the manager is leaked rather than destroyed.
    if (!runGuardedCodegen([&] { pm->run(m); }, reason)) {
        if (failure != nullptr) *failure = reason;
        return false;
    }
    delete pm;
    return true;
}

// Gives every OpPhi incoming that is an OpUndef of another type an OpUndef of the phi's own
// type: codegen's structurizer merges tiles across edges where they are undefined and types
// the undef as ulong. True if anything changed.
static bool retypePhiUndefs(std::vector<uint8_t>& bytes) {
    if (bytes.size() < 20 || (bytes.size() % 4) != 0) return false;
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), bytes.size());
    if (w[0] != 0x07230203u) return false;
    constexpr uint32_t kOpUndef = 1, kOpFunction = 54, kOpPhi = 245;
    std::map<uint32_t, uint32_t> undefType;
    size_t firstFunction = 0;
    std::vector<size_t> phis;
    for (size_t i = 5; i < w.size();) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
        if (wc == 0 || i + wc > w.size()) return false;
        if (op == kOpUndef && wc == 3) undefType[w[i + 2]] = w[i + 1];
        if (op == kOpFunction && firstFunction == 0) firstFunction = i;
        if (op == kOpPhi) phis.push_back(i);
        i += wc;
    }
    if (firstFunction == 0) return false;
    std::map<uint32_t, uint32_t> undefOf;
    std::vector<uint32_t> added;
    for (size_t i : phis) {
        const uint32_t wc = w[i] >> 16, ty = w[i + 1];
        for (size_t k = i + 3; k + 1 < i + wc; k += 2) {
            auto u = undefType.find(w[k]);
            if (u == undefType.end() || u->second == ty) continue;
            auto have = undefOf.find(ty);
            if (have == undefOf.end()) {
                const uint32_t id = w[3]++;
                have = undefOf.insert({ty, id}).first;
                added.insert(added.end(), {(3u << 16) | kOpUndef, ty, id});
            }
            w[k] = have->second;
        }
    }
    if (added.empty()) return false;
    w.insert(w.begin() + firstFunction, added.begin(), added.end());
    bytes.resize(w.size() * 4);
    std::memcpy(bytes.data(), w.data(), bytes.size());
    return true;
}

// Turns each OpFAdd of an accumulator and an OpFConvert of an f16 OpDot (the "$d2" lowering's
// pattern) into OpFDot2MixAcc32VALVE, and declares the capability and extension it needs.
// A module without the pattern is untouched. True if anything changed.
static bool rewriteMixedDot(std::vector<uint8_t>& bytes) {
    if (bytes.size() < 20 || (bytes.size() % 4) != 0) return false;
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), bytes.size());
    if (w[0] != 0x07230203u) return false;
    constexpr uint32_t kOpCapability = 17, kOpTypeFloat = 22, kOpFConvert = 115, kOpFAdd = 129,
                       kOpDot = 148, kOpFDot2MixAcc32VALVE = 6916, kCapDotF16AccF32 = 6912,
                       kOpExtension = 10;
    std::set<uint32_t> halfTypes;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> dots;   // OpDot id -> its two vectors
    std::map<uint32_t, uint32_t> converts;                    // OpFConvert id -> its source
    std::vector<size_t> adds;
    size_t lastCapability = 0;
    for (size_t i = 5; i < w.size();) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
        if (wc == 0 || i + wc > w.size()) return false;
        if (op == kOpCapability) lastCapability = i;
        if (op == kOpTypeFloat && wc >= 3 && w[i + 2] == 16) halfTypes.insert(w[i + 1]);
        if (op == kOpDot && wc == 5 && halfTypes.count(w[i + 1])) dots[w[i + 2]] = {w[i + 3], w[i + 4]};
        if (op == kOpFConvert && wc == 4) converts[w[i + 2]] = w[i + 3];
        if (op == kOpFAdd && wc == 5) adds.push_back(i);
        i += wc;
    }
    if (dots.empty() || lastCapability == 0) return false;
    std::map<size_t, std::vector<uint32_t>> replace;
    for (size_t i : adds) {
        const uint32_t x = w[i + 3], y = w[i + 4];
        for (int side = 0; side < 2; ++side) {
            const uint32_t conv = side == 0 ? y : x, acc = side == 0 ? x : y;
            auto c = converts.find(conv);
            if (c == converts.end()) continue;
            auto d = dots.find(c->second);
            if (d == dots.end()) continue;
            replace[i] = {(6u << 16) | kOpFDot2MixAcc32VALVE, w[i + 1], w[i + 2],
                          d->second.first, d->second.second, acc};
            break;
        }
    }
    if (replace.empty()) return false;
    const std::string ext = "SPV_VALVE_mixed_float_dot_product";
    std::vector<uint32_t> extWords((ext.size() + 4) / 4, 0u);
    std::memcpy(extWords.data(), ext.data(), ext.size());
    std::vector<uint32_t> out(w.begin(), w.begin() + 5);
    for (size_t i = 5; i < w.size();) {
        const uint32_t wc = w[i] >> 16;
        auto r = replace.find(i);
        if (r != replace.end()) out.insert(out.end(), r->second.begin(), r->second.end());
        else out.insert(out.end(), w.begin() + i, w.begin() + i + wc);
        if (i == lastCapability) {
            out.push_back((2u << 16) | kOpCapability);
            out.push_back(kCapDotF16AccF32);
            out.push_back(((uint32_t) (1 + extWords.size()) << 16) | kOpExtension);
            out.insert(out.end(), extWords.begin(), extWords.end());
        }
        i += wc;
    }
    bytes.resize(out.size() * 4);
    std::memcpy(bytes.data(), out.data(), bytes.size());
    return true;
}

// Narrows every OpControlBarrier whose memory scope is Device (only subgroupBarrier emits
// one) to Subgroup execution and memory scope. True if anything changed.
static bool scopeSubgroupBarriers(std::vector<uint8_t>& bytes) {
    if (bytes.size() < 20 || (bytes.size() % 4) != 0) return false;
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), bytes.size());
    if (w[0] != 0x07230203u) return false;
    constexpr uint32_t kOpConstant = 43, kOpControlBarrier = 224;
    constexpr uint32_t kScopeDevice = 1, kScopeSubgroup = 3;
    std::map<uint32_t, size_t> constAt;
    std::map<uint32_t, uint32_t> constValue, constType;
    std::vector<size_t> barriers;
    for (size_t i = 5; i < w.size();) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
        if (wc == 0 || i + wc > w.size()) return false;
        if (op == kOpConstant && wc == 4) {
            constAt[w[i + 2]] = i;
            constValue[w[i + 2]] = w[i + 3];
            constType[w[i + 2]] = w[i + 1];
        } else if (op == kOpControlBarrier && wc == 4) {
            barriers.push_back(i);
        }
        i += wc;
    }
    std::vector<size_t> narrow;
    uint32_t deviceId = 0;
    for (size_t i : barriers) {
        auto v = constValue.find(w[i + 2]);
        if (v != constValue.end() && v->second == kScopeDevice) {
            narrow.push_back(i);
            deviceId = w[i + 2];
        }
    }
    if (narrow.empty()) return false;
    uint32_t newId = w[3];
    w[3] = newId + 1;
    for (size_t i : narrow) { w[i + 1] = newId; w[i + 2] = newId; }
    uint32_t c[4] = {(4u << 16) | kOpConstant, constType[deviceId], newId, kScopeSubgroup};
    w.insert(w.begin() + (constAt[deviceId] + 4), c, c + 4);
    bytes.resize(w.size() * 4);
    std::memcpy(bytes.data(), w.data(), bytes.size());
    return true;
}

// Repoints every OpControlBarrier at one new WorkgroupMemory|AcquireRelease (0x108) uint
// constant: LLVM 23 emits the SequentiallyConsistent semantics Vulkan forbids. A new
// constant, since a user literal could share the existing one. True if anything changed.
bool fixupControlBarriers(std::vector<uint8_t>& bytes) {
    if (bytes.size() < 20 || (bytes.size() % 4) != 0) return false;
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), bytes.size());
    if (w[0] != 0x07230203u) return false;  // SPIR-V magic (little-endian)

    constexpr uint32_t kOpConstant = 43, kOpControlBarrier = 224;
    constexpr uint32_t kVulkanSemantics = 0x108;  // WorkgroupMemory|AcquireRelease

    std::vector<size_t> barrierSemOperand;          // word idx of each semantics operand
    std::map<uint32_t, size_t> constInstStart;      // const result id -> its instr word idx
    std::map<uint32_t, uint32_t> constTypeId;       // const result id -> its type id

    for (size_t i = 5; i < w.size();) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
        if (wc == 0 || i + wc > w.size()) return false;  // malformed — leave alone
        if (op == kOpConstant && wc >= 4) {
            constInstStart[w[i + 2]] = i;
            constTypeId[w[i + 2]] = w[i + 1];
        } else if (op == kOpControlBarrier && wc == 4) {
            barrierSemOperand.push_back(i + 3);
        }
        i += wc;
    }
    if (barrierSemOperand.empty()) return false;

    // The uint type and an insertion point both come from the first barrier's current
    // semantics constant, which is module-level because a function references it.
    uint32_t curSemId = w[barrierSemOperand[0]];
    auto itType = constTypeId.find(curSemId);
    auto itPos = constInstStart.find(curSemId);
    if (itType == constTypeId.end() || itPos == constInstStart.end()) return false;

    uint32_t newId = w[3];   // current bound is the next free id
    w[3] = newId + 1;        // reserve it
    for (size_t idx : barrierSemOperand) w[idx] = newId;  // repoint (before insert)

    uint32_t newConst[4] = {(4u << 16) | kOpConstant, itType->second, newId,
                            kVulkanSemantics};
    w.insert(w.begin() + (itPos->second + 4), newConst, newConst + 4);

    bytes.resize(w.size() * 4);
    std::memcpy(bytes.data(), w.data(), bytes.size());
    return true;
}

// Repoints each atomic's memory semantics that carry storage-class bits and no ordering (LLVM's
// monotonic) at a new 0 constant, plain Relaxed, which is what Vulkan accepts. True if any changed.
bool relaxStorageOnlyAtomicSemantics(std::vector<uint8_t>& bytes) {
    if (bytes.size() < 20 || (bytes.size() % 4) != 0) return false;
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), bytes.size());
    if (w[0] != 0x07230203u) return false;
    constexpr uint32_t kOpConstant = 43, kOrderBits = 0x1E, kStorageBits = 0x40 | 0x100 | 0x800 | 0x1000;
    std::map<uint32_t, size_t> constAt;
    std::map<uint32_t, uint32_t> constValue, constType;
    std::vector<size_t> semOperands;
    for (size_t i = 5; i < w.size();) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
        if (wc == 0 || i + wc > w.size()) return false;
        if (op == kOpConstant && wc == 4) {
            constAt[w[i + 2]] = i;
            constType[w[i + 2]] = w[i + 1];
            constValue[w[i + 2]] = w[i + 3];
        } else if (op == 228 && wc >= 5) {                       // OpAtomicStore
            semOperands.push_back(i + 3);
        } else if ((op == 227 || op == 229 || (op >= 232 && op <= 242) || op == 5614 || op == 5615
                    || op == 6035) && wc >= 6) {                 // loads and read-modify-writes
            semOperands.push_back(i + 5);
        } else if ((op == 230 || op == 231) && wc >= 7) {      // compare-exchange, both semantics
            semOperands.push_back(i + 5);
            semOperands.push_back(i + 6);
        }
        i += wc;
    }
    std::vector<size_t> fix;
    for (size_t at : semOperands) {
        auto v = constValue.find(w[at]);
        if (v != constValue.end() && (v->second & kStorageBits) && !(v->second & kOrderBits)) fix.push_back(at);
    }
    if (fix.empty()) return false;
    const size_t pos = constAt[w[fix[0]]];
    const uint32_t type = constType[w[fix[0]]];
    const uint32_t newId = w[3];
    w[3] = newId + 1;
    for (size_t at : fix) w[at] = newId;
    const uint32_t zero[4] = {(4u << 16) | kOpConstant, type, newId, 0};
    w.insert(w.begin() + (pos + 4), zero, zero + 4);
    bytes.resize(w.size() * 4);
    std::memcpy(bytes.data(), w.data(), bytes.size());
    return true;
}

// Makes the workgroup size a spec constant the launch's `block` dims set at pipeline
// creation, LLVM 23 having no IR path to a spec-constant LocalSizeId: three
// OpSpecConstant uint plus a composite decorated BuiltIn WorkgroupSize override it.
// A load of a workgroup-dim witness becomes an OpCopyObject of that dim's constant.
bool injectWorkgroupSizeSpecConstant(std::vector<uint8_t>& bytes) {
    if (bytes.size() < 20 || (bytes.size() % 4) != 0) return false;
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), bytes.size());
    if (w[0] != 0x07230203u) return false;

    constexpr uint32_t kOpName = 5, kOpExecMode = 16, kOpTypeInt = 21, kOpTypeVector = 23,
                       kOpFunction = 54, kOpSpecConstant = 50,
                       kOpSpecConstComposite = 51, kOpDecorate = 71, kOpLoad = 61,
                       kOpCopyObject = 83;
    constexpr uint32_t kLocalSize = 17, kSpecId = 1, kBuiltIn = 11,
                       kWorkgroupSize = 25;

    uint32_t uintTy = 0, v3uintTy = 0;
    uint32_t defX = 64, defY = 1, defZ = 1;
    size_t decoEnd = 0;      // word idx just past the last OpDecorate/OpMemberDecorate
    size_t firstFn = 0;      // word idx of the first OpFunction
    bool sawLocalSize = false;
    std::map<uint32_t, uint32_t> dimOfWitness;

    for (size_t i = 5; i < w.size();) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
        if (wc == 0 || i + wc > w.size()) return false;
        if (op == kOpName && wc >= 3) {
            const char* s = reinterpret_cast<const char*>(&w[i + 2]);
            size_t maxLen = (wc - 2) * 4;
            size_t len = strnlen(s, maxLen);
            size_t plen = std::strlen(kWorkgroupDimWitness);
            if (len == plen + 1 && std::strncmp(s, kWorkgroupDimWitness, plen) == 0 &&
                s[plen] >= '0' && s[plen] <= '2')
                dimOfWitness[w[i + 1]] = (uint32_t) (s[plen] - '0');
        } else if (op == kOpExecMode && wc >= 6 && w[i + 2] == kLocalSize) {
            defX = w[i + 3]; defY = w[i + 4]; defZ = w[i + 5];
            sawLocalSize = true;
        } else if (op == kOpTypeInt && wc >= 4 && w[i + 2] == 32 && w[i + 3] == 0) {
            if (!uintTy) uintTy = w[i + 1];
        } else if (op == kOpTypeVector && wc == 4 && w[i + 3] == 3 &&
                   w[i + 2] == uintTy) {
            if (!v3uintTy) v3uintTy = w[i + 1];
        } else if (op >= 71 && op <= 76) {        // any OpDecorate* / OpMemberDecorate
            decoEnd = i + wc;
        } else if (op == kOpFunction) {
            firstFn = i;
            break;                                 // types/constants/decos all precede
        }
        i += wc;
    }
    if (!sawLocalSize || !uintTy || decoEnd == 0 || firstFn == 0) return false;

    uint32_t idX = w[3], idY = idX + 1, idZ = idX + 2, idWg = idX + 3;
    uint32_t nextId = idX + 4;
    std::vector<uint32_t> mkType;     // an OpTypeVector to insert if v3uint absent
    if (!v3uintTy) {
        v3uintTy = nextId++;
        mkType = {(4u << 16) | kOpTypeVector, v3uintTy, uintTy, 3u};
    }
    w[3] = nextId;

    std::vector<uint32_t> consts;
    auto specConst = [&](uint32_t id, uint32_t def) {
        consts.insert(consts.end(),
                      {(4u << 16) | kOpSpecConstant, uintTy, id, def});
    };
    consts.insert(consts.end(), mkType.begin(), mkType.end());
    specConst(idX, defX); specConst(idY, defY); specConst(idZ, defZ);
    consts.insert(consts.end(),
                  {(6u << 16) | kOpSpecConstComposite, v3uintTy, idWg,
                   idX, idY, idZ});

    std::vector<uint32_t> decos = {
        (4u << 16) | kOpDecorate, idX, kSpecId, 0u,
        (4u << 16) | kOpDecorate, idY, kSpecId, 1u,
        (4u << 16) | kOpDecorate, idZ, kSpecId, 2u,
        (4u << 16) | kOpDecorate, idWg, kBuiltIn, kWorkgroupSize};

    // The later block (constants, at firstFn) goes in first so decoEnd stays valid.
    w.insert(w.begin() + firstFn, consts.begin(), consts.end());
    w.insert(w.begin() + decoEnd, decos.begin(), decos.end());

    if (!dimOfWitness.empty()) {
        const uint32_t dimId[3] = {idX, idY, idZ};
        std::vector<uint32_t> out(w.begin(), w.begin() + 5);
        for (size_t i = 5; i < w.size();) {
            uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
            if (wc == 0 || i + wc > w.size()) return false;
            auto d = op == kOpLoad && wc >= 4 ? dimOfWitness.find(w[i + 3]) : dimOfWitness.end();
            if (d != dimOfWitness.end() && w[i + 1] == uintTy)
                out.insert(out.end(), {(4u << 16) | kOpCopyObject, w[i + 1], w[i + 2],
                                       dimId[d->second]});
            else
                out.insert(out.end(), w.begin() + i, w.begin() + i + wc);
            i += wc;
        }
        w.swap(out);
    }

    bytes.resize(w.size() * 4);
    std::memcpy(bytes.data(), w.data(), bytes.size());
    return true;
}

// Makes a dynamic shared array's LENGTH a spec constant (SpecId 3) set from the launch's
// sharedBytes: the array is found by its `cajeta_dynsh_…` OpName and its OpTypeArray
// length operand repointed, so it is sized at pipeline creation.
constexpr uint32_t kSpecIdDynShared = 3;   // 0/1/2 are the workgroup-size dims
bool injectDynamicSharedSpecConstant(std::vector<uint8_t>& bytes) {
    if (bytes.size() < 20 || (bytes.size() % 4) != 0) return false;
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), bytes.size());
    if (w[0] != 0x07230203u) return false;

    constexpr uint32_t kOpName = 5, kOpDecorate = 71, kOpTypeArray = 28,
                       kOpTypePointer = 32, kOpConstant = 43, kOpVariable = 59,
                       kOpSpecConstant = 50, kSpecId = 1;

    uint32_t dynVar = 0;
    std::map<uint32_t, uint32_t> varType;       // OpVariable result -> result type
    std::map<uint32_t, uint32_t> ptrPointee;    // OpTypePointer result -> pointee
    std::map<uint32_t, size_t> arrLenWord;      // OpTypeArray result -> length-operand word idx
    std::map<uint32_t, uint32_t> constType;     // OpConstant result -> type
    std::map<uint32_t, uint32_t> constVal;      // OpConstant result -> literal
    size_t firstFn = 0, decoEnd = 0;
    for (size_t i = 5; i < w.size();) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
        if (wc == 0 || i + wc > w.size()) return false;
        if (op == kOpName && wc >= 3) {
            const char* s = reinterpret_cast<const char*>(&w[i + 2]);
            size_t maxLen = (wc - 2) * 4;
            if (strnlen(s, maxLen) < maxLen &&
                std::string(s).find("cajeta_dynsh_") != std::string::npos)
                dynVar = w[i + 1];
        } else if (op == kOpVariable && wc >= 3) {
            varType[w[i + 2]] = w[i + 1];
        } else if (op == kOpTypePointer && wc == 4) {
            ptrPointee[w[i + 1]] = w[i + 3];
        } else if (op == kOpTypeArray && wc == 4) {
            arrLenWord[w[i + 1]] = i + 3;
        } else if (op == kOpConstant && wc >= 4) {
            constType[w[i + 2]] = w[i + 1];
            constVal[w[i + 2]] = w[i + 3];
        } else if (op >= 71 && op <= 76) {
            decoEnd = i + wc;
        } else if ((w[i] & 0xFFFFu) == 54 /*OpFunction*/) {   // section 9 ends
            firstFn = i; break;
        }
        i += wc;
    }
    if (!dynVar || decoEnd == 0 || firstFn == 0) return false;
    auto vt = varType.find(dynVar);
    if (vt == varType.end()) return false;
    auto pp = ptrPointee.find(vt->second);
    if (pp == ptrPointee.end()) return false;
    auto al = arrLenWord.find(pp->second);
    if (al == arrLenWord.end()) return false;
    uint32_t lenConst = w[al->second];
    auto ct = constType.find(lenConst);
    auto cv = constVal.find(lenConst);
    if (ct == constType.end() || cv == constVal.end()) return false;

    uint32_t newId = w[3];
    w[3] = newId + 1;
    w[al->second] = newId;                          // repoint the array length

    uint32_t spec[4] = {(4u << 16) | kOpSpecConstant, ct->second, newId,
                        cv->second};                // default = the baked length
    uint32_t deco[4] = {(4u << 16) | kOpDecorate, newId, kSpecId,
                        kSpecIdDynShared};
    // Types and constants cannot forward-reference, so the spec constant goes just before
    // the array; a decoration may, so it goes at decoEnd.
    size_t arrStart = al->second - 3;               // OpTypeArray instruction start
    w.insert(w.begin() + arrStart, spec, spec + 4); // before the array (later pos)
    w.insert(w.begin() + decoEnd, deco, deco + 4);  // decoEnd < arrStart, unshifted

    bytes.resize(w.size() * 4);
    std::memcpy(bytes.data(), w.data(), bytes.size());
    return true;
}

// Turns ONE user spec-constant witness — a Private OpVariable named `cajeta_spec_<id>`
// seeded with the compile-time default — into a real OpSpecConstant, repointing the
// variable's initializer at it. Patches the FIRST unpatched witness.
bool injectOneUserSpecConstant(std::vector<uint8_t>& bytes) {
    if (bytes.size() < 20 || (bytes.size() % 4) != 0) return false;
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), bytes.size());
    if (w[0] != 0x07230203u) return false;

    constexpr uint32_t kOpName = 5, kOpDecorate = 71, kOpConstant = 43,
                       kOpVariable = 59, kOpSpecConstant = 50, kOpFunction = 54,
                       kSpecId = 1;

    std::map<uint32_t, uint32_t> nameSpecId;   // OpVariable result -> specId (from name)
    std::map<uint32_t, size_t> varInitWord;    // OpVariable result -> initializer-operand word
    std::map<uint32_t, uint32_t> constType;    // OpConstant result -> type id
    std::map<uint32_t, uint32_t> constVal;     // OpConstant result -> literal
    size_t firstFn = 0, decoEnd = 0;
    for (size_t i = 5; i < w.size();) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
        if (wc == 0 || i + wc > w.size()) return false;
        if (op == kOpName && wc >= 3) {
            const char* s = reinterpret_cast<const char*>(&w[i + 2]);
            size_t maxLen = (wc - 2) * 4;
            if (strnlen(s, maxLen) < maxLen) {
                std::string nm(s);
                const std::string pfx = "cajeta_spec_";
                if (nm.size() > pfx.size() &&
                    nm.compare(0, pfx.size(), pfx) == 0) {
                    uint32_t sid = 0;
                    bool ok = true;
                    for (size_t k = pfx.size(); k < nm.size(); ++k) {
                        if (nm[k] < '0' || nm[k] > '9') { ok = false; break; }
                        sid = sid * 10 + (uint32_t) (nm[k] - '0');
                    }
                    if (ok) nameSpecId[w[i + 1]] = sid;
                }
            }
        } else if (op == kOpVariable && wc >= 5) {   // OpVariable WITH initializer
            // OpVariable <result-type> <result> <storage-class> <initializer>
            varInitWord[w[i + 2]] = i + 4;
        } else if (op == kOpConstant && wc >= 4) {
            constType[w[i + 2]] = w[i + 1];
            constVal[w[i + 2]] = w[i + 3];
        } else if (op >= 71 && op <= 76) {           // any OpDecorate* / member
            decoEnd = i + wc;
        } else if (op == kOpFunction) {
            firstFn = i; break;
        }
        i += wc;
    }
    if (decoEnd == 0 || firstFn == 0) return false;

    // A patched variable's initializer is an OpSpecConstant, absent from constVal, so
    // this lookup skips it and finds the first unpatched witness.
    for (const auto& kv : nameSpecId) {
        auto iw = varInitWord.find(kv.first);
        if (iw == varInitWord.end()) continue;
        uint32_t initId = w[iw->second];
        auto ct = constType.find(initId);
        auto cv = constVal.find(initId);
        if (ct == constType.end() || cv == constVal.end()) continue;

        uint32_t newId = w[3];
        w[3] = newId + 1;
        w[iw->second] = newId;                       // repoint the initializer

        uint32_t spec[4] = {(4u << 16) | kOpSpecConstant, ct->second, newId,
                            cv->second};             // default = the witness seed
        uint32_t deco[4] = {(4u << 16) | kOpDecorate, newId, kSpecId, kv.second};
        // The spec constant goes just before the OpVariable that references it; the
        // decoration goes at decoEnd, which is earlier and so unshifted by that insert.
        size_t varStart = iw->second - 4;            // OpVariable instruction start
        w.insert(w.begin() + varStart, spec, spec + 4);
        w.insert(w.begin() + decoEnd, deco, deco + 4);

        bytes.resize(w.size() * 4);
        std::memcpy(bytes.data(), w.data(), bytes.size());
        return true;
    }
    return false;
}

// Patch every user spec-constant witness (Spec.geti). No-op without any.
bool injectUserSpecConstants(std::vector<uint8_t>& bytes) {
    bool any = false;
    while (injectOneUserSpecConstant(bytes)) any = true;
    return any;
}

// A SPIR-V TargetMachine for an explicit triple, initializing the target registry: the
// per-stage and compute entry points both funnel through here.
std::unique_ptr<llvm::TargetMachine>
createTargetMachineForTriple(const std::string& tripleStr) {
    ensureTargetsInitialized();

    llvm::Triple triple(tripleStr);
    std::string error;
    const llvm::Target* target =
        llvm::TargetRegistry::lookupTarget(triple, error);
    if (!target) {
        llvm::errs() << "cajeta.xpu.vulkan: spirv target not available for "
                     << tripleStr << ": " << error << "\n";
        return nullptr;
    }

    llvm::TargetOptions opt;
    // The default reloc model is right: SPIR-V is not position-independent.
    llvm::TargetMachine* tm = target->createTargetMachine(
        triple, /*CPU=*/"", /*Features=*/"", opt, /*RM=*/std::nullopt);
    return std::unique_ptr<llvm::TargetMachine>(tm);
}

} // namespace

std::unique_ptr<llvm::TargetMachine>
createSpirvTargetMachine(const std::string& /*arch*/) {
    return createTargetMachineForTriple(kSpirvTriple);
}

void configureDeviceModule(llvm::Module& m, llvm::TargetMachine& tm) {
    m.setTargetTriple(llvm::Triple(kSpirvTriple));
    m.setDataLayout(tm.createDataLayout());
}

const char* spirvStageEnv(ShaderStage stage) {
    switch (stage) {
        case ShaderStage::Compute:     return "compute";
        case ShaderStage::Vertex:      return "vertex";
        case ShaderStage::Fragment:    return "pixel";
        case ShaderStage::Geometry:    return "geometry";
        case ShaderStage::TessControl: return "hull";
        case ShaderStage::TessEval:    return "domain";
        case ShaderStage::Mesh:        return "mesh";
        case ShaderStage::Task:        return "amplification";
    }
    return "compute";
}

std::string spirvStageTriple(ShaderStage stage, const std::string& arch) {
    return std::string("spirv-unknown-") + arch + "-" + spirvStageEnv(stage);
}

const char* hlslShaderAttr(ShaderStage stage) {
    // The attribute spelling coincides with the triple env token: both are stage names.
    return spirvStageEnv(stage);
}

std::unique_ptr<llvm::TargetMachine>
createSpirvTargetMachineForStage(ShaderStage stage, const std::string& arch) {
    return createTargetMachineForTriple(spirvStageTriple(stage, arch));
}

void configureDeviceModuleForStage(llvm::Module& m, llvm::TargetMachine& tm,
                                   ShaderStage stage, const std::string& arch) {
    m.setTargetTriple(llvm::Triple(spirvStageTriple(stage, arch)));
    m.setDataLayout(tm.createDataLayout());
}

std::string emitSpirvText(llvm::Module& deviceModule, llvm::TargetMachine& tm,
                          std::string* failure) {
    llvm::SmallString<0> buf;
    if (!emitToBuffer(deviceModule, tm, llvm::CodeGenFileType::AssemblyFile,
                      buf, failure)) {
        return {};
    }
    std::string text(buf.begin(), buf.end());
    const std::string marker =
        std::string("UserSemantic \"") + kNoContractMarker + "\"";
    for (size_t at = text.find(marker); at != std::string::npos;
         at = text.find(marker, at))
        text.replace(at, marker.size(), "NoContraction");
    return text;
}

std::vector<uint8_t> emitSpirv(llvm::Module& deviceModule,
                               llvm::TargetMachine& tm, std::string* failure) {
    llvm::SmallString<0> buf;
    if (!emitToBuffer(deviceModule, tm, llvm::CodeGenFileType::ObjectFile,
                      buf, failure)) {
        return {};
    }
    std::vector<uint8_t> spirv(buf.begin(), buf.end());
    // Each of these word-stream fixups is a no-op on a kernel that lacks its feature.
    decorateNoContraction(spirv);
    retypePhiUndefs(spirv);
    rewriteMixedDot(spirv);
    scopeSubgroupBarriers(spirv);
    fixupControlBarriers(spirv);
    relaxStorageOnlyAtomicSemantics(spirv);
    injectWorkgroupSizeSpecConstant(spirv);
    injectDynamicSharedSpecConstant(spirv);
    injectUserSpecConstants(spirv);
    // CAJETA_XPU_DUMP_SPV=<dir>: the FINAL binary, exactly what vkCreateShaderModule
    // receives, so spirv-val triage sees the driver's input and not an approximation.
    if (const char* dumpDir = std::getenv("CAJETA_XPU_DUMP_SPV")) {
        std::string name = "module";
        for (auto& f : deviceModule) {
            if (!f.isDeclaration()) { name = f.getName().str(); break; }
        }
        std::error_code ec;
        llvm::raw_fd_ostream spvOut(
            std::string(dumpDir) + "/" + name + ".spv", ec);
        if (!ec) spvOut.write(reinterpret_cast<const char*>(spirv.data()),
                              spirv.size());
    }
    return spirv;
}

} // namespace vulkan
} // namespace xpu
} // namespace cajeta
