// Vulkan/SPIR-V kernel registration pass — see header. Structurally identical
// to Nvptx/AmdgpuRegistration; only the binary format differs.

#include "VulkanRegistration.h"
#include "cajeta/xpu/core/KernelManifest.h"
#include "cajeta/xpu/core/XpuKernelGate.h"
#include <algorithm>
#include <optional>
#include "SpirvBackend.h"
#include "SpirvKernelLowering.h"

#include "../lowering/KernelLowering.h"
#include "../lowering/LoweringTarget.h"
#include "cajeta/method/Method.h"
#include "cajeta/xpu/core/XpuAttributes.h"
#include "cajeta/xpu/core/XpuKernelAttr.h"
#include "cajeta/error/Exception.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

#include <optional>
#include <cstdio>
#include <cstdlib>

namespace cajeta {
namespace xpu {
namespace vulkan {

// True when the module's prologue declares OpCapability `cap`.
static bool spirvDeclaresCapability(const std::vector<uint8_t>& spirv, uint32_t cap) {
    const uint32_t* w = reinterpret_cast<const uint32_t*>(spirv.data());
    const size_t nw = spirv.size() / 4;
    for (size_t i = 5; i < nw;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
        if (wc == 0 || op == 54) break;
        if (op == 17 && wc == 2 && w[i + 1] == cap) return true;
        i += wc;
    }
    return false;
}

    namespace {
        // The subgroup widths that get a virtual variant: 8 to 128, or CAJETA_XPU_VK_VIRTUAL, a
        // comma list ("0" for none).
        std::vector<unsigned> virtualSubgroups() {
            std::vector<unsigned> out;
            const char* env = std::getenv("CAJETA_XPU_VK_VIRTUAL");
            if (!env) return {8, 16, 32, 64, 128};
            for (const char* p = env; p && *p;) {
                unsigned v = (unsigned) std::strtoul(p, const_cast<char**>(&p), 10);
                if (v >= 4 && (v & (v - 1)) == 0) out.push_back(v);
                while (*p == ',' || *p == ' ') ++p;
                if (*p && (*p < '0' || *p > '9')) break;
            }
            return out;
        }

        /** Bytes of workgroup storage (address space 3) the device module's globals declare. */
        unsigned workgroupBytes(const llvm::Module& m) {
            uint64_t n = 0;
            for (const llvm::GlobalVariable& g : m.globals())
                if (g.getAddressSpace() == 3)
                    n += m.getDataLayout().getTypeAllocSize(g.getValueType());
            return (unsigned) n;
        }

        /** The bytes of each lane-map type's staging array (float32, int32, float16) that only lane-map branches use, or none when there is no such array. */
        std::optional<std::array<unsigned, 3>> laneMapBytes(const llvm::Module& m) {
            static const char* const kNames[3] = {"cajeta_cmstage_float", "cajeta_cmstage_i32",
                                                  "cajeta_cmstage_half"};
            std::array<unsigned, 3> v{};
            bool any = false;
            for (int i = 0; i < 3; i++) {
                const llvm::GlobalVariable* g = m.getGlobalVariable(kNames[i], true);
                if (!g || g->getAddressSpace() != 3 ||
                    g->hasAttribute(LoweringTarget::kStagingUnconditional))
                    continue;
                v[i] = (unsigned) m.getDataLayout().getTypeAllocSize(g->getValueType());
                any = true;
            }
            if (!any) return std::nullopt;
            return v;
        }

        /** The most workgroup memory any targeted Vulkan device offers (RADV 64 KB, NVIDIA 48 KB); a kernel needing more is refused at build. */
        constexpr unsigned kVulkanSharedCeiling = 65536;

        /** The workgroup bytes the device module needs on its best path: all of it less the staging only lane-map branches use. */
        unsigned bestPathWorkgroupBytes(const llvm::Module& m) {
            unsigned n = workgroupBytes(m);
            if (auto lane = laneMapBytes(m))
                for (unsigned b : *lane) n -= std::min(n, b);
            return n;
        }

