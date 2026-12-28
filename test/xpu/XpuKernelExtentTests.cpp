//
// XpuKernelExtentTests — `@Extent(e)` on a kernel's buffer parameter (kernel-buffer-extents spec §2): which
// forms compile and which are refused, each by name.
//

#include "gtest/gtest.h"

#include "../jit/JitTestHelper.h"

#include "cajeta/xpu/core/KernelExtent.h"
#include "cajeta/xpu/core/XpuAttributes.h"
#include "cajeta/xpu/cpu/CpuRegistration.h"
#include "cajeta/error/Exception.h"

#include "cajeta/compile/Compiler.h"
#include "cajeta/compile/CajetaModule.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/method/Method.h"

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include <string>
#include <vector>
#include "KernelLoweringProbe.h"

using cajeta::Compiler;
using cajeta::MethodPtr;
using cajeta_test::CajetaJit;

namespace {

using cajeta::xpu::probe::compileForInspection;

const char* kImports =
    "package test;\n"
    "import cajeta.xpu.KernelBuffer;\n"
    "import cajeta.xpu.KernelThread;\n"
    "public class M {\n";
const char* kEnd = "}\n";

std::string src(const std::string& body) { return std::string(kImports) + body + kEnd; }

// A kernel that reads `x[i]` with the given parameter list.
std::string kernel(const std::string& name, const std::string& params) {
    return "    @Kernel\n    public static void " + name + "(KernelBuffer<float32> y, " + params + ") {\n"
           "        uint32 i = KernelThread.globalIdX();\n"
           "        if (i < n) { y[i] = x[i]; }\n"
           "    }\n";
}

// The error a program fails to compile with, with its message, or "" when it compiles.
struct Refusal { std::string id, message; };
Refusal refusalOf(const std::string& source) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    try {
        CajetaJit::compile(source, "test.M", o);
        return {};
    } catch (cajeta::Exception& e) {
        return {e.getErrorId(), e.getMessage()};
    } catch (const std::exception& e) {
        return {"<non-cajeta-exception>", e.what()};
    }
}

const char* const kRefused = "CAJETA_ERROR_XPU_EXTENT";

// The cpu block of kernel `name` of `source`, as text.
std::string blockOf(const std::string& source, const std::string& name) {
    Compiler compiler;
    auto module = compileForInspection(compiler, source);
    std::vector<MethodPtr> kernels;
    for (auto& [k, m] : module->getStructures()["test.M"]->getMethods())
        if (m && cajeta::xpu::isKernel(*m)) kernels.push_back(m);
    llvm::LLVMContext ctx;
    llvm::Module host("xpu_extent_host", ctx);
    cajeta::xpu::cpu::emitKernelRegistration(kernels, host, "", nullptr);
    for (llvm::Function& f : host)
        if (f.getName().starts_with("__cajeta_xpu_cpu_block.") && f.getName().ends_with("." + name)) {
            std::string text;
            llvm::raw_string_ostream os(text);
            f.print(os);
            return text;
        }
    return "";
}

} // namespace

// 2.1, 2.2: the forms an extent may take.
TEST(XpuKernelExtent, theAcceptedFormsCompile) {
    for (const char* e : {"n", "n * c * h * wd", "n + 1", "p1 + (len - 1) * p0 + 1", "(n + c) * (h + 2)", "16 * n", "n * 4 - 3"}) {
        const std::string params = std::string("@Extent(") + e + ") KernelBuffer<float32> x, uint32 n, uint32 c, uint32 h, "
                                   "uint32 wd, uint32 p0, uint32 p1, uint32 len";
        Refusal r = refusalOf(src(kernel("k", params)));
        EXPECT_EQ(r.id, "") << e << ": " << r.message;
    }
}

TEST(XpuKernelExtent, aSignedAndA64BitParameterMayBeNamed) {
    Refusal r = refusalOf(src(kernel("k", "@Extent(n * m) KernelBuffer<float32> x, uint32 n, int64 m")));
    EXPECT_EQ(r.id, "") << r.message;
}

// 2.2: a class template's integer parameter.
TEST(XpuKernelExtent, aClassTemplatesIntegerParameterMayBeNamed) {
    const std::string source =
        "package test;\nimport cajeta.xpu.KernelBuffer;\nimport cajeta.xpu.KernelThread;\n"
        "import cajeta.xpu.KernelStream;\n"
        "public class Tile<uint32 TM, uint32 TN> {\n"
        "    public Tile() { return; }\n"
        "    @Kernel\n"
        "    public static void k(KernelBuffer<float32> y, @Extent(TM * TN * n) KernelBuffer<float32> x, uint32 n) {\n"
        "        uint32 i = KernelThread.globalIdX();\n"
        "        if (i < n) { y[i] = x[i]; }\n"
        "    }\n"
        "    public void run(KernelBuffer<float32> y, KernelBuffer<float32> x) {\n"
        "        KernelStream s #= KernelStream.current();\n"
        "        k.launch(s, grid: [1], block: [32])(y, x, 1);\n"
        "        s.sync();\n"
        "    }\n"
        "}\n"
        "public class M {\n"
        "    public static void go(KernelBuffer<float32> y, KernelBuffer<float32> x) {\n"
        "        Tile<4, 8> t = heap Tile<4, 8>();\n"
        "        t.run(y, x);\n"
        "    }\n"
        "}\n";
    Refusal r = refusalOf(source);
    EXPECT_EQ(r.id, "") << r.message;
}

