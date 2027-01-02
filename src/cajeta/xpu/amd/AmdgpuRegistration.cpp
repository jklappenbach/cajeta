// AMDGPU kernel registration pass — see header. Structurally identical to
// NvptxRegistration, differing only in the binary format behind the entry name.

#include "cajeta/xpu/cpu/CpuAccessBounds.h"
#include "AmdgpuRegistration.h"
#include "AmdgpuBackend.h"
#include "AmdgpuKernelLowering.h"

#include "../lowering/KernelLowering.h"
#include "../core/XpuKernelGate.h"
#include "../core/KernelExtent.h"
#include "cajeta/method/Method.h"
#include "cajeta/compile/CajetaModule.h"
#include "cajeta/xpu/core/XpuAttributes.h"
#include "cajeta/xpu/core/XpuKernelAttr.h"
#include "cajeta/xpu/core/KernelManifest.h"
#include "cajeta/xpu/core/DeviceProfile.h"
#include "cajeta/error/Exception.h"

#include <algorithm>
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include <cstdio>
#include <memory>

namespace {
    // Per-work-item bytes of portable software CooperativeMatrix storage the
    // lowering recorded on this kernel; 0 when it used none.
    uint64_t softwareCoopTileBytesOf(const llvm::Function* kfn) {
        if (!kfn || !kfn->hasFnAttribute("cajeta-cooptile-bytes")) return 0;
        llvm::StringRef v =
            kfn->getFnAttribute("cajeta-cooptile-bytes").getValueAsString();
        uint64_t bytes = 0;
        if (v.getAsInteger(10, bytes)) return 0;
        return bytes;
    }
    // The largest private segment `entry` takes in any of the per-arch code objects.
    unsigned scratchOf(const std::vector<cajeta::xpu::amd::ArchHsaco>& perArch, const std::string& entry) {
        unsigned most = 0;
        for (const auto& ah : perArch)
            for (const auto& fp : cajeta::xpu::amd::readCodeObjectFootprint(ah.hsaco))
                if (fp.name == entry && fp.privateSegmentBytes > most) most = fp.privateSegmentBytes;
        return most;
    }

} // namespace

namespace cajeta {
namespace xpu {
namespace amd {

