//
// XpuKernelViewExtentTests — an extent may call a view's `extent(...)`, which stands for the expression it
// returns (kernel-buffer-extents spec 2.9, 2.10). One kernel generic over its view is held, and shown, by each
// view's own statement of what it reads.
//

#include "gtest/gtest.h"

#include "../jit/JitTestHelper.h"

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

#include <memory>
#include <string>
#include <vector>
#include "KernelLoweringProbe.h"

using cajeta::Compiler;
using cajeta::MethodPtr;
using cajeta_test::CajetaJit;

namespace {

using cajeta::xpu::probe::compileForInspection;

const char* kHead = R"CJ(package test;
import cajeta.lang.String;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.XpuLaunchException;
public final class Plain {
    public Plain() { return; }
    @Device public static uint32 extent(uint32 n, uint32 p0, uint32 p1) { return n; }
    @Device public static int32 load(KernelBuffer<int32> x, uint32 p0, uint32 p1, uint32 i) { return x[i]; }
}
public final class Stepped {
    public Stepped() { return; }
    @Device public static uint32 extent(uint32 n, uint32 p0, uint32 p1) { return p1 + (n - 1) * p0 + 1; }
    @Device public static int32 load(KernelBuffer<int32> x, uint32 p0, uint32 p1, uint32 i) { return x[p1 + i * p0]; }
}
)CJ";

// A kernel generic over its view `V`, stating `extent` of it, and its launches over each view.
std::string program(const std::string& views, const std::string& extent, const std::string& view) {
    return std::string(kHead) + views + R"CJ(
public final class Sums<V> {
    public Sums() { return; }
    @Kernel
    public static void run(KernelBuffer<int32> out, @Extent()CJ" + extent + R"CJ() KernelBuffer<int32> x,
                           uint32 n, uint32 p0, uint32 p1) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0) {
            int32 acc = 0;
            uint32 i = 0;
            while (i < n) { acc = acc + V.load(x, p0, p1, i); i = i + 1; }
            out[0] = acc;
        }
    }
    public void runOn(KernelStream s, KernelBuffer<int32> out, KernelBuffer<int32> x, uint32 n, uint32 p0, uint32 p1) {
        run.launch(s, grid: [1], block: [1])(out, x, n, p0, p1);
    }
}
public class M {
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
    static #KernelBuffer<int32> counting(int64 count) {
        int32[] v = heap int32[count];
        for (int64 e = 0; e < count; ++e) { v[e] = (int32) e; }
        KernelBuffer<int32> b = heap KernelBuffer<int32>((uint64) count);
        b.upload(v);
        return #b;
    }
    /** Five elements through the view, of a buffer of `have`: their sum, or what the refusal said, negated. */
    public static int32 through(int64 have, String stated, String held) {
        KernelBuffer<int32> x #= M.counting(have);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        Sums<)CJ" + view + R"CJ(> k = heap Sums<)CJ" + view + R"CJ(>();
        try { k.runOn(s, out, x, 5, 3, 2); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "parameter 'x'", "V.extent(n, p0, p1)", stated, held); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    public static int32 plain(int64 have) { return M.through(have, "to hold 5 elements", "holds 4 elements"); }
    public static int32 stepped(int64 have) { return M.through(have, "to hold 15 elements", "holds 14 elements"); }
}
)CJ";
}

std::unique_ptr<CajetaJit> built(const std::string& view) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    return CajetaJit::compile(program("", "V.extent(n, p0, p1)", view), "test.M", o);
}

// How many checks the cpu block of the kernel over `view` holds on `x`, its argument 1; ~0 when not found.
unsigned checksOnX(const std::string& view) {
    Compiler compiler;
    auto module = compileForInspection(compiler, program("", "V.extent(n, p0, p1)", view));
    std::vector<MethodPtr> kernels;
    for (auto& [name, klass] : module->getStructures())
        if (klass)
            for (auto& [k, m] : klass->getMethods())
                if (m && cajeta::xpu::isKernel(*m)) kernels.push_back(m);
    llvm::LLVMContext ctx;
    llvm::Module host("xpu_view_extent_host", ctx);
    cajeta::xpu::cpu::emitKernelRegistration(kernels, host, "", nullptr);
    for (llvm::Function& f : host) {
        if (!f.getName().starts_with("__cajeta_xpu_cpu_block.") || !f.getName().contains(view)) continue;
        std::string body;
        llvm::raw_string_ostream os(body);
        f.print(os);
        unsigned n = 0;
        for (const char* fault : {"@__cajeta_xpu_cpu_extent_fault(i32 1,", "@__cajeta_xpu_cpu_bounds_fault(i32 1,"})
            for (size_t at = body.find(fault); at != std::string::npos; at = body.find(fault, at + 1)) ++n;
        return n;
    }
    return ~0u;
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
const int32_t kRefusedSayingAll = -(1 + 2 + 4 + 8 + 16);

} // namespace

