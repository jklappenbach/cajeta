// The 32-bit and float wave shuffles with a per-lane source (Wave.shuffleSync with a computed
// lane, and the xor, up and down forms) against a host model at wave 32, on the cpu and on each
// device. Found by kernel-patterns Unit 3: the AMD backend read one lane for the whole wave.
#include "gtest/gtest.h"
#include "../jit/JitTestHelper.h"
#include "XpuDeviceTestUtil.h"
#include "cajeta/xpu/XpuTarget.h"
#include "cajeta/xpu/vulkan/VulkanDriver.h"
#include <cstdint>
#include <string>
#include <vector>

using cajeta_test::CajetaJit;

namespace {

const uint32_t kN = 128;
const uint32_t kForms = 5;
const char* kForm[] = {"shuffleSync(v, (lane + 1) % w)", "shuffleXorSync(v, 16)",
                       "shuffleXorSync(v, 1)", "shuffleUpSync(v, 2)", "shuffleDownSync(v, 3)"};

const char* kSource =
    "package test;\n"
    "import cajeta.xpu.KernelBuffer;\n"
    "import cajeta.xpu.KernelStream;\n"
    "import cajeta.xpu.KernelThread;\n"
    "import cajeta.xpu.Wave;\n"
    "public class S {\n"
    "    static uint32[] gotU;\n"
    "    static float32[] gotF;\n"
    "    @Kernel\n"
    "    @Wave(width = 32)\n"
    "    public static void shuffles(KernelBuffer<uint32> out, KernelBuffer<float32> outf,\n"
    "                                KernelBuffer<uint32> x, KernelBuffer<float32> xf) {\n"
    "        uint32 g = KernelThread.globalIdX();\n"
    "        uint32 lane = Wave.laneId();\n"
    "        uint32 w = Wave.width();\n"
    "        uint32 v = x[g];\n"
    "        float32 f = xf[g];\n"
    "        out[g * 5] = Wave.shuffleSync(v, (lane + 1) % w);\n"
    "        out[g * 5 + 1] = Wave.shuffleXorSync(v, 16);\n"
    "        out[g * 5 + 2] = Wave.shuffleXorSync(v, 1);\n"
    "        out[g * 5 + 3] = Wave.shuffleUpSync(v, 2);\n"
    "        out[g * 5 + 4] = Wave.shuffleDownSync(v, 3);\n"
    "        outf[g * 5] = Wave.shuffleSyncF32(f, (lane + 1) % w);\n"
    "        outf[g * 5 + 1] = Wave.shuffleXorSyncF32(f, 16);\n"
    "        outf[g * 5 + 2] = Wave.shuffleXorSyncF32(f, 1);\n"
    "        outf[g * 5 + 3] = Wave.shuffleUpSyncF32(f, 2);\n"
    "        outf[g * 5 + 4] = Wave.shuffleDownSyncF32(f, 3);\n"
    "    }\n"
    "    public static int32 run() {\n"
    "        uint32 n = 128;\n"
    "        uint32[] hu = heap uint32[n];\n"
    "        float32[] hf = heap float32[n];\n"
    "        for (uint32 i = 0; i < n; i = i + 1) { hu[i] = i * 7 + 3; hf[i] = (float32) i * 0.5f - 9.0f; }\n"
    "        KernelBuffer<uint32> x = heap KernelBuffer<uint32>(n);\n"
    "        KernelBuffer<float32> xf = heap KernelBuffer<float32>(n);\n"
    "        x.upload(hu);\n"
    "        xf.upload(hf);\n"
    "        KernelBuffer<uint32> o = heap KernelBuffer<uint32>(n * 5);\n"
    "        KernelBuffer<float32> of = heap KernelBuffer<float32>(n * 5);\n"
    "        KernelStream s #= KernelStream.current();\n"
    "        try {\n"
    "            shuffles.launch(s, grid: [2], block: [64])(o, of, x, xf);\n"
    "            s.sync();\n"
    "        } catch (Exception e) {\n"
    "            System.stderr.println(\"launch threw: \" + e.getMessage());\n"
    "            return 2;\n"
    "        }\n"
    "        gotU = heap uint32[n * 5];\n"
    "        gotF = heap float32[n * 5];\n"
    "        o.download(gotU);\n"
    "        of.download(gotF);\n"
    "        return 1;\n"
    "    }\n"
    "    public static uint32 atU(uint32 i) { return gotU[i]; }\n"
    "    public static float32 atF(uint32 i) { return gotF[i]; }\n"
    "}\n";

// The source work item of form `form` for work item `g` in a wave of 32.
uint32_t sourceOf(uint32_t g, uint32_t form) {
    const uint32_t W = 32;
    uint32_t base = g - g % W, lane = g % W;
    switch (form) {
        case 0: return base + (lane + 1) % W;
        case 1: return base + (lane ^ 16u);
        case 2: return base + (lane ^ 1u);
        case 3: return lane >= 2 ? g - 2 : g;
        default: return lane + 3 < W ? g + 3 : g;
    }
}

void everyFormMatches(cajeta::xpu::Backend be, const char* backend) {
    CajetaJit::Options opts;
    opts.xpuBackends = {be};
    auto jit = CajetaJit::compile(kSource, "test.S", opts);
    ASSERT_NE(jit, nullptr) << "the wave shuffles do not compile for " << backend;
    auto run = jit->lookup<int32_t (*)()>("run");
    auto atU = jit->lookup<uint32_t (*)(uint32_t)>("atU");
    auto atF = jit->lookup<float (*)(uint32_t)>("atF");
    ASSERT_TRUE(run && atU && atF);
    ASSERT_EQ(run(), 1);
    for (uint32_t g = 0; g < kN; ++g)
        for (uint32_t f = 0; f < kForms; ++f) {
            uint32_t src = sourceOf(g, f);
            ASSERT_EQ(atU(g * kForms + f), src * 7 + 3)
                << kForm[f] << " at work item " << g << " on " << backend;
            ASSERT_EQ(atF(g * kForms + f), (float) src * 0.5f - 9.0f)
                << "F32 " << kForm[f] << " at work item " << g << " on " << backend;
        }
}

// A 64-lane kernel whose wave operations sit in a @Device helper: the helper is built for the
// kernel's wave, so its lane id runs 0 to 63 and its xor shuffle stays in the 64-lane wave.
const char* kHelperSource =
    "package test;\n"
    "import cajeta.xpu.KernelBuffer;\n"
    "import cajeta.xpu.KernelStream;\n"
    "import cajeta.xpu.KernelThread;\n"
    "import cajeta.xpu.Wave;\n"
    "public class H {\n"
    "    static uint32[] got;\n"
    "    @Device static uint32 lane() { return Wave.laneId(); }\n"
    "    @Device static uint32 swap(uint32 v, uint32 mask) { return Wave.shuffleXorSync(v, mask); }\n"
    "    @Kernel\n"
    "    @Wave(width = 64)\n"
    "    public static void wide(KernelBuffer<uint32> out, KernelBuffer<uint32> x) {\n"
    "        uint32 g = KernelThread.globalIdX();\n"
    "        out[g * 3] = H.lane();\n"
    "        out[g * 3 + 1] = H.swap(x[g], 32);\n"
    "        out[g * 3 + 2] = H.swap(x[g], 16);\n"
    "    }\n"
    "    public static int32 run() {\n"
    "        uint32 n = 128;\n"
    "        uint32[] hu = heap uint32[n];\n"
    "        for (uint32 i = 0; i < n; i = i + 1) { hu[i] = i * 7 + 3; }\n"
    "        KernelBuffer<uint32> x = heap KernelBuffer<uint32>(n);\n"
    "        x.upload(hu);\n"
    "        KernelBuffer<uint32> o = heap KernelBuffer<uint32>(n * 3);\n"
    "        KernelStream s #= KernelStream.current();\n"
    "        try {\n"
    "            wide.launch(s, grid: [2], block: [64])(o, x);\n"
    "            s.sync();\n"
    "        } catch (Exception e) {\n"
    "            System.stderr.println(\"launch threw: \" + e.getMessage());\n"
    "            return 2;\n"
    "        }\n"
    "        got = heap uint32[n * 3];\n"
    "        o.download(got);\n"
    "        return 1;\n"
    "    }\n"
    "    public static uint32 at(uint32 i) { return got[i]; }\n"
    "}\n";

void aHelperSeesTheKernelsWave(cajeta::xpu::Backend be, const char* backend) {
    CajetaJit::Options opts;
    opts.xpuBackends = {be};
    auto jit = CajetaJit::compile(kHelperSource, "test.H", opts);
    ASSERT_NE(jit, nullptr) << "the 64-lane kernel does not compile for " << backend;
    auto run = jit->lookup<int32_t (*)()>("run");
    auto at = jit->lookup<uint32_t (*)(uint32_t)>("at");
    ASSERT_TRUE(run && at);
    ASSERT_EQ(run(), 1);
    for (uint32_t g = 0; g < kN; ++g) {
        uint32_t base = g - g % 64, lane = g % 64;
        ASSERT_EQ(at(g * 3), lane) << "Wave.laneId() in a helper at work item " << g << " on " << backend;
        ASSERT_EQ(at(g * 3 + 1), (base + (lane ^ 32u)) * 7 + 3)
            << "shuffleXorSync(v, 32) in a helper at work item " << g << " on " << backend;
        ASSERT_EQ(at(g * 3 + 2), (base + (lane ^ 16u)) * 7 + 3)
            << "shuffleXorSync(v, 16) in a helper at work item " << g << " on " << backend;
    }
}

}  // namespace