// 2.3: what an extent may not name.
TEST(XpuKernelExtent, anExtentMayNameOnlyIntegerParametersAndConstants) {
    struct Case { const char* extent; const char* named; };
    for (Case c : {Case{"n * q", "q"}, Case{"n * f", "f"}, Case{"n * y", "y"}, Case{"n * i", "i"}}) {
        const std::string params = std::string("@Extent(") + c.extent + ") KernelBuffer<float32> x, uint32 n, float32 f";
        Refusal r = refusalOf(src(kernel("k", params)));
        EXPECT_EQ(r.id, kRefused) << c.extent;
        EXPECT_NE(r.message.find(std::string("'") + c.named + "'"), std::string::npos) << r.message;
        EXPECT_NE(r.message.find("'x'"), std::string::npos) << r.message;
    }
}

// 2.2: operators other than + - * are refused.
TEST(XpuKernelExtent, otherOperatorsAreRefused) {
    for (const char* e : {"n / 2", "n % 4", "Math.max(n, 4)", "n << 2", "n > 4 ? n : 4", "n * 1.5f"}) {
        const std::string params = std::string("@Extent(") + e + ") KernelBuffer<float32> x, uint32 n";
        Refusal r = refusalOf(src(kernel("k", params)));
        EXPECT_EQ(r.id, kRefused) << e << ": " << r.message;
        EXPECT_NE(r.message.find("'x'"), std::string::npos) << r.message;
    }
}

// 2.4, 2.7: where @Extent may not be.
TEST(XpuKernelExtent, misplacedExtentsAreRefused) {
    // On a scalar.
    Refusal r = refusalOf(src(kernel("k", "KernelBuffer<float32> x, @Extent(4) uint32 n")));
    EXPECT_EQ(r.id, kRefused) << r.message;
    EXPECT_NE(r.message.find("'n'"), std::string::npos) << r.message;
    // On a method that is no kernel.
    r = refusalOf(src("    public static int32 plain(@Extent(n) KernelBuffer<float32> x, uint32 n) { return 0; }\n"));
    EXPECT_EQ(r.id, kRefused) << r.message;
    EXPECT_NE(r.message.find("'plain'"), std::string::npos) << r.message;
    // On a device helper.
    r = refusalOf(src("    @Device\n    public static float32 at(@Extent(n) KernelBuffer<float32> x, uint32 n, uint32 i) { return x[i]; }\n"
                      + kernel("k", "KernelBuffer<float32> x, uint32 n")));
    EXPECT_EQ(r.id, kRefused) << r.message;
    EXPECT_NE(r.message.find("'at'"), std::string::npos) << r.message;
    // Twice, and with nothing.
    r = refusalOf(src(kernel("k", "@Extent(n) @Extent(n) KernelBuffer<float32> x, uint32 n")));
    EXPECT_EQ(r.id, kRefused) << r.message;
    r = refusalOf(src(kernel("k", "@Extent KernelBuffer<float32> x, uint32 n")));
    EXPECT_EQ(r.id, kRefused) << r.message;
    r = refusalOf(src(kernel("k", "@Extent() KernelBuffer<float32> x, uint32 n")));
    EXPECT_EQ(r.id, kRefused) << r.message;
}

// The parsed form later units work from: a sum of products.
TEST(XpuKernelExtent, anExtentIsReadAsASumOfProducts) {
    cajeta::xpu::KernelExtent e = cajeta::xpu::parseExtent("p1 + (len - 1) * p0 + 1");
    EXPECT_EQ(cajeta::xpu::toString(e), "len*p0 - p0 + p1 + 1");
    e = cajeta::xpu::parseExtent("(n + c) * (h + 2)");
    EXPECT_EQ(cajeta::xpu::toString(e), "c*h + h*n + 2*c + 2*n");
    e = cajeta::xpu::parseExtent("wd * n * h * c");
    EXPECT_EQ(cajeta::xpu::toString(e), "c*h*n*wd");
    e = cajeta::xpu::parseExtent("n - n");
    EXPECT_EQ(cajeta::xpu::toString(e), "0");
    EXPECT_THROW(cajeta::xpu::parseExtent("n +"), cajeta::Exception);
    EXPECT_THROW(cajeta::xpu::parseExtent("(n"), cajeta::Exception);
    EXPECT_THROW(cajeta::xpu::parseExtent("9223372036854775807 * 4"), cajeta::Exception);
}

// 2.5, 1.3.1: a kernel with no extent is built as before, whatever its neighbours state.
TEST(XpuKernelExtent, aKernelWithNoExtentIsBuiltTheSame) {
    const std::string plain = kernel("k", "KernelBuffer<float32> x, uint32 n");
    const std::string alone = blockOf(src(plain), "k");
    const std::string beside = blockOf(src(plain + kernel("other", "@Extent(n) KernelBuffer<float32> x, uint32 n")), "k");
    ASSERT_FALSE(alone.empty());
    EXPECT_EQ(alone, beside);
}