    int emitKernelRegistration(const std::vector<MethodPtr>& kernels,
                               llvm::Module& hostModule,
                               const std::string& arch,
                               const KernelMaxThreads& maxThreads,
                               std::vector<KernelManifest>* manifests) {
        if (kernels.empty()) return 0;

        // `arch` may be a comma-separated list, giving a multi-arch bundle. One
        // TargetMachine configures the device modules; the datalayout is arch-neutral.
        std::vector<std::string> archList = splitArchList(arch);
        if (archList.empty()) return 0;
        auto tm = createAmdgpuTargetMachine(archList[0]);
        if (!tm) return 0;

        llvm::LLVMContext& ctx = hostModule.getContext();
        llvm::Type* i32Ty = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(ctx);
        llvm::Type* voidTy = llvm::Type::getVoidTy(ctx);
        llvm::PointerType* ptrTy = llvm::PointerType::get(ctx, 0);
        llvm::IRBuilder<> b(ctx);

        llvm::FunctionType* regTy =
            llvm::FunctionType::get(voidTy, {ptrTy, ptrTy, i64Ty, i32Ty}, false);
        llvm::FunctionCallee regFn =
            hostModule.getOrInsertFunction("__cajeta_xpu_register_module_be", regTy);

        // register_kernel_params(name, count, kind, byteSize): how launch finds textures.
        llvm::FunctionType* kpTy = llvm::FunctionType::get(
            voidTy, {ptrTy, i32Ty, ptrTy, ptrTy}, false);
        llvm::FunctionCallee kpFn = hostModule.getOrInsertFunction(
            "__cajeta_xpu_register_kernel_params", kpTy);


        int emitted = 0;
        for (auto& method : kernels) {
            if (!method || !isKernel(*method)) continue;
            const std::string entryName = kernelRegistryName(method);
            if (auto attr = XpuKernelAttr::from(*method); attr && !attr->isTarget("amdgpu")) {
                emitOffTargetRegistration(hostModule, entryName, /*CAJ_XPU_HIP=*/1);
                continue;
            }
            if (unloweredHoldsBeforeLowering(*method, "amdgpu")) {
                reportUnloweredKernel(*method, entryName, "amdgpu",
                                      "held before lowering (@Unlowered hold = true)", arch);
                continue;
            }

            // The device lowerer has its own context; the host module is untouched until bytes.
            llvm::LLVMContext devCtx;
            llvm::Module devMod("xpu.dev." + entryName, devCtx);
            configureDeviceModule(devMod, *tm);
            // One lowered IR is codegen'd for every arch, so record the FULL list: per-
            // subtarget feature gates must stay conservative across all of them.
            devMod.addModuleFlag(llvm::Module::Warning, "cajeta.amdgpu.archlist",
                                 llvm::MDString::get(devCtx, arch));
            // With CAJETA_XPU_GPU_CHECKS set, every access of the kernel is bounds-checked where array indexes
            // are (open-defects D-22). Not the default yet: llm on gfx1151 is 4 to 20% slower with it.
            BoundsCheck boundsMode = BoundsCheck::On;
            if (auto owner = method->getModule()) boundsMode = owner->getFlags().bounds;
            const bool wantChecks = boundsMode != BoundsCheck::Off && std::getenv("CAJETA_XPU_GPU_CHECKS") != nullptr;
            llvm::Function* kfn = nullptr;
            resetCoop16WideLoadsTaken();
            try {
                kfn = lowerKernel(method, devMod);
            } catch (cajeta::Exception& ex) {
                // A contradicted @Access is the author's error: a compile error, never a skip.
                if (ex.getErrorId() == "CAJETA_ERROR_XPU_ACCESS_CONTRADICTED"
                        || ex.getErrorId() == "CAJETA_ERROR_XPU_ACCESS_UNKNOWN") throw;
                // A member built for a width this part's wavefront never has: out of
                // target, not a failure.
                if (ex.getErrorId() == kWaveOutOfTargetId) {
                    emitOffTargetRegistration(hostModule, entryName, /*CAJ_XPU_HIP=*/1,
                                              /*waveMember=*/true);
                    continue;
                }
                // Unsupported construct: this kernel gets NO device code here, and a
                // launch would fail with "no registered kernel", so say so at build time.
                reportUnloweredKernel(*method, entryName, "amdgpu", ex.getMessage(), arch);
                continue;
            }
            if (!kfn) continue;
            // The launch can append to 64 parameters at most.
            const uint64_t boundsMask = cpu::deviceLengthMask(*kfn);
            const unsigned ownParams = (unsigned) kfn->arg_size();
            const bool checked = wantChecks && ownParams > 0 && ownParams <= 64;
            if (checked) devMod.addModuleFlag(llvm::Module::Warning, "cajeta.xpu.bounds", 1);
            if (checked) stateExtents(*kfn, method);
            // What the lowered body does to each buffer, read off the IR before assembly.
            KernelAccessSummary access = classifyKernelAccess(*kfn, method);

            // Pin the real launch workgroup size so registers are budgeted for it.
            auto sizeWorkgroup = [&](llvm::Function* kfn) {
                if (auto it = maxThreads.find(qualifiedKernelName(method)); it != maxThreads.end()) {
                    setKernelWorkgroupSize(kfn, it->second);
                } else {
                    // xpu-kernel-adaptor 7.0.4: an UNBOUNDED kernel (a non-constant
                    // block at some launch site, no @Occupancy) used to fall through
                    // to LLVM's invisible default. Say the fallback out loud and read
                    // it off the profile: the part's per-block ceiling, which is 1024
                    // on every part we own, so this changes no number today and is
                    // right on a part that caps lower. The manifest still reports
                    // feasibleBlocks for it (a ceiling is not a pin); only the
                    // register budget is stated. setKernelWorkgroupSize yields to an
                    // @Occupancy range the lowering already set.
                    // One lowered body serves every arch of the bundle; the ceiling
                    // is the smallest across them, so no arch is over-budgeted.
                    unsigned ceiling = 0;
                    for (const std::string& a : archList) {
                        DeviceModel model;
                        if (!lookupArch(a, model)) model = defaultDeviceModel();
                        ceiling = ceiling ? std::min(ceiling, model.maxThreadsPerBlock)
                                          : model.maxThreadsPerBlock;
                    }
                    setKernelWorkgroupSize(kfn, ceiling);
                }
            };
            sizeWorkgroup(kfn);

            // A kernel that LOWERED but could not be ASSEMBLED used to fall
            // off the end of this loop with a bare `continue`: no code object,
            // no manifest, no registration, and no note naming the kernel —
            // only an unnamed "cajeta.xpu.amd: ld.lld not found" line from the
            // backend, which nothing counts. Measured 2026-09-21 on a box with
            // no ROCm: a cajeta-xgboost build with amdgpu enabled produced 31
            // manifests each for cpu/nvptx/spirv and ZERO for amdgpu, with no
            // [xpu-kernel-skipped] anywhere. That is the invisible-absence
            // failure this whole plan forbids, on a third backend. The note
            // below is the same countable shape the lowering-refusal path
            // emits; its phrase "no assembler" is what a consumer keys on to
            // tell "this box cannot build it" from "the lowering refused it".
            std::vector<ArchHsaco> perArch = assembleHsacoPerArch(devMod, archList);
            // A kernel the 16-bit wide fragment loads push into scratch is lowered again without
            // them, and the build with less scratch is the one registered (cajeta-ml-gpu 23.2.2.1).
            std::unique_ptr<llvm::LLVMContext> altCtx;
            std::unique_ptr<llvm::Module> altMod;
            unsigned scratch = scratchOf(perArch, entryName);
            if (scratch > 0 && coop16WideLoadsTaken() > 0) {
                altCtx = std::make_unique<llvm::LLVMContext>();
                altMod = std::make_unique<llvm::Module>("xpu.dev." + entryName, *altCtx);
                configureDeviceModule(*altMod, *tm);
                altMod->addModuleFlag(llvm::Module::Warning, "cajeta.amdgpu.archlist",
                                      llvm::MDString::get(*altCtx, arch));
                if (checked) altMod->addModuleFlag(llvm::Module::Warning, "cajeta.xpu.bounds", 1);
                llvm::Function* altFn = nullptr;
                setCoop16WideLoads(false);
                try {
                    altFn = lowerKernel(method, *altMod);
                } catch (cajeta::Exception&) {
                    altFn = nullptr;
                }
                setCoop16WideLoads(true);
                if (altFn) {
                    if (checked) stateExtents(*altFn, method);
                    KernelAccessSummary altAccess = classifyKernelAccess(*altFn, method);
                    sizeWorkgroup(altFn);
                    std::vector<ArchHsaco> altArch = assembleHsacoPerArch(*altMod, archList);
                    unsigned altScratch = scratchOf(altArch, entryName);
                    if (!altArch.empty() && altScratch < scratch) {
                        fprintf(stderr,
                                "cajeta: note: [xpu-kernel-relowered] %s on amdgpu: %u bytes of "
                                "scratch per work-item with the 16-bit wide fragment loads, %u "
                                "without them; registered the build without them\n",
                                entryName.c_str(), scratch, altScratch);
                        kfn = altFn;
                        access = altAccess;
                        perArch = std::move(altArch);
                    }
                }
            }
            if (perArch.empty()) {
                fprintf(stderr,
                        "cajeta: note: [xpu-kernel-skipped] %s: no amdgpu device "
                        "code — no assembler produced a code object on this box "
                        "(ld.lld or amdgcn codegen; see the cajeta.xpu.amd line "
                        "above)\n", entryName.c_str());
                continue;
            }
            std::vector<uint8_t> hsaco = bundleHsacos(perArch);
            if (hsaco.empty()) {
                fprintf(stderr,
                        "cajeta: note: [xpu-kernel-skipped] %s: no amdgpu device "
                        "code — no assembler bundled the code object on this box "
                        "(clang-offload-bundler; see the cajeta.xpu.amd line "
                        "above)\n", entryName.c_str());
                continue;
            }

            // A code object whose static shared memory is over its part's per-workgroup
            // limit cannot launch there: LLVM only reports it, so refuse it like a lowering.
            std::string overShared;
            std::string overArch;
            for (const ArchHsaco& ah : perArch) {
                DeviceModel model;
                if (!lookupArch(ah.arch, model)) model = defaultDeviceModel();
                unsigned limit = ldsCeilingPerBlock(model);
                for (const AmdCodeObjectFootprint& fp : readCodeObjectFootprint(ah.hsaco)) {
                    if (fp.name != entryName) continue;
                    if (fp.groupSegmentBytes > limit) {
                        overShared = "it needs " + std::to_string(fp.groupSegmentBytes)
                            + " bytes of shared memory a workgroup and " + ah.arch
                            + " offers " + std::to_string(limit);
                        overArch = ah.arch;
                    }
                }
                if (!overShared.empty()) break;
            }
            if (!overShared.empty()) {
                reportUnloweredKernel(*method, entryName, "amdgpu", overShared, overArch);
                continue;
            }

            // One manifest per (kernel, arch), hashed over the very code object that
            // registers below; an unpinned block records the picker's feasible sizes.
            std::vector<KernelManifest> kernelManifests;
            {
                std::optional<unsigned> pinned;
                // maxWaves resolves per arch, against the code object's own
                // wave (below); maxThreads is one number for every arch.
                std::optional<unsigned> pinnedWaves;
                if (auto attr = XpuKernelAttr::from(*method)) {
                    if (attr->maxThreads()) pinned = *attr->maxThreads();
                    else pinnedWaves = attr->maxWaves();
                }
                if (!pinned && !pinnedWaves)
                    if (auto it = maxThreads.find(qualifiedKernelName(method)); it != maxThreads.end())
                        pinned = it->second;
                for (const ArchHsaco& ah : perArch) {
                    KernelManifest m;
                    m.kernel = qualifiedKernelName(method);
                    m.block = method->pinnedLaunchBlock();
                    m.target = "amdgpu/" + ah.arch;
                    m.codeHash = sha256Hex(ah.hsaco.data(), ah.hsaco.size());
                    m.compilerVersion = compilerVersionString();
                    m.xpuAbiVersion = CAJETA_XPU_ABI_VERSION;
                    for (const AmdCodeObjectFootprint& fp : readCodeObjectFootprint(ah.hsaco)) {
                        if (fp.name != entryName) continue;
                        m.vgpr = fp.vgpr;
                        m.sgpr = fp.sgpr;
                        m.spillBytes = fp.privateSegmentBytes;
                        m.ldsStaticBytes = fp.groupSegmentBytes;
                        m.waveWidth = fp.wavefrontSize;
                    }
                    std::optional<unsigned> archPinned = pinned;
                    if (pinnedWaves)
                        archPinned = *pinnedWaves * m.waveWidth.value_or(32u);
                    fillOccupancy(m, ah.arch, archPinned);
                    applyAccess(m, access);
                    if (auto kept = ah.checks.find(entryName); kept != ah.checks.end())
                        for (auto& [param, n] : unstatedBuffers(method, ctx, kept->second, m.target))
                            m.unstated.push_back({param, n});
                    applyNativeOps(m, kfn);
                    warnIfSpilling(m, softwareCoopTileBytesOf(kfn));
                    applyCost(m, method);
                    kernelManifests.push_back(std::move(m));
                }
            }

            llvm::Constant* dataInit = llvm::ConstantDataArray::get(
                ctx, llvm::ArrayRef<uint8_t>(hsaco.data(), hsaco.size()));
            auto* hsacoGV = new llvm::GlobalVariable(
                hostModule, dataInit->getType(), /*isConstant=*/true,
                llvm::GlobalValue::PrivateLinkage, dataInit,
                "xpu.hsaco." + entryName);
            hsacoGV->setAlignment(llvm::MaybeAlign(8));

            llvm::FunctionType* ctorTy = llvm::FunctionType::get(voidTy, false);
            llvm::Function* ctor = llvm::Function::Create(
                ctorTy, llvm::GlobalValue::InternalLinkage,
                "__cajeta_xpu_reg_ctor." + entryName, hostModule);
            llvm::BasicBlock* bb = llvm::BasicBlock::Create(ctx, "entry", ctor);
            b.SetInsertPoint(bb);
            llvm::Value* nameStr =
                b.CreateGlobalString(entryName, "xpu.kname." + entryName);
            b.CreateCall(regFn, {nameStr, hsacoGV,
                                 llvm::ConstantInt::get(i64Ty, hsaco.size()),
                                 llvm::ConstantInt::get(i32Ty, 1)});  // CAJ_XPU_HIP

            // Per-kernel parameter kinds, so the HIP launch path can translate Texture2D
            // args into texture objects.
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
                    "xpu.kpkind." + entryName);
                llvm::Constant* szInit = llvm::ConstantDataArray::get(
                    ctx, llvm::ArrayRef<uint32_t>(sizes.data(), sizes.size()));
                auto* szGV = new llvm::GlobalVariable(
                    hostModule, szInit->getType(), /*isConstant=*/true,
                    llvm::GlobalValue::PrivateLinkage, szInit,
                    "xpu.kpsz." + entryName);
                b.CreateCall(kpFn, {nameStr,
                                    llvm::ConstantInt::get(i32Ty,
                                                           (uint32_t) info.size()),
                                    kindGV, szGV});
            }

