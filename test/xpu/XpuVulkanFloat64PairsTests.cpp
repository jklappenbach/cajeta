// gpu-kernel-parity 14.1.2.2: a @Float64Pairs kernel on a device without f64 runs on f32 (hi, lo) pairs, the
// "$f2" rung, to about 49 bits; an f64 op the rung lacks builds no "$f2" and the kernel keeps the refusal.
#include <gtest/gtest.h>

#include "XpuDeviceTestUtil.h"
#include "../jit/JitTestHelper.h"
#include "../PortableEnv.h"

#include <cstdint>
#include <cstdlib>
#include <string>

namespace {

const char* kSource = R"CJ(
package test;
import cajeta.xpu.Device;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.XpuLaunchException;
public class P {
    @Kernel @Float64Pairs @Occupancy(maxThreads = 64)
    public static void mix(KernelBuffer<float64> y, KernelBuffer<float64> x, KernelBuffer<int32> n, float64 c) {
        uint32 t = KernelThread.x();
        float64 v = x[t];
        float64 acc = 0.0;
        for (int32 k = 0; k < 8; k = k + 1) { acc = acc + v * (float64) k - c; }
        float64 r = (v * v + 0.5) / (v + 1.0) + Math.sqrt(v) + acc;
        if (v > 40.0) { r = -r; }
        y[t] = r;
        n[t] = (int32) (v * 10.0);
    }
    @Kernel @Float64Pairs @Occupancy(maxThreads = 64)
    public static void rem(KernelBuffer<float64> y, KernelBuffer<float64> x) {
        uint32 t = KernelThread.x();
        y[t] = x[t] % 3.0;
    }
    @Kernel @Float64Pairs @Occupancy(maxThreads = 64)
    public static void copy(KernelBuffer<float64> y, KernelBuffer<float64> x) {
        uint32 t = KernelThread.x();
        y[t] = x[t];
    }
    static float64 expect(float64 v, float64 c) {
        float64 acc = 0.0;
        for (int32 k = 0; k < 8; k = k + 1) { acc = acc + v * (float64) k - c; }
        float64 r = (v * v + 0.5) / (v + 1.0) + Math.sqrt(v) + acc;
        if (v > 40.0) { r = -r; }
        return r;
    }
    // -2 refused, else 100 x the cells off by more than 2^-46 relative, plus the "$f2" launches counted.
    public static int64 runMix() {
        float64[] h = heap float64[64];
        for (int32 i = 0; i < 64; i = i + 1) { h[i] = (float64) i * 1.1 + 1.0 / 3.0; }
        float64 c = 0.1;
        KernelBuffer<float64> x = heap KernelBuffer<float64>(64);
        KernelBuffer<float64> y = heap KernelBuffer<float64>(64);
        KernelBuffer<int32> n = heap KernelBuffer<int32>(64);
        x.upload(h);
        KernelStream s #= KernelStream.current();
        try {
            mix.launch(s, grid: [1], block: [64])(y, x, n, c);
            s.sync();
        } catch (XpuLaunchException ex) {
            return -2;
        }
        float64[] g = heap float64[64];
        int32[] gn = heap int32[64];
        y.download(g);
        n.download(gn);
        int64 bad = 0;
        for (int32 i = 0; i < 64; i = i + 1) {
            float64 e = P.expect(h[i], c);
            float64 d = g[i] - e;
            if (d < 0.0) { d = -d; }
            float64 m = e;
            if (m < 0.0) { m = -m; }
            if (m < 1.0) { m = 1.0; }
            if (d > m * 1.4210854715202004e-14 || gn[i] != (int32) (h[i] * 10.0)) { bad = bad + 1; }
        }
        return bad * 100 + Device.rungLaunches("mix", "$f2");
    }
    // -2 refused, else the edge values that did not come back as f32's range makes them.
    public static int64 runEdges() {
        float64 inf = 1.0 / 0.0;
        float64[] h = [0.0, -0.0, inf, -inf, 1.0e300, -1.0e300, 1.0e-300, 0.1, 0.0 / 0.0];
        float64[] want = [0.0, -0.0, inf, -inf, inf, -inf, 0.0, 0.1, 0.0];
        float64[] hx = heap float64[64];
        for (int32 i = 0; i < 9; i = i + 1) { hx[i] = h[i]; }
        KernelBuffer<float64> x = heap KernelBuffer<float64>(64);
        KernelBuffer<float64> y = heap KernelBuffer<float64>(64);
        x.upload(hx);
        KernelStream s #= KernelStream.current();
        try {
            copy.launch(s, grid: [1], block: [64])(y, x);
            s.sync();
        } catch (XpuLaunchException ex) {
            return -2;
        }
        float64[] g = heap float64[64];
        y.download(g);
        int64 bad = 0;
        for (int32 i = 0; i < 8; i = i + 1) {
            float64 d = g[i] - want[i];
            if (d < 0.0) { d = -d; }
            if (!(g[i] == want[i] || d < 1.0e-15) || (want[i] == 0.0 && 1.0 / g[i] != 1.0 / want[i])) { bad = bad + 1; }
        }
        if (g[8] == g[8]) { bad = bad + 1; }
        return bad;
    }
    // -2 refused, -1 ran.
    public static int64 runRem() {
        KernelBuffer<float64> x = heap KernelBuffer<float64>(64);
        KernelBuffer<float64> y = heap KernelBuffer<float64>(64);
        KernelStream s #= KernelStream.current();
        try {
            rem.launch(s, grid: [1], block: [64])(y, x);
            s.sync();
        } catch (XpuLaunchException ex) {
            return -2;
        }
        return -1;
    }
}
)CJ";

