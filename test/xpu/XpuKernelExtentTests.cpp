//
// XpuKernelExtentTests — `@Extent(e)` on a kernel's buffer parameter (kernel-buffer-extents spec §2): which
// forms compile and which are refused, each by name.
//

#include "gtest/gtest.h"
#include "../PortableEnv.h"

#include "../jit/JitTestHelper.h"

#include "cajeta/xpu/core/KernelExtent.h"
#include "cajeta/xpu/core/XpuAttributes.h"
#include "cajeta/xpu/core/KernelManifest.h"
#include "cajeta/xpu/cpu/CpuRegistration.h"
#include "cajeta/error/Exception.h"

#include "cajeta/compile/Compiler.h"
#include "cajeta/compile/CajetaModule.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/method/Method.h"

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "KernelLoweringProbe.h"
#include "XpuDeviceTestUtil.h"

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

// A program whose kernels state extents, and launches that hold or break them. Every kernel reads only
// elements under what it states, so a launch that slips through reads nothing it should not.
const char* kHeld = R"CJ(package test;
import cajeta.lang.String;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.XpuLaunchException;
public class M {
    @Kernel public static void copy(KernelBuffer<int32> y, @Extent(n) KernelBuffer<int32> x, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        if (i < 16) { y[i] = x[i]; }
    }
    @Kernel public static void put(@Extent(n) KernelBuffer<int32> out, uint32 n, uint32 off) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) { out[i + off] = 7; }
    }
    @Kernel public static void wide(KernelBuffer<int32> y, @Extent(n * m * m * m) KernelBuffer<int32> x, uint32 n, int64 m) {
        uint32 i = KernelThread.globalIdX();
        if (i < 1) { y[i] = x[i]; }
    }
    @Kernel public static void strided(KernelBuffer<int32> y, @Extent(p1 + (len - 1) * p0 + 1) KernelBuffer<int32> x,
                                       uint32 p0, uint32 p1, uint32 len) {
        uint32 i = KernelThread.globalIdX();
        if (i < len) { y[i] = x[p1 + i * p0]; }
    }

    /** 1, plus 2, 4, 8 and 16 for each of the four texts the message holds. */
    static int32 said(XpuLaunchException e, String a, String b, String c, String d) {
        String m = e.getMessage();
        System.stderr.println(m);
        int32 r = 1;
        if (m.contains(a)) { r = r + 2; }
        if (m.contains(b)) { r = r + 4; }
        if (m.contains(c)) { r = r + 8; }
        if (m.contains(d)) { r = r + 16; }
        return r;
    }
    static #KernelBuffer<int32> of(int64 n, int32 value) {
        int32[] h = heap int32[n];
        for (int64 j = 0; j < n; ++j) { h[j] = value; }
        KernelBuffer<int32> b = heap KernelBuffer<int32>((uint64) n);
        b.upload(h);
        return #b;
    }
    static int32 count(KernelBuffer<int32> b, int64 n, int32 what) {
        int32[] h = heap int32[n];
        b.download(h);
        int32 c = 0;
        for (int64 j = 0; j < n; ++j) { if (h[j] == what) { c = c + 1; } }
        return c;
    }

    /** `copy` stating `n` of a buffer of 16 sevens out of a parent of 32: 100 + the sevens copied, or what the refusal said. */
    public static int32 stated(uint32 n) {
        KernelBuffer<int32> whole #= M.of(32, 7);
        KernelBuffer<int32> x #= whole.slice((uint64) 0, (uint64) 16);
        KernelBuffer<int32> y #= M.of(16, 0);
        KernelStream s #= KernelStream.current();
        try {
            copy.launch(s, grid: [1], block: [16])(y, x, n);
            s.sync();
        } catch (XpuLaunchException e) {
            return M.said(e, "'copy'", "'x'", "" + n, "16 elements") + 1000 * M.count(y, 16, 7);
        }
        return 100 + M.count(y, 16, 7);
    }
    /**
     * `put` stating 16 of a buffer of 32, writing sevens from `off`: 100 + the sevens, or what the refusal
     * said; 1000 more for each seven at or past the sixteenth element.
     */
    public static int32 putAt(uint32 off, String a, String b, String c) {
        KernelBuffer<int32> out #= M.of(32, 0);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        boolean refused = false;
        try {
            put.launch(s, grid: [1], block: [16])(out, 16, off);
            s.sync();
        } catch (XpuLaunchException e) {
            r = M.said(e, "'put'", a, b, c);
            refused = true;
        }
        int32[] h = heap int32[32];
        out.download(h);
        int32 past = 0;
        int32 inside = 0;
        for (int64 j = 0; j < 32; ++j) { if (h[j] == 7) { if (j >= 16) { past = past + 1; } else { inside = inside + 1; } } }
        if (!refused) { r = r + inside; }
        return r + 1000 * past;
    }
    public static int32 putOnCpu(uint32 off) { return M.putAt(off, "argument 0", "states", "64 bytes"); }
    public static int32 putOnDevice(uint32 off) { return M.putAt(off, "would pass", "it was not made", "on backend"); }
    /** An extent of `n * m^3`. */
    public static int32 wideOf(uint32 n, int64 m) {
        KernelBuffer<int32> x #= M.of(16, 7);
        KernelBuffer<int32> y #= M.of(16, 0);
        KernelStream s #= KernelStream.current();
        try {
            wide.launch(s, grid: [1], block: [1])(y, x, n, m);
            s.sync();
        } catch (XpuLaunchException e) {
            return M.said(e, "'wide'", "'x'", "64 bits", "16 elements") + 1000 * M.count(y, 16, 7);
        }
        return 100 + M.count(y, 16, 7);
    }
    /** A strided read of `len` sevens out of a buffer of `have`. */
    public static int32 stridedOf(uint32 p0, uint32 p1, uint32 len, int64 have) {
        KernelBuffer<int32> x #= M.of(have, 7);
        KernelBuffer<int32> y #= M.of(16, 0);
        KernelStream s #= KernelStream.current();
        try {
            strided.launch(s, grid: [1], block: [16])(y, x, p0, p1, len);
            s.sync();
        } catch (XpuLaunchException e) {
            return M.said(e, "'strided'", "'x'", "p1 + (len - 1) * p0 + 1", "" + have + " elements") + 1000 * M.count(y, 16, 7);
        }
        return 100 + M.count(y, 16, 7);
    }
}
)CJ";

