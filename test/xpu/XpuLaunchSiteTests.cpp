// A launch site finds its kernel by name once: later launches search no registry table, and a
// kernel registered again under the same name runs its new code (cpu, Vulkan and HIP).

#include <gtest/gtest.h>

#include "XpuDeviceTestUtil.h"
#include "../jit/JitTestHelper.h"
#include "cajeta/xpu/XpuTarget.h"

#include <cstdint>
#include <string>

using cajeta_test::CajetaJit;

namespace {

// run(n): n bumps (each adds a + b + c + d), one sync; returns the sum.
const char* kSource =
    "package test;\n"
    "import cajeta.xpu.KernelBuffer;\n"
    "import cajeta.xpu.KernelStream;\n"
    "import cajeta.xpu.KernelThread;\n"
    "public class S {\n"
    "    @Kernel\n"
    "    public static void bump(KernelBuffer<int32> out, int32 a, int32 b, int32 c, int32 d) {\n"
    "        if (KernelThread.globalIdX() == 0) { out[0] = out[0] + a + b + c + d; }\n"
    "    }\n"
    "    public static int64 run(int32 n) {\n"
    "        KernelBuffer<int32> out = heap KernelBuffer<int32>(0, 2);\n"
    "        out.allocate();\n"
    "        int32[] zero #= heap int32[2];\n"
    "        out.upload(zero);\n"
    "        KernelStream s #= KernelStream.current();\n"
    "        int32 i = 0;\n"
    "        while (i < n) { bump.launch(s, grid: [1], block: [1])(out, 1, 1, 1, 1); i = i + 1; }\n"
    "        s.sync();\n"
    "        int32[] got #= heap int32[2];\n"
    "        out.download(got);\n"
    "        int64 r = (int64) got[0];\n"
    "        out.free();\n"
    "        return r;\n"
    "    }\n"
    "}\n";

struct Prog {
    std::unique_ptr<CajetaJit> jit;
    int64_t (*run)(int32_t) = nullptr;
    int64_t (*searches)() = nullptr;   // the JIT runtime's own count
};
Prog compile(cajeta::xpu::Backend backend, const std::string& source = kSource) {
    Prog p;
    CajetaJit::Options o;
    o.xpuBackends = {backend};
    p.jit = CajetaJit::compile(source, "test.S", o);
    if (p.jit) {
        p.run = p.jit->lookup<int64_t (*)(int32_t)>("run");
        p.searches = reinterpret_cast<int64_t (*)()>(p.jit->lookupRawSymbol("__cajeta_xpu_registry_searches"));
    }
    return p;
}

// The registry searches 500 launches make after the site's first launch.
int64_t searchesOver500(Prog& p, int64_t* sum) {
    p.run(1);
    const int64_t before = p.searches();
    *sum = p.run(500);
    return p.searches() - before;
}

// A kernel compiled three times under one name, the second adding twice as much.
void runsItsNewCode(cajeta::xpu::Backend backend) {
    std::string twice = kSource;
    const std::string was = "out[0] = out[0] + a + b + c + d;";
    const size_t at = twice.find(was);
    ASSERT_NE(at, std::string::npos);
    twice.replace(at, was.size(), "out[0] = out[0] + 2 * (a + b + c + d);");
    int64_t got[3] = {0, 0, 0};
    for (int k = 0; k < 3; ++k) {
        Prog p = compile(backend, k == 1 ? twice : std::string(kSource));
        ASSERT_NE(p.run, nullptr);
        got[k] = p.run(100);
    }
    EXPECT_EQ(got[0], 400);
    EXPECT_EQ(got[1], 800);
    EXPECT_EQ(got[2], 400);
}

} // namespace

TEST(XpuLaunchSite, aRepeatedCpuLaunchDoesNotSearchTheRegistryAgain) {
    Prog p = compile(cajeta::xpu::Backend::Cpu);
    ASSERT_NE(p.run, nullptr);
    ASSERT_NE(p.searches, nullptr);
    int64_t sum = 0;
    const int64_t searches = searchesOver500(p, &sum);
    EXPECT_EQ(sum, 2000);
    EXPECT_LE(searches, 16) << "500 launches searched the registry " << searches << " times";
}

TEST(XpuLaunchSite, aRepeatedVulkanLaunchDoesNotSearchTheRegistryAgain) {
    CAJETA_SKIP_IF_NO_VULKAN();
    Prog p = compile(cajeta::xpu::Backend::Spirv);
    ASSERT_NE(p.run, nullptr);
    ASSERT_NE(p.searches, nullptr);
    int64_t sum = 0;
    const int64_t searches = searchesOver500(p, &sum);
    EXPECT_EQ(sum, 2000);
    EXPECT_LE(searches, 16) << "500 launches searched the registry " << searches << " times";
}

TEST(XpuLaunchSite, aRepeatedHipLaunchDoesNotSearchTheRegistryAgain) {
    CAJETA_SKIP_IF_NO_HIP();
    Prog p = compile(cajeta::xpu::Backend::Amdgpu);
    ASSERT_NE(p.run, nullptr);
    ASSERT_NE(p.searches, nullptr);
    int64_t sum = 0;
    const int64_t searches = searchesOver500(p, &sum);
    EXPECT_EQ(sum, 2000);
    EXPECT_LE(searches, 16) << "500 launches searched the registry " << searches << " times";
}

TEST(XpuLaunchSite, aCpuKernelRegisteredAgainRunsItsNewCode) {
    runsItsNewCode(cajeta::xpu::Backend::Cpu);
}

TEST(XpuLaunchSite, aVulkanKernelRegisteredAgainRunsItsNewCode) {
    CAJETA_SKIP_IF_NO_VULKAN();
    runsItsNewCode(cajeta::xpu::Backend::Spirv);
}

TEST(XpuLaunchSite, aHipKernelRegisteredAgainRunsItsNewCode) {
    CAJETA_SKIP_IF_NO_HIP();
    runsItsNewCode(cajeta::xpu::Backend::Amdgpu);
}
