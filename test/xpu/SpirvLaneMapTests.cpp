// The probed native map (gpu-kernel-parity spec 4.3, 4.4): per-element access in registers where
// the device-open probe finds the staged view, through workgroup memory where it is denied.
#include <gtest/gtest.h>

#include "XpuDeviceTestUtil.h"
#include "../jit/JitTestHelper.h"
#include "../PortableEnv.h"

#include <cstdint>
#include <cstdlib>
#include <string>

namespace {

// yi = 1 + (A x B)[r][c] * sc[c] through TileOps.scaledAccumI32; yf = 0.5 + 16 r + c through
// get/set/row/col. Returns -1 when every cell is right, else wrong cells * 1000 + the first.
const char* kSource = R"CJ(
package test;
import cajeta.xpu.Barrier;
import cajeta.xpu.CooperativeMatrix;
import cajeta.xpu.Device;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Shared;
import cajeta.xpu.TileOps;
public class LM {
    @Kernel @Occupancy(maxThreads = 32)
    public static void k(KernelBuffer<int32> yi, KernelBuffer<float32> yf, KernelBuffer<int8> a,
                         KernelBuffer<int8> b, KernelBuffer<int32> sc) {
        Shared<int32> cs = shared int32[16];
        uint32 t = KernelThread.x();
        if (t < 16) { cs[t] = sc[(int64) t]; }
        Barrier.workgroup();
        CooperativeMatrix<int8,16,16,0> ma;
        CooperativeMatrix<int8,16,16,1> mb;
        CooperativeMatrix<int32,16,16,2> mc;
        CooperativeMatrix<int32,16,16,2> iacc;
        CooperativeMatrix<float32,16,16,2> f;
        ma.load(a, 0, 0, 16);
        mb.load(b, 0, 0, 16);
        mc.splat(0);
        mc.mma(ma, mb);
        iacc.splat(1);
        TileOps.scaledAccumI32(mc, iacc, cs, 0, 1);
        iacc.store(yi, 0, 0, 16);
        f.splat(0.5f);
        uint32 n = f.elements();
        for (uint32 i = 0; i < n; i = i + 1) {
            f.set(i, f.get(i) + (float32) (f.row(i) * 16 + f.col(i)));
        }
        f.store(yf, 0, 0, 16);
    }
    public static int32 laneMap() { return Device.vulkanLaneMap(); }
    public static int32 driverId() { return Device.vulkanDriverId(); }
    public static int32 run() {
        int8[] ha = heap int8[256];
        int8[] hb = heap int8[256];
        int32[] hs = heap int32[16];
        for (int32 i = 0; i < 256; i = i + 1) {
            ha[i] = (int8) ((i * 7) % 23 - 11);
            hb[i] = (int8) ((i * 5) % 19 - 9);
        }
        for (int32 c = 0; c < 16; c = c + 1) { hs[c] = c * 3 - 20; }
        KernelBuffer<int8> a = heap KernelBuffer<int8>(256);
        KernelBuffer<int8> b = heap KernelBuffer<int8>(256);
        KernelBuffer<int32> sc = heap KernelBuffer<int32>(16);
        KernelBuffer<int32> yi = heap KernelBuffer<int32>(256);
        KernelBuffer<float32> yf = heap KernelBuffer<float32>(256);
        a.upload(ha);
        b.upload(hb);
        sc.upload(hs);
        KernelStream s #= KernelStream.current();
        k.launch(s, grid: [1], block: [32])(yi, yf, a, b, sc);
        s.sync();
        int32[] gi = heap int32[256];
        float32[] gf = heap float32[256];
        yi.download(gi);
        yf.download(gf);
        int32 bad = 0;
        int32 first = -1;
        for (int32 r = 0; r < 16; r = r + 1) {
            for (int32 c = 0; c < 16; c = c + 1) {
                int32 dot = 0;
                for (int32 j = 0; j < 16; j = j + 1) { dot = dot + (int32) ha[r * 16 + j] * (int32) hb[j * 16 + c]; }
                boolean ok = gi[r * 16 + c] == 1 + dot * hs[c] && gf[r * 16 + c] == 0.5f + (float32) (r * 16 + c);
                if (!ok) { if (first < 0) { first = r * 16 + c; } bad = bad + 1; }
            }
        }
        if (bad == 0) { return -1; }
        return bad * 1000 + first;
    }
}
)CJ";