            // A checked kernel takes its buffers' bytes, the fault record and its tag after its own parameters.
            {
                llvm::FunctionCallee boundsFn = hostModule.getOrInsertFunction(
                    "__cajeta_xpu_register_kernel_bounds", llvm::Type::getVoidTy(ctx), b.getPtrTy(), i32Ty, i32Ty, i64Ty,
                    i32Ty);
                b.CreateCall(boundsFn, {nameStr, llvm::ConstantInt::get(i32Ty, 1) /*CAJ_XPU_HIP*/,
                                        llvm::ConstantInt::get(i32Ty, checked ? ownParams : 0),
                                        llvm::ConstantInt::get(i64Ty, boundsMask),
                                        llvm::ConstantInt::get(i32Ty, cpu::deviceBlockItems(*kfn))});
            }
            for (size_t i = 0; i < kernelManifests.size(); ++i)
                emitManifestRegistration(hostModule, b, nameStr, /*CAJ_XPU_HIP=*/1,
                                         perArch[i].arch, kernelManifests[i]);
            b.CreateRetVoid();

            llvm::appendToGlobalCtors(hostModule, ctor, /*priority=*/65535);
            if (manifests)
                manifests->insert(manifests->end(), kernelManifests.begin(),
                                  kernelManifests.end());
            noteKernelLowered(*method, entryName, "amdgpu", arch);
            ++emitted;
        }
        return emitted;
    }

} // namespace amd
} // namespace xpu
} // namespace cajeta
