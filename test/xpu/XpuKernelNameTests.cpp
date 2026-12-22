// kernel-patterns plan 9a.2.2.4.8: a kernel's registered name fits the runtime's name tables. A
// name past the limit is its head and a hash of the whole name, so two long names stay distinct.
#include "gtest/gtest.h"

#include <string>

#include "../jit/JitTestHelper.h"
#include "XpuDeviceTestUtil.h"
#include "cajeta/xpu/XpuTarget.h"
#include "cajeta/xpu/core/KernelManifest.h"

using cajeta_test::CajetaJit;
using cajeta::xpu::registryNameOf;

namespace {

const std::string kLong(260, 'a');

std::string source() {
    return std::string(R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
public final class ONE {
    public ONE() { return; }
    @Device
    public static float32 apply(float32 v) { return v * 2.0f; }
}
public final class TWO {
    public TWO() { return; }
    @Device
    public static float32 apply(float32 v) { return v * 3.0f; }
}
public final class Items<F> {
    public Items() { return; }

    @Kernel
    public static void run(KernelBuffer<float32> y, uint32 n, F p) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) { y[(int64) i] = p.apply((float32) i); }
    }

    public float32 at(F p, int32 k) {
        KernelBuffer<float32> y = heap KernelBuffer<float32>((uint64) 8L);
        KernelStream s #= KernelStream.current();
        run.launch(s, grid: [1], block: [8])(y, (uint32) 8, p);
        s.sync();
        float32[] got = heap float32[8L];
        y.download(got);
        return got[k];
    }
}
public class M {
    public static int64 run() {
        Items<ONE> a #= heap Items<ONE>();
        Items<TWO> b #= heap Items<TWO>();
        ONE t #= heap ONE();
        TWO u #= heap TWO();
        float32 x = a.at(t, 3);
        float32 y = b.at(u, 3);
        return (int64) x * 100L + (int64) y;
    }
}
)CJ");
}

std::string named(std::string src, const std::string& from, const std::string& to) {
    for (std::size_t at = src.find(from); at != std::string::npos; at = src.find(from, at + to.size()))
        src.replace(at, from.size(), to);
    return src;
}

// Two kernels whose names differ only past character 260 each run their own piece: 3 * 2 and 3 * 3.
void longNamesRunOn(cajeta::xpu::Backend be) {
    std::string src = named(named(source(), "ONE", "P" + kLong + "One"), "TWO", "P" + kLong + "Two");
    CajetaJit::Options o;
    o.xpuBackends = {be};
    testing::internal::CaptureStderr();
    auto jit = CajetaJit::compile(src, "test.M", o);
    int64_t got = -1;
    if (jit) {
        if (auto fn = jit->lookup<int64_t (*)()>("run")) got = fn();
    }
    std::string err = testing::internal::GetCapturedStderr();
    ASSERT_TRUE(jit) << err;
    EXPECT_EQ(got, 6LL * 100LL + 9LL) << err;
}

} // namespace

TEST(XpuKernelName, aShortNameIsKept) {
    EXPECT_EQ(registryNameOf("pkg.Tile<4>.fill"), "Tile_4_fill");
    EXPECT_EQ(registryNameOf("pkg.Plain.fill"), "fill");
}

TEST(XpuKernelName, aLongNameIsItsHeadAndAHash) {
    const std::string qualified = "pkg.Items<pkg.P" + kLong + "One>.run";
    const std::string full = "Items_pkg_P" + kLong + "One_run";
    const std::string name = registryNameOf(qualified);
    EXPECT_LE(name.size(), 218u);
    EXPECT_EQ(name.substr(0, 200), full.substr(0, 200));
    EXPECT_EQ(name, registryNameOf(qualified));
    EXPECT_NE(name, registryNameOf("pkg.Items<pkg.P" + kLong + "Two>.run"));
}

TEST(XpuKernelName, aNameAtTheLimitIsKept) {
    const std::string arg(218 - std::string("Items__run").size(), 'b');
    EXPECT_EQ(registryNameOf("pkg.Items<" + arg + ">.run"), "Items_" + arg + "_run");
}

TEST(XpuKernelName, twoLongNamesRunTheirOwnKernelsOnCpu) {
    longNamesRunOn(cajeta::xpu::Backend::Cpu);
}

TEST(XpuKernelName, twoLongNamesRunTheirOwnKernelsOnAmdgpu) {
    if (!cajeta::xpu::test::hipAvailable()) GTEST_SKIP() << "no HIP device";
    longNamesRunOn(cajeta::xpu::Backend::Amdgpu);
}

TEST(XpuKernelName, twoLongNamesRunTheirOwnKernelsOnVulkan) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    longNamesRunOn(cajeta::xpu::Backend::Spirv);
}