// 60000 B of its own shared memory plus 8192 B of float32 staging (8 subgroups): over RADV's
// 65536 staged, under it on the register path. Returns -3 when refused, -1 right, else as above.
const char* kBigSource = R"CJ(
package test;
import cajeta.xpu.Barrier;
import cajeta.xpu.CooperativeMatrix;
import cajeta.xpu.Device;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Shared;
import cajeta.xpu.TargetDescriptor;
public class LB {
    @Kernel @Occupancy(maxThreads = 256)
    public static void big(KernelBuffer<float32> y) {
        Shared<float32> pad = shared float32[15000];
        uint32 t = KernelThread.x();
        pad[t] = (float32) t;
        Barrier.workgroup();
        CooperativeMatrix<float32,16,16,2> f;
        f.splat(1.0f);
        uint32 n = f.elements();
        for (uint32 i = 0; i < n; i = i + 1) { f.set(i, f.get(i) + pad[f.row(i) * 16 + f.col(i)]); }
        f.store(y, (t / 32) * 256, 0, 16);
    }
    public static int32 laneMap() { return Device.vulkanLaneMap(); }
    public static int64 limit() { return TargetDescriptor.ldsBytesPerBlock(); }
    public static int32 run() {
        if (!Device.kernelUsable("" + big.registeredName())) { return -3; }
        KernelBuffer<float32> y = heap KernelBuffer<float32>(2048);
        KernelStream s #= KernelStream.current();
        big.launch(s, grid: [1], block: [256])(y);
        s.sync();
        float32[] g = heap float32[2048];
        y.download(g);
        int32 bad = 0;
        int32 first = -1;
        for (int32 i = 0; i < 2048; i = i + 1) {
            if (g[i] != 1.0f + (float32) (i % 256)) { if (first < 0) { first = i; } bad = bad + 1; }
        }
        if (bad == 0) { return -1; }
        return bad * 1000 + first;
    }
}
)CJ";

struct Big { int32_t got; int32_t laneMap; int64_t limit; };

Big runBig() {
    cajeta_test::CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Spirv};
    auto jit = cajeta_test::CajetaJit::compile(kBigSource, "test.LB", o);
    EXPECT_NE(jit, nullptr);
    if (!jit) return {-9, 0, 0};
    auto run = jit->lookup<int32_t (*)()>("run");
    auto laneMap = jit->lookup<int32_t (*)()>("laneMap");
    auto limit = jit->lookup<int64_t (*)()>("limit");
    EXPECT_TRUE(run && laneMap && limit);
    if (!run || !laneMap || !limit) return {-9, 0, 0};
    const int32_t got = run();
    return {got, laneMap(), limit()};
}

struct Result { int32_t laneMap; int32_t cells; int32_t driverId; };

Result runLaneMapKernel() {
    cajeta_test::CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Spirv};
    auto jit = cajeta_test::CajetaJit::compile(kSource, "test.LM", o);
    EXPECT_NE(jit, nullptr);
    if (!jit) return {-9, -9, 0};
    auto run = jit->lookup<int32_t (*)()>("run");
    auto laneMap = jit->lookup<int32_t (*)()>("laneMap");
    auto driverId = jit->lookup<int32_t (*)()>("driverId");
    EXPECT_TRUE(run && laneMap && driverId);
    if (!run || !laneMap || !driverId) return {-9, -9, 0};
    const int32_t cells = run();
    return {laneMap(), cells, driverId()};
}

}  // namespace

// 5.1.1: on RADV the probe finds the staged view for the float32 and int32 accumulators, and a
// kernel on the register path gives the staged path's cells.
TEST(SpirvLaneMapTests, theProbeFindsTheMapOnRadvAndTheRegisterPathGivesTheStagedCells) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    const Result r = runLaneMapKernel();
    EXPECT_EQ(r.cells, -1) << "wrong cells * 1000 + the first";
    if (r.driverId == 3) EXPECT_EQ(r.laneMap & 3, 3) << "lane map " << r.laneMap;
}

// 5.1.2: with the probe's answer forced to unknown the runtime reports no map, and the same
// kernel stages through workgroup memory to the same cells.
TEST(SpirvLaneMapDeniedTests, aDeniedMapReportsNoneAndTheStagedPathGivesTheSameCells) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_DENY", "lane-map", 1);
    const Result r = runLaneMapKernel();
    unsetenv("CAJETA_XPU_DENY");
    EXPECT_EQ(r.laneMap, 0);
    EXPECT_EQ(r.cells, -1) << "wrong cells * 1000 + the first";
}

// The staging a probed map drops is not counted against the device's shared memory.
TEST(SpirvLaneMapTests, aKernelThatFitsOnlyWithoutItsStagingRunsWhereTheMapHolds) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    const Big b = runBig();
    if ((b.laneMap & 1) == 0 || b.limit < 60000 || b.limit >= 68192)
        GTEST_SKIP() << "needs the float32 map and a limit between the two sizes (" << b.limit << ")";
    EXPECT_EQ(b.got, -1) << "-3 refused, else wrong cells * 1000 + the first";
}

// Denied, the same kernel counts its staging and is refused by name.
TEST(SpirvLaneMapDeniedTests, aKernelThatFitsOnlyWithoutItsStagingIsRefusedWhereTheMapIsDenied) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_DENY", "lane-map", 1);
    const Big b = runBig();
    unsetenv("CAJETA_XPU_DENY");
    if (b.limit < 60000 || b.limit >= 68192)
        GTEST_SKIP() << "needs a limit between the two sizes (" << b.limit << ")";
    EXPECT_EQ(b.laneMap, 0);
    EXPECT_EQ(b.got, -3);
}