// Compiles and runs `entry`, with the compile's and the run's stderr in `err`.
int64_t runEntry(const char* entry, std::string& err) {
    cajeta_test::CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Spirv};
    testing::internal::CaptureStderr();
    auto jit = cajeta_test::CajetaJit::compile(kSource, "test.P", o);
    if (!jit) { err = testing::internal::GetCapturedStderr(); return 1000; }
    auto run = jit->lookup<int64_t (*)()>(entry);
    if (!run) { err = testing::internal::GetCapturedStderr(); return 1001; }
    const int64_t got = run();
    err = testing::internal::GetCapturedStderr();
    return got;
}

} // namespace

TEST(XpuVulkanFloat64PairsTests, aMarkedKernelRunsOnPairsWhereFloat64IsDenied) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_DENY", "float64", 1);
    std::string err;
    const int64_t got = runEntry("runMix", err);
    unsetenv("CAJETA_XPU_DENY");
    EXPECT_EQ(got, 1) << err;
}

TEST(XpuVulkanFloat64PairsTests, aMarkedKernelRunsNativelyWhereFloat64Is) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    std::string err;
    const int64_t got = runEntry("runMix", err);
    if (got == -2) GTEST_SKIP() << "this device has no f64";
    EXPECT_EQ(got, 0) << err;
}

TEST(XpuVulkanFloat64PairsTests, edgeValuesComeBackInF32sRange) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_DENY", "float64", 1);
    std::string err;
    const int64_t got = runEntry("runEdges", err);
    unsetenv("CAJETA_XPU_DENY");
    EXPECT_EQ(got, 0) << err;
}

TEST(XpuVulkanFloat64PairsTests, anOpTheRungLacksKeepsTheRefusal) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_DENY", "float64", 1);
    std::string err;
    const int64_t got = runEntry("runRem", err);
    unsetenv("CAJETA_XPU_DENY");
    EXPECT_EQ(got, -2) << err;
    EXPECT_NE(err.find("rem$f2"), std::string::npos) << err;
    EXPECT_NE(err.find("frem"), std::string::npos) << err;
}