std::unique_ptr<CajetaJit> held(cajeta::xpu::Backend backend, std::optional<cajeta::BoundsCheck> mode = std::nullopt) {
    CajetaJit::Options o;
    o.xpuBackends = {backend};
    o.boundsCheckMode = mode;
    return CajetaJit::compile(kHeld, "test.M", o);
}

const int32_t kRefusedSayingAll = 1 + 2 + 4 + 8 + 16;

// What 3.1 asks of a backend: the launch that fits runs, the one that does not is refused by name with
// nothing run, and the next launch runs.
void expectHeld(cajeta::xpu::Backend backend) {
    auto jit = held(backend);
    ASSERT_NE(jit, nullptr);
    auto stated = jit->lookup<int32_t (*)(uint32_t)>("stated");
    EXPECT_EQ(stated(16), 116);
    EXPECT_EQ(stated(17), kRefusedSayingAll);
    EXPECT_EQ(stated(16), 116);
}

} // namespace

// 3.1, 2.6: an extent larger than the buffer refuses the launch, and a slice is held to its own elements.
TEST(XpuKernelExtentLaunch, aLaunchIsRefusedWhenTheBufferCannotHoldTheExtent) {
    expectHeld(cajeta::xpu::Backend::Cpu);
}

// 3.5: the host evaluates it, so every backend refuses the same.
TEST(XpuKernelExtentLaunch, theSameOnHip) {
    CAJETA_SKIP_IF_NO_HIP();
    expectHeld(cajeta::xpu::Backend::Amdgpu);
}

TEST(XpuKernelExtentLaunch, theSameOnVulkan) {
    CAJETA_SKIP_IF_NO_VULKAN();
    expectHeld(cajeta::xpu::Backend::Spirv);
}