        // A virtual variant that cannot lower leaves the native kernel registered, so it is a note.
        void noteVirtualSkipped(const std::string& name, const std::string& why) {
            fprintf(stderr, "cajeta: note: [xpu-virtual-skipped] %s: %s\n", name.c_str(), why.c_str());
        }
    } // namespace

    int emitKernelRegistration(const std::vector<MethodPtr>& kernels,
                               llvm::Module& hostModule,
                               const std::string& arch,
                               std::vector<KernelManifest>* manifests) {
        if (kernels.empty()) return 0;

        // A FRESH TargetMachine per kernel: the SPIR-V backend keeps codegen
        // state on it, and reusing one across kernels corrupts that state.
        if (!createSpirvTargetMachine(arch)) return 0;

        llvm::LLVMContext& ctx = hostModule.getContext();
        llvm::Type* i32Ty = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(ctx);
        llvm::Type* voidTy = llvm::Type::getVoidTy(ctx);
        llvm::PointerType* ptrTy = llvm::PointerType::get(ctx, 0);
        llvm::IRBuilder<> b(ctx);

        // void __cajeta_xpu_register_module(i8* name, i8* image, i64 len)
        llvm::FunctionType* regTy =
            llvm::FunctionType::get(voidTy, {ptrTy, ptrTy, i64Ty, i32Ty}, false);
        llvm::FunctionCallee regFn =
            hostModule.getOrInsertFunction("__cajeta_xpu_register_module_be", regTy);

        // void __cajeta_xpu_register_kernel_params(i8* name, i32 count,
        //                                          i8* kind, i32* byteSize)
        llvm::FunctionType* kpTy = llvm::FunctionType::get(
            voidTy, {ptrTy, i32Ty, ptrTy, ptrTy}, false);
        llvm::FunctionCallee kpFn = hostModule.getOrInsertFunction(
            "__cajeta_xpu_register_kernel_params", kpTy);

        // Emits one SPIR-V variant of `method`; `registerKparams` is true only
        // for the primary variant, since the variants share that metadata.
        bool lastDeclaresCoop = false;   // the last native module's OpCapability CooperativeMatrixKHR
        unsigned lastLayoutWave = 0;     // the wave the last native module's tile layout assumes, 0 none
        bool lastUsesFdot2 = false;      // the last native module has an f16 dotSum
        bool lastDeclaresFloat64 = false; // the last native module's OpCapability Float64
        bool lastPtStagesShared = false;  // the last "$pt" module stages a tile through Shared memory
        auto emitVariant = [&](const MethodPtr& method, const std::string& regName,
                               bool software, bool registerKparams,
                               unsigned virtualWave = 0, unsigned virtualSubgroup = 0,
                               bool portableTiles = false, bool mixedDot = false,
                               bool float64Pairs = false) -> bool {
            const bool rung = virtualSubgroup || portableTiles || mixedDot || float64Pairs;
            if (unloweredHoldsBeforeLowering(*method, "vulkan")) {
                if (virtualSubgroup) noteVirtualSkipped(regName, "held before lowering");
                else reportUnloweredKernel(*method, regName, "vulkan",
                                           "held before lowering (@Unlowered hold = true)");
                return false;
            }
            auto tm = createSpirvTargetMachine(arch);
            if (!tm) return false;
            llvm::LLVMContext devCtx;
            llvm::Module devMod("xpu.dev." + regName, devCtx);
            configureDeviceModule(devMod, *tm);
            llvm::Function* kfn = nullptr;
            try {
                kfn = virtualSubgroup
                    ? lowerVirtualKernel(method, devMod, regName, virtualWave, virtualSubgroup)
                    : portableTiles ? lowerKernelPortableTiles(method, devMod, regName)
                    : mixedDot ? lowerKernelMixedDot(method, devMod, regName)
                    : float64Pairs ? lowerKernelFloat64Pairs(method, devMod, regName)
                    : lowerKernel(method, devMod, software, regName);
            } catch (cajeta::Exception& ex) {
                // A contradicted @Access is the author's error, never a skip.
                if (ex.getErrorId() == "CAJETA_ERROR_XPU_ACCESS_CONTRADICTED"
                        || ex.getErrorId() == "CAJETA_ERROR_XPU_ACCESS_UNKNOWN") throw;
                // XPU-N01: no device code, so a launch would find no kernel.
                if (rung) noteVirtualSkipped(regName, ex.getMessage());
                else reportUnloweredKernel(*method, regName, "vulkan", ex.getMessage());
                return false;
            }
            if (!kfn) return false;
            if (portableTiles) {
                lastPtStagesShared = false;
                const std::string spec = "cajeta_spec_" + std::to_string(LoweringTarget::kPtLayoutSpecId);
                if (llvm::GlobalVariable* gv = devMod.getGlobalVariable(spec, true))
                    if (auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(gv->getInitializer()))
                        lastPtStagesShared = (ci->getZExtValue() & LoweringTarget::kPtStagesShared) != 0;
            }
            // Access modes come off the lowered IR, before SPIR-V codegen.
            KernelAccessSummary access = classifyKernelAccess(*kfn, method);
            if (!rung && !software) {
                lastLayoutWave = 0;
                lastUsesFdot2 = false;
                for (llvm::Function& f : devMod)
                    if (f.hasFnAttribute("cajeta.uses-fdot2")) lastUsesFdot2 = true;
                for (llvm::Function& f : devMod)
                    if (f.hasFnAttribute("cajeta.layout-wave")) {
                        unsigned w = 0;
                        f.getFnAttribute("cajeta.layout-wave").getValueAsString().getAsInteger(10, w);
                        lastLayoutWave = std::max(lastLayoutWave, w);
                    }
            }

            if (unsigned need = bestPathWorkgroupBytes(devMod); need > kVulkanSharedCeiling) {
                const std::string why = "it needs " + std::to_string(need)
                    + " bytes of shared memory a workgroup and no targeted Vulkan device offers more than "
                    + std::to_string(kVulkanSharedCeiling);
                if (rung) noteVirtualSkipped(regName, why);
                else reportUnloweredKernel(*method, regName, "vulkan", why);
                return false;
            }
            std::string codegenFailure;
            std::vector<uint8_t> spirv = emitSpirv(devMod, *tm, &codegenFailure);
            if (spirv.empty()) {
                if (!codegenFailure.empty() && rung)
                    noteVirtualSkipped(regName, "LLVM SPIR-V codegen: " + codegenFailure);
                else if (!codegenFailure.empty())
                    reportUnloweredKernel(*method, regName, "vulkan",
                                          "LLVM SPIR-V codegen: " + codegenFailure);
                return false;
            }

            if (float64Pairs && spirvDeclaresCapability(spirv, 10)) {
                noteVirtualSkipped(regName, "the module still declares Float64");
                return false;
            }
            if (mixedDot && !spirvDeclaresCapability(spirv, 6912)) {
                noteVirtualSkipped(regName, "no f16 dot pair reached the mixed-float dot");
                return false;
            }
            if (!rung && !software) {
                constexpr uint32_t kOpCapability = 17, kCapCooperativeMatrixKHR = 6022;
                lastDeclaresCoop = false;
                lastDeclaresFloat64 = spirvDeclaresCapability(spirv, 10);
                const uint32_t* w = reinterpret_cast<const uint32_t*>(spirv.data());
                const size_t nw = spirv.size() / 4;
                for (size_t i = 5; i < nw;) {
                    const uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFFu;
                    if (wc == 0) break;
                    if (op == kOpCapability && wc == 2 && w[i + 1] == kCapCooperativeMatrixKHR)
                        lastDeclaresCoop = true;
                    if (op == 54) break;   // OpFunction: the capabilities are all above it
                    i += wc;
                }
            }
            // Pipeline statistics are a driver fact; the footprint holds the declared wave width and
            // the static workgroup bytes, which the runtime checks against the device's limit.
            std::optional<KernelManifest> manifest;
            if (registerKparams) {
                KernelManifest m;
                m.kernel = qualifiedKernelName(method);
                m.block = method->pinnedLaunchBlock();
                m.target = "spirv/" + arch;
                m.codeHash = sha256Hex(spirv.data(), spirv.size());
                m.compilerVersion = compilerVersionString();
                m.xpuAbiVersion = CAJETA_XPU_ABI_VERSION;
                applyAccess(m, access);
                applyNativeOps(m, kfn);
                if (auto attr = XpuKernelAttr::from(*method); attr && attr->waveWidth())
                    m.waveWidth = (unsigned) *attr->waveWidth();
                else if (lastLayoutWave)
                    m.waveWidth = lastLayoutWave;
                m.ldsStaticBytes = workgroupBytes(devMod);
                m.ldsLaneMapBytes = laneMapBytes(devMod);
                applyCost(m, method);
                manifest = std::move(m);
            }

            llvm::Constant* dataInit = llvm::ConstantDataArray::get(
                ctx, llvm::ArrayRef<uint8_t>(spirv.data(), spirv.size()));
            auto* spvGV = new llvm::GlobalVariable(
                hostModule, dataInit->getType(), /*isConstant=*/true,
                llvm::GlobalValue::PrivateLinkage, dataInit,
                "xpu.spirv." + regName);
            spvGV->setAlignment(llvm::MaybeAlign(8));

            llvm::FunctionType* ctorTy = llvm::FunctionType::get(voidTy, false);
            llvm::Function* ctor = llvm::Function::Create(
                ctorTy, llvm::GlobalValue::InternalLinkage,
                "__cajeta_xpu_reg_ctor." + regName, hostModule);
            llvm::BasicBlock* bb = llvm::BasicBlock::Create(ctx, "entry", ctor);
            b.SetInsertPoint(bb);
            llvm::Value* nameStr =
                b.CreateGlobalString(regName, "xpu.kname." + regName);
            b.CreateCall(regFn, {nameStr, spvGV,
                                 llvm::ConstantInt::get(i64Ty, spirv.size()),
                                 llvm::ConstantInt::get(i32Ty, 2)});  // CAJ_XPU_VULKAN

            // The runtime binds buffers directly, scalars as 1-element SSBOs.
            if (registerKparams) {
                std::vector<KernelParamInfo> info =
                    collectKernelParamInfo(method, ctx, hostModule.getDataLayout());
                if (!info.empty()) {
                    std::vector<uint8_t> kinds;
                    std::vector<uint32_t> sizes;
                    kinds.reserve(info.size());
                    sizes.reserve(info.size());
                    for (auto& pi : info) {
                        kinds.push_back(pi.kind);
                        sizes.push_back(pi.byteSize);
                    }
                    llvm::Constant* kindInit = llvm::ConstantDataArray::get(
                        ctx, llvm::ArrayRef<uint8_t>(kinds.data(), kinds.size()));
                    auto* kindGV = new llvm::GlobalVariable(
                        hostModule, kindInit->getType(), /*isConstant=*/true,
                        llvm::GlobalValue::PrivateLinkage, kindInit,
                        "xpu.kpkind." + regName);
                    llvm::Constant* szInit = llvm::ConstantDataArray::get(
                        ctx, llvm::ArrayRef<uint32_t>(sizes.data(), sizes.size()));
                    auto* szGV = new llvm::GlobalVariable(
                        hostModule, szInit->getType(), /*isConstant=*/true,
                        llvm::GlobalValue::PrivateLinkage, szInit,
                        "xpu.kpsz." + regName);
                    b.CreateCall(kpFn, {nameStr,
                                        llvm::ConstantInt::get(
                                            i32Ty, (uint32_t) info.size()),
                                        kindGV, szGV});
                }
            }
            if (manifest)
                emitManifestRegistration(hostModule, b, nameStr, /*CAJ_XPU_VULKAN=*/2,
                                         arch, *manifest);
            b.CreateRetVoid();

            llvm::appendToGlobalCtors(hostModule, ctor, /*priority=*/65535);
            if (manifest && manifests) manifests->push_back(*manifest);
            return true;
        };

        // A kernel uses ray query iff it has an AccelerationStructure parameter.
        auto usesRayQuery = [&](const MethodPtr& method) -> bool {
            for (auto& pi :
                 collectKernelParamInfo(method, ctx, hostModule.getDataLayout()))
                if (pi.kind == KernelParamInfo::AccelStruct) return true;
            return false;
        };

        int emitted = 0;
        for (auto& method : kernels) {
            if (!method || !isKernel(*method)) continue;
            const std::string entryName = kernelRegistryName(method);
            if (auto attr = XpuKernelAttr::from(*method); attr && !attr->isTarget("vulkan")) {
                emitOffTargetRegistration(hostModule, entryName, /*CAJ_XPU_VULKAN=*/2);
                continue;
            }
            if (!emitVariant(method, entryName, /*software=*/false,
                             /*registerKparams=*/true))
                continue;
            noteKernelLowered(*method, entryName, "vulkan");
            ++emitted;
            // A kernel on native cooperative matrices also gets a "<name>$pt" variant on the
            // portable tile, which a device without them launches instead.
            const bool ptStagesShared = lastDeclaresCoop
                && emitVariant(method, entryName + "$pt", /*software=*/false,
                               /*registerKparams=*/false, 0, 0, /*portableTiles=*/true)
                && lastPtStagesShared;
            // A kernel with an f16 dotSum also gets a "<name>$d2" variant on the mixed-float dot,
            // which a device with VK_VALVE_shader_mixed_float_dot_product launches instead.
            if (lastUsesFdot2)
                emitVariant(method, entryName + "$d2", /*software=*/false,
                            /*registerKparams=*/false, 0, 0, false, /*mixedDot=*/true);
            // A @Float64Pairs kernel on f64 also gets a "<name>$f2" variant on f32 pairs, which a
            // device without f64 launches instead.
            if (lastDeclaresFloat64 && isFloat64Pairs(*method))
                emitVariant(method, entryName + "$f2", /*software=*/false,
                            /*registerKparams=*/false, 0, 0, false, false, /*float64Pairs=*/true);
            // A ray-query kernel also gets a "<name>$sw" software-BVH variant.
            if (usesRayQuery(method))
                emitVariant(method, entryName + "$sw", /*software=*/true,
                            /*registerKparams=*/false);
            unsigned vwave = 0;
            if (auto attr = XpuKernelAttr::from(*method); attr && attr->waveWidth())
                vwave = (unsigned) *attr->waveWidth();
            else
                vwave = lastLayoutWave;
            // A "$pt" tile staged through Shared also gets virtual waves of 32 over narrower subgroups (9.2.6).
            const bool wideOnly = !vwave && ptStagesShared;
            if (wideOnly) vwave = 32;
            if (vwave)
                for (unsigned s : virtualSubgroups())
                    if (s != vwave && s <= 2u * vwave && !(wideOnly && s > vwave))
                        emitVariant(method, entryName + "$v" + std::to_string(s),
                                    /*software=*/false, /*registerKparams=*/false, vwave, s);
        }
        return emitted;
    }

