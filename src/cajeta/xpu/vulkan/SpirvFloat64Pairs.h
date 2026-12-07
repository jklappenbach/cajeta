// The "$f2" rung (gpu-kernel-parity 14.1.2.2): a @Float64Pairs kernel's f64 values as f32 (hi, lo) pairs.
#pragma once

#include <string>

namespace llvm {
    class Function;
}

namespace cajeta {
namespace xpu {
namespace vulkan {

    // Rewrites every f64 value of `f` (helpers inlined, locals promoted) into an f32 pair; doubles in storage
    // buffers stay IEEE and convert at each load and store. False with `whyNot` naming the first op it lacks.
    bool lowerFloat64ToPairs(llvm::Function& f, std::string& whyNot);

} // namespace vulkan
} // namespace xpu
} // namespace cajeta
