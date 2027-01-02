// Shared @Kernel AST -> device llvm::Function lowering; see KernelLowering.h.

#include "../core/KernelManifest.h"
#include "../core/XpuKernelGate.h"
#include "../reference/KernelInterpreter.h"
#include "KernelLowering.h"
#include "LoweringTarget.h"
#include "AlignmentProof.h"
#include "WorkgroupUniformity.h"

#include "../../method/Method.h"
#include "../../type/FormalParameter.h"
#include "../../type/CajetaType.h"
#include "../../type/CajetaClass.h"
#include "../../type/CajetaArray.h"
#include "../../type/CajetaVector.h"
#include "../../type/CajetaMatrix.h"
#include "../../type/CajetaQuaternion.h"
#include "../../type/CajetaFunctionType.h"
#include "../../type/CajetaConstantType.h"
#include "../../type/VectorOps.h"
#include "../../type/MatrixOps.h"
#include "../../type/QuaternionOps.h"
#include "../core/XpuAttributes.h"
#include "../core/XpuKernelAttr.h"
#include "../core/KernelArgTrait.h"
#include "../core/KernelAccess.h"
#include "../../error/Exception.h"

#include "../../asn/AbstractSyntaxNode.h"
#include "../../asn/Block.h"
#include "../../asn/Statement.h"
#include "../../asn/LocalVariableDeclaration.h"
#include "../../asn/VariableDeclarator.h"
#include "../../asn/expression/Expression.h"
#include "../../asn/expression/Identifier.h"
#include "../../asn/expression/MethodCallExpression.h"
#include "../../asn/expression/BinaryOpExpression.h"
#include "../../asn/expression/OperatorDispatch.h"
#include "../../ownership/TitleClassifier.h"
#include "../../asn/expression/LiteralExpression.h"
#include "../../asn/expression/NewExpression.h"
#include "../../asn/expression/CreatorRest.h"
#include "../../asn/expression/DotExpression.h"
#include "../../asn/expression/CallExpression.h"
#include "../../type/StructureProperty.h"

#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/Support/Error.h"

#include <cmath>
#include <algorithm>
#include <fstream>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace cajeta {
namespace xpu {

// Global thread index for dimension `dim`: workgroupId * workgroupDim +
// threadId. The identity holds on NVPTX and AMDGPU alike, so it lives in the
// shared base; a backend with a native global-id intrinsic overrides it.
llvm::Value* LoweringTarget::globalId(llvm::IRBuilderBase& b, llvm::Module& m,
                                      unsigned dim) {
    llvm::Value* wid = workgroupId(b, m, dim);
    llvm::Value* wdim = workgroupDim(b, m, dim);
    llvm::Value* tid = threadId(b, m, dim);
    return b.CreateAdd(b.CreateMul(wid, wdim), tid, "gid");
}

// Apply the CAJETA_GPU_<FEATURE>_IMPL override to a per-backend base tier:
// "software" gives Portable, "native" gives Native, anything else keeps `base`.
// The compile-time twin of caj_resolve_as_impl; read here and only here.
LoweringTarget::ImplTier resolveImplTier(const char* feature,
                                         LoweringTarget::ImplTier base) {
    std::string var = std::string("CAJETA_GPU_") + feature + "_IMPL";
    const char* env = std::getenv(var.c_str());
    if (env && *env) {
        if (std::string(env) == "software") return LoweringTarget::ImplTier::Portable;
        if (std::string(env) == "native")   return LoweringTarget::ImplTier::Native;
    }
    return base;
}

// Defined far below (after the anonymous-namespace block); forward-declared in
// cajeta::xpu so DeviceLowerer (in that block) can lower @Device helpers.
static std::vector<LoweringTarget::KernelParam> collectParams(
        const MethodPtr& method, llvm::LLVMContext& ctx);

namespace {

// The cajeta spelling of a scalar device type.
std::string cajetaScalarName(llvm::Type* t, bool isSigned) {
    if (t->isHalfTy()) return "float16";
    if (t->isBFloatTy()) return "bfloat16";
    if (t->isFloatTy()) return "float32";
    if (t->isDoubleTy()) return "float64";
    if (t->isIntegerTy(1)) return "boolean";
    if (t->isIntegerTy())
        return std::string(isSigned ? "int" : "uint") + std::to_string(t->getIntegerBitWidth());
    return "a non-scalar type";
}

[[noreturn]] void unsupported(const std::string& what) {
    throw cajeta::Exception(
        "XPU kernel lowering: unsupported construct — " + what,
        "XPU-N01");
}

// addrspace(1) is device global memory and addrspace(3) workgroup/shared;
// NVPTX and AMDGPU agree on both, so these are shared, not a fork point.
constexpr unsigned kGlobalAS = 1;
constexpr unsigned kSharedAS = 3;

// Map a primitive CajetaType to a device LLVM scalar type, built fresh in the
// device context (NOT CajetaType::getLlvmType(), whose cache is bound to the
// host context). Returns nullptr for non-primitives.
llvm::Type* deviceScalarType(const CajetaTypePtr& t, llvm::LLVMContext& ctx) {
    if (!t) return nullptr;
    CajetaTypeFlags f = t->getTypeFlags();
    if (!(f & PRIMITIVE_FLAG)) return nullptr;
    if (f & FLOAT_FLAG) {
        if (f & BIT_64_FLAG) return llvm::Type::getDoubleTy(ctx);
        if (f & BIT_16_FLAG) {
            // The type-ID byte lives in bits 32-39, so the mask must be 64-bit:
            // `unsigned long` is 32-bit on Windows (LLP64) and truncates it to
            // 0, misclassifying bfloat16 as half.
            constexpr CajetaTypeFlags kIdMask = 0x000000FF00000000ULL;
            return (f & kIdMask) == BFLOAT16_ID
                ? llvm::Type::getBFloatTy(ctx) : llvm::Type::getHalfTy(ctx);
        }
        return llvm::Type::getFloatTy(ctx);            // BIT_32 default
    }
    if (f & INT_FLAG) {
        if (f & BIT_64_FLAG) return llvm::Type::getInt64Ty(ctx);
        if (f & BIT_32_FLAG) return llvm::Type::getInt32Ty(ctx);
        if (f & BIT_16_FLAG) return llvm::Type::getInt16Ty(ctx);
        if (f & BIT_8_FLAG)  return llvm::Type::getInt8Ty(ctx);
        return llvm::Type::getInt1Ty(ctx);             // boolean (no BIT flag)
    }
    return nullptr;
}

// Map a Vector<T,N> to a device LLVM `<N x T>`, built fresh in the device
// context; nullptr when `t` is not a CajetaVector of a device scalar.
llvm::Type* deviceVectorType(const CajetaTypePtr& t, llvm::LLVMContext& ctx) {
    auto vec = std::dynamic_pointer_cast<CajetaVector>(t);
    if (!vec) return nullptr;
    llvm::Type* elem = deviceScalarType(vec->getElementType(), ctx);
    if (!elem) return nullptr;
    // FixedVectorType::get(elem, 0) asserts in a debug LLVM; reject N == 0.
    if (vec->getLanes() == 0)
        throw cajeta::Exception(
            "XPU kernel lowering: Vector<T, 0> has no lanes Ã¢ÂÂ N must be > 0",
            "XPU-N01");
    return llvm::FixedVectorType::get(elem, vec->getLanes());
}

// Map a Matrix<T,R,C> to a device LLVM `<R*C x T>` (flat row-major), built
// fresh in the device context; nullptr when `t` is not a CajetaMatrix.
llvm::Type* deviceMatrixType(const CajetaTypePtr& t, llvm::LLVMContext& ctx) {
    auto mat = std::dynamic_pointer_cast<CajetaMatrix>(t);
    if (!mat) return nullptr;
    llvm::Type* elem = deviceScalarType(mat->getElementType(), ctx);
    if (!elem) return nullptr;
    if (mat->getRows() == 0 || mat->getCols() == 0)
        throw cajeta::Exception(
            "XPU kernel lowering: Matrix<T,0,..> / <..,0> has no lanes",
            "XPU-N01");
    return llvm::FixedVectorType::get(elem, mat->getRows() * mat->getCols());
}

// Map a Quaternion<T> to a device LLVM `<4 x T>` (w, x, y, z), or nullptr when
// `t` is not a CajetaQuaternion. The slot type is shared with Vector<T,4>.
llvm::Type* deviceQuaternionType(const CajetaTypePtr& t, llvm::LLVMContext& ctx) {
    auto q = std::dynamic_pointer_cast<CajetaQuaternion>(t);
    if (!q) return nullptr;
    llvm::Type* elem = deviceScalarType(q->getElementType(), ctx);
    if (!elem) return nullptr;
    return llvm::FixedVectorType::get(elem, 4);
}

bool isBufferType(const CajetaTypePtr& t) {
    if (!t) return false;
    const std::string& c = t->toCanonical();
    static const std::string kPrefix = "cajeta.xpu.KernelBuffer";
    return c.compare(0, kPrefix.size(), kPrefix) == 0;
}

bool typeIsSigned(const CajetaTypePtr& t) {
    return t && (t->getTypeFlags() & SIGNED_FLAG);
}

// Device layout of a POD struct kernel param: its primitive fields in
// declaration order, with the host vtable word at slot 0 stripped (as the
// launch-site marshaller does). `type` is null when `t` is not a POD struct.
struct DeviceStructInfo {
    llvm::StructType* type = nullptr;
    // `sub` is non-empty only for a nested @ValueType field: its own field map,
    // so `param.vfield.subfield` resolves to a multi-index extractvalue.
    // `span` is nonzero only for a piece this class holds: the held piece's own fields sit flat
    // in this struct from `index`, `span` of them, and `type` is the held piece's struct.
    struct Field {
        unsigned index;
        llvm::Type* type;
        bool isSigned;
        std::map<std::string, Field> sub;
        unsigned span = 0;
    };
    std::map<std::string, Field> fields;
};

DeviceStructInfo deviceStructInfo(const CajetaTypePtr& t, llvm::LLVMContext& ctx) {
    DeviceStructInfo info;
    auto cls = std::dynamic_pointer_cast<CajetaClass>(t);
    if (!cls) return info;
    if (cls->isInterface() || isBufferType(t)) return info;
    if (cls->countInheritedFields() != 0) return info;   // no inheritance v1
    std::vector<llvm::Type*> ftys;
    unsigned idx = 0;
    for (auto& prop : cls->getPropertyList()) {
        if (!prop || prop->isStatic()) continue;
        CajetaTypePtr pt = prop->getType();
        llvm::Type* fty = deviceScalarType(pt, ctx);
        if (fty) {
            info.fields[prop->getName()] = {idx, fty, typeIsSigned(pt), {}};
            ftys.push_back(fty);
            ++idx;
            continue;
        }
        // Vector/Matrix fields carry PRIMITIVE_FLAG but not VALUE_TYPE_FLAG, so
        // they must match here, ahead of the nested-@ValueType branch below.
        if (llvm::Type* vty = deviceVectorType(pt, ctx)) {
            info.fields[prop->getName()] = {idx, vty, false, {}};
            ftys.push_back(vty);
            ++idx;
            continue;
        }
        if (llvm::Type* mty = deviceMatrixType(pt, ctx)) {
            info.fields[prop->getName()] = {idx, mty, false, {}};
            ftys.push_back(mty);
            ++idx;
            continue;
        }
        if (isFieldlessClassType(pt)) continue;                // a held piece with no fields adds nothing
        if (isHeldPodPieceType(pt)) {
            DeviceStructInfo held = deviceStructInfo(pt, ctx);
            if (held.type) {
                unsigned span = held.type->getNumElements();
                DeviceStructInfo::Field f{idx, held.type, false, {}};
                f.sub = held.fields;
                f.span = span;
                info.fields[prop->getName()] = std::move(f);
                for (unsigned k = 0; k < span; ++k) ftys.push_back(held.type->getElementType(k));
                idx += span;
                continue;
            }
        }
        if (pt && (pt->getTypeFlags() & VALUE_TYPE_FLAG)) {
            DeviceStructInfo nested = deviceStructInfo(pt, ctx);
            if (nested.type) {
                DeviceStructInfo::Field f{idx, nested.type, false, {}};
                f.sub = nested.fields;
                info.fields[prop->getName()] = std::move(f);
                ftys.push_back(nested.type);
                ++idx;
                continue;
            }
        }
        return DeviceStructInfo{};                        // non-POD field
    }
    if (ftys.empty()) return DeviceStructInfo{};
    info.type = llvm::StructType::get(ctx, ftys);
    return info;
}

// The fields an instance `@Device` method reads through `this`: its class as a by-value struct.
// Empty for a static method and for a class with no fields.
static DeviceStructInfo instanceDeviceSelf(const MethodPtr& m, llvm::LLVMContext& ctx) {
    if (!m || m->isStatic() || !isDevice(*m) || !m->getParent()) return DeviceStructInfo{};
    return deviceStructInfo(m->getParent(), ctx);
}

// Coordinate components a texture kind's sample/fetch takes, keyed by the
// KernelParam::textureDim code (1=1D, 2=2D, 3=3D, 4=2D-array, 5=cube): the
// linear kinds have arity = dim, 2D-array and cube are both 3.
static inline int textureCoordArity(int dim) {
    return dim <= 3 ? dim : 3;
}

// One device kernel's worth of lowering state.
class DeviceLowerer {
public:
    // A helper, and the tile tier it was lowered under ("" for one that
    // takes no fragment).
    using DeviceFnKey = std::pair<const Method*, std::string>;
    using DeviceFnCache = std::map<DeviceFnKey, llvm::Function*>;

    DeviceLowerer(llvm::Module& m, llvm::Function* fn, LoweringTarget& target)
        : mod(m), ctx(m.getContext()), builder(ctx), fn(fn), target(target) {}

    // @Device helper-call context: `c` resolves a bare helper name to a sibling
    // method; `cache` holds the already-lowered @Device functions (a null entry
    // means "being lowered" - a recursive call, which is rejected).
    void setDeviceContext(std::shared_ptr<CajetaClass> c, DeviceFnCache* cache) {
        cls = std::move(c);
        deviceFns = cache;
    }

    // Record the admitted kernel params; lowerBody materializes them into the
    // entry block, which has to exist first.
    void setParams(std::vector<LoweringTarget::KernelParam> p) {
        kparams = std::move(p);
    }

    // Mark this a @Device helper: its params are ordinary LLVM arguments, so
    // lowerBody reads fn->getArg(idx) rather than binding a fresh descriptor.
    void setParamsAsArgs(bool b) { paramsAsArgs = b; }

    // True iff the lowered body used a cross-lane subgroup op (shuffle/ballot/
    // reduce). Drives the maximal-reconvergence request at finalization.
    bool usedSubgroupOp() const { return usedSubgroupOp_; }
    // The Workgroup collectives the kernel lowered, for a refusal to name.
    std::string workgroupVerbs() const {
        if (usedWorkgroupReduce_ && usedWorkgroupScan_) return "Workgroup.reduce or Workgroup.scan";
        return usedWorkgroupScan_ ? "Workgroup.scan" : "Workgroup.reduce";
    }
    // The most threads a launch of this kernel can have: sizes Workgroup.reduce's scratch.
    void setBlockLimit(unsigned n) { blockLimit_ = n; }
    // True under a kernel declared @Unfused(deep = true): no helper built into it fuses.
    void setDeepUnfused(bool on) { deepUnfused_ = on; }
    bool deepUnfused_ = false;
    // The lanes that share one software tile (0: every work-item holds its own).
    void setTileShareWave(unsigned w) { tileShareW_ = w; }
    // Call once the body is lowered: turns the leader-verb marks into barriers.
    void closeTileVerbs() { finishTileVerbs(); }
    // The subgroups a block has when the kernel declares @Occupancy(maxWaves): sizes the staging tiles.
    void setStagingSubgroups(unsigned n) { stagingSubgroups_ = n; }
    bool checkStatements_ = false;
    // The block every launch site passes (workgroup-reduce 6.8): workgroup size reads fold to it.
    void setPinnedBlock(const std::array<unsigned, 3>& b) {
        pinnedBlock_ = b;
        blockLimit_ = b[0] * b[1] * b[2];
    }

    // The checked build's test of a statement (spec 4.1); the index unchanged
    // where there is nothing to check.
    llvm::Value* checkStatement(llvm::Value* idx, uint64_t stated, uint64_t elemBytes,
                                int line) {
        if (!checkStatements_ || !stated || stated <= elemBytes) return idx;
        return target.checkStatedAlignment(builder, mod, idx, stated / elemBytes, stated,
                                           (unsigned) std::max(line, 0));
    }

    void lowerBody(const MethodPtr& method) {
        bodyMethod_ = method;
        if (!cls) cls = method->getParent();   // for @Device helper resolution
        // A build with ubTraps on checks every `align:` statement the proof
        // does not confirm (kernel-load-alignment spec 4.1, 4.2).
        if (auto owner = method->getModule()) checkStatements_ = owner->getFlags().ubTraps;
        builder.SetInsertPoint(llvm::BasicBlock::Create(ctx, "entry", fn));
        if (method && (isDeepUnfused(*method)
                       || (method->getParent() && isDeepUnfused(*method->getParent()))))
            deepUnfused_ = true;
        if (method && isFastMath(*method)) {
            llvm::FastMathFlags fmf;
            fmf.setFast();   // contract + reassoc + arcp + afn + nnan/ninf/nsz
            builder.setFastMathFlags(fmf);
            target.markFastMathDenormals(fn);
        } else if (method && target.fusesByDefault() && !deepUnfused_ && !isUnfused(*method)
                   && !(method->getParent() && isUnfused(*method->getParent()))) {
            // A GPU kernel's `a * b + c` may fuse to one fma, nothing else relaxed;
            // without it nvptx issued a multiply and an add for every one
            // (XpuFuseByDefaultTests). @Unfused on the method or on its own class
            // opts out; a helper follows its class, not its caller's.
            llvm::FastMathFlags fmf;
            fmf.setAllowContract(true);
            builder.setFastMathFlags(fmf);
        }
        unsigned idx = 0;
        for (auto& p : kparams) {
            if (p.isBufferArray) {
                bufferArrayBindings[p.name] = {idx, p.type, p.isSigned};
                // `paramsAsArgs` is the @Device-helper flag, NOT the Vulkan
                // distinction: descriptor-bound backends have no prologue base.
                bufferArrayBases[p.name] =
                    target.descriptorBoundParams()
                        ? nullptr
                        : (paramsAsArgs
                               ? fn->getArg(idx)
                               : target.materializeParam(builder, mod, fn, idx, p));
                ++idx;
                continue;
            }
            if ((p.isFragment || p.isShared) && !paramsAsArgs)
                unsupported("kernel parameter type '" +
                            std::string(p.isFragment ? "CooperativeMatrix" : "Shared") +
                            "' (" + p.name + "): a fragment or a shared panel is a "
                            "kernel's own, and a @Device helper's parameter");
            llvm::Value* v = paramsAsArgs
                ? fn->getArg(idx)
                : target.materializeParam(builder, mod, fn, idx, p);
            ++idx;
            if (p.isFragment) {
                // The caller's fragment: its slot is the incoming pointer,
                // shaped by the declared type under the inherited tier.
                CajetaTypePtr declType;
                for (auto& q : method->getParameterList())
                    if (q && q->getName() == p.name) declType = q->getType();
                coopMatrixSlots[p.name] = buildCoopMatrixSlot(declType, p.name, v);
            } else if (p.isAccelStruct) {
                accelHandles[p.name] = v;
            } else if (p.isTexture) {
                textureHandles[p.name] = v;
                textureTexelTypes[p.name] = p.type;
                textureDims[p.name] = p.textureDim;
            } else if (p.isImage) {
                imageHandles[p.name] = v;
            } else if (p.isSampler) {
                samplerHandles[p.name] = v;
            } else if (p.isBuffer) {
                bufferBases[p.name] = v;
                bufferElems[p.name] = p.type;
                bufferElemSigned[p.name] = p.isSigned;
                bufferParams.insert(p.name);
            } else if (p.type->isStructTy()) {
                // Keep the aggregate an SSA value: under SPIR-V logical
                // addressing an aggregate store to a Function-storage pointer is
                // rejected by spirv-val ("not a logical pointer").
                structValues[p.name] = v;
            } else {
                llvm::Value* slot = entryAlloca(p.type, p.name);
                builder.CreateStore(v, slot);
                values[p.name] = slot;
                slotTypes[p.name] = p.type;
                signedness[p.name] = p.isSigned;
            }
        }
        if (!method->isStatic() && isDevice(*method) && method->getParent()) {
            pieceParams["this"] = method->getParent();
            if (DeviceStructInfo self = instanceDeviceSelf(method, ctx); self.type)
                structFields["this"] = std::move(self);
        }
        for (auto& p : method->getParameterList()) {
            if (!p || p->getName() == "this") continue;
            DeviceStructInfo si = deviceStructInfo(p->getType(), ctx);
            if (si.type || isFieldlessClassType(p->getType()))
                pieceParams[p->getName()] = std::dynamic_pointer_cast<CajetaClass>(p->getType());
            if (si.type) structFields[p->getName()] = std::move(si);
            if (auto mt = std::dynamic_pointer_cast<CajetaMatrix>(p->getType()))
                matrixShapes[p->getName()] = {mt->getRows(), mt->getCols()};
            if (p->getType() && p->getType()->isValueType())
                valueTypeNames[p->getName()] = p->getType();
        }
        auto registerCtor = [&](const std::shared_ptr<CajetaClass>& c) {
            if (c && c->isValueType())
                valueTypeCtors[c->getQName()->getTypeName()] = c;
        };
        for (auto& [n, t] : valueTypeNames)
            registerCtor(std::dynamic_pointer_cast<CajetaClass>(t));
        registerCtor(method->getParent());
        inferTileUses(method->getBlock());
        scanCoopMatrixTiers(method->getBlock());
        lowerStatement(method->getBlock());
        if (!builder.GetInsertBlock()->hasTerminator()) {
            builder.CreateRetVoid();
        }
    }

private:
    llvm::Module& mod;
    llvm::LLVMContext& ctx;
    llvm::IRBuilder<> builder;
    llvm::Function* fn;
    LoweringTarget& target;
    // Scalar locals/params live in mutable entry-block allocas so loops and
    // reassignment work; buffer bases are never reassigned and are held direct.
    std::map<std::string, llvm::Value*> values;       // scalar name -> alloca slot
    std::map<std::string, llvm::Type*> slotTypes;     // scalar name -> slot elem type
    std::map<std::string, bool> signedness;
    std::map<std::string, llvm::Value*> bufferBases;  // buffer name -> addrspace(1) ptr
    std::map<std::string, llvm::Type*> bufferElems;   // buffer name -> element type
    // A KernelBuffer LOCAL bound from a parameter (`KernelBuffer<T> src = y;`,
    // rebound by `src = w;`): its base lives in a pointer slot, read at each
    // use. bufferBases holds the slot itself for the name, a pointer no real
    // base equals, so lookups keyed by base (swizzle, block pad) miss for it.
    std::map<std::string, llvm::AllocaInst*> bufferSlots;
    // The kernel's buffer PARAMETERS, the only bases a local may take: a shared
    // array's base carries swizzle and pad facts a slot could not.
    std::set<std::string> bufferParams;

    // The base pointer a buffer name denotes here: the slot's current value
    // for a local, the bound base for a parameter or a shared array.
    llvm::Value* bufferBase(const std::string& nm) {
        auto sl = bufferSlots.find(nm);
        if (sl != bufferSlots.end())
            return builder.CreateLoad(sl->second->getAllocatedType(), sl->second, nm + ".buf");
        auto it = bufferBases.find(nm);
        return it == bufferBases.end() ? nullptr : it->second;
    }
    // Bindless buffer-array params (Buffer<T>[]): binding + element type by
    // name. There is no single base - `bufs[idx]` selects a descriptor.
    struct BufferArrayInfo { unsigned binding; llvm::Type* elemTy; bool isSigned; };
    std::map<std::string, BufferArrayInfo> bufferArrayBindings;
    std::map<std::string, llvm::Value*> bufferArrayBases;  // CPU handle-array ptr
    // Texture2D / Sampler params: the materialized backend handle by name;
    // `tex.sample(s, u, v)` hands both to target.sampleTexture.
    std::map<std::string, llvm::Value*> textureHandles;  // texture name -> handle
    std::map<std::string, llvm::Type*> textureTexelTypes; // name -> texel scalar
    std::map<std::string, int> textureDims;               // texture name -> 2 or 3
    std::map<std::string, llvm::Value*> imageHandles;    // image name -> storage-image handle
    std::map<std::string, llvm::Value*> samplerHandles;  // sampler name -> descriptor
    // AccelerationStructure params and RayQuery locals: the AS descriptor handle
    // by name, and the RayQuery OpVariable Function alloca by name.
    std::map<std::string, llvm::Value*> accelHandles;    // AS name -> descriptor
    std::map<std::string, llvm::Value*> rayQuerySlots;   // RayQuery name -> alloca
    // RayQuery alloca -> the software BVH handle recorded at rq.initialize, so
    // each rq.proceed() can pass it to the SoftwareRayQuery walk.
    std::map<llvm::Value*, llvm::Value*> rayQueryBvh;
    bool swCursorCached = false;
    DeviceStructInfo swCursorInfoCache;
    // CooperativeMatrix locals: the alloca holds the tile - the opaque
    // OpTypeCooperativeMatrixKHR on the native tier, a flat array on software.
    struct CoopMatrixSlot {
        llvm::Value* alloca = nullptr;
        llvm::Type* matrixType = nullptr;   // opaque tile (native) or [N x elem] (software)
        bool software = false;
        llvm::Type* elemType = nullptr;     // device scalar (storage) element type
        bool elemSigned = true;             // the only carrier: LLVM ints are signless
        uint32_t rows = 0, cols = 0, use = 0;
        // Distributed software tile: the tile is spread across the wave's lanes
        // instead of replicated in every one. `perLane` elements live here;
        // `waveW` is the width the layout was derived for (see coopDistributeW).
        bool distributed = false;
        uint32_t waveW = 0, perLane = 0;
        // The layout width is set at pipeline build (coopLayoutFloor); perLane is then the capacity at the floor.
        bool runtimeLayout = false;
        // One copy a wave in workgroup-shared memory (softwareTileOncePerWave): `shareW` lanes share
        // it, `waveStore` holds every wave's copy, and the wave's first lane runs the verbs.
        uint32_t shareW = 0;
        llvm::GlobalVariable* waveStore = nullptr;
        // The layout this fragment was LOADED with (0 row, 1 col). NVPTX's
        // wmma.mma encodes the A/B pair in the instruction, so the multiply
        // has to know what the loads chose. Recorded per VARIABLE, which is
        // the right granularity: a fragment has one layout.
        uint32_t layout = 0;
    };
    std::map<std::string, CoopMatrixSlot> coopMatrixSlots;
    // A fragment array, `CooperativeMatrix<...>[2][4] acc;`: its sizes in
    // source order. Each element is its own slot in coopMatrixSlots, keyed
    // `acc[1][3]`, so an array costs what that many named fragments cost.
    std::map<std::string, std::vector<uint32_t>> fragmentArrays;
    // The counter of a `for` loop being unrolled over a fragment array, bound
    // to its value in the copy of the body being lowered.
    std::map<std::string, llvm::Constant*> unrolledCounters;
    // A WaveVector<T,N> local: the wave-distributed column vector, recorded by
    // how it was built (ofSlice -> a Shared slice + stride; broadcast/ofLane ->
    // a scalar) so an epilogue verb that names it resolves to the same path an
    // inline factory call would. The initializer is captured here, NOT lowered
    // as a value — the object never occupies a register.
    struct WaveVectorLocal {
        enum Kind { Slice, Broadcast, Lane } kind = Slice;
        llvm::Value* base = nullptr;    // Slice: pointer to element `base`
        llvm::Type* elemTy = nullptr;   // Slice
        llvm::Value* stride = nullptr;  // Slice
        llvm::Value* scalar = nullptr;  // Broadcast / Lane
    };
    std::map<std::string, WaveVectorLocal> waveVectorLocals;
    // Tile<T,Rows,Cols>: the SPIR-V "Use" (A=0 / B=1 / accumulator=2) is hidden
    // from the author and inferred by inferTileUses() before slot construction.
    std::map<std::string, uint32_t> tileInferredUse;
    // Set by scanCoopMatrixTiers when this kernel's tiles straddle tiers. A tier
    // belongs to the GEMM, so a straddling kernel demotes every tile to Portable.
    bool coopStraddleDemote = false;
    // Non-zero when every portable tile in this kernel may be DISTRIBUTED across
    // the wave rather than replicated per work-item: the value is the wave width
    // the layout is derived for. Set by scanCoopMatrixTiers, which is the only
    // place that sees all the tiles and all the verbs at once.
    uint32_t coopDistributeW = 0;
    // Non-zero when that width is set at pipeline build instead (the "$pt" target): the narrowest it may be.
    uint32_t coopLayoutFloor = 0;
    // The pipeline-build width, loaded once at the kernel's entry.
    llvm::Value* coopLayoutV = nullptr;
    // Spike (4A.7): while emitting a DISTRIBUTED tile on a vectorizing backend,
    // emit the tile's constant-trip inner loops (perLane, K) fully UNROLLED
    // instead of as counted loops. LoopVectorize only widens the INNERMOST loop;
    // with the inner loops gone, the work-item loop is innermost and takes the
    // forced wave width, and per-lane state indexed by the (now constant) loop
    // var is SROA-promotable rather than a shared alloca. Set only for the
    // duration of lowerCoopMatrixDistributed (see DistUnrollGuard).
    bool distUnrollLoops = false;
    // (dtype,shape) keys already announced, so the mma-tiering note fires once.
    std::set<std::string> notedCoopTiers;

    std::vector<LoweringTarget::KernelParam> kparams;  // admitted params
    bool paramsAsArgs = false;  // true for @Device helpers (params are fn args)
    bool inheritedCoopState = false;  // a fragment-taking helper: the caller's tier
    std::map<std::string, bool> bufferElemSigned;  // buffer name -> elem signed?
    // Set when the body lowers a cross-lane subgroup op; read at finalization to
    // request maximal reconvergence where the backend models it.
    bool usedSubgroupOp_ = false;
    bool usedWorkgroupReduce_ = false;
    bool usedWorkgroupScan_ = false;
    int loopDepth_ = 0;
    unsigned blockLimit_ = 1024;
    unsigned tileShareW_ = 0;
    unsigned stagingSubgroups_ = 0;
    // True while a staged access is the fallback arm of a lane-map branch.
    bool stagingBehindLaneMap_ = false;
    std::optional<std::array<unsigned, 3>> pinnedBlock_;

    llvm::Value* groupDim(unsigned dim) {
        if (pinnedBlock_) return builder.getInt32((*pinnedBlock_)[dim]);
        return target.workgroupDim(builder, mod, dim);
    }
    unsigned wgReduceSites_ = 0;
    // POD struct params: the materialized aggregate SSA value by name plus its
    // field map. Field reads are extractvalue, never an alloca (SPIR-V logical).
    std::map<std::string, llvm::Value*> structValues;       // name -> struct value
    std::map<std::string, DeviceStructInfo> structFields;   // name -> field map
    // A parameter (or `this`) that is a piece: a class of scalar fields or of none, by name.
    std::map<std::string, std::shared_ptr<CajetaClass>> pieceParams;
    // The piece function each call result in this function came from (kernel-patterns 16.7).
    std::map<llvm::Value*, MethodPtr> pieceResults;
    // @ValueType-typed names -> their CajetaType. Kernel bodies are not
    // host-type-resolved, so this is how `a OP b` recovers an operand's class.
    std::map<std::string, CajetaTypePtr> valueTypeNames;
    // @ValueType classes constructible in this body, keyed by simple type name:
    // an aggregate-returning @Device operator needs the layout by that name.
    std::map<std::string, std::shared_ptr<CajetaClass>> valueTypeCtors;
    // Matrix<T,R,C> locals: name -> (rows, cols). A matrix and a Vector<R*C>
    // share one slot type, so a name absent here is NOT a matrix.
    std::map<std::string, std::pair<unsigned, unsigned>> matrixShapes;
    // Quaternion local/param names: a quaternion shares the `<4 x T>` slot with
    // Vector<T,4>, so membership here routes `*` and the methods to quaternions.
    std::set<std::string> quaternionLocals;
    std::shared_ptr<CajetaClass> cls;              // declaring class (helper resolution)
    MethodPtr bodyMethod_;                          // the method whose body this lowers (type bindings)
    DeviceFnCache* deviceFns = nullptr;            // shared @Device function cache
    // A dynamic shared array kept typed (Vulkan): name -> {global, array type}.
    // Indexed as gep(arrTy, gv, {0, i}) so the OpTypeArray survives.
    std::map<std::string, std::pair<llvm::Value*, llvm::Type*>> arrayShared;
    // Swizzled<T,S> tiles: LDS base pointer -> row stride S. Every access runs
    // through target.swizzleAddr(idx, S), on read and write alike.
    std::map<llvm::Value*, uint32_t> swizzledBaseStride;
    // BlockPadded<T,Block,Pad> tiles: base -> {block period, pad} in elements.
    // Addressing runs through target.blockPadAddr on read and write alike.
    std::map<llvm::Value*, std::pair<uint32_t, uint32_t>> blockPadOfBase;
    // At most one dynamic (runtime-sized) shared array per kernel: the extern
    // unsized addrspace(3) region is a single base and two would alias.
    bool emittedDynamicShared = false;

    // Bounded device-side dispatch: a function-typed device local is an i32 tag
    // over a closed @Device-static candidate set, not a pointer (SPIR-V has none).
    struct DeviceCallable {
        CajetaTypePtr sig;                  // the CajetaFunctionType (params/return)
        std::vector<MethodPtr> candidates;  // ordered; vector index == dispatch tag
        bool isTable = false;               // table: tag is the call-site index expr
        llvm::Value* tagVal = nullptr;      // variable form: the i32 tag (const/select)
    };
    std::map<std::string, DeviceCallable> callables;  // local name -> callable

    // continue/break targets for the innermost enclosing loop.
    struct LoopTarget {
        llvm::BasicBlock* continueBB;
        llvm::BasicBlock* breakBB;
        std::string label;            // "" for an unlabeled loop
        bool isLoop = true;           // false for a switch, which only borrows the loop's continue
        bool tailBarrier = false;     // a Workgroup.scan in the body: end each pass with a barrier
    };
    std::vector<LoopTarget> loopTargets;
    // Every `continue` branch, by the block it jumps to, so a loop whose passes must end with a
    // barrier can put one before each.
    std::map<llvm::BasicBlock*, std::vector<llvm::Instruction*>> continueBranches_;

    // Pop the innermost loop. When a Workgroup.scan in its body asked for it, every pass ends
    // with a workgroup barrier: at the body's end and before each `continue`. The barrier keeps
    // the next pass's totals out of the scratch until every lane has read this pass's, and it
    // sits where a call-site barrier would leave the lanes' own use of the result after the
    // loop's last barrier, which cpu fission cannot split across the back edge.
    void popLoop() {
        LoopTarget t = loopTargets.back();
        loopTargets.pop_back();
        std::vector<llvm::Instruction*> conts;
        if (t.continueBB) {
            auto it = continueBranches_.find(t.continueBB);
            if (it != continueBranches_.end()) {
                conts = it->second;
                continueBranches_.erase(it);
            }
        }
        if (!t.tailBarrier) return;
        if (!builder.GetInsertBlock()->hasTerminator()) target.workgroupBarrier(builder, mod);
        for (llvm::Instruction* br : conts) {
            llvm::IRBuilderBase::InsertPointGuard guard(builder);
            builder.SetInsertPoint(br);
            target.workgroupBarrier(builder, mod);
        }
    }
    std::string pendingLoopLabel_;    // set by an IdentifierLabel; the next loop consumes it

    // Push a loop's break/continue targets, attaching any pending label (from a
    // preceding `label:`), then clear it so it binds to exactly one loop.
    void pushLoop(llvm::BasicBlock* continueBB, llvm::BasicBlock* breakBB) {
        loopTargets.push_back({continueBB, breakBB, pendingLoopLabel_});
        pendingLoopLabel_.clear();
    }
    // Resolve a break/continue target: a named label walks outward for a match,
    // an empty label is the innermost loop; null when there is no such target.
    const LoopTarget* findLoopTarget(const std::string& label) {
        if (label.empty())
            return loopTargets.empty() ? nullptr : &loopTargets.back();
        for (auto it = loopTargets.rbegin(); it != loopTargets.rend(); ++it)
            if (it->label == label) return &*it;
        return nullptr;
    }

    // Decode a kernel string literal (raw text including its quotes) into a
    // C-string constant. `%d`/`%f` are not escapes and pass straight through.
    static std::string decodeKernelString(const std::string& raw) {
        std::string s = raw;
        if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
            s = s.substr(1, s.size() - 2);
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\\' && i + 1 < s.size()) {
                switch (s[++i]) {
                    case 'n': out += '\n'; break;
                    case 't': out += '\t'; break;
                    case 'r': out += '\r'; break;
                    case '\\': out += '\\'; break;
                    case '"': out += '"'; break;
                    case '0': out += '\0'; break;
                    default: out += s[i]; break;
                }
            } else {
                out += s[i];
            }
        }
        return out;
    }

    // Allocate a slot in the function entry block so it dominates every use. The
    // alloca address space is the backend's (0 NVPTX, 5/private AMDGPU).
    llvm::AllocaInst* entryAlloca(llvm::Type* ty, const std::string& name) {
        llvm::BasicBlock& entry = fn->getEntryBlock();
        llvm::IRBuilder<> eb(&entry, entry.begin());
        return eb.CreateAlloca(ty, target.allocaAddressSpace(), nullptr,
                               name + ".slot");
    }

    // ---- statements -----------------------------------------------------

    void lowerStatement(const AbstractSyntaxNodePtr& node) {
        if (!node) return;
        if (auto blk = std::dynamic_pointer_cast<Block>(node)) {
            scoped([&] { for (auto& s : blk->getChildren()) lowerStatement(s); });
            return;
        }
        if (auto ls = std::dynamic_pointer_cast<LabelStatement>(node)) {
            lowerStatement(ls->getBlock());
            return;
        }
        if (auto il = std::dynamic_pointer_cast<IdentifierLabel>(node)) {
            pendingLoopLabel_ = il->getIdentifier();
            lowerStatement(il->getBody());
            pendingLoopLabel_.clear();
            return;
        }
        if (auto lvd = std::dynamic_pointer_cast<LocalVariableDeclaration>(node)) {
            lowerLocalDecl(lvd);
            return;
        }
        if (auto ifs = std::dynamic_pointer_cast<IfStatement>(node)) {
            lowerIf(ifs);
            return;
        }
        if (auto fs = std::dynamic_pointer_cast<ForStatement>(node)) {
            ++loopDepth_;
            scoped([&] { lowerFor(fs); });   // the counter is the loop's
            --loopDepth_;
            return;
        }
        if (auto ws = std::dynamic_pointer_cast<WhileStatement>(node)) {
            ++loopDepth_;
            lowerWhile(ws);
            --loopDepth_;
            return;
        }
        if (auto ds = std::dynamic_pointer_cast<DoStatement>(node)) {
            ++loopDepth_;
            lowerDo(ds);
            --loopDepth_;
            return;
        }
        if (auto efs = std::dynamic_pointer_cast<EnhancedForStatement>(node)) {
            ++loopDepth_;
            scoped([&] { lowerEnhancedFor(efs); });   // the element name is the loop's
            --loopDepth_;
            return;
        }
        if (auto bs = std::dynamic_pointer_cast<BreakStatement>(node)) {
            const LoopTarget* t = findLoopTarget(bs->getLabel());
            if (!t) unsupported(bs->getLabel().empty()
                    ? "break outside loop"
                    : "break: no enclosing loop labeled '" + bs->getLabel() + "'");
            if (!t->breakBB) unsupported(kUnrolledExitRefusal);
            builder.CreateBr(t->breakBB);
            // Dead trailing statements still need a block to land in; the
            // enclosing loop's tail fixup terminates it.
            builder.SetInsertPoint(llvm::BasicBlock::Create(ctx, "after.break", fn));
            return;
        }
        if (auto cs = std::dynamic_pointer_cast<ContinueStatement>(node)) {
            const LoopTarget* t = findLoopTarget(cs->getLabel());
            if (!t) unsupported(cs->getLabel().empty()
                    ? "continue outside loop"
                    : "continue: no enclosing loop labeled '" + cs->getLabel() + "'");
            if (!t->continueBB) unsupported(kUnrolledExitRefusal);
            continueBranches_[t->continueBB].push_back(builder.CreateBr(t->continueBB));
            builder.SetInsertPoint(llvm::BasicBlock::Create(ctx, "after.continue", fn));
            return;
        }
        if (auto es = std::dynamic_pointer_cast<ExpressionStatement>(node)) {
            lowerExprStatement(es->getExpression());
            return;
        }
        if (auto sc = std::dynamic_pointer_cast<ScopeStatement>(node)) {
            // A kernel has no child tasks to join: a scope block is a block.
            lowerStatement(sc->getBlock());
            return;
        }
        if (auto sw = std::dynamic_pointer_cast<SwitchStatement>(node)) {
            lowerSwitch(sw);
            return;
        }
        if (auto rs = std::dynamic_pointer_cast<ReturnStatement>(node)) {
            if (rs->getExpression() && target.shaderOutputReturn()) {
                llvm::Value* v = lowerExpr(rs->getExpression());
                target.storeShaderOutput(builder, mod, fn, v);
                builder.CreateRetVoid();
            } else if (fn->getReturnType()->isVoidTy() || !rs->getExpression()) {
                builder.CreateRetVoid();
            } else {
                llvm::Value* v = lowerExpr(rs->getExpression());
                builder.CreateRet(coerceTo(v, fn->getReturnType(),
                                           exprSigned(rs->getExpression())));
            }
            return;
        }
        unsupported("statement form in kernel body");
    }

    // What a kernel-level name is already bound to, across every name map this
    // lowering keeps. `kind` is null when the name is free.
    struct DeviceBinding {
        const char* kind = nullptr;
        llvm::Type* type = nullptr;
    };

    DeviceBinding deviceBindingOf(const std::string& nm) {
        if (auto it = slotTypes.find(nm); it != slotTypes.end())
            return {"a scalar/vector local", it->second};
        if (arrayShared.count(nm) || bufferBases.count(nm)) {
            auto et = bufferElems.find(nm);
            return {"a Shared<T>/buffer base",
                    et != bufferElems.end() ? et->second : nullptr};
        }
        if (auto it = coopMatrixSlots.find(nm); it != coopMatrixSlots.end())
            return {"a cooperative-matrix tile", it->second.matrixType};
        if (auto it = structValues.find(nm); it != structValues.end())
            return {"a @ValueType/struct value", it->second->getType()};
        if (auto it = bufferArrayBindings.find(nm);
                it != bufferArrayBindings.end())
            return {"a Buffer<T>[] binding", it->second.elemTy};
        if (rayQuerySlots.count(nm)) return {"a RayQuery", nullptr};
        if (textureHandles.count(nm)) return {"a texture", nullptr};
        if (imageHandles.count(nm)) return {"a storage image", nullptr};
        if (samplerHandles.count(nm)) return {"a sampler", nullptr};
        if (accelHandles.count(nm))
            return {"an acceleration structure", nullptr};
        if (callables.count(nm)) return {"a device callable", nullptr};
        if (waveVectorLocals.count(nm)) return {"a WaveVector", nullptr};
        if (values.count(nm)) return {"a scalar/vector local", nullptr};
        return {};
    }

    static std::string describeBinding(const DeviceBinding& b) {
        std::string s = b.kind;
        if (b.type) {
            std::string t;
            llvm::raw_string_ostream os(t);
            b.type->print(os);
            os.flush();
            s += " of type " + t;
        }
        return s;
    }

    // Lexical scope (xpu-kernel-independence 4.2.2.2). The lowering keeps
    // per-name maps, and until 2026-10-05 they were function-wide: a local
    // declared in one block stayed bound after it closed, so a sibling block
    // read the stale slot (cajeta-llm 0f1ee39: a Q6_K body took the Q4_K
    // body's activation scale for twelve days). A block now forgets every
    // name it bound when it closes, so a read outside the declaring block is
    // an unbound identifier, as it is on the host.
    std::set<std::string> boundNames() const {
        std::set<std::string> out;
        auto keys = [&](const auto& m) { for (auto& kv : m) out.insert(kv.first); };
        keys(values); keys(slotTypes); keys(signedness); keys(bufferBases); keys(bufferElems);
        keys(bufferElemSigned); keys(bufferArrayBindings); keys(bufferArrayBases);
        keys(textureHandles); keys(textureTexelTypes); keys(textureDims); keys(imageHandles);
        keys(samplerHandles); keys(accelHandles); keys(rayQuerySlots); keys(coopMatrixSlots);
        keys(fragmentArrays); keys(unrolledCounters); keys(waveVectorLocals);
        keys(tileInferredUse); keys(structValues); keys(structFields); keys(valueTypeNames);
        keys(valueTypeCtors); keys(matrixShapes); keys(arrayShared); keys(callables);
        for (auto& n : quaternionLocals) out.insert(n);
        return out;
    }
    // The names blocks have closed over, so a read of one says where it went.
    std::set<std::string> outOfScope;
    void forgetLocal(const std::string& n) {
        outOfScope.insert(n);
        values.erase(n); slotTypes.erase(n); signedness.erase(n); bufferBases.erase(n);
        bufferSlots.erase(n);
        bufferElems.erase(n); bufferElemSigned.erase(n); bufferArrayBindings.erase(n);
        bufferArrayBases.erase(n); textureHandles.erase(n); textureTexelTypes.erase(n);
        textureDims.erase(n); imageHandles.erase(n); samplerHandles.erase(n);
        accelHandles.erase(n); rayQuerySlots.erase(n); coopMatrixSlots.erase(n);
        fragmentArrays.erase(n); unrolledCounters.erase(n); waveVectorLocals.erase(n);
        tileInferredUse.erase(n); structValues.erase(n); structFields.erase(n);
        valueTypeNames.erase(n); valueTypeCtors.erase(n); matrixShapes.erase(n);
        arrayShared.erase(n); callables.erase(n); quaternionLocals.erase(n);
    }
    // Lower `f` as one scope: every name it binds is forgotten after it.
    template <class F> void scoped(F&& f) {
        const std::set<std::string> before = boundNames();
        f();
        for (const std::string& n : boundNames())
            if (!before.count(n)) forgetLocal(n);
    }

    // Within one scope a redeclaration under a name that is already bound
    // would rebind one kind over another, and every read after it would
    // silently take the wrong slot. A rebinding at the SAME kind and type
    // reuses the slot; anything else is rejected.
    void checkKernelRedeclare(const std::string& nm, const char* kind,
                              llvm::Type* ty) {
        DeviceBinding prior = deviceBindingOf(nm);
        if (!prior.kind) return;
        if (prior.type == ty && std::string(prior.kind) == kind) return;
        unsupported("kernel body redeclares '" + nm + "' with a different "
                    "type (first bound as " + describeBinding(prior) +
                    "); rename the inner local");
    }

    void lowerLocalDecl(const std::shared_ptr<LocalVariableDeclaration>& lvd) {
        CajetaTypePtr declType = lvd->getType();
        for (auto& vd : lvd->getVariableDeclarators()) {
            if (!vd) continue;
            const std::string& nm = vd->getIdentifier();
            // RayQuery local: the alloca IS the object (an OpVariable Function),
            // so any `stack RayQuery()` initializer carries no value to store.
            if (isRayQueryType(declType)) {
                llvm::Type* rqTy = target.softwareRayQuery()
                    ? (llvm::Type*) swCursorInfo().type
                    : target.rayQueryType(mod);
                if (!rqTy)
                    unsupported("software RayQuery needs cajeta.xpu.SwRayCursor");
                checkKernelRedeclare(nm, "a RayQuery", nullptr);
                rayQuerySlots[nm] = entryAlloca(rqTy, nm);
                continue;
            }
            if (std::dynamic_pointer_cast<CajetaArray>(declType)
                    && lowerFragmentArrayDecl(nm, declType, vd))
                continue;
            if (isCooperativeMatrixType(declType) || isTileType(declType)) {
                CoopMatrixSlot cms = buildCoopMatrixSlot(declType, nm);
                checkKernelRedeclare(nm, "a cooperative-matrix tile",
                                     cms.matrixType);
                coopMatrixSlots[nm] = cms;
                continue;
            }
            if (isWaveVectorType(declType)) {
                // Captured, not lowered: the WaveVector never occupies a
                // register. Its initializer must be a WaveVector factory; the
                // epilogue resolves the name back to this descriptor.
                auto init = vd->getInitializer();
                auto initExpr = (init && !init->getChildren().empty())
                    ? std::dynamic_pointer_cast<Expression>(
                          init->getChildren()[0])
                    : nullptr;
                WaveVectorLocal wv;
                llvm::Value* lane = nullptr;
                if (initExpr &&
                    resolveWaveVectorSlice(initExpr, wv.base, wv.elemTy,
                                           wv.stride))
                    wv.kind = WaveVectorLocal::Slice;
                else if (initExpr &&
                         resolveWaveVectorBroadcast(initExpr, wv.scalar))
                    wv.kind = WaveVectorLocal::Broadcast;
                else if (initExpr && resolveWaveVectorLane(initExpr, lane)) {
                    wv.kind = WaveVectorLocal::Lane;
                    wv.scalar = lane;
                } else
                    unsupported("WaveVector local '" + nm + "' must be "
                                "initialized by WaveVector.ofSlice, "
                                "WaveVector.broadcast, or WaveVector.ofLane");
                checkKernelRedeclare(nm, "a WaveVector", nullptr);
                waveVectorLocals[nm] = wv;
                continue;
            }
            if (declType && declType->isValueType()) {
                DeviceStructInfo si = deviceStructInfo(declType, ctx);
                if (si.type) {
                    if (auto dc =
                            std::dynamic_pointer_cast<CajetaClass>(declType))
                        valueTypeCtors[declType->getQName()->getTypeName()] = dc;
                    auto init = vd->getInitializer();
                    if (!init || init->getChildren().empty())
                        unsupported("uninitialized @ValueType local '" + nm + "'");
                    auto initExpr = std::dynamic_pointer_cast<Expression>(
                        init->getChildren()[0]);
                    llvm::Value* v = coerceTo(lowerExpr(initExpr), si.type);
                    checkKernelRedeclare(nm, "a @ValueType/struct value",
                                         si.type);
                    structValues[nm] = v;
                    structFields[nm] = si;
                    valueTypeNames[nm] = declType;
                    continue;
                }
            }
            if (auto fnT = std::dynamic_pointer_cast<CajetaFunctionType>(declType)) {
                checkKernelRedeclare(nm, "a device callable", nullptr);
                lowerCallableDecl(nm, fnT, vd->getInitializer());
                continue;
            }
            if (auto arrT = std::dynamic_pointer_cast<CajetaArray>(declType)) {
                if (auto efn = std::dynamic_pointer_cast<CajetaFunctionType>(
                        arrT->getElementType())) {
                    checkKernelRedeclare(nm, "a device callable", nullptr);
                    lowerCallableDecl(nm, efn, vd->getInitializer());
                    continue;
                }
            }
            llvm::Type* slotTy = deviceScalarType(declType, ctx);
            if (!slotTy) slotTy = deviceVectorType(declType, ctx);  // Vector<T,N>
            if (!slotTy) {
                if (auto matT = std::dynamic_pointer_cast<CajetaMatrix>(declType)) {
                    slotTy = deviceMatrixType(declType, ctx);
                    matrixShapes[nm] = {matT->getRows(), matT->getCols()};
                }
            }
            if (!slotTy) {
                if (std::dynamic_pointer_cast<CajetaQuaternion>(declType)) {
                    slotTy = deviceQuaternionType(declType, ctx);
                    quaternionLocals.insert(nm);
                }
            }
            auto init = vd->getInitializer();
            if (!init || init->getChildren().empty()) {
                if (!slotTy) unsupported("uninitialized local of non-scalar type");
                checkKernelRedeclare(nm, "a scalar/vector local", slotTy);
                values[nm] = entryAlloca(slotTy, nm);
                slotTypes[nm] = slotTy;
                signedness[nm] = typeIsSigned(declType);
                continue;
            }
            auto initExpr = std::dynamic_pointer_cast<Expression>(
                init->getChildren()[0]);
            if (auto ne = std::dynamic_pointer_cast<NewExpression>(initExpr)) {
                if (ne->getSharedAlloc()) {
                    lowerSharedDecl(nm, declType, ne);
                    continue;
                }
            }
            if (isBufferType(declType)) {
                lowerBufferLocalDecl(nm, initExpr);
                continue;
            }
            if (auto lit =
                    std::dynamic_pointer_cast<ArrayLiteralExpression>(initExpr)) {
                if (lit->isSharedAlloc()) {
                    lowerSharedArrayLiteral(nm, declType, lit);
                    continue;
                }
                if (std::dynamic_pointer_cast<CajetaArray>(declType)) {
                    lowerLocalArrayLiteral(nm, declType, lit);
                    continue;
                }
            }
            llvm::Value* v = lowerExpr(initExpr);
            if (!slotTy) slotTy = v->getType();  // infer slot type from initializer
            checkKernelRedeclare(nm, "a scalar/vector local", slotTy);
            llvm::Value* slot = entryAlloca(slotTy, nm);
            builder.CreateStore(coerceTo(v, slotTy, exprSigned(initExpr)), slot);
            values[nm] = slot;
            slotTypes[nm] = slotTy;
            signedness[nm] = typeIsSigned(declType);
        }
    }

    // ---- constants a kernel reads as host code writes them (4.8.1.4/8/9) ---
    // A `static final` property of the kernel's class with an initializer,
    // by name. The initializer is an expression over literals (and other
    // such constants), lowered at each use, so it folds to a constant.
    StructurePropertyPtr staticConstant(const std::string& nm) {
        if (!cls) return nullptr;
        for (auto& prop : cls->getPropertyList()) {
            if (!prop || prop->getName() != nm || !prop->isStatic()) continue;
            if (!prop->getModifiers().count(FINAL)) continue;
            if (!prop->getInitializer() || prop->getInitializer()->getChildren().empty())
                continue;
            return prop;
        }
        return nullptr;
    }
    ExpressionPtr staticConstantInit(const StructurePropertyPtr& prop) {
        return std::dynamic_pointer_cast<Expression>(
            prop->getInitializer()->getChildren()[0]);
    }
    // `M.NAME`: the class's own simple name, or its canonical one.
    bool namesOwnClass(const std::string& lhs) const {
        if (!cls) return false;
        if (cls->toCanonical() == lhs) return true;
        const std::string& canon = cls->toCanonical();
        size_t dot = canon.rfind('.');
        return canon.substr(dot == std::string::npos ? 0 : dot + 1) == lhs;
    }

    // Bind `nm` to a constant table: an array literal whose elements are all
    // compile-time constants becomes one read-only module global, indexed
    // like a buffer. Returns false when an element is not a constant.
    bool bindConstantTable(const std::string& nm, const std::string& gname,
                           const CajetaTypePtr& arrType,
                           const std::shared_ptr<ArrayLiteralExpression>& lit) {
        auto arr = std::dynamic_pointer_cast<CajetaArray>(arrType);
        if (!arr) return false;
        llvm::Type* elemTy = deviceScalarType(arr->getElementType(), ctx);
        if (!elemTy) return false;
        const auto& elems = lit->getElements();
        if (elems.empty()) unsupported("array literal '" + nm + "' is empty");
        std::vector<llvm::Constant*> cs;
        for (auto& e : elems) {
            auto ex = std::dynamic_pointer_cast<Expression>(e);
            llvm::Value* v = coerceTo(lowerExpr(ex), elemTy, exprSigned(ex));
            auto* c = llvm::dyn_cast<llvm::Constant>(v);
            if (!c) return false;
            cs.push_back(c);
        }
        llvm::ArrayType* arrTy = llvm::ArrayType::get(elemTy, cs.size());
        auto* gv = new llvm::GlobalVariable(
            mod, arrTy, /*isConstant=*/true, llvm::GlobalValue::InternalLinkage,
            llvm::ConstantArray::get(arrTy, cs), gname, nullptr,
            llvm::GlobalValue::NotThreadLocal, target.constantTableAddressSpace());
        gv->setAlignment(llvm::MaybeAlign(16));
        llvm::Value* zero = llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx), 0);
        llvm::IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
        bufferBases[nm] = eb.CreateGEP(arrTy, gv, {zero, zero}, nm + ".tbl");
        bufferElems[nm] = elemTy;
        bufferElemSigned[nm] = typeIsSigned(arr->getElementType());
        return true;
    }

    // A static final array literal of the kernel's class, bound on first use
    // as a constant table under its own name. False when `nm` is not one.
    bool bindStaticTable(const std::string& nm) {
        if (bufferBases.count(nm)) return true;
        StructurePropertyPtr prop = staticConstant(nm);
        if (!prop) return false;
        auto lit = std::dynamic_pointer_cast<ArrayLiteralExpression>(staticConstantInit(prop));
        if (!lit) return false;
        if (!bindConstantTable(nm, "__cajeta_const_" + nm, prop->getType(), lit))
            unsupported("static final array '" + nm + "' has an element that is "
                        "not a compile-time constant; a kernel reads it as a table");
        return true;
    }

    // `T[] name = [a, b, c];` as a local (4.8.1.9): constants become a table;
    // runtime elements fill a per-thread array.
    void lowerLocalArrayLiteral(const std::string& nm, const CajetaTypePtr& declType,
                                const std::shared_ptr<ArrayLiteralExpression>& lit) {
        checkKernelRedeclare(nm, "an array local", nullptr);
        if (bindConstantTable(nm, fn->getName().str() + "_" + nm, declType, lit)) return;
        auto arr = std::dynamic_pointer_cast<CajetaArray>(declType);
        llvm::Type* elemTy = arr ? deviceScalarType(arr->getElementType(), ctx) : nullptr;
        if (!elemTy)
            unsupported("array literal local '" + nm + "' needs a scalar element type");
        const auto& elems = lit->getElements();
        llvm::ArrayType* arrTy = llvm::ArrayType::get(elemTy, elems.size());
        llvm::AllocaInst* slot = entryAlloca(arrTy, nm + ".arr");
        llvm::Value* zero = llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx), 0);
        for (uint64_t i = 0; i < elems.size(); ++i) {
            auto ex = std::dynamic_pointer_cast<Expression>(elems[i]);
            llvm::Value* v = coerceTo(lowerExpr(ex), elemTy, exprSigned(ex));
            llvm::Value* at = builder.CreateGEP(
                arrTy, slot, {zero, llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx), i)});
            builder.CreateStore(v, at);
        }
        bufferBases[nm] = builder.CreateGEP(arrTy, slot, {zero, zero}, nm + ".arr0");
        bufferElems[nm] = elemTy;
        bufferElemSigned[nm] = typeIsSigned(arr->getElementType());
    }

    // `KernelBuffer<T> name = param;` (4.8.1.2): the local indexes like the
    // parameter, and `name = other;` later rebinds it, so the base lives in a
    // pointer slot. Only a kernel parameter may be the source.
    std::string bufferParamNamed(const ExpressionPtr& e) {
        auto id = std::dynamic_pointer_cast<IdentifierExpression>(e);
        if (!id) return "";
        const std::string& src = id->getTextValue();
        if (bufferParams.count(src) || bufferSlots.count(src)) return src;
        return "";
    }
    void lowerBufferLocalDecl(const std::string& nm, const ExpressionPtr& initExpr) {
        std::string src = bufferParamNamed(initExpr);
        if (src.empty())
            unsupported("KernelBuffer local '" + nm + "' takes a kernel parameter "
                        "(or another such local) as its value; a kernel has no "
                        "other buffer to bind");
        checkKernelRedeclare(nm, "a buffer local", nullptr);
        llvm::Value* base = bufferBase(src);
        auto* slot = entryAlloca(base->getType(), nm + ".bufslot");
        builder.CreateStore(base, slot);
        bufferSlots[nm] = slot;
        bufferBases[nm] = slot;
        bufferElems[nm] = bufferElems[src];
        bufferElemSigned[nm] = bufferElemSigned[src];
    }

    // Workgroup.reduce (workgroup-reduce spec 2, 3): each wave reduces, lane 0 of each wave
    // stores its partial in per-call-site scratch, a barrier, then every lane combines the
    // partials from wave 0 upward. A call site inside a loop ends with a second barrier.
    llvm::Value* lowerWorkgroupReduce(const std::vector<MethodCallParameter>& args) {
        using FOp = LoweringTarget::WaveReduceFOp;
        if (args.size() != 2) unsupported("Workgroup.reduce(op, value) arity");
        auto* c = llvm::dyn_cast<llvm::ConstantInt>(lowerExpr(args[0].expression));
        if (!c)
            unsupported("Workgroup.reduce op must be a compile-time GroupOp constant "
                        "(GroupOp.Add / .Max / .Min)");
        uint64_t ord = c->getZExtValue();
        if (ord > 2)
            unsupported("Workgroup.reduce: unknown GroupOp ordinal " + std::to_string(ord) +
                        " (Add=0, Max=1, Min=2)");
        llvm::Value* v = lowerExpr(args[1].expression);
        llvm::Type* elemTy = v->getType();
        const bool isF = elemTy->isFloatTy();
        const bool isSigned = exprSigned(args[1].expression);
        const bool is64 = elemTy->isIntegerTy(64) && isSigned;
        if (!isF && !is64 && !(elemTy->isIntegerTy(32) && isSigned))
            unsupported("Workgroup.reduce takes a float32, int32 or int64 value, not " +
                        cajetaScalarName(elemTy, isSigned));
        usedSubgroupOp_ = true;
        usedWorkgroupReduce_ = true;
        const FOp fop = ord == 0 ? FOp::Sum : ord == 1 ? FOp::Max : FOp::Min;
        llvm::Value* part;
        if (isF) part = target.waveReduceF32(builder, mod, fop, v);
        else if (is64) {
            using R64 = LoweringTarget::WaveReduce64Op;
            part = target.waveReduce64(builder, mod,
                                       ord == 0 ? R64::Sum : ord == 1 ? R64::SMax : R64::SMin, v);
        }
        else if (ord == 0) part = target.waveReduceSum(builder, mod, v);
        else part = target.waveReduce(builder, mod,
                                      ord == 1 ? LoweringTarget::WaveReduceOp::SMax
                                               : LoweringTarget::WaveReduceOp::SMin, v);

        const unsigned minW = std::max(1u, target.minWaveWidth());
        const uint64_t slots = (blockLimit_ + minW - 1) / minW;
        llvm::ArrayType* arrTy = llvm::ArrayType::get(elemTy, slots);
        auto* gv = new llvm::GlobalVariable(
            mod, arrTy, /*isConstant=*/false, llvm::GlobalValue::InternalLinkage,
            llvm::UndefValue::get(arrTy),
            fn->getName().str() + "_wgreduce_" + std::to_string(wgReduceSites_++),
            /*InsertBefore=*/nullptr, llvm::GlobalValue::NotThreadLocal, kSharedAS);
        gv->setAlignment(llvm::MaybeAlign(16));

        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        auto asI32 = [&](llvm::Value* x) { return builder.CreateZExtOrTrunc(x, i32); };
        llvm::Value* width = asI32(target.waveWidth(builder, mod));
        llvm::Value* lane = asI32(varying(target.waveLaneId(builder, mod)));
        llvm::Value* dx = asI32(groupDim(0));
        llvm::Value* dy = asI32(groupDim(1));
        llvm::Value* dz = asI32(groupDim(2));
        llvm::Value* flat = builder.CreateAdd(
            asI32(varying(target.threadId(builder, mod, 0))),
            builder.CreateMul(builder.CreateAdd(
                asI32(varying(target.threadId(builder, mod, 1))),
                builder.CreateMul(asI32(varying(target.threadId(builder, mod, 2))), dy)), dx),
            "wgr.flat");
        llvm::Value* waveIdx = builder.CreateUDiv(flat, width, "wgr.wave");
        auto slot = [&](llvm::Value* idx) {
            return builder.CreateInBoundsGEP(
                arrTy, gv, {llvm::ConstantInt::get(i64, 0), builder.CreateZExt(idx, i64)});
        };

        llvm::BasicBlock* storeBB = llvm::BasicBlock::Create(ctx, "wgr.store", fn);
        llvm::BasicBlock* joinBB = llvm::BasicBlock::Create(ctx, "wgr.join", fn);
        builder.CreateCondBr(builder.CreateICmpEQ(lane, builder.getInt32(0)), storeBB, joinBB);
        builder.SetInsertPoint(storeBB);
        builder.CreateStore(part, slot(waveIdx));
        builder.CreateBr(joinBB);
        builder.SetInsertPoint(joinBB);
        target.workgroupBarrier(builder, mod);
        llvm::BasicBlock* readBB = llvm::BasicBlock::Create(ctx, "wgr.read", fn);
        markWorkgroupReduce(builder.CreateBr(readBB));
        builder.SetInsertPoint(readBB);

        auto combine = [&](llvm::Value* a, llvm::Value* b) -> llvm::Value* {
            if (isF) {
                if (fop == FOp::Sum) return builder.CreateFAdd(a, b, "wgr.add");
                return builder.CreateBinaryIntrinsic(
                    fop == FOp::Max ? llvm::Intrinsic::maxnum : llvm::Intrinsic::minnum, a, b);
            }
            if (fop == FOp::Sum) return builder.CreateAdd(a, b, "wgr.add");
            return builder.CreateBinaryIntrinsic(
                fop == FOp::Max ? llvm::Intrinsic::smax : llvm::Intrinsic::smin, a, b);
        };
        // Stack slots, not phis: barrier fission privatizes an alloca per work-item.
        llvm::AllocaInst* accSlot = entryAlloca(elemTy, "wgr.acc");
        llvm::AllocaInst* iSlot = entryAlloca(i32, "wgr.i");
        builder.CreateStore(builder.CreateLoad(elemTy, slot(builder.getInt32(0)), "wgr.p0"),
                            accSlot);
        builder.CreateStore(builder.getInt32(1), iSlot);
        llvm::BasicBlock* loopBB = llvm::BasicBlock::Create(ctx, "wgr.loop", fn);
        llvm::BasicBlock* bodyBB = llvm::BasicBlock::Create(ctx, "wgr.body", fn);
        llvm::BasicBlock* doneBB = llvm::BasicBlock::Create(ctx, "wgr.done", fn);
        builder.CreateBr(loopBB);
        builder.SetInsertPoint(loopBB);
        // Computed in the header: cpu fission may run the header once for the group and the
        // body per work-item, so the bound must not come from an earlier work-item loop.
        llvm::Value* rWidth = asI32(target.waveWidth(builder, mod));
        llvm::Value* threads = builder.CreateMul(
            builder.CreateMul(asI32(groupDim(0)), asI32(groupDim(1))),
            asI32(groupDim(2)));
        llvm::Value* nWaves = builder.CreateUDiv(
            builder.CreateAdd(threads, builder.CreateSub(rWidth, builder.getInt32(1))),
            rWidth, "wgr.waves");
        llvm::Value* i = builder.CreateLoad(i32, iSlot, "wgr.iv");
        builder.CreateCondBr(builder.CreateICmpULT(i, nWaves), bodyBB, doneBB);
        builder.SetInsertPoint(bodyBB);
        llvm::Value* next = combine(builder.CreateLoad(elemTy, accSlot, "wgr.accv"),
                                    builder.CreateLoad(elemTy, slot(i), "wgr.pi"));
        builder.CreateStore(next, accSlot);
        builder.CreateStore(builder.CreateAdd(i, builder.getInt32(1)), iSlot);
        builder.CreateBr(loopBB);
        builder.SetInsertPoint(doneBB);
        llvm::Value* acc = builder.CreateLoad(elemTy, accSlot, "wgr.result");
        if (loopDepth_ > 0) target.workgroupBarrier(builder, mod);
        return acc;
    }

    // Workgroup.scan (int64-scan-verbs spec 4): each wave scans its lanes, the wave's last
    // lane stores the wave's total in per-call-site scratch, a barrier, then each lane combines
    // the totals of the waves before its own and adds its in-wave prefix. A call site inside a
    // loop ends its loop's every pass with a barrier instead (popLoop).
    llvm::Value* lowerWorkgroupScan(const std::vector<MethodCallParameter>& args) {
        if (args.size() != 2) unsupported("Workgroup.scan(op, value) arity");
        auto* c = llvm::dyn_cast<llvm::ConstantInt>(lowerExpr(args[0].expression));
        if (!c)
            unsupported("Workgroup.scan op must be a compile-time GroupOp constant "
                        "(GroupOp.Add / .Max / .Min)");
        uint64_t ord = c->getZExtValue();
        if (ord > 2)
            unsupported("Workgroup.scan: unknown GroupOp ordinal " + std::to_string(ord) +
                        " (Add=0, Max=1, Min=2)");
        llvm::Value* v = lowerExpr(args[1].expression);
        llvm::Type* elemTy = v->getType();
        const bool isSigned = exprSigned(args[1].expression);
        const bool is64 = elemTy->isIntegerTy(64);
        if (!isSigned || !(is64 || elemTy->isIntegerTy(32)))
            unsupported("Workgroup.scan takes an int32 or int64 value, not " +
                        cajetaScalarName(elemTy, isSigned));
        usedSubgroupOp_ = true;
        usedWorkgroupScan_ = true;
        llvm::Value* ex;
        if (ord == 0)
            ex = is64 ? target.waveScan64(builder, mod, v)
                      : builder.CreateZExtOrTrunc(
                            target.waveScan(builder, mod, LoweringTarget::WaveScanOp::Sum, v),
                            elemTy);
        else
            ex = target.waveScanMinMax(builder, mod, ord == 1, v);
        ex = varying(ex);
        const unsigned bits = elemTy->getIntegerBitWidth();
        llvm::Value* ident = llvm::ConstantInt::get(
            elemTy, ord == 0 ? llvm::APInt(bits, 0)
                  : ord == 1 ? llvm::APInt::getSignedMinValue(bits)
                             : llvm::APInt::getSignedMaxValue(bits));
        auto combine = [&](llvm::Value* a, llvm::Value* b) -> llvm::Value* {
            if (ord == 0) return builder.CreateAdd(a, b, "wgs.add");
            return builder.CreateBinaryIntrinsic(
                ord == 1 ? llvm::Intrinsic::smax : llvm::Intrinsic::smin, a, b);
        };

        const unsigned minW = std::max(1u, target.minWaveWidth());
        const uint64_t slots = (blockLimit_ + minW - 1) / minW;
        llvm::ArrayType* arrTy = llvm::ArrayType::get(elemTy, slots);
        auto* gv = new llvm::GlobalVariable(
            mod, arrTy, /*isConstant=*/false, llvm::GlobalValue::InternalLinkage,
            llvm::UndefValue::get(arrTy),
            fn->getName().str() + "_wgscan_" + std::to_string(wgReduceSites_++),
            /*InsertBefore=*/nullptr, llvm::GlobalValue::NotThreadLocal, kSharedAS);
        gv->setAlignment(llvm::MaybeAlign(16));

        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        auto asI32 = [&](llvm::Value* x) { return builder.CreateZExtOrTrunc(x, i32); };
        auto flatIndex = [&]() {
            llvm::Value* dx = asI32(groupDim(0));
            llvm::Value* dy = asI32(groupDim(1));
            return builder.CreateAdd(
                asI32(varying(target.threadId(builder, mod, 0))),
                builder.CreateMul(builder.CreateAdd(
                    asI32(varying(target.threadId(builder, mod, 1))),
                    builder.CreateMul(asI32(varying(target.threadId(builder, mod, 2))), dy)), dx),
                "wgs.flat");
        };
        auto groupThreads = [&]() {
            return builder.CreateMul(builder.CreateMul(asI32(groupDim(0)), asI32(groupDim(1))),
                                     asI32(groupDim(2)), "wgs.threads");
        };
        auto slot = [&](llvm::Value* idx) {
            return builder.CreateInBoundsGEP(
                arrTy, gv, {llvm::ConstantInt::get(i64, 0), builder.CreateZExt(idx, i64)});
        };
        llvm::Value* width = asI32(target.waveWidth(builder, mod));
        llvm::Value* lane = asI32(varying(target.waveLaneId(builder, mod)));
        llvm::Value* flat = flatIndex();
        // The wave's last lane: the wave's top lane, or the workgroup's last lane when the
        // last wave is partial.
        llvm::Value* isLast = builder.CreateOr(
            builder.CreateICmpEQ(lane, builder.CreateSub(width, builder.getInt32(1))),
            builder.CreateICmpEQ(flat, builder.CreateSub(groupThreads(), builder.getInt32(1))),
            "wgs.last");
        llvm::BasicBlock* storeBB = llvm::BasicBlock::Create(ctx, "wgs.store", fn);
        llvm::BasicBlock* joinBB = llvm::BasicBlock::Create(ctx, "wgs.join", fn);
        builder.CreateCondBr(isLast, storeBB, joinBB);
        builder.SetInsertPoint(storeBB);
        builder.CreateStore(combine(ex, v), slot(builder.CreateUDiv(flat, width, "wgs.wave")));
        builder.CreateBr(joinBB);
        builder.SetInsertPoint(joinBB);
        target.workgroupBarrier(builder, mod);
        llvm::BasicBlock* readBB = llvm::BasicBlock::Create(ctx, "wgs.read", fn);
        markWorkgroupReduce(builder.CreateBr(readBB));
        builder.SetInsertPoint(readBB);

        // Stack slots, not phis: barrier fission privatizes an alloca per work-item. The loop
        // runs over every wave with a bound uniform across the workgroup, and takes a total
        // only from the waves before this lane's own.
        llvm::AllocaInst* accSlot = entryAlloca(elemTy, "wgs.acc");
        llvm::AllocaInst* iSlot = entryAlloca(i32, "wgs.i");
        builder.CreateStore(ident, accSlot);
        builder.CreateStore(builder.getInt32(0), iSlot);
        llvm::BasicBlock* loopBB = llvm::BasicBlock::Create(ctx, "wgs.loop", fn);
        llvm::BasicBlock* bodyBB = llvm::BasicBlock::Create(ctx, "wgs.body", fn);
        llvm::BasicBlock* doneBB = llvm::BasicBlock::Create(ctx, "wgs.done", fn);
        builder.CreateBr(loopBB);
        builder.SetInsertPoint(loopBB);
        llvm::Value* rWidth = asI32(target.waveWidth(builder, mod));
        llvm::Value* nWaves = builder.CreateUDiv(
            builder.CreateAdd(groupThreads(), builder.CreateSub(rWidth, builder.getInt32(1))),
            rWidth, "wgs.waves");
        llvm::Value* i = builder.CreateLoad(i32, iSlot, "wgs.iv");
        builder.CreateCondBr(builder.CreateICmpULT(i, nWaves), bodyBB, doneBB);
        builder.SetInsertPoint(bodyBB);
        llvm::Value* myWave = builder.CreateUDiv(flatIndex(), asI32(target.waveWidth(builder, mod)),
                                                 "wgs.mywave");
        llvm::Value* accv = builder.CreateLoad(elemTy, accSlot, "wgs.accv");
        llvm::Value* next = builder.CreateSelect(
            builder.CreateICmpULT(i, myWave),
            combine(accv, builder.CreateLoad(elemTy, slot(i), "wgs.ti")), accv);
        builder.CreateStore(next, accSlot);
        builder.CreateStore(builder.CreateAdd(i, builder.getInt32(1)), iSlot);
        builder.CreateBr(loopBB);
        builder.SetInsertPoint(doneBB);
        llvm::Value* acc = combine(builder.CreateLoad(elemTy, accSlot, "wgs.before"), ex);
        if (loopDepth_ > 0) {
            LoopTarget* loop = nullptr;
            for (auto it = loopTargets.rbegin(); it != loopTargets.rend(); ++it)
                if (it->isLoop) { loop = &*it; break; }
            if (loop && loop->continueBB) loop->tailBarrier = true;
            else target.workgroupBarrier(builder, mod);   // an unrolled loop: no pass end to own
        }
        return acc;
    }

    // Lower `Shared<T> name = shared T[size]` to one module-level addrspace(3)
    // global - shared memory is per block, not a per-thread alloca - and
    // register its decayed element pointer so tile[i] reuses the buffer path.
    void lowerSharedDecl(const std::string& nm, const CajetaTypePtr& declType,
                         const std::shared_ptr<NewExpression>& ne) {
        llvm::Type* elemTy = nullptr;
        bool elemSigned = true;
        if (auto cls = std::dynamic_pointer_cast<CajetaClass>(declType)) {
            if (!cls->getTypeArguments().empty()) {
                elemTy = deviceScalarType(cls->getTypeArguments()[0], ctx);
                elemSigned = typeIsSigned(cls->getTypeArguments()[0]);
            }
        }
        if (!elemTy) unsupported("shared local '" + nm +
                                 "' needs a scalar element type (Shared<T>)");
        checkKernelRedeclare(nm, "a Shared<T>/buffer base", elemTy);

        uint32_t swizStride = 0;
        if (declType && declType->toCanonical().compare(
                            0, std::string("cajeta.xpu.Swizzled").size(),
                            "cajeta.xpu.Swizzled") == 0) {
            auto cls = std::dynamic_pointer_cast<CajetaClass>(declType);
            if (!cls || cls->getTypeArguments().size() != 2)
                unsupported("Swizzled requires <T, S> (element type, row stride)");
            auto s = std::dynamic_pointer_cast<CajetaConstantType>(
                cls->getTypeArguments()[1]);
            if (!s) unsupported("Swizzled<T, S>: the row stride S must be an "
                                "integer constant");
            swizStride = (uint32_t) s->getValue();
            if (swizStride == 0 || (swizStride & (swizStride - 1)) != 0)
                unsupported("Swizzled<T, S>: the row stride S must be a power of "
                            "two (got " + std::to_string(swizStride) + ")");
        }

        // BlockPadded<T, Block, Pad>: insert `Pad` elements after every `Block`
        // logical elements (physical = a + (a/Block)*Pad).
        uint32_t blkPeriod = 0, blkPad = 0;
        if (declType && declType->toCanonical().compare(
                            0, std::string("cajeta.xpu.BlockPadded").size(),
                            "cajeta.xpu.BlockPadded") == 0) {
            auto cls = std::dynamic_pointer_cast<CajetaClass>(declType);
            if (!cls || cls->getTypeArguments().size() != 3)
                unsupported("BlockPadded requires <T, Block, Pad> (element type, "
                            "block size, pad Ã¢ÂÂ both in elements)");
            auto bk = std::dynamic_pointer_cast<CajetaConstantType>(
                cls->getTypeArguments()[1]);
            auto pd = std::dynamic_pointer_cast<CajetaConstantType>(
                cls->getTypeArguments()[2]);
            if (!bk || !pd)
                unsupported("BlockPadded<T, Block, Pad>: Block and Pad must be "
                            "integer constants");
            blkPeriod = (uint32_t) bk->getValue();
            blkPad = (uint32_t) pd->getValue();
            if (blkPeriod == 0)
                unsupported("BlockPadded<T, Block, Pad>: Block must be > 0");
        }

        auto acr = std::dynamic_pointer_cast<ArrayCreatorRest>(ne->getCreatorRest());
        if (!acr) unsupported("shared local '" + nm +
                              "' must be an array creation: `shared T[size]`");
        if (acr->getChildren().size() != 1) {
            unsupported("shared array '" + nm +
                        "' must have exactly one dimension");
        }
        auto sizeExpr = std::dynamic_pointer_cast<Expression>(
            acr->getChildren()[0]);
        llvm::Value* sizeV = lowerExpr(sizeExpr);  // constant => static path

        llvm::GlobalValue::LinkageTypes linkage;
        llvm::Constant* init;
        uint64_t n;
        bool isDynamic = false;
        if (auto* sizeCI = llvm::dyn_cast<llvm::ConstantInt>(sizeV)) {
            n = sizeCI->getZExtValue();
            if (n == 0) unsupported("shared array '" + nm + "' size must be > 0");
            linkage = llvm::GlobalValue::InternalLinkage;
        } else {
            if (emittedDynamicShared) {
                unsupported("at most one dynamic (runtime-sized) shared array "
                            "per kernel; '" + nm + "' is a second");
            }
            emittedDynamicShared = true;
            isDynamic = true;
            if (target.dynamicSharedNeedsConcreteSize()) {
                uint64_t elemBytes = mod.getDataLayout().getTypeAllocSize(elemTy);
                if (elemBytes != 4)
                    unsupported("dynamic Shared<T> currently requires a 4-byte "
                                "element (the runtime's shared-length spec constant "
                                "assumes 4 bytes); got a " +
                                std::to_string(elemBytes) + "-byte element");
                n = 256;
                linkage = llvm::GlobalValue::InternalLinkage;
            } else {
                n = 0;                                  // native extern shared
                linkage = llvm::GlobalValue::ExternalLinkage;
            }
        }
        llvm::ArrayType* arrTy = llvm::ArrayType::get(elemTy, n);
        init = (linkage == llvm::GlobalValue::ExternalLinkage)
                   ? nullptr                            // external: no initializer
                   : (llvm::Constant*) llvm::UndefValue::get(arrTy);
        // '_' not '.': the global's name becomes a target symbol and '.' is a
        // directive separator in PTX/AMDGCN asm.
        std::string gname = fn->getName().str() + "_" + nm;
        if (isDynamic && linkage == llvm::GlobalValue::InternalLinkage)
            gname = "cajeta_dynsh_" + gname;
        auto* gv = new llvm::GlobalVariable(
            mod, arrTy, /*isConstant=*/false, linkage, init,
            gname, /*InsertBefore=*/nullptr,
            llvm::GlobalValue::NotThreadLocal, kSharedAS);
        gv->setAlignment(llvm::MaybeAlign(16));

        if (isDynamic && linkage == llvm::GlobalValue::InternalLinkage) {
            arrayShared[nm] = {gv, arrTy};
            bufferElems[nm] = elemTy;
            bufferElemSigned[nm] = elemSigned;
            if (swizStride) swizzledBaseStride[gv] = swizStride;
            if (blkPeriod && blkPad) blockPadOfBase[gv] = {blkPeriod, blkPad};
            return;
        }
        llvm::Value* zero =
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx), 0);
        llvm::Value* base = builder.CreateGEP(arrTy, gv, {zero, zero},
                                              nm + ".base");
        bufferBases[nm] = base;
        bufferElems[nm] = elemTy;
        bufferElemSigned[nm] = elemSigned;
        if (swizStride) swizzledBaseStride[base] = swizStride;
        if (blkPeriod && blkPad) blockPadOfBase[base] = {blkPeriod, blkPad};
    }

    // Lower `Shared<T> tile = shared [v0, v1, ...]` to a per-block addrspace(3)
    // tile of the literal's length and store its values in. Every thread runs
    // the store loop - redundant but idempotent, so no barrier is needed.
    void lowerSharedArrayLiteral(
            const std::string& nm, const CajetaTypePtr& declType,
            const std::shared_ptr<ArrayLiteralExpression>& lit) {
        llvm::Type* elemTy = nullptr;
        bool elemSigned = true;
        if (auto cls = std::dynamic_pointer_cast<CajetaClass>(declType)) {
            if (!cls->getTypeArguments().empty()) {
                elemTy = deviceScalarType(cls->getTypeArguments()[0], ctx);
                elemSigned = typeIsSigned(cls->getTypeArguments()[0]);
            }
        }
        if (!elemTy) unsupported("shared array literal '" + nm +
                                 "' needs a scalar element type (Shared<T>)");
        checkKernelRedeclare(nm, "a Shared<T>/buffer base", elemTy);
        const auto& elems = lit->getElements();
        uint64_t n = elems.size();
        if (n == 0) unsupported("shared array literal '" + nm +
                                "' must be non-empty");

        llvm::ArrayType* arrTy = llvm::ArrayType::get(elemTy, n);
        std::string gname = fn->getName().str() + "_" + nm;
        auto* gv = new llvm::GlobalVariable(
            mod, arrTy, /*isConstant=*/false,
            llvm::GlobalValue::InternalLinkage,
            (llvm::Constant*) llvm::UndefValue::get(arrTy),
            gname, /*InsertBefore=*/nullptr,
            llvm::GlobalValue::NotThreadLocal, kSharedAS);
        gv->setAlignment(llvm::MaybeAlign(16));

        llvm::Value* zero =
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx), 0);
        llvm::Value* base = builder.CreateGEP(arrTy, gv, {zero, zero},
                                              nm + ".base");
        bufferBases[nm] = base;
        bufferElems[nm] = elemTy;
        bufferElemSigned[nm] = elemSigned;

        // Every thread runs this loop, so the values MUST be compile-time
        // constants; a per-thread value would race on the same shared slots.
        for (uint64_t i = 0; i < n; ++i) {
            auto ex = std::dynamic_pointer_cast<Expression>(elems[i]);
            llvm::Value* v = coerceTo(lowerExpr(ex), elemTy, exprSigned(ex));
            if (!llvm::isa<llvm::Constant>(v)) {
                unsupported("shared array literal '" + nm + "' element " +
                    std::to_string(i) + " is not a compile-time constant; a "
                    "shared literal fills a per-block tile with constant values "
                    "Ã¢ÂÂ use `shared T[N]` and assign at runtime for computed "
                    "values");
            }
            llvm::Value* idx =
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx), i);
            llvm::Value* slot = builder.CreateGEP(elemTy, base, idx);
            builder.CreateStore(v, slot);
        }
    }

    // Permute the element index `idx` through the backend's conflict-free
    // swizzle when `base` is a Swizzled<T,S> tile, else return `idx` unchanged.
    llvm::Value* maybeSwizzle(llvm::Value* base, llvm::Value* idx) {
        auto it = swizzledBaseStride.find(base);
        if (it != swizzledBaseStride.end())
            return target.swizzleAddr(builder, idx, it->second);
        auto bp = blockPadOfBase.find(base);
        if (bp != blockPadOfBase.end())
            return target.blockPadAddr(builder, idx, bp->second.first,
                                       bp->second.second);
        return idx;
    }

    // The swizzle row stride S if `e` is a bare identifier naming a Swizzled<T,S>
    // tile local, else 0 (not swizzled).
    uint32_t swizzleStrideOfArg(const ExpressionPtr& e) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto bb = bufferBases.find(id->getTextValue());
            if (bb != bufferBases.end()) {
                auto it = swizzledBaseStride.find(bb->second);
                if (it != swizzledBaseStride.end()) return it->second;
            }
        }
        return 0;
    }

    // The {block period, pad} of a BlockPadded tile named by `e`, else {0,0};
    // also returns the bare tile base in `*base`, which the additive pad needs.
    std::pair<uint32_t, uint32_t> blockPadOfArg(const ExpressionPtr& e,
                                                llvm::Value** base = nullptr) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto bb = bufferBases.find(id->getTextValue());
            if (bb != bufferBases.end()) {
                auto it = blockPadOfBase.find(bb->second);
                if (it != blockPadOfBase.end()) {
                    if (base) *base = bb->second;
                    return it->second;
                }
            }
        }
        return {0, 0};
    }

    // Coerce any scalar to an i1 truth value (for conditions).
    llvm::Value* toI1(llvm::Value* v) {
        if (v->getType()->isIntegerTy(1)) return v;
        if (v->getType()->isFloatingPointTy())
            return builder.CreateFCmpONE(
                v, llvm::ConstantFP::get(v->getType(), 0.0));
        return builder.CreateICmpNE(
            v, llvm::ConstantInt::get(v->getType(), 0));
    }

    void lowerIf(const std::shared_ptr<IfStatement>& ifs) {
        llvm::Value* cond = toI1(lowerExpr(ifs->getCondition()));
        auto* thenBB = llvm::BasicBlock::Create(ctx, "if.then", fn);
        auto* endBB  = llvm::BasicBlock::Create(ctx, "if.end", fn);
        llvm::BasicBlock* elseBB =
            ifs->getElseBranch() ? llvm::BasicBlock::Create(ctx, "if.else", fn)
                                 : endBB;
        builder.CreateCondBr(cond, thenBB, elseBB);

        builder.SetInsertPoint(thenBB);
        lowerStatement(ifs->getThenBranch());
        if (!builder.GetInsertBlock()->hasTerminator()) builder.CreateBr(endBB);

        if (ifs->getElseBranch()) {
            builder.SetInsertPoint(elseBB);
            lowerStatement(ifs->getElseBranch());
            if (!builder.GetInsertBlock()->hasTerminator()) builder.CreateBr(endBB);
        }
        builder.SetInsertPoint(endBB);
    }

    static constexpr const char* kUnrolledExitRefusal =
        "break or continue inside a `for` loop unrolled over a fragment array; "
        "the loop is unrolled at compile time, so it runs every iteration";

    // `CooperativeMatrix<...>[2][4] acc;`: one fragment slot per element. False
    // when the array is not of fragments, so the caller tries other kinds.
    bool lowerFragmentArrayDecl(const std::string& nm, const CajetaTypePtr& declType,
                                const std::shared_ptr<VariableDeclarator>& vd) {
        std::vector<uint32_t> dims;
        bool sized = true;
        CajetaTypePtr inner = declType;
        while (auto a = std::dynamic_pointer_cast<CajetaArray>(inner)) {
            if (a->getFixedLength() <= 0) sized = false;
            else dims.push_back((uint32_t) a->getFixedLength());
            inner = a->getElementType();
        }
        if (!isCooperativeMatrixType(inner) && !isTileType(inner)) return false;
        if (!sized)
            unsupported("fragment array '" + nm + "' needs a compile-time constant "
                        "size in every dimension, a literal or an expression over "
                        "the class's template values: `CooperativeMatrix<...>[2][4] " +
                        nm + ";`");
        if (vd->getInitializer() && !vd->getInitializer()->getChildren().empty())
            unsupported("fragment array '" + nm + "' takes no initializer; declare "
                        "it as `CooperativeMatrix<...>[2][4] " + nm + ";`");
        // `T[2][4]` wraps the LAST bracket outermost; dims reads outside-in.
        std::reverse(dims.begin(), dims.end());
        uint64_t count = 1;
        for (uint32_t d : dims) count *= d;
        if (count > 256)
            unsupported("fragment array '" + nm + "' has " + std::to_string(count) +
                        " fragments; more than 256 cannot live in registers");
        checkKernelRedeclare(nm, "a fragment array", nullptr);
        std::vector<uint32_t> at(dims.size(), 0);
        for (uint64_t n = 0; n < count; ++n) {
            std::string key = nm;
            for (uint32_t v : at) key += "[" + std::to_string(v) + "]";
            coopMatrixSlots[key] = buildCoopMatrixSlot(inner, key);
            for (size_t d = dims.size(); d-- > 0;) {
                if (++at[d] < dims[d]) break;
                at[d] = 0;
            }
        }
        fragmentArrays[nm] = dims;
        return true;
    }

    // The slot key `acc[1][3]` an indexed fragment array names, or "" when `e`
    // is not one. Every index must be a compile-time constant in range.
    std::string fragmentSlotName(const ExpressionPtr& e) {
        std::vector<ExpressionPtr> idx;
        ExpressionPtr cur = e;
        while (auto ai = std::dynamic_pointer_cast<ArrayIndexExpression>(cur)) {
            idx.push_back(exprChild(ai, 1));
            cur = exprChild(ai, 0);
        }
        auto id = std::dynamic_pointer_cast<IdentifierExpression>(cur);
        if (!id || idx.empty()) return "";
        const std::string& nm = id->getTextValue();
        auto fa = fragmentArrays.find(nm);
        if (fa == fragmentArrays.end()) return "";
        std::reverse(idx.begin(), idx.end());
        const auto& dims = fa->second;
        if (idx.size() != dims.size())
            unsupported("fragment array '" + nm + "' has " +
                        std::to_string(dims.size()) + " dimensions and is indexed by " +
                        std::to_string(idx.size()));
        std::string key = nm;
        for (size_t k = 0; k < idx.size(); ++k) {
            auto* ci = llvm::dyn_cast<llvm::ConstantInt>(lowerExpr(idx[k]));
            if (!ci)
                unsupported("fragment array '" + nm + "' is indexed by a value that "
                            "is not a compile-time constant; index it from a `for` "
                            "loop whose trip is a compile-time constant, which is "
                            "unrolled");
            const uint64_t v = ci->getZExtValue();
            if (ci->isNegative() || v >= dims[k])
                unsupported("fragment array '" + nm + "': index " +
                            std::to_string(ci->getSExtValue()) + " is out of range "
                            "for a dimension of " + std::to_string(dims[k]));
            key += "[" + std::to_string(v) + "]";
        }
        return key;
    }

    bool usesFragmentArray(const AbstractSyntaxNodePtr& node) {
        if (!node) return false;
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(node))
            return fragmentArrays.count(id->getTextValue()) > 0;
        bool found = false;
        node->forEachSubNode([&](const AbstractSyntaxNodePtr& c) {
            if (!found) found = usesFragmentArray(c);
        });
        return found;
    }

    // Whether `node` reads or writes a fragment's elements by index
    // (get/set/row/col on a CooperativeMatrix local or parameter). A loop
    // over `elements()` with such a body unrolls at compile time, so each
    // access is at a constant position and lives in a register (spec §4.3:
    // the library fold must cost what the built-in costs).
    bool usesFragmentElements(const AbstractSyntaxNodePtr& node) {
        if (!node) return false;
        if (auto mc = std::dynamic_pointer_cast<MethodCallExpression>(node)) {
            const std::string& n = mc->getMethodCallName();
            if ((n == "get" || n == "set" || n == "row" || n == "col") &&
                !mc->getChildren().empty())
                if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(
                        mc->getChildren()[0]))
                    if (coopMatrixSlots.count(id->getTextValue())) return true;
        }
        bool found = false;
        node->forEachSubNode([&](const AbstractSyntaxNodePtr& c) {
            if (!found) found = usesFragmentElements(c);
        });
        return found;
    }

    // Unroll `for (T i = c0; <cond on i>; i = <expr on i>)` whose body uses a
    // fragment array: the body is lowered once per iteration with `i` bound to
    // that iteration's constant, so every fragment index in it is constant.
    // False, having emitted nothing that matters, when the trip is not a
    // compile-time constant; the loop then lowers as a loop, and an index by
    // its counter is refused by name.
    // The argument of `Unroll.from(start)` when `e` is that call, else null.
    static ExpressionPtr unrollStart(const ExpressionPtr& e) {
        auto mc = std::dynamic_pointer_cast<MethodCallExpression>(e);
        if (!mc || mc->getMethodCallName() != "from" || mc->getParameters().size() != 1
                || mc->getChildren().empty())
            return nullptr;
        auto id = std::dynamic_pointer_cast<IdentifierExpression>(mc->getChildren()[0]);
        if (!id || id->getTextValue() != "Unroll") return nullptr;
        return mc->getParameters()[0].expression;
    }

    // Whether `fs` declares its counter as `T i = Unroll.from(c)`.
    static bool asksUnroll(const std::shared_ptr<ForStatement>& fs) {
        auto lvd = std::dynamic_pointer_cast<LocalVariableDeclaration>(fs->getInit());
        if (!lvd || lvd->getVariableDeclarators().size() != 1) return false;
        auto vd = lvd->getVariableDeclarators().front();
        if (!vd || !vd->getInitializer() || vd->getInitializer()->getChildren().empty())
            return false;
        return unrollStart(std::dynamic_pointer_cast<Expression>(
                   vd->getInitializer()->getChildren()[0])) != nullptr;
    }

    bool tryUnrollFor(const std::shared_ptr<ForStatement>& fs) {
        auto lvd = std::dynamic_pointer_cast<LocalVariableDeclaration>(fs->getInit());
        if (!lvd || lvd->getVariableDeclarators().size() != 1 || !fs->getCondition())
            return false;
        auto vd = lvd->getVariableDeclarators().front();
        if (!vd || !vd->getInitializer()
                || vd->getInitializer()->getChildren().empty())
            return false;
        llvm::Type* ty = deviceScalarType(lvd->getType(), ctx);
        if (!ty || !ty->isIntegerTy()) return false;
        const std::string nm = vd->getIdentifier();
        const bool sgn = typeIsSigned(lvd->getType());
        auto initExpr = std::dynamic_pointer_cast<Expression>(
            vd->getInitializer()->getChildren()[0]);
        if (auto start = unrollStart(initExpr)) initExpr = start;
        auto asConst = [&](llvm::Value* v) -> llvm::Constant* {
            auto* c = llvm::dyn_cast<llvm::ConstantInt>(v);
            if (!c) return nullptr;
            return llvm::ConstantInt::get(ty, sgn ? c->getSExtValue()
                                                  : c->getZExtValue(), sgn);
        };
        llvm::Constant* cur = asConst(lowerExpr(initExpr));
        if (!cur) return false;
        // Every update must assign the counter.
        for (auto& u : fs->getUpdate()) {
            auto bin = std::dynamic_pointer_cast<BinaryOpExpression>(u);
            auto lhs = bin && bin->isAssignment()
                ? std::dynamic_pointer_cast<IdentifierExpression>(exprChild(bin, 0))
                : nullptr;
            if (!lhs || lhs->getTextValue() != nm) return false;
        }
        signedness[nm] = sgn;
        unrolledCounters[nm] = cur;
        auto cond0 = llvm::dyn_cast<llvm::ConstantInt>(
            toI1(lowerExpr(fs->getCondition())));
        if (!cond0) { unrolledCounters.erase(nm); return false; }
        unsigned trips = 0;
        for (bool go = cond0->isOne(); go;) {
            if (++trips > 1024)
                unsupported("a `for` loop over fragment array runs more than 1024 "
                            "times; it is unrolled at compile time");
            pushLoop(nullptr, nullptr);
            lowerStatement(fs->getBody());
            loopTargets.pop_back();
            for (auto& u : fs->getUpdate()) {
                auto bin = std::static_pointer_cast<BinaryOpExpression>(u);
                ExpressionPtr rhs = exprChild(bin, 1);
                llvm::Value* v = lowerExpr(rhs);
                if (bin->getBinaryOp() != BINARY_OP_ASSIGN)
                    v = applyBinOp(compoundBase(bin->getBinaryOp()), cur,
                                   coerceTo(v, ty, exprSigned(rhs)), sgn, false);
                llvm::Constant* next = asConst(coerceTo(v, ty, sgn));
                if (!next)
                    unsupported("the update of `for` counter '" + nm + "' is not a "
                                "compile-time constant; a loop over a fragment array "
                                "is unrolled");
                cur = next;
                unrolledCounters[nm] = cur;
            }
            auto c = llvm::dyn_cast<llvm::ConstantInt>(
                toI1(lowerExpr(fs->getCondition())));
            if (!c)
                unsupported("the condition of `for` counter '" + nm + "' stopped "
                            "being a compile-time constant");
            go = c->isOne();
        }
        unrolledCounters.erase(nm);
        return true;
    }

    // for (init; cond; update) body Ã¢ÂÂ BB shape mirrors the host
    // (Statement.cpp): head(cond) / body / update / exit; continueÃ¢ÂÂupdate.
    void lowerFor(const std::shared_ptr<ForStatement>& fs) {
        if (asksUnroll(fs)) {
            if (!tryUnrollFor(fs))
                unsupported("Unroll.from: the loop's start, bound or update is not a compile-time "
                            "constant, so it cannot be written out");
            return;
        }
        if (((!fragmentArrays.empty() && usesFragmentArray(fs->getBody()))
                 || (!coopMatrixSlots.empty() && usesFragmentElements(fs->getBody())))
                && tryUnrollFor(fs))
            return;
        if (fs->getInit()) lowerStatement(fs->getInit());
        auto* head = llvm::BasicBlock::Create(ctx, "for.head", fn);
        auto* body = llvm::BasicBlock::Create(ctx, "for.body", fn);
        auto* upd  = llvm::BasicBlock::Create(ctx, "for.update", fn);
        auto* exit = llvm::BasicBlock::Create(ctx, "for.exit", fn);
        builder.CreateBr(head);
        builder.SetInsertPoint(head);
        llvm::Value* cond = fs->getCondition()
            ? toI1(lowerExpr(fs->getCondition()))
            : llvm::ConstantInt::getTrue(ctx);   // null cond Ã¢ÂÂ always-true
        builder.CreateCondBr(cond, body, exit);
        builder.SetInsertPoint(body);
        pushLoop(upd, exit);
        lowerStatement(fs->getBody());
        popLoop();
        if (!builder.GetInsertBlock()->hasTerminator()) builder.CreateBr(upd);
        builder.SetInsertPoint(upd);
        for (auto& u : fs->getUpdate()) lowerExprStatement(u);
        builder.CreateBr(head);
        builder.SetInsertPoint(exit);
    }

    // Grid-stride for-each: `for (idx, elem : buf.range(count))` becomes
    // `for (idx = globalId.x; idx < count; idx += gridSize.x)`. Device buffers
    // carry no length, so the iterable must spell the count explicitly.
    void lowerEnhancedFor(const std::shared_ptr<EnhancedForStatement>& efs) {
        auto mc = std::dynamic_pointer_cast<MethodCallExpression>(
            efs->getIterableExpr());

        if (mc && mc->getMethodCallName() == "stripe" &&
                !mc->getChildren().empty()) {
            std::string recvName;
            if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(
                    mc->getChildren()[0]))
                recvName = id->getTextValue();
            if (recvName == "Group") {
                if (mc->getParameters().size() != 1)
                    throw cajeta::Exception(
                        "XPU kernel lowering: Group.stripe(n) takes exactly one "
                        "argument", "XPU-N02");
                llvm::Type* si32 = llvm::Type::getInt32Ty(ctx);
                llvm::Type* idxTy = efs->getElementType()
                    ? deviceScalarType(efs->getElementType(), ctx) : si32;
                if (!idxTy || !idxTy->isIntegerTy()) idxTy = si32;
                bool idxSigned =
                    efs->getElementType() && typeIsSigned(efs->getElementType());
                const std::string& idxName = efs->getElementName();
                llvm::Value* count = coerceTo(
                    lowerExpr(mc->getParameters()[0].expression), idxTy);
                llvm::Value* start =
                    coerceTo(varying(target.groupLaneId(builder, mod)), idxTy);
                llvm::Value* step =
                    coerceTo(target.groupWidth(builder, mod), idxTy);
                llvm::Value* idxSlot = entryAlloca(idxTy, idxName);
                builder.CreateStore(start, idxSlot);
                values[idxName] = idxSlot;
                slotTypes[idxName] = idxTy;
                signedness[idxName] = idxSigned;
                // The bound and the step live in SLOTS and are reloaded each
                // trip, as a source-level `while (b < n) { …; b = b + w; }`
                // does. The cpu backend's barrier fission carries state
                // between its work-item regions through memory, and a value
                // computed once before the loop and used inside it crosses
                // regions once the loop is scaffolded: "Instruction does not
                // dominate all uses" on the first Group.stripe kernel that ran
                // at the wave width (2026-09-28).
                llvm::Value* countSlot = entryAlloca(idxTy, idxName + ".n");
                builder.CreateStore(count, countSlot);
                llvm::Value* stepSlot = entryAlloca(idxTy, idxName + ".step");
                builder.CreateStore(step, stepSlot);

                auto* head = llvm::BasicBlock::Create(ctx, "stripe.head", fn);
                auto* body = llvm::BasicBlock::Create(ctx, "stripe.body", fn);
                auto* upd  = llvm::BasicBlock::Create(ctx, "stripe.update", fn);
                auto* exit = llvm::BasicBlock::Create(ctx, "stripe.exit", fn);
                builder.CreateBr(head);
                builder.SetInsertPoint(head);
                llvm::Value* i = builder.CreateLoad(idxTy, idxSlot, idxName);
                llvm::Value* n = builder.CreateLoad(idxTy, countSlot, idxName + ".n");
                builder.CreateCondBr(
                    builder.CreateICmpULT(i, n, "stripe.cmp"), body, exit);
                builder.SetInsertPoint(body);
                pushLoop(upd, exit);
                lowerStatement(efs->getBody());
                popLoop();
                if (!builder.GetInsertBlock()->hasTerminator())
                    builder.CreateBr(upd);
                builder.SetInsertPoint(upd);
                llvm::Value* next = builder.CreateAdd(
                    builder.CreateLoad(idxTy, idxSlot, idxName),
                    builder.CreateLoad(idxTy, stepSlot, idxName + ".step"),
                    "stripe.next");
                builder.CreateStore(next, idxSlot);
                builder.CreateBr(head);
                builder.SetInsertPoint(exit);
                return;
            }
        }

        std::string bufName;
        if (mc && mc->getMethodCallName() == "range" &&
            !mc->getChildren().empty()) {
            if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(
                    mc->getChildren()[0]))
                bufName = id->getTextValue();
        }
        if (bufName.empty()) {
            throw cajeta::Exception(
                "XPU kernel lowering: a for-each in a kernel must iterate "
                "`buffer.range(count)` (device buffers are unsized)", "XPU-N02");
        }
        auto bv = bufferBases.find(bufName);
        auto be = bufferElems.find(bufName);
        if (bv == bufferBases.end() || be == bufferElems.end()) {
            throw cajeta::Exception(
                "XPU kernel lowering: for-each receiver '" + bufName +
                "' is not a kernel buffer parameter", "XPU-N02");
        }
        if (mc->getParameters().size() != 1) {
            throw cajeta::Exception(
                "XPU kernel lowering: buffer.range(count) takes exactly one "
                "argument", "XPU-N02");
        }

        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);

        llvm::Type* idxTy =
            efs->getIteratorType() ? deviceScalarType(efs->getIteratorType(), ctx)
                                   : i32;
        if (!idxTy || !idxTy->isIntegerTy()) idxTy = i32;
        bool idxSigned =
            efs->getIteratorType() && typeIsSigned(efs->getIteratorType());

        llvm::Value* count =
            coerceTo(lowerExpr(mc->getParameters()[0].expression), idxTy);
        llvm::Value* stride = coerceTo(target.gridSize(builder, mod, 0), idxTy);

        const bool hasIdx = efs->getIteratorType() != nullptr;
        std::string idxName = hasIdx ? efs->getIteratorName()
                                     : (bufName + ".fe.idx");
        llvm::Value* idxSlot = entryAlloca(idxTy, idxName);
        builder.CreateStore(coerceTo(varying(target.globalId(builder, mod, 0)), idxTy),
                            idxSlot);
        if (hasIdx) {
            values[idxName] = idxSlot;
            slotTypes[idxName] = idxTy;
            signedness[idxName] = idxSigned;
        }

        llvm::Type* elemTy = be->second;
        const std::string& elemName = efs->getElementName();
        llvm::Value* elemSlot = entryAlloca(elemTy, elemName);
        values[elemName] = elemSlot;
        slotTypes[elemName] = elemTy;
        auto sit = bufferElemSigned.find(bufName);
        signedness[elemName] = sit != bufferElemSigned.end() ? sit->second : true;

        auto* head = llvm::BasicBlock::Create(ctx, "fe.head", fn);
        auto* body = llvm::BasicBlock::Create(ctx, "fe.body", fn);
        auto* upd  = llvm::BasicBlock::Create(ctx, "fe.update", fn);
        auto* exit = llvm::BasicBlock::Create(ctx, "fe.exit", fn);
        builder.CreateBr(head);

        builder.SetInsertPoint(head);
        llvm::Value* i = builder.CreateLoad(idxTy, idxSlot, idxName);
        // Thread indices are non-negative, so an unsigned compare is correct.
        builder.CreateCondBr(builder.CreateICmpULT(i, count, "fe.cmp"),
                             body, exit);

        builder.SetInsertPoint(body);
        llvm::Value* i64idx =
            builder.CreateIntCast(i, i64, /*isSigned=*/idxSigned);
        llvm::Value* addr =
            target.bufferElementPtr(builder, mod, bufferBase(bufName), elemTy, i64idx);
        builder.CreateStore(builder.CreateLoad(elemTy, addr, "fe.elem"),
                            elemSlot);
        pushLoop(upd, exit);
        lowerStatement(efs->getBody());
        popLoop();
        if (!builder.GetInsertBlock()->hasTerminator()) builder.CreateBr(upd);

        builder.SetInsertPoint(upd);
        llvm::Value* next = builder.CreateAdd(
            builder.CreateLoad(idxTy, idxSlot, idxName), stride, "fe.next");
        builder.CreateStore(next, idxSlot);
        builder.CreateBr(head);

        builder.SetInsertPoint(exit);
    }

    // while (cond) body Ã¢ÂÂ head(cond) / body / exit; continueÃ¢ÂÂhead.
    void lowerWhile(const std::shared_ptr<WhileStatement>& ws) {
        auto* head = llvm::BasicBlock::Create(ctx, "while.head", fn);
        auto* body = llvm::BasicBlock::Create(ctx, "while.body", fn);
        auto* exit = llvm::BasicBlock::Create(ctx, "while.exit", fn);
        builder.CreateBr(head);
        builder.SetInsertPoint(head);
        builder.CreateCondBr(toI1(lowerExpr(ws->getCondition())), body, exit);
        builder.SetInsertPoint(body);
        pushLoop(head, exit);
        lowerStatement(ws->getBody());
        popLoop();
        if (!builder.GetInsertBlock()->hasTerminator()) builder.CreateBr(head);
        builder.SetInsertPoint(exit);
    }

    // do body while (cond) Ã¢ÂÂ body / tail(cond) / exit; continueÃ¢ÂÂtail.
    void lowerDo(const std::shared_ptr<DoStatement>& ds) {
        auto* body = llvm::BasicBlock::Create(ctx, "do.body", fn);
        auto* tail = llvm::BasicBlock::Create(ctx, "do.tail", fn);
        auto* exit = llvm::BasicBlock::Create(ctx, "do.exit", fn);
        builder.CreateBr(body);
        builder.SetInsertPoint(body);
        pushLoop(tail, exit);
        lowerStatement(ds->getBody());
        popLoop();
        if (!builder.GetInsertBlock()->hasTerminator()) builder.CreateBr(tail);
        builder.SetInsertPoint(tail);
        builder.CreateCondBr(toI1(lowerExpr(ds->getCondition())), body, exit);
        builder.SetInsertPoint(exit);
    }

    void lowerExprStatement(const ExpressionPtr& expr) {
        if (auto bin = std::dynamic_pointer_cast<BinaryOpExpression>(expr)) {
            if (bin->isAssignment()) { lowerAssign(bin); return; }
        }
        lowerExpr(expr);
    }

    // `lhs = rhs` (plain) and `lhs op= rhs` (compound: load-op-store). Works on
    // both scalar locals and buffer elements via lowerLValueAddr.
    void lowerAssign(const std::shared_ptr<BinaryOpExpression>& bin) {
        ExpressionPtr lhs = exprChild(bin, 0);
        ExpressionPtr rhs = exprChild(bin, 1);
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(lhs);
                id && unrolledCounters.count(id->getTextValue()))
            unsupported("the counter '" + id->getTextValue() + "' of a `for` loop "
                        "unrolled over a fragment array is assigned in its body; "
                        "the loop's update is the only place it may change");
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(lhs);
                id && bufferSlots.count(id->getTextValue())) {
            std::string src = bufferParamNamed(rhs);
            if (src.empty() || bin->getBinaryOp() != BINARY_OP_ASSIGN)
                unsupported("KernelBuffer local '" + id->getTextValue() + "' is "
                            "rebound only by `= <kernel parameter>`");
            if (bufferElems[src] != bufferElems[id->getTextValue()])
                unsupported("KernelBuffer local '" + id->getTextValue() + "' is "
                            "rebound to a buffer of another element type");
            builder.CreateStore(bufferBase(src), bufferSlots[id->getTextValue()]);
            return;
        }
        if (tryMatrixElementAssign(bin, lhs, rhs)) return;  // m[r][c] = Ã¢ÂÂ¦ (B1)
        if (tryVectorElementAssign(bin, lhs, rhs)) return;
        auto [addr, elemTy] = lowerLValueAddr(lhs);
        llvm::Value* rv = lowerExpr(rhs);
        BinaryOp op = bin->getBinaryOp();
        bool rvSigned = exprSigned(rhs);
        if (op != BINARY_OP_ASSIGN) {
            llvm::Value* cur = builder.CreateLoad(elemTy, addr, "cur");
            rv = applyBinOp(compoundBase(op), cur, rv, lvalueSigned(lhs),
                            elemTy->isFloatingPointTy());
            rvSigned = lvalueSigned(lhs);
        }
        builder.CreateStore(coerceTo(rv, elemTy, rvSigned), addr);
    }

    static BinaryOp compoundBase(BinaryOp op) {
        switch (op) {
            case BINARY_OP_ADD_EQUALS: return BINARY_OP_ADD;
            case BINARY_OP_SUB_EQUALS: return BINARY_OP_SUB;
            case BINARY_OP_MUL_EQUALS: return BINARY_OP_MUL;
            case BINARY_OP_DIV_EQUALS: return BINARY_OP_DIV;
            case BINARY_OP_MOD_EQUALS: return BINARY_OP_MOD;
            case BINARY_OP_BITAND_EQUALS: return BINARY_OP_BITAND;
            case BINARY_OP_BITOR_EQUALS:  return BINARY_OP_BITOR;
            case BINARY_OP_BITXOR_EQUALS: return BINARY_OP_BITXOR;
            case BINARY_OP_SHIFTLEFT_EQUALS:   return BINARY_OP_SHIFTLEFT;
            case BINARY_OP_SHIFTRIGHT_EQUALS:  return BINARY_OP_SHIFTRIGHT;
            case BINARY_OP_USHIFTRIGHT_EQUALS: return BINARY_OP_USHIFTRIGHT;
            default: return BINARY_OP_ADD;  // unreachable (caller gated)
        }
    }

    // A non-type parameter of the kernel's class template instantiation
    // (`TM` in `Tile<4>`), as its argument at the parameter's declared width
    // and signedness. A local of the same name shadows it, since locals
    // resolve first. Null when `nm` names no such parameter.
    llvm::Constant* templateConstant(const std::string& nm,
                                     bool* isSigned = nullptr) {
        if (!cls) return nullptr;
        const auto& params = cls->getTypeParameters();
        const auto& args = cls->getTypeArguments();
        for (size_t i = 0; i < params.size() && i < args.size(); ++i) {
            if (!params[i].isNonType || params[i].name != nm) continue;
            auto c = std::dynamic_pointer_cast<CajetaConstantType>(args[i]);
            if (!c) return nullptr;
            const std::string& prim = params[i].nonTypePrimitive;
            unsigned bits = 32;
            size_t d = prim.find_first_of("0123456789");
            if (d != std::string::npos) bits = (unsigned) std::stoul(prim.substr(d));
            const bool sgn = prim.empty() || prim[0] != 'u';
            if (isSigned) *isSigned = sgn;
            return llvm::ConstantInt::get(llvm::IntegerType::get(ctx, bits),
                                          (uint64_t) c->getValue(), sgn);
        }
        return nullptr;
    }

    bool lvalueSigned(const ExpressionPtr& e) {
        if (auto* f = structFieldOf(e)) return f->isSigned;
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto it = signedness.find(id->getTextValue());
            return it != signedness.end() ? it->second : true;
        }
        if (auto ai = std::dynamic_pointer_cast<ArrayIndexExpression>(e)) {
            if (auto b = std::dynamic_pointer_cast<IdentifierExpression>(
                    exprChild(ai, 0))) {
                auto it = bufferElemSigned.find(b->getTextValue());
                return it != bufferElemSigned.end() ? it->second : true;
            }
        }
        return true;
    }

    // ---- expressions ----------------------------------------------------

    llvm::Value* lowerExpr(const ExpressionPtr& expr) {
        if (!expr) unsupported("null expression");

        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(expr)) {
            const std::string& nm = id->getTextValue();
            if (auto uc = unrolledCounters.find(nm); uc != unrolledCounters.end())
                return uc->second;
            if (bufferBases.count(nm)) return bufferBase(nm);  // buffer base ptr
            auto it = values.find(nm);
            if (it != values.end())
                return builder.CreateLoad(slotTypes[nm], it->second, nm);  // load slot
            auto sv = structValues.find(nm);
            if (sv != structValues.end()) return sv->second;
            if (llvm::Value* own = ownField(nm)) return own;
            if (llvm::Constant* c = templateConstant(nm)) return c;
            if (bindStaticTable(nm)) return bufferBase(nm);
            if (StructurePropertyPtr prop = staticConstant(nm))
                return lowerExpr(staticConstantInit(prop));
            if (outOfScope.count(nm))
                unsupported("'" + nm + "' is not in scope here: it was declared in a block that "
                            "has closed (a sibling block, or a loop's counter past its loop), and "
                            "a kernel follows the host's scopes");
            unsupported("unbound identifier '" + nm + "'");
        }
        if (auto il = std::dynamic_pointer_cast<IntegerLiteralExpression>(expr)) {
            // Parse via APInt honoring the radix, never std::stoll: it reads the
            // wrong base, stops at `_`, and throws on overflow.
            uint8_t radix; size_t prefixLen = 0;
            switch (il->getIntegerLiteralType()) {
                case INTEGER_LITERAL_TYPE_BINARY: radix = 2;  prefixLen = 2; break;
                case INTEGER_LITERAL_TYPE_OCT:    radix = 8;  prefixLen = 0; break;
                case INTEGER_LITERAL_TYPE_HEX:    radix = 16; prefixLen = 2; break;
                default:                          radix = 10; prefixLen = 0; break;
            }
            std::string text = il->getRawValue();
            if (prefixLen && text.size() >= prefixLen) text.erase(0, prefixLen);
            bool hasLSuffix = !text.empty() && (text.back() == 'l' || text.back() == 'L');
            if (hasLSuffix) text.pop_back();
            text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
            if (text.empty()) text = "0";
            llvm::APInt full(64, text, radix);
            unsigned width = 32;
            if (il->getResolvedType())
                if (llvm::Type* rt = deviceScalarType(il->getResolvedType(), ctx))
                    if (rt->isIntegerTy()) width = rt->getIntegerBitWidth();
            if (hasLSuffix || full.getActiveBits() > 32) width = 64;
            return llvm::ConstantInt::get(ctx, full.zextOrTrunc(width));
        }
        if (auto fl = std::dynamic_pointer_cast<FloatLiteralExpression>(expr)) {
            std::string text = fl->getRawValue();
            bool wantF32 = true;
            if (!text.empty()) {
                char last = text.back();
                if (last == 'd' || last == 'D') wantF32 = false;
                else if (last == 'f' || last == 'F') wantF32 = true;
                else if (fl->getResolvedType())
                    if (llvm::Type* rt = deviceScalarType(fl->getResolvedType(), ctx))
                        wantF32 = rt->isFloatTy();
                if (last=='f'||last=='F'||last=='d'||last=='D') text.pop_back();
            }
            const llvm::fltSemantics& sem = wantF32 ? llvm::APFloat::IEEEsingle()
                                                    : llvm::APFloat::IEEEdouble();
            llvm::APFloat apf(sem);
            if (!apf.convertFromString(text, llvm::APFloat::rmNearestTiesToEven))
                return llvm::ConstantFP::getZero(
                    wantF32 ? llvm::Type::getFloatTy(ctx)
                            : llvm::Type::getDoubleTy(ctx));
            return llvm::ConstantFP::get(ctx, apf);
        }
        if (auto tl = std::dynamic_pointer_cast<TextLiteralExpression>(expr)) {
            if (tl->getLiteralType() == LITERAL_TYPE_BOOL) {
                return llvm::ConstantInt::get(llvm::Type::getInt1Ty(ctx),
                                              tl->getRawValue() == "true" ? 1 : 0);
            }
            if (tl->getLiteralType() == LITERAL_TYPE_STRING ||
                tl->getLiteralType() == LITERAL_TYPE_TEXT_BLOCK) {
                return builder.CreateGlobalString(decodeKernelString(tl->getRawValue()),
                                                  "kstr");
            }
            unsupported("text/string literal in kernel body");
        }
        if (auto ne = std::dynamic_pointer_cast<NewExpression>(expr)) {
            // Value types are tried before Vector so a user value type is not
            // mistaken for the builtin.
            if (llvm::Value* vt = lowerNewValueType(ne)) return vt;
            if (llvm::Value* mt = lowerNewMatrix(ne)) return mt;
            if (llvm::Value* qt = lowerNewQuaternion(ne)) return qt;
            return lowerNewVector(ne);
        }
        if (auto mc = std::dynamic_pointer_cast<MethodCallExpression>(expr)) {
            return lowerBuiltinCall(mc);
        }
        if (auto ai = std::dynamic_pointer_cast<ArrayIndexExpression>(expr)) {
            // Matrix indexing runs before the vector path: m[r] is a row, not a
            // flat lane.
            if (llvm::Value* me = matrixIndexRead(ai)) return me;
            if (llvm::Value* ve = vectorIndexRead(ai)) return ve;
            auto [addr, elemTy] = lowerLValueAddr(ai);
            return builder.CreateLoad(elemTy, addr, "elem");
        }
        if (auto dot = std::dynamic_pointer_cast<DotExpression>(expr)) {
            if (llvm::Value* fv = structFieldRead(expr)) return fv;
            if (llvm::Value* cv = vectorComponentRead(dot)) return cv;
            if (auto lhs = std::dynamic_pointer_cast<IdentifierExpression>(
                    exprChild(dot, 0))) {
                if (auto v = CajetaType::lookupEnumConstant(lhs->getTextValue(),
                                                            dot->getIdentifier()))
                    return llvm::ConstantInt::get(
                        llvm::Type::getInt32Ty(ctx), (uint64_t) *v,
                        /*isSigned=*/true);
            }
            if (auto lhs = std::dynamic_pointer_cast<IdentifierExpression>(
                    exprChild(dot, 0)); lhs && namesOwnClass(lhs->getTextValue())) {
                if (bindStaticTable(dot->getIdentifier()))
                    return bufferBase(dot->getIdentifier());
                if (StructurePropertyPtr prop = staticConstant(dot->getIdentifier()))
                    return lowerExpr(staticConstantInit(prop));
            }
            unsupported("field access Ã¢ÂÂ only POD-struct kernel params and enum "
                        "constants support 'name.field'");
        }
        if (auto bin = std::dynamic_pointer_cast<BinaryOpExpression>(expr)) {
            return lowerBinaryOp(bin);
        }
        if (auto pre = std::dynamic_pointer_cast<PrefixExpression>(expr)) {
            return lowerPrefix(pre);
        }
        if (auto post = std::dynamic_pointer_cast<PostfixExpression>(expr)) {
            return lowerPostfix(post);
        }
        if (auto cast = std::dynamic_pointer_cast<CastExpression>(expr)) {
            llvm::Value* v = lowerExpr(exprChild(cast, 0));
            CajetaTypePtr ct = cast->getResolvedType();
            if (!ct) ct = cast->getDestType();
            llvm::Type* dst = deviceScalarType(ct, ctx);
            if (!dst) unsupported("cast to non-scalar type");
            return castNumeric(v, dst, typeIsSigned(ct),
                               exprSigned(exprChild(cast, 0)));
        }
        if (auto call = std::dynamic_pointer_cast<CallExpression>(expr)) {
            auto callee = call->getCallee();
            if (auto ai = std::dynamic_pointer_cast<ArrayIndexExpression>(callee)) {
                if (auto baseId = std::dynamic_pointer_cast<IdentifierExpression>(
                        exprChild(ai, 0))) {
                    auto cit = callables.find(baseId->getTextValue());
                    if (cit != callables.end() && cit->second.isTable) {
                        llvm::Value* tag = lowerExpr(exprChild(ai, 1));
                        return emitCallableDispatch(cit->second, tag,
                                                    call->getArgs());
                    }
                }
            }
            unsupported("postfix call in kernel body (only a device dispatch "
                        "table `ops[i](...)` is callable here)");
        }
        // `#x` and the `#=` desugar. A device kernel has no heap, no drop
        // chain and no live-allocation set, so there is no title for the
        // transfer to carry: `int64 c #= 0` denotes exactly what
        // `int64 c = 0` denotes. Forward to the operand.
        //
        // NOT a silent acceptance of something sharp. The rejection this
        // replaces was reached by `ExpandProbe.f32MatVecKernel`, whose only
        // sharp spelling was a loop counter's initializer, and it cost the
        // kernel its device code on every backend.
        if (auto mv = std::dynamic_pointer_cast<MoveExpression>(expr)) {
            return lowerExpr(exprChild(mv, 0));
        }
        if (auto bs = std::dynamic_pointer_cast<BooleanSwitchExpression>(expr)) {
            return lowerTernary(bs);
        }
        if (auto sw = std::dynamic_pointer_cast<SwitchExpression>(expr)) {
            return lowerSwitchExpr(sw);
        }
        // Name the form and the line. A note that says only "expression form"
        // leaves bisecting the kernel by hand as the only way to find out
        // which statement lost the build its kernel.
        unsupported(describeExpr(expr, "expression form in kernel body"));
    }

    // "<what>: <Kind> at line L, column C, near `<text>`" — every piece the
    // reader needs to go straight to the statement.
    std::string describeExpr(const ExpressionPtr& expr, const char* what) {
        std::string out = what;
        if (!expr) return out + ": <null node>";
        out += ": ";
        out += cajeta::ownership::toString(expr->kind());
        out += " at line " + std::to_string(expr->getSourceLine())
             + ", column " + std::to_string(expr->getSourceColumn());
        const std::string& text = expr->getSourceText();
        if (!text.empty()) out += ", near `" + text + "`";
        return out;
    }

    llvm::Value* lowerPrefix(const std::shared_ptr<PrefixExpression>& pre) {
        ExpressionPtr operand = exprChild(pre, 0);
        switch (pre->getOp()) {
            case PREFIX_OP_POSITIVE:
                return lowerExpr(operand);
            case PREFIX_OP_NEGATIVE: {
                llvm::Value* v = lowerExpr(operand);
                return v->getType()->isFloatingPointTy() ? builder.CreateFNeg(v)
                                                          : builder.CreateNeg(v);
            }
            case PREFIX_OP_BITNOT:
                return builder.CreateNot(lowerExpr(operand));
            case PREFIX_OP_LOGNOT:
                return builder.CreateXor(toI1(lowerExpr(operand)),
                                         llvm::ConstantInt::getTrue(ctx));
            case PREFIX_OP_INC:
            case PREFIX_OP_DEC:
                return lowerIncDec(operand, pre->getOp() == PREFIX_OP_INC,
                                   /*returnOld=*/false);
        }
        unsupported("prefix operator");
    }

    llvm::Value* lowerPostfix(const std::shared_ptr<PostfixExpression>& post) {
        return lowerIncDec(exprChild(post, 0),
                           post->getOp() == POSTFIX_OP_INC, /*returnOld=*/true);
    }

    // Shared ++/-- on an l-value: load, ÃÂ±1, store. returnOld picks postfix
    // (old value) vs prefix (new value) semantics.
    llvm::Value* lowerIncDec(const ExpressionPtr& operand, bool inc,
                             bool returnOld) {
        auto [addr, ty] = lowerLValueAddr(operand);
        llvm::Value* cur = builder.CreateLoad(ty, addr, "cur");
        bool fp = ty->isFloatingPointTy();
        llvm::Value* one = fp ? (llvm::Value*) llvm::ConstantFP::get(ty, 1.0)
                              : (llvm::Value*) llvm::ConstantInt::get(ty, 1);
        llvm::Value* nv = applyBinOp(inc ? BINARY_OP_ADD : BINARY_OP_SUB,
                                     cur, one, lvalueSigned(operand), fp);
        builder.CreateStore(nv, addr);
        return returnOld ? cur : nv;
    }

    llvm::Value* castNumeric(llvm::Value* v, llvm::Type* dst, bool dstSigned,
                             bool srcSigned) {
        llvm::Type* src = v->getType();
        if (src == dst) return v;
        bool sFp = src->isFloatingPointTy(), dFp = dst->isFloatingPointTy();
        if (sFp && dFp)   return builder.CreateFPCast(v, dst);
        if (!sFp && !dFp) return builder.CreateIntCast(v, dst, srcSigned);
        if (!sFp && dFp)  return srcSigned ? builder.CreateSIToFP(v, dst)
                                           : builder.CreateUIToFP(v, dst);
        return dstSigned ? builder.CreateFPToSI(v, dst)   // fp -> int
                         : builder.CreateFPToUI(v, dst);
    }

    // ---- Vector<T,N> (mirror of the host expression codegen) ------------

    // `new/stack Vec2(f0, f1, ...)` for a @ValueType constructible in this body
    // -> an SSA aggregate built by an insertvalue chain; nullptr when the name is
    // not a known value type. Arguments map positionally to declared fields.
    llvm::Value* lowerNewValueType(const std::shared_ptr<NewExpression>& ne) {
        auto cit = valueTypeCtors.find(ne->getTypeName());
        if (cit == valueTypeCtors.end()) return nullptr;
        DeviceStructInfo si = deviceStructInfo(cit->second, ctx);
        if (!si.type) return nullptr;
        auto ccr = std::dynamic_pointer_cast<ClassCreatorRest>(
            ne->getCreatorRest());
        if (!ccr)
            unsupported("@ValueType '" + ne->getTypeName() +
                        "' construction needs a (a, b, ...) argument list");
        const auto& params = ccr->getParameters();
        unsigned nfields = si.type->getNumElements();
        if (params.size() != nfields)
            unsupported("@ValueType '" + ne->getTypeName() + "' needs " +
                        std::to_string(nfields) + " constructor arguments (got " +
                        std::to_string(params.size()) + ")");
        llvm::Value* agg = llvm::UndefValue::get(si.type);
        for (unsigned i = 0; i < nfields; ++i) {
            llvm::Value* fv = coerceTo(lowerExpr(params[i].expression),
                                       si.type->getElementType(i));
            agg = builder.CreateInsertValue(agg, fv, {i});
        }
        return agg;
    }

    // `new Matrix<T,R,C>(e00, e01, ...)` -> SSA `<R*C x T>` row-major (B1).
    // Returns nullptr when the `new` isn't a Matrix so the caller falls through
    // to Vector. R*C scalar arguments fill the matrix row by row.
    llvm::Value* lowerNewMatrix(const std::shared_ptr<NewExpression>& ne) {
        const auto& targs = ne->getTypeArguments();
        if (ne->getTypeName() != "Matrix" || targs.size() != 3) return nullptr;
        llvm::Type* elemTy = deviceScalarType(targs[0], ctx);
        auto cR = std::dynamic_pointer_cast<CajetaConstantType>(targs[1]);
        auto cC = std::dynamic_pointer_cast<CajetaConstantType>(targs[2]);
        if (!elemTy || !cR || !cC)
            unsupported("invalid Matrix<T,R,C> type arguments");
        unsigned rows = (unsigned) cR->getValue();
        unsigned cols = (unsigned) cC->getValue();
        auto ccr = std::dynamic_pointer_cast<ClassCreatorRest>(
            ne->getCreatorRest());
        if (!ccr) unsupported("Matrix construction requires an argument list");
        const auto& params = ccr->getParameters();
        if (params.size() != rows * cols)
            unsupported("Matrix<...," + std::to_string(rows) + "," +
                        std::to_string(cols) + "> needs " +
                        std::to_string(rows * cols) + " arguments (got " +
                        std::to_string(params.size()) + ")");
        std::vector<llvm::Value*> elems;
        elems.reserve(rows * cols);
        for (auto& p : params)
            elems.push_back(vecops::coerceScalar(
                builder, lowerExpr(p.expression), elemTy));
        return matops::buildMatrix(builder, elemTy, rows, cols, elems);
    }

    // Built-in Quaternion<T> construction -> `<4 x T>` (w, x, y, z).
    llvm::Value* lowerNewQuaternion(const std::shared_ptr<NewExpression>& ne) {
        const auto& targs = ne->getTypeArguments();
        if (ne->getTypeName() != "Quaternion" || targs.size() != 1) return nullptr;
        llvm::Type* elemTy = deviceScalarType(targs[0], ctx);
        if (!elemTy) unsupported("invalid Quaternion<T> element type");
        auto ccr = std::dynamic_pointer_cast<ClassCreatorRest>(
            ne->getCreatorRest());
        if (!ccr || ccr->getParameters().size() != 4)
            unsupported("Quaternion<T> needs 4 arguments (w, x, y, z)");
        std::vector<llvm::Value*> elems;
        elems.reserve(4);
        for (auto& p : ccr->getParameters())
            elems.push_back(vecops::coerceScalar(
                builder, lowerExpr(p.expression), elemTy));
        return vecops::buildVector(builder, elemTy, 4, elems);
    }

    // Read m[r][c] on a matrix local: load the slot and extractelement at flat
    // lane r*C+c; nullptr when `ai` is not that nested shape. Must be tried
    // before vectorIndexRead - m[r] is a row, not a flat lane.
    llvm::Value* matrixIndexRead(const std::shared_ptr<ArrayIndexExpression>& ai) {
        auto inner = std::dynamic_pointer_cast<ArrayIndexExpression>(
            exprChild(ai, 0));
        if (!inner) return nullptr;
        auto baseId = std::dynamic_pointer_cast<IdentifierExpression>(
            exprChild(inner, 0));
        if (!baseId) return nullptr;
        auto sh = matrixShapes.find(baseId->getTextValue());
        if (sh == matrixShapes.end()) return nullptr;
        unsigned cols = sh->second.second;
        llvm::Type* slotTy = slotTypes[baseId->getTextValue()];
        llvm::Value* m = builder.CreateLoad(
            slotTy, values[baseId->getTextValue()], baseId->getTextValue());
        llvm::Value* r = toI32(lowerExpr(exprChild(inner, 1)));
        llvm::Value* c = toI32(lowerExpr(exprChild(ai, 1)));
        return matops::getElement(builder, m, sh->second.first, cols, r, c);
    }

    // m[r][c] = v on a matrix local: load slot, insertelement at flat lane
    // r*C+c, store back. Returns false when `lhs` isn't a nested matrix index.
    bool tryMatrixElementAssign(const std::shared_ptr<BinaryOpExpression>& bin,
                                const ExpressionPtr& lhs,
                                const ExpressionPtr& rhs) {
        auto outer = std::dynamic_pointer_cast<ArrayIndexExpression>(lhs);
        if (!outer) return false;
        auto inner = std::dynamic_pointer_cast<ArrayIndexExpression>(
            exprChild(outer, 0));
        if (!inner) return false;
        auto baseId = std::dynamic_pointer_cast<IdentifierExpression>(
            exprChild(inner, 0));
        if (!baseId) return false;
        auto sh = matrixShapes.find(baseId->getTextValue());
        if (sh == matrixShapes.end()) return false;
        if (bin->getBinaryOp() != BINARY_OP_ASSIGN)
            unsupported("compound assignment to a matrix element");
        unsigned cols = sh->second.second;
        const std::string& nm = baseId->getTextValue();
        llvm::Type* slotTy = slotTypes[nm];
        auto* vecTy = llvm::cast<llvm::FixedVectorType>(slotTy);
        llvm::Value* slot = values[nm];
        llvm::Value* cur = builder.CreateLoad(slotTy, slot, nm);
        llvm::Value* r = toI32(lowerExpr(exprChild(inner, 1)));
        llvm::Value* c = toI32(lowerExpr(exprChild(outer, 1)));
        llvm::Value* rv = coerceTo(lowerExpr(rhs), vecTy->getElementType());
        builder.CreateStore(
            matops::setElement(builder, cur, sh->second.first, cols, r, c, rv),
            slot);
        return true;
    }

    // Widen/narrow an integer index to i32 for matrix lane arithmetic.
    llvm::Value* toI32(llvm::Value* v) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        if (v->getType() == i32) return v;
        return builder.CreateIntCast(v, i32, /*isSigned=*/false, "mat.idx");
    }

    // `new Vector<T,N>(a, b, ...)` -> SSA `<N x T>`. Rejects any other `new`.
    llvm::Value* lowerNewVector(const std::shared_ptr<NewExpression>& ne) {
        const auto& targs = ne->getTypeArguments();
        if (ne->getTypeName() != "Vector" || targs.size() != 2) {
            unsupported("`new` in a kernel body (only Vector<T,N> construction "
                        "is supported)");
        }
        llvm::Type* elemTy = deviceScalarType(targs[0], ctx);
        auto cN = std::dynamic_pointer_cast<CajetaConstantType>(targs[1]);
        if (!elemTy || !cN) unsupported("invalid Vector<T,N> type arguments");
        unsigned lanes = (unsigned) cN->getValue();
        auto ccr = std::dynamic_pointer_cast<ClassCreatorRest>(
            ne->getCreatorRest());
        if (!ccr) {
            unsupported("Vector construction requires a (a, b, ...) argument "
                        "list");
        }
        const auto& params = ccr->getParameters();
        if (params.size() != lanes) {
            unsupported("Vector<...," + std::to_string(lanes) + "> needs " +
                        std::to_string(lanes) + " arguments (got " +
                        std::to_string(params.size()) + ")");
        }
        std::vector<llvm::Value*> elems;
        elems.reserve(lanes);
        for (auto& p : params) {
            elems.push_back(vecops::coerceScalar(
                builder, lowerExpr(p.expression), elemTy));
        }
        return vecops::buildVector(builder, elemTy, lanes, elems);
    }

    // Method names lowerVectorMethod handles; used to decide whether a nameless
    // (chained) receiver is worth materializing into a slot.
    static bool isVectorMethodName(const std::string& n) {
        return n == "dot" || n == "dotAccum" || n == "length"
            || n == "normalize"
            || n == "widenLo" || n == "widenHi" || n == "narrow"
            || n == "toF32" || n == "toI32" || n == "toF16" || n == "toBF16"
            || n == "toF64" || n == "toI8"
            || n == "asUnsigned" || n == "asSigned"
            || n == "asWords" || n == "asBytes" || n == "dotSum"
            || n == "lut4" || n == "bitcastF16" || n == "bitcastI16"
            || n == "min" || n == "max" || n == "clamp" || n == "lerp"
            || n == "cross" || n == "distance" || n == "reflect" || n == "refract";
    }
    unsigned syntheticRecvSeq = 0;

    // The `<N x T>` slot type of a vector local `nm`, or nullptr if it is none.
    llvm::FixedVectorType* vectorSlotType(const std::string& nm) {
        auto it = slotTypes.find(nm);
        if (it == slotTypes.end() || !it->second->isVectorTy()) return nullptr;
        return llvm::cast<llvm::FixedVectorType>(it->second);
    }

    // `v.x` / `v.r` -> extractelement, or nullptr when `dot`'s base isn't a
    // vector local. Throws on a component letter beyond the lane count.
    llvm::Value* vectorComponentRead(const std::shared_ptr<DotExpression>& dot) {
        if (dot->getChildren().empty()) return nullptr;
        auto baseId = std::dynamic_pointer_cast<IdentifierExpression>(
            std::dynamic_pointer_cast<Expression>(dot->getChildren()[0]));
        if (!baseId) return nullptr;
        llvm::FixedVectorType* vt = vectorSlotType(baseId->getTextValue());
        if (!vt) return nullptr;
        int lane = vecops::laneForComponentName(dot->getIdentifier());
        llvm::Value* vec = builder.CreateLoad(
            vt, values[baseId->getTextValue()], baseId->getTextValue());
        if (lane >= 0) {
            if ((unsigned) lane >= vt->getNumElements())
                unsupported("vector component '." + dot->getIdentifier() +
                            "' is out of range");
            return vecops::extractLane(builder, vec, (unsigned) lane);
        }
        auto lanes = vecops::swizzleLanes(dot->getIdentifier());
        if (lanes.empty())
            unsupported("vector component/swizzle '." + dot->getIdentifier() +
                        "' is not valid");
        for (int l : lanes)
            if ((unsigned) l >= vt->getNumElements())
                unsupported("swizzle '." + dot->getIdentifier() +
                            "' references a lane out of range");
        return vecops::swizzle(builder, vec, lanes);
    }

    // `v[i]` -> extractelement, or nullptr when the base isn't a vector local.
    llvm::Value* vectorIndexRead(const std::shared_ptr<ArrayIndexExpression>& ai) {
        auto baseId = std::dynamic_pointer_cast<IdentifierExpression>(
            exprChild(ai, 0));
        if (!baseId) return nullptr;
        llvm::FixedVectorType* vt = vectorSlotType(baseId->getTextValue());
        if (!vt) return nullptr;
        llvm::Value* vec = builder.CreateLoad(
            vt, values[baseId->getTextValue()], baseId->getTextValue());
        llvm::Value* idx = lowerExpr(exprChild(ai, 1));
        if (llvm::Value* w = narrowLaneWordExtract(vec, idx)) return w;
        return target.extractLaneDynamic(builder, mod, vec, idx);
    }

    // Read a runtime lane of a byte or half-word vector as a word extract plus a
    // shift: a divergent-index extractelement on `<16 x i8>` legalizes to a
    // fifteen-deep select chain on amdgpu. A constant lane is left alone.
    llvm::Value* narrowLaneWordExtract(llvm::Value* vec, llvm::Value* idx) {
        if (byteWordFormOff()) return nullptr;
        if (llvm::isa<llvm::Constant>(idx)) return nullptr;
        auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(vec->getType());
        if (!vt) return nullptr;
        llvm::Type* et = vt->getElementType();
        unsigned bits = et->isIntegerTy() ? et->getIntegerBitWidth() : 0;
        if (bits != 8 && bits != 16) return nullptr;
        unsigned per = 32 / bits;                 // lanes per word
        unsigned n = vt->getNumElements();
        if (n % per != 0) return nullptr;
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        auto* wt = llvm::FixedVectorType::get(i32, n / per);
        llvm::Value* words = builder.CreateBitCast(vec, wt, "bv.words");
        llvm::Value* i = coerceTo(idx, i32, /*isSigned=*/false);
        unsigned laneShift = per == 4 ? 2 : 1;
        llvm::Value* wi = builder.CreateLShr(i, llvm::ConstantInt::get(i32, laneShift),
                                             "bv.word.idx");
        llvm::Value* word = builder.CreateExtractElement(words, wi, "bv.word");
        llvm::Value* sub = builder.CreateAnd(i, llvm::ConstantInt::get(i32, per - 1));
        llvm::Value* sh = builder.CreateShl(sub, llvm::ConstantInt::get(i32, bits == 8 ? 3 : 4),
                                            "bv.bit.shift");
        llvm::Value* picked = builder.CreateLShr(word, sh);
        return builder.CreateTrunc(picked, et, "vec.elt");
    }

    // `v.x = e` / `v[i] = e` and the compound forms: load the slot,
    // insertelement the lane, store back. Returns false when `lhs` is not a
    // vector-local component/index, so the caller takes the normal path.
    bool tryVectorElementAssign(const std::shared_ptr<BinaryOpExpression>& bin,
                                const ExpressionPtr& lhs,
                                const ExpressionPtr& rhs) {
        std::string baseName;
        llvm::Value* laneIdx = nullptr;
        if (auto dot = std::dynamic_pointer_cast<DotExpression>(lhs)) {
            if (dot->getChildren().empty()) return false;
            auto baseId = std::dynamic_pointer_cast<IdentifierExpression>(
                std::dynamic_pointer_cast<Expression>(dot->getChildren()[0]));
            if (!baseId) return false;
            llvm::FixedVectorType* vt = vectorSlotType(baseId->getTextValue());
            if (!vt) return false;
            int lane = vecops::laneForComponentName(dot->getIdentifier());
            if (lane < 0 || (unsigned) lane >= vt->getNumElements()) {
                unsupported("vector component '." + dot->getIdentifier() +
                            "' is out of range");
            }
            baseName = baseId->getTextValue();
            laneIdx = builder.getInt32((unsigned) lane);
        } else if (auto ai = std::dynamic_pointer_cast<ArrayIndexExpression>(lhs)) {
            auto baseId = std::dynamic_pointer_cast<IdentifierExpression>(
                exprChild(ai, 0));
            if (!baseId || !vectorSlotType(baseId->getTextValue())) return false;
            baseName = baseId->getTextValue();
            laneIdx = lowerExpr(exprChild(ai, 1));
        } else {
            return false;
        }
        llvm::FixedVectorType* vt = vectorSlotType(baseName);
        llvm::Type* elemTy = vt->getElementType();
        llvm::Value* slot = values[baseName];
        llvm::Value* loaded = builder.CreateLoad(vt, slot, baseName);
        llvm::Value* rv = lowerExpr(rhs);
        BinaryOp op = bin->getBinaryOp();
        if (op != BINARY_OP_ASSIGN) {
            llvm::Value* cur = vecops::extractLane(builder, loaded, laneIdx);
            auto sit = signedness.find(baseName);
            rv = applyBinOp(compoundBase(op), cur, rv,
                            sit != signedness.end() ? sit->second : true,
                            elemTy->isFloatingPointTy());
        }
        rv = coerceTo(rv, elemTy);
        builder.CreateStore(vecops::insertLane(builder, loaded, rv, laneIdx),
                            slot);
        return true;
    }

    // Shared int8 dp4a dot-sum core: returns acc + sum_k self[k]*other[k] as
    // int32 over 4-byte chunks via integerDot4x8. `self`/`other` are <N x i8>
    // with N % 4 == 0. Used by both Vector.dotSum and Group.mac.
    llvm::Value* lowerInt8DotSumChunks(llvm::Value* self, llvm::Value* other,
                                       llvm::Value* acc, bool sgn) {
        auto* wvt = llvm::cast<llvm::FixedVectorType>(self->getType());
        unsigned n = wvt->getNumElements() / 4;
        auto* v4i8 = llvm::FixedVectorType::get(
            llvm::Type::getInt8Ty(builder.getContext()), 4);
        auto packedWordsN = [&](llvm::Value* v) -> llvm::Value* {
            for (int hop = 0; hop < 6; ++hop) {
                auto* ld = llvm::dyn_cast<llvm::LoadInst>(v);
                if (!ld) break;
                auto* al = llvm::dyn_cast<llvm::AllocaInst>(
                    ld->getPointerOperand());
                if (!al) break;
                llvm::StoreInst* only = nullptr;
                bool multi = false;
                for (llvm::User* u : al->users()) {
                    if (auto* st = llvm::dyn_cast<llvm::StoreInst>(u)) {
                        if (only) multi = true;
                        only = st;
                    }
                }
                if (!only || multi || only->getParent() != ld->getParent()
                        || !only->comesBefore(ld))
                    break;
                v = only->getValueOperand();
            }
            auto* bc = llvm::dyn_cast<llvm::BitCastInst>(v);
            if (!bc) return nullptr;
            auto* svt = llvm::dyn_cast<llvm::FixedVectorType>(bc->getSrcTy());
            if (svt && svt->getElementType()->isIntegerTy(32)
                    && svt->getNumElements() == n)
                return bc->getOperand(0);
            return nullptr;
        };
        llvm::Value* selfW = packedWordsN(self);
        llvm::Value* otherW = packedWordsN(other);
        llvm::Value* run = acc;
        for (unsigned lane = 0; lane < n; ++lane) {
            llvm::SmallVector<int, 4> m4 = {(int) (lane * 4),
                (int) (lane * 4 + 1), (int) (lane * 4 + 2),
                (int) (lane * 4 + 3)};
            llvm::Value* ws = selfW
                ? builder.CreateBitCast(
                      builder.CreateExtractElement(selfW, lane), v4i8,
                      "dotsum.w4")
                : builder.CreateShuffleVector(self, self, m4, "dotsum.w4");
            llvm::Value* as = otherW
                ? builder.CreateBitCast(
                      builder.CreateExtractElement(otherW, lane), v4i8,
                      "dotsum.a4")
                : builder.CreateShuffleVector(other, other, m4, "dotsum.a4");
            run = target.integerDot4x8(builder, mod, ws, as, run, sgn,
                                       /*cSigned=*/true);
        }
        return run;
    }

    llvm::Value* lowerVectorMethod(
            const std::string& recv, const std::string& name,
            const std::shared_ptr<MethodCallExpression>& mc) {
        llvm::FixedVectorType* vt = vectorSlotType(recv);
        bool isFloat = vt->getElementType()->isFloatingPointTy();
        llvm::Value* self = builder.CreateLoad(vt, values[recv], recv);
        const auto& args = mc->getParameters();
        if (name == "dot") {
            if (isFloat) {
                if (args.size() != 1)
                    unsupported("Vector.dot expects one argument");
                return vecops::dot(builder, self,
                                   lowerExpr(args[0].expression), true);
            }
            unsigned lanes = vt->getNumElements();
            unsigned bits = vt->getElementType()->getIntegerBitWidth();
            if (lanes != 4 || bits != 8)
                unsupported("integer Vector.dot currently supports 4-lane "
                            "8-bit vectors (DP4a): Vector<int8,4> / "
                            "Vector<uint8,4>");
            if (args.size() != 1 && args.size() != 2)
                unsupported("Vector.dot expects (other) or (other, acc)");
            llvm::Value* other = lowerExpr(args[0].expression);
            llvm::Type* i32 = llvm::Type::getInt32Ty(builder.getContext());
            llvm::Value* acc = args.size() == 2
                ? coerceTo(lowerExpr(args[1].expression), i32)
                : llvm::ConstantInt::get(i32, 0);
            // `dot` is SYMMETRIC: both operands take the receiver's signedness.
            // That is what makes it differ from dotAccum, deliberately.
            bool sgn = signedness.count(recv) ? signedness[recv] : true;
            return target.integerDot4x8(builder, mod, self, other, acc, sgn,
                                        sgn);
        }
        if (name == "asUnsigned" || name == "asSigned") {
            if (isFloat)
                unsupported("Vector.asUnsigned/asSigned require an integer "
                            "element type");
            if (!args.empty())
                unsupported("Vector.asUnsigned/asSigned take no arguments");
            return self;
        }
        if (name == "asWords" || name == "asBytes") {
            if (isFloat)
                unsupported("Vector.asWords/asBytes require an integer "
                            "element type");
            if (!args.empty())
                unsupported("Vector.asWords/asBytes take no arguments");
            unsigned lanes = vt->getNumElements();
            unsigned width = vt->getElementType()->getIntegerBitWidth();
            llvm::LLVMContext& c = builder.getContext();
            if (name == "asWords") {
                if (width != 8 || (lanes % 4) != 0)
                    unsupported("Vector.asWords needs an 8-bit vector whose "
                                "lane count is a multiple of 4");
                return builder.CreateBitCast(self,
                    llvm::FixedVectorType::get(llvm::Type::getInt32Ty(c),
                                               lanes / 4), "as.words");
            }
            if (width != 32)
                unsupported("Vector.asBytes needs a 32-bit vector");
            return builder.CreateBitCast(self,
                llvm::FixedVectorType::get(llvm::Type::getInt8Ty(c),
                                           lanes * 4), "as.bytes");
        }
        if (name == "dotSum" && isFloat) {
            auto* hvt = llvm::cast<llvm::FixedVectorType>(self->getType());
            if (!hvt->getElementType()->isHalfTy() || (hvt->getNumElements() % 2) != 0)
                unsupported("Vector.dotSum on floats needs a float16 vector with an even "
                            "lane count");
            if (args.size() != 2)
                unsupported("Vector.dotSum expects (other, acc)");
            llvm::Value* other = lowerExpr(args[0].expression);
            llvm::Value* acc = lowerExpr(args[1].expression);
            auto* ovt = llvm::dyn_cast<llvm::FixedVectorType>(other->getType());
            if (ovt == nullptr || !ovt->getElementType()->isHalfTy()
                    || ovt->getNumElements() != hvt->getNumElements())
                unsupported("Vector.dotSum's operands must have the same float16 lane count");
            if (!acc->getType()->isFloatTy())
                unsupported("Vector.dotSum on float16 needs a float32 accumulator");
            llvm::Value* run = acc;
            for (unsigned p = 0; p < hvt->getNumElements(); p += 2) {
                llvm::SmallVector<int, 2> m2 = {(int) p, (int) p + 1};
                llvm::Value* a2 = builder.CreateShuffleVector(self, self, m2, "fdot2.a2");
                llvm::Value* c2 = builder.CreateShuffleVector(other, other, m2, "fdot2.c2");
                run = target.floatDot2x16(builder, mod, a2, c2, run);
            }
            return run;
        }
        if (name == "dotSum") {
            if (args.size() != 2)
                unsupported("Vector.dotSum expects (other, acc)");
            auto* wvt = llvm::dyn_cast<llvm::FixedVectorType>(self->getType());
            if (wvt == nullptr
                    || wvt->getElementType()->getIntegerBitWidth() != 8
                    || (wvt->getNumElements() % 4) != 0)
                unsupported("Vector.dotSum needs an 8-bit vector whose lane "
                            "count is a multiple of 4");
            llvm::Value* other = lowerExpr(args[0].expression);
            llvm::Value* acc = lowerExpr(args[1].expression);
            auto* ovt = llvm::dyn_cast<llvm::FixedVectorType>(
                other->getType());
            if (ovt == nullptr
                    || ovt->getElementType()->getIntegerBitWidth() != 8
                    || ovt->getNumElements() != wvt->getNumElements())
                unsupported("Vector.dotSum's operands must have the same "
                            "8-bit lane count");
            if (!acc->getType()->isIntegerTy(32))
                unsupported("Vector.dotSum's accumulator must be int32");
            bool sgn = signedness.count(recv) ? signedness[recv] : true;
            return lowerInt8DotSumChunks(self, other, acc, sgn);
        }
        if (name == "lut4") {
            if (isFloat)
                unsupported("Vector.lut4 is integer-only");
            if (args.size() != 1)
                unsupported("Vector.lut4 expects (table)");
            auto* ivt = llvm::dyn_cast<llvm::FixedVectorType>(self->getType());
            if (ivt == nullptr
                    || ivt->getElementType()->getIntegerBitWidth() != 8)
                unsupported("Vector.lut4 needs an 8-bit index vector");
            llvm::Value* table = lowerExpr(args[0].expression);
            auto* tvt = llvm::dyn_cast<llvm::FixedVectorType>(table->getType());
            if (tvt == nullptr || !tvt->getElementType()->isIntegerTy(8)
                    || tvt->getNumElements() != 16)
                unsupported("Vector.lut4's table must be a 16-lane 8-bit "
                            "vector");
            return target.byteLut16(builder, mod, self, table);
        }
        if (name == "dotAccum") {
            if (isFloat)
                unsupported("Vector.dotAccum is integer-only");
            if (args.size() != 2)
                unsupported("Vector.dotAccum expects (other, acc)");
            auto* wvt = llvm::dyn_cast<llvm::FixedVectorType>(self->getType());
            if (wvt == nullptr
                    || wvt->getElementType()->getIntegerBitWidth() != 8
                    || (wvt->getNumElements() % 4) != 0)
                unsupported("Vector.dotAccum needs an 8-bit vector whose lane "
                            "count is a multiple of 4");
            llvm::Value* other = lowerExpr(args[0].expression);
            llvm::Value* accv = lowerExpr(args[1].expression);
            auto* avt = llvm::dyn_cast<llvm::FixedVectorType>(accv->getType());
            auto* ovt = llvm::dyn_cast<llvm::FixedVectorType>(
                other->getType());
            if (ovt == nullptr
                    || ovt->getElementType()->getIntegerBitWidth() != 8
                    || ovt->getNumElements() != wvt->getNumElements())
                unsupported("Vector.dotAccum's operands must have the same "
                            "8-bit lane count");
            if (avt == nullptr
                    || !avt->getElementType()->isIntegerTy(32)
                    || avt->getNumElements() * 4 != wvt->getNumElements())
                unsupported("Vector.dotAccum's accumulator must be "
                            "Vector<int32,N> for 4N lanes of int8");
            bool sgn = signedness.count(recv) ? signedness[recv] : true;
            // CAJETA_XPU_FAULT=dot-activation-sign puts back the single-flag
            // seam cajeta 3ba58bda fixed, for the reference interpreter's test
            // that a broken lowering is caught. Never set it otherwise.
            const char* fault = std::getenv("CAJETA_XPU_FAULT");
            const bool faultDotSign =
                fault && std::string(fault) == "dot-activation-sign";
            if (!faultDotSign)
                if (llvm::Value* wide = target.integerDotWide(
                        builder, mod, self, other, accv, /*wUnsigned=*/!sgn))
                    return wide;
            llvm::Type* i32d = llvm::Type::getInt32Ty(builder.getContext());
            unsigned n = avt->getNumElements();
            llvm::Value* out = accv;
            auto packedWords = [&](llvm::Value* v) -> llvm::Value* {
                // Strip load-of-single-store slots repeatedly to see through a
                // chained receiver; each hop needs store-dominates-load.
                for (int hop = 0; hop < 6; ++hop) {
                    auto* ld = llvm::dyn_cast<llvm::LoadInst>(v);
                    if (!ld) break;
                    auto* al = llvm::dyn_cast<llvm::AllocaInst>(
                        ld->getPointerOperand());
                    if (!al) break;
                    llvm::StoreInst* only = nullptr;
                    bool multi = false;
                    for (llvm::User* u : al->users()) {
                        if (auto* st = llvm::dyn_cast<llvm::StoreInst>(u)) {
                            if (only) multi = true;
                            only = st;
                        }
                    }
                    if (!only || multi || only->getParent() != ld->getParent()
                            || !only->comesBefore(ld))
                        break;
                    v = only->getValueOperand();
                }
                auto* bc = llvm::dyn_cast<llvm::BitCastInst>(v);
                if (!bc) return nullptr;
                auto* svt = llvm::dyn_cast<llvm::FixedVectorType>(
                    bc->getSrcTy());
                if (svt && svt->getElementType()->isIntegerTy(32)
                        && svt->getNumElements() == n)
                    return bc->getOperand(0);
                return nullptr;
            };
            llvm::Value* selfW = packedWords(self);
            llvm::Value* otherW = packedWords(other);
            auto* v4i8 = llvm::FixedVectorType::get(
                llvm::Type::getInt8Ty(builder.getContext()), 4);
            for (unsigned lane = 0; lane < n; ++lane) {
                llvm::SmallVector<int, 4> m4 = {(int) (lane * 4),
                    (int) (lane * 4 + 1), (int) (lane * 4 + 2),
                    (int) (lane * 4 + 3)};
                llvm::Value* ws = selfW
                    ? builder.CreateBitCast(
                          builder.CreateExtractElement(selfW, lane,
                                                       "dotacc.w32"),
                          v4i8, "dotacc.w4")
                    : builder.CreateShuffleVector(self, self, m4,
                                                  "dotacc.w4");
                llvm::Value* as = otherW
                    ? builder.CreateBitCast(
                          builder.CreateExtractElement(otherW, lane,
                                                       "dotacc.a32"),
                          v4i8, "dotacc.a4")
                    : builder.CreateShuffleVector(other, other, m4,
                                                  "dotacc.a4");
                llvm::Value* a0 = builder.CreateExtractElement(out, lane,
                                                               "dotacc.acc");
                // dotAccum is ASYMMETRIC: the host contract reads only the
                // receiver's signedness and always sign-extends the activations.
                llvm::Value* r = target.integerDot4x8(builder, mod, ws, as,
                    builder.CreateIntCast(a0, i32d, true), sgn,
                    /*cSigned=*/faultDotSign ? sgn : true);
                out = builder.CreateInsertElement(out, r, lane, "dotacc.ins");
            }
            return out;
        }
        if (name == "length") {
            if (!isFloat) unsupported("Vector.length requires a "
                                      "floating-point element type");
            return vecops::length(builder, self);
        }
        if (name == "normalize") {
            if (!isFloat) unsupported("Vector.normalize requires a "
                                      "floating-point element type");
            return vecops::normalize(builder, self);
        }
        llvm::Type* elemTy = vt->getElementType();
        if (name == "min" || name == "max") {
            if (!isFloat) unsupported("Vector." + name + " requires a "
                                      "floating-point element type");
            if (args.size() != 1) unsupported("Vector." + name + " expects one argument");
            llvm::Value* other = lowerExpr(args[0].expression);
            return name == "min"
                ? vecops::vmin(builder, self, other, isFloat, /*isSigned=*/true)
                : vecops::vmax(builder, self, other, isFloat, /*isSigned=*/true);
        }
        if (name == "clamp") {
            if (!isFloat) unsupported("Vector.clamp requires a "
                                      "floating-point element type");
            if (args.size() != 2) unsupported("Vector.clamp expects two arguments (lo, hi)");
            llvm::Value* lo = vecops::coerceScalar(builder, lowerExpr(args[0].expression), elemTy);
            llvm::Value* hi = vecops::coerceScalar(builder, lowerExpr(args[1].expression), elemTy);
            return vecops::clamp(builder, self, lo, hi, isFloat, /*isSigned=*/true);
        }
        if (name == "lerp") {
            if (!isFloat) unsupported("Vector.lerp requires a "
                                      "floating-point element type");
            if (args.size() != 2) unsupported("Vector.lerp expects two arguments (other, t)");
            llvm::Value* other = lowerExpr(args[0].expression);
            llvm::Value* t = vecops::coerceScalar(builder, lowerExpr(args[1].expression), elemTy);
            return vecops::lerp(builder, self, other, t);
        }
        if (name == "cross" || name == "reflect" || name == "refract"
                || name == "distance") {
            if (!isFloat) unsupported("Vector." + name + " requires a "
                                      "floating-point element type");
            if (name == "cross" && vt->getNumElements() != 3)
                unsupported("Vector.cross requires 3-component vectors");
            unsigned want = name == "refract" ? 2u : 1u;
            if (args.size() != want)
                unsupported("Vector." + name + " argument count");
            llvm::Value* other = lowerExpr(args[0].expression);
            if (name == "cross")    return vecops::cross(builder, self, other);
            if (name == "reflect")  return vecops::reflect(builder, self, other);
            if (name == "distance") return vecops::distance(builder, self, other);
            llvm::Value* eta = vecops::coerceScalar(builder, lowerExpr(args[1].expression), elemTy);
            return vecops::refract(builder, self, other, eta);
        }
            // Signedness comes from the RECEIVER's declared element type - sext
            // for a signed element, zext for an unsigned one.
        if (name == "widenLo" || name == "widenHi") {
            if (isFloat)
                unsupported("Vector.widenLo/widenHi require an integer "
                            "element type");
            if (!args.empty())
                unsupported("Vector.widenLo/widenHi take no arguments");
            unsigned w = elemTy->getIntegerBitWidth();
            unsigned n = vt->getNumElements();
            if (w >= 64 || n < 2)
                unsupported("Vector.widen*: element width must be < 64 and "
                            "lane count >= 2");
            bool sgn = signedness.count(recv) ? signedness[recv] : true;
            return vecops::widenHalf(builder, self, name == "widenLo", sgn);
        }
        if (name == "narrow") {
            if (isFloat)
                unsupported("Vector.narrow requires an integer element type");
            if (args.size() != 1)
                unsupported("Vector.narrow expects (other) Ã¢ÂÂ the high half's "
                            "source");
            if (elemTy->getIntegerBitWidth() <= 8)
                unsupported("Vector.narrow: element width must be > 8");
            llvm::Value* other = lowerExpr(args[0].expression);
            if (other->getType() != self->getType())
                unsupported("Vector.narrow: other must have the receiver's "
                            "Vector type");
            return vecops::narrowPair(builder, self, other);
        }
        if (name == "toF32") {
            if (!args.empty())
                unsupported("Vector.toF32 takes no arguments");
            if (isFloat) {
                if (elemTy->getPrimitiveSizeInBits() >= 32)
                    unsupported("Vector.toF32 needs an integer or "
                                "narrower-float element type "
                                "(float16 / bfloat16)");
                return vecops::convertFpLanes(builder, self,
                    llvm::Type::getFloatTy(builder.getContext()));
            }
            bool sgn = signedness.count(recv) ? signedness[recv] : true;
            return vecops::convertToF32(builder, self, sgn);
        }
        if (name == "toF16") {
            if (!isFloat || !args.empty())
                unsupported("Vector.toF16 takes no arguments and a "
                            "float-element receiver");
            return vecops::convertFpLanes(builder, self,
                llvm::Type::getHalfTy(builder.getContext()));
        }
        if (name == "toBF16") {
            if (!isFloat || !args.empty())
                unsupported("Vector.toBF16 takes no arguments and a "
                            "float-element receiver");
            return vecops::convertFpLanes(builder, self,
                llvm::Type::getBFloatTy(builder.getContext()));
        }
        if (name == "bitcastF16" || name == "bitcastI16") {
            bool toF = name == "bitcastF16";
            llvm::Type* et = vt->getElementType();
            bool ok = toF ? (!isFloat && et->getIntegerBitWidth() == 16) : et->isHalfTy();
            if (!ok || !args.empty())
                unsupported(toF ? "Vector.bitcastF16 takes no arguments and a "
                                  "16-bit-integer-element receiver"
                                : "Vector.bitcastI16 takes no arguments and a "
                                  "float16-element receiver");
            return vecops::bitcastLanes(builder, self, toF
                ? llvm::Type::getHalfTy(builder.getContext())
                : llvm::Type::getInt16Ty(builder.getContext()));
        }
        if (name == "toI32") {
            if (!isFloat || !args.empty())
                unsupported("Vector.toI32 takes no arguments and a "
                            "float-element receiver");
            return vecops::convertToI32(builder, self);
        }
        if (name == "toF64") {
            if (!isFloat || !args.empty())
                unsupported("Vector.toF64 takes no arguments and a "
                            "float-element receiver");
            return vecops::convertFpLanes(builder, self,
                llvm::Type::getDoubleTy(builder.getContext()));
        }
        if (name == "toI8") {
            // The packed narrow: each integer lane truncated to its low byte.
            if (isFloat || !args.empty() || elemTy->getIntegerBitWidth() <= 8)
                unsupported("Vector.toI8 takes no arguments and an integer "
                            "receiver wider than 8 bits");
            auto* vt = llvm::cast<llvm::FixedVectorType>(self->getType());
            return builder.CreateTrunc(self,
                llvm::FixedVectorType::get(llvm::Type::getInt8Ty(builder.getContext()),
                                           vt->getNumElements()), "v.toi8");
        }
        unsupported("unknown Vector method '" + name + "'");
    }

    // `m.transpose()/identity()/row(r)/col(c)/hadamard(b)` on a matrix local,
    // producing the flat `<R*C x T>` / `<C x T>` / `<R x T>` value. Must be
    // dispatched before lowerVectorMethod: a matrix slot is a vector type too.
    llvm::Value* lowerMatrixMethod(
            const std::string& recv, const std::string& name,
            const std::shared_ptr<MethodCallExpression>& mc) {
        auto sh = matrixShapes.find(recv);
        unsigned R = sh->second.first, C = sh->second.second;
        llvm::FixedVectorType* mt = vectorSlotType(recv);
        llvm::Type* elemTy = mt->getElementType();
        bool isFloat = elemTy->isFloatingPointTy();
        llvm::Value* self = builder.CreateLoad(mt, values[recv], recv);
        const auto& args = mc->getParameters();
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        if (name == "transpose") {
            if (!args.empty())
                unsupported("Matrix.transpose takes no arguments");
            return matops::transpose(builder, self, R, C);
        }
        if (name == "identity") {
            if (!args.empty())
                unsupported("Matrix.identity takes no arguments");
            if (R != C)
                unsupported("Matrix.identity requires a square matrix");
            return matops::identity(builder, elemTy, R);
        }
        if (name == "row" || name == "col") {
            if (args.size() != 1)
                unsupported("Matrix." + name + " expects one argument");
            llvm::Value* idx = coerceTo(lowerExpr(args[0].expression), i32);
            return name == "row" ? matops::row(builder, self, R, C, idx)
                                 : matops::col(builder, self, R, C, idx);
        }
        if (name == "hadamard") {
            if (args.size() != 1)
                unsupported("Matrix.hadamard expects one argument");
            llvm::Value* other = lowerExpr(args[0].expression);
            return matops::hadamard(builder, self, other, isFloat);
        }
        if (name == "determinant" || name == "inverse") {
            if (R != C || R < 2 || R > 4)
                unsupported("Matrix." + name + " requires a square 2x2/3x3/4x4 matrix");
            if (!isFloat)
                unsupported("Matrix." + name + " requires a floating-point element type");
            if (!args.empty())
                unsupported("Matrix." + name + " takes no arguments");
            return name == "determinant" ? matops::determinant(builder, self, R)
                                         : matops::inverse(builder, self, R);
        }
        unsupported("unknown Matrix method '" + name + "'");
    }

    // Quaternion methods on a quaternion local `recv`: normalize/conjugate/
    // length/dot/nlerp. (slerp is a device-transcendental follow-on.)
    llvm::Value* lowerQuaternionMethod(
            const std::string& recv, const std::string& name,
            const std::shared_ptr<MethodCallExpression>& mc) {
        llvm::FixedVectorType* vt = vectorSlotType(recv);
        llvm::Value* self = builder.CreateLoad(vt, values[recv], recv);
        const auto& args = mc->getParameters();
        if (name == "normalize") return vecops::normalize(builder, self);
        if (name == "conjugate") return quatops::conjugate(builder, self);
        if (name == "length")    return vecops::length(builder, self);
        if (name == "dot") {
            if (args.size() != 1) unsupported("Quaternion.dot expects one argument");
            return vecops::dot(builder, self, lowerExpr(args[0].expression),
                               /*isFloat=*/true);
        }
        if (name == "nlerp") {
            if (args.size() != 2)
                unsupported("Quaternion.nlerp expects two arguments (other, t)");
            llvm::Value* other = lowerExpr(args[0].expression);
            llvm::Value* t = vecops::coerceScalar(
                builder, lowerExpr(args[1].expression), vt->getElementType());
            return quatops::nlerp(builder, self, other, t);
        }
        if (name == "slerp") {
            if (args.size() != 2)
                unsupported("Quaternion.slerp expects two arguments (other, t)");
            llvm::Value* other = lowerExpr(args[0].expression);
            llvm::Value* t = vecops::coerceScalar(
                builder, lowerExpr(args[1].expression), vt->getElementType());
            quatops::TrigEmitter trig =
                [&](const std::string& nm,
                    llvm::ArrayRef<llvm::Value*> as) -> llvm::Value* {
                    return target.transcendental(builder, mod, nm, as);
                };
            return quatops::slerp(builder, self, other, t, trig);
        }
        unsupported("unknown Quaternion method '" + name + "'");
    }

    // Decode `name.field` on a POD-struct kernel param to its field record, or
    // nullptr if `e` isn't that shape (a non-dot, a dot on a non-struct, or an
    // unknown field Ã¢ÂÂ the last surfaces as `unsupported` only at access time).
    const DeviceStructInfo::Field* structFieldOf(const ExpressionPtr& e) {
        auto dot = std::dynamic_pointer_cast<DotExpression>(e);
        if (!dot || dot->getChildren().empty()) return nullptr;
        std::string base = structBaseName(std::dynamic_pointer_cast<Expression>(dot->getChildren()[0]));
        if (base.empty()) return nullptr;
        auto sit = structFields.find(base);
        if (sit == structFields.end()) return nullptr;
        auto fit = sit->second.fields.find(dot->getIdentifier());
        if (fit == sit->second.fields.end()) return nullptr;
        return &fit->second;
    }

    // The struct a field access starts from: a parameter's or local's name, or "this"; "" otherwise.
    static std::string structBaseName(const ExpressionPtr& base) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(base)) return id->getTextValue();
        if (base && base->kind() == ExprKind::This) return "this";
        return "";
    }

    // `p.inner` (or `this.inner`, or deeper) where each step is a piece: names the held piece by its
    // dotted path and binds its value here; "" when `e` is not that.
    std::string heldPieceName(const ExpressionPtr& e) {
        auto dot = std::dynamic_pointer_cast<DotExpression>(e);
        if (!dot || dot->getChildren().empty()) return "";
        auto baseExpr = std::dynamic_pointer_cast<Expression>(dot->getChildren()[0]);
        std::string base = structBaseName(baseExpr);
        if (base.empty() || !pieceParams.count(base)) base = heldPieceName(baseExpr);
        auto owner = pieceParams.find(base);
        if (base.empty() || owner == pieceParams.end() || !owner->second) return "";
        auto& props = owner->second->getProperties();
        auto pit = props.find(dot->getIdentifier());
        if (pit == props.end() || !pit->second) return "";
        CajetaTypePtr heldType = pit->second->getType();
        auto held = std::dynamic_pointer_cast<CajetaClass>(heldType);
        if (!held || !(isFieldlessClassType(heldType) || isHeldPodPieceType(heldType))) return "";
        std::string name = base + "." + dot->getIdentifier();
        pieceParams[name] = held;
        DeviceStructInfo si = deviceStructInfo(heldType, ctx);
        if (si.type) {
            auto vit = structValues.find(base);
            auto sit = structFields.find(base);
            if (vit == structValues.end() || sit == structFields.end()) return "";
            auto fit = sit->second.fields.find(dot->getIdentifier());
            if (fit == sit->second.fields.end() || fit->second.span == 0) return "";
            llvm::Value* agg = llvm::UndefValue::get(si.type);
            for (unsigned k = 0; k < fit->second.span; ++k)
                agg = builder.CreateInsertValue(
                    agg, builder.CreateExtractValue(vit->second, {fit->second.index + k}), {k});
            structValues[name] = agg;
            structFields[name] = std::move(si);
        }
        return name;
    }

    // A bare field name inside an instance `@Device` method: the field of `this`, or null.
    llvm::Value* ownField(const std::string& nm) {
        auto vit = structValues.find("this");
        auto sit = structFields.find("this");
        if (vit == structValues.end() || sit == structFields.end()) return nullptr;
        auto fit = sit->second.fields.find(nm);
        if (fit == sit->second.fields.end()) return nullptr;
        return builder.CreateExtractValue(vit->second, {fit->second.index}, "this." + nm);
    }

    // Read `name.field` on a POD-struct kernel param as an extractvalue from the
    // param's SSA aggregate - no pointer, so it is valid in logical addressing.
    // Returns nullptr when `e` is not a field access; throws on an unknown field.
    llvm::Value* structFieldRead(const ExpressionPtr& e) {
        auto dot = std::dynamic_pointer_cast<DotExpression>(e);
        if (!dot || dot->getChildren().empty()) return nullptr;
        auto baseExpr = std::dynamic_pointer_cast<Expression>(dot->getChildren()[0]);
        if (std::string base = structBaseName(baseExpr); !base.empty()) {
            auto vit = structValues.find(base);
            auto sit = structFields.find(base);
            if (vit == structValues.end() || sit == structFields.end())
                return nullptr;
            auto fit = sit->second.fields.find(dot->getIdentifier());
            if (fit == sit->second.fields.end())
                unsupported("unknown field '" + dot->getIdentifier() +
                            "' on struct param '" + base + "'");
            return builder.CreateExtractValue(
                vit->second, {fit->second.index},
                base + "." + dot->getIdentifier());
        }
        if (auto baseDot = std::dynamic_pointer_cast<DotExpression>(baseExpr)) {
            if (baseDot->getChildren().empty()) return nullptr;
            auto rootId = std::dynamic_pointer_cast<IdentifierExpression>(
                std::dynamic_pointer_cast<Expression>(baseDot->getChildren()[0]));
            if (!rootId) return nullptr;
            auto vit = structValues.find(rootId->getTextValue());
            auto sit = structFields.find(rootId->getTextValue());
            if (vit == structValues.end() || sit == structFields.end())
                return nullptr;
            auto vfit = sit->second.fields.find(baseDot->getIdentifier());
            if (vfit == sit->second.fields.end() || vfit->second.sub.empty())
                return nullptr;
            auto subit = vfit->second.sub.find(dot->getIdentifier());
            if (subit == vfit->second.sub.end())
                unsupported("unknown field '" + dot->getIdentifier() +
                            "' on value-type field '" + baseDot->getIdentifier() +
                            "' of struct param '" + rootId->getTextValue() + "'");
            if (vfit->second.span)
                return builder.CreateExtractValue(vit->second, {vfit->second.index + subit->second.index},
                                                  rootId->getTextValue() + "." + baseDot->getIdentifier() + "."
                                                      + dot->getIdentifier());
            return builder.CreateExtractValue(
                vit->second, {vfit->second.index, subit->second.index},
                rootId->getTextValue() + "." + baseDot->getIdentifier() +
                    "." + dot->getIdentifier());
        }
        return nullptr;
    }

    // Address (and element type) of an l-value. Buffer/array indexing and scalar
    // locals are supported as assignment targets; POD-struct fields are read-only.
    std::pair<llvm::Value*, llvm::Type*> lowerLValueAddr(const ExpressionPtr& e) {
        if (structFieldOf(e))
            unsupported("POD-struct kernel params are read-only "
                        "(no 'name.field = ...')");
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            const std::string& nm = id->getTextValue();
            auto it = values.find(nm);
            if (it == values.end())
                unsupported("assignment to unbound local '" + nm + "'");
            return {it->second, slotTypes[nm]};
        }
        auto ai = std::dynamic_pointer_cast<ArrayIndexExpression>(e);
        if (!ai) unsupported("l-value that isn't a buffer index or local");
        if (auto baseAi = std::dynamic_pointer_cast<ArrayIndexExpression>(
                exprChild(ai, 0))) {
            if (auto arrId = std::dynamic_pointer_cast<IdentifierExpression>(
                    exprChild(baseAi, 0))) {
                auto bab = bufferArrayBindings.find(arrId->getTextValue());
                if (bab != bufferArrayBindings.end()) {
                    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
                    llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
                    ExpressionPtr dIdxExpr = exprChild(baseAi, 1);
                    llvm::Value* dIdx = lowerExpr(dIdxExpr);
                    if (dIdx->getType() != i32)
                        dIdx = builder.CreateIntCast(dIdx, i32,
                                                     exprSigned(dIdxExpr));
                    llvm::Value* handle = target.bufferArrayElement(
                        builder, mod, fn, bab->second.binding,
                        bufferArrayBases[arrId->getTextValue()],
                        bab->second.elemTy, dIdx);
                    ExpressionPtr eIdxExpr = exprChild(ai, 1);
                    llvm::Value* eIdx = lowerExpr(eIdxExpr);
                    if (eIdx->getType() != i64)
                        eIdx = builder.CreateIntCast(eIdx, i64,
                                                     exprSigned(eIdxExpr));
                    llvm::Value* addr = target.bufferElementPtr(
                        builder, mod, handle, bab->second.elemTy, eIdx);
                    return {addr, bab->second.elemTy};
                }
            }
        }
        std::string baseName;
        if (auto baseId = std::dynamic_pointer_cast<IdentifierExpression>(exprChild(ai, 0))) {
            baseName = baseId->getTextValue();
        } else if (auto dot = std::dynamic_pointer_cast<DotExpression>(exprChild(ai, 0))) {
            // `M.TABLE[i]`: the class's static final array literal.
            if (auto lhs = std::dynamic_pointer_cast<IdentifierExpression>(exprChild(dot, 0));
                lhs && namesOwnClass(lhs->getTextValue())
                    && bindStaticTable(dot->getIdentifier()))
                baseName = dot->getIdentifier();
        }
        if (baseName.empty()) unsupported("buffer index on a non-identifier base");
        bindStaticTable(baseName);
        if (auto as = arrayShared.find(baseName); as != arrayShared.end()) {
            llvm::Value* idx = lowerExpr(exprChild(ai, 1));
            llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
            if (idx->getType() != i64)
                idx = builder.CreateIntCast(idx, i64,
                                            exprSigned(exprChild(ai, 1)));
            idx = maybeSwizzle(as->second.first, idx);
            llvm::Value* zero = llvm::ConstantInt::get(i64, 0);
            llvm::Value* addr = builder.CreateGEP(
                as->second.second, as->second.first, {zero, idx}, "dynsh.idx");
            return {addr, bufferElems[baseName]};
        }
        auto bv = bufferBases.find(baseName);
        auto be = bufferElems.find(baseName);
        if (bv == bufferBases.end() || be == bufferElems.end()) {
            unsupported("index on non-buffer '" + baseName + "'");
        }
        ExpressionPtr idxExpr = exprChild(ai, 1);
        llvm::Value* idx = lowerExpr(idxExpr);
        if (idx->getType() != llvm::Type::getInt64Ty(ctx)) {
            idx = builder.CreateIntCast(idx, llvm::Type::getInt64Ty(ctx),
                                        exprSigned(idxExpr));
        }
        idx = maybeSwizzle(bv->second, idx);
        llvm::Value* addr = target.bufferElementPtr(
            builder, mod, bufferBase(baseName), be->second, idx);
        return {addr, be->second};
    }

    // Device builtins (Thread / Workgroup coordinates, Barrier). The name to
    // coordinate mapping is shared; only the leaf intrinsic is per-backend.
    llvm::Value* lowerBuiltinCall(const std::shared_ptr<MethodCallExpression>& mc) {
        std::string recv;
        if (!mc->getChildren().empty()) {
            if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(
                    mc->getChildren()[0])) {
                recv = id->getTextValue();
            } else if (std::string held = heldPieceName(std::dynamic_pointer_cast<Expression>(
                           mc->getChildren()[0])); !held.empty()) {
                recv = held;
            } else {
                // `acc[i][j].mma(...)`: the element's own fragment slot.
                recv = fragmentSlotName(std::dynamic_pointer_cast<Expression>(
                    mc->getChildren()[0]));
            }
        }
        const std::string& name = mc->getMethodCallName();

        if (name == "prefetch" && bufferBases.count(recv) && bufferElems.count(recv)) {
            const auto& params = mc->getParameters();
            if (params.size() != 1 || !params[0].label.empty())
                unsupported("prefetch at line " + std::to_string(mc->getSourceLine())
                            + ": takes one argument, the element index");
            llvm::Value* idx = lowerExpr(params[0].expression);
            if (idx->getType() != llvm::Type::getInt64Ty(ctx))
                idx = builder.CreateIntCast(idx, llvm::Type::getInt64Ty(ctx),
                                            exprSigned(params[0].expression));
            target.prefetch(builder, mod, bufferBase(recv), bufferElems[recv], idx);
            return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
        }
        if ((name == "vload" || name == "vstore")
                && bufferBases.count(recv) && bufferElems.count(recv)) {
            llvm::Type* elemTy = bufferElems[recv];
            llvm::Value* base = bufferBase(recv);
            const auto& params = mc->getParameters();
            auto toI64 = [&](const ExpressionPtr& e) {
                llvm::Value* v = lowerExpr(e);
                if (v->getType() != llvm::Type::getInt64Ty(ctx))
                    v = builder.CreateIntCast(
                        v, llvm::Type::getInt64Ty(ctx), exprSigned(e));
                return v;
            };
            // `align: A` (kernel-load-alignment spec 3): a trailing labelled
            // argument, a constant power of two from 1 to 16 no wider than
            // the access. Any other label, or a bad value, fails the kernel
            // naming the call and its line.
            const std::string where = name + " at line "
                + std::to_string(mc->getSourceLine());
            size_t positional = params.size();
            const ExpressionPtr* alignExpr = nullptr;
            for (size_t pi = 0; pi < params.size(); ++pi) {
                std::string lab = params[pi].label;
                while (!lab.empty() && (lab.back() == ':' || lab.back() == ' ')) lab.pop_back();
                if (lab.empty()) continue;
                if (lab != "align" || pi + 1 != params.size())
                    unsupported(where + ": the only label a " + name
                                + " takes is a trailing `align:`, not `" + lab + ":`");
                alignExpr = &params[pi].expression;
                positional = pi;
            }
            auto statedAlignment = [&](uint64_t accessBytes) -> uint64_t {
                if (!alignExpr) return 0;
                llvm::Value* av = lowerExpr(*alignExpr);
                auto* ci = llvm::dyn_cast<llvm::ConstantInt>(av);
                if (!ci)
                    unsupported(where + ": `align:` must be a constant, the bytes "
                                "the index is promised to be a multiple of");
                const uint64_t a = ci->getZExtValue();
                if (a == 0 || a > 16 || (a & (a - 1)) != 0)
                    unsupported(where + ": `align: " + std::to_string(a)
                                + "` is not a power of two from 1 to 16");
                if (a > accessBytes)
                    unsupported(where + ": `align: " + std::to_string(a)
                                + "` is wider than the " + std::to_string(accessBytes)
                                + "-byte access, which needs no more");
                return a;
            };
            const uint64_t elemBytes =
                mod.getDataLayout().getTypeStoreSize(elemTy).getFixedValue();
            if (name == "vload") {
                const auto& targs = mc->getExplicitMethodTypeArgs();
                if (targs.size() != 1)
                    unsupported("vload<N> requires one const lane-count arg");
                auto cN = std::dynamic_pointer_cast<CajetaConstantType>(targs[0]);
                if (!cN) unsupported("vload<N>: N must be an integer constant");
                if (positional != 1) unsupported("vload<N> expects (index)");
                const unsigned lanes = (unsigned) cN->getValue();
                const uint64_t stated = statedAlignment(elemBytes * lanes);
                llvm::Value* idx = maybeSwizzle(base, toI64(params[0].expression));
                idx = checkStatement(idx, stated, elemBytes, mc->getSourceLine());
                return target.vectorLoad(builder, mod, base, elemTy, lanes, idx, stated);
            }
            if (positional != 2)
                unsupported("vstore expects (index, value)");
            llvm::Value* idx = maybeSwizzle(base, toI64(params[0].expression));
            llvm::Value* val = lowerExpr(params[1].expression);
            if (!val->getType()->isVectorTy())
                unsupported("vstore value must be a Vector<T,N>");
            unsigned lanes = llvm::cast<llvm::FixedVectorType>(
                val->getType())->getNumElements();
            const uint64_t stated = statedAlignment(elemBytes * lanes);
            idx = checkStatement(idx, stated, elemBytes, mc->getSourceLine());
            target.vectorStore(builder, mod, base, elemTy, lanes, idx, val, stated);
            return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
        }

        if (recv.empty() && (name == "all" || name == "any" || name == "select")
                && !mc->getChildren().empty()) {
            if (auto recvExpr = std::dynamic_pointer_cast<Expression>(
                    mc->getChildren()[0])) {
                llvm::Value* mask = lowerExpr(recvExpr);
                if (mask && mask->getType()->isVectorTy()
                        && mask->getType()->getScalarType()->isIntegerTy(1)) {
                    if (name == "all") return builder.CreateAndReduce(mask);
                    if (name == "any") return builder.CreateOrReduce(mask);
                    const auto& sargs = mc->getParameters();
                    if (sargs.size() != 2)
                        unsupported("mask select expects (whenTrue, whenFalse)");
                    llvm::Value* a = lowerExpr(sargs[0].expression);
                    llvm::Value* b = lowerExpr(sargs[1].expression);
                    return builder.CreateSelect(mask, a, b, "mask.select");
                }
            }
        }

        if (recv.empty()) {
            auto cit = callables.find(name);
            if (cit != callables.end() && !cit->second.isTable)
                return emitCallableDispatch(cit->second, cit->second.tagVal,
                                            mc->getParameters());
        }

        if (recv == "KernelThread") {
            if (name == "x") return varying(target.threadId(builder, mod, 0));
            if (name == "y") return varying(target.threadId(builder, mod, 1));
            if (name == "z") return varying(target.threadId(builder, mod, 2));
            if (name == "globalIdX") return varying(target.globalId(builder, mod, 0));
            if (name == "globalIdY") return varying(target.globalId(builder, mod, 1));
            if (name == "globalIdZ") return varying(target.globalId(builder, mod, 2));
            if (name == "clock") return target.readClock(builder, mod);
        } else if (recv == "Workgroup") {
            if (name == "x") return target.workgroupId(builder, mod, 0);
            if (name == "y") return target.workgroupId(builder, mod, 1);
            if (name == "z") return target.workgroupId(builder, mod, 2);
            if (name == "dimX") return groupDim(0);
            if (name == "dimY") return groupDim(1);
            if (name == "dimZ") return groupDim(2);
            if (name == "reduce") return lowerWorkgroupReduce(mc->getParameters());
            if (name == "scan") return lowerWorkgroupScan(mc->getParameters());
        } else if (recv == "Barrier") {
            if (name == "workgroup") {
                target.workgroupBarrier(builder, mod);
                return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
            }
            if (name == "shared") {
                target.sharedBarrier(builder, mod);
                return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
            }
            if (name == "workgroupMemory" || name == "deviceMemory") {
                const auto& fargs = mc->getParameters();
                if (fargs.size() > 1)
                    unsupported("Barrier." + name + " expects ([order])");
                LoweringTarget::MemoryOrder order =
                    LoweringTarget::MemoryOrder::Default;
                if (fargs.size() == 1) {
                    auto* ci = llvm::dyn_cast<llvm::ConstantInt>(
                        lowerExpr(fargs[0].expression));
                    if (!ci)
                        unsupported("memory order must be a compile-time "
                                    "MemoryOrder constant");
                    uint64_t k = ci->getZExtValue();
                    if (k > 4) unsupported("invalid MemoryOrder value");
                    order = static_cast<LoweringTarget::MemoryOrder>((int) k);
                }
                target.memoryFence(builder, mod,
                                   name == "workgroupMemory"
                                       ? LoweringTarget::FenceScope::Workgroup
                                       : LoweringTarget::FenceScope::Device,
                                   order);
                return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
            }
        } else if (recv == "Debug") {
            if (name == "printf") {
                const auto& args = mc->getParameters();
                if (args.empty())
                    unsupported("Debug.printf needs a format string");
                llvm::Value* fmt = lowerExpr(args[0].expression);
                std::vector<llvm::Value*> pargs;
                pargs.reserve(args.size() - 1);
                for (size_t i = 1; i < args.size(); ++i)
                    pargs.push_back(lowerExpr(args[i].expression));
                target.devicePrintf(builder, mod, fmt, pargs);
                return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
            }
        } else if (recv == "Spec") {
            if (name == "geti") {
                const auto& args = mc->getParameters();
                if (args.size() != 2)
                    unsupported("Spec.geti expects (slot, default) Ã¢ÂÂ two "
                                "compile-time i32 constants");
                auto* slotC = llvm::dyn_cast<llvm::ConstantInt>(
                    lowerExpr(args[0].expression));
                auto* defC = llvm::dyn_cast<llvm::ConstantInt>(
                    lowerExpr(args[1].expression));
                if (!slotC || !defC)
                    unsupported("Spec.geti(slot, default) needs compile-time "
                                "i32 constants");
                uint64_t slot = slotC->getZExtValue();
                if (slot >= LoweringTarget::kMaxUserSpecConstants)
                    unsupported("Spec.geti slot must be < " +
                                std::to_string(
                                    LoweringTarget::kMaxUserSpecConstants));
                return target.specConstantI32(builder, mod, (unsigned) slot,
                                              (int32_t) defC->getSExtValue());
            }
            if (name == "getf") {
                const auto& args = mc->getParameters();
                if (args.size() != 2)
                    unsupported("Spec.getf expects (slot, default) Ã¢ÂÂ a "
                                "compile-time i32 slot and f32 default");
                auto* slotC = llvm::dyn_cast<llvm::ConstantInt>(
                    lowerExpr(args[0].expression));
                auto* defC = llvm::dyn_cast<llvm::ConstantFP>(
                    lowerExpr(args[1].expression));
                if (!slotC || !defC)
                    unsupported("Spec.getf(slot, default) needs a compile-time "
                                "i32 slot and an f32 default constant");
                uint64_t slot = slotC->getZExtValue();
                if (slot >= LoweringTarget::kMaxUserSpecConstants)
                    unsupported("Spec.getf slot must be < " +
                                std::to_string(
                                    LoweringTarget::kMaxUserSpecConstants));
                llvm::APFloat apf = defC->getValueAPF();
                bool lost = false;
                apf.convert(llvm::APFloat::IEEEsingle(),
                            llvm::APFloat::rmNearestTiesToEven, &lost);
                return target.specConstantF32(builder, mod, (unsigned) slot,
                                              apf.convertToFloat());
            }
        } else if (recv == "Wave") {
            const auto& args = mc->getParameters();
            if (name == "width") return target.waveWidth(builder, mod);
            if (name == "laneId") return varying(target.waveLaneId(builder, mod));
            if (name == "isFirstLane") {
                llvm::Value* lane = varying(target.waveLaneId(builder, mod));
                return builder.CreateICmpEQ(
                    lane, llvm::ConstantInt::get(lane->getType(), 0),
                    "wave.isfirst");
            }
            if (name == "shuffleSync") {
                if (args.size() != 2) unsupported("Wave.shuffleSync arity");
                usedSubgroupOp_ = true;
                llvm::Value* value = lowerExpr(args[0].expression);
                llvm::Value* srcLane = lowerExpr(args[1].expression);
                return shuffleFrom(value, srcLane);
            }
            if (name == "shuffleXorSync" || name == "shuffleUpSync" ||
                name == "shuffleDownSync" || name == "shuffleXorSyncF32" ||
                name == "shuffleUpSyncF32" || name == "shuffleDownSyncF32" ||
                name == "shuffleSyncI64" || name == "shuffleXorSyncI64" ||
                name == "shuffleUpSyncI64" || name == "shuffleDownSyncI64") {
                // The three derived forms are one shuffle from a computed
                // source lane: xor is the butterfly, up and down clamp to the
                // lane itself at the wave's edge (CUDA's shfl contract), so
                // every backend's plain shuffle serves them. The F32 forms
                // send the float's bits through the same shuffle; the I64
                // forms, the plain one included, go through waveShuffle64.
                if (args.size() != 2) unsupported("Wave." + name + " arity");
                usedSubgroupOp_ = true;
                llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
                llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
                const bool asF32 = name.size() > 3 && name.compare(name.size() - 3, 3, "F32") == 0;
                const bool asI64 = name.size() > 3 && name.compare(name.size() - 3, 3, "I64") == 0;
                const std::string form = asF32 || asI64 ? name.substr(0, name.size() - 3) : name;
                llvm::Value* value = lowerExpr(args[0].expression);
                if (asF32)
                    value = builder.CreateBitCast(coerceTo(value, f32), i32, "shfl.bits");
                if (asI64) value = coerceTo(value, llvm::Type::getInt64Ty(ctx));
                llvm::Value* d = coerceTo(lowerExpr(args[1].expression), i32, false);
                llvm::Value* lane =
                    coerceTo(varying(target.waveLaneId(builder, mod)), i32, false);
                llvm::Value* src;
                if (form == "shuffleSync") {
                    src = d;
                } else if (form == "shuffleXorSync") {
                    src = builder.CreateXor(lane, d, "shfl.xor");
                } else if (form == "shuffleUpSync") {
                    llvm::Value* up = builder.CreateSub(lane, d, "shfl.up");
                    src = builder.CreateSelect(builder.CreateICmpUGE(lane, d), up,
                                               lane, "shfl.src");
                } else {
                    llvm::Value* down = builder.CreateAdd(lane, d, "shfl.down");
                    llvm::Value* w =
                        coerceTo(target.waveWidth(builder, mod), i32, false);
                    src = builder.CreateSelect(builder.CreateICmpULT(down, w),
                                               down, lane, "shfl.src");
                }
                if (asI64) return target.waveShuffle64(builder, mod, value, src);
                llvm::Value* got = shuffleFrom(value, src);
                if (asF32)
                    return builder.CreateBitCast(coerceTo(got, i32, false), f32, "shfl.f32");
                return got;
            }
            if (name == "reduceSumI64" || name == "reduceMaxI64" || name == "reduceMinI64") {
                if (args.size() != 1) unsupported("Wave." + name + " arity");
                usedSubgroupOp_ = true;
                using R64 = LoweringTarget::WaveReduce64Op;
                const R64 op = name == "reduceSumI64" ? R64::Sum
                             : name == "reduceMaxI64" ? R64::SMax : R64::SMin;
                return target.waveReduce64(
                    builder, mod, op,
                    coerceTo(lowerExpr(args[0].expression), llvm::Type::getInt64Ty(ctx)));
            }
            if (name == "prefixSumI64") {
                if (args.size() != 1) unsupported("Wave.prefixSumI64 arity");
                usedSubgroupOp_ = true;
                return varying(target.waveScan64(
                    builder, mod,
                    coerceTo(lowerExpr(args[0].expression), llvm::Type::getInt64Ty(ctx))));
            }
            if (name == "shuffleSyncF32") {
                if (args.size() != 2) unsupported("Wave.shuffleSyncF32 arity");
                usedSubgroupOp_ = true;
                llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
                llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
                llvm::Value* bits = builder.CreateBitCast(
                    coerceTo(lowerExpr(args[0].expression), f32), i32, "shfl.bits");
                llvm::Value* srcLane = lowerExpr(args[1].expression);
                llvm::Value* got = shuffleFrom(bits, srcLane);
                return builder.CreateBitCast(coerceTo(got, i32, false), f32,
                                             "shfl.f32");
            }
            if (name == "ballotSync") {
                if (args.size() != 1) unsupported("Wave.ballotSync arity");
                usedSubgroupOp_ = true;
                llvm::Value* pred = toI1(lowerExpr(args[0].expression));
                return target.waveBallot(builder, mod, pred);
            }
            if (name == "reduceSum") {
                if (args.size() != 1) unsupported("Wave.reduceSum arity");
                usedSubgroupOp_ = true;
                return target.waveReduceSum(builder, mod,
                                            lowerExpr(args[0].expression));
            }
            if (name == "rotate") {
                if (args.size() != 2) unsupported("Wave.rotate arity");
                usedSubgroupOp_ = true;
                llvm::Value* value = lowerExpr(args[0].expression);
                llvm::Value* delta = lowerExpr(args[1].expression);
                return target.waveRotate(builder, mod, value, delta);
            }
            {
                using WROp = LoweringTarget::WaveReduceOp;
                const WROp* op = nullptr;
                static const WROp kMax = WROp::Max, kMin = WROp::Min,
                                  kAnd = WROp::And, kOr = WROp::Or,
                                  kXor = WROp::Xor;
                if (name == "reduceMax") op = &kMax;
                else if (name == "reduceMin") op = &kMin;
                else if (name == "reduceAnd") op = &kAnd;
                else if (name == "reduceOr") op = &kOr;
                else if (name == "reduceXor") op = &kXor;
                if (op) {
                    if (args.size() != 1) unsupported("Wave.reduce arity");
                    usedSubgroupOp_ = true;
                    return target.waveReduce(builder, mod, *op,
                                             lowerExpr(args[0].expression));
                }
            }
            if (name == "reduceSumF32" || name == "reduceMaxF32") {
                if (args.size() != 1) unsupported("Wave.reduceF32 arity");
                usedSubgroupOp_ = true;
                auto fop = name == "reduceSumF32"
                    ? LoweringTarget::WaveReduceFOp::Sum
                    : LoweringTarget::WaveReduceFOp::Max;
                return target.waveReduceF32(builder, mod, fop,
                                            lowerExpr(args[0].expression));
            }
            if (name == "reduceSumF32Segmented"
                    || name == "reduceMaxF32Segmented") {
                if (args.size() != 2) unsupported("Wave.reduceF32Segmented arity");
                usedSubgroupOp_ = true;
                auto fop = name == "reduceSumF32Segmented"
                    ? LoweringTarget::WaveReduceFOp::Sum
                    : LoweringTarget::WaveReduceFOp::Max;
                return target.waveReduceF32Segmented(
                    builder, mod, fop,
                    lowerExpr(args[0].expression),
                    lowerExpr(args[1].expression));
            }
            if (name == "prefixSum" || name == "prefixProduct") {
                if (args.size() != 1) unsupported("Wave.prefix arity");
                usedSubgroupOp_ = true;
                auto sop = name == "prefixSum"
                    ? LoweringTarget::WaveScanOp::Sum
                    : LoweringTarget::WaveScanOp::Product;
                return varying(target.waveScan(builder, mod, sop,
                                       lowerExpr(args[0].expression)));
            }
        } else if (recv == "TargetDescriptor") {
            if (name == "waveWidth") return target.groupWidth(builder, mod);
            unsupported("TargetDescriptor." + name + " is not a device op "
                        "(only waveWidth() folds on the hot path; the machine "
                        "estimates are host-side)");
        } else if (recv == "Group") {
            const auto& args = mc->getParameters();
            // The Group surface folds per target right here, so this is the
            // one place a kernel's use of it is visible. The cpu backend
            // refuses a kernel that mixes it with a wave op (CpuRegistration).
            fn->addFnAttr("cajeta.xpu.uses-group", "Group." + name);
            if (name == "width") return target.groupWidth(builder, mod);
            if (name == "laneId") return varying(target.groupLaneId(builder, mod));
            if (name == "rowId") return target.workgroupId(builder, mod, 0);
            auto groupFop = [&](const ExpressionPtr& e)
                    -> LoweringTarget::WaveReduceFOp {
                auto* c = llvm::dyn_cast<llvm::ConstantInt>(lowerExpr(e));
                if (!c) unsupported("Group.reduce op must be a compile-time "
                                    "GroupOp constant (GroupOp.Add / .Max / .Min)");
                uint64_t ord = c->getZExtValue();
                if (ord == 0) return LoweringTarget::WaveReduceFOp::Sum; // Add
                if (ord == 1) return LoweringTarget::WaveReduceFOp::Max;
                if (ord == 2) return LoweringTarget::WaveReduceFOp::Min;
                unsupported("Group.reduce: unknown GroupOp ordinal "
                            + std::to_string(ord) + " (Add=0, Max=1, Min=2)");
                return LoweringTarget::WaveReduceFOp::Sum; // unreachable
            };
            if (name == "reduce") {
                if (args.size() != 2)
                    unsupported("Group.reduce(op, value) arity");
                usedSubgroupOp_ = true;
                auto fop = groupFop(args[0].expression);
                llvm::Value* v = lowerExpr(args[1].expression);
                if (v->getType()->isIntegerTy(32))
                    return target.groupReduceI32(builder, mod, fop, v);
                if (!v->getType()->isFloatTy())
                    unsupported("Group.reduce takes a float32 or int32 value");
                return target.groupReduceF32(builder, mod, fop, v);
            }
            if (name == "reduceSegmented") {
                if (args.size() != 3)
                    unsupported("Group.reduceSegmented(seg, op, value) arity");
                usedSubgroupOp_ = true;
                llvm::Value* seg = lowerExpr(args[0].expression);
                auto fop = groupFop(args[1].expression);
                if (fop == LoweringTarget::WaveReduceFOp::Min)
                    unsupported("Group.reduceSegmented takes GroupOp.Add or GroupOp.Max");
                return target.groupReduceF32Segmented(
                    builder, mod, fop, lowerExpr(args[2].expression), seg);
            }
            if (name == "mac") {
                if (args.size() != 3)
                    unsupported("Group.mac(acc, a, b) arity");
                if (auto accId = std::dynamic_pointer_cast<IdentifierExpression>(
                        args[0].expression)) {
                    if (coopMatrixSlots.count(accId->getTextValue())) {
                        auto sub = std::make_shared<MethodCallExpression>(
                            "mma",
                            std::vector<cajeta::MethodCallParameter>{
                                args[1], args[2]});
                        return lowerCoopMatrixMethod(accId->getTextValue(),
                                                     "mma", sub);
                    }
                }
                llvm::Value* accV = lowerExpr(args[0].expression);
                llvm::Value* aV = lowerExpr(args[1].expression);
                llvm::Value* bV = lowerExpr(args[2].expression);
                auto* avt = llvm::dyn_cast<llvm::FixedVectorType>(aV->getType());
                auto* bvt = llvm::dyn_cast<llvm::FixedVectorType>(bV->getType());
                if (avt && bvt
                        && avt->getElementType()->isIntegerTy(8)
                        && bvt->getElementType()->isIntegerTy(8)
                        && avt->getNumElements() == bvt->getNumElements()
                        && (avt->getNumElements() % 4) == 0
                        && accV->getType()->isIntegerTy(32)) {
                    bool sgn = true;
                    if (auto id =
                            std::dynamic_pointer_cast<IdentifierExpression>(
                                args[1].expression))
                        if (signedness.count(id->getTextValue()))
                            sgn = signedness[id->getTextValue()];
                    return lowerInt8DotSumChunks(aV, bV, accV, sgn);
                }
                unsupported("Group.mac: the int8 dp4a tier needs (int32 acc, "
                            "Vector<int8,N> a, Vector<int8,N> b), N % 4 == 0; "
                            "the f16/bf16 WMMA tile tier is not yet wired");
            }
            if (name == "stripe")
                unsupported("Group.stripe(n) is only a for-each iterable: "
                            "`for (int32 i : Group.stripe(n)) { ... }`");
            unsupported("Group." + name + " is not a device op");
        } else if (recv == "Quad") {
            const auto& args = mc->getParameters();
            if (name == "broadcast") {
                if (args.size() != 2) unsupported("Quad.broadcast arity");
                usedSubgroupOp_ = true;
                llvm::Value* value = lowerExpr(args[0].expression);
                llvm::Value* index = lowerExpr(args[1].expression);
                return target.quadBroadcast(builder, mod, value, index);
            }
            if (name == "swapHorizontal" || name == "swapVertical" ||
                name == "swapDiagonal") {
                if (args.size() != 1) unsupported("Quad.swap arity");
                usedSubgroupOp_ = true;
                unsigned dir = name == "swapHorizontal" ? 0
                             : name == "swapVertical"   ? 1 : 2;
                llvm::Value* value = lowerExpr(args[0].expression);
                return target.quadSwap(builder, mod, value, dir);
            }
            if (name == "all" || name == "any") {
                if (args.size() != 1) unsupported("Quad.vote arity");
                usedSubgroupOp_ = true;
                llvm::Value* pred = toI1(lowerExpr(args[0].expression));
                return name == "all" ? target.quadAll(builder, mod, pred)
                                     : target.quadAny(builder, mod, pred);
            }
        } else if (recv == "Cajeta") {
            const auto& cargs = mc->getParameters();
            if ((name == "f32ToBits" || name == "bitsToF32" ||
                 name == "f64ToBits" || name == "bitsToF64") &&
                cargs.size() == 1) {
                llvm::LLVMContext& bc = builder.getContext();
                llvm::Value* v = lowerExpr(cargs[0].expression);
                // COERCE the operand to the width the bitcast needs: bitsToF32 is
                // routinely handed an int64, and bitcast i64 -> float is illegal.
                llvm::Type* to =
                    name == "f32ToBits"
                        ? (llvm::Type*) llvm::Type::getInt32Ty(bc)
                  : name == "bitsToF32"
                        ? (llvm::Type*) llvm::Type::getFloatTy(bc)
                  : name == "f64ToBits"
                        ? (llvm::Type*) llvm::Type::getInt64Ty(bc)
                        : (llvm::Type*) llvm::Type::getDoubleTy(bc);
                llvm::Type* from =
                    name == "f32ToBits"   ? (llvm::Type*) llvm::Type::getFloatTy(bc)
                  : name == "bitsToF32"   ? (llvm::Type*) llvm::Type::getInt32Ty(bc)
                  : name == "f64ToBits"   ? (llvm::Type*) llvm::Type::getDoubleTy(bc)
                                          : (llvm::Type*) llvm::Type::getInt64Ty(bc);
                v = coerceTo(v, from, /*isSigned=*/true);
                return builder.CreateBitCast(v, to, "cajeta.bits");
            }
            unsupported("Cajeta." + name + " in a kernel (supported: "
                        "f32ToBits, bitsToF32, f64ToBits, bitsToF64)");
        } else if (recv == "Bits") {
            const auto& args = mc->getParameters();
            auto* i32 = llvm::Type::getInt32Ty(ctx);
            auto* i64 = llvm::Type::getInt64Ty(ctx);
            auto u32arg = [&](int i) {
                return builder.CreateZExtOrTrunc(
                    lowerExpr(args[i].expression), i32);
            };
            // Only a uint64 argument selects a 64-bit overload, as on the host.
            llvm::Value* first = args.empty() ? nullptr : lowerExpr(args[0].expression);
            bool wide = first && first->getType()->isIntegerTy(64)
                && !exprSigned(args[0].expression);
            auto opArg = [&](int) {
                return builder.CreateZExtOrTrunc(first, wide ? i64 : i32);
            };
            auto lo = [&](llvm::Value* v) { return builder.CreateTrunc(v, i32); };
            auto hi = [&](llvm::Value* v) {
                return builder.CreateTrunc(builder.CreateLShr(v, 32), i32);
            };
            auto zeros = [&](llvm::Intrinsic::ID id, llvm::Value* v) -> llvm::Value* {
                if (target.nativeBits64())
                    return builder.CreateBinaryIntrinsic(id, v, builder.getFalse());
                llvm::Type* ty = v->getType();
                unsigned bits = ty->getIntegerBitWidth();
                if (id == llvm::Intrinsic::cttz)
                    return builder.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop,
                        builder.CreateAnd(builder.CreateSub(v, llvm::ConstantInt::get(ty, 1)),
                                          builder.CreateNot(v)));
                llvm::Value* s = v;
                for (unsigned k = 1; k < bits; k *= 2)
                    s = builder.CreateOr(s, builder.CreateLShr(s, k));
                return builder.CreateSub(llvm::ConstantInt::get(ty, bits),
                    builder.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, s), "bits.lz");
            };
            if (name == "reverse") {
                if (args.size() != 1) unsupported("Bits.reverse arity");
                llvm::Value* v = opArg(0);
                if (!wide || target.nativeBits64())
                    return builder.CreateUnaryIntrinsic(llvm::Intrinsic::bitreverse, v);
                llvm::Value* rl = builder.CreateUnaryIntrinsic(llvm::Intrinsic::bitreverse, lo(v));
                llvm::Value* rh = builder.CreateUnaryIntrinsic(llvm::Intrinsic::bitreverse, hi(v));
                return builder.CreateOr(builder.CreateShl(builder.CreateZExt(rl, i64), 32),
                                        builder.CreateZExt(rh, i64), "bits.rev64");
            }
            if (name == "count") {
                if (args.size() != 1) unsupported("Bits.count arity");
                llvm::Value* v = opArg(0);
                if (!wide) return builder.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, v);
                if (target.nativeBits64())
                    return builder.CreateTrunc(
                        builder.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, v), i32);
                return builder.CreateAdd(
                    builder.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, lo(v)),
                    builder.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, hi(v)), "bits.pop64");
            }
            if (name == "trailingZeros" || name == "leadingZeros") {
                if (args.size() != 1) unsupported("Bits." + name + " arity");
                bool trailing = name == "trailingZeros";
                auto id = trailing ? llvm::Intrinsic::cttz : llvm::Intrinsic::ctlz;
                llvm::Value* v = opArg(0);
                if (!wide) return zeros(id, v);
                if (target.nativeBits64()) return builder.CreateTrunc(zeros(id, v), i32);
                llvm::Value* first = trailing ? lo(v) : hi(v);
                llvm::Value* second = trailing ? hi(v) : lo(v);
                return builder.CreateSelect(
                    builder.CreateICmpNE(first, builder.getInt32(0)), zeros(id, first),
                    builder.CreateAdd(builder.getInt32(32), zeros(id, second)), "bits.zeros64");
            }
            if (name == "mulInt24") {
                if (args.size() != 2) unsupported("Bits.mulInt24 arity");
                return target.mulInt24(builder, builder.CreateSExtOrTrunc(first, i32),
                                       builder.CreateSExtOrTrunc(lowerExpr(args[1].expression), i32));
            }
            if (name == "permute") {
                if (args.size() != 3) unsupported("Bits.permute arity");
                return target.bytePermute(builder, mod, builder.CreateZExtOrTrunc(first, i32),
                                          u32arg(1), u32arg(2));
            }
            if (name == "rotateLeft" || name == "rotateRight") {
                if (args.size() != 2) unsupported("Bits.rotate arity");
                llvm::Value* v = opArg(0);
                llvm::Type* ty = v->getType();
                llvm::Value* amt = builder.CreateZExtOrTrunc(
                    lowerExpr(args[1].expression), ty);
                // Deliberately NOT llvm.fshl/fshr: the SPIR-V backend lowers
                // those through a generated helper function with external
                // linkage, which pulls in OpCapability Linkage and Vulkan rejects.
                unsigned bits = ty->getIntegerBitWidth();
                auto* w = llvm::ConstantInt::get(ty, bits);
                auto* mask = llvm::ConstantInt::get(ty, bits - 1);
                llvm::Value* s = builder.CreateAnd(amt, mask, "bits.rot.s");
                // (w - s) & (w - 1) keeps the complementary shift in range, so s == 0
                // is a 0-shift rather than an undef shift by the width.
                llvm::Value* cs = builder.CreateAnd(
                    builder.CreateSub(w, s), mask, "bits.rot.cs");
                bool left = (name == "rotateLeft");
                llvm::Value* a = left ? builder.CreateShl(v, s)
                                      : builder.CreateLShr(v, s);
                llvm::Value* b = left ? builder.CreateLShr(v, cs)
                                      : builder.CreateShl(v, cs);
                return builder.CreateOr(a, b, "bits.rot");
            }
        } else if (recv == "Math") {
            return lowerMathCall(name, mc);
        } else if (recv == "CoopStage") {
            return lowerCoopStage(name, mc);
        } else if (recv == "AsyncCopy") {
            return lowerAsyncCopy(name, mc);
        } else if (recv == "Schedule") {
            return lowerSchedule(name, mc);
        }
        if (!recv.empty() && bufferBases.count(recv) &&
            (name == "atomicAdd" || name == "atomicSub" || name == "atomicMin" ||
             name == "atomicMax" || name == "atomicAnd" || name == "atomicOr" ||
             name == "atomicXor" || name == "atomicExchange" ||
             name == "atomicCompareExchange")) {
            const auto& args = mc->getParameters();
            const bool isCas = (name == "atomicCompareExchange");
            const size_t baseArgs = isCas ? 3 : 2;
            const bool hasScope = (args.size() == baseArgs + 2);
            const bool hasOrder = (args.size() == baseArgs + 1) || hasScope;
            if (args.size() != baseArgs && !hasOrder)
                unsupported("Buffer." + name +
                            (isCas ? " expects (index, expected, desired[, order[, scope]])"
                                   : " expects (index, value[, order[, scope]])"));
            auto parseOrder = [&](const auto& e) -> LoweringTarget::MemoryOrder {
                auto* ci = llvm::dyn_cast<llvm::ConstantInt>(lowerExpr(e));
                if (!ci)
                    unsupported("memory order must be a compile-time "
                                "MemoryOrder constant");
                uint64_t k = ci->getZExtValue();
                if (k > 4) unsupported("invalid MemoryOrder value");
                return static_cast<LoweringTarget::MemoryOrder>((int) k);
            };
            LoweringTarget::MemoryOrder order =
                hasOrder ? parseOrder(args[baseArgs].expression)
                         : LoweringTarget::MemoryOrder::Default;
            LoweringTarget::MemoryScope scope = LoweringTarget::MemoryScope::Default;
            if (hasScope) {
                auto* ci = llvm::dyn_cast<llvm::ConstantInt>(
                    lowerExpr(args[baseArgs + 1].expression));
                if (!ci)
                    unsupported("Buffer." + name + ": the scope must be a compile-time "
                                "MemoryScope constant (MemoryScope.Workgroup, .Device "
                                "or .System)");
                uint64_t k = ci->getZExtValue();
                if (k > 2) unsupported("Buffer." + name + ": invalid MemoryScope value");
                scope = static_cast<LoweringTarget::MemoryScope>((int) k);
            }
            llvm::Type* elemTy = bufferElems[recv];
            const bool elemSigned =
                bufferElemSigned.count(recv) ? bufferElemSigned[recv] : true;
            const bool elemIsFloat = elemTy->isFloatTy();
            const bool elemIsInt =
                elemTy->isIntegerTy(32) || elemTy->isIntegerTy(64);
            llvm::Value* idx = lowerExpr(args[0].expression);
            llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
            if (idx->getType() != i64)
                idx = builder.CreateIntCast(idx, i64,
                                            exprSigned(args[0].expression));
            llvm::Value* ptr = target.bufferElementPtr(builder, mod,
                                                       bufferBase(recv),
                                                       elemTy, idx);
            if (isCas) {
                if (!elemIsInt)
                    unsupported("Buffer.atomicCompareExchange requires an "
                                "int32/uint32/int64/uint64 buffer");
                llvm::Value* expected =
                    coerceTo(lowerExpr(args[1].expression), elemTy);
                llvm::Value* desired =
                    coerceTo(lowerExpr(args[2].expression), elemTy);
                return target.atomicCompareExchange(builder, mod, ptr, expected,
                                                    desired, order, scope);
            }
            llvm::Value* val = coerceTo(lowerExpr(args[1].expression), elemTy);
            if (elemIsFloat) {
                if (name == "atomicAdd" || name == "atomicMin" ||
                    name == "atomicMax") {
                    LoweringTarget::AtomicFloatOp op =
                        name == "atomicAdd" ? LoweringTarget::AtomicFloatOp::Add
                      : name == "atomicMin" ? LoweringTarget::AtomicFloatOp::Min
                                            : LoweringTarget::AtomicFloatOp::Max;
                    return target.atomicFloatRMW(builder, mod, op, ptr, val,
                                                 order, scope);
                }
                unsupported("Buffer." + name + " is not supported on float32 "
                            "buffers (float atomics: atomicAdd/atomicMin/"
                            "atomicMax only)");
            }
            if (elemIsInt) {
                LoweringTarget::AtomicIntOp op =
                    name == "atomicAdd"  ? LoweringTarget::AtomicIntOp::Add
                  : name == "atomicSub"  ? LoweringTarget::AtomicIntOp::Sub
                  : name == "atomicMin"  ? LoweringTarget::AtomicIntOp::Min
                  : name == "atomicMax"  ? LoweringTarget::AtomicIntOp::Max
                  : name == "atomicAnd"  ? LoweringTarget::AtomicIntOp::And
                  : name == "atomicOr"   ? LoweringTarget::AtomicIntOp::Or
                  : name == "atomicXor"  ? LoweringTarget::AtomicIntOp::Xor
                                         : LoweringTarget::AtomicIntOp::Exchange;
                return target.atomicIntRMW(builder, mod, op, ptr, val,
                                           elemSigned, order, scope);
            }
            unsupported("Buffer." + name + " requires a float32, int32/uint32, "
                        "or int64/uint64 buffer");
        }
        // Checked BEFORE the vector branch: a matrix local's slot is itself a
        // `<R*C x T>` vector type.
        if (!recv.empty() && matrixShapes.count(recv)) {
            return lowerMatrixMethod(recv, name, mc);
        }
        // Checked BEFORE the vector branch: a quaternion local's slot is `<4 x T>`.
        if (!recv.empty() && quaternionLocals.count(recv)) {
            return lowerQuaternionMethod(recv, name, mc);
        }
        if (!recv.empty() && vectorSlotType(recv)) {
            return lowerVectorMethod(recv, name, mc);
        }
        if (recv.empty() && isVectorMethodName(name)
                && !mc->getChildren().empty()) {
            ExpressionPtr recvExpr = std::dynamic_pointer_cast<Expression>(
                mc->getChildren()[0]);
            if (!recvExpr) return nullptr;
            llvm::Value* rv = lowerExpr(recvExpr);
            if (rv && rv->getType()->isVectorTy()) {
                auto* rvt = llvm::cast<llvm::FixedVectorType>(rv->getType());
                const std::string tmp =
                    ".vrecv." + std::to_string(syntheticRecvSeq++);
                // entryAlloca, not a point-of-use alloca: mem2reg promotes only
                // the entry block, so a chained-receiver spill inside a loop
                // would stay a memory round-trip and re-alloca per iteration.
                llvm::Value* slot = entryAlloca(rvt, tmp);
                builder.CreateStore(rv, slot);
                values[tmp]      = slot;
                slotTypes[tmp]   = rvt;
                signedness[tmp]  = exprSigned(recvExpr);
                return lowerVectorMethod(tmp, name, mc);
            }
        }
        if (auto rq = rayQuerySlots.find(recv); rq != rayQuerySlots.end()) {
            return lowerRayQueryMethod(rq->second, name, mc);
        }
        if (auto cm = coopMatrixSlots.find(recv); cm != coopMatrixSlots.end()) {
            return lowerCoopMatrixMethod(recv, name, mc);
        }
        if (name == "sample" || name == "sampleLod") {
            auto th = textureHandles.find(recv);
            if (th != textureHandles.end()) {
                bool isLod = (name == "sampleLod");
                int dim = 2;
                if (auto d = textureDims.find(recv); d != textureDims.end())
                    dim = d->second;
                if (isLod && dim != 2)
                    unsupported("sampleLod is supported on Texture2D only");
                const auto& args = mc->getParameters();
                int arity = textureCoordArity(dim);
                size_t expected = isLod ? (size_t)(arity + 2) : (size_t)(arity + 1);
                if ((size_t) args.size() != expected)
                    unsupported(isLod
                                ? "Texture2D.sampleLod expects (Sampler, u, v, lod)"
                                : (dim == 3
                                   ? "Texture3D.sample expects (Sampler, u, v, w)"
                                   : (dim == 1
                                      ? "Texture1D.sample expects (Sampler, u)"
                                      : (dim == 4
                                         ? "Texture2DArray.sample expects (Sampler, u, v, layer)"
                                         : (dim == 5
                                            ? "TextureCube.sample expects (Sampler, x, y, z)"
                                            : "Texture2D.sample expects (Sampler, u, v)")))));
                if (auto tt = textureTexelTypes.find(recv);
                        tt != textureTexelTypes.end() &&
                        tt->second && tt->second->isIntegerTy()) {
                    throw cajeta::Exception(
                        "Texture<int>.sample is not supported Ã¢ÂÂ integer textures "
                        "cannot be filtered by the hardware sampler; use fetch(...) "
                        "for an exact integer-texel read", "XPU-N01");
                }
                llvm::Value* samp = resolveSamplerArg(args[0].expression);
                llvm::Value* u = toFloat(lowerExpr(args[1].expression));
                if (dim == 1)
                    return target.sampleTexture1D(builder, mod, th->second, samp, u);
                llvm::Value* v = toFloat(lowerExpr(args[2].expression));
                if (dim == 4) {
                    llvm::Value* layer = toI32(lowerExpr(args[3].expression));
                    return target.sampleTexture2DArray(builder, mod, th->second,
                                                       samp, u, v, layer);
                }
                if (dim == 5) {
                    llvm::Value* z = toFloat(lowerExpr(args[3].expression));
                    return target.sampleTextureCube(builder, mod, th->second, samp,
                                                    u, v, z);
                }
                if (dim == 3) {
                    llvm::Value* w = toFloat(lowerExpr(args[3].expression));
                    return target.sampleTexture3D(builder, mod, th->second, samp,
                                                  u, v, w);
                }
                llvm::Value* lod = isLod
                    ? toFloat(lowerExpr(args[3].expression))
                    : llvm::ConstantFP::get(llvm::Type::getFloatTy(mod.getContext()), 0.0);
                return target.sampleTexture(builder, mod, th->second, samp, u, v,
                                            lod);
            }
        }
        if (name == "fetch" || name == "fetchLod") {
            auto th = textureHandles.find(recv);
            if (th != textureHandles.end()) {
                bool isLod = (name == "fetchLod");
                int dim = 2;
                if (auto d = textureDims.find(recv); d != textureDims.end())
                    dim = d->second;
                if (isLod && dim != 2)
                    unsupported("fetchLod is supported on Texture2D only");
                if (dim == 5)
                    unsupported("TextureCube has no fetch Ã¢ÂÂ sample(s, x, y, z) "
                                "reads a cube by direction vector");
                const auto& args = mc->getParameters();
                int arity = textureCoordArity(dim);
                size_t expected = isLod ? (size_t)(arity + 1) : (size_t) arity;
                if ((size_t) args.size() != expected)
                    unsupported(isLod
                                ? "Texture2D.fetchLod expects (x, y, lod)"
                                : (dim == 3 ? "Texture3D.fetch expects (x, y, z)"
                                   : (dim == 1 ? "Texture1D.fetch expects (x)"
                                      : (dim == 4
                                         ? "Texture2DArray.fetch expects (x, y, layer)"
                                         : "Texture2D.fetch expects (x, y)"))));
                llvm::Value* x = toI32(lowerExpr(args[0].expression));
                llvm::Type* texelTy = llvm::Type::getFloatTy(mod.getContext());
                if (auto tt = textureTexelTypes.find(recv);
                        tt != textureTexelTypes.end() && tt->second)
                    texelTy = tt->second;
                if (dim == 1)
                    return target.fetchTexture1D(builder, mod, th->second, x, texelTy);
                llvm::Value* y = toI32(lowerExpr(args[1].expression));
                if (dim == 4) {
                    llvm::Value* layer = toI32(lowerExpr(args[2].expression));
                    return target.fetchTexture2DArray(builder, mod, th->second, x, y,
                                                      layer, texelTy);
                }
                if (dim == 3) {
                    llvm::Value* z = toI32(lowerExpr(args[2].expression));
                    return target.fetchTexture3D(builder, mod, th->second, x, y, z,
                                                 texelTy);
                }
                llvm::Value* lod = isLod
                    ? toI32(lowerExpr(args[2].expression))
                    : llvm::ConstantInt::get(llvm::Type::getInt32Ty(mod.getContext()), 0);
                return target.fetchTexture(builder, mod, th->second, x, y,
                                           texelTy, lod);
            }
        }
        if (name == "store") {
            auto ih = imageHandles.find(recv);
            if (ih != imageHandles.end()) {
                const auto& args = mc->getParameters();
                if (args.size() != 3)
                    unsupported("Image2D.store expects (x, y, value)");
                llvm::Value* x = toI32(lowerExpr(args[0].expression));
                llvm::Value* y = toI32(lowerExpr(args[1].expression));
                llvm::Value* val = toFloat(lowerExpr(args[2].expression));
                target.storeImage(builder, mod, ih->second, x, y, val);
                return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
            }
        }
        if (name == "load") {
            auto ih = imageHandles.find(recv);
            if (ih != imageHandles.end()) {
                const auto& args = mc->getParameters();
                if (args.size() != 2)
                    unsupported("Image2D.load expects (x, y)");
                llvm::Value* x = toI32(lowerExpr(args[0].expression));
                llvm::Value* y = toI32(lowerExpr(args[1].expression));
                return target.loadImage(builder, mod, ih->second, x, y);
            }
        }

        MethodPtr onPiece = pieceMethod(recv, name, mc);
        const bool ofPiece = onPiece || namesTypeParameter(recv);
        if (auto found = onPiece ? onPiece : resolveDeviceMethod(recv, name, mc)) {
            // Overloads of one name and arity with scalar formals: the arguments, lowered first,
            // pick the one whose formals are their device types; none or several keeps the first.
            std::vector<llvm::Value*> ahead;
            if (deviceOverloads.size() > 1) {
                bool scalars = true;
                for (auto& cand : deviceOverloads) {
                    if (!cand || cand->isMethodTemplate()) { scalars = false; break; }
                    for (auto& p : cand->getParameterList())
                        if (p && p->getName() != "this" && !deviceScalarType(p->getType(), ctx)) scalars = false;
                }
                if (scalars) {
                    std::vector<MethodPtr> cands = deviceOverloads;
                    for (auto& a : mc->getParameters()) ahead.push_back(lowerExpr(a.expression));
                    deviceOverloads = cands;
                    if (MethodPtr exact = overloadFor(ahead)) found = exact;
                }
            }
            // A generic helper (`beats<E>(E a, int32 i, E b, int32 j)`) is instantiated
            // for this call before it is lowered: its formals are then concrete types,
            // not the kernel's type parameter (cajeta-ml-gpu 14.2.2).
            MethodPtr m = found->isMethodTemplate() ? instantiateDeviceHelper(found, mc) : found;
            llvm::Function* hfn = lowerDeviceFn(m);
            const auto& args = mc->getParameters();
            // A helper handed a once-a-wave tile runs on the wave's first lane, between barriers.
            const CoopMatrixSlot* waveTile = sharedTileArg(m, args);
            llvm::BasicBlock* tileCont = nullptr;
            if (waveTile) {
                if (!hfn->getReturnType()->isVoidTy())
                    unsupported("@Device helper " + name + " takes a software tile held once a wave and "
                                "returns a value; only the wave's first lane runs it, so it must return void");
                tileVerbMark(true);
                auto* lead = llvm::BasicBlock::Create(ctx, "cm.lead", fn);
                tileCont = llvm::BasicBlock::Create(ctx, "cm.cont", fn);
                llvm::Instruction* gate = builder.CreateCondBr(tileLeader(*waveTile), lead, tileCont);
                gate->setMetadata("cajeta.xpu.tile", llvm::MDNode::get(ctx, {}));
                builder.SetInsertPoint(lead);
            }
            std::vector<llvm::Value*> argv;
            argv.reserve(args.size() + 1);
            if (instanceDeviceSelf(m, ctx).type) {
                auto self = structValues.find(recv.empty() ? std::string("this") : recv);
                if (!onPiece && !recv.empty()) self = structValues.end();
                if (self == structValues.end()) {
                    std::string kept;
                    for (auto& prop : m->getParent()->getPropertyList())
                        if (prop && !prop->isStatic()) kept += (kept.empty() ? "" : ", ") + prop->getName();
                    unsupported("`" + recv + "." + name + "()`: " + m->getParent()->toCanonical() + " keeps values ("
                                + kept + ") that " + name + " reads, and this kernel does not take its piece as an "
                                "argument; a lambda or literal piece that captures needs a pattern whose kernel does");
                }
                argv.push_back(self->second);
            }
            unsigned i = 0;
            for (auto& p : m->getParameterList()) {
                if (!p || p->getName() == "this") continue;
                if (i >= args.size()) break;
                const ExpressionPtr& ae = args[i].expression;
                CajetaTypePtr pt = p->getType();
                if (isFieldlessClassType(pt)) { ++i; continue; }
                unsigned h = (unsigned) argv.size();
                if (isCooperativeMatrixType(pt)) {
                    // The caller's fragment, by reference: its slot pointer,
                    // and only when its shape is the parameter's.
                    argv.push_back(fragmentArgFor(ae, pt, p->getName(), name));
                } else if (pt && pt->toCanonical().compare(
                                     0, 18, "cajeta.xpu.Shared<") == 0) {
                    llvm::Value* base = nullptr; llvm::Type* et = nullptr;
                    if (!resolveBufferBase(ae, base, et) ||
                        base->getType() != hfn->getArg(h)->getType())
                        unsupported("@Device helper " + name + ": argument " +
                                    std::to_string(i + 1) + " for `" + p->getName() +
                                    "` must be a Shared<T> array of the kernel");
                    argv.push_back(base);
                } else {
                    llvm::Value* given = i < ahead.size() ? ahead[i] : lowerExpr(ae);
                    llvm::Type* want = hfn->getArg(h)->getType();
                    if (ofPiece && given->getType() != want && !llvm::isa<llvm::Constant>(given))
                        pieceTypesRefused(m, "takes " + pt->toCanonical() + " for `" + p->getName()
                                             + "` and is given " + givenTypeWord(given));
                    argv.push_back(coerceTo(given, want));
                }
                ++i;
            }
            llvm::Value* callV = builder.CreateCall(hfn, argv, hfn->getReturnType()->isVoidTy()
                                                                   ? "" : "dev.call");
            if (ofPiece && !hfn->getReturnType()->isVoidTy()) pieceResults[callV] = m;
            if (tileCont) {
                builder.CreateBr(tileCont);
                builder.SetInsertPoint(tileCont);
                tileVerbMark(false);
            }
            return callV;
        }
        if (CajetaClassPtr piece = typeArgumentNamed(recv))
            unsupported("`" + recv + "." + name + "()`: " + recv + " is " + piece->toCanonical()
                        + " in this instantiation, which has no @Device method " + name + " taking "
                        + std::to_string(mc->getParameters().size()) + " argument(s)");
        unsupported("device builtin '" + recv + "." + name + "()'");
    }

    // Resolve the sampler argument of `tex.sample(sampler, ...)` to its
    // materialized descriptor; it must be a bare identifier naming a Sampler
    // param, since a sampler is a bound resource, not an expressible value.
    llvm::Value* resolveSamplerArg(const ExpressionPtr& e) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto it = samplerHandles.find(id->getTextValue());
            if (it != samplerHandles.end()) return it->second;
        }
        unsupported("Texture.sample: first argument must be a Sampler "
                    "kernel parameter");
    }

    // Resolve a core stdlib class by canonical name (parsed eagerly into the
    // process-global canonicalMap at compiler init), for the software ray-query
    // dispatch into cajeta.xpu.SoftwareRayQuery / SwRayCursor.
    std::shared_ptr<CajetaClass> coreClass(const std::string& canonical) {
        auto& cm = CajetaType::getCanonicalMap();
        auto it = cm.find(canonical);
        return it == cm.end()
            ? nullptr
            : std::dynamic_pointer_cast<CajetaClass>(it->second);
    }

    // A @Device method of a core class, by name (first match by name).
    MethodPtr coreDeviceMethod(const std::string& canonical,
                               const std::string& method) {
        auto c = coreClass(canonical);
        if (!c) return nullptr;
        for (auto& kv : c->getMethods())
            if (kv.second && kv.second->getName() == method) return kv.second;
        return nullptr;
    }

    // The SwRayCursor device struct + field map (cached). Empty if unavailable.
    const DeviceStructInfo& swCursorInfo() {
        if (!swCursorCached) {
            auto c = coreClass("cajeta.xpu.SwRayCursor");
            swCursorInfoCache = c ? deviceStructInfo(c, ctx) : DeviceStructInfo{};
            swCursorCached = true;
        }
        return swCursorInfoCache;
    }

    // Software-tier RayQuery op lowering: the RayQuery alloca holds a
    // SwRayCursor, and each op is a call into the portable SoftwareRayQuery walk
    // with the cursor read and written back, plus field reads off the cursor.
    llvm::Value* lowerSoftwareRayQueryMethod(
            llvm::Value* rqPtr, const std::string& name,
            const std::shared_ptr<MethodCallExpression>& mc) {
        const auto& args = mc->getParameters();
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
        const DeviceStructInfo& ci = swCursorInfo();
        if (!ci.type) unsupported("software RayQuery: SwRayCursor unavailable");
        llvm::Type* cursorTy = ci.type;
        auto fieldIdx = [&](const char* n) -> unsigned {
            auto it = ci.fields.find(n);
            if (it == ci.fields.end())
                unsupported(std::string("SwRayCursor missing field ") + n);
            return it->second.index;
        };

        if (name == "initialize") {
            if (args.size() != 11)
                unsupported("RayQuery.initialize expects (AccelerationStructure, "
                            "rayFlags, cullMask, originX, originY, originZ, tMin, "
                            "dirX, dirY, dirZ, tMax)");
            (void) f32;
            rayQueryBvh[rqPtr] = resolveAccelArg(args[0].expression);
            llvm::Value* cur = llvm::UndefValue::get(cursorTy);
            auto setField = [&](const char* fld, llvm::Value* v) {
                const auto& f = ci.fields.at(fld);
                cur = builder.CreateInsertValue(cur, coerceTo(v, f.type), {f.index});
            };
            auto setExpr = [&](const char* fld, const ExpressionPtr& e) {
                setField(fld, lowerExpr(e));
            };
            auto zero = [&](const char* fld) {
                const auto& f = ci.fields.at(fld);
                cur = builder.CreateInsertValue(
                    cur, llvm::Constant::getNullValue(f.type), {f.index});
            };
            setExpr("ox", args[3].expression);
            setExpr("oy", args[4].expression);
            setExpr("oz", args[5].expression);
            setExpr("tMin", args[6].expression);
            setExpr("dx", args[7].expression);
            setExpr("dy", args[8].expression);
            setExpr("dz", args[9].expression);
            setExpr("tMax", args[10].expression);
            zero("nextNode"); zero("hasCandidate");
            zero("candPrim"); zero("candKind"); zero("committed");
            zero("candT"); zero("candU"); zero("candV"); zero("candFront");
            zero("committedT"); zero("committedPrim");
            zero("committedU"); zero("committedV"); zero("committedFront");
            builder.CreateStore(cur, rqPtr);
            return llvm::ConstantInt::get(i32, 0);   // void statement
        }
        if (name == "proceed") {
            if (!args.empty()) unsupported("RayQuery.proceed takes no arguments");
            MethodPtr m =
                coreDeviceMethod("cajeta.xpu.SoftwareRayQuery", "step");
            if (!m) unsupported("cajeta.xpu.SoftwareRayQuery.step unavailable");
            llvm::Function* hfn = lowerDeviceFn(m);
            auto bit = rayQueryBvh.find(rqPtr);
            if (bit == rayQueryBvh.end())
                unsupported("RayQuery.proceed() before initialize()");
            llvm::Value* h = bit->second;
            llvm::Type* bvhTy = hfn->getArg(1)->getType();
            llvm::Value* bvh = h->getType()->isPointerTy()
                ? builder.CreateBitCast(h, bvhTy)
                : builder.CreateIntToPtr(h, bvhTy, "rq.bvh");
            llvm::Value* cur = builder.CreateLoad(cursorTy, rqPtr, "rq.cur");
            llvm::Value* nc = builder.CreateCall(hfn, {cur, bvh}, "rq.step");
            builder.CreateStore(nc, rqPtr);
            llvm::Value* has =
                builder.CreateExtractValue(nc, {fieldIdx("hasCandidate")}, "rq.has");
            return builder.CreateICmpNE(
                has, llvm::ConstantInt::get(has->getType(), 0), "rq.proceed");
        }
        if (name == "committedType" || name == "candidateType") {
            if (!args.empty())
                unsupported("RayQuery." + name + " takes no arguments");
            llvm::Value* cur = builder.CreateLoad(cursorTy, rqPtr, "rq.cur");
            unsigned idx = fieldIdx(name == "committedType" ? "committed"
                                                            : "candKind");
            return builder.CreateExtractValue(cur, {idx}, "rq.type");
        }
        if (name == "candidatePrimitiveIndex") {
            if (!args.empty())
                unsupported("RayQuery.candidatePrimitiveIndex takes no arguments");
            llvm::Value* cur = builder.CreateLoad(cursorTy, rqPtr, "rq.cur");
            return builder.CreateExtractValue(cur, {fieldIdx("candPrim")},
                                              "rq.prim");
        }
        if (name == "candidateDistance" || name == "candidateBarycentricU" ||
            name == "candidateBarycentricV") {
            if (!args.empty())
                unsupported("RayQuery." + name + " takes no arguments");
            const char* fld = name == "candidateDistance"     ? "candT"
                            : name == "candidateBarycentricU" ? "candU"
                                                              : "candV";
            llvm::Value* cur = builder.CreateLoad(cursorTy, rqPtr, "rq.cur");
            return builder.CreateExtractValue(cur, {fieldIdx(fld)}, "rq.cand");
        }
        if (name == "confirmIntersection" || name == "generateIntersection") {
            bool tri = (name == "confirmIntersection");
            if (tri && !args.empty())
                unsupported("RayQuery.confirmIntersection takes no arguments");
            if (!tri && args.size() != 1)
                unsupported("RayQuery.generateIntersection expects (t)");
            llvm::Value* cur = builder.CreateLoad(cursorTy, rqPtr, "rq.cur");
            auto get = [&](const char* f) {
                return builder.CreateExtractValue(cur, {fieldIdx(f)}, f);
            };
            auto set = [&](const char* f, llvm::Value* v) {
                cur = builder.CreateInsertValue(
                    cur, coerceTo(v, ci.fields.at(f).type), {fieldIdx(f)});
            };
            llvm::Value* hitT = tri ? get("candT")
                                    : coerceTo(lowerExpr(args[0].expression), f32);
            set("committed", llvm::ConstantInt::get(i32, tri ? 1 : 2));
            set("committedT", hitT);
            set("committedPrim", get("candPrim"));
            if (tri) {
                set("committedU", get("candU"));
                set("committedV", get("candV"));
                set("committedFront", get("candFront"));
            }
            set("tMax", hitT);   // shrink the ray so later candidates are culled
            builder.CreateStore(cur, rqPtr);
            return llvm::ConstantInt::get(i32, 0);   // void statement
        }
        if (name == "committedDistance" || name == "committedBarycentricU" ||
            name == "committedBarycentricV" || name == "committedPrimitiveIndex") {
            if (!args.empty())
                unsupported("RayQuery." + name + " takes no arguments");
            const char* fld = name == "committedDistance"     ? "committedT"
                            : name == "committedBarycentricU" ? "committedU"
                            : name == "committedBarycentricV" ? "committedV"
                                                              : "committedPrim";
            llvm::Value* cur = builder.CreateLoad(cursorTy, rqPtr, "rq.cur");
            return builder.CreateExtractValue(cur, {fieldIdx(fld)}, "rq.committed");
        }
        if (name == "candidateFrontFace" || name == "committedFrontFace") {
            if (!args.empty())
                unsupported("RayQuery." + name + " takes no arguments");
            const char* fld = (name == "committedFrontFace") ? "committedFront"
                                                             : "candFront";
            llvm::Value* cur = builder.CreateLoad(cursorTy, rqPtr, "rq.cur");
            llvm::Value* f = builder.CreateExtractValue(cur, {fieldIdx(fld)}, "rq.front");
            return builder.CreateICmpNE(
                f, llvm::ConstantInt::get(f->getType(), 0), "rq.frontb");
        }
        unsupported("software RayQuery." + name + "()");
    }

    // RayQuery op dispatch: `rqPtr` is the RayQuery alloca. Lowered to the
    // backend ray-query seam, or to the portable SoftwareRayQuery walk.
    llvm::Value* lowerRayQueryMethod(
            llvm::Value* rqPtr, const std::string& name,
            const std::shared_ptr<MethodCallExpression>& mc) {
        if (target.softwareRayQuery())
            return lowerSoftwareRayQueryMethod(rqPtr, name, mc);
        const auto& args = mc->getParameters();
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        if (name == "initialize") {
            // (AccelerationStructure, rayFlags, cullMask, ox, oy, oz, tMin,
            //  dx, dy, dz, tMax) - origin/direction arrive as component scalars
            // the lowerer assembles into <3 x float> vectors.
            if (args.size() != 11)
                unsupported("RayQuery.initialize expects (AccelerationStructure, "
                            "rayFlags, cullMask, originX, originY, originZ, tMin, "
                            "dirX, dirY, dirZ, tMax)");
            llvm::Value* as = resolveAccelArg(args[0].expression);
            llvm::Value* flags = coerceTo(lowerExpr(args[1].expression), i32);
            llvm::Value* mask  = coerceTo(lowerExpr(args[2].expression), i32);
            llvm::Value* origin = makeVec3(args[3].expression, args[4].expression,
                                           args[5].expression);
            llvm::Value* tMin = toFloat(lowerExpr(args[6].expression));
            llvm::Value* dir = makeVec3(args[7].expression, args[8].expression,
                                        args[9].expression);
            llvm::Value* tMax = toFloat(lowerExpr(args[10].expression));
            target.rayQueryInitialize(builder, mod, rqPtr, as, flags, mask,
                                      origin, tMin, dir, tMax);
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name == "proceed") {
            if (!args.empty()) unsupported("RayQuery.proceed takes no arguments");
            return target.rayQueryProceed(builder, mod, rqPtr);
        }
        if (name == "committedType" || name == "candidateType") {
            if (!args.empty())
                unsupported("RayQuery." + name + " takes no arguments");
            // OpRayQueryGetIntersectionTypeKHR selector: 1 = committed,
            // 0 = candidate.
            llvm::Value* which =
                llvm::ConstantInt::get(i32, name == "committedType" ? 1 : 0);
            return target.rayQueryIntersectionType(builder, mod, rqPtr, which);
        }
        if (name == "candidatePrimitiveIndex" ||
            name == "committedPrimitiveIndex") {
            if (!args.empty())
                unsupported("RayQuery." + name + " takes no arguments");
            llvm::Value* sel = llvm::ConstantInt::get(
                i32, name == "committedPrimitiveIndex" ? 1 : 0);
            return target.rayQueryIntersectionPrimitiveIndex(builder, mod, rqPtr, sel);
        }
        if (name == "candidateDistance" || name == "committedDistance") {
            if (!args.empty())
                unsupported("RayQuery." + name + " takes no arguments");
            llvm::Value* sel = llvm::ConstantInt::get(
                i32, name == "committedDistance" ? 1 : 0);
            return target.rayQueryIntersectionT(builder, mod, rqPtr, sel);
        }
        if (name == "candidateBarycentricU" || name == "candidateBarycentricV" ||
            name == "committedBarycentricU" || name == "committedBarycentricV") {
            if (!args.empty())
                unsupported("RayQuery." + name + " takes no arguments");
            bool committed = (name.rfind("committed", 0) == 0);
            bool wantV = (name.back() == 'V');
            llvm::Value* sel = llvm::ConstantInt::get(i32, committed ? 1 : 0);
            llvm::Value* bary =
                target.rayQueryIntersectionBarycentrics(builder, mod, rqPtr, sel);
            return builder.CreateExtractElement(bary, wantV ? 1u : 0u, "rq.bary");
        }
        if (name == "candidateFrontFace" || name == "committedFrontFace") {
            if (!args.empty())
                unsupported("RayQuery." + name + " takes no arguments");
            llvm::Value* sel = llvm::ConstantInt::get(
                i32, name == "committedFrontFace" ? 1 : 0);
            return target.rayQueryIntersectionFrontFace(builder, mod, rqPtr, sel);
        }
        if (name == "confirmIntersection") {
            if (!args.empty())
                unsupported("RayQuery.confirmIntersection takes no arguments");
            target.rayQueryConfirmIntersection(builder, mod, rqPtr);
            return llvm::ConstantInt::get(i32, 0);   // void statement
        }
        if (name == "generateIntersection") {
            if (args.size() != 1)
                unsupported("RayQuery.generateIntersection expects (t)");
            llvm::Value* tHit = toFloat(lowerExpr(args[0].expression));
            target.rayQueryGenerateIntersection(builder, mod, rqPtr, tHit);
            return llvm::ConstantInt::get(i32, 0);   // void statement
        }
        unsupported("RayQuery." + name + "()");
    }

    // Resolve a `rq.initialize(as, ...)` acceleration-structure argument to its
    // materialized descriptor; like a sampler it must be a bare identifier
    // naming an AccelerationStructure kernel param.
    llvm::Value* resolveAccelArg(const ExpressionPtr& e) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto it = accelHandles.find(id->getTextValue());
            if (it != accelHandles.end()) return it->second;
        }
        unsupported("RayQuery.initialize: first argument must be an "
                    "AccelerationStructure kernel parameter");
    }

    // Infer each Tile<T,R,C> local's SPIR-V Use from its position in the tile
    // multiply-accumulate: accumulator in Group.mac(acc, a, b), then MatrixA and
    // MatrixB. Runs before the tier scan and slot construction, which need it.
    void inferTileUses(const AbstractSyntaxNodePtr& root) {
        std::set<std::string> tileNames;
        std::function<void(const AbstractSyntaxNodePtr&)> collect =
            [&](const AbstractSyntaxNodePtr& node) {
                if (!node) return;
                if (auto lvd =
                        std::dynamic_pointer_cast<LocalVariableDeclaration>(node)) {
                    if (isTileType(lvd->getType())) {
                        for (auto& vd : lvd->getVariableDeclarators())
                            if (vd) tileNames.insert(vd->getIdentifier());
                    }
                }
                node->forEachSubNode(collect);
            };
        collect(root);
        if (tileNames.empty()) return;

        auto assign = [&](const ExpressionPtr& e, uint32_t use) {
            auto id = std::dynamic_pointer_cast<IdentifierExpression>(e);
            if (!id) return;
            const std::string& nm = id->getTextValue();
            if (!tileNames.count(nm)) return;
            tileInferredUse.emplace(nm, use);   // first wins
        };
        std::function<void(const AbstractSyntaxNodePtr&)> walk =
            [&](const AbstractSyntaxNodePtr& node) {
                if (!node) return;
                if (auto mc =
                        std::dynamic_pointer_cast<MethodCallExpression>(node)) {
                    const std::string& mn = mc->getMethodCallName();
                    const auto& ps = mc->getParameters();
                    if (mn == "mac" && ps.size() == 3) {
                        // Group.mac(acc, a, b)
                        assign(ps[0].expression, 2);
                        assign(ps[1].expression, 0);
                        assign(ps[2].expression, 1);
                    } else if (mn == "mma" && ps.size() == 2) {
                        if (auto recvId = macReceiverId(mc)) assign(recvId, 2);
                        assign(ps[0].expression, 0);
                        assign(ps[1].expression, 1);
                    }
                }
                node->forEachSubNode(walk);
            };
        walk(root);
    }

    // The accumulator identifier of a bare `acc.mma(a, b)` written on a Tile.
    // The receiver is children[0]; arguments live in getParameters().
    ExpressionPtr macReceiverId(
            const std::shared_ptr<MethodCallExpression>& mc) {
        if (mc->getChildren().empty()) return nullptr;
        return std::dynamic_pointer_cast<IdentifierExpression>(
            mc->getChildren()[0]);
    }

    /**
     * Can this kernel's portable tiles be DISTRIBUTED across the wave instead of
     * replicated in every work-item? Replication is what makes a software tile
     * cost Rows*Cols per lane in scratch and Rows*Cols*Depth MACs per lane, every
     * lane computing the identical tile.
     *
     * The distributed layout, for a wave of W lanes and a C-column tile, with
     * G = W/C lane groups, lane l owning column c = l%C and group g = l/C:
     *
     *   accumulator / A-operand rows   r = g, g+G, g+2G, ...   (R/G per lane)
     *   B-operand                      B[k][c] for all k       (K per lane)
     *   A-operand storage              linear stride-W         (R*K/W per lane)
     *
     * mma then reads A[g + i*G][k] as a wave shuffle of A_local[i] from lane
     * g*K + k — a UNIFORM element index with a per-lane source, which is exactly
     * what waveShuffleDivergent provides. That identity needs K == C, so this is
     * gated on every portable tile in the kernel being the same square shape.
     *
     * All-or-nothing per kernel, because mma reads three slots and they must
     * share a layout. Any verb beyond splat/load/store/mma disables it rather
     * than silently taking the replicated path for one tile and not another.
     */
    void decideCoopDistribution(
            const std::set<std::pair<uint32_t, uint32_t>>& shapes,
            bool verbsOk, bool needsDistribution, bool anyPortable) {
        coopDistributeW = 0;
        coopLayoutFloor = 0;
        if (!anyPortable || !verbsOk || shapes.size() != 1) return;
        // Distribute when the kernel NEEDS it -- it uses a verb with no
        // replicated lowering (fromWords, or a WaveVector.ofLane epilogue
        // factor), so replication would skip it -- or when explicitly forced on
        // through the opt-in seam. A kernel that CAN replicate stays replicated:
        // the result is identical and it costs no wave shuffles. The env is now a
        // force-on override (tests, and distributing a replicable tile to shed
        // its per-lane scratch), not the gate.
        const char* env = std::getenv("CAJETA_GPU_COOPMATRIX_DIST");
        bool forceOn = env && std::string(env) == "on";
        bool forceOff = env && std::string(env) == "off";
        // "off" is the replicated CONTROL for a target that distributes by
        // default (nvptx, where the replicated tile is the spill the
        // distribution exists to shed): it forces replication so a test can
        // show the scratch is there without distribution and gone with it. A
        // kernel that needs distribution still distributes -- forcing it off
        // would skip the kernel, not replicate it.
        if (forceOff && !needsDistribution) return;
        if (!needsDistribution && !forceOn &&
            !target.distributeReplicablePortableTiles())
            return;
        uint32_t R = shapes.begin()->first, C = shapes.begin()->second;
        if (R == 0 || C == 0 || R != C) return;         // K == C is the identity
        unsigned W = target.distributedCoopMatrixWaveWidth(C);
        if (W == 0) return;
        if (W % C != 0) return;
        uint32_t G = W / C;
        if (G == 0 || R % G != 0) return;
        if ((R * C) % W != 0) return;
        coopDistributeW = W;
        fn->addFnAttr("cajeta.layout-wave", std::to_string(W));
        target.prepareDistributedCoopMatrix(fn, W);
        // ofLane and fromWords hand each lane one column, so they need a lane per column.
        if (target.distributedLayoutAtPipelineBuild())
            coopLayoutFloor = needsDistribution ? C : std::min(8u, C);
    }

    // Decide the cooperative-matrix tier for the KERNEL rather than per tile:
    // walk the body's tile declarations, ask the target for each base tier, and
    // record whether they straddle. Must run before any slot is built.
    void scanCoopMatrixTiers(const AbstractSyntaxNodePtr& root) {
        if (inheritedCoopState) return;   // a fragment-taking helper: the caller's
        bool anyNative = false;
        bool anyPortable = false;
        bool anyEpilogueVerb = false;
        // For the distribute decision: every portable tile's shape, whether the
        // body uses only verbs the distributed layout implements, and whether it
        // uses a verb that has NO replicated lowering (so a portable-tier kernel
        // must distribute or be skipped).
        std::set<std::pair<uint32_t, uint32_t>> portableShapes;
        bool distributableVerbsOnly = true;
        bool needsDistribution = false;
        std::function<void(const AbstractSyntaxNodePtr&)> walk =
            [&](const AbstractSyntaxNodePtr& node) {
                if (!node) return;
                if (auto vmc =
                        std::dynamic_pointer_cast<MethodCallExpression>(node)) {
                    const std::string& mn = vmc->getMethodCallName();
                    if (mn == "scaledAccumInto" || mn == "rank1Accum" ||
                        mn == "scaledAccumInto2" ||
                        mn == "scaledAccumIntoS" ||
                        mn == "scaledAccumInto2S" ||
                        mn == "rank1AccumS" ||
                        mn == "scaledAccumI32")
                        anyEpilogueVerb = true;
                    // `fromWords` and the primary epilogue verbs
                    // (scaledAccumInto / rank1Accum / scaledAccumInto2 /
                    // scaledAccumI32) now have distributed lowerings, so they no
                    // longer disqualify distribution. Only the S-variants, which
                    // the distributed path does not yet emit, still do.
                    if (mn == "scaledAccumIntoS" ||
                        mn == "scaledAccumInto2S" || mn == "rank1AccumS")
                        distributableVerbsOnly = false;
                    // Verbs with no replicated lowering: `fromWords` and a
                    // `WaveVector.ofLane` epilogue factor both need a wave to
                    // distribute a per-lane slice across, so a portable-tier
                    // kernel that uses either MUST take the distributed tile
                    // (else it is skipped). This is what makes distribution the
                    // default on cpu for the k-quant kernels, no env required.
                    if (mn == "fromWords") needsDistribution = true;
                    if (mn == "ofLane" && !vmc->getChildren().empty())
                        if (auto rid =
                                std::dynamic_pointer_cast<IdentifierExpression>(
                                    vmc->getChildren()[0]))
                            if (rid->getTextValue() == "WaveVector")
                                needsDistribution = true;
                }
                if (auto lvd =
                        std::dynamic_pointer_cast<LocalVariableDeclaration>(node)) {
                    CajetaTypePtr dt = lvd->getType();
                    // A fragment array (`CooperativeMatrix<...>[2][4] acc;`) holds
                    // tiles of its element type: unwrap it, or a straddle made of
                    // arrays goes unseen and the mma is refused (CoopStraddleArrayTests).
                    while (auto arr = std::dynamic_pointer_cast<CajetaArray>(dt))
                        dt = arr->getElementType();
                    bool tile = isTileType(dt);
                    if (isCooperativeMatrixType(dt) || tile) {
                        if (auto cm = std::dynamic_pointer_cast<CajetaClass>(dt)) {
                            const auto& ta = cm->getTypeArguments();
                            // CooperativeMatrix<T,R,C,Use> carries Use in the
                            // type; Tile<T,R,C> has it inferred per declarator.
                            if (ta.size() == (tile ? 3u : 4u)) {
                                llvm::Type* el = deviceScalarType(ta[0], ctx);
                                auto r = std::dynamic_pointer_cast<CajetaConstantType>(ta[1]);
                                auto c = std::dynamic_pointer_cast<CajetaConstantType>(ta[2]);
                                auto u = tile ? nullptr
                                    : std::dynamic_pointer_cast<CajetaConstantType>(ta[3]);
                                for (auto& vd : lvd->getVariableDeclarators()) {
                                    if (!vd) continue;
                                    uint32_t useVal;
                                    if (tile) {
                                        auto it = tileInferredUse.find(vd->getIdentifier());
                                        if (it == tileInferredUse.end()) continue;
                                        useVal = it->second;
                                    } else {
                                        if (!u) continue;
                                        useVal = (uint32_t) u->getValue();
                                    }
                                    if (el && r && c) {
                                        auto t = resolveImplTier("COOPMATRIX",
                                            target.coopMatrixTier(
                                                el, (uint32_t) r->getValue(),
                                                (uint32_t) c->getValue(), useVal));
                                        if (t == LoweringTarget::ImplTier::Native)
                                            anyNative = true;
                                        else
                                            anyPortable = true;
                                        portableShapes.insert(
                                            {(uint32_t) r->getValue(),
                                             (uint32_t) c->getValue()});
                                    }
                                }
                            }
                        }
                    }
                }
                node->forEachSubNode(walk);
            };
        walk(root);
        coopStraddleDemote = anyNative && anyPortable;
        decideCoopDistribution(portableShapes, distributableVerbsOnly,
                               needsDistribution,
                               anyPortable || coopStraddleDemote);
        if (anyEpilogueVerb && anyNative &&
            !target.coopMatrixEpilogueSupported()) {
            coopStraddleDemote = true;
            std::string key = std::string("epilogue@") + target.name();
            if (notedCoopTiers.insert(key).second) {
                std::cerr << "note: [mma-epilogue] scaledAccumInto/"
                             "rank1Accum have no native lowering on the "
                          << target.name() << " backend - the kernel's "
                             "cooperative-matrix tiles take the portable "
                             "software tile (the result is identical; the "
                             "epilogue runs in the accumulator's registers "
                             "on backends that support it, e.g. AMD WMMA)."
                          << std::endl;
            }
        }
    }

    // Build a CooperativeMatrix/Tile local's slot from its declared type args,
    // picking the native or the software tier (and honouring a group demotion).
    CoopMatrixSlot buildCoopMatrixSlot(const CajetaTypePtr& declType,
                                       const std::string& nm,
                                       llvm::Value* existing = nullptr) {
        bool tile = isTileType(declType);
        auto cls = std::dynamic_pointer_cast<CajetaClass>(declType);
        size_t wantArgs = tile ? 3 : 4;
        if (!cls || cls->getTypeArguments().size() != wantArgs)
            unsupported(tile ? "Tile requires <T, Rows, Cols>"
                             : "CooperativeMatrix requires <T, Rows, Cols, Use>");
        const auto& targs = cls->getTypeArguments();
        llvm::Type* elem = deviceScalarType(targs[0], ctx);
        if (!elem)
            unsupported((tile ? "Tile" : "CooperativeMatrix")
                        + std::string(" element type must be a numeric primitive"));
        auto rows = std::dynamic_pointer_cast<CajetaConstantType>(targs[1]);
        auto cols = std::dynamic_pointer_cast<CajetaConstantType>(targs[2]);
        if (!rows || !cols)
            unsupported((tile ? "Tile" : "CooperativeMatrix")
                        + std::string(" Rows/Cols must be integer constants"));
        uint32_t useVal;
        if (tile) {
            auto it = tileInferredUse.find(nm);
            if (it == tileInferredUse.end())
                unsupported("Tile '" + nm + "' has no inferred role — every "
                            "Tile must appear in a Group.mac(acc, a, b) so its "
                            "MatrixA / MatrixB / accumulator role is known (§4.1)");
            useVal = it->second;
        } else {
            auto use = std::dynamic_pointer_cast<CajetaConstantType>(targs[3]);
            if (!use)
                unsupported("CooperativeMatrix Use must be an integer constant");
            useVal = (uint32_t) use->getValue();
        }
        CoopMatrixSlot s;
        s.elemType = elem;
        s.elemSigned = typeIsSigned(targs[0]);
        s.rows = (uint32_t) rows->getValue();
        s.cols = (uint32_t) cols->getValue();
        s.use  = useVal;
        auto baseTier = target.coopMatrixTier(elem, s.rows, s.cols, s.use);
        auto tier = resolveImplTier("COOPMATRIX", baseTier);
        bool straddled = false;
        if (coopStraddleDemote && tier == LoweringTarget::ImplTier::Native) {
            tier = LoweringTarget::ImplTier::Portable;
            straddled = true;
        }
        if (tier == LoweringTarget::ImplTier::Portable) {
            s.software = true;
            uint64_t slots = (uint64_t) s.rows * s.cols;
            if (coopDistributeW != 0) {
                s.distributed = true;
                s.waveW = coopDistributeW;
                // B holds one column for every k (K == cols here), the others a
                // 1/W share of the tile. B is the wide one and sets no more than
                // cols elements, so every slot is at most max(cols, R*C/W).
                s.perLane = (s.use == 1)
                    ? s.rows
                    : (uint32_t) (slots / s.waveW);
                if (coopLayoutFloor != 0) {
                    s.runtimeLayout = true;
                    const uint32_t f = coopLayoutFloor;
                    s.perLane = (s.use == 1) ? s.rows * std::max(1u, s.cols / f) : (uint32_t) (slots / f);
                }
                slots = s.perLane;
            }
            s.matrixType = llvm::ArrayType::get(elem, slots);
            if (tileShareW_ != 0 && !s.distributed && !existing) {
                const uint64_t waves = (blockLimit_ + tileShareW_ - 1) / tileShareW_;
                auto* storeTy = llvm::ArrayType::get(elem, waves * slots);
                s.shareW = tileShareW_;
                s.waveStore = new llvm::GlobalVariable(
                    mod, storeTy, /*isConstant=*/false, llvm::GlobalValue::InternalLinkage,
                    llvm::UndefValue::get(storeTy), fn->getName().str() + "_cmtile_" + sanitizeTileName(nm),
                    /*InsertBefore=*/nullptr, llvm::GlobalValue::NotThreadLocal, kSharedAS);
                s.waveStore->setAlignment(llvm::MaybeAlign(64));
                if (s.use == 0)
                    noteSoftwareCoopMatrix(elem, s.rows, s.cols,
                                           baseTier == LoweringTarget::ImplTier::Native && !straddled);
                return s;
            }
            s.alloca = existing ? existing : entryAlloca(s.matrixType, nm);
            // A software tile is the WHOLE Rows*Cols matrix, per work-item, and
            // its indices are loop variables, so it lands in scratch and shows up
            // as a spill. Record the bytes on the function: the spill warning is
            // otherwise read as "this kernel is untuned", and its advice — cut
            // live registers, pin a smaller block — is the wrong remedy here.
            if (!existing)
                noteSoftwareCoopTileBytes(
                    (uint64_t) mod.getDataLayout().getTypeAllocSize(s.matrixType));
            if (s.use == 0 && !existing)
                noteSoftwareCoopMatrix(elem, s.rows, s.cols,
                                       baseTier == LoweringTarget::ImplTier::Native
                                           && !straddled);
        } else {
            s.software = false;
            s.matrixType = target.coopMatrixType(mod, elem, s.rows, s.cols, s.use);
            s.alloca = existing ? existing : entryAlloca(s.matrixType, nm);
            target.prepareNativeCoopMatrix(fn);   // e.g. AMD: mark the kernel wave32
        }
        return s;
    }

    // Running total of software coop-tile bytes per work-item, kept on the
    // function so the backend's spill warning can name the real cause.
    void noteSoftwareCoopTileBytes(uint64_t bytes) {
        uint64_t total = bytes;
        if (fn->hasFnAttribute("cajeta-cooptile-bytes")) {
            llvm::StringRef cur =
                fn->getFnAttribute("cajeta-cooptile-bytes").getValueAsString();
            uint64_t prev = 0;
            if (!cur.getAsInteger(10, prev)) total += prev;
        }
        fn->addFnAttr("cajeta-cooptile-bytes", std::to_string(total));
    }

    // The cajeta dtype name for a device scalar type, for diagnostics.
    std::string deviceScalarName(llvm::Type* t) {
        if (t->isBFloatTy()) return "bfloat16";
        if (t->isHalfTy())   return "float16";
        if (t->isFloatTy())  return "float32";
        if (t->isDoubleTy()) return "float64";
        if (t->isIntegerTy()) return "int" + std::to_string(t->getIntegerBitWidth());
        return "T";
    }

    // Emit a sticky `note:` - a severity below `warning:` - that a
    // CooperativeMatrix took the portable software path on this backend. Worded
    // as a capability statement; emitted once per distinct (dtype, shape).
    void noteSoftwareCoopMatrix(llvm::Type* elem, uint32_t rows, uint32_t cols,
                                bool forced) {
        std::string dt = deviceScalarName(elem);
        std::string key = dt + ":" + std::to_string(rows) + "x" +
                          std::to_string(cols) + "@" + target.name();
        if (target.fallbackRung()) return;
        if (!notedCoopTiers.insert(key).second) return;
        if (forced) {
            std::cerr << "note: [mma-tiering] CooperativeMatrix<" << dt << ","
                      << rows << "," << cols << "> runs on the portable software "
                         "tile-matmul on the " << target.name() << " backend "
                         "because CAJETA_GPU_COOPMATRIX_IMPL=software forced it "
                         "(the backend DOES expose a native cooperative-matrix "
                         "config for " << dt << "; this is the explicit degrade "
                         "override)." << std::endl;
            return;
        }
        std::cerr << "note: [mma-tiering] CooperativeMatrix<" << dt << ","
                  << rows << "," << cols << "> runs on the portable software "
                     "tile-matmul on the " << target.name() << " backend (it "
                     "exposes no native cooperative-matrix config for " << dt
                  << "). The result is identical; it automatically uses the "
                     "hardware matrix cores on backends that do expose the "
                     "config (e.g. bf16 WMMA on AMD)." << std::endl;
    }

    // Emit `for (i32 iv = 0; iv < count; ++iv) body(iv)` for a compile-time
    // bound, so a software coop tile need not unroll Rows*Cols ops. body() is
    // emitted with the builder in the loop body; on return it is at the exit.
    void emitCountedLoop(uint32_t count,
                         const std::function<void(llvm::Value*)>& body) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        // Spike (4A.7): fully unroll the distributed tile's inner loops so the
        // work-item loop is the innermost one LoopVectorize widens. The count is
        // a compile-time constant here (perLane, K), so this is a straight-line
        // expansion; the loop variable becomes a constant, making per-lane
        // state constant-indexed.
        if (distUnrollLoops) {
            for (uint32_t j = 0; j < count; ++j)
                body(llvm::ConstantInt::get(i32, j));
            return;
        }
        llvm::Value* iv = entryAlloca(i32, "cm.iv");
        builder.CreateStore(llvm::ConstantInt::get(i32, 0), iv);
        auto* head = llvm::BasicBlock::Create(ctx, "cm.head", fn);
        auto* bodyBB = llvm::BasicBlock::Create(ctx, "cm.body", fn);
        auto* exit = llvm::BasicBlock::Create(ctx, "cm.exit", fn);
        builder.CreateBr(head);
        builder.SetInsertPoint(head);
        llvm::Value* cur = builder.CreateLoad(i32, iv, "cm.i");
        builder.CreateCondBr(
            builder.CreateICmpULT(cur, llvm::ConstantInt::get(i32, count)),
            bodyBB, exit);
        builder.SetInsertPoint(bodyBB);
        body(cur);
        builder.CreateStore(
            builder.CreateAdd(cur, llvm::ConstantInt::get(i32, 1)), iv);
        builder.CreateBr(head);
        builder.SetInsertPoint(exit);
    }

    // &tile[linIdx] for a software coop slot (a `[N x elem]` array alloca).
    llvm::Value* coopElemPtr(const CoopMatrixSlot& s, llvm::Value* linIdx) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        if (s.waveStore) {
            const uint32_t cells = (uint32_t) llvm::cast<llvm::ArrayType>(s.matrixType)->getNumElements();
            llvm::Value* wave = builder.CreateUDiv(target.threadId(builder, mod, 0),
                                                   llvm::ConstantInt::get(i32, s.shareW), "cm.wave");
            llvm::Value* at = builder.CreateAdd(
                builder.CreateMul(wave, llvm::ConstantInt::get(i32, cells)), linIdx);
            return builder.CreateInBoundsGEP(s.waveStore->getValueType(), s.waveStore,
                                             {llvm::ConstantInt::get(i32, 0), at}, "cm.elt");
        }
        return builder.CreateInBoundsGEP(
            s.matrixType, s.alloca,
            {llvm::ConstantInt::get(i32, 0), linIdx}, "cm.elt");
    }

    // A fragment-array element's name (`acc[1][3]`) as a symbol suffix.
    static std::string sanitizeTileName(std::string nm) {
        for (char& c : nm)
            if (!std::isalnum((unsigned char) c)) c = '_';
        return nm;
    }

    // Is this lane the first of its tile-sharing wave?
    llvm::Value* tileLeader(const CoopMatrixSlot& s) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        return builder.CreateICmpEQ(
            builder.CreateURem(target.threadId(builder, mod, 0), llvm::ConstantInt::get(i32, s.shareW)),
            llvm::ConstantInt::get(i32, 0), "cm.leader");
    }

    // Marks where a leader-run tile verb starts or ends; finishTileVerbs turns the marks into barriers.
    void tileVerbMark(bool begin) {
        auto* fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false);
        builder.CreateCall(mod.getOrInsertFunction(
            begin ? "__cajeta_xpu_tile_verb_begin" : "__cajeta_xpu_tile_verb_end", fnTy));
    }

    // Resolve a Buffer kernel-param identifier to its base + element type, so a
    // software tile can index it per element. Unlike resolveBufferTileArg this
    // returns the base, not a pre-offset pointer.
    bool resolveBufferBase(const ExpressionPtr& e, llvm::Value*& base,
                           llvm::Type*& elemTy) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto bb = bufferBases.find(id->getTextValue());
            if (bb != bufferBases.end()) {
                base = bufferBase(id->getTextValue());
                auto be = bufferElems.find(id->getTextValue());
                elemTy = be != bufferElems.end() ? be->second : nullptr;
                return true;
            }
        }
        return false;
    }

    // Resolve an epilogue-verb Shared argument that may be a SLICE: `arr[expr]`
    // gives the address of element `expr`, so per-wave scale vectors can share
    // one array. A bare identifier still resolves to the array base.
    // PROBE (4A.5.4.C). `WaveVector.ofLane(x)` in argument position: the
    // wave-distributed spelling of a column vector. The kernel lowering
    // dispatches intrinsics on NAME and ARITY and never reads the declared
    // signature, so two same-name same-arity overloads can only be told
    // apart by the argument expression — this is that test.
    bool resolveWaveVectorLane(const ExpressionPtr& e, llvm::Value*& lane) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto it = waveVectorLocals.find(id->getTextValue());
            if (it != waveVectorLocals.end() &&
                it->second.kind == WaveVectorLocal::Lane) {
                lane = it->second.scalar;
                return true;
            }
        }
        auto mc = std::dynamic_pointer_cast<MethodCallExpression>(e);
        if (!mc || mc->getMethodCallName() != "ofLane") return false;
        std::string recv;
        if (!mc->getChildren().empty())
            if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(
                    mc->getChildren()[0]))
                recv = id->getTextValue();
        if (recv != "WaveVector") return false;
        const auto& ps = mc->getParameters();
        if (ps.size() != 1)
            unsupported("WaveVector.ofLane expects one value — this lane's "
                        "element");
        lane = lowerExpr(ps[0].expression);
        return true;
    }

    bool resolveBufferBaseOrSlice(const ExpressionPtr& e,
                                  llvm::Value*& base, llvm::Type*& elemTy) {
        if (resolveBufferBase(e, base, elemTy)) return true;
        if (auto ai = std::dynamic_pointer_cast<ArrayIndexExpression>(e)) {
            llvm::Value* b = nullptr; llvm::Type* et = nullptr;
            if (resolveBufferBase(exprChild(ai, 0), b, et) && et) {
                llvm::Value* idx = coerceTo(
                    lowerExpr(exprChild(ai, 1)),
                    llvm::Type::getInt64Ty(ctx));
                base = target.bufferElementPtr(builder, mod, b, et, idx);
                elemTy = et;
                return true;
            }
        }
        return false;
    }

    // A `WaveVector.<factory>(...)` static call in argument position, or null.
    // The lowering dispatches on the factory NAME (ofSlice/broadcast/ofLane) to
    // pick how the wave supplies the column vector, exactly as it dispatches the
    // verbs themselves.
    std::shared_ptr<MethodCallExpression> waveVectorFactory(
            const ExpressionPtr& e, const char* factory) {
        auto mc = std::dynamic_pointer_cast<MethodCallExpression>(e);
        if (!mc || mc->getMethodCallName() != factory) return nullptr;
        if (mc->getChildren().empty()) return nullptr;
        auto id = std::dynamic_pointer_cast<IdentifierExpression>(
                mc->getChildren()[0]);
        if (!id || id->getTextValue() != "WaveVector") return nullptr;
        return mc;
    }

    // WaveVector.ofSlice(src, base[, stride]) in argument position: the column
    // factors live in a Shared array, column `c` at `src[base + c*stride]`.
    // Returns the pointer to element `base` and the stride (default 1) so the
    // epilogue reads colF[c] = base[c*stride] on every tier — the stride is what
    // lets one panel hold several tiles' factors interleaved.
    bool resolveWaveVectorSlice(const ExpressionPtr& e, llvm::Value*& base,
                                llvm::Type*& elemTy, llvm::Value*& stride) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto it = waveVectorLocals.find(id->getTextValue());
            if (it != waveVectorLocals.end() &&
                it->second.kind == WaveVectorLocal::Slice) {
                base = it->second.base; elemTy = it->second.elemTy;
                stride = it->second.stride;
                return true;
            }
        }
        auto mc = waveVectorFactory(e, "ofSlice");
        if (!mc) return false;
        const auto& ps = mc->getParameters();
        if (ps.size() != 2 && ps.size() != 3)
            unsupported("WaveVector.ofSlice expects (Shared src, base[, stride])");
        llvm::Value* b = nullptr; llvm::Type* et = nullptr;
        if (!resolveBufferBase(ps[0].expression, b, et) || !et)
            unsupported("WaveVector.ofSlice: src must be a Shared<T> vector");
        llvm::Value* idx = coerceTo(lowerExpr(ps[1].expression),
                                    llvm::Type::getInt64Ty(ctx));
        base = target.bufferElementPtr(builder, mod, b, et, idx);
        elemTy = et;
        stride = (ps.size() == 3)
            ? coerceTo(lowerExpr(ps[2].expression), llvm::Type::getInt32Ty(ctx))
            : llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 1);
        return true;
    }

    // WaveVector.broadcast(v): the same column factor for every column. Lowers
    // on every tier (a uniform scalar, no wave op).
    bool resolveWaveVectorBroadcast(const ExpressionPtr& e,
                                    llvm::Value*& scalar) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto it = waveVectorLocals.find(id->getTextValue());
            if (it != waveVectorLocals.end() &&
                it->second.kind == WaveVectorLocal::Broadcast) {
                scalar = it->second.scalar;
                return true;
            }
        }
        auto mc = waveVectorFactory(e, "broadcast");
        if (!mc) return false;
        const auto& ps = mc->getParameters();
        if (ps.size() != 1)
            unsupported("WaveVector.broadcast expects one value");
        scalar = lowerExpr(ps[0].expression);
        return true;
    }

    // CoopStage.panel(dst, src, rowBase, colBase, rows, cols, ld): the
    // workgroup-cooperative global-to-LDS staging copy, every thread striding
    // over the panel. The caller owns the surrounding Barrier.workgroup() calls.
    llvm::Value* lowerCoopStage(const std::string& name,
                                const std::shared_ptr<MethodCallExpression>& mc) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        if (name == "panelTransposed") {
            const auto& ta = mc->getParameters();
            if (ta.size() != 8)
                unsupported("CoopStage.panelTransposed expects (Shared dst, Buffer src, "
                            "rowBase, colBase, rows, cols, ld, pad)");
            llvm::Value* dB = nullptr; llvm::Type* dE = nullptr;
            llvm::Value* sB = nullptr; llvm::Type* sE = nullptr;
            if (!resolveBufferBase(ta[0].expression, dB, dE))
                unsupported("CoopStage.panelTransposed: dst must be a Shared<T> local");
            if (!resolveBufferBase(ta[1].expression, sB, sE))
                unsupported("CoopStage.panelTransposed: src must be a Buffer<T> param");
            llvm::Value* rB = coerceTo(lowerExpr(ta[2].expression), i32);
            llvm::Value* cB = coerceTo(lowerExpr(ta[3].expression), i32);
            llvm::Value* rws = coerceTo(lowerExpr(ta[4].expression), i32);
            llvm::Value* cls = coerceTo(lowerExpr(ta[5].expression), i32);
            llvm::Value* ldv = coerceTo(lowerExpr(ta[6].expression), i32);
            llvm::Value* pdv = coerceTo(lowerExpr(ta[7].expression), i32);
            unsigned eb = sE->getPrimitiveSizeInBits();
            unsigned lanes = eb ? (128u / eb) : 1u;
            if (lanes < 1) lanes = 1;
            llvm::Value* lanesV = llvm::ConstantInt::get(i32, lanes);
            llvm::Value* kpad = builder.CreateAdd(rws, pdv, "bt.kpad");
            llvm::Value* cpr = builder.CreateUDiv(cls, lanesV, "bt.cpr");
            llvm::Value* tot = builder.CreateMul(rws, cpr, "bt.total");
            llvm::Value* tid = coerceTo(varying(target.threadId(builder, mod, 0)), i32);
            llvm::Value* nth = coerceTo(target.workgroupDim(builder, mod, 0), i32);
            llvm::Value* iv = entryAlloca(i32, "bt.e");
            builder.CreateStore(tid, iv);
            auto* h = llvm::BasicBlock::Create(ctx, "bt.head", fn);
            auto* bd = llvm::BasicBlock::Create(ctx, "bt.body", fn);
            auto* ex = llvm::BasicBlock::Create(ctx, "bt.exit", fn);
            builder.CreateBr(h);
            builder.SetInsertPoint(h);
            llvm::Value* e = builder.CreateLoad(i32, iv, "bt.e.cur");
            builder.CreateCondBr(builder.CreateICmpULT(e, tot), bd, ex);
            builder.SetInsertPoint(bd);
            llvm::Value* r = builder.CreateUDiv(e, cpr);
            llvm::Value* cc = builder.CreateMul(builder.CreateURem(e, cpr), lanesV);
            llvm::Value* gIdx = builder.CreateAdd(
                builder.CreateMul(builder.CreateAdd(rB, r), ldv),
                builder.CreateAdd(cB, cc), "bt.gidx");
            llvm::Value* vec = target.vectorLoad(
                builder, mod, sB, sE, lanes, builder.CreateZExt(gIdx, i64));
            for (unsigned i = 0; i < lanes; ++i) {
                llvm::Value* ci = builder.CreateAdd(cc, llvm::ConstantInt::get(i32, i));
                llvm::Value* dIdx = builder.CreateAdd(
                    builder.CreateMul(ci, kpad), r, "bt.didx");
                llvm::Value* dPtr = target.bufferElementPtr(
                    builder, mod, dB, dE, builder.CreateZExt(dIdx, i64));
                llvm::Value* elt = builder.CreateExtractElement(vec, i);
                builder.CreateStore(coerceTo(elt, dE), dPtr);
            }
            builder.CreateStore(builder.CreateAdd(e, nth), iv);
            builder.CreateBr(h);
            builder.SetInsertPoint(ex);
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name != "panel")
            unsupported("CoopStage." + name + "()");
        const auto& args = mc->getParameters();
        if (args.size() != 7)
            unsupported("CoopStage.panel expects (Shared dst, Buffer src, "
                        "rowBase, colBase, rows, cols, ld)");
        llvm::Value* dstBase = nullptr; llvm::Type* dstElem = nullptr;
        llvm::Value* srcBase = nullptr; llvm::Type* srcElem = nullptr;
        if (!resolveBufferBase(args[0].expression, dstBase, dstElem))
            unsupported("CoopStage.panel: dst must be a Shared<T> kernel local");
        if (!resolveBufferBase(args[1].expression, srcBase, srcElem))
            unsupported("CoopStage.panel: src must be a Buffer<T> kernel parameter");
        llvm::Value* rowBase = coerceTo(lowerExpr(args[2].expression), i32);
        llvm::Value* colBase = coerceTo(lowerExpr(args[3].expression), i32);
        llvm::Value* rows    = coerceTo(lowerExpr(args[4].expression), i32);
        llvm::Value* cols    = coerceTo(lowerExpr(args[5].expression), i32);
        llvm::Value* ld      = coerceTo(lowerExpr(args[6].expression), i32);
        llvm::Value* total   = builder.CreateMul(rows, cols, "stage.total");
        llvm::Value* tid  = coerceTo(varying(target.threadId(builder, mod, 0)), i32);
        llvm::Value* nthr = coerceTo(target.workgroupDim(builder, mod, 0), i32);
        llvm::Value* iv = entryAlloca(i32, "stage.e");
        builder.CreateStore(tid, iv);
        auto* head = llvm::BasicBlock::Create(ctx, "stage.head", fn);
        auto* body = llvm::BasicBlock::Create(ctx, "stage.body", fn);
        auto* exit = llvm::BasicBlock::Create(ctx, "stage.exit", fn);
        builder.CreateBr(head);
        builder.SetInsertPoint(head);
        llvm::Value* e = builder.CreateLoad(i32, iv, "stage.e.cur");
        builder.CreateCondBr(builder.CreateICmpULT(e, total), body, exit);
        builder.SetInsertPoint(body);
        llvm::Value* r = builder.CreateUDiv(e, cols);
        llvm::Value* c = builder.CreateURem(e, cols);
        llvm::Value* gIdx = builder.CreateAdd(
            builder.CreateMul(builder.CreateAdd(rowBase, r), ld),
            builder.CreateAdd(colBase, c), "stage.gidx");
        llvm::Value* sPtr = target.bufferElementPtr(
            builder, mod, srcBase, srcElem, builder.CreateZExt(gIdx, i64));
        llvm::Value* val = builder.CreateLoad(srcElem, sPtr, "stage.ld");
        llvm::Value* dIdx = maybeSwizzle(dstBase, builder.CreateZExt(e, i64));
        llvm::Value* dPtr = target.bufferElementPtr(
            builder, mod, dstBase, dstElem, dIdx);
        builder.CreateStore(coerceTo(val, dstElem), dPtr);
        builder.CreateStore(builder.CreateAdd(e, nthr), iv);
        builder.CreateBr(head);
        builder.SetInsertPoint(exit);
        return llvm::ConstantInt::get(i32, 0);
    }

    // A synchronous workgroup-strided global-to-LDS copy whose dst index runs
    // through the tile's swizzle: dst[swizzle(dstOffset+e)] = src[srcOffset+e].
    // Used for AsyncCopy.copy into a Swizzled tile - async cannot permute.
    void emitSwizzledSyncCopy(llvm::Value* dstBase, llvm::Type* dstElem,
                              llvm::Value* dstOffset, llvm::Value* srcBase,
                              llvm::Type* srcElem, llvm::Value* srcOffset,
                              llvm::Value* count) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        llvm::Value* tid  = coerceTo(varying(target.threadId(builder, mod, 0)), i32);
        llvm::Value* nthr = coerceTo(target.workgroupDim(builder, mod, 0), i32);
        llvm::Value* iv = entryAlloca(i32, "swzcopy.e");
        builder.CreateStore(tid, iv);
        auto* head = llvm::BasicBlock::Create(ctx, "swzcopy.head", fn);
        auto* body = llvm::BasicBlock::Create(ctx, "swzcopy.body", fn);
        auto* exit = llvm::BasicBlock::Create(ctx, "swzcopy.exit", fn);
        builder.CreateBr(head);
        builder.SetInsertPoint(head);
        llvm::Value* e = builder.CreateLoad(i32, iv, "swzcopy.e.cur");
        builder.CreateCondBr(builder.CreateICmpULT(e, count), body, exit);
        builder.SetInsertPoint(body);
        llvm::Value* sPtr = target.bufferElementPtr(
            builder, mod, srcBase, srcElem,
            builder.CreateZExt(builder.CreateAdd(srcOffset, e), i64));
        llvm::Value* val = builder.CreateLoad(srcElem, sPtr, "swzcopy.ld");
        llvm::Value* dIdx = maybeSwizzle(
            dstBase, builder.CreateZExt(builder.CreateAdd(dstOffset, e), i64));
        llvm::Value* dPtr =
            target.bufferElementPtr(builder, mod, dstBase, dstElem, dIdx);
        builder.CreateStore(coerceTo(val, dstElem), dPtr);
        builder.CreateStore(builder.CreateAdd(e, nthr), iv);
        builder.CreateBr(head);
        builder.SetInsertPoint(exit);
    }

    // AsyncCopy.copy/commit/wait: async global-to-LDS transfers plus the group
    // commit/wait of an N-stage software prefetch, through the async seams.
    llvm::Value* lowerAsyncCopy(const std::string& name,
                                const std::shared_ptr<MethodCallExpression>& mc) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        const auto& args = mc->getParameters();
        if (name == "commit") {
            if (!args.empty())
                unsupported("AsyncCopy.commit expects no arguments");
            target.asyncCommit(builder, mod);
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name == "wait") {
            if (args.size() != 1)
                unsupported("AsyncCopy.wait expects (groupsInFlight)");
            target.asyncWait(builder, mod,
                             coerceTo(lowerExpr(args[0].expression), i32));
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name != "copy")
            unsupported("AsyncCopy." + name + "()");
        if (args.size() != 5)
            unsupported("AsyncCopy.copy expects (Shared dst, dstOffset, "
                        "Buffer src, srcOffset, count)");
        llvm::Value* dstBase = nullptr; llvm::Type* dstElem = nullptr;
        llvm::Value* srcBase = nullptr; llvm::Type* srcElem = nullptr;
        if (!resolveBufferBase(args[0].expression, dstBase, dstElem))
            unsupported("AsyncCopy.copy: dst must be a Shared<T> kernel local");
        if (!resolveBufferBase(args[2].expression, srcBase, srcElem))
            unsupported("AsyncCopy.copy: src must be a Buffer<T> kernel parameter");
        llvm::Value* dstOffset = coerceTo(lowerExpr(args[1].expression), i32);
        llvm::Value* srcOffset = coerceTo(lowerExpr(args[3].expression), i32);
        llvm::Value* count     = coerceTo(lowerExpr(args[4].expression), i32);
        if (swizzledBaseStride.count(dstBase)) {
            emitSwizzledSyncCopy(dstBase, dstElem, dstOffset,
                                 srcBase, srcElem, srcOffset, count);
            return llvm::ConstantInt::get(i32, 0);
        }
        target.asyncCopy(builder, mod, dstBase, dstElem, dstOffset,
                         srcBase, srcElem, srcOffset, count);
        return llvm::ConstantInt::get(i32, 0);
    }

    // Schedule.barrier/groupBarrier/priority/pipelineOpt instruction-scheduling
    // hints. Every operand is an ImmArg, so a non-constant or out-of-range value
    // is a call-site diagnostic here, not an LLVM verifier crash.
    llvm::Value* lowerSchedule(const std::string& name,
                               const std::shared_ptr<MethodCallExpression>& mc) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        const auto& args = mc->getParameters();
        auto constArg = [&](size_t i, const char* what) -> uint64_t {
            auto* ci = llvm::dyn_cast<llvm::ConstantInt>(
                lowerExpr(args[i].expression));
            if (!ci)
                unsupported("Schedule." + name + ": " + what +
                            " must be a compile-time constant");
            return ci->getZExtValue();
        };
        if (name == "barrier") {
            if (args.size() != 1)
                unsupported("Schedule.barrier expects (mask)");
            target.schedBarrier(builder, mod, (uint32_t) constArg(0, "mask"));
        } else if (name == "groupBarrier") {
            if (args.size() != 3)
                unsupported("Schedule.groupBarrier expects (mask, size, syncId)");
            target.schedGroupBarrier(builder, mod, (uint32_t) constArg(0, "mask"),
                                     (uint32_t) constArg(1, "size"),
                                     (uint32_t) constArg(2, "syncId"));
        } else if (name == "priority") {
            if (args.size() != 1)
                unsupported("Schedule.priority expects (level)");
            uint64_t level = constArg(0, "level");
            if (level > 3)
                unsupported("Schedule.priority: level must be 0..3");
            target.schedPriority(builder, mod, (uint32_t) level);
        } else if (name == "pipelineOpt") {
            if (args.size() != 1)
                unsupported("Schedule.pipelineOpt expects (strategy)");
            uint64_t strategy = constArg(0, "strategy");
            if (strategy > 1)
                unsupported("Schedule.pipelineOpt: unknown strategy (0=GEMM, "
                            "1=MFMA-exp)");
            target.schedPipelineOpt(builder, mod, (uint32_t) strategy);
        } else {
            unsupported("Schedule." + name + "()");
        }
        return llvm::ConstantInt::get(i32, 0);
    }

    // Resolve a CooperativeMatrix.load/store Buffer argument to a device pointer
    // at element `offset` - the base the tile reads or writes Rows*Cols elements
    // from. `offset` selects a sub-tile; 0 is the whole-buffer base.
    llvm::Value* resolveBufferTileArg(const ExpressionPtr& e,
                                      llvm::Value* offset) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto bb = bufferBases.find(id->getTextValue());
            if (bb != bufferBases.end()) {
                auto be = bufferElems.find(id->getTextValue());
                llvm::Type* elemTy = be != bufferElems.end() ? be->second : nullptr;
                llvm::Value* idx = builder.CreateZExtOrTrunc(
                    offset, llvm::Type::getInt64Ty(ctx), "cm.off");
                return target.bufferElementPtr(builder, mod,
                                               bufferBase(id->getTextValue()),
                                               elemTy, idx);
            }
        }
        unsupported("CooperativeMatrix load/store: argument must be a Buffer "
                    "kernel parameter");
    }

    // Resolve a CooperativeMatrix.mma operand (a bare identifier naming a
    // CooperativeMatrix local) to its slot.
    // acc.addScaledPow2(src, e): the source tile, checked against the receiver (spec 2.4).
    CoopMatrixSlot addScaledSource(const CoopMatrixSlot& slot,
                                   const std::vector<MethodCallParameter>& args) {
        if (args.size() != 2)
            unsupported("CooperativeMatrix.addScaledPow2 expects (src, e)");
        CoopMatrixSlot src = resolveCoopMatrixArg(args[0].expression);
        if (src.rows != slot.rows || src.cols != slot.cols)
            unsupported("CooperativeMatrix.addScaledPow2: receiver and src must share Rows/Cols");
        if (slot.use != 2 || src.use != 2)
            unsupported("CooperativeMatrix.addScaledPow2: accumulator tiles (Use=2) only");
        if (!slot.elemType->isFloatTy() || !src.elemType->isFloatTy())
            unsupported("CooperativeMatrix.addScaledPow2: float32 tiles only");
        if (src.software != slot.software || src.distributed != slot.distributed)
            unsupported("CooperativeMatrix.addScaledPow2: src must share the receiver's tier");
        return src;
    }

    // 2^e for addScaledPow2's exponent, which must be a constant in [-126, 127].
    llvm::Value* addScaledFactor(const std::vector<MethodCallParameter>& args, llvm::Type* elem) {
        auto* c = llvm::dyn_cast<llvm::ConstantInt>(lowerExpr(args[1].expression));
        if (!c)
            unsupported("CooperativeMatrix.addScaledPow2: the exponent must be a constant");
        int64_t e = c->getSExtValue();
        if (e < -126 || e > 127)
            unsupported("CooperativeMatrix.addScaledPow2: the exponent must be in [-126, 127]");
        return llvm::ConstantFP::get(elem, std::ldexp(1.0, (int) e));
    }

    CoopMatrixSlot resolveCoopMatrixArg(const ExpressionPtr& e) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto it = coopMatrixSlots.find(id->getTextValue());
            if (it != coopMatrixSlots.end()) return it->second;
        }
        if (std::string key = fragmentSlotName(e); !key.empty())
            return coopMatrixSlots[key];
        unsupported("CooperativeMatrix.mma: operands must be CooperativeMatrix "
                    "kernel locals");
    }

    // A fragment argument to a @Device helper (spec §4.2): the slot pointer
    // of the kernel's fragment `e`, which must have the parameter's declared
    // shape exactly. A mismatch is refused by name: the helper's slot is
    // built from the declared type, so another shape would read the wrong
    // layout silently.
    llvm::Value* fragmentArgFor(const ExpressionPtr& e, const CajetaTypePtr& paramType,
                                const std::string& paramName,
                                const std::string& helper) {
        std::string argText;
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e))
            argText = id->getTextValue();
        else
            argText = fragmentSlotName(e);
        auto it = argText.empty() ? coopMatrixSlots.end() : coopMatrixSlots.find(argText);
        if (it == coopMatrixSlots.end())
            unsupported("@Device helper " + helper + ": the argument for `" + paramName +
                        "` must be a CooperativeMatrix of the kernel");
        const CoopMatrixSlot& s = it->second;
        auto cls = std::dynamic_pointer_cast<CajetaClass>(paramType);
        if (!cls || cls->getTypeArguments().size() != 4)
            unsupported("@Device helper " + helper + ": parameter `" + paramName +
                        "` must be a CooperativeMatrix<T, Rows, Cols, Use>");
        const auto& targs = cls->getTypeArguments();
        llvm::Type* elem = deviceScalarType(targs[0], ctx);
        auto rows = std::dynamic_pointer_cast<CajetaConstantType>(targs[1]);
        auto cols = std::dynamic_pointer_cast<CajetaConstantType>(targs[2]);
        auto use = std::dynamic_pointer_cast<CajetaConstantType>(targs[3]);
        if (!elem || !rows || !cols || !use || elem != s.elemType ||
            (uint32_t) rows->getValue() != s.rows ||
            (uint32_t) cols->getValue() != s.cols ||
            (uint32_t) use->getValue() != s.use)
            unsupported("@Device helper " + helper + ": `" + argText +
                        "` is a CooperativeMatrix<" + deviceScalarName(s.elemType) + "," +
                        std::to_string(s.rows) + "," + std::to_string(s.cols) + "," +
                        std::to_string(s.use) + "> where the parameter `" + paramName +
                        "` is " + paramType->toCanonical());
        // A once-a-wave tile goes in as this wave's copy; the call itself runs on the wave's first lane.
        if (s.waveStore)
            return builder.CreateAddrSpaceCast(
                coopElemPtr(s, llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0)),
                llvm::PointerType::get(ctx, target.allocaAddressSpace()), "cm.wave.tile");
        return s.alloca;
    }

    // The first once-a-wave tile among a helper call's arguments, or null.
    const CoopMatrixSlot* sharedTileArg(const MethodPtr& m, const std::vector<MethodCallParameter>& args) {
        unsigned i = 0;
        for (auto& p : m->getParameterList()) {
            if (!p || p->getName() == "this") continue;
            if (i >= args.size()) break;
            if (isCooperativeMatrixType(p->getType())) {
                std::string text;
                if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(args[i].expression))
                    text = id->getTextValue();
                else
                    text = fragmentSlotName(args[i].expression);
                auto it = text.empty() ? coopMatrixSlots.end() : coopMatrixSlots.find(text);
                if (it != coopMatrixSlots.end() && it->second.waveStore) return &it->second;
            }
            ++i;
        }
        return nullptr;
    }

    // Element `e` of a native fragment, for either shape: NVPTX fragments are
    // structs (extractvalue), AMD's are vectors (extractelement).
    static llvm::Value* nativeFragGet(llvm::IRBuilderBase& b, llvm::Value* agg,
                                      unsigned e) {
        if (llvm::isa<llvm::StructType>(agg->getType()))
            return b.CreateExtractValue(agg, e);
        return b.CreateExtractElement(agg, e);
    }
    static llvm::Value* nativeFragSet(llvm::IRBuilderBase& b, llvm::Value* agg,
                                      llvm::Value* v, unsigned e) {
        if (llvm::isa<llvm::StructType>(agg->getType()))
            return b.CreateInsertValue(agg, v, e);
        return b.CreateInsertElement(agg, v, e);
    }
    // The type a software tile's mma computes a floating-point cell in: the
    // accumulator's own type at f32 and above (f64 stays f64), f32 for the
    // narrow accumulators (f16, bf16), which are widened for the sum and
    // narrowed once at the store (xpu-kernel-adaptor 1.5.4.5).
    static llvm::Type* softwareTileComputeType(llvm::Type* acc) {
        if (acc->isDoubleTy() || acc->isFloatTy()) return acc;
        return llvm::Type::getFloatTy(acc->getContext());
    }
    // The scalar one element of a native fragment holds: null when a position
    // is itself a vector (NVPTX's f16 accumulator packs two halves per word),
    // which has no per-element access.
    static llvm::Type* nativeFragComponent(llvm::Type* t) {
        llvm::Type* c = nullptr;
        if (auto* st = llvm::dyn_cast<llvm::StructType>(t))
            c = st->getNumElements() ? st->getElementType(0) : nullptr;
        else if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(t))
            c = vt->getElementType();
        if (c && c->isVectorTy()) return nullptr;
        return c;
    }

    // The arguments before the first labelled one.
    static size_t positionalArgs(const std::shared_ptr<MethodCallExpression>& mc) {
        const auto& params = mc->getParameters();
        size_t n = 0;
        while (n < params.size() && params[n].label.empty()) ++n;
        return n;
    }

    // `align: A` on a CooperativeMatrix load, store or storeAs (coop-stated-alignment
    // spec §2.1): a trailing labelled argument, a constant power of two from 1 to 16,
    // stating that the tile's address and its pitch in bytes are both multiples of A.
    // 0 when nothing is stated. Any other label, or a bad value, fails the kernel
    // naming the verb and its line.
    uint32_t coopStatedAlignment(const std::string& name,
                                 const std::shared_ptr<MethodCallExpression>& mc) {
        const auto& params = mc->getParameters();
        const std::string where = "CooperativeMatrix." + name + " at line "
            + std::to_string(mc->getSourceLine());
        uint32_t stated = 0;
        for (size_t pi = 0; pi < params.size(); ++pi) {
            std::string lab = params[pi].label;
            while (!lab.empty() && (lab.back() == ':' || lab.back() == ' ')) lab.pop_back();
            if (lab.empty()) continue;
            if (lab != "align" || pi + 1 != params.size())
                unsupported(where + ": the only label a " + name
                            + " takes is a trailing `align:`, not `" + lab + ":`");
            auto* ci = llvm::dyn_cast<llvm::ConstantInt>(lowerExpr(params[pi].expression));
            if (!ci)
                unsupported(where + ": `align:` must be a constant, the bytes the tile's "
                            "address and pitch are promised to be multiples of");
            const uint64_t a = ci->getZExtValue();
            if (a == 0 || a > 16 || (a & (a - 1)) != 0)
                unsupported(where + ": `align: " + std::to_string(a)
                            + "` is not a power of two from 1 to 16");
            stated = (uint32_t) a;
        }
        return stated;
    }

    // A checked build's test of a tile's `align:` (coop-stated-alignment spec §2.3):
    // the tile's address and its pitch in bytes must both be multiples of the
    // statement. A violation is recorded in the fault record and the access skipped,
    // so the launch raises naming the call where a misaligned wmma would have faulted
    // the context. The info word is the line, the stated bytes, 0x80 for a tile and
    // 0x40 when the pitch broke it; the second word is the address or the pitch.
    bool checkingCoopPlacement_ = false;
    llvm::Value* checkedCoopAccess(const std::string& recv, const std::string& name,
                                   const std::shared_ptr<MethodCallExpression>& mc,
                                   uint32_t stated) {
        const auto& args = mc->getParameters();
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        llvm::Value* base = nullptr;
        llvm::Type* bElem = nullptr;
        struct Reset {
            bool& f;
            ~Reset() { f = false; }
        } reset{checkingCoopPlacement_};
        checkingCoopPlacement_ = true;
        if (positionalArgs(mc) != 4 || !resolveBufferBase(args[0].expression, base, bElem)
                || !bElem)
            return lowerCoopMatrixMethod(recv, name, mc);
        const uint64_t eb = mod.getDataLayout().getTypeStoreSize(bElem).getFixedValue();
        llvm::Value* ebv = llvm::ConstantInt::get(i64, eb);
        llvm::Value* addr = builder.CreateAdd(
            builder.CreatePtrToInt(base, i64, "tp.base"),
            builder.CreateMul(coerceTo(lowerExpr(args[1].expression), i64,
                                       exprSigned(args[1].expression)), ebv), "tp.addr");
        llvm::Value* pitch = builder.CreateMul(
            coerceTo(lowerExpr(args[3].expression), i64, exprSigned(args[3].expression)), ebv,
            "tp.pitch");
        llvm::Value* mask = llvm::ConstantInt::get(i64, stated - 1);
        llvm::Value* zero = llvm::ConstantInt::get(i64, 0);
        llvm::Value* bad = builder.CreateICmpNE(
            builder.CreateAnd(builder.CreateOr(addr, pitch), mask), zero, "tp.bad");
        llvm::Function* f = builder.GetInsertBlock()->getParent();
        auto* faultBB = llvm::BasicBlock::Create(ctx, "tp.fault", f);
        auto* okBB = llvm::BasicBlock::Create(ctx, "tp.ok", f);
        auto* joinBB = llvm::BasicBlock::Create(ctx, "tp.join", f);
        builder.CreateCondBr(bad, faultBB, okBB,
                             llvm::MDBuilder(ctx).createBranchWeights(1, 1u << 20));
        builder.SetInsertPoint(faultBB);
        llvm::Value* addrBad =
            builder.CreateICmpNE(builder.CreateAnd(addr, mask), zero, "tp.addrbad");
        const uint64_t line = (uint64_t) std::max(mc->getSourceLine(), 0);
        llvm::Value* info = builder.CreateSelect(
            addrBad, llvm::ConstantInt::get(i64, (line << 8) | 0x80 | stated),
            llvm::ConstantInt::get(i64, (line << 8) | 0xC0 | stated));
        target.recordTileFault(builder, mod, info, builder.CreateSelect(addrBad, addr, pitch));
        builder.CreateBr(joinBB);
        builder.SetInsertPoint(okBB);
        lowerCoopMatrixMethod(recv, name, mc);
        builder.CreateBr(joinBB);
        builder.SetInsertPoint(joinBB);
        return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
    }

    // The U of `acc.storeAs<U>(dst, ...)` (coop-converting-store spec §2.1),
    // after the refusals: the fragment is a float32 accumulator and U is
    // float16, bfloat16 or float32 (a plain store). U is the explicit type
    // argument, or the destination's element type when it was inferred; the
    // two must agree, since the lowering dispatches on the name and never
    // reads the declared signature.
    llvm::Type* storeAsElementType(const CoopMatrixSlot& slot,
                                   const std::shared_ptr<MethodCallExpression>& mc) {
        const std::string shape = "CooperativeMatrix<" + deviceScalarName(slot.elemType) +
                                  "," + std::to_string(slot.rows) + "," +
                                  std::to_string(slot.cols) + "," +
                                  std::to_string(slot.use) + ">";
        const auto& args = mc->getParameters();
        if (positionalArgs(mc) != 4)
            unsupported("CooperativeMatrix.storeAs expects (Buffer, offset, layout, stride)");
        if (slot.use != 2)
            unsupported("CooperativeMatrix.storeAs: a " + shape + " is an operand fragment; "
                        "storeAs narrows a float32 accumulator (Use 2)");
        if (!slot.elemType->isFloatTy())
            unsupported("CooperativeMatrix.storeAs: a " + shape + " is not a float32 "
                        "accumulator; storeAs narrows a float32 accumulator to float16 or "
                        "bfloat16");
        llvm::Type* dstTy = nullptr;
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(args[0].expression)) {
            auto be = bufferElems.find(id->getTextValue());
            if (be != bufferElems.end()) dstTy = be->second;
        }
        const auto& targs = mc->getExplicitMethodTypeArgs();
        if (targs.size() > 1)
            unsupported("CooperativeMatrix.storeAs<U> takes one type argument");
        llvm::Type* u = targs.empty() ? dstTy : deviceScalarType(targs[0], ctx);
        std::string uName = targs.empty() ? (u ? deviceScalarName(u) : std::string("U"))
                                          : targs[0]->toCanonical();
        if (!u || !(u->isHalfTy() || u->isBFloatTy() || u->isFloatTy()))
            unsupported("CooperativeMatrix.storeAs<" + uName + ">: U must be float16 or "
                        "bfloat16 (or float32, which is a plain store)");
        if (dstTy && dstTy != u)
            unsupported("CooperativeMatrix.storeAs<" + uName + ">: the destination holds " +
                        deviceScalarName(dstTy) + ", not " + uName);
        return u;
    }

    // CooperativeMatrix op dispatch: the slot alloca holds the opaque tile.
    // load/splat/mma write it; store/mma read it, through the backend seams.
    llvm::Value* lowerCoopMatrixMethod(
            const std::string& recv, const std::string& name,
            const std::shared_ptr<MethodCallExpression>& mc) {
        const auto& args = mc->getParameters();
        CoopMatrixSlot slot = coopMatrixSlots[recv];
        const uint32_t stated = name == "load" || name == "store" || name == "storeAs"
            ? coopStatedAlignment(name, mc) : 0;
        if (stated > 1 && checkStatements_ && !checkingCoopPlacement_
                && target.checksTilePlacement())
            return checkedCoopAccess(recv, name, mc, stated);
        // storeAs<U> on a tier whose store already converts each element to the
        // buffer's type (the software and distributed tiles), or at the
        // accumulator's own type, IS the store.
        llvm::Type* storeAsTy = name == "storeAs" ? storeAsElementType(slot, mc) : nullptr;
        if (storeAsTy && (slot.software || storeAsTy == slot.elemType))
            return slot.software ? lowerCoopMatrixMethodSoftware(recv, "store", mc)
                                 : lowerCoopMatrixMethod(recv, "store", mc);
        if (slot.software) return lowerCoopMatrixMethodSoftware(recv, name, mc);
        if (storeAsTy && target.coopMatrixElementCount(slot.matrixType) == 0 &&
            target.coopMatrixStagedElements())
            return lowerStagedStoreAs(slot, args, storeAsTy);
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        if (name == "load" || name == "store" || storeAsTy) {
            if (positionalArgs(mc) != 4)
                unsupported("CooperativeMatrix." + name +
                            " expects (Buffer, offset, layout, stride)");
            uint32_t swz = swizzleStrideOfArg(args[0].expression);
            llvm::Value* offset = lowerExpr(args[1].expression);
            llvm::Value* tileBase = nullptr;
            auto bp = blockPadOfArg(args[0].expression, &tileBase);
            LdsBlockPad blk;
            llvm::Value* ptr;
            // A target that does not pad lays the tile out linearly, and its
            // whole-tile loads ignore LdsBlockPad, so the offset goes on the
            // pointer (cajeta-ml-gpu 23.2.3: nvptx and spir-v read every
            // fragment of a padded tile at its base).
            if (bp.first && target.padsBlockPaddedTiles()) {
                ptr = tileBase;
                blk.period = bp.first;
                blk.pad = bp.second;
                blk.baseOffset =
                    builder.CreateZExtOrTrunc(offset, llvm::Type::getInt32Ty(ctx));
            } else {
                ptr = resolveBufferTileArg(args[0].expression, offset);
            }
            llvm::Value* layout = coerceTo(lowerExpr(args[2].expression), i32);
            llvm::Value* stride = coerceTo(lowerExpr(args[3].expression), i32);
            if (name == "load") {
                llvm::Value* v = target.coopMatrixLoad(
                    builder, mod, ptr, layout, stride, slot.matrixType,
                    slot.rows, slot.cols, slot.use, swz, blk, stated);
                builder.CreateStore(v, slot.alloca);
                // Remember what this fragment was loaded as, so the multiply
                // can pair the layouts. `slot` is a COPY, so record through
                // the map. A non-constant layout stays 0: the targets that
                // care already refuse it by name at the load above.
                if (auto* lc = llvm::dyn_cast<llvm::ConstantInt>(layout))
                    coopMatrixSlots[recv].layout =
                        (uint32_t) lc->getZExtValue();
            } else if (storeAsTy) {
                llvm::Value* v = builder.CreateLoad(slot.matrixType, slot.alloca,
                                                    recv + ".val");
                target.coopMatrixStoreAs(builder, mod, ptr, v, storeAsTy, layout, stride,
                                         slot.rows, slot.cols, slot.use, slot.matrixType,
                                         swz, blk, stated);
            } else {
                llvm::Value* v = builder.CreateLoad(slot.matrixType, slot.alloca,
                                                    recv + ".val");
                target.coopMatrixStore(builder, mod, ptr, v, layout, stride,
                                       slot.rows, slot.cols, slot.use, swz, blk, stated);
            }
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name == "splat") {
            if (args.size() != 1)
                unsupported("CooperativeMatrix.splat expects (value)");
            llvm::Value* val = lowerExpr(args[0].expression);
            llvm::Value* v =
                target.coopMatrixSplat(builder, mod, val, slot.matrixType);
            builder.CreateStore(v, slot.alloca);
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name == "addScaledPow2") {
            CoopMatrixSlot src = addScaledSource(slot, args);
            llvm::Value* s = addScaledFactor(args, slot.elemType);
            llvm::Value* accV = builder.CreateLoad(slot.matrixType, slot.alloca, recv + ".val");
            llvm::Value* srcV = builder.CreateLoad(src.matrixType, src.alloca, "as.src");
            builder.CreateStore(target.coopMatrixAddScaled(builder, mod, accV, srcV, s),
                                slot.alloca);
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name == "elements" || name == "get" || name == "set" ||
            name == "row" || name == "col") {
            // Per-element access with the lane-to-element map (spec §4.1).
            // The count is the fragment's arity and the cell is the backend's
            // measured map; a shape without one is refused by name, so no
            // kernel ever reads a guessed (row, col).
            const unsigned n = target.coopMatrixElementCount(slot.matrixType);
            auto noMap = [&]() {
                unsupported("CooperativeMatrix." + name + ": the " +
                            std::string(target.name()) + " fragment of this " +
                            std::to_string(slot.rows) + "x" +
                            std::to_string(slot.cols) +
                            (slot.use == 2 ? " accumulator" : " operand") +
                            " tile has no established lane-to-element map; "
                            "stage the tile through Shared<T> with store and "
                            "read its elements there");
            };
            if (n == 0 && target.coopMatrixStagedElements() && !slot.software)
                return lowerStagedElement(name, args, slot, recv);
            if (n == 0) noMap();
            if (name == "elements") {
                if (!args.empty())
                    unsupported("CooperativeMatrix.elements takes no arguments");
                return llvm::ConstantInt::get(i32, n);
            }
            if (args.empty())
                unsupported("CooperativeMatrix." + name + " expects (i, ...)");
            llvm::Value* e = coerceTo(lowerExpr(args[0].expression), i32, false);
            llvm::Value* row = nullptr;
            llvm::Value* col = nullptr;
            if (!target.coopMatrixElementCell(builder, mod, e, slot.rows, slot.cols,
                                              slot.use, slot.matrixType, row, col))
                noMap();
            if (name == "row") return row;
            if (name == "col") return col;
            llvm::Type* compTy = nativeFragComponent(slot.matrixType);
            if (compTy != slot.elemType) noMap();
            llvm::Value* frag =
                builder.CreateLoad(slot.matrixType, slot.alloca, recv + ".val");
            // `e` is a loop counter as often as a constant, and a struct
            // fragment cannot be indexed dynamically: a select chain over the
            // constant positions folds to the one extract once the loop over
            // `elements()` unrolls, which a constant trip count of 8 does.
            if (name == "get") {
                if (args.size() != 1)
                    unsupported("CooperativeMatrix.get expects (i)");
                llvm::Value* out = nativeFragGet(builder, frag, 0);
                for (unsigned k = 1; k < n; ++k)
                    out = builder.CreateSelect(
                        builder.CreateICmpEQ(e, llvm::ConstantInt::get(i32, k)),
                        nativeFragGet(builder, frag, k), out, "cm.get");
                return out;
            }
            if (args.size() != 2)
                unsupported("CooperativeMatrix.set expects (i, value)");
            llvm::Value* v = coerceTo(lowerExpr(args[1].expression), compTy,
                                      slot.elemSigned);
            for (unsigned k = 0; k < n; ++k) {
                llvm::Value* nv = builder.CreateSelect(
                    builder.CreateICmpEQ(e, llvm::ConstantInt::get(i32, k)), v,
                    nativeFragGet(builder, frag, k), "cm.set");
                frag = nativeFragSet(builder, frag, nv, k);
            }
            builder.CreateStore(frag, slot.alloca);
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name == "fromWords") {
            if (args.size() != 4)
                unsupported("CooperativeMatrix.fromWords expects "
                            "(w0, w1, w2, w3)");
            if (!target.coopMatrixFromWordsSupported())
                unsupported("CooperativeMatrix.fromWords: lane L supplies "
                            "the tile's row/column L mod 16, and the " +
                            std::string(target.name()) + " backend has no "
                            "lowering that distributes those slices into a "
                            "fragment. Stage the widened bytes in Shared<T> "
                            "and `load` them on this backend");
            if (slot.use == 2)
                unsupported("CooperativeMatrix.fromWords: an A or B "
                            "operand tile, not an accumulator");
            // The shape check belongs to the backends that build the
            // fragment straight from these words; one that redistributes
            // them has a fragment of its own shape and must not be held to
            // AMD's <4 x i32>.
            if (target.coopMatrixFromWordsIsLaneFragment()) {
                auto* vt =
                    llvm::dyn_cast<llvm::FixedVectorType>(slot.matrixType);
                if (!vt || vt->getNumElements() != 4 ||
                    !vt->getElementType()->isIntegerTy(32))
                    unsupported("CooperativeMatrix.fromWords: only the 16x16 "
                                "int8 operand fragment (<4 x i32> per lane)");
            }
            llvm::Value* w[4];
            for (unsigned k = 0; k < 4; ++k)
                w[k] = coerceTo(lowerExpr(args[k].expression), i32);
            if (target.coopMatrixStagedElements()) {
                stagedFromWords(slot, w);
                return llvm::ConstantInt::get(i32, 0);
            }
            llvm::Value* frag = target.coopMatrixFromWords(
                builder, mod, w, slot.matrixType, slot.rows, slot.cols,
                slot.use);
            builder.CreateStore(frag, slot.alloca);
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name == "mma") {
            if (args.size() != 2)
                unsupported("CooperativeMatrix.mma expects (a, b)");
            CoopMatrixSlot a = resolveCoopMatrixArg(args[0].expression);
            CoopMatrixSlot b = resolveCoopMatrixArg(args[1].expression);
            if (a.software || b.software)
                unsupported("CooperativeMatrix.mma: a native accumulator cannot "
                            "consume software-tier operands Ã¢ÂÂ give all three "
                            "tiles the same dtype tier");
            llvm::Value* aVal = builder.CreateLoad(a.matrixType, a.alloca, "cm.a");
            llvm::Value* bVal = builder.CreateLoad(b.matrixType, b.alloca, "cm.b");
            llvm::Value* cVal =
                builder.CreateLoad(slot.matrixType, slot.alloca, "cm.c");
            // SPV_KHR_cooperative_matrix signedness mask: A=0x1 B=0x2 C=0x4
            // Result=0x8. SPIR-V integer types are SIGNLESS - omitting these
            // executes signed int8 as unsigned (-1 reads as 255).
            uint32_t signFlags = 0;
            if (a.elemSigned) signFlags |= 0x1u;
            if (b.elemSigned) signFlags |= 0x2u;
            if (slot.elemSigned) signFlags |= 0x4u | 0x8u;
            llvm::Value* v = target.coopMatrixMulAdd(builder, mod, aVal, bVal,
                                                     cVal, slot.matrixType,
                                                     signFlags, a.layout,
                                                     b.layout);
            builder.CreateStore(v, slot.alloca);
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name == "scaledAccumI32") {
            if (args.size() != 2)
                unsupported("CooperativeMatrix.scaledAccumI32 expects "
                            "(iacc, colS)");
            if (!target.coopMatrixEpilogueSupported())
                unsupported("CooperativeMatrix.scaledAccumI32: no native "
                            "epilogue lowering on this backend (tier scan "
                            "should have demoted)");
            CoopMatrixSlot iacc = resolveCoopMatrixArg(args[0].expression);
            if (iacc.software)
                unsupported("CooperativeMatrix.scaledAccumI32: iacc must "
                            "share the receiver's (native) tier");
            if (iacc.rows != slot.rows || iacc.cols != slot.cols)
                unsupported("CooperativeMatrix.scaledAccumI32: receiver and "
                            "iacc must share Rows/Cols");
            if (slot.use != 2 || iacc.use != 2)
                unsupported("CooperativeMatrix.scaledAccumI32: accumulator "
                            "tiles (Use=2) only");
            if (!slot.elemType->isIntegerTy(32) ||
                !iacc.elemType->isIntegerTy(32))
                unsupported("CooperativeMatrix.scaledAccumI32: both the "
                            "receiver and iacc must be int32 accumulators");
            // The column factor is a raw per-lane int32, or a WaveVector:
            // ofSlice reads it from a Shared int32 panel at colSPtr[c*stride];
            // broadcast/ofLane are per-lane scalars the backend distributes.
            llvm::Value* colS = nullptr;
            llvm::Value* colSPtr = nullptr; llvm::Type* colSETy = nullptr;
            llvm::Value* colSStride = nullptr;
            {
                llvm::Value* lane = nullptr; llvm::Value* bcast = nullptr;
                if (resolveWaveVectorSlice(args[1].expression, colSPtr, colSETy,
                                           colSStride)) {
                    // pointer form
                } else if (resolveWaveVectorBroadcast(args[1].expression, bcast)) {
                    colS = coerceTo(bcast, i32, true);
                } else if (resolveWaveVectorLane(args[1].expression, lane)) {
                    colS = coerceTo(lane, i32, true);
                } else {
                    colS = coerceTo(lowerExpr(args[1].expression), i32,
                                    exprSigned(args[1].expression));
                }
            }
            const bool staged = target.coopMatrixStagedElements();
            llvm::Value* accVal = staged ? stagedLanes(slot)
                : builder.CreateLoad(slot.matrixType, slot.alloca, recv + ".val");
            llvm::Value* iaccVal = staged ? stagedLanes(iacc)
                : builder.CreateLoad(iacc.matrixType, iacc.alloca, "epi.iacc");
            llvm::Value* v = target.coopMatrixScaledAccumI32(
                builder, mod, accVal, iaccVal, colS, colSPtr, colSETy,
                colSStride);
            if (staged) stagedStoreLanes(iacc, v);
            else builder.CreateStore(v, iacc.alloca);
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name == "scaledAccumInto" || name == "rank1Accum" ||
            name == "scaledAccumInto2") {
            const bool scaled = (name != "rank1Accum");
            const bool dual = (name == "scaledAccumInto2");
            const size_t want = dual ? 5 : (scaled ? 3 : 2);
            if (args.size() != want)
                unsupported(std::string("CooperativeMatrix.") + name +
                            (dual ? " expects (facc, rowF, colF, rowG, colG)"
                                  : (scaled ? " expects (facc, rowF, colF)"
                                            : " expects (rowF, colF)")));
            if (!target.coopMatrixEpilogueSupported())
                unsupported(std::string("CooperativeMatrix.") + name +
                            ": no native epilogue lowering on this backend "
                            "(tier scan should have demoted)");
            CoopMatrixSlot facc = slot;
            if (scaled) {
                facc = resolveCoopMatrixArg(args[0].expression);
                if (facc.software)
                    unsupported("CooperativeMatrix.scaledAccumInto: facc "
                                "must share the receiver's (native) tier");
                if (facc.rows != slot.rows || facc.cols != slot.cols)
                    unsupported("CooperativeMatrix.scaledAccumInto: "
                                "receiver and facc must share Rows/Cols");
            }
            if (slot.use != 2 || facc.use != 2)
                unsupported(std::string("CooperativeMatrix.") + name +
                            ": accumulator tiles (Use=2) only");
            if (!facc.elemType->isFloatTy())
                unsupported(std::string("CooperativeMatrix.") + name +
                            ": the target accumulator must be float32");
            llvm::Value* rB = nullptr; llvm::Type* rE = nullptr;
            llvm::Value* cB = nullptr; llvm::Type* cE = nullptr;
            llvm::Value* gB = nullptr; llvm::Type* gE = nullptr;
            llvm::Value* hB = nullptr; llvm::Type* hE = nullptr;
            llvm::Value* cS = nullptr; llvm::Value* gS = nullptr;
            llvm::Value* cStride = nullptr; llvm::Value* hStride = nullptr;
            const size_t ri = scaled ? 1 : 0;
            if (!resolveBufferBaseOrSlice(args[ri].expression, rB, rE))
                unsupported(std::string("CooperativeMatrix.") + name +
                            ": rowF must be a Shared<float32> vector "
                            "(or a slice of one)");
            // Resolve one column argument into EITHER a vector view (vB, vE,
            // vStride — WaveVector.ofSlice or a plain Shared vector/slice) OR a
            // per-column scalar (vScalar — WaveVector.broadcast, ofLane, or a
            // legacy S-form's raw value). The scalar rides colFScalar, which
            // each backend distributes by column; the vector rides colFPtr with
            // its stride.
            auto oneCol = [&](size_t at, llvm::Value*& vB, llvm::Type*& vE,
                              llvm::Value*& vStride, llvm::Value*& vScalar) {
                llvm::Value* lane = nullptr;
                if (resolveWaveVectorSlice(args[at].expression, vB, vE, vStride))
                    return;
                if (resolveWaveVectorBroadcast(args[at].expression, vScalar)) {
                    vScalar = toFloat(vScalar);
                    return;
                }
                if (resolveWaveVectorLane(args[at].expression, lane)) {
                    vScalar = toFloat(lane);
                    return;
                }
                if (!resolveBufferBaseOrSlice(args[at].expression, vB, vE))
                    unsupported(std::string("CooperativeMatrix.") + name +
                                ": colF must be a Shared<float32> vector, a "
                                "WaveVector, or a slice of one");
            };
            oneCol(ri + 1, cB, cE, cStride, cS);
            if (dual) {
                if (!resolveBufferBaseOrSlice(args[ri + 2].expression, gB, gE))
                    unsupported(std::string("CooperativeMatrix.") + name +
                                ": rowG must be a Shared<float32> vector "
                                "(or a slice of one)");
                oneCol(ri + 3, hB, hE, hStride, gS);
            }
            const bool staged = target.coopMatrixStagedElements();
            llvm::Value* accVal = nullptr;
            if (scaled)
                accVal = staged ? stagedLanes(slot)
                    : builder.CreateLoad(slot.matrixType, slot.alloca, recv + ".val");
            llvm::Value* faccVal = staged ? stagedLanes(facc)
                : builder.CreateLoad(facc.matrixType, facc.alloca, "epi.facc");
            llvm::Value* v = target.coopMatrixEpilogueAccum(
                builder, mod, accVal, faccVal, rB, rE, cB,
                cE ? cE : rE, gB, hB, cS, gS, cStride, hStride);
            if (staged) stagedStoreLanes(facc, v);
            else builder.CreateStore(v, facc.alloca);
            return llvm::ConstantInt::get(i32, 0);
        }
        unsupported("CooperativeMatrix." + name + "()");
    }

    // ---- distributed software tile -------------------------------------- //
    // The lane's own identity, as the layout uses it: c = lane % cols is the
    // column this lane owns, g = lane / cols is its group among G = W/cols.
    struct LaneId { llvm::Value* lane; llvm::Value* c; llvm::Value* g; };
    LaneId distLane(const CoopMatrixSlot& s) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Value* lane = varying(target.waveLaneId(builder, mod));
        llvm::Value* cols = llvm::ConstantInt::get(i32, s.cols);
        return { lane, builder.CreateURem(lane, cols),
                 builder.CreateUDiv(lane, cols) };
    }

    // The (row, col) this lane's element `i` carries, for an accumulator or an
    // A-operand held row-blocked: row = g + i*G, col = c.
    void distRowCol(const CoopMatrixSlot& s, const LaneId& id, llvm::Value* i,
                    llvm::Value*& r, llvm::Value*& c) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        uint32_t G = s.waveW / s.cols;
        r = builder.CreateAdd(id.g,
                              builder.CreateMul(i, llvm::ConstantInt::get(i32, G)));
        c = id.c;
    }

    llvm::Value* distElemPtr(const CoopMatrixSlot& s, llvm::Value* i) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        return builder.CreateGEP(s.matrixType, s.alloca,
                                 {llvm::ConstantInt::get(i32, 0), i}, "cm.dist");
    }

    // One epilogue column factor for a distributed tile, at THIS lane's column
    // `c`. The lane owns the column, so the three WaveVector forms all resolve
    // locally: ofSlice reads the Shared panel at c*stride, broadcast is a uniform
    // scalar, and ofLane -- native-only in the replicated tile because it had no
    // wave to distribute a per-lane value across -- is simply this lane's own
    // value, since here the lane IS the column. A plain Shared vector/slice reads
    // colF[c]. `toFp` sitofp's an integer factor for the float epilogue; the int
    // epilogue (scaledAccumI32) keeps it i32.
    llvm::Value* distColFactor(const ExpressionPtr& e, llvm::Value* c,
                               bool toFp) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        llvm::Value* vB = nullptr; llvm::Type* vE = nullptr;
        llvm::Value* vStride = nullptr; llvm::Value* scalar = nullptr;
        llvm::Value* lane = nullptr;
        auto asWanted = [&](llvm::Value* v) {
            return toFp ? toFloat(v) : coerceTo(v, i32, true);
        };
        if (resolveWaveVectorSlice(e, vB, vE, vStride)) {
            llvm::Value* idx = vStride ? builder.CreateMul(c, vStride) : c;
            return asWanted(builder.CreateLoad(
                vE, target.bufferElementPtr(builder, mod, vB, vE,
                                            builder.CreateZExt(idx, i64)),
                "epi.cf"));
        }
        if (resolveWaveVectorBroadcast(e, scalar)) return asWanted(scalar);
        if (resolveWaveVectorLane(e, lane)) return asWanted(lane);
        if (resolveBufferBaseOrSlice(e, vB, vE))
            return asWanted(builder.CreateLoad(
                vE, target.bufferElementPtr(builder, mod, vB, vE,
                                            builder.CreateZExt(c, i64)),
                "epi.cf"));
        unsupported("CooperativeMatrix epilogue: the column factor must be a "
                    "WaveVector (ofSlice / broadcast / ofLane) or a Shared<T> "
                    "vector");
        return nullptr;
    }

    // One element's buffer index under `layout` (0 row-major, 1 column-major).
    llvm::Value* distBufIdx(llvm::Value* r, llvm::Value* c, llvm::Value* layout,
                            llvm::Value* stride, llvm::Value* offset) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Value* rm = builder.CreateAdd(builder.CreateMul(r, stride), c);
        llvm::Value* cm = builder.CreateAdd(builder.CreateMul(c, stride), r);
        llvm::Value* sel = builder.CreateSelect(
            builder.CreateICmpEQ(layout, llvm::ConstantInt::get(i32, 0)), rm, cm);
        return builder.CreateAdd(offset, sel);
    }

    // ---- distributed tile, width set at pipeline build ("$pt") ---------- //
    // A lane's place in a layout of L lanes: `lane` within its L-lane segment of the subgroup, `seg` that segment's
    // first lane, c = lane % cols and g = lane / cols, G lanes a column or cpl columns a lane, and `own` for the
    // first segment of each 32-thread wave, the one whose cells the kernel sees.
    struct PtLane { llvm::Value *L, *lane, *seg, *c, *g, *G, *cpl, *own; };

    llvm::Value* ptLayoutWidth() {
        if (!coopLayoutV) {
            llvm::BasicBlock& entry = fn->getEntryBlock();
            llvm::IRBuilder<> eb(&entry, entry.getFirstInsertionPt());
            coopLayoutV = target.distributedLayoutWidth(eb, mod, coopLayoutFloor);
        }
        return coopLayoutV;
    }

    llvm::Value* ptFlatThread() {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        auto asI32 = [&](llvm::Value* x) { return builder.CreateZExtOrTrunc(x, i32); };
        llvm::Value* dx = asI32(groupDim(0));
        llvm::Value* dy = asI32(groupDim(1));
        return builder.CreateAdd(
            asI32(varying(target.threadId(builder, mod, 0))),
            builder.CreateMul(builder.CreateAdd(
                asI32(varying(target.threadId(builder, mod, 1))),
                builder.CreateMul(asI32(varying(target.threadId(builder, mod, 2))), dy)), dx),
            "pt.flat");
    }

    // The uniform part of the layout: L, G and cpl.
    PtLane ptGeometry(const CoopMatrixSlot& s) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        auto k = [&](uint32_t v) { return llvm::ConstantInt::get(i32, v); };
        PtLane id{};
        id.L = ptLayoutWidth();
        llvm::Value* wide = builder.CreateICmpUGE(id.L, k(s.cols));
        id.G = builder.CreateSelect(wide, builder.CreateUDiv(id.L, k(s.cols)), k(1), "pt.G");
        id.cpl = builder.CreateSelect(wide, k(1), builder.CreateUDiv(k(s.cols), id.L), "pt.cpl");
        return id;
    }

    PtLane ptLane(const CoopMatrixSlot& s) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        auto k = [&](uint32_t v) { return llvm::ConstantInt::get(i32, v); };
        PtLane id = ptGeometry(s);
        llvm::Value* raw = builder.CreateZExtOrTrunc(varying(target.waveLaneId(builder, mod)), i32);
        id.lane = builder.CreateAnd(raw, builder.CreateSub(id.L, k(1)), "pt.lane");
        id.seg = builder.CreateSub(raw, id.lane, "pt.seg");
        id.c = builder.CreateURem(id.lane, k(s.cols));
        id.g = builder.CreateUDiv(id.lane, k(s.cols));
        id.own = builder.CreateICmpULT(builder.CreateAnd(ptFlatThread(), k(31)), id.L, "pt.own");
        return id;
    }

    // The cells this lane holds of `s`: a K x cpl column slice for B, R*C/L for A and the accumulator.
    llvm::Value* ptPerLane(const CoopMatrixSlot& s, const PtLane& id) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        if (s.use == 1) return builder.CreateMul(llvm::ConstantInt::get(i32, s.rows), id.cpl, "pt.n");
        return builder.CreateUDiv(llvm::ConstantInt::get(i32, s.rows * s.cols), id.L, "pt.n");
    }

    // The (row, col) of element `i`: A strides L cells, B holds column c + j*L for every k, the accumulator
    // holds rows g + rr*G of those columns.
    void ptRowCol(const CoopMatrixSlot& s, const PtLane& id, llvm::Value* i, llvm::Value*& r, llvm::Value*& c) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Value* kc = llvm::ConstantInt::get(i32, s.cols);
        if (s.use == 0) {
            llvm::Value* lin = builder.CreateAdd(builder.CreateMul(i, id.L), id.lane);
            r = builder.CreateUDiv(lin, kc);
            c = builder.CreateURem(lin, kc);
            return;
        }
        llvm::Value* q = builder.CreateUDiv(i, id.cpl);
        llvm::Value* j = builder.CreateURem(i, id.cpl);
        c = builder.CreateAdd(id.c, builder.CreateMul(j, id.L));
        r = s.use == 1 ? q : builder.CreateAdd(id.g, builder.CreateMul(q, id.G));
    }

    void emitCountedLoopV(llvm::Value* count, const std::function<void(llvm::Value*)>& body) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Value* iv = entryAlloca(i32, "pt.iv");
        builder.CreateStore(llvm::ConstantInt::get(i32, 0), iv);
        auto* head = llvm::BasicBlock::Create(ctx, "pt.head", fn);
        auto* bodyBB = llvm::BasicBlock::Create(ctx, "pt.body", fn);
        auto* exit = llvm::BasicBlock::Create(ctx, "pt.exit", fn);
        builder.CreateBr(head);
        builder.SetInsertPoint(head);
        llvm::Value* cur = builder.CreateLoad(i32, iv, "pt.i");
        builder.CreateCondBr(builder.CreateICmpULT(cur, count), bodyBB, exit);
        builder.SetInsertPoint(bodyBB);
        body(cur);
        builder.CreateStore(builder.CreateAdd(cur, llvm::ConstantInt::get(i32, 1)), iv);
        builder.CreateBr(head);
        builder.SetInsertPoint(exit);
    }

    // A workgroup barrier when the layout is narrower than 32 lanes (a condition uniform across the workgroup).
    void ptNarrowBarrier(const PtLane& id) {
        auto* doBB = llvm::BasicBlock::Create(ctx, "pt.narrow", fn);
        auto* after = llvm::BasicBlock::Create(ctx, "pt.narrow.after", fn);
        builder.CreateCondBr(builder.CreateICmpULT(id.L, llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 32)),
                             doBB, after);
        builder.SetInsertPoint(doBB);
        target.workgroupBarrier(builder, mod);
        builder.CreateBr(after);
        builder.SetInsertPoint(after);
    }

    // Runs `body` on the lanes of the owning segment only.
    void ptOwnerOnly(const PtLane& id, const std::function<void()>& body) {
        auto* doBB = llvm::BasicBlock::Create(ctx, "pt.owner", fn);
        auto* after = llvm::BasicBlock::Create(ctx, "pt.after", fn);
        builder.CreateCondBr(id.own, doBB, after);
        builder.SetInsertPoint(doBB);
        body();
        builder.CreateBr(after);
        builder.SetInsertPoint(after);
    }

    /** The distributed verbs over a layout width set at pipeline build; false for a verb it does not lower. Below 32
     *  lanes a tile store into Shared is fenced by workgroup barriers on both sides. mma reads
     *  A[row][k] at element i of lane g*K + k at 16 lanes or more, else element (rr*K + k) / L of lane (rr*K + k) % L;
     *  both forms are emitted and the build-time width leaves one. */
    bool lowerCoopMatrixDistributedAtBuild(const CoopMatrixSlot& slot, const std::string& name,
                                           const std::shared_ptr<MethodCallExpression>& mc, llvm::Value*& result) {
        const auto& args = mc->getParameters();
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        llvm::Type* elem = slot.elemType;
        const uint32_t K = slot.rows;
        result = llvm::ConstantInt::get(i32, 0);
        const bool laneFree = name == "splat" || name == "addScaledPow2" || name == "get" || name == "set";
        PtLane id = laneFree ? ptGeometry(slot) : ptLane(slot);
        llvm::Value* n = ptPerLane(slot, id);

        if (name == "splat") {
            if (args.size() != 1) unsupported("CooperativeMatrix.splat expects (value)");
            llvm::Value* val = coerceTo(lowerExpr(args[0].expression), elem);
            emitCountedLoopV(n, [&](llvm::Value* i) { builder.CreateStore(val, distElemPtr(slot, i)); });
            return true;
        }
        if (name == "addScaledPow2") {
            CoopMatrixSlot src = addScaledSource(slot, args);
            llvm::Value* sc = addScaledFactor(args, elem);
            llvm::IRBuilderBase::FastMathFlagGuard guard(builder);
            builder.setFastMathFlags(llvm::FastMathFlags());
            emitCountedLoopV(n, [&](llvm::Value* i) {
                llvm::Value* a = builder.CreateLoad(elem, distElemPtr(slot, i), "as.a");
                llvm::Value* x = builder.CreateLoad(elem, distElemPtr(src, i), "as.x");
                builder.CreateStore(builder.CreateFAdd(a, builder.CreateFMul(sc, x, "as.m"), "as"),
                                    distElemPtr(slot, i));
            });
            return true;
        }
        if (name == "elements" || name == "get" || name == "set" || name == "row" || name == "col") {
            if (name == "elements") {
                if (!args.empty()) unsupported("CooperativeMatrix.elements takes no arguments");
                result = builder.CreateSelect(id.own, n, llvm::ConstantInt::get(i32, 0), "pt.elements");
                return true;
            }
            if (args.empty()) unsupported("CooperativeMatrix." + name + " expects (i, ...)");
            llvm::Value* i = coerceTo(lowerExpr(args[0].expression), i32, false);
            if (name == "get") {
                if (args.size() != 1) unsupported("CooperativeMatrix.get expects (i)");
                result = builder.CreateLoad(elem, distElemPtr(slot, i), "cm.get");
                return true;
            }
            if (name == "set") {
                if (args.size() != 2) unsupported("CooperativeMatrix.set expects (i, value)");
                builder.CreateStore(coerceTo(lowerExpr(args[1].expression), elem, slot.elemSigned),
                                    distElemPtr(slot, i));
                return true;
            }
            llvm::Value* r = nullptr;
            llvm::Value* c = nullptr;
            ptRowCol(slot, id, i, r, c);
            result = name == "row" ? r : c;
            return true;
        }
        if (name == "load" || name == "store") {
            if (positionalArgs(mc) != 4)
                unsupported("CooperativeMatrix." + name + " expects (Buffer, offset, layout, stride)");
            llvm::Value* base = nullptr; llvm::Type* bElem = nullptr;
            if (!resolveBufferBase(args[0].expression, base, bElem))
                unsupported("CooperativeMatrix." + name + ": argument must be a Buffer kernel parameter");
            llvm::Value* offset = coerceTo(lowerExpr(args[1].expression), i32);
            llvm::Value* layout = coerceTo(lowerExpr(args[2].expression), i32);
            llvm::Value* stride = coerceTo(lowerExpr(args[3].expression), i32);
            const bool isLoad = (name == "load");
            auto cells = [&]() {
                emitCountedLoopV(n, [&](llvm::Value* i) {
                    llvm::Value* r = nullptr; llvm::Value* c = nullptr;
                    ptRowCol(slot, id, i, r, c);
                    llvm::Value* bidx = maybeSwizzle(
                        base, builder.CreateZExt(distBufIdx(r, c, layout, stride, offset), i64));
                    llvm::Value* bptr = target.bufferElementPtr(builder, mod, base, bElem, bidx);
                    llvm::Value* tptr = distElemPtr(slot, i);
                    if (isLoad)
                        builder.CreateStore(coerceTo(builder.CreateLoad(bElem, bptr, "cm.ld"), elem), tptr);
                    else
                        builder.CreateStore(coerceTo(builder.CreateLoad(elem, tptr, "cm.st"), bElem), bptr);
                });
            };
            const bool staged = !isLoad && base->getType()->isPointerTy()
                && base->getType()->getPointerAddressSpace() == kSharedAS;
            if (staged) {
                target.markDistributedSharedStaging(mod);
                ptNarrowBarrier(id);
            }
            if (isLoad) {
                cells();
            } else {
                ptOwnerOnly(id, cells);
                if (staged) ptNarrowBarrier(id);
            }
            return true;
        }
        if (name == "mma") {
            if (args.size() != 2) unsupported("CooperativeMatrix.mma expects (a, b)");
            CoopMatrixSlot a = resolveCoopMatrixArg(args[0].expression);
            CoopMatrixSlot b = resolveCoopMatrixArg(args[1].expression);
            if (!a.distributed || !b.distributed || !a.runtimeLayout || !b.runtimeLayout)
                unsupported("CooperativeMatrix.mma: distributed accumulator with a non-distributed operand");
            cajeta::xpu::recordNativeOp(builder, "mma", "software-tile.distributed");
            llvm::Type* acc = slot.elemType;
            const bool fp = acc->isFloatingPointTy();
            llvm::Type* compTy = fp ? softwareTileComputeType(acc) : acc;
            llvm::Value* kK = llvm::ConstantInt::get(i32, K);
            auto accumulate = [&](llvm::Value* i, const std::function<llvm::Value*(llvm::Value*)>& aAt,
                                  const std::function<llvm::Value*(llvm::Value*)>& bIdx) {
                llvm::Value* sumPtr = entryAlloca(compTy, "pt.dsum");
                builder.CreateStore(coerceTo(builder.CreateLoad(acc, distElemPtr(slot, i)), compTy), sumPtr);
                emitCountedLoop(K, [&](llvm::Value* k) {
                    llvm::Value* av = coerceTo(aAt(k), compTy, a.elemSigned);
                    llvm::Value* bv = coerceTo(builder.CreateLoad(b.elemType, distElemPtr(b, bIdx(k)), "pt.b"),
                                               compTy, b.elemSigned);
                    llvm::Value* prod = fp ? builder.CreateFMul(av, bv) : builder.CreateMul(av, bv);
                    llvm::Value* cur = builder.CreateLoad(compTy, sumPtr);
                    builder.CreateStore(fp ? builder.CreateFAdd(cur, prod) : builder.CreateAdd(cur, prod), sumPtr);
                });
                builder.CreateStore(coerceTo(builder.CreateLoad(compTy, sumPtr), acc), distElemPtr(slot, i));
            };
            auto* wideBB = llvm::BasicBlock::Create(ctx, "pt.mma.wide", fn);
            auto* narrowBB = llvm::BasicBlock::Create(ctx, "pt.mma.narrow", fn);
            auto* doneBB = llvm::BasicBlock::Create(ctx, "pt.mma.done", fn);
            builder.CreateCondBr(builder.CreateICmpUGE(id.L, llvm::ConstantInt::get(i32, slot.cols)), wideBB,
                                 narrowBB);
            builder.SetInsertPoint(wideBB);
            emitCountedLoopV(n, [&](llvm::Value* i) {
                llvm::Value* aLocal = builder.CreateLoad(a.elemType, distElemPtr(a, i), "pt.a");
                accumulate(i, [&](llvm::Value* k) {
                    llvm::Value* src = builder.CreateAdd(id.seg, builder.CreateAdd(builder.CreateMul(id.g, kK), k));
                    return waveShuffleValue(aLocal, src, a.elemType);
                }, [&](llvm::Value* k) { return k; });
            });
            builder.CreateBr(doneBB);
            builder.SetInsertPoint(narrowBB);
            emitCountedLoopV(n, [&](llvm::Value* i) {
                llvm::Value* rr = builder.CreateUDiv(i, id.cpl);
                llvm::Value* j = builder.CreateURem(i, id.cpl);
                accumulate(i, [&](llvm::Value* k) {
                    llvm::Value* lin = builder.CreateAdd(builder.CreateMul(rr, kK), k);
                    llvm::Value* aLocal = builder.CreateLoad(
                        a.elemType, distElemPtr(a, builder.CreateUDiv(lin, id.L)), "pt.a");
                    return waveShuffleValue(aLocal, builder.CreateAdd(id.seg, builder.CreateURem(lin, id.L)),
                                            a.elemType);
                }, [&](llvm::Value* k) { return builder.CreateAdd(builder.CreateMul(k, id.cpl), j); });
            });
            builder.CreateBr(doneBB);
            builder.SetInsertPoint(doneBB);
            return true;
        }
        if (name == "scaledAccumI32") {
            if (args.size() != 2) unsupported("CooperativeMatrix.scaledAccumI32 expects (iacc, colS)");
            CoopMatrixSlot iacc = resolveCoopMatrixArg(args[0].expression);
            if (!iacc.distributed || !iacc.runtimeLayout || iacc.rows != slot.rows || iacc.cols != slot.cols)
                unsupported("CooperativeMatrix.scaledAccumI32: iacc must share the receiver's distributed layout");
            if (slot.use != 2 || iacc.use != 2)
                unsupported("CooperativeMatrix.scaledAccumI32: accumulator tiles (Use=2) only");
            if (!slot.elemType->isIntegerTy(32) || !iacc.elemType->isIntegerTy(32))
                unsupported("CooperativeMatrix.scaledAccumI32: both the receiver and iacc must be int32 "
                            "accumulators");
            emitCountedLoopV(n, [&](llvm::Value* i) {
                llvm::Value* r = nullptr; llvm::Value* c = nullptr;
                ptRowCol(slot, id, i, r, c);
                llvm::Value* cs = distColFactor(args[1].expression, c, /*toFp=*/false);
                llvm::Value* av = builder.CreateLoad(elem, distElemPtr(slot, i), "i32epi.av");
                llvm::Value* prod = builder.CreateMul(av, cs);
                llvm::Value* fptr = distElemPtr(iacc, i);
                llvm::Value* cur = builder.CreateLoad(iacc.elemType, fptr, "i32epi.cur");
                builder.CreateStore(builder.CreateAdd(cur, prod), fptr);
            });
            return true;
        }
        if (name == "scaledAccumInto" || name == "rank1Accum" || name == "scaledAccumInto2") {
            const bool scaled = (name != "rank1Accum");
            const bool dual = (name == "scaledAccumInto2");
            const size_t want = dual ? 5 : (scaled ? 3 : 2);
            if (args.size() != want)
                unsupported(std::string("CooperativeMatrix.") + name +
                            (dual ? " expects (facc, rowF, colF, rowG, colG)"
                                  : (scaled ? " expects (facc, rowF, colF)" : " expects (rowF, colF)")));
            CoopMatrixSlot facc = slot;
            if (scaled) {
                facc = resolveCoopMatrixArg(args[0].expression);
                if (!facc.distributed || !facc.runtimeLayout || facc.rows != slot.rows || facc.cols != slot.cols)
                    unsupported("CooperativeMatrix.scaledAccumInto: the float accumulator must share the "
                                "receiver's distributed layout");
            }
            if (slot.use != 2 || facc.use != 2)
                unsupported(std::string("CooperativeMatrix.") + name + ": accumulator tiles (Use=2) only");
            if (!facc.elemType->isFloatTy())
                unsupported(std::string("CooperativeMatrix.") + name + ": the target accumulator must be float32");
            const size_t ri = scaled ? 1 : 0;
            llvm::Value* rB = nullptr; llvm::Type* rE = nullptr;
            if (!resolveBufferBaseOrSlice(args[ri].expression, rB, rE))
                unsupported(std::string("CooperativeMatrix.") + name + ": rowF must be a Shared<float32> vector");
            llvm::Value* gB = nullptr; llvm::Type* gE = nullptr;
            if (dual && !resolveBufferBaseOrSlice(args[ri + 2].expression, gB, gE))
                unsupported("CooperativeMatrix.scaledAccumInto2: rowG must be a Shared<float32> vector");
            emitCountedLoopV(n, [&](llvm::Value* i) {
                llvm::Value* r = nullptr; llvm::Value* c = nullptr;
                ptRowCol(slot, id, i, r, c);
                llvm::Value* cv = distColFactor(args[ri + 1].expression, c, /*toFp=*/true);
                llvm::Value* rv = builder.CreateLoad(
                    rE, target.bufferElementPtr(builder, mod, rB, rE, builder.CreateZExt(r, i64)), "epi.rf");
                llvm::Value* term = builder.CreateFMul(rv, cv);
                if (scaled) {
                    llvm::Value* mcv = toFloat(builder.CreateLoad(elem, distElemPtr(slot, i)));
                    term = builder.CreateFMul(term, mcv);
                }
                if (dual) {
                    llvm::Value* gv = distColFactor(args[ri + 3].expression, c, /*toFp=*/true);
                    llvm::Value* rg = builder.CreateLoad(
                        gE, target.bufferElementPtr(builder, mod, gB, gE, builder.CreateZExt(r, i64)), "epi.rg");
                    term = builder.CreateFAdd(term, builder.CreateFMul(rg, gv));
                }
                llvm::Value* fptr = distElemPtr(facc, i);
                llvm::Value* cur = builder.CreateLoad(facc.elemType, fptr, "epi.cur");
                builder.CreateStore(builder.CreateFAdd(cur, term), fptr);
            });
            return true;
        }
        return false;
    }

    /**
     * splat / load / store / mma on a tile spread across the wave. Each lane
     * touches its own share, so the work and the scratch both fall by the wave
     * width; `store` writes each element once instead of W times.
     *
     * Returns false when `name` is not one of the four, so the caller can fall
     * through to the replicated path rather than silently do the wrong thing.
     */
    bool lowerCoopMatrixDistributed(const CoopMatrixSlot& slot,
                                    const std::string& name,
                                    const std::shared_ptr<MethodCallExpression>& mc,
                                    llvm::Value*& result) {
        if (slot.runtimeLayout && name != "fromWords")
            return lowerCoopMatrixDistributedAtBuild(slot, name, mc, result);
        // Spike (4A.7): on the vectorizing CPU backend, emit the distributed
        // tile's inner loops unrolled so the work-item loop is innermost for
        // LoopVectorize; NVPTX unrolls too, so the per-lane slices promote to
        // registers instead of a local frame (1.5.4.1). The target decides.
        // Restored on every exit, an unsupported() throw included.
        struct UnrollScope {
            bool& flag; bool prev;
            UnrollScope(bool& f, bool v) : flag(f), prev(f) { flag = v; }
            ~UnrollScope() { flag = prev; }
        } unrollScope(distUnrollLoops, target.distributedCoopMatrixUnrollsLoops());
        const auto& args = mc->getParameters();
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        llvm::Type* elem = slot.elemType;
        const uint32_t K = slot.rows;          // == cols, enforced at decide time
        result = llvm::ConstantInt::get(i32, 0);

        if (name == "splat") {
            if (args.size() != 1)
                unsupported("CooperativeMatrix.splat expects (value)");
            llvm::Value* val = coerceTo(lowerExpr(args[0].expression), elem);
            emitCountedLoop(slot.perLane, [&](llvm::Value* i) {
                builder.CreateStore(val, distElemPtr(slot, i));
            });
            return true;
        }
        if (name == "addScaledPow2") {
            CoopMatrixSlot src = addScaledSource(slot, args);
            llvm::Value* s = addScaledFactor(args, elem);
            llvm::IRBuilderBase::FastMathFlagGuard guard(builder);
            builder.setFastMathFlags(llvm::FastMathFlags());
            emitCountedLoop(slot.perLane, [&](llvm::Value* i) {
                llvm::Value* a = builder.CreateLoad(elem, distElemPtr(slot, i), "as.a");
                llvm::Value* x = builder.CreateLoad(elem, distElemPtr(src, i), "as.x");
                builder.CreateStore(builder.CreateFAdd(a, builder.CreateFMul(s, x, "as.m"), "as"),
                                    distElemPtr(slot, i));
            });
            return true;
        }

        if (name == "elements" || name == "get" || name == "set" ||
            name == "row" || name == "col") {
            // Per-element access (spec §4.1): this lane's share is its
            // `perLane` slice, and the cell is the ownership the load/store
            // loops use, so the two always agree.
            if (name == "elements") {
                if (!args.empty())
                    unsupported("CooperativeMatrix.elements takes no arguments");
                result = llvm::ConstantInt::get(i32, slot.perLane);
                return true;
            }
            if (args.empty())
                unsupported("CooperativeMatrix." + name + " expects (i, ...)");
            llvm::Value* i = coerceTo(lowerExpr(args[0].expression), i32, false);
            if (name == "get") {
                if (args.size() != 1)
                    unsupported("CooperativeMatrix.get expects (i)");
                result = builder.CreateLoad(elem, distElemPtr(slot, i), "cm.get");
                return true;
            }
            if (name == "set") {
                if (args.size() != 2)
                    unsupported("CooperativeMatrix.set expects (i, value)");
                builder.CreateStore(
                    coerceTo(lowerExpr(args[1].expression), elem, slot.elemSigned),
                    distElemPtr(slot, i));
                return true;
            }
            LaneId id = distLane(slot);
            llvm::Value* r = nullptr;
            llvm::Value* c = nullptr;
            if (slot.use == 1) {
                r = i; c = id.c;
            } else if (slot.use == 0) {
                llvm::Value* lin = builder.CreateAdd(
                    builder.CreateMul(i, llvm::ConstantInt::get(i32, slot.waveW)),
                    id.lane);
                llvm::Value* kc = llvm::ConstantInt::get(i32, slot.cols);
                r = builder.CreateUDiv(lin, kc);
                c = builder.CreateURem(lin, kc);
            } else {
                distRowCol(slot, id, i, r, c);
            }
            result = name == "row" ? r : c;
            return true;
        }

        if (name == "load" || name == "store") {
            if (positionalArgs(mc) != 4)
                unsupported("CooperativeMatrix." + name +
                            " expects (Buffer, offset, layout, stride)");
            llvm::Value* base = nullptr; llvm::Type* bElem = nullptr;
            if (!resolveBufferBase(args[0].expression, base, bElem))
                unsupported("CooperativeMatrix." + name +
                            ": argument must be a Buffer kernel parameter");
            llvm::Value* offset = coerceTo(lowerExpr(args[1].expression), i32);
            llvm::Value* layout = coerceTo(lowerExpr(args[2].expression), i32);
            llvm::Value* stride = coerceTo(lowerExpr(args[3].expression), i32);
            bool isLoad = (name == "load");
            LaneId id = distLane(slot);
            emitCountedLoop(slot.perLane, [&](llvm::Value* i) {
                llvm::Value* r = nullptr; llvm::Value* c = nullptr;
                if (slot.use == 1) {
                    // B: this lane owns column c for every k, so element i is
                    // (k = i, col = c).
                    r = i; c = id.c;
                } else if (slot.use == 0) {
                    // A: linear stride-W ownership, lin = i*W + lane. Consecutive
                    // lanes take consecutive columns, so the access coalesces.
                    llvm::Value* lin = builder.CreateAdd(
                        builder.CreateMul(i, llvm::ConstantInt::get(i32, slot.waveW)),
                        id.lane);
                    llvm::Value* kc = llvm::ConstantInt::get(i32, slot.cols);
                    r = builder.CreateUDiv(lin, kc);
                    c = builder.CreateURem(lin, kc);
                } else {
                    distRowCol(slot, id, i, r, c);
                }
                llvm::Value* bidx = maybeSwizzle(
                    base, builder.CreateZExt(
                              distBufIdx(r, c, layout, stride, offset), i64));
                llvm::Value* bptr =
                    target.bufferElementPtr(builder, mod, base, bElem, bidx);
                llvm::Value* tptr = distElemPtr(slot, i);
                if (isLoad) {
                    builder.CreateStore(
                        coerceTo(builder.CreateLoad(bElem, bptr, "cm.ld"), elem),
                        tptr);
                } else {
                    builder.CreateStore(
                        coerceTo(builder.CreateLoad(elem, tptr, "cm.st"), bElem),
                        bptr);
                }
            });
            return true;
        }

        if (name == "mma") {
            if (args.size() != 2)
                unsupported("CooperativeMatrix.mma expects (a, b)");
            CoopMatrixSlot a = resolveCoopMatrixArg(args[0].expression);
            CoopMatrixSlot b = resolveCoopMatrixArg(args[1].expression);
            if (!a.distributed || !b.distributed)
                unsupported("CooperativeMatrix.mma: distributed accumulator with "
                            "a non-distributed operand");
            // The manifest states the tier the mma took (4A.2.6): this one is
            // the portable tile spread across the wave, not a native instruction.
            cajeta::xpu::recordNativeOp(builder, "mma", "software-tile.distributed");
            llvm::Type* acc = slot.elemType;
            bool fp = acc->isFloatingPointTy();
            // FP accumulates in the accumulator's own width when that is at
            // least f32, and in f32 for the narrow types (f16, bf16) before
            // narrowing. A float64 tile used to compute in f32 here and in the
            // replicated tier alike (xpu-kernel-adaptor 1.5.4.5): every
            // operand was rounded to f32 before the multiply, so
            // Ewise.matmulF64 lost everything below 2^-24 on every mma.
            llvm::Type* compTy = fp ? softwareTileComputeType(acc) : acc;
            LaneId id = distLane(slot);
            // A[g + i*G][k] lives at A_local[i] on lane g*K + k: the element
            // index is UNIFORM across the wave and only the source lane varies,
            // which is what waveShuffleDivergent is for.
            emitCountedLoop(slot.perLane, [&](llvm::Value* i) {
                llvm::Value* sumPtr = entryAlloca(compTy, "cm.dsum");
                builder.CreateStore(
                    coerceTo(builder.CreateLoad(acc, distElemPtr(slot, i)), compTy),
                    sumPtr);
                llvm::Value* aLocal =
                    builder.CreateLoad(a.elemType, distElemPtr(a, i), "cm.a");
                emitCountedLoop(K, [&](llvm::Value* k) {
                    llvm::Value* src = builder.CreateAdd(
                        builder.CreateMul(id.g, llvm::ConstantInt::get(i32, K)), k);
                    llvm::Value* av = coerceTo(
                        waveShuffleValue(aLocal, src, a.elemType), compTy,
                        a.elemSigned);
                    llvm::Value* bv = coerceTo(
                        builder.CreateLoad(b.elemType, distElemPtr(b, k), "cm.b"),
                        compTy, b.elemSigned);
                    llvm::Value* prod =
                        fp ? builder.CreateFMul(av, bv) : builder.CreateMul(av, bv);
                    llvm::Value* cur = builder.CreateLoad(compTy, sumPtr);
                    builder.CreateStore(
                        fp ? builder.CreateFAdd(cur, prod)
                           : builder.CreateAdd(cur, prod),
                        sumPtr);
                });
                builder.CreateStore(
                    coerceTo(builder.CreateLoad(compTy, sumPtr), acc),
                    distElemPtr(slot, i));
            });
            return true;
        }

        if (name == "fromWords") {
            if (args.size() != 4)
                unsupported("CooperativeMatrix.fromWords expects "
                            "(w0, w1, w2, w3)");
            if (slot.use == 2)
                unsupported("CooperativeMatrix.fromWords: an A or B operand "
                            "tile, not an accumulator");
            if (!elem->isIntegerTy(8) || slot.rows != 16 || slot.cols != 16)
                unsupported("CooperativeMatrix.fromWords: only the 16x16 int8 "
                            "operand tile (four i32 words == sixteen K-values)");
            // Use 1 (B): lane l owns column c = l % cols, and by the fromWords
            // contract its four words ARE that column's sixteen K-values in
            // little-endian bytes (w0 -> k 0..3, w1 -> k 4..7, ... w3 -> k
            // 12..15). The distributed B stores element i as (k = i, col = c),
            // so the words drop straight into this lane's slice -- no wave, no
            // barrier, no transpose. This is the only fill k-quant kernels use.
            //
            // Use 0 (A) stores column-per-lane too, but fromWords hands each
            // lane a ROW of the tile, so filling A from words is a wave
            // transpose. No shipped kernel feeds the A operand from words (every
            // one loads A and feeds the B operand from words), so refuse it by
            // name rather than emit a transposed-wrong tile.
            if (slot.use == 0)
                unsupported("CooperativeMatrix.fromWords: the distributed tile "
                            "feeds words to the B operand (Use 1); a Use-0 "
                            "MatrixA fill from words is a wave transpose that no "
                            "kernel exercises. Load the A operand, or feed the "
                            "words to the Use-1 tile");
            llvm::Value* w[4];
            for (unsigned k = 0; k < 4; ++k)
                w[k] = coerceTo(lowerExpr(args[k].expression), i32);
            // Sixteen K-values == sixteen little-endian bytes across the four
            // words; element i is byte (i & 3) of word (i >> 2). perLane == rows
            // == 16 here, and the fill is a fixed 16-store sequence regardless of
            // backend, so it is emitted unrolled directly (the four words are
            // separate SSA values a runtime index could not select among).
            for (uint32_t i = 0; i < slot.perLane; ++i) {
                llvm::Value* byte = builder.CreateTrunc(
                    builder.CreateLShr(
                        w[i >> 2],
                        llvm::ConstantInt::get(i32, 8u * (i & 3u))),
                    elem, "cm.fw");
                builder.CreateStore(
                    byte, distElemPtr(slot, llvm::ConstantInt::get(i32, i)));
            }
            return true;
        }

        // ---- distributed epilogue verbs (4A.7.2.3) ---------------------- //
        // In the distributed layout each lane OWNS one column (c = lane % cols),
        // so the replicated tile's `for c` loop collapses to "c = this lane's
        // column" and the per-lane column factor falls straight out:
        //   ofSlice     -> the panel read colB[c*stride] at this lane's c
        //   broadcast   -> one uniform scalar
        //   ofLane(v)   -> this lane's own v (native-only in the replicated tile
        //                  because it had no wave; here the lane IS the column)
        // Every column factor is loop-invariant across the lane's rows, so it is
        // resolved once. The row factor and the receiver/target accumulators are
        // read per element, exactly as the replicated tile reads this[r][c].
        // Operation order and association mirror lowerCoopMatrixMethodSoftware's
        // epilogue byte for byte -- the contract is bit-exact across tiers.
        if (name == "scaledAccumI32") {
            if (args.size() != 2)
                unsupported("CooperativeMatrix.scaledAccumI32 expects "
                            "(iacc, colS)");
            CoopMatrixSlot iacc = resolveCoopMatrixArg(args[0].expression);
            if (!iacc.distributed || iacc.rows != slot.rows ||
                iacc.cols != slot.cols)
                unsupported("CooperativeMatrix.scaledAccumI32: iacc must share "
                            "the receiver's distributed layout");
            if (slot.use != 2 || iacc.use != 2)
                unsupported("CooperativeMatrix.scaledAccumI32: accumulator "
                            "tiles (Use=2) only");
            if (!slot.elemType->isIntegerTy(32) ||
                !iacc.elemType->isIntegerTy(32))
                unsupported("CooperativeMatrix.scaledAccumI32: both the receiver "
                            "and iacc must be int32 accumulators");
            LaneId id = distLane(slot);
            llvm::Value* cs = distColFactor(args[1].expression, id.c,
                                            /*toFp=*/false);
            emitCountedLoop(slot.perLane, [&](llvm::Value* i) {
                llvm::Value* av =
                    builder.CreateLoad(elem, distElemPtr(slot, i), "i32epi.av");
                llvm::Value* prod = builder.CreateMul(av, cs);
                llvm::Value* fptr = distElemPtr(iacc, i);
                llvm::Value* cur =
                    builder.CreateLoad(iacc.elemType, fptr, "i32epi.cur");
                builder.CreateStore(builder.CreateAdd(cur, prod), fptr);
            });
            return true;
        }
        if (name == "scaledAccumInto" || name == "rank1Accum" ||
            name == "scaledAccumInto2") {
            const bool scaled = (name != "rank1Accum");
            const bool dual = (name == "scaledAccumInto2");
            const size_t want = dual ? 5 : (scaled ? 3 : 2);
            if (args.size() != want)
                unsupported(std::string("CooperativeMatrix.") + name +
                            (dual ? " expects (facc, rowF, colF, rowG, colG)"
                                  : (scaled ? " expects (facc, rowF, colF)"
                                            : " expects (rowF, colF)")));
            CoopMatrixSlot facc = slot;
            if (scaled) {
                facc = resolveCoopMatrixArg(args[0].expression);
                if (!facc.distributed || facc.rows != slot.rows ||
                    facc.cols != slot.cols)
                    unsupported("CooperativeMatrix.scaledAccumInto: the float "
                                "accumulator must share the receiver's "
                                "distributed layout");
            }
            if (slot.use != 2 || facc.use != 2)
                unsupported(std::string("CooperativeMatrix.") + name +
                            ": accumulator tiles (Use=2) only");
            if (!facc.elemType->isFloatTy())
                unsupported(std::string("CooperativeMatrix.") + name +
                            ": the target accumulator must be float32");
            const size_t ri = scaled ? 1 : 0;
            llvm::Value* rB = nullptr; llvm::Type* rE = nullptr;
            if (!resolveBufferBaseOrSlice(args[ri].expression, rB, rE))
                unsupported(std::string("CooperativeMatrix.") + name +
                            ": rowF must be a Shared<float32> vector");
            llvm::Value* gB = nullptr; llvm::Type* gE = nullptr;
            if (dual &&
                !resolveBufferBaseOrSlice(args[ri + 2].expression, gB, gE))
                unsupported("CooperativeMatrix.scaledAccumInto2: rowG must be a "
                            "Shared<float32> vector");
            LaneId id = distLane(slot);
            // Column factors, loop-invariant across this lane's rows.
            llvm::Value* cv = distColFactor(args[ri + 1].expression, id.c,
                                            /*toFp=*/true);
            llvm::Value* gv = dual
                ? distColFactor(args[ri + 3].expression, id.c, /*toFp=*/true)
                : nullptr;
            emitCountedLoop(slot.perLane, [&](llvm::Value* i) {
                llvm::Value* r = nullptr; llvm::Value* cc = nullptr;
                distRowCol(slot, id, i, r, cc);
                llvm::Value* rv = builder.CreateLoad(
                    rE, target.bufferElementPtr(
                            builder, mod, rB, rE,
                            builder.CreateZExt(r, i64)), "epi.rf");
                llvm::Value* term = builder.CreateFMul(rv, cv);
                if (scaled) {
                    llvm::Value* mcv =
                        toFloat(builder.CreateLoad(elem, distElemPtr(slot, i)));
                    term = builder.CreateFMul(term, mcv);
                }
                if (dual) {
                    llvm::Value* rg = builder.CreateLoad(
                        gE, target.bufferElementPtr(
                                builder, mod, gB, gE,
                                builder.CreateZExt(r, i64)), "epi.rg");
                    term = builder.CreateFAdd(term, builder.CreateFMul(rg, gv));
                }
                llvm::Value* fptr = distElemPtr(facc, i);
                llvm::Value* cur =
                    builder.CreateLoad(facc.elemType, fptr, "epi.cur");
                builder.CreateStore(builder.CreateFAdd(cur, term), fptr);
            });
            return true;
        }
        return false;
    }

    // Shuffle one tile element from `srcLane`. The wave ops carry i32, so a
    // narrower or floating element is punned through an i32 and punned back.
    // A 32-bit wave shuffle: a constant source lane is one for the whole wave; any other may differ per lane.
    llvm::Value* shuffleFrom(llvm::Value* value, llvm::Value* srcLane) {
        if (llvm::isa<llvm::ConstantInt>(srcLane))
            return target.waveShuffle(builder, mod, value, srcLane);
        return target.waveShuffleDivergent(builder, mod, value, srcLane);
    }

    llvm::Value* waveShuffleValue(llvm::Value* v, llvm::Value* srcLane,
                                  llvm::Type* elem) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Value* raw = v;
        if (elem->isFloatTy())        raw = builder.CreateBitCast(v, i32);
        else if (elem->isDoubleTy()) {
            // f64 needs two lanes' worth of payload: shuffle each half.
            llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
            llvm::Value* bits = builder.CreateBitCast(v, i64);
            llvm::Value* lo = builder.CreateTrunc(bits, i32);
            llvm::Value* hi = builder.CreateTrunc(
                builder.CreateLShr(bits, llvm::ConstantInt::get(i64, 32)), i32);
            llvm::Value* slo = target.waveShuffleDivergent(builder, mod, lo, srcLane);
            llvm::Value* shi = target.waveShuffleDivergent(builder, mod, hi, srcLane);
            usedSubgroupOp_ = true;
            llvm::Value* joined = builder.CreateOr(
                builder.CreateZExt(slo, i64),
                builder.CreateShl(builder.CreateZExt(shi, i64),
                                  llvm::ConstantInt::get(i64, 32)));
            return builder.CreateBitCast(joined, elem);
        }
        else if (elem->isHalfTy() || elem->isBFloatTy())
            raw = builder.CreateZExt(
                builder.CreateBitCast(v, llvm::Type::getInt16Ty(ctx)), i32);
        else if (elem->isIntegerTy() && elem->getIntegerBitWidth() < 32)
            raw = builder.CreateZExt(v, i32);
        llvm::Value* sh = target.waveShuffleDivergent(builder, mod, raw, srcLane);
        usedSubgroupOp_ = true;
        if (elem->isFloatTy()) return builder.CreateBitCast(sh, elem);
        if (elem->isHalfTy() || elem->isBFloatTy())
            return builder.CreateBitCast(
                builder.CreateTrunc(sh, llvm::Type::getInt16Ty(ctx)), elem);
        if (elem->isIntegerTy() && elem->getIntegerBitWidth() < 32)
            return builder.CreateTrunc(sh, elem);
        return sh;
    }

    // Software cooperative-matrix ops: the slot is a flat `[R*C x elem]` tile.
    // splat fills it, load/store gather/scatter it from a Buffer, and mma runs a
    // triple loop; FP GEMMs accumulate in f32 and narrow on store.
    // A software tile's verb. On a tile held once a wave, the verbs that write it or move it run
    // on the wave's first lane, between barriers; elements() is 0 on the other lanes.
    llvm::Value* lowerCoopMatrixMethodSoftware(
            const std::string& recv, const std::string& name,
            const std::shared_ptr<MethodCallExpression>& mc) {
        const CoopMatrixSlot& slot = coopMatrixSlots[recv];
        if (!slot.waveStore) return lowerCoopMatrixVerbSoftware(recv, name, mc);
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        if (name == "elements")
            return builder.CreateSelect(tileLeader(slot),
                                        llvm::ConstantInt::get(i32, slot.rows * slot.cols),
                                        llvm::ConstantInt::get(i32, 0), "cm.elements");
        // Reads are any lane's; everything else changes a tile or a buffer and is the leader's.
        if (name == "get" || name == "row" || name == "col") return lowerCoopMatrixVerbSoftware(recv, name, mc);
        const bool moves = name != "set";
        if (moves) tileVerbMark(true);
        auto* lead = llvm::BasicBlock::Create(ctx, "cm.lead", fn);
        auto* cont = llvm::BasicBlock::Create(ctx, "cm.cont", fn);
        llvm::Instruction* gate = builder.CreateCondBr(tileLeader(slot), lead, cont);
        builder.SetInsertPoint(lead);
        lowerCoopMatrixVerbSoftware(recv, name, mc);
        builder.CreateBr(cont);
        // The leader's code runs on that lane alone: its loops, and a loop around a `set`, are marked
        // so the cpu backend does not step every lane through them (CpuBarrierFission reads the mark).
        llvm::MDNode* mark = llvm::MDNode::get(ctx, {});
        gate->setMetadata("cajeta.xpu.tile", mark);
        lead->getTerminator()->setMetadata("cajeta.xpu.tile", mark);
        for (llvm::BasicBlock* bb = cont->getNextNode(); bb; bb = bb->getNextNode())
            if (llvm::Instruction* t = bb->getTerminator()) t->setMetadata("cajeta.xpu.tile", mark);
        builder.SetInsertPoint(cont);
        if (moves) tileVerbMark(false);
        return llvm::ConstantInt::get(i32, 0);
    }

    // Drops the end/begin marks between two adjacent leader verbs and makes the rest workgroup barriers.
    void finishTileVerbs() {
        llvm::Function* beginFn = mod.getFunction("__cajeta_xpu_tile_verb_begin");
        llvm::Function* endFn = mod.getFunction("__cajeta_xpu_tile_verb_end");
        if (!beginFn && !endFn) return;
        auto marks = [&](llvm::Instruction* in, llvm::Function* f) {
            auto* c = llvm::dyn_cast_or_null<llvm::CallInst>(in);
            return c && f && c->getCalledFunction() == f;
        };
        llvm::SmallVector<llvm::Instruction*, 16> drop, keep;
        for (llvm::BasicBlock& bb : *fn)
            for (llvm::Instruction& in : bb) {
                if (marks(&in, endFn) && marks(in.getNextNode(), beginFn)) {
                    drop.push_back(&in);
                    drop.push_back(in.getNextNode());
                } else if ((marks(&in, beginFn) || marks(&in, endFn))
                           && !(marks(&in, beginFn) && marks(in.getPrevNode(), endFn))) {
                    keep.push_back(&in);
                }
            }
        for (llvm::Instruction* in : keep) {
            builder.SetInsertPoint(in);
            target.workgroupBarrier(builder, mod);
        }
        for (llvm::Instruction* in : keep) in->eraseFromParent();
        for (llvm::Instruction* in : drop) in->eraseFromParent();
    }

    llvm::Value* lowerCoopMatrixVerbSoftware(
            const std::string& recv, const std::string& name,
            const std::shared_ptr<MethodCallExpression>& mc) {
        const auto& args = mc->getParameters();
        CoopMatrixSlot slot = coopMatrixSlots[recv];
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        llvm::Type* elem = slot.elemType;
        const uint32_t R = slot.rows, C = slot.cols;

        if (slot.distributed) {
            llvm::Value* r = nullptr;
            if (lowerCoopMatrixDistributed(slot, name, mc, r)) return r;
            // decideCoopDistribution admits only splat/load/store/mma, so
            // arriving here means that gate and this dispatch disagree.
            unsupported("CooperativeMatrix." + name +
                        "() on a distributed software tile");
        }

        if (name == "splat") {
            if (args.size() != 1)
                unsupported("CooperativeMatrix.splat expects (value)");
            llvm::Value* val = coerceTo(lowerExpr(args[0].expression), elem);
            emitCountedLoop(R * C, [&](llvm::Value* lin) {
                builder.CreateStore(val, coopElemPtr(slot, lin));
            });
            return llvm::ConstantInt::get(i32, 0);
        }
        if (name == "addScaledPow2") {
            CoopMatrixSlot src = addScaledSource(slot, args);
            llvm::Value* s = addScaledFactor(args, elem);
            llvm::IRBuilderBase::FastMathFlagGuard guard(builder);
            builder.setFastMathFlags(llvm::FastMathFlags());
            emitCountedLoop(R * C, [&](llvm::Value* lin) {
                llvm::Value* a = builder.CreateLoad(elem, coopElemPtr(slot, lin), "as.a");
                llvm::Value* x = builder.CreateLoad(elem, coopElemPtr(src, lin), "as.x");
                builder.CreateStore(builder.CreateFAdd(a, builder.CreateFMul(s, x, "as.m"), "as"),
                                    coopElemPtr(slot, lin));
            });
            return llvm::ConstantInt::get(i32, 0);
        }

        if (name == "elements" || name == "get" || name == "set" ||
            name == "row" || name == "col") {
            // Per-element access (spec §4.1) on the replicated tile: every
            // work-item holds the whole tile, row-major, so element i is cell
            // (i / C, i % C).
            if (name == "elements") {
                if (!args.empty())
                    unsupported("CooperativeMatrix.elements takes no arguments");
                return llvm::ConstantInt::get(i32, R * C);
            }
            if (args.empty())
                unsupported("CooperativeMatrix." + name + " expects (i, ...)");
            llvm::Value* lin = coerceTo(lowerExpr(args[0].expression), i32, false);
            if (name == "get") {
                if (args.size() != 1)
                    unsupported("CooperativeMatrix.get expects (i)");
                return builder.CreateLoad(elem, coopElemPtr(slot, lin), "cm.get");
            }
            if (name == "set") {
                if (args.size() != 2)
                    unsupported("CooperativeMatrix.set expects (i, value)");
                builder.CreateStore(
                    coerceTo(lowerExpr(args[1].expression), elem, slot.elemSigned),
                    coopElemPtr(slot, lin));
                return llvm::ConstantInt::get(i32, 0);
            }
            llvm::Value* cc = llvm::ConstantInt::get(i32, C);
            return name == "row" ? builder.CreateUDiv(lin, cc, "cm.row")
                                 : builder.CreateURem(lin, cc, "cm.col");
        }

        if (name == "load" || name == "store") {
            if (positionalArgs(mc) != 4)
                unsupported("CooperativeMatrix." + name +
                            " expects (Buffer, offset, layout, stride)");
            llvm::Value* base = nullptr; llvm::Type* bElem = nullptr;
            if (!resolveBufferBase(args[0].expression, base, bElem))
                unsupported("CooperativeMatrix." + name +
                            ": argument must be a Buffer kernel parameter");
            llvm::Value* offset = coerceTo(lowerExpr(args[1].expression), i32);
            llvm::Value* layout = coerceTo(lowerExpr(args[2].expression), i32);
            llvm::Value* stride = coerceTo(lowerExpr(args[3].expression), i32);
            bool isLoad = (name == "load");
            emitCountedLoop(R, [&](llvm::Value* r) {
                emitCountedLoop(C, [&](llvm::Value* c) {
                    // buffer index: row-major r*stride+c, column-major c*stride+r.
                    llvm::Value* rm =
                        builder.CreateAdd(builder.CreateMul(r, stride), c);
                    llvm::Value* cm =
                        builder.CreateAdd(builder.CreateMul(c, stride), r);
                    llvm::Value* sel = builder.CreateSelect(
                        builder.CreateICmpEQ(layout,
                                             llvm::ConstantInt::get(i32, 0)),
                        rm, cm);
                    llvm::Value* bidx = maybeSwizzle(
                        base, builder.CreateZExt(builder.CreateAdd(offset, sel), i64));
                    llvm::Value* bptr =
                        target.bufferElementPtr(builder, mod, base, bElem, bidx);
                    llvm::Value* lin = builder.CreateAdd(
                        builder.CreateMul(r, llvm::ConstantInt::get(i32, C)), c);
                    llvm::Value* tptr = coopElemPtr(slot, lin);
                    if (isLoad) {
                        llvm::Value* v = builder.CreateLoad(bElem, bptr, "cm.ld");
                        builder.CreateStore(coerceTo(v, elem), tptr);
                    } else {
                        llvm::Value* v = builder.CreateLoad(elem, tptr, "cm.st");
                        builder.CreateStore(coerceTo(v, bElem), bptr);
                    }
                });
            });
            return llvm::ConstantInt::get(i32, 0);
        }

        if (name == "mma") {
            if (args.size() != 2)
                unsupported("CooperativeMatrix.mma expects (a, b)");
            CoopMatrixSlot a = resolveCoopMatrixArg(args[0].expression);
            CoopMatrixSlot b = resolveCoopMatrixArg(args[1].expression);
            if (!a.software || !b.software)
                unsupported("CooperativeMatrix.mma: a software accumulator cannot "
                            "consume native-tier operands Ã¢ÂÂ give all three tiles "
                            "the same dtype tier");
            // a is M x K, b is K x N, c/result (this slot) is M x N.
            const uint32_t M = a.rows, K = a.cols, N = b.cols;
            if (b.rows != K || slot.rows != M || slot.cols != N)
                unsupported("CooperativeMatrix.mma: shape mismatch (A is MxK, "
                            "B is KxN, accumulator is MxN)");
            // The manifest states the tier the mma took (4A.2.6): the whole tile
            // replicated in every work-item, not a native instruction.
            cajeta::xpu::recordNativeOp(builder, "mma", "software-tile.replicated");
            llvm::Type* acc = slot.elemType;
            bool fp = acc->isFloatingPointTy();
            // FP: accumulate in the accumulator's width (f32 for the narrow
            // types), then narrow; see the distributed mma (1.5.4.5).
            llvm::Type* compTy = fp ? softwareTileComputeType(acc) : acc;
            if (target.softwareTileMmaByRows()) {
                llvm::Type* rowTy = llvm::ArrayType::get(compTy, N);
                llvm::AllocaInst* row = entryAlloca(rowTy, "cm.row");
                auto rowAt = [&](llvm::Value* n) {
                    return builder.CreateInBoundsGEP(rowTy, row, {llvm::ConstantInt::get(i32, 0), n});
                };
                emitCountedLoop(M, [&](llvm::Value* m) {
                    llvm::Value* cBase = builder.CreateMul(m, llvm::ConstantInt::get(i32, N));
                    emitCountedLoop(N, [&](llvm::Value* n) {
                        builder.CreateStore(
                            coerceTo(builder.CreateLoad(acc, coopElemPtr(slot, builder.CreateAdd(cBase, n))), compTy),
                            rowAt(n));
                    });
                    emitCountedLoop(K, [&](llvm::Value* k) {
                        llvm::Value* aLin = builder.CreateAdd(builder.CreateMul(m, llvm::ConstantInt::get(i32, K)), k);
                        llvm::Value* av = coerceTo(builder.CreateLoad(a.elemType, coopElemPtr(a, aLin)), compTy);
                        llvm::Value* bBase = builder.CreateMul(k, llvm::ConstantInt::get(i32, N));
                        emitCountedLoop(N, [&](llvm::Value* n) {
                            llvm::Value* bv = coerceTo(
                                builder.CreateLoad(b.elemType, coopElemPtr(b, builder.CreateAdd(bBase, n))), compTy);
                            llvm::Value* prod = fp ? builder.CreateFMul(av, bv) : builder.CreateMul(av, bv);
                            llvm::Value* cur = builder.CreateLoad(compTy, rowAt(n));
                            builder.CreateStore(fp ? builder.CreateFAdd(cur, prod) : builder.CreateAdd(cur, prod),
                                                rowAt(n));
                        });
                    });
                    emitCountedLoop(N, [&](llvm::Value* n) {
                        builder.CreateStore(coerceTo(builder.CreateLoad(compTy, rowAt(n)), acc),
                                            coopElemPtr(slot, builder.CreateAdd(cBase, n)));
                    });
                });
                return llvm::ConstantInt::get(i32, 0);
            }
            emitCountedLoop(M, [&](llvm::Value* m) {
                emitCountedLoop(N, [&](llvm::Value* n) {
                    llvm::Value* cLin = builder.CreateAdd(
                        builder.CreateMul(m, llvm::ConstantInt::get(i32, N)), n);
                    llvm::Value* sumPtr = entryAlloca(compTy, "cm.sum");
                    builder.CreateStore(
                        coerceTo(builder.CreateLoad(acc, coopElemPtr(slot, cLin)),
                                 compTy),
                        sumPtr);
                    emitCountedLoop(K, [&](llvm::Value* k) {
                        llvm::Value* aLin = builder.CreateAdd(
                            builder.CreateMul(m, llvm::ConstantInt::get(i32, K)),
                            k);
                        llvm::Value* bLin = builder.CreateAdd(
                            builder.CreateMul(k, llvm::ConstantInt::get(i32, N)),
                            n);
                        llvm::Value* av = coerceTo(
                            builder.CreateLoad(a.elemType, coopElemPtr(a, aLin)),
                            compTy);
                        llvm::Value* bv = coerceTo(
                            builder.CreateLoad(b.elemType, coopElemPtr(b, bLin)),
                            compTy);
                        llvm::Value* prod = fp ? builder.CreateFMul(av, bv)
                                               : builder.CreateMul(av, bv);
                        llvm::Value* cur = builder.CreateLoad(compTy, sumPtr);
                        llvm::Value* nsum = fp ? builder.CreateFAdd(cur, prod)
                                               : builder.CreateAdd(cur, prod);
                        builder.CreateStore(nsum, sumPtr);
                    });
                    builder.CreateStore(
                        coerceTo(builder.CreateLoad(compTy, sumPtr), acc),
                        coopElemPtr(slot, cLin));
                });
            });
            return llvm::ConstantInt::get(i32, 0);
        }

        // These verbs distribute one slice of the tile per lane: lane L
        // supplies row/column `L mod Cols`, and the wave collectively
        // supplies the whole thing. The portable tile has no wave to
        // distribute across — it is REPLICATED, every work-item holding the
        // entire matrix, which is sound only while every lane's inputs are
        // identical. A per-lane slice is lane-varying by construction, so
        // there is no answer here at any price: taking the calling
        // work-item's value for all Cols would compile, run, and be wrong.
        // Refuse by name, and say which spelling does work.
        if (name == "fromWords") {
            unsupported("CooperativeMatrix.fromWords: lane L supplies the "
                        "tile's row/column L mod 16, and this tier's tile is "
                        "replicated per work-item rather than distributed "
                        "across a wave, so there is no lane to take the other "
                        "fifteen slices from. Stage the widened bytes in "
                        "Shared<T> and `load` them here");
        }
        if (name == "scaledAccumI32") {
            if (args.size() != 2)
                unsupported("CooperativeMatrix.scaledAccumI32 expects "
                            "(iacc, colS)");
            CoopMatrixSlot iacc = resolveCoopMatrixArg(args[0].expression);
            if (!iacc.software)
                unsupported("CooperativeMatrix.scaledAccumI32: iacc must "
                            "share the receiver's tier");
            if (iacc.rows != R || iacc.cols != C)
                unsupported("CooperativeMatrix.scaledAccumI32: receiver and "
                            "iacc must share Rows/Cols");
            if (slot.use != 2 || iacc.use != 2)
                unsupported("CooperativeMatrix.scaledAccumI32: accumulator "
                            "tiles (Use=2) only");
            if (!slot.elemType->isIntegerTy(32) ||
                !iacc.elemType->isIntegerTy(32))
                unsupported("CooperativeMatrix.scaledAccumI32: both the "
                            "receiver and iacc must be int32 accumulators");
            // The per-column int factor: ofSlice reads it from a Shared panel,
            // broadcast is one value. A raw per-lane int32 or ofLane needs a
            // wave the replicated tile does not have, so refuse it by name —
            // the source column factors must live in Shared here.
            llvm::Value* cB = nullptr; llvm::Type* cE = nullptr;
            llvm::Value* cStride = nullptr; llvm::Value* cS = nullptr;
            {
                llvm::Value* lane = nullptr; llvm::Value* bcast = nullptr;
                if (resolveWaveVectorSlice(args[1].expression, cB, cE,
                                           cStride)) {
                    // pointer form
                } else if (resolveWaveVectorBroadcast(args[1].expression,
                                                      bcast)) {
                    cS = coerceTo(bcast, i32, true);
                } else {
                    (void) resolveWaveVectorLane(args[1].expression, lane);
                    unsupported("CooperativeMatrix.scaledAccumI32: a per-lane "
                                "column factor (WaveVector.ofLane or a raw "
                                "int32) is native-only — the replicated "
                                "software tile has no wave to distribute it "
                                "across; source the per-column int scales from "
                                "Shared with WaveVector.ofSlice, or use "
                                "broadcast");
                }
            }
            emitCountedLoop(R, [&](llvm::Value* r) {
                emitCountedLoop(C, [&](llvm::Value* c) {
                    llvm::Value* cs = cS;
                    if (!cs) {
                        llvm::Value* idx = c;
                        if (cStride) idx = builder.CreateMul(c, cStride);
                        cs = builder.CreateLoad(
                            cE, target.bufferElementPtr(
                                    builder, mod, cB, cE,
                                    builder.CreateZExt(idx, i64)),
                            "i32epi.cs");
                    }
                    llvm::Value* lin = builder.CreateAdd(
                        builder.CreateMul(r, llvm::ConstantInt::get(i32, C)),
                        c);
                    llvm::Value* av = builder.CreateLoad(
                        elem, coopElemPtr(slot, lin), "i32epi.av");
                    llvm::Value* prod = builder.CreateMul(av, cs);
                    llvm::Value* fptr = coopElemPtr(iacc, lin);
                    llvm::Value* cur = builder.CreateLoad(
                        iacc.elemType, fptr, "i32epi.cur");
                    builder.CreateStore(builder.CreateAdd(cur, prod), fptr);
                });
            });
            return llvm::ConstantInt::get(i32, 0);
        }
        // Element order and association are the CONTRACT every tier shares: one
        // fma chain per element, `(rowF[r] * colF[c]) * this[r][c]` then add.
        // The native lowerings must emit the same grouping - equality is exact.
        if (name == "scaledAccumInto" || name == "rank1Accum" ||
            name == "scaledAccumInto2") {
            const bool scaled = (name != "rank1Accum");
            const bool dual = (name == "scaledAccumInto2");
            const size_t want = dual ? 5 : (scaled ? 3 : 2);
            if (args.size() != want)
                unsupported(std::string("CooperativeMatrix.") + name +
                            (dual ? " expects (facc, rowF, colF, rowG, colG)"
                                  : (scaled ? " expects (facc, rowF, colF)"
                                            : " expects (rowF, colF)")));
            CoopMatrixSlot facc = slot;
            if (scaled) {
                facc = resolveCoopMatrixArg(args[0].expression);
                if (!facc.software)
                    unsupported("CooperativeMatrix.scaledAccumInto: the "
                                "float accumulator must share the "
                                "receiver's tier");
                if (facc.rows != R || facc.cols != C)
                    unsupported("CooperativeMatrix.scaledAccumInto: "
                                "receiver and facc must share Rows/Cols");
            }
            if (slot.use != 2 || facc.use != 2)
                unsupported(std::string("CooperativeMatrix.") + name +
                            ": accumulator tiles (Use=2) only");
            if (!facc.elemType->isFloatTy())
                unsupported(std::string("CooperativeMatrix.") + name +
                            ": the target accumulator must be float32");
            llvm::Value* rB = nullptr; llvm::Type* rE = nullptr;
            llvm::Value* cB = nullptr; llvm::Type* cE = nullptr;
            llvm::Value* gB = nullptr; llvm::Type* gE = nullptr;
            llvm::Value* hB = nullptr; llvm::Type* hE = nullptr;
            llvm::Value* cS = nullptr; llvm::Value* gS = nullptr;
            llvm::Value* cStride = nullptr; llvm::Value* hStride = nullptr;
            const size_t ri = scaled ? 1 : 0;
            if (!resolveBufferBaseOrSlice(args[ri].expression, rB, rE))
                unsupported(std::string("CooperativeMatrix.") + name +
                            ": rowF must be a Shared<float32> vector");
            // The replicated tile walks the whole R x C, so column `c` is the
            // real column and colF[c] is a plain read (ofSlice, with stride) or
            // a uniform scalar (broadcast). ofLane is native-only here: there is
            // no wave to hold the other columns' factors, so refuse it by name.
            auto oneColSw = [&](size_t at, llvm::Value*& vB, llvm::Type*& vE,
                                llvm::Value*& vStride, llvm::Value*& vScalar) {
                llvm::Value* lane = nullptr;
                if (resolveWaveVectorSlice(args[at].expression, vB, vE, vStride))
                    return;
                if (resolveWaveVectorBroadcast(args[at].expression, vScalar)) {
                    vScalar = toFloat(vScalar);
                    return;
                }
                if (resolveWaveVectorLane(args[at].expression, lane))
                    unsupported(std::string("CooperativeMatrix.") + name +
                                ": WaveVector.ofLane is native-only — the "
                                "replicated software tile has no wave to "
                                "distribute a per-lane value across; source the "
                                "column factors from Shared with "
                                "WaveVector.ofSlice, or use broadcast");
                if (!resolveBufferBaseOrSlice(args[at].expression, vB, vE))
                    unsupported(std::string("CooperativeMatrix.") + name +
                                ": colF must be a Shared<float32> vector, a "
                                "WaveVector, or a slice of one");
            };
            oneColSw(ri + 1, cB, cE, cStride, cS);
            if (dual) {
                if (!resolveBufferBaseOrSlice(args[ri + 2].expression, gB, gE))
                    unsupported("CooperativeMatrix.scaledAccumInto2: "
                                "rowG must be a Shared<float32> vector");
                oneColSw(ri + 3, hB, hE, hStride, gS);
            }
            // colF[c] at c*stride, as an i64 index. stride null / scalar: no mul.
            auto colElem = [&](llvm::Value* c, llvm::Value* vB, llvm::Type* vE,
                               llvm::Value* vStride,
                               llvm::Value* vScalar) -> llvm::Value* {
                if (vScalar) return vScalar;
                llvm::Value* idx = c;
                if (vStride) idx = builder.CreateMul(c, vStride);
                return builder.CreateLoad(
                    vE, target.bufferElementPtr(builder, mod, vB, vE,
                                                builder.CreateZExt(idx, i64)),
                    "epi.cf");
            };
            emitCountedLoop(R, [&](llvm::Value* r) {
                llvm::Value* rv = builder.CreateLoad(
                    rE, target.bufferElementPtr(
                            builder, mod, rB, rE,
                            builder.CreateZExt(r, i64)), "epi.rf");
                emitCountedLoop(C, [&](llvm::Value* c) {
                    llvm::Value* cv = colElem(c, cB, cE, cStride, cS);
                    llvm::Value* lin = builder.CreateAdd(
                        builder.CreateMul(r, llvm::ConstantInt::get(i32, C)),
                        c);
                    llvm::Value* term = builder.CreateFMul(rv, cv);
                    if (scaled) {
                        // toFloat, not coerceTo: the receiver is the int32
                        // accumulator, so this must be sitofp, never a bitcast.
                        llvm::Value* mcv = toFloat(builder.CreateLoad(
                            elem, coopElemPtr(slot, lin)));
                        term = builder.CreateFMul(term, mcv);
                    }
                    if (dual) {
                        llvm::Value* rg = builder.CreateLoad(
                            gE, target.bufferElementPtr(
                                    builder, mod, gB, gE,
                                    builder.CreateZExt(r, i64)),
                            "epi.rg");
                        llvm::Value* cg = colElem(c, hB, hE, hStride, gS);
                        term = builder.CreateFAdd(
                            term, builder.CreateFMul(rg, cg));
                    }
                    llvm::Value* fptr = coopElemPtr(facc, lin);
                    llvm::Value* cur =
                        builder.CreateLoad(facc.elemType, fptr, "epi.cur");
                    builder.CreateStore(builder.CreateFAdd(cur, term), fptr);
                });
            });
            return llvm::ConstantInt::get(i32, 0);
        }
        unsupported("CooperativeMatrix." + name + "() [software]");
    }

    // Assemble a <3 x float> from three scalar expressions (ray origin /
    // direction components), each coerced to f32.
    llvm::Value* makeVec3(const ExpressionPtr& x, const ExpressionPtr& y,
                          const ExpressionPtr& z) {
        auto* v3f = llvm::FixedVectorType::get(llvm::Type::getFloatTy(ctx), 3);
        llvm::Value* v = llvm::PoisonValue::get(v3f);
        v = builder.CreateInsertElement(v, toFloat(lowerExpr(x)), uint64_t(0));
        v = builder.CreateInsertElement(v, toFloat(lowerExpr(y)), uint64_t(1));
        v = builder.CreateInsertElement(v, toFloat(lowerExpr(z)), uint64_t(2),
                                        "ray.vec3");
        return v;
    }

    // Coerce a value to f32 Ã¢ÂÂ texture coords are floats, but an int expression
    // (e.g. a lane index used as a coordinate) is widened via signed conversion.
    llvm::Value* toFloat(llvm::Value* v) {
        llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
        if (v->getType() == f32) return v;
        if (v->getType()->isFloatingPointTy())
            return builder.CreateFPCast(v, f32);
        return builder.CreateSIToFP(v, f32);
    }

    // Math.<fn>(...) inside a kernel. Only the subset that lowers natively on
    // every backend with no device math-library link is admitted here; the rest
    // gets a clean diagnostic. Operates in the argument's FP type, not in f64.
    llvm::Value* lowerMathCall(const std::string& name,
                               const std::shared_ptr<MethodCallExpression>& mc) {
        const auto& args = mc->getParameters();
        llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
        auto asFp = [&](llvm::Value* v) -> llvm::Value* {
            llvm::Type* ty = v->getType();
            if (ty->isFPOrFPVectorTy()) return v;
            llvm::Type* target = f32;
            if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(ty))
                target = llvm::FixedVectorType::get(f32, vt->getNumElements());
            return builder.CreateSIToFP(v, target);       // int -> f32
        };
        static const struct { const char* n; llvm::Intrinsic::ID id; } unary[] = {
            {"sqrt",  llvm::Intrinsic::sqrt},
            {"floor", llvm::Intrinsic::floor},
            {"ceil",  llvm::Intrinsic::ceil},
            {"trunc", llvm::Intrinsic::trunc},
            {"round", llvm::Intrinsic::round},
        };
        for (const auto& u : unary) {
            if (name == u.n) {
                if (args.size() != 1)
                    unsupported("Math." + name + " expects 1 argument");
                llvm::Value* x = asFp(lowerExpr(args[0].expression));
                llvm::Function* fn = llvm::Intrinsic::getOrInsertDeclaration(
                    &mod, u.id, {x->getType()});
                return builder.CreateCall(fn, {x});
            }
        }
        if (name == "abs") {
            if (args.size() != 1) unsupported("Math.abs expects 1 argument");
            llvm::Value* x = lowerExpr(args[0].expression);
            if (x->getType()->isFloatingPointTy()) {
                llvm::Function* fn = llvm::Intrinsic::getOrInsertDeclaration(
                    &mod, llvm::Intrinsic::fabs, {x->getType()});
                return builder.CreateCall(fn, {x});
            }
            llvm::Function* fn = llvm::Intrinsic::getOrInsertDeclaration(
                &mod, llvm::Intrinsic::abs, {x->getType()});
            return builder.CreateCall(fn, {x, llvm::ConstantInt::getFalse(ctx)});
        }
        if (name == "min" || name == "max") {
            if (args.size() != 2)
                unsupported("Math." + name + " expects 2 arguments");
            llvm::Value* a = lowerExpr(args[0].expression);
            llvm::Value* b = lowerExpr(args[1].expression);
            bool fp = a->getType()->isFloatingPointTy()
                   || b->getType()->isFloatingPointTy();
            if (fp) {
                llvm::Type* ft = (a->getType()->isDoubleTy()
                               || b->getType()->isDoubleTy())
                                   ? llvm::Type::getDoubleTy(ctx) : f32;
                auto toFt = [&](llvm::Value* v) -> llvm::Value* {
                    if (v->getType() == ft) return v;
                    if (v->getType()->isFloatingPointTy())
                        return builder.CreateFPCast(v, ft);
                    return builder.CreateSIToFP(v, ft);
                };
                a = toFt(a); b = toFt(b);
                llvm::Intrinsic::ID id = name == "max"
                    ? llvm::Intrinsic::maxnum : llvm::Intrinsic::minnum;
                llvm::Function* fn =
                    llvm::Intrinsic::getOrInsertDeclaration(&mod, id, {ft});
                return builder.CreateCall(fn, {a, b});
            }
            // Pick signed vs unsigned min/max by the operands' signedness - smin
            // on unsigned values is wrong, e.g. umin(0xFFFFFFFF, 1) must be 1.
            llvm::Type* it =
                a->getType()->getIntegerBitWidth()
                    >= b->getType()->getIntegerBitWidth()
                        ? a->getType() : b->getType();
            bool signedOp = exprSigned(args[0].expression) ||
                            exprSigned(args[1].expression);
            if (a->getType() != it)
                a = signedOp ? builder.CreateSExt(a, it) : builder.CreateZExt(a, it);
            if (b->getType() != it)
                b = signedOp ? builder.CreateSExt(b, it) : builder.CreateZExt(b, it);
            llvm::Intrinsic::ID id = name == "max"
                ? (signedOp ? llvm::Intrinsic::smax : llvm::Intrinsic::umax)
                : (signedOp ? llvm::Intrinsic::smin : llvm::Intrinsic::umin);
            llvm::Function* fn =
                llvm::Intrinsic::getOrInsertDeclaration(&mod, id, {it});
            return builder.CreateCall(fn, {a, b});
        }
        if (name == "fma") {
            if (args.size() != 3) unsupported("Math.fma expects 3 arguments");
            llvm::Value* a = asFp(lowerExpr(args[0].expression));
            llvm::Value* b = asFp(lowerExpr(args[1].expression));
            llvm::Value* c = asFp(lowerExpr(args[2].expression));
            llvm::Type* ft = a->getType();
            auto toA = [&](llvm::Value* v) -> llvm::Value* {
                return v->getType() == ft ? v : builder.CreateFPCast(v, ft);
            };
            b = toA(b); c = toA(c);
            llvm::Function* fn = llvm::Intrinsic::getOrInsertDeclaration(
                &mod, llvm::Intrinsic::fma, {ft});
            return builder.CreateCall(fn, {a, b, c});
        }
        static const std::set<std::string> unaryTransc = {
            "sin", "cos", "tan", "asin", "acos", "atan",
            "exp", "exp2", "log", "log2", "log10", "rsqrt"};
        if (unaryTransc.count(name)) {
            if (args.size() != 1)
                unsupported("Math." + name + " expects 1 argument");
            llvm::Value* x = asFp(lowerExpr(args[0].expression));
            return target.transcendental(builder, mod, name, {x});
        }
        if (name == "pow" || name == "atan2") {
            if (args.size() != 2)
                unsupported("Math." + name + " expects 2 arguments");
            llvm::Value* a = asFp(lowerExpr(args[0].expression));
            llvm::Value* b = asFp(lowerExpr(args[1].expression));
            if (a->getType()->isVectorTy() && !b->getType()->isVectorTy())
                b = vecops::splat(builder, b,
                    llvm::cast<llvm::FixedVectorType>(a->getType())->getNumElements());
            else if (b->getType()->isVectorTy() && !a->getType()->isVectorTy())
                a = vecops::splat(builder, a,
                    llvm::cast<llvm::FixedVectorType>(b->getType())->getNumElements());
            else if (b->getType() != a->getType())
                b = builder.CreateFPCast(b, a->getType());
            return target.transcendental(builder, mod, name, {a, b});
        }
        unsupported("Math." + name + " is not available in a kernel on device");
    }

    // A type argument a helper call names: a kernel's or its class template's type
    // parameter is rebound to the instantiation's argument (`beats<E>` in `argmax<float32>`
    // is `beats<float32>`); a concrete type passes through.
    CajetaTypePtr bindHelperTypeArg(const CajetaTypePtr& t) {
        if (!t) return t;
        if (deviceScalarType(t, ctx) || deviceVectorType(t, ctx)) return t;
        const std::string canon = t->toCanonical();
        if (bodyMethod_) {
            const auto& tps = bodyMethod_->getMethodTypeParameters();
            const auto& targs = bodyMethod_->getMethodTypeArguments();
            for (std::size_t i = 0; i < tps.size() && i < targs.size(); ++i)
                if (tps[i].name == canon && targs[i]) return targs[i];
        }
        if (cls) {
            CajetaClassPtr origin = cls->getTemplateOrigin();
            const auto& tps = origin ? origin->getTypeParameters() : cls->getTypeParameters();
            const auto& targs = cls->getTypeArguments();
            for (std::size_t i = 0; i < tps.size() && i < targs.size(); ++i)
                if (tps[i].name == canon && targs[i]) return targs[i];
        }
        return t;
    }

    // Instantiate a generic @Device helper for a call from a kernel. The call's explicit
    // type arguments bind it (`D.beats<E>(...)`, with `E` rebound to the kernel's argument);
    // a call without them is refused by name, since a kernel body's arguments carry no
    // host-resolved types to infer from.
    MethodPtr instantiateDeviceHelper(const MethodPtr& m,
                                      const std::shared_ptr<MethodCallExpression>& mc) {
        const auto& tps = m->getMethodTypeParameters();
        const auto& explicitArgs = mc->getExplicitMethodTypeArgs();
        if (explicitArgs.size() != tps.size())
            unsupported("@Device helper " + m->getName() + " is generic over " +
                        std::to_string(tps.size()) + " type parameter(s); a kernel calls it "
                        "with explicit type arguments (`" + m->getName() + "<E>(...)`)");
        std::vector<CajetaTypePtr> targs;
        targs.reserve(tps.size());
        for (std::size_t i = 0; i < tps.size(); ++i) {
            CajetaTypePtr bound = bindHelperTypeArg(explicitArgs[i]);
            const bool constArg = tps[i].isNonType &&
                std::dynamic_pointer_cast<CajetaConstantType>(bound) != nullptr;
            if (!bound || (!constArg && !deviceScalarType(bound, ctx) && !deviceVectorType(bound, ctx) &&
                           !std::dynamic_pointer_cast<CajetaClass>(bound)))
                unsupported("@Device helper " + m->getName() + ": type argument '" +
                            (explicitArgs[i] ? explicitArgs[i]->toCanonical() : std::string("?")) +
                            "' for `" + tps[i].name + "` is not a device type here");
            targs.push_back(bound);
        }
        MethodPtr inst = m->instantiateMethodTemplate(targs);
        if (!inst) unsupported("@Device helper " + m->getName() + ": instantiation failed");
        // The captured source starts after the modifiers, so the instantiation takes the
        // template's annotations here (as a kernel instantiation does).
        if (!inst->findAnnotation("Device"))
            for (auto& ann : m->getAnnotationInstances()) inst->addAnnotationInstance(ann);
        return inst;
    }

    // Resolve `name(args)` / `Cls.name(args)` to a @Device method by name and
    // arity. Unqualified and `Self.helper(...)` resolve in the kernel's own
    // class; `OtherClass.helper(...)` resolves cross-class via the canonicalMap.
    // The class a type parameter of the kernel's class template is bound to, or null.
    CajetaClassPtr typeArgumentNamed(const std::string& recv) {
        if (!cls) return nullptr;
        CajetaClassPtr origin = cls->getTemplateOrigin();
        const auto& tps = origin ? origin->getTypeParameters() : cls->getTypeParameters();
        const auto& targs = cls->getTypeArguments();
        for (std::size_t i = 0; i < tps.size() && i < targs.size(); ++i)
            if (!tps[i].isNonType && tps[i].name == recv)
                return std::dynamic_pointer_cast<CajetaClass>(targs[i]);
        return nullptr;
    }

    // The `@Device` method `name` of the class of piece `recv` (a parameter, or `this`) taking the
    // call's arguments; null when `recv` is not a piece or its class has none.
    // Whether `recv` names a type parameter of the kernel's class template: a piece's static function.
    bool namesTypeParameter(const std::string& recv) {
        if (!cls || recv.empty()) return false;
        CajetaClassPtr origin = cls->getTemplateOrigin();
        for (auto& tp : (origin ? origin : cls)->getTypeParameters())
            if (!tp.isNonType && tp.name == recv) return true;
        return false;
    }

    // A device scalar as a refusal names it; a piece function's result names the function too.
    std::string givenTypeWord(llvm::Value* v) {
        auto from = pieceResults.find(v);
        if (from != pieceResults.end() && from->second && from->second->getReturnType())
            return from->second->getReturnType()->toCanonical() + ", which `" + from->second->getName() + "` returns";
        llvm::Type* t = v->getType();
        if (t->isIntegerTy() && !t->isIntegerTy(1)) return "int" + std::to_string(t->getIntegerBitWidth());
        return armTypeWord(t);
    }

    // kernel-patterns 16.7: a piece's functions agree on their types; nothing is converted between them.
    [[noreturn]] void pieceTypesRefused(const MethodPtr& m, const std::string& what) {
        unsupported("piece " + (m->getParent() ? m->getParent()->toCanonical() : std::string("?")) + ": `"
                    + m->getName() + "` " + what + "; a piece's functions must agree on their types, and a "
                    "kernel converts nothing between them");
    }

    MethodPtr pieceMethod(const std::string& recv, const std::string& name,
                          const std::shared_ptr<MethodCallExpression>& mc) {
        auto it = pieceParams.find(recv);
        if (it == pieceParams.end() || !it->second || !deviceFns) return nullptr;
        std::size_t argc = mc->getParameters().size();
        MethodPtr pick;
        for (auto& m : it->second->getMethodList()) {
            if (!m || m->getName() != name || !isDevice(*m)) continue;
            std::size_t formals = 0;
            for (auto& p : m->getParameterList()) if (p && p->getName() != "this") ++formals;
            if (formals != argc) continue;
            if (pick)
                unsupported("`" + recv + "." + name + "()`: " + it->second->toCanonical() + " has several @Device "
                            "methods " + name + " taking " + std::to_string(argc) + " argument(s)");
            pick = m;
        }
        if (pick) deviceOverloads.clear();
        return pick;
    }

    // The @Device methods of the last {@link resolveDeviceMethod}'s name and arity in the class it found them in.
    std::vector<MethodPtr> deviceOverloads;

    // The one of `deviceOverloads` whose formals, all scalars, are `argv`'s device types; null when none or several are.
    MethodPtr overloadFor(const std::vector<llvm::Value*>& argv) {
        MethodPtr pick;
        for (auto& cand : deviceOverloads) {
            if (!cand || cand->isMethodTemplate()) return nullptr;
            unsigned i = 0;
            bool same = true;
            for (auto& p : cand->getParameterList()) {
                if (!p || p->getName() == "this") continue;
                llvm::Type* want = deviceScalarType(p->getType(), ctx);
                if (!want) return nullptr;
                if (i >= argv.size() || !argv[i] || argv[i]->getType() != want) same = false;
                ++i;
            }
            if (!same) continue;
            if (pick) return nullptr;
            pick = cand;
        }
        return pick;
    }

    MethodPtr resolveDeviceMethod(
            const std::string& recv, const std::string& name,
            const std::shared_ptr<MethodCallExpression>& mc) {
        if (!deviceFns) return nullptr;
        unsigned argc = (unsigned) mc->getParameters().size();
        deviceOverloads.clear();
        auto findIn = [&](const std::shared_ptr<CajetaClass>& c) -> MethodPtr {
            if (!c) return nullptr;
            std::vector<MethodPtr> all;
            for (auto& kv : c->getMethods()) {
                const MethodPtr& m = kv.second;
                if (!m || m->getName() != name || !(isDevice(*m) || hasTargetArms(*m))) continue;
                unsigned formals = 0;
                for (auto& p : m->getParameterList()) if (p && p->getName() != "this") ++formals;
                if (formals == argc) all.push_back(m);
            }
            if (all.empty()) return nullptr;
            deviceOverloads = all;
            return all.front();
        };
        std::string simpleSelf;
        if (cls) {
            CajetaClassPtr origin = cls->getTemplateOrigin();
            std::string q = (origin ? origin : cls)->toCanonical();
            simpleSelf = q.substr(q.find_last_of('.') + 1);
            if (recv.empty() || recv == simpleSelf) {
                if (auto m = findIn(cls)) return m;
                if (recv.empty()) return nullptr;  // unqualified Ã¢ÂÂ same-class only
            }
        }
        if (recv.empty()) return nullptr;
        // A receiver naming a type parameter of the kernel's class template resolves to
        // the instantiation's argument: `E.apply` in `Fused<BiasRelu>` is BiasRelu.apply.
        if (cls) {
            CajetaClassPtr origin = cls->getTemplateOrigin();
            const auto& tps = origin ? origin->getTypeParameters() : cls->getTypeParameters();
            const auto& targs = cls->getTypeArguments();
            for (std::size_t i = 0; i < tps.size() && i < targs.size(); ++i) {
                if (tps[i].isNonType || tps[i].name != recv) continue;
                if (auto m = findIn(std::dynamic_pointer_cast<CajetaClass>(targs[i]))) return m;
            }
        }
        for (auto& kv : CajetaType::getCanonicalMap()) {
            auto c = std::dynamic_pointer_cast<CajetaClass>(kv.second);
            if (!c) continue;
            std::string canon = c->toCanonical();
            std::string simple = canon.substr(canon.find_last_of('.') + 1);
            if ((simple == recv || canon == recv) && simple != simpleSelf)
                if (auto m = findIn(c)) return m;
        }
        return nullptr;
    }

    // Lower a @Device method to a device function (scalar params + scalar/void
    // return), cached. alwaysinline so every backend folds the call away. A
    // nullptr cache entry means it's mid-lowering Ã¢ÂÂ a recursive call (rejected).
    // ----- The escape hatch (spec §5, §7.5) -----

    // The backends a helper names arms for, for a refusal: "nvptx, amdgpu".
    static std::string targetArmList(const MethodPtr& m) {
        std::string out;
        for (const char* ann : {XpuAttr::TargetIntrinsic, XpuAttr::TargetAsm}) {
            auto a = m->findAnnotation(ann);
            if (!a) continue;
            for (auto& arg : a->getArgs()) {
                const std::string& k = arg.name;
                if (k.size() > 11 && k.compare(k.size() - 11, 11, "Constraints") == 0) continue;
                if (!out.empty()) out += ", ";
                out += k;
            }
        }
        return out.empty() ? std::string("no backend") : out;
    }

    // A type as a refusal names it: the cajeta primitive the LLVM type carries.
    static std::string armTypeWord(llvm::Type* t) {
        if (t->isFloatTy()) return "float32";
        if (t->isDoubleTy()) return "float64";
        if (t->isHalfTy()) return "float16";
        if (t->isBFloatTy()) return "bfloat16";
        if (t->isIntegerTy(1)) return "boolean";
        if (t->isIntegerTy()) return "a " + std::to_string(t->getIntegerBitWidth()) + "-bit integer";
        if (t->isVectorTy()) {
            std::string s;
            llvm::raw_string_ostream os(s);
            t->print(os);
            return "Vector " + os.str();
        }
        return "an operand of another type";
    }

    // The helper's arm for this backend, lowered as `hfn`'s whole body: a
    // typed call of the LLVM intrinsic @TargetIntrinsic names, or the inline
    // assembly @TargetAsm names with its constraints checked at the boundary.
    // False when the helper names no arm for this backend; a named arm that
    // does not check out refuses the kernel.
    bool lowerTargetArm(const MethodPtr& m, llvm::Function* hfn,
                        const std::vector<LoweringTarget::KernelParam>& params) {
        auto intr = m->findAnnotation(XpuAttr::TargetIntrinsic);
        auto asmA = m->findAnnotation(XpuAttr::TargetAsm);
        if (!intr && !asmA) return false;
        const std::string be = target.name();
        const std::string iname = intr ? intr->getString(be) : std::string();
        const std::string tmpl = asmA ? asmA->getString(be) : std::string();
        if (iname.empty() && tmpl.empty()) return false;
        const std::string who = "helper '" + m->getName() + "'";
        for (auto& p : params)
            if (p.isBuffer || p.isFragment || p.isShared || p.isTexture || p.isImage ||
                p.isSampler || p.isAccelStruct)
                unsupported(who + ": the " + be + " arm takes scalar and Vector "
                            "operands, and '" + p.name + "' is neither");
        llvm::FunctionType* fnTy = hfn->getFunctionType();
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "arm", hfn));
        std::vector<llvm::Value*> args;
        for (auto& a : hfn->args()) args.push_back(&a);
        llvm::Value* r = nullptr;
        if (!iname.empty()) {
            llvm::Intrinsic::ID id = llvm::Intrinsic::lookupIntrinsicID(iname);
            if (id == llvm::Intrinsic::not_intrinsic)
                unsupported(who + ": '" + iname + "' is not an LLVM intrinsic "
                            "(@TargetIntrinsic " + be + ")");
            llvm::SmallVector<llvm::Type*, 4> overloads;
            std::string why;
            llvm::raw_string_ostream os(why);
            if (!llvm::Intrinsic::isSignatureValid(id, fnTy, overloads, os)) {
                std::string sig;
                llvm::raw_string_ostream ss(sig);
                fnTy->print(ss);
                unsupported(who + " declares " + ss.str() + ", which is not a "
                            "signature of '" + iname + "': " + os.str());
            }
            llvm::Function* callee = llvm::Intrinsic::getOrInsertDeclaration(&mod, id, overloads);
            r = b.CreateCall(callee, args);
        } else {
            const std::string cons = asmA->getString(be + "Constraints");
            llvm::InlineAsm::ConstraintInfoVector infos = llvm::InlineAsm::ParseConstraints(cons);
            unsigned outs = 0, ins = 0;
            for (auto& ci : infos) {
                if (ci.Type == llvm::InlineAsm::isOutput) ++outs;
                else if (ci.Type == llvm::InlineAsm::isInput) ++ins;
            }
            const unsigned wantOut = fnTy->getReturnType()->isVoidTy() ? 0 : 1;
            if (outs != wantOut || ins != args.size())
                unsupported(who + ": the " + be + " arm has " + std::to_string(wantOut) +
                            " result and " + std::to_string(args.size()) + " operand(s), "
                            "but its constraint list '" + cons + "' names " +
                            std::to_string(outs) + " output(s) and " + std::to_string(ins) +
                            " input(s) (" + be + "Constraints)");
            unsigned ai = 0;
            for (auto& ci : infos) {
                llvm::Type* t;
                std::string what;
                if (ci.Type == llvm::InlineAsm::isOutput) {
                    t = fnTy->getReturnType();
                    what = "the result";
                } else if (ci.Type == llvm::InlineAsm::isInput) {
                    t = args[ai]->getType();
                    what = "operand '" + params[ai].name + "'";
                    ++ai;
                } else {
                    continue;
                }
                const std::string code = ci.Codes.empty() ? std::string() : ci.Codes[0];
                std::string why;
                if (!target.asmConstraintAdmits(code, t, why))
                    unsupported(who + ": " + what + " (" + armTypeWord(t) +
                                ") does not match its " + be + " constraint '" +
                                (ci.Type == llvm::InlineAsm::isOutput ? "=" : "") + code +
                                "': " + why);
            }
            if (llvm::Error err = llvm::InlineAsm::verify(fnTy, cons))
                unsupported(who + ": the " + be + " arm's constraints '" + cons +
                            "' do not fit its signature: " + llvm::toString(std::move(err)));
            auto* ia = llvm::InlineAsm::get(fnTy, tmpl, cons, /*hasSideEffects=*/true);
            r = b.CreateCall(ia, args);
        }
        if (fnTy->getReturnType()->isVoidTy()) b.CreateRetVoid();
        else b.CreateRet(r);
        return true;
    }

    llvm::Function* lowerDeviceFn(const MethodPtr& m) {

        std::vector<LoweringTarget::KernelParam> params = collectParams(m, ctx);
        std::vector<llvm::Type*> tys;
        tys.reserve(params.size());
        bool takesFragment = false;
        for (auto& p : params) {
            if (p.isFragment) {
                takesFragment = true;
                tys.push_back(llvm::PointerType::get(ctx, target.allocaAddressSpace()));
            } else if (p.isShared) {
                tys.push_back(llvm::PointerType::get(ctx, kSharedAS));
            } else {
                tys.push_back(p.isBuffer ? target.bufferParamType(mod, p.type)
                                         : p.type);
            }
        }
        // A helper that takes a fragment is lowered under the CALLER's tile
        // tier (native, or the software tile at the caller's wave width), so
        // its slot layout is the caller's; one function per tier.
        std::string tierSig;
        if (takesFragment)
            tierSig = coopDistributeW ? ".w" + std::to_string(coopDistributeW)
                                          + (coopLayoutFloor ? "f" + std::to_string(coopLayoutFloor) : "")
                                      : (coopStraddleDemote ? ".sw" : ".nat");
        DeviceFnKey key{m.get(), tierSig};
        if (auto it = deviceFns->find(key); it != deviceFns->end()) {
            if (!it->second) unsupported("recursive @Device call");
            return it->second;
        }
        (*deviceFns)[key] = nullptr;            // mark in-progress
        llvm::Type* retTy = nullptr;
        if (auto rt = m->getReturnType()) {
            retTy = deviceScalarType(rt, ctx);
            if (!retTy) retTy = deviceVectorType(rt, ctx);     // Vector<T,N>-returning
            if (!retTy && rt->isValueType())
                retTy = deviceStructInfo(rt, ctx).type;
        }
        if (!retTy) retTy = llvm::Type::getVoidTy(ctx);
        auto owner = m->getParent() ? m->getParent() : cls;
        auto* fnTy = llvm::FunctionType::get(retTy, tys, /*vararg=*/false);
        std::string fname = "__cajeta_xpu_dev." +
            (owner ? owner->toCanonical() + "." : std::string()) + m->getName() +
            tierSig;
        auto* hfn = llvm::Function::Create(
            fnTy, llvm::GlobalValue::InternalLinkage, fname, &mod);
        hfn->addFnAttr(llvm::Attribute::AlwaysInline);
        // A helper is built for its caller's wave: without the caller's pin it took the
        // target's default width and was not inlined.
        if (fn->hasFnAttribute("target-features"))
            hfn->addFnAttr(fn->getFnAttribute("target-features"));
        unsigned i = 0;
        for (auto& p : params) hfn->getArg(i++)->setName(p.name);

        // The escape hatch: an arm named for this backend IS the body. With
        // no arm and no body there is nothing to lower, by name.
        if (lowerTargetArm(m, hfn, params)) {
            (*deviceFns)[key] = hfn;
            return hfn;
        }
        if (!m->getBlock())
            unsupported("helper '" + m->getName() + "' has no " +
                        std::string(target.name()) + " arm and no portable arm (a "
                        "body); it names arms for " + targetArmList(m));

        DeviceLowerer sub(mod, hfn, target);
        sub.setParams(params);
        sub.setParamsAsArgs(true);   // helper params are plain fn args
        sub.setDeviceContext(owner, deviceFns);
        sub.setBlockLimit(blockLimit_);
        sub.setDeepUnfused(deepUnfused_);
        sub.setStagingSubgroups(stagingSubgroups_);
        if (takesFragment) sub.inheritCoopState(coopDistributeW, coopStraddleDemote, coopLayoutFloor);
        sub.lowerBody(m);

        (*deviceFns)[key] = hfn;
        return hfn;
    }

    // This kernel's per-subgroup staging tiles for `elemTy`, one 16 x 16 tile per declared wave or
    // per subgroup the block limit allows, shared by every staged element access in the module.
    llvm::GlobalVariable* stagingTiles(llvm::Type* elemTy, unsigned cells) {
        std::string tag;
        llvm::raw_string_ostream os(tag);
        elemTy->print(os);
        os.flush();
        const std::string gname = "cajeta_cmstage_" + tag;
        const uint64_t slots = stagingSubgroups_ ? stagingSubgroups_
            : (blockLimit_ + target.stagedElementWaveWidth() - 1) / target.stagedElementWaveWidth();
        if (auto* gv = mod.getGlobalVariable(gname, true)) {
            auto* at = llvm::cast<llvm::ArrayType>(gv->getValueType());
            if (at->getNumElements() < slots * cells)
                unsupported("CooperativeMatrix element staging: a " + std::to_string(cells) +
                            "-cell tile needs more staging than the module's first one sized");
            if (!stagingBehindLaneMap_) gv->addAttribute(LoweringTarget::kStagingUnconditional);
            return gv;
        }
        auto* arrTy = llvm::ArrayType::get(elemTy, slots * cells);
        auto* gv = new llvm::GlobalVariable(
            mod, arrTy, false, llvm::GlobalValue::InternalLinkage,
            llvm::UndefValue::get(arrTy), gname, nullptr,
            llvm::GlobalValue::NotThreadLocal, kSharedAS);
        gv->setAlignment(llvm::MaybeAlign(16));
        if (!stagingBehindLaneMap_) gv->addAttribute(LoweringTarget::kStagingUnconditional);
        return gv;
    }

    // The staging tile of `s` for this subgroup: its base element pointer and lane's first cell.
    struct StagedTile { llvm::GlobalVariable* gv; llvm::Value* base; llvm::Value* tile;
                        llvm::Value* lane; unsigned w, n; };
    StagedTile stagedTile(llvm::Type* elemTy, unsigned cells, unsigned span) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        fn->addFnAttr("cajeta.layout-wave", std::to_string(target.stagedElementWaveWidth()));
        StagedTile t;
        t.w = target.stagedElementWaveWidth();
        t.n = cells / t.w;
        t.gv = stagingTiles(elemTy, span);
        llvm::Value* sub = builder.CreateZExtOrTrunc(target.subgroupIndex(builder, mod), i32);
        t.base = builder.CreateMul(sub, builder.getInt32(span), "cm.stage.base");
        t.tile = builder.CreateInBoundsGEP(t.gv->getValueType(), t.gv,
                                           {builder.getInt32(0), t.base}, "cm.stage");
        t.lane = builder.CreateZExtOrTrunc(target.waveLaneId(builder, mod), i32);
        return t;
    }

    llvm::Value* stagedCell(const StagedTile& t, llvm::Value* offset) {
        return builder.CreateInBoundsGEP(t.gv->getValueType(), t.gv,
            {builder.getInt32(0), builder.CreateAdd(t.base, offset)}, "cm.stage.cell");
    }

    // This lane's cells of native tile `s` (element e is cell e * W + lane), as a vector.
    llvm::Value* stagedLanes(const CoopMatrixSlot& s) {
        const unsigned cells = s.rows * s.cols;
        const unsigned w = target.stagedElementWaveWidth();
        if (llvm::Value* holds = target.coopMatrixLaneMapHolds(builder, mod, s.elemType, s.rows,
                                                              s.cols, s.use)) {
            llvm::BasicBlock* regBB = llvm::BasicBlock::Create(ctx, "cm.lanes.reg", fn);
            llvm::BasicBlock* stgBB = llvm::BasicBlock::Create(ctx, "cm.lanes.stage", fn);
            llvm::BasicBlock* joinBB = llvm::BasicBlock::Create(ctx, "cm.lanes.join", fn);
            builder.CreateCondBr(holds, regBB, stgBB);
            builder.SetInsertPoint(regBB);
            llvm::Value* m = builder.CreateLoad(s.matrixType, s.alloca, "cm.lanes.val");
            llvm::Value* reg = llvm::PoisonValue::get(
                llvm::FixedVectorType::get(s.elemType, cells / w));
            for (unsigned e = 0; e < cells / w; ++e)
                reg = builder.CreateInsertElement(
                    reg, target.coopMatrixLaneGet(builder, mod, m, e, s.elemType), e);
            llvm::BasicBlock* regEnd = builder.GetInsertBlock();
            builder.CreateBr(joinBB);
            builder.SetInsertPoint(stgBB);
            stagingBehindLaneMap_ = true;
            llvm::Value* stg = stagedLanesThroughMemory(s);
            stagingBehindLaneMap_ = false;
            llvm::BasicBlock* stgEnd = builder.GetInsertBlock();
            builder.CreateBr(joinBB);
            builder.SetInsertPoint(joinBB);
            llvm::PHINode* phi = builder.CreatePHI(reg->getType(), 2, "cm.lanes");
            phi->addIncoming(reg, regEnd);
            phi->addIncoming(stg, stgEnd);
            return phi;
        }
        return stagedLanesThroughMemory(s);
    }

    // stagedLanes through this subgroup's staging tile in workgroup memory (spec 4.2).
    llvm::Value* stagedLanesThroughMemory(const CoopMatrixSlot& s) {
        const unsigned cells = s.rows * s.cols;
        StagedTile t = stagedTile(s.elemType, cells, cells);
        llvm::Value* v = builder.CreateLoad(s.matrixType, s.alloca, "cm.stage.val");
        target.coopMatrixStore(builder, mod, t.tile, v, builder.getInt32(0),
                               builder.getInt32(s.cols), s.rows, s.cols, s.use);
        target.subgroupBarrier(builder, mod);
        llvm::Value* out = llvm::PoisonValue::get(llvm::FixedVectorType::get(s.elemType, t.n));
        for (unsigned e = 0; e < t.n; ++e) {
            llvm::Value* cell = builder.CreateAdd(builder.getInt32(e * t.w), t.lane);
            out = builder.CreateInsertElement(
                out, builder.CreateLoad(s.elemType, stagedCell(t, cell), "cm.lane"), e);
        }
        target.subgroupBarrier(builder, mod);
        return out;
    }

    // Writes this lane's cells `vec` of native tile `s` and reloads the tile from them.
    void stagedStoreLanes(const CoopMatrixSlot& s, llvm::Value* vec) {
        const unsigned cells = s.rows * s.cols;
        const unsigned w = target.stagedElementWaveWidth();
        if (llvm::Value* holds = target.coopMatrixLaneMapHolds(builder, mod, s.elemType, s.rows,
                                                              s.cols, s.use)) {
            llvm::BasicBlock* regBB = llvm::BasicBlock::Create(ctx, "cm.setlanes.reg", fn);
            llvm::BasicBlock* stgBB = llvm::BasicBlock::Create(ctx, "cm.setlanes.stage", fn);
            llvm::BasicBlock* joinBB = llvm::BasicBlock::Create(ctx, "cm.setlanes.join", fn);
            builder.CreateCondBr(holds, regBB, stgBB);
            builder.SetInsertPoint(regBB);
            llvm::Value* m = builder.CreateLoad(s.matrixType, s.alloca, "cm.setlanes.val");
            for (unsigned e = 0; e < cells / w; ++e)
                m = target.coopMatrixLaneSet(builder, mod, m,
                                             builder.CreateExtractElement(vec, e), e);
            builder.CreateStore(m, s.alloca);
            builder.CreateBr(joinBB);
            builder.SetInsertPoint(stgBB);
            stagingBehindLaneMap_ = true;
            stagedStoreLanesThroughMemory(s, vec);
            stagingBehindLaneMap_ = false;
            builder.CreateBr(joinBB);
            builder.SetInsertPoint(joinBB);
            return;
        }
        stagedStoreLanesThroughMemory(s, vec);
    }

    // stagedStoreLanes through this subgroup's staging tile in workgroup memory (spec 4.2).
    void stagedStoreLanesThroughMemory(const CoopMatrixSlot& s, llvm::Value* vec) {
        const unsigned cells = s.rows * s.cols;
        StagedTile t = stagedTile(s.elemType, cells, cells);
        for (unsigned e = 0; e < t.n; ++e) {
            llvm::Value* cell = builder.CreateAdd(builder.getInt32(e * t.w), t.lane);
            builder.CreateStore(builder.CreateExtractElement(vec, e), stagedCell(t, cell));
        }
        target.subgroupBarrier(builder, mod);
        llvm::Value* back = target.coopMatrixLoad(builder, mod, t.tile, builder.getInt32(0),
                                                  builder.getInt32(s.cols), s.matrixType,
                                                  s.rows, s.cols, s.use);
        builder.CreateStore(back, s.alloca);
        target.subgroupBarrier(builder, mod);
    }

    // fromWords through the staging tile: lane L's 16 bytes are column L mod 16, column-major
    // with stride 16 (nvptx's placement); the half-wave duplicates land in a second, unread tile.
    void stagedFromWords(const CoopMatrixSlot& s, llvm::Value* const w[4]) {
        if (s.rows != 16 || s.cols != 16)
            unsupported("CooperativeMatrix.fromWords: staging is established for the 16x16 "
                        "int8 operand only");
        llvm::Type* i8 = llvm::Type::getInt8Ty(ctx);
        StagedTile t = stagedTile(i8, 256, 512);
        llvm::Value* col = builder.CreateAnd(t.lane, builder.getInt32(15), "fw.col");
        llvm::Value* half = builder.CreateLShr(t.lane, builder.getInt32(4), "fw.half");
        llvm::Value* at = builder.CreateAdd(builder.CreateMul(half, builder.getInt32(256)),
                                            builder.CreateMul(col, builder.getInt32(16)), "fw.at");
        for (unsigned k = 0; k < 4; ++k)
            for (unsigned j = 0; j < 4; ++j) {
                llvm::Value* byte = builder.CreateTrunc(
                    builder.CreateLShr(w[k], builder.getInt32(8 * j)), i8, "fw.byte");
                builder.CreateStore(byte, stagedCell(t, builder.CreateAdd(
                                                         at, builder.getInt32(4 * k + j))));
            }
        target.subgroupBarrier(builder, mod);
        llvm::Value* frag = target.coopMatrixLoad(builder, mod, t.tile, builder.getInt32(1),
                                                  builder.getInt32(16), s.matrixType,
                                                  s.rows, s.cols, s.use);
        builder.CreateStore(frag, s.alloca);
        target.subgroupBarrier(builder, mod);
    }

    // acc.storeAs<U> on a native tile with no lane map (vulkan; coop-converting-store
    // decision 3): this lane's elements come out of the subgroup's staging tile, and each
    // is converted as the scalar cast does and stored at its cell. The cell's pointer is
    // taken from the buffer's root, since a GEP off a tile pointer does not step on spirv.
    template <typename Args>
    llvm::Value* lowerStagedStoreAs(const CoopMatrixSlot& slot, const Args& args,
                                    llvm::Type* u) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        const unsigned W = target.stagedElementWaveWidth();
        const unsigned cells = slot.rows * slot.cols;
        if (cells == 0 || cells % W != 0)
            unsupported("CooperativeMatrix.storeAs: a " + std::to_string(slot.rows) + "x" +
                        std::to_string(slot.cols) + " tile does not divide over " +
                        std::to_string(W) + " lanes");
        llvm::Value* base = nullptr;
        llvm::Type* bElem = nullptr;
        if (!resolveBufferBase(args[0].expression, base, bElem))
            unsupported("CooperativeMatrix.storeAs: argument must be a Buffer kernel "
                        "parameter or a Shared tile");
        llvm::Value* offset = coerceTo(lowerExpr(args[1].expression), i32);
        llvm::Value* layout = coerceTo(lowerExpr(args[2].expression), i32);
        llvm::Value* stride = coerceTo(lowerExpr(args[3].expression), i32);
        llvm::Value* lanes = stagedLanes(slot);
        llvm::Value* lane = builder.CreateZExtOrTrunc(target.waveLaneId(builder, mod), i32);
        llvm::Value* rowMajor = builder.CreateICmpEQ(layout, builder.getInt32(0));
        for (unsigned e = 0; e < cells / W; ++e) {
            llvm::Value* cell = builder.CreateAdd(builder.getInt32(e * W), lane, "sa.cell");
            llvm::Value* r = builder.CreateUDiv(cell, builder.getInt32(slot.cols), "sa.row");
            llvm::Value* c = builder.CreateURem(cell, builder.getInt32(slot.cols), "sa.col");
            llvm::Value* at = builder.CreateSelect(
                rowMajor, builder.CreateAdd(builder.CreateMul(r, stride), c),
                builder.CreateAdd(builder.CreateMul(c, stride), r));
            llvm::Value* idx = maybeSwizzle(
                base, builder.CreateZExt(builder.CreateAdd(offset, at), i64));
            builder.CreateStore(
                builder.CreateFPTrunc(builder.CreateExtractElement(lanes, (uint64_t) e), u,
                                      "sa.cvt"),
                target.bufferElementPtr(builder, mod, base, bElem, idx));
        }
        return llvm::ConstantInt::get(i32, 0);
    }

    // elements/row/col/get/set on a native tile with no lane map: lane L's element e is cell
    // e * W + L of the row-major tile, read and written through this subgroup's staging tile.
    template <typename Args>
    llvm::Value* lowerStagedElement(const std::string& name, const Args& args,
                                    const CoopMatrixSlot& slot, const std::string& recv) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        const unsigned W = target.stagedElementWaveWidth();
        fn->addFnAttr("cajeta.layout-wave", std::to_string(W));
        const unsigned cells = slot.rows * slot.cols;
        if (cells == 0 || cells % W != 0)
            unsupported("CooperativeMatrix." + name + ": a " + std::to_string(slot.rows) + "x" +
                        std::to_string(slot.cols) + " tile does not divide over " +
                        std::to_string(W) + " lanes");
        if (name == "elements") {
            if (!args.empty()) unsupported("CooperativeMatrix.elements takes no arguments");
            return llvm::ConstantInt::get(i32, cells / W);
        }
        if (args.empty()) unsupported("CooperativeMatrix." + name + " expects (i, ...)");
        llvm::Value* e = coerceTo(lowerExpr(args[0].expression), i32, false);
        llvm::Value* lane = builder.CreateZExtOrTrunc(target.waveLaneId(builder, mod), i32);
        llvm::Value* cell = builder.CreateAdd(builder.CreateMul(e, builder.getInt32(W)), lane,
                                              "cm.cell");
        if (name == "row") return builder.CreateUDiv(cell, builder.getInt32(slot.cols), "cm.row");
        if (name == "col") return builder.CreateURem(cell, builder.getInt32(slot.cols), "cm.col");
        llvm::Value* nv = nullptr;
        if (name == "set") {
            if (args.size() != 2) unsupported("CooperativeMatrix.set expects (i, value)");
            nv = coerceTo(lowerExpr(args[1].expression), slot.elemType, slot.elemSigned);
        }
        if (name != "get" && name != "set") unsupported("CooperativeMatrix." + name + "()");
        if (name == "get" && args.size() != 1) unsupported("CooperativeMatrix.get expects (i)");
        if (llvm::Value* holds = target.coopMatrixLaneMapHolds(builder, mod, slot.elemType,
                                                              slot.rows, slot.cols, slot.use)) {
            llvm::BasicBlock* regBB = llvm::BasicBlock::Create(ctx, "cm.elem.reg", fn);
            llvm::BasicBlock* stgBB = llvm::BasicBlock::Create(ctx, "cm.elem.stage", fn);
            llvm::BasicBlock* joinBB = llvm::BasicBlock::Create(ctx, "cm.elem.join", fn);
            builder.CreateCondBr(holds, regBB, stgBB);
            builder.SetInsertPoint(regBB);
            llvm::Value* m = builder.CreateLoad(slot.matrixType, slot.alloca, recv + ".lanes");
            llvm::Value* regGet = nullptr;
            if (name == "get") {
                llvm::Value* lanes = llvm::PoisonValue::get(
                    llvm::FixedVectorType::get(slot.elemType, cells / W));
                for (unsigned k = 0; k < cells / W; ++k)
                    lanes = builder.CreateInsertElement(
                        lanes, target.coopMatrixLaneGet(builder, mod, m, k, slot.elemType), k);
                regGet = builder.CreateExtractElement(lanes, e, "cm.get");
            } else {
                for (unsigned k = 0; k < cells / W; ++k) {
                    llvm::Value* old = target.coopMatrixLaneGet(builder, mod, m, k, slot.elemType);
                    llvm::Value* pick = builder.CreateSelect(
                        builder.CreateICmpEQ(e, builder.getInt32(k)), nv, old);
                    m = target.coopMatrixLaneSet(builder, mod, m, pick, k);
                }
                builder.CreateStore(m, slot.alloca);
            }
            llvm::BasicBlock* regEnd = builder.GetInsertBlock();
            builder.CreateBr(joinBB);
            builder.SetInsertPoint(stgBB);
            stagingBehindLaneMap_ = true;
            llvm::Value* stg = lowerStagedElementThroughMemory(name, slot, recv, cell, nv);
            stagingBehindLaneMap_ = false;
            llvm::BasicBlock* stgEnd = builder.GetInsertBlock();
            builder.CreateBr(joinBB);
            builder.SetInsertPoint(joinBB);
            if (name != "get") return llvm::ConstantInt::get(i32, 0);
            llvm::PHINode* phi = builder.CreatePHI(slot.elemType, 2, "cm.get");
            phi->addIncoming(regGet, regEnd);
            phi->addIncoming(stg, stgEnd);
            return phi;
        }
        return lowerStagedElementThroughMemory(name, slot, recv, cell, nv);
    }

    // get or set of the element at `cell` through this subgroup's staging tile (spec 4.2).
    llvm::Value* lowerStagedElementThroughMemory(const std::string& name, const CoopMatrixSlot& slot,
                                                 const std::string& recv, llvm::Value* cell,
                                                 llvm::Value* nv) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        const unsigned cells = slot.rows * slot.cols;
        llvm::GlobalVariable* gv = stagingTiles(slot.elemType, cells);
        llvm::Type* arrTy = gv->getValueType();
        llvm::Value* sub = builder.CreateZExtOrTrunc(target.subgroupIndex(builder, mod), i32);
        llvm::Value* base = builder.CreateMul(sub, builder.getInt32(cells), "cm.stage.base");
        llvm::Value* tilePtr = builder.CreateInBoundsGEP(arrTy, gv, {builder.getInt32(0), base},
                                                         "cm.stage");
        llvm::Value* cellPtr = builder.CreateInBoundsGEP(
            arrTy, gv, {builder.getInt32(0), builder.CreateAdd(base, cell)}, "cm.stage.cell");
        llvm::Value* rowMajor = builder.getInt32(0);
        llvm::Value* stride = builder.getInt32(slot.cols);
        llvm::Value* v = builder.CreateLoad(slot.matrixType, slot.alloca, recv + ".val");
        target.coopMatrixStore(builder, mod, tilePtr, v, rowMajor, stride, slot.rows, slot.cols,
                               slot.use);
        target.subgroupBarrier(builder, mod);
        if (name == "get") {
            llvm::Value* r = builder.CreateLoad(slot.elemType, cellPtr, "cm.get");
            target.subgroupBarrier(builder, mod);
            return r;
        }
        builder.CreateStore(nv, cellPtr);
        target.subgroupBarrier(builder, mod);
        llvm::Value* back = target.coopMatrixLoad(builder, mod, tilePtr, rowMajor, stride,
                                                  slot.matrixType, slot.rows, slot.cols, slot.use);
        builder.CreateStore(back, slot.alloca);
        target.subgroupBarrier(builder, mod);
        return llvm::ConstantInt::get(i32, 0);
    }

    // A helper lowered for a caller's fragments takes the caller's tile tier
    // as given: its own tier scan would see no declared tile and decide a
    // different layout for the parameters.
    void inheritCoopState(uint32_t distributeW, bool straddleDemote, uint32_t layoutFloor) {
        coopDistributeW = distributeW;
        coopStraddleDemote = straddleDemote;
        coopLayoutFloor = layoutFloor;
        inheritedCoopState = true;
    }

    // ----- Stage 11: bounded device-side dispatch -----

    // A @Device-static candidate must have no receiver on device.
    MethodPtr validateCallableCandidate(const MethodPtr& m) {
        if (!m->isStatic())
            unsupported("device callable candidate '" + m->getName() +
                        "' must be static (a device candidate has no receiver)");
        return m;
    }

    // Resolve a `Type::method` device-callable candidate to its @Device static
    // method by name and arity: the receiver's NAME is extracted and its class
    // resolved through the canonicalMap. An unnameable receiver is rejected.
    MethodPtr resolveCallableCandidate(
            const std::shared_ptr<MethodReferenceExpression>& mr, unsigned arity) {
        if (mr->getIsCtor())
            unsupported("device callable: a constructor reference (Type::heap) is "
                        "not a device candidate");
        std::string recvName;
        if (auto rt = mr->getReceiverType()) {
            if (rt->getQName()) recvName = rt->getQName()->getTypeName();
        }
        if (recvName.empty()) {
            if (auto rid = std::dynamic_pointer_cast<IdentifierExpression>(
                    mr->getReceiverExpr()))
                recvName = rid->getTextValue();
        }
        if (recvName.empty())
            unsupported("device callable: candidate must be a Type::method "
                        "reference to a @Device static method (a bound instance "
                        "reference is not a device candidate)");
        for (auto& kv : CajetaType::getCanonicalMap()) {
            auto c = std::dynamic_pointer_cast<CajetaClass>(kv.second);
            if (!c) continue;
            std::string canon = c->toCanonical();
            std::string simple = canon.substr(canon.find_last_of('.') + 1);
            if (simple != recvName && canon != recvName) continue;
            for (auto& mkv : c->getMethods()) {
                const MethodPtr& m = mkv.second;
                if (m && m->getName() == mr->getMethodName() &&
                    m->getParameters().size() == arity && isDevice(*m))
                    return validateCallableCandidate(m);
            }
        }
        unsupported("device callable: no @Device static '" + recvName + "." +
                    mr->getMethodName() + "' taking " + std::to_string(arity) +
                    " parameter(s)");
        return nullptr;  // unreachable (unsupported throws)
    }

    // Register a function-typed device local; both surface forms feed the same
    // tag mechanism, and the initializer shape decides which:
    //   table `((T)->R)[] ops = {A::f, B::g}` vs variable `(T)->R op = A::f`.
    void lowerCallableDecl(const std::string& nm,
                           const CajetaFunctionTypePtr& fnT,
                           const InitializerPtr& init) {
        DeviceCallable c;
        c.sig = fnT;
        unsigned arity = (unsigned) fnT->getParameterTypes().size();
        if (!init)
            unsupported("function-typed local '" + nm + "' needs an initializer "
                        "(a @Device-static dispatch set)");
        if (auto arrInit = std::dynamic_pointer_cast<ArrayInitializer>(init)) {
            c.isTable = true;
            for (auto& child : arrInit->getChildren()) {
                ExpressionPtr e;
                if (auto vi = std::dynamic_pointer_cast<VariableInitializer>(child)) {
                    if (!vi->getChildren().empty())
                        e = std::dynamic_pointer_cast<Expression>(
                            vi->getChildren()[0]);
                }
                auto mr = std::dynamic_pointer_cast<MethodReferenceExpression>(e);
                if (!mr)
                    unsupported("device dispatch table '" + nm + "' entries must "
                                "be Type::method references");
                c.candidates.push_back(resolveCallableCandidate(mr, arity));
            }
            if (c.candidates.empty())
                unsupported("device dispatch table '" + nm + "' is empty");
        } else {
            if (init->getChildren().empty())
                unsupported("function-typed local '" + nm + "' needs an "
                            "initializer (a @Device-static method reference)");
            auto e = std::dynamic_pointer_cast<Expression>(init->getChildren()[0]);
            if (auto mr =
                    std::dynamic_pointer_cast<MethodReferenceExpression>(e)) {
                c.candidates.push_back(resolveCallableCandidate(mr, arity));  // tag 0
                c.tagVal =
                    llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
            } else {
                unsupported("function-typed local '" + nm + "': initializer must "
                            "be a @Device-static method reference (`Type::method`); "
                            "for runtime selection use a dispatch table "
                            "`((T)->R)[] ops = { A::f, B::g }` and index it");
            }
        }
        for (auto& m : c.candidates) lowerDeviceFn(m);
        callables[nm] = std::move(c);
    }

    // Lower a call through a bounded device callable as an if/else-if chain of
    // DIRECT calls keyed by the i32 tag - no indirect call, so it is SPIR-V-legal
    // everywhere. An unmatched tag returns the zero-initialized result slot.
    llvm::Value* emitCallableDispatch(
            const DeviceCallable& c, llvm::Value* tag,
            const std::vector<MethodCallParameter>& args) {
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        if (tag->getType() != i32)
            tag = builder.CreateIntCast(tag, i32, /*isSigned=*/false);
        std::vector<llvm::Value*> rawArgs;
        rawArgs.reserve(args.size());
        for (auto& a : args) rawArgs.push_back(lowerExpr(a.expression));
        llvm::Function* firstFn = lowerDeviceFn(c.candidates[0]);
        llvm::Type* retTy = firstFn->getReturnType();
        llvm::Value* resultSlot =
            retTy->isVoidTy() ? nullptr : entryAlloca(retTy, "dispatch.result");
        if (resultSlot)
            builder.CreateStore(llvm::Constant::getNullValue(retTy), resultSlot);
        llvm::Function* fn = builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* contBB =
            llvm::BasicBlock::Create(ctx, "dispatch.cont", fn);
        for (size_t k = 0; k < c.candidates.size(); ++k) {
            llvm::Function* hfn = lowerDeviceFn(c.candidates[k]);
            llvm::BasicBlock* caseBB =
                llvm::BasicBlock::Create(ctx, "dispatch.case", fn);
            llvm::BasicBlock* nextBB =
                llvm::BasicBlock::Create(ctx, "dispatch.next", fn);
            llvm::Value* hit = builder.CreateICmpEQ(
                tag, llvm::ConstantInt::get(i32, k), "dispatch.is");
            builder.CreateCondBr(hit, caseBB, nextBB);
            builder.SetInsertPoint(caseBB);
            std::vector<llvm::Value*> argv;
            argv.reserve(rawArgs.size());
            for (unsigned i = 0; i < rawArgs.size() && i < hfn->arg_size(); ++i)
                argv.push_back(coerceTo(rawArgs[i], hfn->getArg(i)->getType()));
            llvm::Value* r = builder.CreateCall(
                hfn, argv, retTy->isVoidTy() ? "" : "dispatch.call");
            if (resultSlot) builder.CreateStore(r, resultSlot);
            builder.CreateBr(contBB);
            builder.SetInsertPoint(nextBB);
        }
        builder.CreateBr(contBB);
        builder.SetInsertPoint(contBB);
        if (resultSlot)
            return builder.CreateLoad(retTy, resultSlot, "dispatch.value");
        return llvm::ConstantInt::get(i32, 0);  // void call yields a dummy value
    }

    // The @ValueType of an operand expression: a bare value-type-typed name from
    // valueTypeNames, or the AST resolvedType when available. Null otherwise.
    CajetaTypePtr operandValueType(const ExpressionPtr& e) {
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto it = valueTypeNames.find(id->getTextValue());
            if (it != valueTypeNames.end()) return it->second;
        }
        return e ? e->getResolvedType() : nullptr;
    }

    // Route `a OP b` on a @ValueType LHS to the class's static @Device operator
    // (or a comparison derived from it), reusing the host's dispatch policy.
    // Returns nullptr when the LHS is not a value type, so the caller falls on.
    llvm::Value* lowerValueTypeBinaryOp(
            const std::shared_ptr<BinaryOpExpression>& bin,
            const ExpressionPtr& le, const ExpressionPtr& re, BinaryOp op) {
        CajetaTypePtr lhsType = operandValueType(le);
        if (!lhsType || !lhsType->isValueType()) return nullptr;
        auto lhsClass = std::dynamic_pointer_cast<CajetaClass>(lhsType);
        if (!lhsClass) return nullptr;
        if (!opdispatch::binaryOpSymbol(op)) return nullptr;
        CajetaTypePtr rhsType = operandValueType(re);
        if (!rhsType) rhsType = lhsType;   // homogeneous op is the common case
        llvm::Value* lv = lowerExpr(le);
        llvm::Value* rv = lowerExpr(re);

        auto tryInvoke = [&](std::string name, bool swap)
                -> std::pair<bool, llvm::Value*> {
            std::vector<cajeta::ParameterEntry> ents;
            if (swap) {
                ents.emplace_back(rhsType, "", nullptr);
                ents.emplace_back(lhsType, "", nullptr);
            } else {
                ents.emplace_back(lhsType, "", nullptr);
                ents.emplace_back(rhsType, "", nullptr);
            }
            MethodPtr m = lhsClass->resolveMethod(
                name, ents, /*isConstructor=*/false, /*floatingParams=*/false);
            if (!m || !isDevice(*m)) return {false, nullptr};
            llvm::Function* opFn = lowerDeviceFn(m);
            std::vector<llvm::Value*> args =
                swap ? std::vector<llvm::Value*>{rv, lv}
                     : std::vector<llvm::Value*>{lv, rv};
            return {true, builder.CreateCall(opFn, args)};
        };
        auto negate = [&](llvm::Value* v) -> llvm::Value* {
            return builder.CreateNot(toI1(v), "derived.not");
        };
        std::pair<bool, llvm::Value*> disp =
            opdispatch::dispatchBinaryOperator(op, tryInvoke, negate);
        if (disp.first) return disp.second;
        // The LHS is a value type but no @Device operator applied: falling
        // through would emit an ICmp on the aggregate and crash.
        unsupported("no @Device 'operator" +
                    std::string(opdispatch::binaryOpSymbol(op)) +
                    "' for value type '" + lhsType->toCanonical() +
                    "' in kernel (declare it @Device, or the comparison it "
                    "derives from)");
    }

    // `*` on a matrix local: matmul (Matrix*Matrix, K checked), matVec
    // (Matrix*Vector) or scale (Matrix*scalar). Returns nullptr when the op is
    // not `*` or the LHS is not a matrix local, so the caller falls through.
    llvm::Value* lowerMatrixMul(const ExpressionPtr& le, const ExpressionPtr& re,
                                BinaryOp op) {
        if (op != BINARY_OP_MUL) return nullptr;
        auto lid = std::dynamic_pointer_cast<IdentifierExpression>(le);
        if (!lid) return nullptr;
        auto lsh = matrixShapes.find(lid->getTextValue());
        if (lsh == matrixShapes.end()) return nullptr;
        unsigned R = lsh->second.first, K = lsh->second.second;
        llvm::Value* l = lowerExpr(le);
        bool isFloat = llvm::cast<llvm::FixedVectorType>(l->getType())
                           ->getElementType()->isFloatingPointTy();
        if (auto rid = std::dynamic_pointer_cast<IdentifierExpression>(re)) {
            auto rsh = matrixShapes.find(rid->getTextValue());
            if (rsh != matrixShapes.end()) {
                if (K != rsh->second.first)
                    unsupported("matrix multiply shape mismatch in kernel");
                llvm::Value* r = lowerExpr(re);
                return matops::matmul(builder, l, R, K, r, rsh->second.second,
                                      isFloat);
            }
            if (llvm::FixedVectorType* vt = vectorSlotType(rid->getTextValue())) {
                if (vt->getNumElements() != K)
                    unsupported("matrix-vector shape mismatch in kernel");
                llvm::Value* r = lowerExpr(re);
                return matops::matVec(builder, l, R, K, r, isFloat);
            }
        }
        llvm::Value* r = lowerExpr(re);
        if (r->getType()->isVectorTy())
            unsupported("matrix `*` RHS must be a matrix, vector, or scalar");
        return matops::scale(builder, l, r, isFloat);
    }

    // `*` on a quaternion local: Quaternion*Quaternion -> Hamilton product;
    // Quaternion*Vector<T,3> -> the rotated vector. Returns nullptr when the LHS
    // isn't a quaternion local (caller falls through).
    llvm::Value* lowerQuaternionMul(const ExpressionPtr& le,
                                    const ExpressionPtr& re, BinaryOp op) {
        if (op != BINARY_OP_MUL) return nullptr;
        auto lid = std::dynamic_pointer_cast<IdentifierExpression>(le);
        if (!lid || !quaternionLocals.count(lid->getTextValue())) return nullptr;
        llvm::Value* l = lowerExpr(le);
        if (auto rid = std::dynamic_pointer_cast<IdentifierExpression>(re)) {
            if (quaternionLocals.count(rid->getTextValue()))
                return quatops::multiply(builder, l, lowerExpr(re));
        }
        llvm::Value* r = lowerExpr(re);
        if (!r->getType()->isVectorTy()
                || llvm::cast<llvm::FixedVectorType>(r->getType())
                       ->getNumElements() != 3)
            unsupported("Quaternion `*` requires a Quaternion or a Vector<T,3>");
        return quatops::rotate(builder, l, r);
    }

    llvm::Value* lowerBinaryOp(const std::shared_ptr<BinaryOpExpression>& bin) {
        BinaryOp op = bin->getBinaryOp();
        if (op == BINARY_OP_LOGAND || op == BINARY_OP_LOGOR)
            return lowerLogical(bin);
        ExpressionPtr le = exprChild(bin, 0), re = exprChild(bin, 1);
        if (llvm::Value* mm = lowerMatrixMul(le, re, op))
            return mm;
        if (llvm::Value* qm = lowerQuaternionMul(le, re, op))
            return qm;
        if (llvm::Value* vt = lowerValueTypeBinaryOp(bin, le, re, op))
            return vt;
        llvm::Value* l = lowerExpr(le);
        llvm::Value* r = lowerExpr(re);
        // The LHS drives the operation's signedness, so an unsigned `i >> 2`
        // stays a logical shift. A literal on the left has no reading of its own: `5 < u` is the right's.
        bool sign = std::dynamic_pointer_cast<IntegerLiteralExpression>(le) ? exprSigned(re) : exprSigned(le);
        return applyBinOp(op, l, r, sign,
                          l->getType()->isFloatingPointTy() ||
                          r->getType()->isFloatingPointTy());
    }

    // `switch (v) { case a: ... }` with the host's fallthrough: each group's
    // body is a block, a group with no terminator runs into the next, and
    // `break` leaves to the end. `continue` inside continues the enclosing
    // loop, so the switch's target carries that loop's continue block.
    void lowerSwitch(const std::shared_ptr<SwitchStatement>& sw) {
        llvm::Value* subject = lowerExpr(sw->getSubject());
        bool subjSigned = exprSigned(sw->getSubject());
        const auto& groups = sw->getGroups();
        auto* endBB = llvm::BasicBlock::Create(ctx, "sw.end", fn);
        std::vector<llvm::BasicBlock*> bodies;
        for (size_t g = 0; g < groups.size(); ++g)
            bodies.push_back(llvm::BasicBlock::Create(ctx, "sw.case", fn));
        // The dispatch: compare in source order, default last.
        llvm::BasicBlock* defaultBB = endBB;
        for (size_t g = 0; g < groups.size(); ++g)
            if (groups[g].isDefault) defaultBB = bodies[g];
        for (size_t g = 0; g < groups.size(); ++g) {
            for (auto& cv : groups[g].caseValues) {
                llvm::Value* c = lowerExpr(cv);
                llvm::Value* l = subject;
                unifyOperands(l, c, subjSigned);
                auto* next = llvm::BasicBlock::Create(ctx, "sw.test", fn);
                builder.CreateCondBr(builder.CreateICmpEQ(l, c, "sw.eq"), bodies[g], next);
                builder.SetInsertPoint(next);
            }
        }
        builder.CreateBr(defaultBB);
        const LoopTarget* enclosing = findLoopTarget("");
        loopTargets.push_back({enclosing ? enclosing->continueBB : nullptr, endBB, ""});
        loopTargets.back().isLoop = false;
        for (size_t g = 0; g < groups.size(); ++g) {
            builder.SetInsertPoint(bodies[g]);
            scoped([&] { for (auto& st : groups[g].statements) lowerStatement(st); });
            if (!builder.GetInsertBlock()->hasTerminator())
                builder.CreateBr(g + 1 < groups.size() ? bodies[g + 1] : endBB);
        }
        loopTargets.pop_back();
        builder.SetInsertPoint(endBB);
    }

    // `switch (v) { case a, b -> x; default -> y; }`: one arm runs, its value
    // is the result. Arms unify as the ternary's do.
    llvm::Value* lowerSwitchExpr(const std::shared_ptr<SwitchExpression>& sw) {
        llvm::Value* subject = lowerExpr(sw->getDiscriminator());
        bool subjSigned = exprSigned(sw->getDiscriminator());
        const auto& cases = sw->getCases();
        if (cases.empty()) unsupported("a switch expression with no arm");
        auto* doneBB = llvm::BasicBlock::Create(ctx, "swe.done", fn);
        std::vector<llvm::BasicBlock*> arms;
        llvm::BasicBlock* defaultBB = nullptr;
        for (auto& c : cases) {
            arms.push_back(llvm::BasicBlock::Create(ctx, "swe.arm", fn));
            if (c.labels.empty()) defaultBB = arms.back();
        }
        if (!defaultBB)
            unsupported("a switch expression in a kernel needs a default arm");
        size_t ai = 0;
        for (auto& c : cases) {
            for (auto& lab : c.labels) {
                llvm::Value* cv = lowerExpr(lab);
                llvm::Value* l = subject;
                unifyOperands(l, cv, subjSigned);
                auto* next = llvm::BasicBlock::Create(ctx, "swe.test", fn);
                builder.CreateCondBr(builder.CreateICmpEQ(l, cv, "swe.eq"), arms[ai], next);
                builder.SetInsertPoint(next);
            }
            ++ai;
        }
        builder.CreateBr(defaultBB);
        std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> ins;
        std::vector<bool> signs;
        ai = 0;
        for (auto& c : cases) {
            builder.SetInsertPoint(arms[ai++]);
            llvm::Value* v = lowerExpr(c.body);
            ins.push_back({v, builder.GetInsertBlock()});
            signs.push_back(exprSigned(c.body));
            builder.CreateBr(doneBB);
        }
        llvm::Type* common = ins[0].first->getType();
        for (auto& in : ins) common = widerOf(common, in.first->getType());
        for (size_t k = 0; k < ins.size(); ++k) {
            if (ins[k].first->getType() == common) continue;
            builder.SetInsertPoint(ins[k].second->getTerminator());
            ins[k].first = toType(ins[k].first, common, signs[k]);
            if (ins[k].first->getType() != common)
                unsupported("the arms of a switch expression have types that do not unify");
        }
        builder.SetInsertPoint(doneBB);
        llvm::PHINode* phi = builder.CreatePHI(common, (unsigned) ins.size(), "swe");
        for (auto& in : ins) phi->addIncoming(in.first, in.second);
        return phi;
    }

    // The type two arms unify to: float over int, the wider of two floats or
    // two ints. Vectors unify only with their own type.
    llvm::Type* widerOf(llvm::Type* a, llvm::Type* b) {
        if (a == b) return a;
        if (a->isVectorTy() || b->isVectorTy())
            unsupported("arms that are vectors of different types do not unify");
        bool aFp = a->isFloatingPointTy(), bFp = b->isFloatingPointTy();
        if (aFp && bFp) return a->getPrimitiveSizeInBits() >= b->getPrimitiveSizeInBits() ? a : b;
        if (aFp || bFp) return aFp ? a : b;
        return a->getScalarSizeInBits() >= b->getScalarSizeInBits() ? a : b;
    }
    llvm::Value* toType(llvm::Value* v, llvm::Type* ty, bool sign) {
        if (v->getType() == ty) return v;
        if (ty->isFloatingPointTy() && v->getType()->isIntegerTy())
            return sign ? builder.CreateSIToFP(v, ty) : builder.CreateUIToFP(v, ty);
        return coerceTo(v, ty, sign);
    }

    // `c ? a : b` via branch + phi. The untaken arm does not run: a kernel
    // writes `i < n ? y[i] : 0.0f` as a guard, and evaluating both arms
    // would read past the buffer. Arms of two types unify as a binary
    // operation's operands do (float over int, the wider int), each cast in
    // its own arm's block.
    llvm::Value* lowerTernary(const std::shared_ptr<BooleanSwitchExpression>& bs) {
        llvm::Value* cond = toI1(lowerExpr(exprChild(bs, 0)));
        auto* thenBB = llvm::BasicBlock::Create(ctx, "sel.then", fn);
        auto* elseBB = llvm::BasicBlock::Create(ctx, "sel.else", fn);
        auto* doneBB = llvm::BasicBlock::Create(ctx, "sel.done", fn);
        builder.CreateCondBr(cond, thenBB, elseBB);

        builder.SetInsertPoint(thenBB);
        ExpressionPtr ae = exprChild(bs, 1);
        llvm::Value* a = lowerExpr(ae);
        llvm::BasicBlock* thenEnd = builder.GetInsertBlock();
        builder.CreateBr(doneBB);

        builder.SetInsertPoint(elseBB);
        ExpressionPtr be = exprChild(bs, 2);
        llvm::Value* b = lowerExpr(be);
        llvm::BasicBlock* elseEnd = builder.GetInsertBlock();
        builder.CreateBr(doneBB);

        llvm::Type* common = widerOf(a->getType(), b->getType());
        if (a->getType() != common || b->getType() != common) {
            builder.SetInsertPoint(thenEnd->getTerminator());
            a = toType(a, common, exprSigned(ae));
            builder.SetInsertPoint(elseEnd->getTerminator());
            b = toType(b, common, exprSigned(be));
            if (a->getType() != common || b->getType() != common)
                unsupported("the two arms of `?:` have types that do not unify");
        }
        builder.SetInsertPoint(doneBB);
        llvm::PHINode* phi = builder.CreatePHI(common, 2, "sel");
        phi->addIncoming(a, thenEnd);
        phi->addIncoming(b, elseEnd);
        return phi;
    }

    // Short-circuit lhs && rhs / lhs || rhs via branch + phi.
    llvm::Value* lowerLogical(const std::shared_ptr<BinaryOpExpression>& bin) {
        bool isAnd = bin->getBinaryOp() == BINARY_OP_LOGAND;
        llvm::Value* l = toI1(lowerExpr(exprChild(bin, 0)));
        llvm::BasicBlock* lhsEnd = builder.GetInsertBlock();  // snapshot
        auto* rhsBB  = llvm::BasicBlock::Create(ctx, "logic.rhs", fn);
        auto* doneBB = llvm::BasicBlock::Create(ctx, "logic.done", fn);
        if (isAnd) builder.CreateCondBr(l, rhsBB, doneBB);   // AND: false short-circuits
        else       builder.CreateCondBr(l, doneBB, rhsBB);   // OR:  true short-circuits
        builder.SetInsertPoint(rhsBB);
        llvm::Value* r = toI1(lowerExpr(exprChild(bin, 1)));
        llvm::BasicBlock* rhsEnd = builder.GetInsertBlock();
        builder.CreateBr(doneBB);
        builder.SetInsertPoint(doneBB);
        llvm::PHINode* phi = builder.CreatePHI(llvm::Type::getInt1Ty(ctx), 2);
        phi->addIncoming(llvm::ConstantInt::getBool(ctx, !isAnd), lhsEnd);
        phi->addIncoming(r, rhsEnd);
        return phi;
    }

    // Core binary op on two lowered values, after width/fp unification. bfloat16
    // is a STORAGE format - native bfloat arithmetic is a vendor extension - so
    // it is computed in f32 and narrowed back; comparisons are not narrowed.
    llvm::Value* applyBinOp(BinaryOp op, llvm::Value* l, llvm::Value* r,
                            bool sign, bool fpHint) {
        unifyOperands(l, r, sign);
        if (l->getType()->getScalarType()->isBFloatTy()) {
            llvm::Type* bfTy = l->getType();
            llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
            llvm::Type* compTy = bfTy->isVectorTy()
                ? (llvm::Type*) llvm::FixedVectorType::get(
                      f32, llvm::cast<llvm::FixedVectorType>(bfTy)->getNumElements())
                : f32;
            llvm::Value* res = applyBinOpInner(
                op, builder.CreateFPExt(l, compTy),
                builder.CreateFPExt(r, compTy), sign, fpHint);
            if (res->getType()->getScalarType()->isFloatTy())   // FP arith result
                return builder.CreateFPTrunc(res, bfTy);        // narrow back to bfloat
            return res;                                         // comparison mask
        }
        return applyBinOpInner(op, l, r, sign, fpHint);
    }

    // The byte value of a splat constant vector, or -1 when `v` is not one.
    static int splatByte(llvm::Value* v) {
        auto* c = llvm::dyn_cast<llvm::Constant>(v);
        if (!c) return -1;
        llvm::Constant* s = c->getSplatValue(/*AllowPoison=*/true);
        auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(s);
        if (!ci) return -1;
        return (int) (ci->getZExtValue() & 0xFF);
    }

    // `<N x i8>` viewed as `<N/4 x i32>` (N a multiple of 4), or nullptr.
    llvm::FixedVectorType* wordViewOf(llvm::Type* t) {
        auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(t);
        if (!vt || !vt->getElementType()->isIntegerTy(8)) return nullptr;
        unsigned n = vt->getNumElements();
        if (n % 4 != 0) return nullptr;
        return llvm::FixedVectorType::get(llvm::Type::getInt32Ty(ctx), n / 4);
    }

    llvm::Value* wordMask(llvm::FixedVectorType* wt, unsigned byteMask) {
        uint32_t rep = byteMask * 0x01010101u;
        return llvm::ConstantVector::getSplat(
            wt->getElementCount(),
            llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), rep));
    }

    // True when CAJETA_XPU_NO_BYTE_WORDFORM=1 turns the byte-vector word-form
    // rewrites off: the A/B arm for measuring them with one compiler binary, and
    // the escape hatch if a backend ever mislowers the word view.
    bool byteWordFormOff() {
        static const bool off = [] {
            const char* e = std::getenv("CAJETA_XPU_NO_BYTE_WORDFORM");
            return e && *e && *e != '0';
        }();
        return off;
    }

    // Rewrite a byte-vector bitwise op into WORD form: amdgpu legalizes a
    // `<16 x i8>` and/or/shift one byte at a time, and the same bytes come out
    // of a `<4 x i32>` op. Returns nullptr when the shape is not one of these.
    llvm::Value* byteVectorWordForm(BinaryOp op, llvm::Value* l, llvm::Value* r,
                                    bool sign) {
        if (byteWordFormOff()) return nullptr;
        llvm::FixedVectorType* wt = wordViewOf(l->getType());
        if (!wt || r->getType() != l->getType()) return nullptr;
        // Capture the byte type HERE: the peephole below erases `l`, so reading
        // `l->getType()` after it is a use-after-free that came back as the WORD
        // type on device.
        llvm::Type* byteTy = l->getType();
        auto toWords = [&](llvm::Value* v) {
            return builder.CreateBitCast(v, wt, "bv.words");
        };
        auto toBytes = [&](llvm::Value* w) {
            return builder.CreateBitCast(w, byteTy, "bv.bytes");
        };
        auto shiftRightWords = [&](llvm::Value* w, int c) {
            if (c == 0) return w;
            return builder.CreateAnd(
                builder.CreateLShr(w, llvm::ConstantVector::getSplat(
                    wt->getElementCount(),
                    llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), c))),
                wordMask(wt, 0xFFu >> c), "bv.lshr");
        };
        switch (op) {
            case BINARY_OP_BITAND: {
                // Peephole: on `(v >> c) & k` with k below bit 8-c, emit the
                // logical word form from the shift's operand and drop the ashr.
                int k = splatByte(r);
                auto* sh = llvm::dyn_cast<llvm::BinaryOperator>(l);
                if (sh && sh->getOpcode() == llvm::Instruction::AShr && k >= 0) {
                    int c = splatByte(sh->getOperand(1));
                    if (c >= 1 && c <= 7 && k < (1 << (8 - c))) {
                        llvm::Value* src = sh->getOperand(0);
                        if (sh->use_empty()) sh->eraseFromParent();
                        llvm::Value* w = shiftRightWords(toWords(src), c);
                        return toBytes(builder.CreateAnd(w, wordMask(wt, (unsigned) k),
                                                         "bv.and"));
                    }
                }
                return toBytes(builder.CreateAnd(toWords(l), toWords(r), "bv.and"));
            }
            case BINARY_OP_BITOR:
                return toBytes(builder.CreateOr(toWords(l), toWords(r), "bv.or"));
            case BINARY_OP_BITXOR:
                return toBytes(builder.CreateXor(toWords(l), toWords(r), "bv.xor"));
            case BINARY_OP_SHIFTLEFT: {
                int c = splatByte(r);
                if (c < 0 || c > 7) return nullptr;
                if (c == 0) return l;
                llvm::Value* w = builder.CreateShl(toWords(l), llvm::ConstantVector::getSplat(
                    wt->getElementCount(),
                    llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), c)));
                return toBytes(builder.CreateAnd(w, wordMask(wt, (0xFFu << c) & 0xFFu),
                                                 "bv.shl"));
            }
            case BINARY_OP_SHIFTRIGHT:
                if (sign) return nullptr;       // ashr: per-byte (see above)
                [[fallthrough]];
            case BINARY_OP_USHIFTRIGHT: {
                int c = splatByte(r);
                if (c < 0 || c > 7) return nullptr;
                if (c == 0) return l;
                return toBytes(shiftRightWords(toWords(l), c));
            }
            default:
                return nullptr;
        }
    }

    llvm::Value* applyBinOpInner(BinaryOp op, llvm::Value* l, llvm::Value* r,
                                 bool sign, bool /*fpHint*/) {
        // isFPOrFPVectorTy: a bare isFloatingPointTy is false for a vector type.
        bool fp = l->getType()->isFPOrFPVectorTy();
        if (llvm::Value* w = byteVectorWordForm(op, l, r, sign)) return w;
        switch (op) {
            case BINARY_OP_ADD: return fp ? builder.CreateFAdd(l, r) : builder.CreateAdd(l, r);
            case BINARY_OP_SUB: return fp ? builder.CreateFSub(l, r) : builder.CreateSub(l, r);
            case BINARY_OP_MUL: return fp ? builder.CreateFMul(l, r) : builder.CreateMul(l, r);
            case BINARY_OP_DIV: return fp ? builder.CreateFDiv(l, r)
                                          : (sign ? builder.CreateSDiv(l, r) : builder.CreateUDiv(l, r));
            case BINARY_OP_MOD: return fp ? builder.CreateFRem(l, r)
                                          : (sign ? builder.CreateSRem(l, r) : builder.CreateURem(l, r));
            case BINARY_OP_BITAND: return builder.CreateAnd(l, r);
            case BINARY_OP_BITOR:  return builder.CreateOr(l, r);
            case BINARY_OP_BITXOR: return builder.CreateXor(l, r);
            case BINARY_OP_SHIFTLEFT:   return builder.CreateShl(l, r);
            case BINARY_OP_SHIFTRIGHT:  return sign ? builder.CreateAShr(l, r) : builder.CreateLShr(l, r);
            case BINARY_OP_USHIFTRIGHT: return builder.CreateLShr(l, r);
            case BINARY_OP_LT: return fp ? builder.CreateFCmpOLT(l, r) : (sign ? builder.CreateICmpSLT(l, r) : builder.CreateICmpULT(l, r));
            case BINARY_OP_LE: return fp ? builder.CreateFCmpOLE(l, r) : (sign ? builder.CreateICmpSLE(l, r) : builder.CreateICmpULE(l, r));
            case BINARY_OP_GT: return fp ? builder.CreateFCmpOGT(l, r) : (sign ? builder.CreateICmpSGT(l, r) : builder.CreateICmpUGT(l, r));
            case BINARY_OP_GE: return fp ? builder.CreateFCmpOGE(l, r) : (sign ? builder.CreateICmpSGE(l, r) : builder.CreateICmpUGE(l, r));
            case BINARY_OP_EQ: return fp ? builder.CreateFCmpOEQ(l, r) : builder.CreateICmpEQ(l, r);
            case BINARY_OP_NE: return fp ? builder.CreateFCmpONE(l, r) : builder.CreateICmpNE(l, r);
            default: unsupported("binary operator in kernel body");
        }
    }

    // Bring two scalars to a common type: fp dominates int (intÃ¢ÂÂfp); among
    // ints, extend the narrower to the wider (sext if signed, else zext).
    void unifyOperands(llvm::Value*& l, llvm::Value*& r, bool sign) {
        llvm::Type* lt = l->getType();
        llvm::Type* rt = r->getType();
        if (lt == rt) return;
        bool lVec = lt->isVectorTy(), rVec = rt->isVectorTy();
        if (lVec != rVec) {
            auto* vt = llvm::cast<llvm::FixedVectorType>(lVec ? lt : rt);
            llvm::Type* elemTy = vt->getElementType();
            unsigned n = vt->getNumElements();
            if (lVec) {
                r = vecops::splat(builder,
                                  vecops::coerceScalar(builder, r, elemTy), n);
            } else {
                l = vecops::splat(builder,
                                  vecops::coerceScalar(builder, l, elemTy), n);
            }
            return;
        }
        // Test FP-ness and integer width on the SCALAR element type, so vectors
        // of differing element types unify instead of tripping on a vector type.
        bool lFp = lt->getScalarType()->isFloatingPointTy();
        bool rFp = rt->getScalarType()->isFloatingPointTy();
        if (lFp || rFp) {
            llvm::Type* fT = lFp ? lt : rt;
            if (!lFp)        l = sign ? builder.CreateSIToFP(l, fT) : builder.CreateUIToFP(l, fT);
            else if (lt != fT) l = builder.CreateFPCast(l, fT);
            if (!rFp)        r = sign ? builder.CreateSIToFP(r, fT) : builder.CreateUIToFP(r, fT);
            else if (rt != fT) r = builder.CreateFPCast(r, fT);
            return;
        }
        llvm::Type* wide =
            lt->getScalarSizeInBits() >= rt->getScalarSizeInBits() ? lt : rt;
        l = builder.CreateIntCast(l, wide, sign);
        r = builder.CreateIntCast(r, wide, sign);
    }

    // ---- helpers --------------------------------------------------------

    // `v`, tagged as differing between the lanes of a workgroup.
    llvm::Value* varying(llvm::Value* v) {
        markVarying(v);
        return v;
    }

    ExpressionPtr exprChild(const std::shared_ptr<Expression>& e, size_t i) {
        if (e->getChildren().size() <= i) unsupported("missing operand");
        return std::dynamic_pointer_cast<Expression>(e->getChildren()[i]);
    }

    bool exprSigned(const ExpressionPtr& e) {
        if (!e) return true;
        if (auto* f = structFieldOf(e)) return f->isSigned;
        if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(e)) {
            auto it = signedness.find(id->getTextValue());
            if (it != signedness.end()) return it->second;
            bool isSigned = true;
            if (!values.count(id->getTextValue())
                    && templateConstant(id->getTextValue(), &isSigned))
                return isSigned;
            return true;
        }
        if (auto ai = std::dynamic_pointer_cast<ArrayIndexExpression>(e)) {
            if (auto b = std::dynamic_pointer_cast<IdentifierExpression>(
                    exprChild(ai, 0))) {
                auto it = bufferElemSigned.find(b->getTextValue());
                if (it != bufferElemSigned.end()) return it->second;
                // A lane of a vector local carries the element's signedness
                // (`signedness` holds it for a vector): `(int32) u[i]` on a
                // Vector<uint8,N> zero-extends, as on the host.
                if (vectorSlotType(b->getTextValue())) {
                    auto sv = signedness.find(b->getTextValue());
                    if (sv != signedness.end()) return sv->second;
                }
            }
            return true;
        }
        if (std::dynamic_pointer_cast<IntegerLiteralExpression>(e)) return true;
        // `c ? a : b` is signed when either arm is, as the unified operands of
        // a binary operation over the two arms would be.
        if (auto bs = std::dynamic_pointer_cast<BooleanSwitchExpression>(e))
            return exprSigned(exprChild(bs, 1)) || exprSigned(exprChild(bs, 2));
        // `buf.vload<N>(i)` carries the BUFFER's element signedness; without it a
        // chained call falls to the unknown-leaf default of signed.
        if (auto mc = std::dynamic_pointer_cast<MethodCallExpression>(e)) {
            const std::string& mn = mc->getMethodCallName();
            if (mn == "asUnsigned") return false;
            if (mn == "asSigned") return true;
            if ((mn == "widenLo" || mn == "widenHi" || mn == "narrow")
                    && !mc->getChildren().empty()) {
                return exprSigned(std::dynamic_pointer_cast<Expression>(
                    mc->getChildren()[0]));
            }
            if (mc->getMethodCallName() == "vload"
                    && !mc->getChildren().empty()) {
                if (auto b = std::dynamic_pointer_cast<IdentifierExpression>(
                        mc->getChildren()[0])) {
                    auto it = bufferElemSigned.find(b->getTextValue());
                    if (it != bufferElemSigned.end()) return it->second;
                }
            }
            // Otherwise the callee's declared return type, as on the host: a
            // uint32 from Bits.rotateLeft or a @Device helper divides,
            // shifts and compares unsigned.
            if (MethodPtr m = declaredCallee(mc))
                if (CajetaTypePtr rt = m->getReturnType())
                    if (rt->getTypeFlags() & PRIMITIVE_FLAG)
                        return typeIsSigned(rt);
        }
        // Composite forms: a computed value is signed if either operand is, else
        // `(a-b) < 0` lowers to an always-false ICmpULT and `sum >> k` to LShr.
        // A literal takes the other operand's reading, as on the host: `u + 1` is unsigned where `u` is.
        if (auto bin = std::dynamic_pointer_cast<BinaryOpExpression>(e)) {
            ExpressionPtr l = exprChild(bin, 0), r = exprChild(bin, 1);
            const bool leftLiteral = std::dynamic_pointer_cast<IntegerLiteralExpression>(l) != nullptr;
            const bool rightLiteral = std::dynamic_pointer_cast<IntegerLiteralExpression>(r) != nullptr;
            if (leftLiteral && rightLiteral) return true;
            if (leftLiteral) return exprSigned(r);
            if (rightLiteral) return exprSigned(l);
            return exprSigned(l) || exprSigned(r);
        }
        if (auto pre = std::dynamic_pointer_cast<PrefixExpression>(e))
            return exprSigned(exprChild(pre, 0));
        // A cast to a whole-number type is what it was cast to, as on the host: `(uint32) v >> 4` shifts zeros in.
        if (auto cast = std::dynamic_pointer_cast<CastExpression>(e)) {
            CajetaTypePtr ct = cast->getResolvedType();
            if (!ct) ct = cast->getDestType();
            llvm::Type* dst = ct ? deviceScalarType(ct, ctx) : nullptr;
            if (dst && dst->isIntegerTy()) return typeIsSigned(ct);
            return true;
        }
        // Unknown leaf (call, ternary): signed is the language default.
        return true;
    }

    // The method a static or helper call names: a @Device helper by the rule
    // calls dispatch on, else a method of that name and arity on the class of
    // that simple name (KernelThread, Wave, Bits, ...). Null for a call on a
    // local, or when nothing matches. Cached, since exprSigned asks per operator.
    std::map<std::string, MethodPtr> calleeCache;
    MethodPtr declaredCallee(const std::shared_ptr<MethodCallExpression>& mc) {
        std::string recv;
        if (!mc->getChildren().empty()) {
            auto id = std::dynamic_pointer_cast<IdentifierExpression>(mc->getChildren()[0]);
            if (!id) return nullptr;
            recv = id->getTextValue();
            if (deviceBindingOf(recv).kind) return nullptr;   // a call on a local
        }
        const std::string& name = mc->getMethodCallName();
        size_t argc = mc->getParameters().size();
        std::string key = recv + "." + name + "/" + std::to_string(argc);
        if (auto it = calleeCache.find(key); it != calleeCache.end()) return it->second;
        MethodPtr found = resolveDeviceMethod(recv, name, mc);
        if (!found && !recv.empty()) {
            for (auto& kv : CajetaType::getCanonicalMap()) {
                auto c = std::dynamic_pointer_cast<CajetaClass>(kv.second);
                if (!c) continue;
                std::string canon = c->toCanonical();
                if (canon.substr(canon.find_last_of('.') + 1) != recv) continue;
                for (auto& mk : c->getMethods())
                    if (mk.second && mk.second->getName() == name
                            && mk.second->getParameters().size() == argc) {
                        found = mk.second;
                        break;
                    }
                if (found) break;
            }
        }
        calleeCache[key] = found;
        return found;
    }

    // Coerce `v` to `ty`. `isSigned` governs integer WIDENING only (sign- vs
    // zero-extend) and is the SOURCE value's signedness; narrowing and
    // same-width casts ignore it. The default suits index/config coercions.
    llvm::Value* coerceTo(llvm::Value* v, llvm::Type* ty, bool isSigned = true) {
        if (v->getType() == ty) return v;
        if (auto from = pieceResults.find(v); from != pieceResults.end() && from->second)
            pieceTypesRefused(from->second, "returns "
                + (from->second->getReturnType() ? from->second->getReturnType()->toCanonical() : std::string("?"))
                + " where " + givenTypeWord(llvm::UndefValue::get(ty)) + " is needed");
        if (v->getType()->isFloatingPointTy() && ty->isFloatingPointTy())
            return builder.CreateFPCast(v, ty);
        if (v->getType()->isIntegerTy() && ty->isIntegerTy())
            return builder.CreateIntCast(v, ty, isSigned);
        return v;  // best effort; shape mismatches surface in the verifier
    }

    static std::string stripSuffix(const std::string& raw) {
        std::string s = raw;
        while (!s.empty() && (s.back() == 'f' || s.back() == 'F' ||
                              s.back() == 'd' || s.back() == 'D' ||
                              s.back() == 'l' || s.back() == 'L' ||
                              s.back() == 'u' || s.back() == 'U')) {
            s.pop_back();
        }
        return s;
    }
};

} // namespace

// ---- LoweringTarget default hooks (NVPTX/AMDGPU pointer-arg model) --------
// NVPTX and AMDGPU inherit these unchanged; Vulkan (SpirvTarget) overrides them.

llvm::Function* LoweringTarget::createKernel(
    llvm::Module& m, const std::string& name,
    const std::vector<KernelParam>& params) {
    llvm::LLVMContext& ctx = m.getContext();
    std::vector<llvm::Type*> tys;
    tys.reserve(params.size());
    for (auto& p : params) {
        if (p.isBuffer)
            tys.push_back(bufferParamType(m, p.type));
        else if (p.isTexture || p.isImage)
            tys.push_back(textureParamType(m));   // texture/image handle (ptr/i64)
        else
            tys.push_back(p.type);                 // scalar / sampler {i32,i32}
    }
    auto* fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), tys,
                                         /*vararg=*/false);
    auto* fn = llvm::Function::Create(fnTy, llvm::Function::ExternalLinkage,
                                      name, &m);
    unsigned i = 0;
    for (auto& p : params) fn->getArg(i++)->setName(p.name);
    decorateKernel(fn, m);  // calling convention + any kernel-marker metadata
    return fn;
}

llvm::Value* LoweringTarget::materializeParam(llvm::IRBuilderBase& /*b*/,
                                              llvm::Module& /*m*/,
                                              llvm::Function* fn, unsigned idx,
                                              const KernelParam& /*p*/) {
    return fn->getArg(idx);  // the value IS the argument
}

llvm::Value* LoweringTarget::bufferElementPtr(llvm::IRBuilderBase& b,
                                              llvm::Module& /*m*/,
                                              llvm::Value* base,
                                              llvm::Type* elemTy,
                                              llvm::Value* index) {
    // addrspace-preserving GEP: the base pointer carries its address space
    // (1 for global buffers, 3 for shared globals).
    return b.CreateGEP(elemTy, base, {index}, "idx");
}

llvm::Value* LoweringTarget::vectorLoad(llvm::IRBuilderBase& b, llvm::Module& m,
                                        llvm::Value* base, llvm::Type* elemTy,
                                        unsigned lanes, llvm::Value* index,
                                        uint64_t statedAlign) {
    // Packed contiguous load of `lanes` elements from element `index`, through
    // the same per-backend addressing seam as a scalar subscript. The base is
    // element-aligned. Vulkan overrides to split for the 4-component cap.
    llvm::Value* ptr = bufferElementPtr(b, m, base, elemTy, index);
    auto* vecTy = llvm::FixedVectorType::get(elemTy, lanes);
    auto* ld = b.CreateLoad(vecTy, ptr, "vload");
    ld->setAlignment(m.getDataLayout().getABITypeAlign(elemTy));
    if (honorsStatedAlignment())
        cajeta::xpu::stateAlignment(
            b, ld, statedAlign, m.getDataLayout().getTypeStoreSize(vecTy).getFixedValue());
    return ld;
}

llvm::Value* LoweringTarget::checkStatedAlignment(llvm::IRBuilderBase& b, llvm::Module& m,
                                                 llvm::Value* index, uint64_t laneElems,
                                                 uint64_t statedBytes, unsigned line) {
    if (laneElems <= 1) return index;
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* ity = index->getType();
    llvm::Value* bad = b.CreateICmpNE(
        b.CreateAnd(index, llvm::ConstantInt::get(ity, laneElems - 1)),
        llvm::ConstantInt::get(ity, 0), "align.bad");
    llvm::Function* f = b.GetInsertBlock()->getParent();
    auto* faultBB = llvm::BasicBlock::Create(ctx, "align.fault", f);
    auto* okBB = llvm::BasicBlock::Create(ctx, "align.ok", f);
    b.CreateCondBr(bad, faultBB, okBB,
                   llvm::MDBuilder(ctx).createBranchWeights(1, 1u << 20));
    b.SetInsertPoint(faultBB);
    auto* i64 = llvm::Type::getInt64Ty(ctx);
    llvm::Value* info = llvm::ConstantInt::get(i64, ((uint64_t) line << 8) | statedBytes);
    recordAlignFault(b, m, info, b.CreateSExtOrTrunc(index, i64));
    b.CreateBr(okBB);
    b.SetInsertPoint(okBB);
    return b.CreateAnd(index, llvm::ConstantInt::get(ity, ~(laneElems - 1)), "idx.aligned");
}

// A tile check's record (coop-stated-alignment spec §2.3): plain stores, written only while
// the record is empty. recordAlignFault's compare-and-swap at each of a GEMM's tile sites
// spilled cajeta-llm's q5kWmmaIdMwKernel 16 B on sm_89 in a debug build, and llm's spill
// gate reads the debug build (measured 2026-11-21; the plain form spills nothing). Two lanes
// racing past the empty test can mix their words; either way the record names a real line
// and a real misaligned address or pitch.
void LoweringTarget::recordTileFault(llvm::IRBuilderBase& b, llvm::Module& m,
                                     llvm::Value* info, llvm::Value* index) {
    llvm::LLVMContext& ctx = m.getContext();
    auto* i64 = llvm::Type::getInt64Ty(ctx);
    auto* recTy = llvm::ArrayType::get(i64, 2);
    constexpr unsigned kGlobalAS = 1;   // NVPTX and AMDGPU global memory
    auto* g = m.getGlobalVariable(cajeta::xpu::kAlignFaultGlobal, true);
    if (!g)
        g = new llvm::GlobalVariable(
            m, recTy, /*isConstant=*/false, llvm::GlobalValue::ExternalLinkage,
            llvm::ConstantAggregateZero::get(recTy), cajeta::xpu::kAlignFaultGlobal,
            nullptr, llvm::GlobalValue::NotThreadLocal, kGlobalAS);
    llvm::Value* word0 = b.CreateConstInBoundsGEP2_64(recTy, g, 0, 0);
    llvm::Value* word1 = b.CreateConstInBoundsGEP2_64(recTy, g, 0, 1);
    auto* held = b.CreateLoad(i64, word0, "tp.held");
    held->setVolatile(true);
    llvm::Function* f = b.GetInsertBlock()->getParent();
    auto* writeBB = llvm::BasicBlock::Create(ctx, "tp.write", f);
    auto* doneBB = llvm::BasicBlock::Create(ctx, "tp.written", f);
    b.CreateCondBr(b.CreateICmpEQ(held, llvm::ConstantInt::get(i64, 0)), writeBB, doneBB);
    b.SetInsertPoint(writeBB);
    b.CreateStore(index, word1)->setVolatile(true);
    b.CreateStore(info, word0)->setVolatile(true);
    b.CreateBr(doneBB);
    b.SetInsertPoint(doneBB);
}

void LoweringTarget::recordAlignFault(llvm::IRBuilderBase& b, llvm::Module& m,
                                      llvm::Value* info, llvm::Value* index) {
    llvm::LLVMContext& ctx = m.getContext();
    auto* i64 = llvm::Type::getInt64Ty(ctx);
    auto* recTy = llvm::ArrayType::get(i64, 2);
    constexpr unsigned kGlobalAS = 1;   // NVPTX and AMDGPU global memory
    auto* g = m.getGlobalVariable(cajeta::xpu::kAlignFaultGlobal, true);
    if (!g)
        g = new llvm::GlobalVariable(
            m, recTy, /*isConstant=*/false, llvm::GlobalValue::ExternalLinkage,
            llvm::ConstantAggregateZero::get(recTy), cajeta::xpu::kAlignFaultGlobal,
            nullptr, llvm::GlobalValue::NotThreadLocal, kGlobalAS);
    llvm::Value* word0 = b.CreateConstInBoundsGEP2_64(recTy, g, 0, 0);
    llvm::Value* word1 = b.CreateConstInBoundsGEP2_64(recTy, g, 0, 1);
    auto* cas = b.CreateAtomicCmpXchg(word0, llvm::ConstantInt::get(i64, 0), info,
                                      llvm::MaybeAlign(8), llvm::AtomicOrdering::Monotonic,
                                      llvm::AtomicOrdering::Monotonic);
    llvm::Value* won = b.CreateExtractValue(cas, 1);
    llvm::Function* f = b.GetInsertBlock()->getParent();
    auto* firstBB = llvm::BasicBlock::Create(ctx, "align.first", f);
    auto* doneBB = llvm::BasicBlock::Create(ctx, "align.recorded", f);
    b.CreateCondBr(won, firstBB, doneBB);
    b.SetInsertPoint(firstBB);
    b.CreateStore(index, word1)->setVolatile(true);
    b.CreateBr(doneBB);
    b.SetInsertPoint(doneBB);
}

void LoweringTarget::vectorStore(llvm::IRBuilderBase& b, llvm::Module& m,
                                 llvm::Value* base, llvm::Type* elemTy,
                                 unsigned /*lanes*/, llvm::Value* index,
                                 llvm::Value* value, uint64_t statedAlign) {
    // Symmetric packed store of a `<N x T>` value to `lanes` contiguous elements
    // from element `index`. N is implicit in `value`'s vector type.
    llvm::Value* ptr = bufferElementPtr(b, m, base, elemTy, index);
    auto* st = b.CreateStore(value, ptr);
    st->setAlignment(m.getDataLayout().getABITypeAlign(elemTy));
    if (honorsStatedAlignment())
        cajeta::xpu::stateAlignment(
            b, st, statedAlign,
            m.getDataLayout().getTypeStoreSize(value->getType()).getFixedValue());
}

llvm::Value* LoweringTarget::bufferArrayElement(llvm::IRBuilderBase& b,
                                                llvm::Module& /*m*/,
                                                llvm::Function* /*fn*/,
                                                unsigned /*binding*/,
                                                llvm::Value* arrayBase,
                                                llvm::Type* /*elemTy*/,
                                                llvm::Value* descIndex) {
    // Pointer backends: `arrayBase` points at the [i64 count, i64 h0 ...] handle
    // array the launch marshalled, so bufs[idx] is handle 1+idx reinterpreted as
    // a device pointer. Vulkan overrides to bind a descriptor-array element.
    if (!arrayBase) return nullptr;
    llvm::LLVMContext& ctx = b.getContext();
    llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
    llvm::Value* idx64 = b.CreateIntCast(descIndex, i64, /*isSigned=*/false);
    llvm::Value* slotIdx =
        b.CreateAdd(idx64, llvm::ConstantInt::get(i64, 1), "bufarr.slotidx");
    llvm::Value* hPtr = b.CreateGEP(i64, arrayBase, {slotIdx}, "bufarr.h.ptr");
    llvm::Value* handle = b.CreateLoad(i64, hPtr, "bufarr.h");
    return b.CreateIntToPtr(handle, llvm::PointerType::get(ctx, 0),
                            "bufarr.base");
}

llvm::Value* LoweringTarget::sampleTexture(llvm::IRBuilderBase& /*b*/,
                                           llvm::Module& /*m*/,
                                           llvm::Value* /*texHandle*/,
                                           llvm::Value* /*samplerHandle*/,
                                           llvm::Value* /*u*/,
                                           llvm::Value* /*v*/,
                                           llvm::Value* /*lod*/) {
    // Only backends with hardware image sampling override this; the default
    // rejects a tex.sample() lowered for a backend without it.
    throw cajeta::Exception(
        "XPU kernel lowering: texture sampling not supported on backend '" +
        std::string(name()) + "'", "XPU-N01");
}

llvm::Value* LoweringTarget::fetchTexture(llvm::IRBuilderBase& /*b*/,
                                          llvm::Module& /*m*/,
                                          llvm::Value* /*texHandle*/,
                                          llvm::Value* /*x*/,
                                          llvm::Value* /*y*/,
                                          llvm::Type* /*texelTy*/,
                                          llvm::Value* /*lod*/) {
    // Only backends with an unfiltered image read override this; the default
    // rejects a tex.fetch() lowered for a backend without it.
    throw cajeta::Exception(
        "XPU kernel lowering: texture fetch (texelFetch) not supported on "
        "backend '" + std::string(name()) + "'", "XPU-N01");
}

llvm::Value* LoweringTarget::sampleTexture3D(llvm::IRBuilderBase& /*b*/,
                                             llvm::Module& /*m*/,
                                             llvm::Value* /*texHandle*/,
                                             llvm::Value* /*samplerHandle*/,
                                             llvm::Value* /*u*/,
                                             llvm::Value* /*v*/,
                                             llvm::Value* /*w*/) {
    // Only backends with 3-D hardware image sampling override this.
    throw cajeta::Exception(
        "XPU kernel lowering: 3-D texture sampling not supported on backend '" +
        std::string(name()) + "'", "XPU-N01");
}

llvm::Value* LoweringTarget::fetchTexture3D(llvm::IRBuilderBase& /*b*/,
                                            llvm::Module& /*m*/,
                                            llvm::Value* /*texHandle*/,
                                            llvm::Value* /*x*/,
                                            llvm::Value* /*y*/,
                                            llvm::Value* /*z*/,
                                            llvm::Type* /*texelTy*/) {
    // Only backends with a 3-D unfiltered image read override this.
    throw cajeta::Exception(
        "XPU kernel lowering: 3-D texture fetch not supported on backend '" +
        std::string(name()) + "'", "XPU-N01");
}

llvm::Value* LoweringTarget::sampleTexture1D(llvm::IRBuilderBase& /*b*/,
                                             llvm::Module& /*m*/,
                                             llvm::Value* /*texHandle*/,
                                             llvm::Value* /*samplerHandle*/,
                                             llvm::Value* /*u*/) {
    // Only backends with 1-D hardware image sampling override this.
    throw cajeta::Exception(
        "XPU kernel lowering: 1-D texture sampling not supported on backend '" +
        std::string(name()) + "'", "XPU-N01");
}

llvm::Value* LoweringTarget::fetchTexture1D(llvm::IRBuilderBase& /*b*/,
                                            llvm::Module& /*m*/,
                                            llvm::Value* /*texHandle*/,
                                            llvm::Value* /*x*/,
                                            llvm::Type* /*texelTy*/) {
    // Only backends with a 1-D unfiltered image read override this.
    throw cajeta::Exception(
        "XPU kernel lowering: 1-D texture fetch not supported on backend '" +
        std::string(name()) + "'", "XPU-N01");
}

llvm::Value* LoweringTarget::sampleTexture2DArray(llvm::IRBuilderBase& /*b*/,
                                                  llvm::Module& /*m*/,
                                                  llvm::Value* /*texHandle*/,
                                                  llvm::Value* /*samplerHandle*/,
                                                  llvm::Value* /*u*/,
                                                  llvm::Value* /*v*/,
                                                  llvm::Value* /*layer*/) {
    // Only backends with layered (2-D array) image sampling override this.
    throw cajeta::Exception(
        "XPU kernel lowering: 2-D array texture sampling not supported on "
        "backend '" + std::string(name()) + "'", "XPU-N01");
}

llvm::Value* LoweringTarget::fetchTexture2DArray(llvm::IRBuilderBase& /*b*/,
                                                 llvm::Module& /*m*/,
                                                 llvm::Value* /*texHandle*/,
                                                 llvm::Value* /*x*/,
                                                 llvm::Value* /*y*/,
                                                 llvm::Value* /*layer*/,
                                                 llvm::Type* /*texelTy*/) {
    // Only backends with a layered unfiltered image read override this.
    throw cajeta::Exception(
        "XPU kernel lowering: 2-D array texture fetch not supported on "
        "backend '" + std::string(name()) + "'", "XPU-N01");
}

llvm::Value* LoweringTarget::sampleTextureCube(llvm::IRBuilderBase& /*b*/,
                                               llvm::Module& /*m*/,
                                               llvm::Value* /*texHandle*/,
                                               llvm::Value* /*samplerHandle*/,
                                               llvm::Value* /*x*/,
                                               llvm::Value* /*y*/,
                                               llvm::Value* /*z*/) {
    // Only backends with cube-map image sampling override this.
    throw cajeta::Exception(
        "XPU kernel lowering: cube texture sampling not supported on "
        "backend '" + std::string(name()) + "'", "XPU-N01");
}

void LoweringTarget::storeImage(llvm::IRBuilderBase& /*b*/,
                                llvm::Module& /*m*/,
                                llvm::Value* /*imgHandle*/,
                                llvm::Value* /*x*/, llvm::Value* /*y*/,
                                llvm::Value* /*value*/) {
    // Only backends with a hardware storage-image write override this; the
    // default rejects an img.store() lowered for a backend without it.
    throw cajeta::Exception(
        "XPU kernel lowering: storage-image write not supported on backend '" +
        std::string(name()) + "'", "XPU-N01");
}

llvm::Value* LoweringTarget::loadImage(llvm::IRBuilderBase& /*b*/,
                                       llvm::Module& /*m*/,
                                       llvm::Value* /*imgHandle*/,
                                       llvm::Value* /*x*/, llvm::Value* /*y*/) {
    // Only backends with a hardware storage-image read override this; the
    // default rejects an img.load() lowered for a backend without it.
    throw cajeta::Exception(
        "XPU kernel lowering: storage-image read not supported on backend '" +
        std::string(name()) + "'", "XPU-N01");
}

// Default transcendental: the matching `llvm.*` intrinsic. Correct on CPU (libm)
// and Vulkan (SPIR-V backend -> OpExtInst GLSL.std.450). AMD overrides this.
llvm::Value* LoweringTarget::transcendental(
    llvm::IRBuilderBase& b, llvm::Module& m, const std::string& name,
    llvm::ArrayRef<llvm::Value*> args) {
    llvm::Type* ft = args[0]->getType();
    if (name == "rsqrt") {
        llvm::Function* sq = llvm::Intrinsic::getOrInsertDeclaration(
            &m, llvm::Intrinsic::sqrt, {ft});
        return b.CreateFDiv(llvm::ConstantFP::get(ft, 1.0),
                            b.CreateCall(sq, {args[0]}), "rsqrt");
    }
    static const std::map<std::string, llvm::Intrinsic::ID> ids = {
        {"sin", llvm::Intrinsic::sin}, {"cos", llvm::Intrinsic::cos},
        {"tan", llvm::Intrinsic::tan}, {"asin", llvm::Intrinsic::asin},
        {"acos", llvm::Intrinsic::acos}, {"atan", llvm::Intrinsic::atan},
        {"exp", llvm::Intrinsic::exp}, {"exp2", llvm::Intrinsic::exp2},
        {"log", llvm::Intrinsic::log}, {"log2", llvm::Intrinsic::log2},
        {"log10", llvm::Intrinsic::log10}, {"pow", llvm::Intrinsic::pow},
        {"atan2", llvm::Intrinsic::atan2},
    };
    auto it = ids.find(name);
    if (it == ids.end())
        throw cajeta::Exception("XPU: unknown transcendental '" + name + "'",
                                "XPU-N01");
    llvm::Function* fn =
        llvm::Intrinsic::getOrInsertDeclaration(&m, it->second, {ft});
    return b.CreateCall(fn, std::vector<llvm::Value*>(args.begin(), args.end()));
}

// Default integer dot: the portable widening reduce (correct on CPU/AMD/NVIDIA).
// Vulkan overrides this to emit the DP4a op (llvm.spv.dot4add.*).
llvm::Value* LoweringTarget::integerDot4x8(
    llvm::IRBuilderBase& b, llvm::Module& /*m*/, llvm::Value* a, llvm::Value* c,
    llvm::Value* acc, bool aSigned, bool cSigned) {
    return vecops::idotWiden(b, a, c, acc, aSigned, cSigned);
}

// Default f16 pair dot: fma(a1, c1, fma(a0, c0, acc)) on lanes widened to f32.
llvm::Value* LoweringTarget::floatDot2x16(
    llvm::IRBuilderBase& b, llvm::Module& m, llvm::Value* a, llvm::Value* c,
    llvm::Value* acc) {
    llvm::Type* f32 = llvm::Type::getFloatTy(m.getContext());
    llvm::Function* fma = llvm::Intrinsic::getOrInsertDeclaration(
        &m, llvm::Intrinsic::fma, {f32});
    llvm::Value* run = acc;
    for (unsigned i = 0; i < 2; ++i) {
        llvm::Value* x = b.CreateFPExt(b.CreateExtractElement(a, i), f32, "fdot2.a");
        llvm::Value* y = b.CreateFPExt(b.CreateExtractElement(c, i), f32, "fdot2.c");
        run = b.CreateCall(fma, {x, y, run}, "fdot2.fma");
    }
    return run;
}

// Default runtime lane read: a plain extractelement, which each backend
// legalizes its own way. NVPTX overrides it (its legalization is a stack
// round trip); the CPU backend wants the default, where the stack is cheap
// and store-forwarding is real.
llvm::Value* LoweringTarget::extractLaneDynamic(
    llvm::IRBuilderBase& b, llvm::Module& /*m*/, llvm::Value* vec,
    llvm::Value* idx) {
    return vecops::extractLane(b, vec, idx);
}

// --- shared byteLut16 index analysis ---------------------------------------
// "Can this index reach the table's high half" is the same question on every
// backend; only the instruction it feeds differs. Answered once here so the
// AMDGPU (v_perm_b32) and NVPTX (prmt.b32) overrides share it.

// A vector receiver arrives as a load of the slot it was stored to, through any
// number of bitcasts; peel back to the value that built it.
llvm::Value* LoweringTarget::peelVectorValue(llvm::Value* v) {
    for (int hop = 0; hop < 8; ++hop) {
        if (auto* bc = llvm::dyn_cast<llvm::BitCastInst>(v)) {
            v = bc->getOperand(0);
            continue;
        }
        auto* ld = llvm::dyn_cast<llvm::LoadInst>(v);
        if (ld == nullptr) break;
        auto* al = llvm::dyn_cast<llvm::AllocaInst>(ld->getPointerOperand());
        if (al == nullptr) break;
        llvm::StoreInst* only = nullptr;
        bool multi = false;
        for (llvm::User* u : al->users())
            if (auto* st = llvm::dyn_cast<llvm::StoreInst>(u)) {
                if (only != nullptr) multi = true;
                only = st;
            }
        if (only == nullptr || multi || only->getParent() != ld->getParent()
                || !only->comesBefore(ld))
            break;
        v = only->getValueOperand();
    }
    return v;
}

// Bit 3 clear in every byte of a constant vector, whatever lane width it is
// spelled in.
bool LoweringTarget::allBytesBelowEight(llvm::Constant* c) {
    while (auto* ce = llvm::dyn_cast<llvm::ConstantExpr>(c)) {
        if (ce->getOpcode() != llvm::Instruction::BitCast) return false;
        c = ce->getOperand(0);
    }
    auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(c->getType());
    if (vt == nullptr) return false;
    for (unsigned i = 0; i < vt->getNumElements(); ++i) {
        auto* e = llvm::dyn_cast_or_null<llvm::ConstantInt>(
            c->getAggregateElement(i));
        if (e == nullptr) return false;
        const llvm::APInt& v = e->getValue();
        for (unsigned bit = 3; bit < v.getBitWidth(); bit += 8)
            if (v[bit]) return false;
    }
    return true;
}

// An index the caller has visibly masked so no byte reaches 8 cannot read the
// table's high half.
bool LoweringTarget::masksOffHighHalf(llvm::Value* indices) {
    auto* op = llvm::dyn_cast<llvm::BinaryOperator>(peelVectorValue(indices));
    if (op == nullptr || op->getOpcode() != llvm::Instruction::And)
        return false;
    for (unsigned i = 0; i < 2; ++i)
        if (auto* c = llvm::dyn_cast<llvm::Constant>(op->getOperand(i)))
            if (allBytesBelowEight(c)) return true;
    return false;
}

// Default 4-bit table lookup: the portable spill-and-gather (correct on
// CPU/AMD/NVIDIA/Vulkan). AMDGPU overrides this to emit v_perm_b32.
llvm::Value* LoweringTarget::byteLut16(
    llvm::IRBuilderBase& b, llvm::Module& /*m*/, llvm::Value* indices,
    llvm::Value* table) {
    return vecops::lut4Portable(b, indices, table);
}

// Map a user MemoryOrder to an LLVM AtomicOrdering; Default falls back to the
// backend's established default ordering.
llvm::AtomicOrdering LoweringTarget::toAtomicOrdering(
        MemoryOrder o, llvm::AtomicOrdering fallback) {
    switch (o) {
        case MemoryOrder::Relaxed: return llvm::AtomicOrdering::Monotonic;
        case MemoryOrder::Acquire: return llvm::AtomicOrdering::Acquire;
        case MemoryOrder::Release: return llvm::AtomicOrdering::Release;
        case MemoryOrder::AcqRel:  return llvm::AtomicOrdering::AcquireRelease;
        case MemoryOrder::SeqCst:  return llvm::AtomicOrdering::SequentiallyConsistent;
        case MemoryOrder::Default:
        default:                   return fallback;
    }
}

// cmpxchg failure ordering: LLVM requires it be no stronger than success and
// never Release/AcquireRelease. Downgrade those; pass the rest through.
llvm::AtomicOrdering LoweringTarget::casFailureOrdering(
        llvm::AtomicOrdering success) {
    switch (success) {
        case llvm::AtomicOrdering::Release:        return llvm::AtomicOrdering::Monotonic;
        case llvm::AtomicOrdering::AcquireRelease: return llvm::AtomicOrdering::Acquire;
        default:                                   return success;
    }
}

// Default scoped memory fence: a system-scope `fence` at `order`, with
// Default/Relaxed promoted to AcquireRelease since a relaxed fence is a no-op.
// GPU backends override.
void LoweringTarget::memoryFence(llvm::IRBuilderBase& b, llvm::Module& /*m*/,
                                 FenceScope /*scope*/, MemoryOrder order) {
    llvm::AtomicOrdering ord =
        toAtomicOrdering(order, llvm::AtomicOrdering::AcquireRelease);
    if (ord == llvm::AtomicOrdering::Monotonic)      // a relaxed fence is a no-op
        ord = llvm::AtomicOrdering::AcquireRelease;
    b.CreateFence(ord);
}

// Default async global-to-shared copy: a SYNCHRONOUS thread-strided copy, the
// same structure as CoopStage.panel's contiguous case. Bit-identical to the
// native path, just without compute/transfer overlap. AMDGPU overrides.
void LoweringTarget::asyncCopy(llvm::IRBuilderBase& b, llvm::Module& m,
                               llvm::Value* dstBase, llvm::Type* dstElem,
                               llvm::Value* dstOffset, llvm::Value* srcBase,
                               llvm::Type* srcElem, llvm::Value* srcOffset,
                               llvm::Value* count) {
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    auto i32of = [&](llvm::Value* v) { return b.CreateZExtOrTrunc(v, i32); };
    llvm::Value* tid  = i32of(threadId(b, m, 0));
    llvm::Value* nthr = i32of(workgroupDim(b, m, 0));
    llvm::Value* cnt  = i32of(count);
    llvm::Value* dOff = i32of(dstOffset);
    llvm::Value* sOff = i32of(srcOffset);
    llvm::BasicBlock* pred = b.GetInsertBlock();
    auto* head = llvm::BasicBlock::Create(ctx, "asynccopy.head", fn);
    auto* body = llvm::BasicBlock::Create(ctx, "asynccopy.body", fn);
    auto* exit = llvm::BasicBlock::Create(ctx, "asynccopy.exit", fn);
    b.CreateBr(head);
    b.SetInsertPoint(head);
    llvm::PHINode* e = b.CreatePHI(i32, 2, "asynccopy.e");
    e->addIncoming(tid, pred);
    b.CreateCondBr(b.CreateICmpULT(e, cnt), body, exit);
    b.SetInsertPoint(body);
    llvm::Value* sPtr = bufferElementPtr(
        b, m, srcBase, srcElem, b.CreateZExt(b.CreateAdd(sOff, e), i64));
    llvm::Value* v = b.CreateLoad(srcElem, sPtr, "asynccopy.v");
    llvm::Value* dPtr = bufferElementPtr(
        b, m, dstBase, dstElem, b.CreateZExt(b.CreateAdd(dOff, e), i64));
    b.CreateStore(v, dPtr);
    llvm::Value* eNext = b.CreateAdd(e, nthr);
    e->addIncoming(eNext, body);
    b.CreateBr(head);
    b.SetInsertPoint(exit);
}

// Default async-copy group commit/wait: no-ops. The synchronous fallback above
// already landed the data, so there is nothing in flight to track or wait on.
void LoweringTarget::asyncCommit(llvm::IRBuilderBase&, llvm::Module&) {}

void LoweringTarget::asyncWait(llvm::IRBuilderBase&, llvm::Module&,
                               llvm::Value*) {}

// Default scheduling hints: no-ops. A scheduling hint never changes a kernel's
// result, so a backend without a native intrinsic simply drops it.
void LoweringTarget::schedBarrier(llvm::IRBuilderBase&, llvm::Module&,
                                  uint32_t) {}
void LoweringTarget::schedGroupBarrier(llvm::IRBuilderBase&, llvm::Module&,
                                       uint32_t, uint32_t, uint32_t) {}
void LoweringTarget::schedPriority(llvm::IRBuilderBase&, llvm::Module&,
                                   uint32_t) {}
void LoweringTarget::schedPipelineOpt(llvm::IRBuilderBase&, llvm::Module&,
                                      uint32_t) {}

// Default LDS swizzle: the identity (no permutation). Swizzling is a perf-only
// transform; a backend without it stays correct by addressing the tile linearly.
llvm::Value* LoweringTarget::swizzleAddr(llvm::IRBuilderBase&, llvm::Value* idx,
                                         uint32_t /*stride*/) {
    return idx;
}

// Default block padding: the identity. Like swizzling, it is a perf-only layout
// transform; a backend without it stays correct by addressing the tile linearly.
llvm::Value* LoweringTarget::blockPadAddr(llvm::IRBuilderBase&, llvm::Value* idx,
                                          uint32_t /*period*/, uint32_t /*pad*/) {
    return idx;
}

// Default device printf: rejected. CPU + NVPTX override; AMD/Vulkan need
// hostcall / DebugPrintf runtime integration (deferred).
void LoweringTarget::devicePrintf(llvm::IRBuilderBase&, llvm::Module&,
                                  llvm::Value*, llvm::ArrayRef<llvm::Value*>) {
    throw cajeta::Exception(
        "Debug.printf is not supported on this backend (CPU + NVPTX only; AMD "
        "hostcall / Vulkan DebugPrintf deferred)", "XPU-N01");
}

// Default specialization-constant read for the device-baking backends: the
// runtime sets `__cajeta_xpu_spec_count` + `__cajeta_xpu_spec_values[]` per
// launch, and zero-initialized globals fall back to the baked default.
namespace {
constexpr unsigned kSpecConstantAS = 4;     // NVPTX/AMDGCN constant memory
constexpr unsigned kSpecMaxUserSlots = 60;  // matches the runtime cap (4 + 60 <= 64)

// Get-or-create the two constant-memory spec globals (count + raw 4-byte words).
// Fixed names so the runtime can resolve them; external linkage + zeroinit so
// they are a visible definition the host can write.
std::pair<llvm::GlobalVariable*, llvm::GlobalVariable*>
specConstantGlobals(llvm::Module& m) {
    llvm::LLVMContext& ctx = m.getContext();
    auto* i32 = llvm::Type::getInt32Ty(ctx);
    auto* arrTy = llvm::ArrayType::get(i32, kSpecMaxUserSlots);
    auto* countG = m.getGlobalVariable("__cajeta_xpu_spec_count", true);
    if (!countG) {
        countG = new llvm::GlobalVariable(
            m, i32, /*isConstant=*/false, llvm::GlobalValue::ExternalLinkage,
            llvm::ConstantInt::get(i32, 0), "__cajeta_xpu_spec_count", nullptr,
            llvm::GlobalValue::NotThreadLocal, kSpecConstantAS);
    }
    auto* valsG = m.getGlobalVariable("__cajeta_xpu_spec_values", true);
    if (!valsG) {
        valsG = new llvm::GlobalVariable(
            m, arrTy, /*isConstant=*/false, llvm::GlobalValue::ExternalLinkage,
            llvm::ConstantAggregateZero::get(arrTy), "__cajeta_xpu_spec_values",
            nullptr, llvm::GlobalValue::NotThreadLocal, kSpecConstantAS);
    }
    return {countG, valsG};
}

// Emit `(slot u< count) ? values[slot] : <default-as-i32-word>`, returning the
// raw i32 word (the caller bitcasts to float for getf).
llvm::Value* emitSpecConstantWordRead(llvm::IRBuilderBase& b, llvm::Module& m,
                                      unsigned slot, llvm::Value* defaultWord) {
    if (slot >= kSpecMaxUserSlots) return defaultWord;   // out of range Ã¢ÂÂ default
    llvm::LLVMContext& ctx = m.getContext();
    auto* i32 = llvm::Type::getInt32Ty(ctx);
    auto [countG, valsG] = specConstantGlobals(m);
    llvm::Value* count = b.CreateLoad(i32, countG, /*isVolatile=*/true, "spec.count");
    llvm::Value* inRange = b.CreateICmpULT(
        llvm::ConstantInt::get(i32, slot), count, "spec.inrange");
    llvm::Value* slotPtr = b.CreateInBoundsGEP(
        valsG->getValueType(), valsG,
        {llvm::ConstantInt::get(i32, 0), llvm::ConstantInt::get(i32, slot)},
        "spec.slot");
    llvm::Value* word = b.CreateLoad(i32, slotPtr, /*isVolatile=*/true, "spec.word");
    return b.CreateSelect(inRange, word, defaultWord, "spec.sel");
}
}  // namespace

llvm::Value* LoweringTarget::specConstantI32(llvm::IRBuilderBase& b,
                                             llvm::Module& m, unsigned slot,
                                             int32_t defaultValue) {
    llvm::Value* def = llvm::ConstantInt::get(
        llvm::Type::getInt32Ty(m.getContext()), (uint64_t) (int64_t) defaultValue,
        /*isSigned=*/true);
    return emitSpecConstantWordRead(b, m, slot, def);
}

// f32 companion Ã¢ÂÂ same constant-memory read, on the raw word: default packed as
// its bit pattern, the selected word bitcast back to float.
llvm::Value* LoweringTarget::specConstantF32(llvm::IRBuilderBase& b,
                                             llvm::Module& m, unsigned slot,
                                             float defaultValue) {
    llvm::LLVMContext& ctx = m.getContext();
    auto* i32 = llvm::Type::getInt32Ty(ctx);
    auto* f32 = llvm::Type::getFloatTy(ctx);
    llvm::Value* defWord = b.CreateBitCast(
        llvm::ConstantFP::get(f32, (double) defaultValue), i32, "spec.defbits");
    llvm::Value* word = emitSpecConstantWordRead(b, m, slot, defWord);
    return b.CreateBitCast(word, f32, "spec.f32");
}

// Default float atomic: a system-scope atomicrmw at `order` (Default Ã¢ÂÂ relaxed/
// Monotonic). Selects the native global FP atomic on AMDGPU/NVPTX and a
// lock/cmpxchg on CPU. Vulkan overrides (Device scope + AcquireRelease default).
llvm::Value* LoweringTarget::atomicFloatRMW(
    llvm::IRBuilderBase& b, llvm::Module& m, AtomicFloatOp op,
    llvm::Value* ptr, llvm::Value* value, MemoryOrder order, MemoryScope scope) {
    llvm::AtomicRMWInst::BinOp binop =
        op == AtomicFloatOp::Add ? llvm::AtomicRMWInst::FAdd
      : op == AtomicFloatOp::Min ? llvm::AtomicRMWInst::FMin
                                 : llvm::AtomicRMWInst::FMax;
    return b.CreateAtomicRMW(binop, ptr, value, llvm::MaybeAlign(),
                             toAtomicOrdering(order,
                                              llvm::AtomicOrdering::Monotonic),
                             bufferAtomicScope(m, ptr, scope));
}

// Map an AtomicIntOp (+ signedness for min/max) to the LLVM atomicrmw BinOp. The
// SPIR-V backend picks OpAtomicIAdd/ISub/And/Or/Xor/Exchange/SMin/UMin/SMax/UMax
// from this; AMDGPU/NVPTX select native global atomics; CPU lowers to locked ops.
static llvm::AtomicRMWInst::BinOp atomicIntBinOp(
        LoweringTarget::AtomicIntOp op, bool isSigned) {
    using A = llvm::AtomicRMWInst;
    using O = LoweringTarget::AtomicIntOp;
    switch (op) {
        case O::Add:      return A::Add;
        case O::Sub:      return A::Sub;
        case O::And:      return A::And;
        case O::Or:       return A::Or;
        case O::Xor:      return A::Xor;
        case O::Exchange: return A::Xchg;
        case O::Min:      return isSigned ? A::Min : A::UMin;
        case O::Max:      return isSigned ? A::Max : A::UMax;
    }
    return A::Add;  // unreachable
}

// The default atomic scope: system, which the cpu backend's single observer set
// makes free. GPU backends override with their device and workgroup scopes.
llvm::SyncScope::ID LoweringTarget::bufferAtomicScope(llvm::Module& /*m*/,
                                                      llvm::Value* /*ptr*/,
                                                      MemoryScope /*scope*/) {
    return llvm::SyncScope::System;
}

// Default integer atomic: a relaxed atomicrmw at bufferAtomicScope (native on
// AMDGPU/NVPTX, locked on CPU). Vulkan overrides for Device scope + AcquireRelease.
llvm::Value* LoweringTarget::atomicIntRMW(
    llvm::IRBuilderBase& b, llvm::Module& m, AtomicIntOp op,
    llvm::Value* ptr, llvm::Value* value, bool isSigned, MemoryOrder order,
    MemoryScope scope) {
    return b.CreateAtomicRMW(atomicIntBinOp(op, isSigned), ptr, value,
                             llvm::MaybeAlign(),
                             toAtomicOrdering(order,
                                              llvm::AtomicOrdering::Monotonic),
                             bufferAtomicScope(m, ptr, scope));
}

// Default compare-exchange: a cmpxchg at `order` (Default Ã¢ÂÂ relaxed); returns the
// OLD value (element 0 of the {value, success} aggregate). Vulkan overrides scope.
llvm::Value* LoweringTarget::atomicCompareExchange(
    llvm::IRBuilderBase& b, llvm::Module& m, llvm::Value* ptr,
    llvm::Value* expected, llvm::Value* desired, MemoryOrder order, MemoryScope scope) {
    llvm::AtomicOrdering success =
        toAtomicOrdering(order, llvm::AtomicOrdering::Monotonic);
    llvm::Value* pair = b.CreateAtomicCmpXchg(
        ptr, expected, desired, llvm::MaybeAlign(),
        success, casFailureOrdering(success), bufferAtomicScope(m, ptr, scope));
    return b.CreateExtractValue(pair, 0, "atomic.cas.old");
}

// Default shader clock: llvm.readcyclecounter (CPU rdtsc). AMD/NVPTX/Vulkan
// override with their native device clock.
llvm::Value* LoweringTarget::readClock(llvm::IRBuilderBase& b,
                                       llvm::Module& m) {
    llvm::Function* f = llvm::Intrinsic::getOrInsertDeclaration(
        &m, llvm::Intrinsic::readcyclecounter);
    return b.CreateCall(f, {}, "clock");
}

// Ray query (SPV_KHR_ray_query) is Vulkan-only Ã¢ÂÂ only SpirvTarget overrides
// these. The defaults reject a RayQuery in a kernel lowered for a backend that
// has no ray-query support.
static cajeta::Exception rayQueryUnsupported(const char* backend) {
    return cajeta::Exception(
        "XPU kernel lowering: ray query (RayQuery / AccelerationStructure) is "
        "supported only on the Vulkan backend, not '" + std::string(backend) +
        "' (SPV_KHR_ray_query is a Vulkan-only extension)", "XPU-N02");
}

llvm::Type* LoweringTarget::rayQueryType(llvm::Module& /*m*/) {
    throw rayQueryUnsupported(name());
}

void LoweringTarget::rayQueryInitialize(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*rqPtr*/,
    llvm::Value* /*asHandle*/, llvm::Value* /*rayFlags*/, llvm::Value* /*cullMask*/,
    llvm::Value* /*origin*/, llvm::Value* /*tMin*/, llvm::Value* /*direction*/,
    llvm::Value* /*tMax*/) {
    throw rayQueryUnsupported(name());
}

llvm::Value* LoweringTarget::rayQueryProceed(llvm::IRBuilderBase& /*b*/,
                                             llvm::Module& /*m*/,
                                             llvm::Value* /*rqPtr*/) {
    throw rayQueryUnsupported(name());
}

llvm::Value* LoweringTarget::rayQueryIntersectionType(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*rqPtr*/,
    llvm::Value* /*intersection*/) {
    throw rayQueryUnsupported(name());
}

llvm::Value* LoweringTarget::rayQueryIntersectionPrimitiveIndex(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*rqPtr*/,
    llvm::Value* /*intersection*/) {
    throw rayQueryUnsupported(name());
}

llvm::Value* LoweringTarget::rayQueryIntersectionT(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*rqPtr*/,
    llvm::Value* /*intersection*/) {
    throw rayQueryUnsupported(name());
}

llvm::Value* LoweringTarget::rayQueryIntersectionBarycentrics(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*rqPtr*/,
    llvm::Value* /*intersection*/) {
    throw rayQueryUnsupported(name());
}

llvm::Value* LoweringTarget::rayQueryIntersectionFrontFace(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*rqPtr*/,
    llvm::Value* /*intersection*/) {
    throw rayQueryUnsupported(name());
}

void LoweringTarget::rayQueryConfirmIntersection(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*rqPtr*/) {
    throw rayQueryUnsupported(name());
}

void LoweringTarget::rayQueryGenerateIntersection(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*rqPtr*/,
    llvm::Value* /*tHit*/) {
    throw rayQueryUnsupported(name());
}

static cajeta::Exception coopMatrixUnsupported(const char* backend) {
    return cajeta::Exception(
        "XPU kernel lowering: cooperative matrix (CooperativeMatrix<T,...>) is "
        "supported only on the Vulkan backend, not '" + std::string(backend) +
        "' (SPV_KHR_cooperative_matrix is wired for the Vulkan flavor)",
        "XPU-N03");
}

llvm::Type* LoweringTarget::coopMatrixType(llvm::Module& /*m*/, llvm::Type* /*elem*/,
                                           uint32_t /*rows*/, uint32_t /*cols*/,
                                           uint32_t /*use*/) {
    throw coopMatrixUnsupported(name());
}

llvm::Value* LoweringTarget::subgroupIndex(llvm::IRBuilderBase& b, llvm::Module& /*m*/) {
    return b.getInt32(0);
}

unsigned LoweringTarget::coopMatrixElementCount(llvm::Type* matrixType) {
    if (auto* st = llvm::dyn_cast<llvm::StructType>(matrixType))
        return st->getNumElements();
    if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(matrixType))
        return vt->getNumElements();
    return 0;
}

bool LoweringTarget::asmConstraintAdmits(const std::string&, llvm::Type*,
                                         std::string& why) const {
    why = "inline assembly has no " + std::string(name()) + " form; give the "
          "helper a body as its portable arm";
    return false;
}

llvm::Value* LoweringTarget::mulInt24(llvm::IRBuilderBase& b, llvm::Value* a, llvm::Value* c) {
    return b.CreateMul(a, c, "mul24");
}

llvm::Value* LoweringTarget::bytePermute(llvm::IRBuilderBase& b, llvm::Module& m,
                                         llvm::Value* lo, llvm::Value* hi,
                                         llvm::Value* selector) {
    llvm::Type* i32 = llvm::Type::getInt32Ty(m.getContext());
    llvm::Type* i64 = llvm::Type::getInt64Ty(m.getContext());
    llvm::Value* pair = b.CreateOr(
        b.CreateShl(b.CreateZExt(hi, i64), llvm::ConstantInt::get(i64, 32)),
        b.CreateZExt(lo, i64), "prmt.pair");
    llvm::Value* out = llvm::ConstantInt::get(i32, 0);
    for (unsigned i = 0; i < 4; ++i) {
        llvm::Value* s = b.CreateAnd(
            b.CreateLShr(selector, llvm::ConstantInt::get(i32, 4 * i)),
            llvm::ConstantInt::get(i32, 7), "prmt.sel");
        llvm::Value* byte = b.CreateAnd(
            b.CreateTrunc(
                b.CreateLShr(pair, b.CreateShl(b.CreateZExt(s, i64),
                                               llvm::ConstantInt::get(i64, 3))),
                i32),
            llvm::ConstantInt::get(i32, 0xFF), "prmt.byte");
        out = b.CreateOr(out, b.CreateShl(byte, llvm::ConstantInt::get(i32, 8 * i)),
                         "prmt");
    }
    return out;
}

llvm::Value* LoweringTarget::coopMatrixLoad(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*ptr*/,
    llvm::Value* /*layout*/, llvm::Value* /*stride*/, llvm::Type* /*matrixType*/,
    uint32_t /*rows*/, uint32_t /*cols*/, uint32_t /*use*/,
    uint32_t /*swizzleStride*/, LdsBlockPad /*blockPad*/, uint32_t /*statedAlign*/) {
    throw coopMatrixUnsupported(name());
}

void LoweringTarget::coopMatrixStore(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*ptr*/,
    llvm::Value* /*matrixVal*/, llvm::Value* /*layout*/, llvm::Value* /*stride*/,
    uint32_t /*rows*/, uint32_t /*cols*/, uint32_t /*use*/,
    uint32_t /*swizzleStride*/, LdsBlockPad /*blockPad*/, uint32_t /*statedAlign*/) {
    throw coopMatrixUnsupported(name());
}

void LoweringTarget::coopMatrixStoreAs(
    llvm::IRBuilderBase& b, llvm::Module& m, llvm::Value* ptr, llvm::Value* matrixVal,
    llvm::Type* u, llvm::Value* layout, llvm::Value* stride, uint32_t rows,
    uint32_t cols, uint32_t use, llvm::Type* matrixType, uint32_t swizzleStride,
    LdsBlockPad blockPad, uint32_t /*statedAlign*/) {
    const unsigned n = coopMatrixElementCount(matrixType);
    llvm::Type* comp = nullptr;
    if (auto* st = llvm::dyn_cast<llvm::StructType>(matrixType))
        comp = st->getNumElements() ? st->getElementType(0) : nullptr;
    else if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(matrixType))
        comp = vt->getElementType();
    if (n == 0 || !comp || !comp->isFloatTy())
        unsupported("CooperativeMatrix.storeAs: the " + std::string(name()) +
                    " fragment has no lane-to-element map to convert it through and no "
                    "native converting store; store the float32 tile to a Shared<float32> "
                    "and convert its elements there");
    if (swizzleStride || blockPad.period)
        unsupported("CooperativeMatrix.storeAs into a swizzled or block-padded tile on " +
                    std::string(name()) + "; store to a plain Shared<U> or a KernelBuffer<U>");
    llvm::Type* i32 = llvm::Type::getInt32Ty(m.getContext());
    llvm::Type* i64 = llvm::Type::getInt64Ty(m.getContext());
    llvm::Value* rowMajor = b.CreateICmpEQ(layout, llvm::ConstantInt::get(i32, 0));
    for (unsigned k = 0; k < n; ++k) {
        llvm::Value* row = nullptr;
        llvm::Value* col = nullptr;
        if (!coopMatrixElementCell(b, m, llvm::ConstantInt::get(i32, k), rows, cols, use,
                                   matrixType, row, col))
            unsupported("CooperativeMatrix.storeAs: the " + std::string(name()) +
                        " accumulator has no lane-to-element map");
        llvm::Value* x = llvm::isa<llvm::StructType>(matrixType)
            ? b.CreateExtractValue(matrixVal, k)
            : b.CreateExtractElement(matrixVal, (uint64_t) k);
        llvm::Value* idx = b.CreateSelect(
            rowMajor, b.CreateAdd(b.CreateMul(row, stride), col),
            b.CreateAdd(b.CreateMul(col, stride), row), "cm.sa.idx");
        llvm::Value* at = b.CreateGEP(u, ptr, b.CreateZExt(idx, i64), "cm.sa.ptr");
        b.CreateStore(b.CreateFPTrunc(x, u, "cm.sa.cvt"), at);
    }
}

llvm::Value* LoweringTarget::coopMatrixMulAdd(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*a*/,
    llvm::Value* /*bMat*/, llvm::Value* /*c*/, llvm::Type* /*matrixType*/,
    uint32_t /*signFlags*/, uint32_t /*aLayout*/, uint32_t /*bLayout*/) {
    throw coopMatrixUnsupported(name());
}

llvm::Value* LoweringTarget::coopMatrixSplat(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*value*/,
    llvm::Type* /*matrixType*/) {
    throw coopMatrixUnsupported(name());
}

llvm::Value* LoweringTarget::coopMatrixAddScaled(
    llvm::IRBuilderBase& b, llvm::Module& /*m*/, llvm::Value* acc, llvm::Value* src,
    llvm::Value* s) {
    llvm::IRBuilderBase::FastMathFlagGuard guard(b);
    b.setFastMathFlags(llvm::FastMathFlags());
    std::function<llvm::Value*(llvm::Value*, llvm::Value*)> one =
        [&](llvm::Value* x, llvm::Value* y) -> llvm::Value* {
            llvm::Type* t = x->getType();
            unsigned n = 0;
            if (auto* st = llvm::dyn_cast<llvm::StructType>(t)) n = st->getNumElements();
            else if (auto* at = llvm::dyn_cast<llvm::ArrayType>(t)) n = (unsigned) at->getNumElements();
            if (n) {
                llvm::Value* out = llvm::UndefValue::get(t);
                for (unsigned i = 0; i < n; ++i)
                    out = b.CreateInsertValue(
                        out, one(b.CreateExtractValue(x, i), b.CreateExtractValue(y, i)), i);
                return out;
            }
            llvm::Value* sv = s;
            if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(t))
                sv = b.CreateVectorSplat(vt->getNumElements(), s);
            return b.CreateFAdd(x, b.CreateFMul(sv, y, "cm.as.m"), "cm.as");
        };
    return one(acc, src);
}

llvm::Value* LoweringTarget::coopMatrixFromWords(
    llvm::IRBuilderBase& b, llvm::Module& /*m*/, llvm::Value* const w[4],
    llvm::Type* matrixType, uint32_t /*rows*/, uint32_t /*cols*/,
    uint32_t /*use*/) {
    // The default is the AMD WMMA case the verb was written for: the four
    // words ARE this lane's fragment, so building it is four inserts. The
    // generic caller has already checked the <4 x i32> shape for any backend
    // that reports coopMatrixFromWordsIsLaneFragment().
    llvm::Type* i32 = llvm::Type::getInt32Ty(b.getContext());
    llvm::Value* frag = llvm::UndefValue::get(matrixType);
    for (unsigned k = 0; k < 4; ++k)
        frag = b.CreateInsertElement(frag, w[k],
                                     llvm::ConstantInt::get(i32, k),
                                     "cm.fw" + std::to_string(k));
    return frag;
}

llvm::Value* LoweringTarget::coopMatrixEpilogueAccum(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*accVal*/,
    llvm::Value* /*faccVal*/, llvm::Value* /*rowFPtr*/, llvm::Type* /*rowETy*/,
    llvm::Value* /*colFPtr*/, llvm::Type* /*colETy*/,
    llvm::Value* /*rowGPtr*/, llvm::Value* /*colGPtr*/,
    llvm::Value* /*colFScalar*/, llvm::Value* /*colGScalar*/,
    llvm::Value* /*colFStride*/, llvm::Value* /*colGStride*/) {
    // Unreachable by construction: the tier scan demotes verb-using kernels on
    // any backend where coopMatrixEpilogueSupported() is false.
    throw coopMatrixUnsupported(name());
}

llvm::Value* LoweringTarget::coopMatrixScaledAccumI32(
    llvm::IRBuilderBase& /*b*/, llvm::Module& /*m*/, llvm::Value* /*accVal*/,
    llvm::Value* /*iaccVal*/, llvm::Value* /*colS*/,
    llvm::Value* /*colSPtr*/, llvm::Type* /*colSETy*/,
    llvm::Value* /*colSStride*/) {
    // A backend that claims coopMatrixEpilogueSupported() owes this override:
    // the 24-bit multiply is per-ISA and there is no portable stand-in that
    // keeps the full-rate contract.
    unsupported("CooperativeMatrix.scaledAccumI32: the '" +
                std::string(name()) + "' backend reports native epilogue "
                "support but does not implement the 24-bit integer "
                "accumulate");
}

llvm::Type* LoweringTarget::bufferParamType(llvm::Module& m,
                                            llvm::Type* /*elemTy*/) {
    // NVPTX/AMDGPU: a buffer base is a global (addrspace 1) pointer Ã¢ÂÂ the same
    // type createKernel gives a kernel buffer param, so a helper arg matches it.
    return llvm::PointerType::get(m.getContext(), kGlobalAS);
}

llvm::Type* LoweringTarget::textureParamType(llvm::Module& m) {
    // Default (NVPTX emit-only): cudaTextureObject_t is a 64-bit handle by value.
    // AMDGPU overrides to ptr addrspace(4) (the HIP texture object).
    return llvm::Type::getInt64Ty(m.getContext());
}

// Admit the kernel parameters: Buffer<T>/arrays carry an element type,
// primitives a scalar type. The classification is backend-neutral; HOW they
// become a signature is the backend's call.
static std::vector<LoweringTarget::KernelParam> collectParams(
        const MethodPtr& method, llvm::LLVMContext& ctx) {
    std::vector<LoweringTarget::KernelParam> params;
    if (DeviceStructInfo self = instanceDeviceSelf(method, ctx); self.type)
        params.push_back({"this", /*isBuffer=*/false, self.type, /*isSigned=*/false});
    for (auto& p : method->getParameterList()) {
        if (!p) continue;
        if (p->getName() == "this") continue;
        CajetaTypePtr t = p->getType();
        if (isFieldlessClassType(t)) continue;
        if (isTextureType(t) || isTexture3DType(t) || isTexture1DType(t) ||
            isTexture2DArrayType(t) || isTextureCubeType(t)) {
            llvm::Type* texel = nullptr;
            bool texelSigned = true;
            if (auto cls = std::dynamic_pointer_cast<CajetaClass>(t)) {
                if (!cls->getTypeArguments().empty()) {
                    CajetaTypePtr arg0 = cls->getTypeArguments()[0];
                    texel = deviceScalarType(arg0, ctx);
                    texelSigned = typeIsSigned(arg0);
                }
            }
            if (!texel) texel = llvm::Type::getFloatTy(ctx);  // default texel (float32)
            LoweringTarget::KernelParam kp{p->getName(), /*isBuffer=*/false,
                                           texel, texelSigned,
                                           /*isTexture=*/true, /*isSampler=*/false};
            kp.textureDim = isTexture3DType(t) ? 3
                          : (isTexture1DType(t) ? 1
                          : (isTexture2DArrayType(t) ? 4
                          : (isTextureCubeType(t) ? 5 : 2)));
            params.push_back(kp);
        } else if (isImageType(t)) {
            params.push_back({p->getName(), /*isBuffer=*/false,
                              llvm::Type::getFloatTy(ctx), /*isSigned=*/true,
                              /*isTexture=*/false, /*isSampler=*/false,
                              /*isAccelStruct=*/false, /*isImage=*/true});
        } else if (isSamplerType(t)) {
            DeviceStructInfo si = deviceStructInfo(t, ctx);
            llvm::Type* sty = si.type
                ? (llvm::Type*) si.type
                : (llvm::Type*) llvm::StructType::get(
                      ctx, {llvm::Type::getInt32Ty(ctx),
                            llvm::Type::getInt32Ty(ctx)});
            params.push_back({p->getName(), /*isBuffer=*/false, sty,
                              /*isSigned=*/false,
                              /*isTexture=*/false, /*isSampler=*/true});
        } else if (isAccelStructType(t)) {
            params.push_back({p->getName(), /*isBuffer=*/false,
                              llvm::Type::getInt64Ty(ctx), /*isSigned=*/false,
                              /*isTexture=*/false, /*isSampler=*/false,
                              /*isAccelStruct=*/true});
        } else if (auto arr = std::dynamic_pointer_cast<CajetaArray>(t);
                   arr && isBufferType(arr->getElementType())) {
            llvm::Type* elem = nullptr;
            bool elemSigned = true;
            if (auto cls = std::dynamic_pointer_cast<CajetaClass>(
                    arr->getElementType())) {
                if (!cls->getTypeArguments().empty()) {
                    CajetaTypePtr arg0 = cls->getTypeArguments()[0];
                    elem = deviceScalarType(arg0, ctx);
                    if (!elem) elem = deviceVectorType(arg0, ctx);
                    elemSigned = typeIsSigned(arg0);
                }
            }
            if (!elem) elem = llvm::Type::getFloatTy(ctx);
            LoweringTarget::KernelParam kp{p->getName(), /*isBuffer=*/true, elem,
                                           elemSigned};
            kp.isBufferArray = true;
            params.push_back(kp);
        } else if (isCooperativeMatrixType(t)) {
            // A @Device helper's fragment parameter (spec §4.2): the
            // caller's fragment by reference. Bound in lowerBody from the
            // declared type; a kernel cannot take one.
            LoweringTarget::KernelParam kp{p->getName(), /*isBuffer=*/false,
                                           nullptr, /*isSigned=*/true};
            kp.isFragment = true;
            params.push_back(kp);
        } else if (t && t->toCanonical().compare(0, 18, "cajeta.xpu.Shared<") == 0) {
            // A @Device helper's Shared<T> panel parameter: the caller's
            // shared array by reference, bound like a buffer base. Only the
            // plain form: a Swizzled or BlockPadded tile's map is keyed by
            // its base and would not follow it through the call.
            llvm::Type* elem = nullptr;
            bool elemSigned = true;
            if (auto cls = std::dynamic_pointer_cast<CajetaClass>(t)) {
                if (!cls->getTypeArguments().empty()) {
                    elem = deviceScalarType(cls->getTypeArguments()[0], ctx);
                    elemSigned = typeIsSigned(cls->getTypeArguments()[0]);
                }
            }
            if (!elem) elem = llvm::Type::getFloatTy(ctx);
            LoweringTarget::KernelParam kp{p->getName(), /*isBuffer=*/true, elem,
                                           elemSigned};
            kp.isShared = true;
            params.push_back(kp);
        } else if (isBufferType(t)) {
            llvm::Type* elem = nullptr;
            bool elemSigned = true;
            if (auto cls = std::dynamic_pointer_cast<CajetaClass>(t)) {
                if (!cls->getTypeArguments().empty()) {
                    CajetaTypePtr arg0 = cls->getTypeArguments()[0];
                    elem = deviceScalarType(arg0, ctx);
                    if (!elem) elem = deviceVectorType(arg0, ctx);  // Buffer<Vector<..>>
                    elemSigned = typeIsSigned(arg0);
                }
            }
            if (!elem) elem = llvm::Type::getFloatTy(ctx);  // default element
            params.push_back({p->getName(), /*isBuffer=*/true, elem, elemSigned});
        } else if (llvm::Type* st = deviceScalarType(t, ctx)) {
            params.push_back({p->getName(), /*isBuffer=*/false, st,
                              typeIsSigned(t)});
        } else if (llvm::Type* mt = deviceMatrixType(t, ctx)) {
            params.push_back({p->getName(), /*isBuffer=*/false, mt,
                              /*isSigned=*/false});
        } else if (llvm::Type* vt = deviceVectorType(t, ctx)) {
            // A vector carries its element's SIGNED_FLAG, as a local's
            // declared type does: a Vector<int8,32> @Device parameter read
            // unsigned lowered its dotAccum as dp4a.u32.s32 (cajeta-llm's
            // Q8_0 Cols kernel, 2026-10-24).
            params.push_back({p->getName(), /*isBuffer=*/false, vt,
                              typeIsSigned(t)});
        } else if (DeviceStructInfo si = deviceStructInfo(t, ctx); si.type) {
            params.push_back({p->getName(), /*isBuffer=*/false, si.type,
                              /*isSigned=*/false});
        } else {
            unsupported("kernel parameter type '" +
                        (t ? t->toCanonical() : std::string("?")) + "'");
        }
        if (!params.empty() &&
            p->findAnnotation(XpuAttr::PushConstant) != nullptr) {
            LoweringTarget::KernelParam& last = params.back();
            if (!last.isBuffer && !last.isTexture && !last.isImage &&
                !last.isSampler && !last.isAccelStruct && !last.isBufferArray) {
                last.isPushConstant = true;
            }
        }
    }
    return params;
}

std::vector<KernelArgument> kernelArguments(const MethodPtr& method, llvm::LLVMContext& ctx) {
    std::vector<KernelArgument> out;
    if (!method) return out;
    for (auto& p : collectParams(method, ctx))
        out.push_back({p.name, p.type, p.isSigned,
                       p.isBuffer && !p.isBufferArray && !p.isTexture && !p.isImage && !p.isAccelStruct && !p.isSampler});
    return out;
}

std::vector<KernelParamInfo> collectKernelParamInfo(const MethodPtr& method,
                                                    llvm::LLVMContext& ctx,
                                                    const llvm::DataLayout& dl) {
    std::vector<KernelParamInfo> info;
    if (!method) return info;
    for (auto& p : collectParams(method, ctx)) {
        uint8_t kind = KernelParamInfo::Scalar;
        unsigned bytes = 0;
        if (p.isTexture) {
            kind = KernelParamInfo::Texture;
        } else if (p.isImage) {
            kind = KernelParamInfo::Image;
        } else if (p.isSampler) {
            kind = KernelParamInfo::Sampler;
        } else if (p.isAccelStruct) {
            kind = KernelParamInfo::AccelStruct;
        } else if (p.isBufferArray) {
            kind = KernelParamInfo::BufferArray;   // checked before isBuffer (both true)
        } else if (p.isBuffer) {
            kind = KernelParamInfo::Buffer;
        } else if (p.type) {
            // The marshalled by-value footprint must use the HOST module's real
            // DataLayout and, for an aggregate or vector, its alloc size:
            // getScalarSizeInBits() on a vector returns the ELEMENT width.
            bytes = (p.type->isStructTy() || p.type->isVectorTy())
                ? (unsigned) dl.getTypeAllocSize(p.type)
                : (p.type->getScalarSizeInBits() + 7u) / 8u;
        }
        info.push_back({kind, bytes});
    }
    return info;
}

// Base default for wave rotate: the width-agnostic shuffle form, so NVPTX/AMD/
// CPU get rotate for free and Vulkan overrides with the native op. Keep the
// (laneId+delta) mod width semantics in lock-step with that native op.
llvm::Value* LoweringTarget::waveRotate(llvm::IRBuilderBase& b, llvm::Module& m,
                                        llvm::Value* value, llvm::Value* delta) {
    llvm::Value* lane = waveLaneId(b, m);
    llvm::Value* width = waveWidth(b, m);
    llvm::Value* src = b.CreateURem(
        b.CreateAdd(lane, delta), width, "wave.rotate.src");
    return waveShuffle(b, m, value, src);
}

// Base default for the exclusive prefix scan: a width-agnostic Hillis-Steele
// scan over the existing wave seams, so a backend with no native op still gets
// one. Vulkan overrides to OpGroupNonUniform ExclusiveScan; CPU to a VFABI form.
llvm::Value* LoweringTarget::waveScan(llvm::IRBuilderBase& b, llvm::Module& m,
                                      WaveScanOp op, llvm::Value* value) {
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::Value* lane = waveLaneId(b, m);
    llvm::Value* width = waveWidth(b, m);
    auto combine = [&](llvm::Value* x, llvm::Value* y) {
        return op == WaveScanOp::Sum ? b.CreateAdd(x, y) : b.CreateMul(x, y);
    };
    // Inclusive Hillis-Steele: acc[i] op= acc[i-d] for d = 1,2,4,... < width, so
    // the trip count is log2(width).
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    llvm::BasicBlock* preheader = b.GetInsertBlock();
    llvm::BasicBlock* loop = llvm::BasicBlock::Create(ctx, "scan.loop", fn);
    llvm::BasicBlock* done = llvm::BasicBlock::Create(ctx, "scan.done", fn);
    b.CreateBr(loop);
    b.SetInsertPoint(loop);
    llvm::PHINode* accPhi = b.CreatePHI(i32, 2, "scan.acc");
    llvm::PHINode* dPhi = b.CreatePHI(i32, 2, "scan.d");
    accPhi->addIncoming(value, preheader);
    dPhi->addIncoming(llvm::ConstantInt::get(i32, 1), preheader);
    // pred = lane >= d; read acc from lane-d, clamped to a valid lane when pred
    // is false since the select discards it.
    llvm::Value* pred = b.CreateICmpUGE(lane, dPhi);
    llvm::Value* srcRaw = b.CreateSub(lane, dPhi);
    llvm::Value* src = b.CreateSelect(pred, srcRaw, lane);
    llvm::Value* other = waveShuffleDivergent(b, m, accPhi, src);
    llvm::Value* acc = b.CreateSelect(pred, combine(accPhi, other), accPhi);
    llvm::Value* dNext = b.CreateShl(dPhi, 1);
    accPhi->addIncoming(acc, loop);
    dPhi->addIncoming(dNext, loop);
    b.CreateCondBr(b.CreateICmpULT(dNext, width), loop, done);
    b.SetInsertPoint(done);
    llvm::PHINode* inc = b.CreatePHI(i32, 1, "scan.inclusive");
    inc->addIncoming(acc, loop);
    // Exclusive = inclusive shifted up one lane: exc[i] = inc[i-1], exc[0] = id.
    llvm::Value* identity =
        llvm::ConstantInt::get(i32, op == WaveScanOp::Sum ? 0 : 1);
    llvm::Value* isFirst = b.CreateICmpEQ(
        lane, llvm::ConstantInt::get(i32, 0));
    llvm::Value* prevLane = b.CreateSelect(
        isFirst, lane, b.CreateSub(lane, llvm::ConstantInt::get(i32, 1)));
    llvm::Value* prev = waveShuffleDivergent(b, m, inc, prevLane);
    return b.CreateSelect(isFirst, identity, prev);
}

// The int64 shuffle default: two i32 halves through the backend's own shuffle.
llvm::Value* LoweringTarget::waveShuffle64(llvm::IRBuilderBase& b, llvm::Module& m,
                                           llvm::Value* value, llvm::Value* srcLane) {
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
    llvm::Value* lo = b.CreateTrunc(value, i32, "shfl64.lo");
    llvm::Value* hi = b.CreateTrunc(b.CreateLShr(value, 32), i32, "shfl64.hi");
    llvm::Value* slo = b.CreateZExtOrTrunc(waveShuffleDivergent(b, m, lo, srcLane), i32);
    llvm::Value* shi = b.CreateZExtOrTrunc(waveShuffleDivergent(b, m, hi, srcLane), i32);
    return b.CreateOr(b.CreateZExt(slo, i64),
                      b.CreateShl(b.CreateZExt(shi, i64), 32), "shfl64");
}

// The int64 reduce default: the XOR butterfly over the whole width, every lane
// combining with its partner at distance 1, 2, 4, ... through waveShuffle64.
llvm::Value* LoweringTarget::waveReduce64(llvm::IRBuilderBase& b, llvm::Module& m,
                                          WaveReduce64Op op, llvm::Value* value) {
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
    llvm::Value* lane = waveLaneId(b, m);
    llvm::Value* width = waveWidth(b, m);
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    llvm::BasicBlock* preheader = b.GetInsertBlock();
    llvm::BasicBlock* loop = llvm::BasicBlock::Create(ctx, "red64.loop", fn);
    llvm::BasicBlock* done = llvm::BasicBlock::Create(ctx, "red64.done", fn);
    b.CreateBr(loop);
    b.SetInsertPoint(loop);
    llvm::PHINode* accPhi = b.CreatePHI(i64, 2, "red64.acc");
    llvm::PHINode* dPhi = b.CreatePHI(i32, 2, "red64.d");
    accPhi->addIncoming(value, preheader);
    dPhi->addIncoming(llvm::ConstantInt::get(i32, 1), preheader);
    llvm::Value* other = waveShuffle64(b, m, accPhi, b.CreateXor(lane, dPhi, "red64.src"));
    llvm::Value* acc;
    if (op == WaveReduce64Op::Sum)
        acc = b.CreateAdd(accPhi, other, "red64.sum");
    else if (op == WaveReduce64Op::SMax)
        acc = b.CreateSelect(b.CreateICmpSGT(accPhi, other), accPhi, other, "red64.max");
    else
        acc = b.CreateSelect(b.CreateICmpSLT(accPhi, other), accPhi, other, "red64.min");
    llvm::Value* dNext = b.CreateShl(dPhi, 1);
    accPhi->addIncoming(acc, loop);
    dPhi->addIncoming(dNext, loop);
    b.CreateCondBr(b.CreateICmpULT(dNext, width), loop, done);
    b.SetInsertPoint(done);
    llvm::PHINode* res = b.CreatePHI(i64, 1, "red64.result");
    res->addIncoming(acc, loop);
    return res;
}

// The int64 exclusive scan default: waveScan's Hillis-Steele sum over waveShuffle64.
llvm::Value* LoweringTarget::waveScan64(llvm::IRBuilderBase& b, llvm::Module& m,
                                        llvm::Value* value) {
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
    llvm::Value* lane = waveLaneId(b, m);
    llvm::Value* width = waveWidth(b, m);
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    llvm::BasicBlock* preheader = b.GetInsertBlock();
    llvm::BasicBlock* loop = llvm::BasicBlock::Create(ctx, "scan64.loop", fn);
    llvm::BasicBlock* done = llvm::BasicBlock::Create(ctx, "scan64.done", fn);
    b.CreateBr(loop);
    b.SetInsertPoint(loop);
    llvm::PHINode* accPhi = b.CreatePHI(i64, 2, "scan64.acc");
    llvm::PHINode* dPhi = b.CreatePHI(i32, 2, "scan64.d");
    accPhi->addIncoming(value, preheader);
    dPhi->addIncoming(llvm::ConstantInt::get(i32, 1), preheader);
    llvm::Value* pred = b.CreateICmpUGE(lane, dPhi);
    llvm::Value* src = b.CreateSelect(pred, b.CreateSub(lane, dPhi), lane);
    llvm::Value* other = waveShuffle64(b, m, accPhi, src);
    llvm::Value* acc = b.CreateSelect(pred, b.CreateAdd(accPhi, other), accPhi);
    llvm::Value* dNext = b.CreateShl(dPhi, 1);
    accPhi->addIncoming(acc, loop);
    dPhi->addIncoming(dNext, loop);
    b.CreateCondBr(b.CreateICmpULT(dNext, width), loop, done);
    b.SetInsertPoint(done);
    llvm::PHINode* inc = b.CreatePHI(i64, 1, "scan64.inclusive");
    inc->addIncoming(acc, loop);
    llvm::Value* isFirst = b.CreateICmpEQ(lane, llvm::ConstantInt::get(i32, 0));
    llvm::Value* prevLane = b.CreateSelect(
        isFirst, lane, b.CreateSub(lane, llvm::ConstantInt::get(i32, 1)));
    llvm::Value* prev = waveShuffle64(b, m, inc, prevLane);
    return b.CreateSelect(isFirst, llvm::ConstantInt::get(i64, 0), prev);
}

// The max and min exclusive scan default: waveScan's Hillis-Steele loop, the value moved by
// the 32-bit shuffle or by waveShuffle64.
llvm::Value* LoweringTarget::waveScanMinMax(llvm::IRBuilderBase& b, llvm::Module& m, bool isMax,
                                            llvm::Value* value) {
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::Type* ty = value->getType();
    const bool is64 = ty->isIntegerTy(64);
    auto shuffle = [&](llvm::Value* v, llvm::Value* src) -> llvm::Value* {
        return is64 ? waveShuffle64(b, m, v, src)
                    : b.CreateZExtOrTrunc(waveShuffleDivergent(b, m, v, src), ty);
    };
    auto combine = [&](llvm::Value* x, llvm::Value* y) {
        return b.CreateBinaryIntrinsic(isMax ? llvm::Intrinsic::smax : llvm::Intrinsic::smin, x, y);
    };
    const unsigned bits = ty->getIntegerBitWidth();
    llvm::Value* ident = llvm::ConstantInt::get(ty, isMax ? llvm::APInt::getSignedMinValue(bits)
                                                          : llvm::APInt::getSignedMaxValue(bits));
    llvm::Value* lane = waveLaneId(b, m);
    llvm::Value* width = waveWidth(b, m);
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    llvm::BasicBlock* preheader = b.GetInsertBlock();
    llvm::BasicBlock* loop = llvm::BasicBlock::Create(ctx, "scanmm.loop", fn);
    llvm::BasicBlock* done = llvm::BasicBlock::Create(ctx, "scanmm.done", fn);
    b.CreateBr(loop);
    b.SetInsertPoint(loop);
    llvm::PHINode* accPhi = b.CreatePHI(ty, 2, "scanmm.acc");
    llvm::PHINode* dPhi = b.CreatePHI(i32, 2, "scanmm.d");
    accPhi->addIncoming(value, preheader);
    dPhi->addIncoming(llvm::ConstantInt::get(i32, 1), preheader);
    llvm::Value* pred = b.CreateICmpUGE(lane, dPhi);
    llvm::Value* src = b.CreateSelect(pred, b.CreateSub(lane, dPhi), lane);
    llvm::Value* other = shuffle(accPhi, src);
    llvm::Value* acc = b.CreateSelect(pred, combine(accPhi, other), accPhi);
    llvm::Value* dNext = b.CreateShl(dPhi, 1);
    accPhi->addIncoming(acc, loop);
    dPhi->addIncoming(dNext, loop);
    b.CreateCondBr(b.CreateICmpULT(dNext, width), loop, done);
    b.SetInsertPoint(done);
    llvm::PHINode* inc = b.CreatePHI(ty, 1, "scanmm.inclusive");
    inc->addIncoming(acc, loop);
    llvm::Value* isFirst = b.CreateICmpEQ(lane, llvm::ConstantInt::get(i32, 0));
    llvm::Value* prevLane = b.CreateSelect(
        isFirst, lane, b.CreateSub(lane, llvm::ConstantInt::get(i32, 1)));
    return b.CreateSelect(isFirst, ident, shuffle(inc, prevLane));
}

// The shared XOR butterfly: every lane combines with its partner at distance d
// for d = 1, 2, 4, ... while d < `bound`. bound == waveWidth gives a whole-wave
// reduce; bound == seg gives an independent reduce per aligned seg-lane group.
static llvm::Value* waveReduceF32Butterfly(LoweringTarget& t,
                                           llvm::IRBuilderBase& b,
                                           llvm::Module& m,
                                           LoweringTarget::WaveReduceFOp op,
                                           llvm::Value* value,
                                           llvm::Value* bound) {
    using WaveReduceFOp = LoweringTarget::WaveReduceFOp;
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::Type* f32 = llvm::Type::getFloatTy(ctx);
    llvm::Value* lane = t.waveLaneId(b, m);
    llvm::Value* width = bound;
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    llvm::BasicBlock* preheader = b.GetInsertBlock();
    llvm::BasicBlock* loop = llvm::BasicBlock::Create(ctx, "fred.loop", fn);
    llvm::BasicBlock* done = llvm::BasicBlock::Create(ctx, "fred.done", fn);
    b.CreateBr(loop);
    b.SetInsertPoint(loop);
    llvm::PHINode* accPhi = b.CreatePHI(f32, 2, "fred.acc");
    llvm::PHINode* dPhi = b.CreatePHI(i32, 2, "fred.d");
    accPhi->addIncoming(value, preheader);
    dPhi->addIncoming(llvm::ConstantInt::get(i32, 1), preheader);
    llvm::Value* src = b.CreateXor(lane, dPhi, "fred.src");
    llvm::Value* otherBits = t.waveShuffleDivergent(
        b, m, b.CreateBitCast(accPhi, i32), src);
    llvm::Value* other = b.CreateBitCast(otherBits, f32);
    llvm::Value* acc = op == WaveReduceFOp::Sum
        ? b.CreateFAdd(accPhi, other, "fred.sum")
        : b.CreateBinaryIntrinsic(op == WaveReduceFOp::Max ? llvm::Intrinsic::maxnum
                                                           : llvm::Intrinsic::minnum,
                                  accPhi, other, llvm::FMFSource(), "fred.max");
    llvm::Value* dNext = b.CreateShl(dPhi, 1);
    accPhi->addIncoming(acc, loop);
    dPhi->addIncoming(dNext, loop);
    b.CreateCondBr(b.CreateICmpULT(dNext, width), loop, done);
    b.SetInsertPoint(done);
    llvm::PHINode* res = b.CreatePHI(f32, 1, "fred.result");
    res->addIncoming(acc, loop);
    return res;
}

llvm::Value* LoweringTarget::waveReduceF32(llvm::IRBuilderBase& b,
                                           llvm::Module& m, WaveReduceFOp op,
                                           llvm::Value* value) {
    return waveReduceF32Butterfly(*this, b, m, op, value, waveWidth(b, m));
}

llvm::Value* LoweringTarget::waveReduceF32Segmented(llvm::IRBuilderBase& b,
                                                    llvm::Module& m,
                                                    WaveReduceFOp op,
                                                    llvm::Value* value,
                                                    llvm::Value* seg) {
    // A seg wider than the wave is not this primitive's job - that regime
    // combines across waves through LDS - so clamp to min(seg, width).
    llvm::Value* width = waveWidth(b, m);
    llvm::Value* useSeg = b.CreateSelect(
        b.CreateICmpULT(seg, width), seg, width, "seg.clamp");
    return waveReduceF32Butterfly(*this, b, m, op, value, useSeg);
}

// Quad (2x2) op defaults: width-agnostic forms built on the wave seams, so
// NVPTX/AMDGPU/CPU take these and Vulkan overrides with native ops. A quad is
// the four lanes [laneId & ~3 .. +3].
llvm::Value* LoweringTarget::quadBroadcast(llvm::IRBuilderBase& b,
                                           llvm::Module& m, llvm::Value* value,
                                           llvm::Value* index) {
    // Read from lane (laneId & ~3) + index Ã¢ÂÂ the `index`-th lane of this quad.
    llvm::Type* i32 = llvm::Type::getInt32Ty(m.getContext());
    llvm::Value* lane = waveLaneId(b, m);
    llvm::Value* quadBase =
        b.CreateAnd(lane, llvm::ConstantInt::get(i32, ~3u), "quad.base");
    llvm::Value* src = b.CreateAdd(quadBase, index, "quad.bcast.src");
    return waveShuffleDivergent(b, m, value, src);
}

llvm::Value* LoweringTarget::quadSwap(llvm::IRBuilderBase& b, llvm::Module& m,
                                      llvm::Value* value, unsigned direction) {
    // Partner = laneId ^ (direction+1): horiz ^1, vert ^2, diag ^3.
    llvm::Type* i32 = llvm::Type::getInt32Ty(m.getContext());
    llvm::Value* lane = waveLaneId(b, m);
    llvm::Value* src = b.CreateXor(
        lane, llvm::ConstantInt::get(i32, direction + 1), "quad.swap.src");
    return waveShuffleDivergent(b, m, value, src);
}

// The four vote bits of this lane's quad: (ballot(pred) >> (laneId & ~3)) & 0xF.
// all = nibble == 0xF; any = nibble != 0. Assumes full quads (inactive lanes
// ballot 0, matching the native RequireFullQuadsKHR semantics).
static llvm::Value* quadNibble(LoweringTarget& t, llvm::IRBuilderBase& b,
                               llvm::Module& m, llvm::Value* pred) {
    llvm::LLVMContext& ctx = m.getContext();
    llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::Value* mask = t.waveBallot(b, m, pred);   // i64
    llvm::Value* lane = t.waveLaneId(b, m);         // i32
    llvm::Value* quadBase =
        b.CreateAnd(lane, llvm::ConstantInt::get(i32, ~3u));
    llvm::Value* shifted = b.CreateLShr(mask, b.CreateZExt(quadBase, i64));
    return b.CreateAnd(shifted, llvm::ConstantInt::get(i64, 0xF), "quad.nibble");
}

llvm::Value* LoweringTarget::quadAll(llvm::IRBuilderBase& b, llvm::Module& m,
                                     llvm::Value* pred) {
    llvm::Value* nib = quadNibble(*this, b, m, pred);
    return b.CreateICmpEQ(nib, llvm::ConstantInt::get(nib->getType(), 0xF),
                          "quad.all");
}

llvm::Value* LoweringTarget::quadAny(llvm::IRBuilderBase& b, llvm::Module& m,
                                     llvm::Value* pred) {
    llvm::Value* nib = quadNibble(*this, b, m, pred);
    return b.CreateICmpNE(nib, llvm::ConstantInt::get(nib->getType(), 0),
                          "quad.any");
}

// CAJETA_XPU_REF_SURVEY=<file>: append one line per kernel lowered, saying
// whether the reference interpreter can run it and, if not, everything it
// refuses. The measure of how much of a library the conformance corpus can
// check today.
static void surveyForReference(const MethodPtr& method, const std::string& kname) {
    const char* path = std::getenv("CAJETA_XPU_REF_SURVEY");
    if (!path || !*path) return;
    static std::set<std::string> seen;
    if (!seen.insert(kname).second) return;
    std::vector<std::string> why = reference::refusals(method);
    std::ofstream out(path, std::ios::app);
    out << kname << '\t' << (why.empty() ? "RUNS" : "REFUSED") << '\t' << why.size();
    for (auto& w : why) out << '\t' << w;
    out << '\n';
}

llvm::Function* lowerKernel(const MethodPtr& method, llvm::Module& deviceModule,
                            LoweringTarget& target, const std::string& entryName) {
    if (!method) unsupported("null kernel method");
    llvm::LLVMContext& ctx = deviceModule.getContext();

    std::vector<LoweringTarget::KernelParam> params = collectParams(method, ctx);

    std::string kname = entryName.empty() ? kernelRegistryName(method) : entryName;
    llvm::Function* fn = target.createKernel(deviceModule, kname, params);
    surveyForReference(method, kname);

    if (auto attr = XpuKernelAttr::from(*method); attr && !attr->occupancyError().empty())
        unsupported(attr->occupancyError() + " (on " + kname + ")");
    if (auto attr = XpuKernelAttr::from(*method); attr && !attr->waveError().empty())
        unsupported(attr->waveError() + " (on " + kname + ")");
    // An explicit @Occupancy override is applied before the auto budgeting, so
    // it wins.
    if (auto attr = XpuKernelAttr::from(*method); attr && attr->hasOccupancy()) {
        if (attr->maxThreads() && attr->maxWaves())
            unsupported("@Occupancy on " + kname + " declares both maxThreads and "
                        "maxWaves; they are two spellings of one bound, so declare "
                        "maxWaves for a kernel built as N waves per workgroup and "
                        "maxThreads for one built as N threads");
        target.applyOccupancy(fn, *attr);
    }
    if (auto attr = XpuKernelAttr::from(*method); attr && attr->waveWidth()) {
        int w = *attr->waveWidth();
        const bool pinned = w >= 1 && target.pinWaveWidth(fn, (unsigned) w);
        // One member of a family built per width, on a backend whose wave is never
        // that width: the plan selects the member built for the device's wave, and
        // this one is out of target here.
        if (!pinned && w >= 1 && attr->waveWidthFromTemplate())
            throw cajeta::Exception(
                "@Wave(width = " + std::to_string(w) + ") from a template argument on a "
                + target.name() + " kernel, whose wave cannot be " + std::to_string(w)
                + " lanes: out of target",
                kWaveOutOfTargetId);
        if (!pinned)
            unsupported("@Wave(width = " + std::to_string(w) + ") on a " + target.name()
                        + " kernel, whose wave cannot be " + std::to_string(w) + " lanes");
    }

    DeviceLowerer lowerer(deviceModule, fn, target);
    lowerer.setParams(std::move(params));
    if (auto attr = XpuKernelAttr::from(*method); attr && attr->maxThreads())
        lowerer.setBlockLimit(*attr->maxThreads());
    if (auto attr = XpuKernelAttr::from(*method);
            attr && attr->waveWidth() && *attr->waveWidth() > 1 && attr->maxThreads() && target.softwareTileOncePerWave())
        lowerer.setTileShareWave((unsigned) *attr->waveWidth());
    if (auto attr = XpuKernelAttr::from(*method); attr && attr->maxWaves() && !attr->maxThreads())
        lowerer.setStagingSubgroups(*attr->maxWaves());
    if (method->pinnedLaunchBlock()) lowerer.setPinnedBlock(*method->pinnedLaunchBlock());
    target.setPinnedBlock(method->pinnedLaunchBlock());
    struct PinReset {
        LoweringTarget& t;
        ~PinReset() { t.setPinnedBlock(std::nullopt); }
    } pinReset{target};
    // Per-kernel cache of lowered @Device helpers, so each is emitted once and
    // recursion is caught; the functions themselves live in the module.
    DeviceLowerer::DeviceFnCache deviceFns;
    lowerer.setDeviceContext(method->getParent(), &deviceFns);
    lowerer.lowerBody(method);
    lowerer.closeTileVerbs();
    if (workgroupReduceUnderDivergence(*fn))
        unsupported(lowerer.workgroupVerbs() + " under work-item-divergent control flow in " + kname +
                    " (every lane of the workgroup must reach it, and none may return "
                    "before it)");
    // If the kernel used a cross-lane subgroup op, ask the backend for maximal
    // reconvergence (a no-op where it is not modelled).
    if (lowerer.usedSubgroupOp())
        target.onSubgroupOpsUsed(fn, deviceModule);
    // The wave is final now; a per-kernel-wave target resolves maxWaves here.
    if (auto attr = XpuKernelAttr::from(*method); attr && attr->hasOccupancy())
        target.finishOccupancy(fn, *attr);
    // Honour the author's parameter declarations against the LOWERED body:
    // `@Streaming` tags loads/stores non-temporal where the backend supports it,
    // `@Access(m)` is checked for a contradiction (a compile error).
    applyAccessDeclarations(*fn, method, target.supportsNontemporal());
    return fn;
}

} // namespace xpu
} // namespace cajeta
