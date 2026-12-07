// gpu-kernel-parity 14.1.2.1: a device without shaderFloat64 refuses an f64 kernel by name before the driver
// compiles it; CAJETA_XPU_DENY=float64 makes any device such a device, so one box tests both.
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
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.XpuLaunchException;
public class F {
    @Kernel @Occupancy(maxThreads = 64)
    public static void sq(KernelBuffer<float64> y, KernelBuffer<float64> x) {
        uint32 t = KernelThread.x();
        y[t] = x[t] * x[t] + 0.5;
    }
    // -1 right, -2 refused, else the wrong cells.
    public static int32 run() {
        float64[] h = heap float64[64];
        for (int32 i = 0; i < 64; i = i + 1) { h[i] = (float64) i * 1.25; }
        KernelBuffer<float64> x = heap KernelBuffer<float64>(64);
        KernelBuffer<float64> y = heap KernelBuffer<float64>(64);
        x.upload(h);
        KernelStream s #= KernelStream.current();
        try {
            sq.launch(s, grid: [1], block: [64])(y, x);
            s.sync();
        } catch (XpuLaunchException ex) {
            return -2;
        }
        float64[] g = heap float64[64];
        y.download(g);
        int32 bad = 0;
        for (int32 i = 0; i < 64; i = i + 1) { if (g[i] != h[i] * h[i] + 0.5) { bad = bad + 1; } }
        if (bad == 0) { return -1; }
        return bad;
    }
}
)CJ";

int32_t runF64(std::string& err) {
    cajeta_test::CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Spirv};
    auto jit = cajeta_test::CajetaJit::compile(kSource, "test.F", o);
    if (!jit) return 1000;
    auto run = jit->lookup<int32_t (*)()>("run");
    if (!run) return 1001;
    testing::internal::CaptureStderr();
    const int32_t got = run();
    err = testing::internal::GetCapturedStderr();
    return got;
}

} // namespace

TEST(XpuVulkanFloat64DeviceTests, aDeniedFloat64RefusesTheKernelByName) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_DENY", "float64", 1);
    std::string err;
    const int32_t got = runF64(err);
    unsetenv("CAJETA_XPU_DENY");
    EXPECT_EQ(got, -2) << err;
#ifndef _WIN32
    EXPECT_NE(err.find("Float64"), std::string::npos) << err;
#endif
}

TEST(XpuVulkanFloat64DeviceTests, aDeviceWithFloat64RunsTheKernel) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    std::string err;
    const int32_t got = runF64(err);
    if (got == -2 && err.find("Float64") != std::string::npos) GTEST_SKIP() << "this device has no shaderFloat64";
    EXPECT_EQ(got, -1) << err;
}
