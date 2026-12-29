// A kernel's stated buffer extents: `@Extent(e)` on a buffer parameter (kernel-buffer-extents spec §2).

#pragma once

#include "cajeta/compile/CajetaModule.h"
#include "cajeta/method/Method.h"

#include <cstdint>
#include <map>
#include <memory>
#include <utility>

namespace llvm { class Function; class Instruction; class LLVMContext; class Module; class Value; }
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

    // One dimension of a stated grid: a whole number, one of the kernel's integer parameters, or `+ - * /` of two.
    struct GridExpr {
        enum Kind { Number, Name, Add, Sub, Mul, Div } kind = Number;
        int64_t number = 0;
        std::string name;
        std::shared_ptr<GridExpr> left, right;
    };

    // The grid a kernel states, `@Grid(x = e, y = e, z = e)`: each dimension as written and as an expression,
    // null where it states none (kernel-buffer-extents spec §8).
    struct KernelGrid {
        std::string text[3];
        std::shared_ptr<GridExpr> dim[3];
    };

    // The grid `method` states, a class template's value in place of its name; none when it states none.
    // Throws CAJETA_ERROR_XPU_GRID for one the spec refuses.
    std::optional<KernelGrid> kernelGrid(const MethodPtr& method);

    // Refuses every `@Extent` of `modules` that is ill-formed or not on a kernel's buffer parameter, and every
    // `@Grid` that is ill-formed or not on a kernel.
    void checkExtents(const std::vector<CajetaModulePtr>& modules);

    // Writes `kernel`'s extents on `fn`, whose first arguments are the kernel's own in a launch's order, as
    // the attributes the access checks read: `cajeta.xpu.extent.<argument>` is the element's bytes, then each
    // product as its number and the arguments it takes, `4:1,3u,4u;-1,5s`.
    void stateExtents(llvm::Function& fn, const MethodPtr& kernel);

    // The bytes an argument of `fn` is stated to hold, worked out before `at` from the function's own
    // arguments, below zero as zero; null when the argument states nothing.
    llvm::Value* statedBytes(llvm::Function& fn, unsigned argument, llvm::Instruction* at);

    // Of `checks`, the checks a build left on each argument of `kernel` at each access, those on a buffer that
    // states no extent, by parameter. With CAJETA_XPU_UNSTATED set, each is also printed, for `target`.
    std::vector<std::pair<std::string, unsigned>> unstatedBuffers(const MethodPtr& kernel, llvm::LLVMContext& ctx,
                                                                  const std::map<unsigned, unsigned>& checks,
                                                                  const std::string& target);

    // For each of `kernels` that states an extent and is built with bounds checks: a host function that a
    // launch holds the statements with, registered under the kernel's name. Once a kernel a module.
    void emitExtentChecks(const std::vector<MethodPtr>& kernels, llvm::Module& host);

}
