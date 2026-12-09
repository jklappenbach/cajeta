// A virtual wave on Vulkan: a kernel that declares @Wave(width = W) runs on subgroups of S < W,
// each invocation carrying C = W / S logical lanes as a vector (vulkan-virtual-waves spec 3).
#pragma once

#include <string>
#include <vector>

namespace llvm {
    class Function;
    class FunctionType;
    class Module;
    class TargetMachine;
    class Type;
}

namespace cajeta {
namespace xpu {
namespace vulkan {

    inline constexpr const char* kVirtualPrefix = "__cajeta_xpu_wave_vk_";
    inline constexpr const char* kVirtualShuffle = "__cajeta_xpu_wave_vk_shuffle";
    inline constexpr const char* kVirtualReduceSumF32 = "__cajeta_xpu_wave_vk_reduce_sum_f32";
    inline constexpr const char* kVirtualReduceMaxF32 = "__cajeta_xpu_wave_vk_reduce_max_f32";
    inline constexpr const char* kVirtualReduceMinF32 = "__cajeta_xpu_wave_vk_reduce_min_f32";
    inline constexpr const char* kVirtualSegSumF32 = "__cajeta_xpu_wave_vk_segreduce_sum_f32";
    inline constexpr const char* kVirtualSegMaxF32 = "__cajeta_xpu_wave_vk_segreduce_max_f32";
    inline constexpr const char* kVirtualBallot = "__cajeta_xpu_wave_vk_ballot";
    inline constexpr const char* kVirtualIntReduce = "__cajeta_xpu_wave_vk_ireduce_";
    inline constexpr const char* kVirtualScanSum = "__cajeta_xpu_wave_vk_prefix_sum";
    inline constexpr const char* kVirtualScanProduct = "__cajeta_xpu_wave_vk_prefix_product";
    // The int64 forms: a reduce (sum, smax, smin) and the exclusive prefix sum.
    inline constexpr const char* kVirtualIntReduce64 = "__cajeta_xpu_wave_vk_ireduce64_";
    inline constexpr const char* kVirtualScanSum64 = "__cajeta_xpu_wave_vk_prefix_sum64";
    // The signed max and min exclusive scans: `smax32`, `smin32`, `smax64`, `smin64`.
    inline constexpr const char* kVirtualScanMinMax = "__cajeta_xpu_wave_vk_prefix_mm_";

    // The per-lane stub a virtual wave verb lowers to; the slot vectorizer swaps in its C-wide variant.
    llvm::Function* virtualWaveStub(llvm::Module& m, const char* name, llvm::Type* ret,
                                    const std::vector<llvm::Type*>& args);

    // A narrow kernel (subgroups wider than the wave) has no slots: each verb stub becomes its
    // span-confined single-lane form.
    void finishNarrowKernel(llvm::Module& m, unsigned waveWidth, unsigned subgroup);

    // Wraps the per-slot body `slotFn` in a GLCompute entry `entryName` that runs its C slots as
    // one vector. Returns null with the reason in `whyNot` when a verb was left per lane.
    llvm::Function* buildVirtualEntry(llvm::Function* slotFn, llvm::Module& m,
                                      llvm::TargetMachine& tm, const std::string& entryName,
                                      unsigned waveWidth, unsigned subgroup,
                                      std::string* whyNot);

    // The same entry built by running the C slots in lockstep (gpu-kernel-parity 9.2.7), erasing `slotFn`. Null with the
    // reason in `whyNot` for a construct it does not handle yet; `slotFn` then stays, its lane-reading helpers inlined.
    llvm::Function* buildLockstepEntry(llvm::Function* slotFn, llvm::Module& m, const std::string& entryName,
                                       unsigned waveWidth, unsigned subgroup, std::string* whyNot);

} // namespace vulkan
} // namespace xpu
} // namespace cajeta
