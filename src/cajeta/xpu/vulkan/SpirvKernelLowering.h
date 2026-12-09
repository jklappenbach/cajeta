// SPIR-V (Vulkan) kernel lowering - @Kernel AST -> device llvm::Function, the Vulkan twin
// of nvidia/amd lowerKernel over the shared AST walk. Vulkan forks the kernel SIGNATURE and
// BUFFER ACCESS too, because its only buffer model is descriptor-bound storage buffers.
#pragma once

#include "SpirvBackend.h"   // ShaderStage

#include <memory>
#include <string>

namespace llvm {
    class Module;
    class Function;
    class TargetMachine;
}

namespace cajeta {
    class Method;
    using MethodPtr = std::shared_ptr<Method>;
}

namespace cajeta {
namespace xpu {
namespace vulkan {

    // Lower `method` (a @Kernel) into the already-configured `deviceModule`, returning the
    // GLCompute entry. `softwareRayQuery` selects the software-BVH target for the "<name>$sw"
    // variant; `entryName` overrides the entry symbol. Throws XPU-N01 on an unsupported node.
    llvm::Function* lowerKernel(const MethodPtr& method,
                                llvm::Module& deviceModule,
                                bool softwareRayQuery = false,
                                const std::string& entryName = "");

    // Lower `method` with every cooperative-matrix tile on the portable tier, for the
    // "<name>$pt" variant a device without cooperative matrices launches.
    llvm::Function* lowerKernelPortableTiles(const MethodPtr& method, llvm::Module& deviceModule,
                                             const std::string& entryName);

    // Lower `method` with every f16 dotSum pair on the mixed-float dot, for the "<name>$d2"
    // variant a device with VK_VALVE_shader_mixed_float_dot_product launches.
    llvm::Function* lowerKernelMixedDot(const MethodPtr& method, llvm::Module& deviceModule,
                                        const std::string& entryName);

    // Lower `method` with every f64 value on f32 pairs, for the "<name>$f2" variant a device without f64
    // launches. Throws XPU-N01 naming the first f64 op the rung lacks.
    llvm::Function* lowerKernelFloat64Pairs(const MethodPtr& method, llvm::Module& deviceModule,
                                            const std::string& entryName);

    // Lower a @Vertex/@Fragment stage into `deviceModule`, returning the `void main()` entry
    // for `stage`: params become Input interface variables and the return an Output one.
    // `entryName` overrides the entry symbol. Throws XPU-N01 on an unsupported construct.
    llvm::Function* lowerGraphicsShader(const MethodPtr& method,
                                        llvm::Module& deviceModule,
                                        ShaderStage stage,
                                        const std::string& entryName = "");

    // Lower `method` as a virtual wave of `waveWidth` lanes over subgroups of `subgroup`, built in lockstep (the slot
    // loop under CAJETA_XPU_VK_WFV=0 or as a noted fallback); returns the GLCompute entry, XPU-N01 when it cannot.
    llvm::Function* lowerVirtualKernel(const MethodPtr& method, llvm::Module& deviceModule,
                                       llvm::TargetMachine& tm, const std::string& entryName,
                                       unsigned waveWidth, unsigned subgroup);

} // namespace vulkan
} // namespace xpu
} // namespace cajeta
