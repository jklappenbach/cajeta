//
// XpuKernelGridTests — a kernel states its grid, `@Grid(x = e)`, and a launch is held to at most it
// (kernel-buffer-extents spec §8). The statement is read here and held at the launch; what the bounds proof
// takes from it is in XpuKernelExtentProofTests.
//

#include "gtest/gtest.h"

#include "../jit/JitTestHelper.h"

#include "cajeta/xpu/core/KernelExtent.h"
#include "cajeta/xpu/core/KernelManifest.h"
#include "cajeta/xpu/core/XpuAttributes.h"
#include "cajeta/xpu/cpu/CpuRegistration.h"
#include "cajeta/error/Exception.h"

#include "cajeta/compile/Compiler.h"
#include "cajeta/compile/CajetaModule.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/method/Method.h"

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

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

// A class with one kernel under `grid`, with parameters `params` after its buffer.
std::string kernelWith(const std::string& grid, const std::string& params) {
    return "package test;\n"
           "import cajeta.xpu.KernelBuffer;\n"
           "import cajeta.xpu.KernelThread;\n"
           "public class M {\n"
           "    @Kernel " + grid + "\n"
           "    public static void k(KernelBuffer<float32> y, " + params + ") {\n"
           "        uint32 i = KernelThread.globalIdX();\n"
           "        if (i < n) { y[i] = 1.0f; }\n"
           "    }\n"
           "}\n";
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

const char* const kRefused = "CAJETA_ERROR_XPU_GRID";

// A kernel that fills `out` with sevens, one workgroup of four a tile, and states its grid in tiles.
const char* kHeld = R"CJ(package test;
import cajeta.lang.String;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.XpuLaunchException;
public class M {
    @Kernel @Grid(x = (n + 3) / 4)
    public static void tiles(KernelBuffer<int32> out, uint32 n) {
        uint32 t = KernelThread.globalIdX();
        if (t < n) { out[t] = 7; }
    }
    @Kernel @Grid(x = n / per)
    public static void divided(KernelBuffer<int32> out, uint32 n, uint32 per) {
        uint32 t = KernelThread.globalIdX();
        if (t < n) { out[t] = 7; }
    }
    @Kernel @Grid(x = n * m * m * m)
    public static void wide(KernelBuffer<int32> out, uint32 n, int64 m) {
        uint32 t = KernelThread.globalIdX();
        if (t < n) { out[t] = 7; }
    }
    @Kernel @Grid(y = rows)
    public static void banded(KernelBuffer<int32> out, uint32 n, uint32 rows) {
        uint32 t = KernelThread.globalIdX();
        if (t < n) { out[t] = 7; }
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
    /** 32 zeros: a fresh buffer holds whatever its memory held before. */
    static #KernelBuffer<int32> zeros() {
        int32[] h = heap int32[32];
        for (int64 j = 0; j < 32; ++j) { h[j] = 0; }
        KernelBuffer<int32> b = heap KernelBuffer<int32>((uint64) 32);
        b.upload(h);
        return #b;
    }
    static int32 sevens(KernelBuffer<int32> b) {
        int32[] h = heap int32[32];
        b.download(h);
        int32 c = 0;
        for (int64 j = 0; j < 32; ++j) { if (h[j] == 7) { c = c + 1; } }
        return c;
    }

    /** `tiles` over `grid` workgroups for 16 elements, stating 4: 100 + the sevens written, or what the refusal said plus 1000 a seven. */
    public static int32 tilesOver(uint32 grid) {
        KernelBuffer<int32> out #= M.zeros();
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        try {
            tiles.launch(s, grid: [grid], block: [4])(out, 16);
            s.sync();
        } catch (XpuLaunchException e) {
            r = M.said(e, "'tiles'", "(n + 3) / 4", "at most 4", "has " + grid);
            return r + 1000 * M.sevens(out);
        }
        return r + M.sevens(out);
    }
    /** `divided` over 2 workgroups with 16 elements `per` a tile. */
    public static int32 dividedBy(uint32 per) {
        KernelBuffer<int32> out #= M.zeros();
        KernelStream s #= KernelStream.current();
        try {
            divided.launch(s, grid: [2], block: [4])(out, 16, per);
            s.sync();
        } catch (XpuLaunchException e) {
            return M.said(e, "'divided'", "n / per", "cannot be worked out", "nothing ran") + 1000 * M.sevens(out);
        }
        return 100 + M.sevens(out);
    }
    /** `wide`, whose grid is `n * m^3`, over 2 workgroups. */
    public static int32 wideWith(int64 m) {
        KernelBuffer<int32> out #= M.zeros();
        KernelStream s #= KernelStream.current();
        try {
            wide.launch(s, grid: [2], block: [4])(out, 8, m);
            s.sync();
        } catch (XpuLaunchException e) {
            return M.said(e, "'wide'", "n * m * m * m", "cannot be worked out", "nothing ran") + 1000 * M.sevens(out);
        }
        return 100 + M.sevens(out);
    }
    /** `banded` states its y alone: x is free, y is held to `rows`. */
    public static int32 bandedOver(uint32 gx, uint32 gy) {
        KernelBuffer<int32> out #= M.zeros();
        KernelStream s #= KernelStream.current();
        try {
            banded.launch(s, grid: [gx, gy], block: [4])(out, 8, 2);
            s.sync();
        } catch (XpuLaunchException e) {
            return M.said(e, "'banded'", "in y", "at most 2", "has " + gy) + 1000 * M.sevens(out);
        }
        return 100 + M.sevens(out);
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

// What 8.4 asks of a backend: the grid at the stated size runs, one workgroup more is refused by name with
// nothing run, and the next launch runs.
void expectHeld(cajeta::xpu::Backend backend) {
    auto jit = held(backend);
    ASSERT_NE(jit, nullptr);
    auto tilesOver = jit->lookup<int32_t (*)(uint32_t)>("tilesOver");
    EXPECT_EQ(tilesOver(4), 116);
    EXPECT_EQ(tilesOver(5), kRefusedSayingAll);
    EXPECT_EQ(tilesOver(3), 112) << "fewer workgroups than stated is allowed";
    EXPECT_EQ(tilesOver(4), 116);
}

} // namespace

// 8.1, 8.2.
TEST(XpuKernelGrid, aGridOfTheKernelsSizesIsAccepted) {
    EXPECT_EQ(refusalOf(kernelWith("@Grid(x = (n + 3) / 4)", "uint32 n")).id, "");
    EXPECT_EQ(refusalOf(kernelWith("@Grid(x = n * m, y = m - 1, z = 2)", "uint32 n, uint32 m")).id, "");
    EXPECT_EQ(refusalOf(kernelWith("@Grid(y = m)", "uint32 n, int64 m")).id, "");
}

// 8.3, each by name.
TEST(XpuKernelGrid, aGridOfAnythingElseIsRefused) {
    auto buffer = refusalOf(kernelWith("@Grid(x = y)", "uint32 n"));
    EXPECT_EQ(buffer.id, kRefused);
    EXPECT_NE(buffer.message.find("'y'"), std::string::npos) << buffer.message;
    auto fraction = refusalOf(kernelWith("@Grid(x = n * f)", "uint32 n, float32 f"));
    EXPECT_EQ(fraction.id, kRefused);
    EXPECT_NE(fraction.message.find("'f'"), std::string::npos) << fraction.message;
    auto unknown = refusalOf(kernelWith("@Grid(x = tiles)", "uint32 n"));
    EXPECT_EQ(unknown.id, kRefused);
    EXPECT_NE(unknown.message.find("'tiles'"), std::string::npos) << unknown.message;
    auto dimension = refusalOf(kernelWith("@Grid(w = n)", "uint32 n"));
    EXPECT_EQ(dimension.id, kRefused);
    EXPECT_NE(dimension.message.find("'w'"), std::string::npos) << dimension.message;
    auto sign = refusalOf(kernelWith("@Grid(x = n % 4)", "uint32 n"));
    EXPECT_EQ(sign.id, kRefused);
    EXPECT_NE(sign.message.find("%"), std::string::npos) << sign.message;
    auto empty = refusalOf(kernelWith("@Grid()", "uint32 n"));
    EXPECT_EQ(empty.id, kRefused);
}

TEST(XpuKernelGrid, aGridOnAMethodThatIsNotAKernelIsRefused) {
    auto notKernel = refusalOf(
        "package test;\npublic class M {\n"
        "    @Grid(x = n)\n    public static int32 plain(int32 n) { return n; }\n}\n");
    EXPECT_EQ(notKernel.id, kRefused);
    EXPECT_NE(notKernel.message.find("plain"), std::string::npos) << notKernel.message;
}

// 8.4.
TEST(XpuKernelGridLaunch, aLaunchIsHeldToAtMostTheStatedGrid) {
    expectHeld(cajeta::xpu::Backend::Cpu);
}

// The host works it out, so every backend refuses the same.
TEST(XpuKernelGridLaunch, theSameOnHip) {
    CAJETA_SKIP_IF_NO_HIP();
    expectHeld(cajeta::xpu::Backend::Amdgpu);
}

TEST(XpuKernelGridLaunch, theSameOnVulkan) {
    CAJETA_SKIP_IF_NO_VULKAN();
    expectHeld(cajeta::xpu::Backend::Spirv);
}

// 8.4: a grid that cannot be worked out refuses the launch. 8.1: a dimension not stated is not held.
TEST(XpuKernelGridLaunch, aGridThatCannotBeWorkedOutIsRefusedAndAnUnstatedDimensionIsFree) {
    auto jit = held(cajeta::xpu::Backend::Cpu);
    ASSERT_NE(jit, nullptr);
    auto dividedBy = jit->lookup<int32_t (*)(uint32_t)>("dividedBy");
    EXPECT_EQ(dividedBy(8), 108) << "16 / 8 is two workgroups: eight items run";
    EXPECT_EQ(dividedBy(0), kRefusedSayingAll) << "a division by zero";
    auto wideWith = jit->lookup<int32_t (*)(int64_t)>("wideWith");
    EXPECT_EQ(wideWith(2), 108);
    EXPECT_EQ(wideWith(int64_t(1) << 30), kRefusedSayingAll) << "8 * 2^90 does not fit";
    EXPECT_EQ(wideWith(-1), kRefusedSayingAll) << "below zero";
    auto bandedOver = jit->lookup<int32_t (*)(uint32_t, uint32_t)>("bandedOver");
    EXPECT_EQ(bandedOver(2, 2), 108);
    EXPECT_EQ(bandedOver(1, 2), 104) << "x is not stated and may be anything";
    EXPECT_EQ(bandedOver(1, 3), kRefusedSayingAll);
}

// 3.3: with bounds off a grid is not worked out.
TEST(XpuKernelGridLaunch, withBoundsOffAGridIsNotHeld) {
    auto jit = held(cajeta::xpu::Backend::Cpu, cajeta::BoundsCheck::Off);
    ASSERT_NE(jit, nullptr);
    auto tilesOver = jit->lookup<int32_t (*)(uint32_t)>("tilesOver");
    EXPECT_EQ(tilesOver(5), 116);
}

// 8.8.
TEST(XpuKernelGrid, theManifestCarriesTheStatedGrid) {
    Compiler compiler;
    auto module = compileForInspection(compiler, kHeld);
    std::vector<MethodPtr> kernels;
    for (auto& [k, m] : module->getStructures()["test.M"]->getMethods())
        if (m && cajeta::xpu::isKernel(*m)) kernels.push_back(m);
    llvm::LLVMContext ctx;
    llvm::Module host("xpu_grid_manifest_host", ctx);
    std::vector<cajeta::xpu::KernelManifest> all;
    cajeta::xpu::cpu::emitKernelRegistration(kernels, host, "", &all);
    bool found = false;
    for (const cajeta::xpu::KernelManifest& m : all) {
        if (m.kernel != "test.M.tiles") continue;
        found = true;
        EXPECT_EQ(m.grid[0], "(n + 3) / 4");
        EXPECT_EQ(m.grid[1], "");
        EXPECT_NE(cajeta::xpu::toJson(m).find("\"grid\""), std::string::npos);
    }
    EXPECT_TRUE(found);
}