// 2.9: the same kernel over two views is held to each view's extent. 0 to 4 sum to 10; 2, 5, 8, 11, 14 to 40.
TEST(XpuKernelViewExtent, aKernelIsHeldToItsViewsExtent) {
    auto plain = built("Plain");
    ASSERT_NE(plain, nullptr);
    auto overPlain = plain->lookup<int32_t (*)(int64_t)>("plain");
    EXPECT_EQ(overPlain(5), 10);
    EXPECT_EQ(overPlain(4), kRefusedSayingAll);
    auto stepped = built("Stepped");
    ASSERT_NE(stepped, nullptr);
    auto overStepped = stepped->lookup<int32_t (*)(int64_t)>("stepped");
    EXPECT_EQ(overStepped(15), 40);
    EXPECT_EQ(overStepped(14), kRefusedSayingAll);
}

// 4.1 through 2.9: each view's index is under what that view states, so neither kernel checks `x`.
TEST(XpuKernelViewExtent, eachViewIsShownUnderItsOwnExtent) {
    EXPECT_EQ(checksOnX("Plain"), 0u);
    EXPECT_EQ(checksOnX("Stepped"), 0u);
}

// 2.10, each by name.
TEST(XpuKernelViewExtent, aCallThatIsNotAViewsExtentIsRefused) {
    auto missing = refusalOf(program("", "V.size(n)", "Plain"));
    EXPECT_EQ(missing.id, kRefused);
    EXPECT_NE(missing.message.find("'V.size'"), std::string::npos) << missing.message;
    const std::string loose = R"CJ(public final class Loose {
    public Loose() { return; }
    public static uint32 extent(uint32 n, uint32 p0, uint32 p1) { return n; }
    @Device public static int32 load(KernelBuffer<int32> x, uint32 p0, uint32 p1, uint32 i) { return x[i]; }
}
)CJ";
    auto notDevice = refusalOf(program(loose, "V.extent(n, p0, p1)", "Loose"));
    EXPECT_EQ(notDevice.id, kRefused);
    EXPECT_NE(notDevice.message.find("static @Device"), std::string::npos) << notDevice.message;
    const std::string two = R"CJ(public final class Two {
    public Two() { return; }
    @Device public static uint32 extent(uint32 n, uint32 p0, uint32 p1) { uint32 m = n + 1; return m; }
    @Device public static int32 load(KernelBuffer<int32> x, uint32 p0, uint32 p1, uint32 i) { return x[i]; }
}
)CJ";
    auto twoStatements = refusalOf(program(two, "V.extent(n, p0, p1)", "Two"));
    EXPECT_EQ(twoStatements.id, kRefused);
    EXPECT_NE(twoStatements.message.find("one return"), std::string::npos) << twoStatements.message;
    const std::string halves = R"CJ(public final class Halves {
    public Halves() { return; }
    @Device public static uint32 extent(uint32 n, uint32 p0, uint32 p1) { return n / 2; }
    @Device public static int32 load(KernelBuffer<int32> x, uint32 p0, uint32 p1, uint32 i) { return x[i]; }
}
)CJ";
    auto divided = refusalOf(program(halves, "V.extent(n, p0, p1)", "Halves"));
    EXPECT_EQ(divided.id, kRefused);
    EXPECT_NE(divided.message.find("+ - *"), std::string::npos) << divided.message;
    auto unknown = refusalOf(program("", "Nowhere.extent(n)", "Plain"));
    EXPECT_EQ(unknown.id, kRefused);
    EXPECT_NE(unknown.message.find("'Nowhere'"), std::string::npos) << unknown.message;
}
