// gpu-kernel-parity 14.3.1.1: the runtime counts each launch that took a rung, per kernel and rung, so a census run
// with a capability forced off can count every rung that ran.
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
import cajeta.xpu.CooperativeMatrix;
import cajeta.xpu.Device;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.XpuLaunchException;
public class T {
    @Kernel @Occupancy(maxThreads = 32)
    public static void tallyS8(KernelBuffer<int32> y, KernelBuffer<int8> a, KernelBuffer<int8> b) {
        CooperativeMatrix<int8,16,16,0> ta;
        CooperativeMatrix<int8,16,16,1> tb;
        CooperativeMatrix<int32,16,16,2> acc;
        ta.load(a, 0, 0, 16);
        tb.load(b, 0, 0, 16);
        acc.splat(0);
        acc.mma(ta, tb);
        acc.store(y, 0, 0, 16);
    }
    // Two launches, then the "$pt" launches the runtime counted for the kernel; -2 when refused.
    public static int64 run() {
        KernelBuffer<int8> a = heap KernelBuffer<int8>(256);
        KernelBuffer<int8> b = heap KernelBuffer<int8>(256);
        KernelBuffer<int32> y = heap KernelBuffer<int32>(256);
        KernelStream s #= KernelStream.current();
        try {
            tallyS8.launch(s, grid: [1], block: [32])(y, a, b);
            tallyS8.launch(s, grid: [1], block: [32])(y, a, b);
            s.sync();
        } catch (XpuLaunchException ex) {
            return -2;
        }
        return Device.rungLaunches("tallyS8", "$pt");
    }
}
)CJ";

int64_t runTally(std::string& err) {
    cajeta_test::CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Spirv};
    auto jit = cajeta_test::CajetaJit::compile(kSource, "test.T", o);
    if (!jit) return 1000;
    auto run = jit->lookup<int64_t (*)()>("run");
    if (!run) return 1001;
    testing::internal::CaptureStderr();
    const int64_t got = run();
    err = testing::internal::GetCapturedStderr();
    return got;
}

} // namespace

TEST(XpuVulkanRungTallyTests, aDeniedConfigCountsEachLaunchOnThePortableRung) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_DENY", "coop-int8", 1);
    std::string err;
    const int64_t got = runTally(err);
    unsetenv("CAJETA_XPU_DENY");
    if (got == -2 && err.find("subgroups of") != std::string::npos) GTEST_SKIP() << "the portable tile is refused here";
    EXPECT_EQ(got, 2) << err;
}

TEST(XpuVulkanRungTallyTests, aNativeLaunchCountsNoRung) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    std::string err;
    const int64_t got = runTally(err);
    if (err.find("[xpu-rung]") != std::string::npos) GTEST_SKIP() << "this device lists no 16x16x16 int8 config";
    EXPECT_EQ(got, 0) << err;
}