    // --- Graphics shader registration (cajeta-gfx §4) ----------------------

    namespace {
        /// The SPIR-V ShaderStage for a method's stage annotation, or nullopt.
        std::optional<ShaderStage> stageOf(const Method& m) {
            if (isVertex(m))      return ShaderStage::Vertex;
            if (isFragment(m))    return ShaderStage::Fragment;
            if (isGeometry(m))    return ShaderStage::Geometry;
            if (isTessControl(m)) return ShaderStage::TessControl;
            if (isTessEval(m))    return ShaderStage::TessEval;
            if (isMesh(m))        return ShaderStage::Mesh;
            if (isTask(m))        return ShaderStage::Task;
            return std::nullopt;
        }
    } // namespace

    // A graphics stage binds inputs as interface variables, so no kparams.
    int emitGraphicsRegistration(const std::vector<MethodPtr>& shaders,
                                 llvm::Module& hostModule,
                                 const std::string& arch) {
        if (shaders.empty()) return 0;

        llvm::LLVMContext& ctx = hostModule.getContext();
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(ctx);
        llvm::Type* i32Ty = llvm::Type::getInt32Ty(ctx);
        llvm::Type* voidTy = llvm::Type::getVoidTy(ctx);
        llvm::PointerType* ptrTy = llvm::PointerType::get(ctx, 0);
        llvm::IRBuilder<> b(ctx);

        // void __cajeta_xpu_register_module_be(name, image, len, backend)
        llvm::FunctionType* regTy =
            llvm::FunctionType::get(voidTy, {ptrTy, ptrTy, i64Ty, i32Ty}, false);
        llvm::FunctionCallee regFn =
            hostModule.getOrInsertFunction("__cajeta_xpu_register_module_be", regTy);

        int emitted = 0;
        for (auto& method : shaders) {
            if (!method || !isGraphicsShader(*method)) continue;
            if (hasShaderStageConflict(*method)) continue;  // ill-formed; skip
            auto stage = stageOf(*method);
            if (!stage) continue;

            // A FRESH per-stage TargetMachine, for the reason the kernel path has.
            auto tm = createSpirvTargetMachineForStage(*stage, arch);
            if (!tm) continue;  // this stage's target env isn't in this build

            const std::string regName = method->getName();
            llvm::LLVMContext devCtx;
            llvm::Module devMod("xpu.gfx." + regName, devCtx);
            configureDeviceModuleForStage(devMod, *tm, *stage, arch);
            llvm::Function* sfn = nullptr;
            try {
                sfn = lowerGraphicsShader(method, devMod, *stage, regName);
            } catch (cajeta::Exception&) {
                // XPU-N01 leaves this stage unregistered, never fatal.
                continue;
            }
            if (!sfn) continue;

            std::vector<uint8_t> spirv = emitSpirv(devMod, *tm);
            if (spirv.empty()) continue;  // codegen error (logged)

            llvm::Constant* dataInit = llvm::ConstantDataArray::get(
                ctx, llvm::ArrayRef<uint8_t>(spirv.data(), spirv.size()));
            auto* spvGV = new llvm::GlobalVariable(
                hostModule, dataInit->getType(), /*isConstant=*/true,
                llvm::GlobalValue::PrivateLinkage, dataInit,
                "xpu.spirv." + regName);
            spvGV->setAlignment(llvm::MaybeAlign(8));

            llvm::FunctionType* ctorTy = llvm::FunctionType::get(voidTy, false);
            llvm::Function* ctor = llvm::Function::Create(
                ctorTy, llvm::GlobalValue::InternalLinkage,
                "__cajeta_xpu_reg_ctor." + regName, hostModule);
            llvm::BasicBlock* bb = llvm::BasicBlock::Create(ctx, "entry", ctor);
            b.SetInsertPoint(bb);
            llvm::Value* nameStr =
                b.CreateGlobalString(regName, "xpu.kname." + regName);
            b.CreateCall(regFn, {nameStr, spvGV,
                                 llvm::ConstantInt::get(i64Ty, spirv.size()),
                                 llvm::ConstantInt::get(i32Ty, 2)});  // CAJ_XPU_VULKAN
            b.CreateRetVoid();

            llvm::appendToGlobalCtors(hostModule, ctor, /*priority=*/65535);
            ++emitted;
        }
        return emitted;
    }

} // namespace vulkan
} // namespace xpu
} // namespace cajeta
