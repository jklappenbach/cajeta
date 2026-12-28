// A kernel's stated buffer extents: `@Extent(e)` on a buffer parameter (kernel-buffer-extents spec §2).

#pragma once

#include "cajeta/compile/CajetaModule.h"
#include "cajeta/method/Method.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace cajeta::xpu {

    // One product of an extent: a whole number times names, a name as often as it is a factor, in order.
    struct ExtentTerm {
        int64_t factor = 0;
        std::vector<std::string> names;
    };

    // An extent as written and as a sum of products: higher products first, then by name, no two alike.
    struct KernelExtent {
        std::string text;
        std::vector<ExtentTerm> terms;
    };

    // Reads an extent of names, whole numbers, `+`, `-`, `*` and parentheses. Throws CAJETA_ERROR_XPU_EXTENT,
    // saying what it met, for anything else or a number past 64 bits.
    KernelExtent parseExtent(const std::string& text);

    // The sum of products as text, `len*p0 - p0 + p1 + 1`.
    std::string toString(const KernelExtent& extent);

    // The extent each parameter of `kernel` states, by the parameter's place in its list; a class
    // template's value in place of its name. Throws CAJETA_ERROR_XPU_EXTENT for one the spec refuses.
    std::vector<std::optional<KernelExtent>> kernelExtents(const MethodPtr& kernel);

    // Refuses every `@Extent` of `modules` that is ill-formed or not on a kernel's buffer parameter.
    void checkExtents(const std::vector<CajetaModulePtr>& modules);

    // For each of `kernels` that states an extent and is built with bounds checks: a host function that a
    // launch holds the statements with, registered under the kernel's name. Once a kernel a module.
    void emitExtentChecks(const std::vector<MethodPtr>& kernels, llvm::Module& host);

}
