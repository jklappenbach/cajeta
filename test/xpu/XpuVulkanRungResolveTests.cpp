// gpu-kernel-parity 14.2.1: each Vulkan kernel's rung is resolved once when the device opens, and Device and the
// manifest name it before the kernel ever launches.
#include <gtest/gtest.h>

#include "XpuDeviceTestUtil.h"
#include "../jit/JitTestHelper.h"
#include "../PortableEnv.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <sys/stat.h>

namespace {

const char* kSource = R"CJ(
package test;
import cajeta.xpu.Barrier;
import cajeta.xpu.CooperativeMatrix;
import cajeta.xpu.Device;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelManifest;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Shared;
import cajeta.xpu.XpuLaunchException;
public class R {
    @Kernel @Occupancy(maxThreads = 32)
    public static void resolveS8(KernelBuffer<int32> y, KernelBuffer<int8> a, KernelBuffer<int8> b) {
        CooperativeMatrix<int8,16,16,0> ta;
        CooperativeMatrix<int8,16,16,1> tb;
        CooperativeMatrix<int32,16,16,2> acc;
        ta.load(a, 0, 0, 16);
        tb.load(b, 0, 0, 16);
        acc.splat(0);
        acc.mma(ta, tb);
        acc.store(y, 0, 0, 16);
    }
    @Kernel @Occupancy(maxThreads = 64)
    public static void plainF64(KernelBuffer<float64> y, KernelBuffer<float64> x) {
        uint32 t = KernelThread.x();
        y[t] = x[t] * 2.0;
    }
    @Kernel @Float64Pairs @Occupancy(maxThreads = 64)
    public static void pairsF64(KernelBuffer<float64> y, KernelBuffer<float64> x) {
        uint32 t = KernelThread.x();
        y[t] = x[t] * 2.0;
    }
    @Kernel
    public static void waveEpi(KernelBuffer<float32> rowIn, KernelBuffer<float32> out) {
        Shared<float32> rowF = shared float32[16];
        uint32 lane = KernelThread.x();
        if (lane < 16) { rowF[lane] = rowIn[lane]; }
        Barrier.workgroup();
        CooperativeMatrix<float32,16,16,2> facc;
        facc.splat(0.0f);
        facc.rank1Accum(rowF, rowF);
        facc.store(out, 0, 0, 16);
    }
    @Kernel @Wave(width = 32) @Occupancy(maxThreads = 32)
    public static void waveS8(KernelBuffer<int32> y, KernelBuffer<int8> a, KernelBuffer<int8> b) {
        CooperativeMatrix<int8,16,16,0> ta;
        CooperativeMatrix<int8,16,16,1> tb;
        CooperativeMatrix<int32,16,16,2> acc;
        ta.load(a, 0, 0, 16);
        tb.load(b, 0, 0, 16);
        acc.splat(0);
        acc.mma(ta, tb);
        acc.store(y, 0, 0, 16);
    }
    // Prints waveS8's rung, launches it, and prints whether the launch was refused.
    public static int64 declaredWaveRung() {
        String r #= Device.kernelRung("waveS8");
        KernelBuffer<int8> a = heap KernelBuffer<int8>(256);
        KernelBuffer<int8> b = heap KernelBuffer<int8>(256);
        KernelBuffer<int32> y = heap KernelBuffer<int32>(256);
        KernelStream s #= KernelStream.current();
        String how = "ran";
        try {
            waveS8.launch(s, grid: [1], block: [32])(y, a, b);
            s.sync();
        } catch (XpuLaunchException ex) {
            how = "refused";
        }
        System.stderr.println("got=" + r + "|" + how);
        return 0;
    }
    public static int64 waveRung() {
        System.stderr.println("got=" + Device.kernelRung("waveEpi"));
        return 0;
    }
    // Prints each kernel's rung, then the manifest's, then the launches counted; nothing launches.
    public static int64 rungs() {
        String a #= Device.kernelRung("resolveS8");
        String b #= Device.kernelRung("plainF64");
        String c #= Device.kernelRung("pairsF64");
        KernelManifest m = KernelManifest.of("resolveS8");
        String d = "no-manifest";
        if (m != null) { d #= m.rung(); }
        int64 n = Device.kernelLaunchCount("resolveS8") + Device.rungLaunches("resolveS8", "$pt");
        System.stderr.println("got=" + a + "|" + b + "|" + c + "|" + d + "|" + n);
        return 0;
    }
    public static int64 bases() {
        System.stderr.println("got=" + Device.variantBase("pairsF64$f2") + "|" + Device.variantBase("resolveS8$pt")
            + "|" + Device.variantBase("resolveS8$q9"));
        return 0;
    }
}
)CJ";

// Compiles and runs `entry`; the text it printed after "got=", with the compile's and the run's stderr in `err`.
std::string runEntry(const char* entry, std::string& err) {
    cajeta_test::CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Spirv};
    testing::internal::CaptureStderr();
    auto jit = cajeta_test::CajetaJit::compile(kSource, "test.R", o);
    if (!jit) { err = testing::internal::GetCapturedStderr(); return "compile failed"; }
    auto run = jit->lookup<int64_t (*)()>(entry);
    if (!run) { err = testing::internal::GetCapturedStderr(); return "lookup failed"; }
    run();
    err = testing::internal::GetCapturedStderr();
    const size_t at = err.find("got=");
    if (at == std::string::npos) return "nothing printed";
    const size_t end = err.find('\n', at);
    return err.substr(at + 4, end == std::string::npos ? std::string::npos : end - at - 4);
}

} // namespace