// 4.2: a check that is kept compares with the stated extent, so an index inside the buffer and past the extent
// is refused and its element is not written.
TEST(XpuKernelExtentLaunch, aKeptCheckComparesWithTheStatedExtent) {
    auto jit = held(cajeta::xpu::Backend::Cpu);
    ASSERT_NE(jit, nullptr);
    auto putOnCpu = jit->lookup<int32_t (*)(uint32_t)>("putOnCpu");
    EXPECT_EQ(putOnCpu(0), 116);
    EXPECT_EQ(putOnCpu(1), kRefusedSayingAll);
    EXPECT_EQ(putOnCpu(0), 116);
}

TEST(XpuKernelExtentLaunch, aKeptCheckComparesWithTheStatedExtentOnHip) {
    CAJETA_SKIP_IF_NO_HIP();
    setenv("CAJETA_XPU_GPU_CHECKS", "1", 1);
    auto jit = held(cajeta::xpu::Backend::Amdgpu);
    unsetenv("CAJETA_XPU_GPU_CHECKS");
    ASSERT_NE(jit, nullptr);
    auto putOnDevice = jit->lookup<int32_t (*)(uint32_t)>("putOnDevice");
    EXPECT_EQ(putOnDevice(0), 116);
    EXPECT_EQ(putOnDevice(1), kRefusedSayingAll);
    EXPECT_EQ(putOnDevice(0), 116);
}

// 3.2, 3.6.
TEST(XpuKernelExtentLaunch, anExtentPast64BitsIsRefusedAndOneBelowZeroIsZero) {
    auto jit = held(cajeta::xpu::Backend::Cpu);
    ASSERT_NE(jit, nullptr);
    auto wideOf = jit->lookup<int32_t (*)(uint32_t, int64_t)>("wideOf");
    EXPECT_EQ(wideOf(2, 2), 101);
    EXPECT_EQ(wideOf(4, int64_t(1) << 40), kRefusedSayingAll);
    auto stridedOf = jit->lookup<int32_t (*)(uint32_t, uint32_t, uint32_t, int64_t)>("stridedOf");
    // Three reads four apart from the third element need eleven elements exactly.
    EXPECT_EQ(stridedOf(4, 2, 3, 11), 103);
    EXPECT_EQ(stridedOf(4, 2, 3, 10), kRefusedSayingAll);
    // No reads: 0 + (0 - 1) * 4 + 1 is below zero, which is no elements.
    EXPECT_EQ(stridedOf(4, 0, 0, 1), 100);
}

// 3.3: with bounds off a statement is not evaluated. The read past the slice lands in its parent.
TEST(XpuKernelExtentLaunch, withBoundsOffNothingIsHeld) {
    auto jit = held(cajeta::xpu::Backend::Cpu, cajeta::BoundsCheck::Off);
    ASSERT_NE(jit, nullptr);
    auto stated = jit->lookup<int32_t (*)(uint32_t)>("stated");
    EXPECT_EQ(stated(17), 116);
}

// 2.8: the manifest carries what each parameter states.
TEST(XpuKernelExtentLaunch, theManifestCarriesTheExtents) {
    Compiler compiler;
    auto module = compileForInspection(compiler, src(kernel("k", "@Extent(n * 4 + c) KernelBuffer<float32> x, uint32 n, uint32 c")));
    std::vector<MethodPtr> kernels;
    for (auto& [k, m] : module->getStructures()["test.M"]->getMethods())
        if (m && cajeta::xpu::isKernel(*m)) kernels.push_back(m);
    llvm::LLVMContext ctx;
    llvm::Module host("xpu_extent_manifest", ctx);
    std::vector<cajeta::xpu::KernelManifest> out;
    cajeta::xpu::cpu::emitKernelRegistration(kernels, host, "", &out);
    ASSERT_EQ(out.size(), 1u);
    ASSERT_EQ(out[0].extents.size(), 1u);
    EXPECT_EQ(out[0].extents[0].param, "x");
    EXPECT_EQ(out[0].extents[0].extent, "n * 4 + c");
    EXPECT_NE(cajeta::xpu::toJson(out[0]).find("\"extents\""), std::string::npos);
}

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