TEST(XpuWaveShuffleDevice, everyFormReadsItsOwnSourceLaneOnCpu) {
    everyFormMatches(cajeta::xpu::Backend::Cpu, "cpu");
}

TEST(XpuWaveShuffleDevice, everyFormReadsItsOwnSourceLaneOnAmdgpu) {
    if (!cajeta::xpu::test::hipAvailable()) GTEST_SKIP() << "no HIP device";
    everyFormMatches(cajeta::xpu::Backend::Amdgpu, "amdgpu");
}

TEST(XpuWaveShuffleDevice, everyFormReadsItsOwnSourceLaneOnVulkan) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    everyFormMatches(cajeta::xpu::Backend::Spirv, "vulkan");
}

TEST(XpuWaveShuffleDevice, everyFormReadsItsOwnSourceLaneOnNvptx) {
    if (!cajeta::xpu::test::cudaAvailable()) GTEST_SKIP() << "no CUDA device";
    everyFormMatches(cajeta::xpu::Backend::Nvptx, "nvptx");
}

TEST(XpuWaveShuffleDevice, aHelperOfASixtyFourLaneKernelSeesItsWaveOnAmdgpu) {
    if (!cajeta::xpu::test::hipAvailable()) GTEST_SKIP() << "no HIP device";
    aHelperSeesTheKernelsWave(cajeta::xpu::Backend::Amdgpu, "amdgpu");
}

TEST(XpuWaveShuffleDevice, aHelperOfASixtyFourLaneKernelSeesItsWaveOnVulkan) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    if (!cajeta::xpu::vulkan::VulkanDriver::canRunSubgroupWidth(64))
        GTEST_SKIP() << "this Vulkan device cannot run subgroups of 64";
    aHelperSeesTheKernelsWave(cajeta::xpu::Backend::Spirv, "vulkan");
}