TEST(XpuVulkanRungResolveTests, aDeniedCapabilityNamesEachRungBeforeAnyLaunch) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_DENY", "coop-int8,float64", 1);
    std::string err;
    const std::string got = runEntry("rungs", err);
    unsetenv("CAJETA_XPU_DENY");
    EXPECT_EQ(got, "$pt|refused|$f2|$pt|0") << err;
}

TEST(XpuVulkanRungResolveTests, aCapableDeviceNamesTheKernelNative) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    std::string err;
    const std::string got = runEntry("rungs", err);
    if (got.rfind("native|", 0) != 0) GTEST_SKIP() << "this device lacks the int8 config: " << got;
    EXPECT_EQ(got, "native|native|native|native|0") << err;
}

TEST(XpuVulkanRungResolveTests, theF2SuffixNamesItsBase) {
    std::string err;
    EXPECT_EQ(runEntry("bases", err), "pairsF64|resolveS8|") << err;
}

TEST(XpuVulkanRungResolveTests, aNarrowDeviceNamesTheVirtualWaveItLaunches) {
    const char* lvp = "/usr/share/vulkan/icd.d/lvp_icd.json";
    struct stat st;
    if (stat(lvp, &st) != 0) GTEST_SKIP() << "no llvmpipe ICD";
    setenv("VK_ICD_FILENAMES", lvp, 1);
    if (!cajeta::xpu::test::vulkanAvailable()) {
        unsetenv("VK_ICD_FILENAMES");
        GTEST_SKIP() << "llvmpipe did not open";
    }
    setenv("CAJETA_XPU_DENY", "coopmatrix", 1);
    std::string err;
    const std::string got = runEntry("waveRung", err);
    unsetenv("CAJETA_XPU_DENY");
    unsetenv("VK_ICD_FILENAMES");
    EXPECT_EQ(got, "$v8") << err;
}

TEST(XpuVulkanRungResolveTests, aDeclaredWaveTheDeviceCannotRunIsReportedRefused) {
    const char* lvp = "/usr/share/vulkan/icd.d/lvp_icd.json";
    struct stat st;
    if (stat(lvp, &st) != 0) GTEST_SKIP() << "no llvmpipe ICD";
    setenv("VK_ICD_FILENAMES", lvp, 1);
    if (!cajeta::xpu::test::vulkanAvailable()) {
        unsetenv("VK_ICD_FILENAMES");
        GTEST_SKIP() << "llvmpipe did not open";
    }
    setenv("CAJETA_XPU_DENY", "coopmatrix", 1);
    setenv("CAJETA_XPU_VK_VIRTUAL", "0", 1);
    std::string err;
    const std::string got = runEntry("declaredWaveRung", err);
    unsetenv("CAJETA_XPU_VK_VIRTUAL");
    unsetenv("CAJETA_XPU_DENY");
    unsetenv("VK_ICD_FILENAMES");
    EXPECT_EQ(got, "refused|refused") << err;
    EXPECT_EQ(err.find("[xpu-rung] waveS8 runs on"), std::string::npos) << err;
}
