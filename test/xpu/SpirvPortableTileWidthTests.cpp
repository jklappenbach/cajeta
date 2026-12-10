// gpu-kernel-parity 14.2.4: the "$pt" tile is laid out over the width the device runs (8, 16 or 32 lanes, or 32-lane
// segments of a wider subgroup), set at pipeline build; only the first segment of each 32-thread wave owns cells.
#include <gtest/gtest.h>

#include "XpuDeviceTestUtil.h"
#include "../jit/JitTestHelper.h"
#include "../PortableEnv.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <sys/stat.h>

namespace {

// Seven kernels, one bit each: a wrong cell sets bit k, a refused launch sets bit 16 + k.
const char* kSource = R"CJ(
package test;
import cajeta.xpu.Barrier;
import cajeta.xpu.CooperativeMatrix;
import cajeta.xpu.Device;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Shared;
import cajeta.xpu.WaveVector;
import cajeta.xpu.XpuLaunchException;
public class W {
    static int32 lastVirtual;
    @Kernel
    public static void wBf16(KernelBuffer<float32> c, KernelBuffer<bfloat16> a, KernelBuffer<bfloat16> b) {
        CooperativeMatrix<bfloat16,16,16,0> ma;
        CooperativeMatrix<bfloat16,16,16,1> mb;
        CooperativeMatrix<float32,16,16,2> mc;
        ma.load(a, 0, 0, 16);
        mb.load(b, 0, 0, 16);
        mc.splat(0.0f);
        mc.mma(ma, mb);
        mc.store(c, 0, 0, 16);
    }
    @Kernel
    public static void wS8(KernelBuffer<int32> c, KernelBuffer<int8> a, KernelBuffer<int8> b) {
        CooperativeMatrix<int8,16,16,0> ma;
        CooperativeMatrix<int8,16,16,1> mb;
        CooperativeMatrix<int32,16,16,2> mc;
        ma.load(a, 0, 0, 16);
        mb.load(b, 0, 0, 16);
        mc.splat(0);
        mc.mma(ma, mb);
        mc.store(c, 0, 0, 16);
    }
    @Kernel
    public static void wLs(KernelBuffer<float32> y, KernelBuffer<float32> x) {
        CooperativeMatrix<float32,16,16,2> acc;
        acc.load(x, 0, 0, 16);
        acc.store(y, 0, 0, 16);
    }
    @Kernel
    public static void wEpi(KernelBuffer<float32> rowIn, KernelBuffer<float32> colIn, KernelBuffer<float32> out) {
        Shared<float32> rowF = shared float32[16];
        Shared<float32> colF = shared float32[16];
        uint32 lane = KernelThread.x();
        if (lane < 16) {
            rowF[lane] = rowIn[lane];
            colF[lane] = colIn[lane];
        }
        Barrier.workgroup();
        CooperativeMatrix<float32,16,16,2> acc;
        acc.splat(2.0f);
        CooperativeMatrix<float32,16,16,2> facc;
        facc.splat(0.0f);
        acc.scaledAccumInto(facc, rowF, colF);
        facc.store(out, 0, 0, 16);
    }
    @Kernel
    public static void wRmw(KernelBuffer<float32> y, KernelBuffer<float32> x) {
        CooperativeMatrix<float32,16,16,2> acc;
        acc.load(x, 0, 0, 16);
        int32 n = acc.elements();
        for (int32 i = 0; i < n; i = i + 1) {
            int64 at = (int64) (acc.row(i) * 16 + acc.col(i));
            y[at] = y[at] + acc.get(i);
        }
    }
    @Kernel
    public static void wOfLane(KernelBuffer<float32> rowIn, KernelBuffer<float32> colIn, KernelBuffer<float32> out) {
        Shared<float32> rowF = shared float32[16];
        uint32 lane = KernelThread.x();
        if (lane < 16) { rowF[lane] = rowIn[lane]; }
        Barrier.workgroup();
        float32 cv = colIn[(int64) (lane & 15)];
        CooperativeMatrix<float32,16,16,2> facc;
        facc.splat(0.0f);
        facc.rank1Accum(rowF, WaveVector.ofLane(cv));
        facc.store(out, 0, 0, 16);
    }
    @Kernel
    public static void wWords(KernelBuffer<int32> c, KernelBuffer<int8> a) {
        uint32 col = KernelThread.x() % 16;
        int32 w0 = 0; int32 w1 = 0; int32 w2 = 0; int32 w3 = 0;
        for (int32 k = 0; k < 16; k = k + 1) {
            int32 v = ((3 * k + (int32) col) % 5 - 2) & 255;
            int32 sh = (k % 4) * 8;
            if (k < 4) { w0 = w0 | (v << sh); }
            else if (k < 8) { w1 = w1 | (v << sh); }
            else if (k < 12) { w2 = w2 | (v << sh); }
            else { w3 = w3 | (v << sh); }
        }
        CooperativeMatrix<int8,16,16,0> ma;
        ma.load(a, 0, 0, 16);
        CooperativeMatrix<int8,16,16,1> mb;
        mb.fromWords(w0, w1, w2, w3);
        CooperativeMatrix<int32,16,16,2> mc;
        mc.splat(0);
        mc.mma(ma, mb);
        mc.store(c, 0, 0, 16);
    }
    @Kernel
    public static void wStage(KernelBuffer<float32> y, KernelBuffer<float32> x) {
        Shared<float32> fs = shared float32[512];
        CooperativeMatrix<float32,16,16,2> acc;
        acc.load(x, 0, 0, 16);
        CooperativeMatrix<float32,16,16,2> acc2;
        acc2.load(x, 256, 0, 16);
        uint32 wl = KernelThread.x() & 31;
        uint32 fo = (KernelThread.x() / 32) * 256;
        acc.store(fs, fo, 0, 16);
        for (uint32 q = 0; q < 8; q = q + 1) {
            int64 el = (int64) (wl + 32 * q);
            y[el] = fs[(int64) fo + el];
        }
        acc2.store(fs, fo, 0, 16);
        for (uint32 q = 0; q < 8; q = q + 1) {
            int64 el = (int64) (wl + 32 * q);
            y[el + 256] = fs[(int64) fo + el];
        }
    }
    // -2 refused, else the cells read back from two tiles staged in turn through one Shared buffer that are wrong;
    // `wide` launches two waves a block instead of one.
    public static int64 runStage(boolean wide) {
        float32[] hx = heap float32[512];
        float32[] hy = heap float32[512];
        for (int32 i = 0; i < 512; i = i + 1) { hx[i] = (float32) i * 0.5f - 7.0f; hy[i] = 1.0f; }
        KernelBuffer<float32> x = heap KernelBuffer<float32>(512);
        KernelBuffer<float32> y = heap KernelBuffer<float32>(512);
        x.upload(hx);
        y.upload(hy);
        KernelStream s #= KernelStream.current();
        try {
            if (wide) { wStage.launch(s, grid: [1], block: [64])(y, x); }
            else { wStage.launch(s, grid: [1], block: [32])(y, x); }
            W.lastVirtual = Device.lastLaunchVirtualSubgroup();
            s.sync();
        } catch (XpuLaunchException e) {
            return -2;
        }
        y.download(hy);
        int64 bad = 0;
        for (int32 i = 0; i < 512; i = i + 1) { if (hy[i] != hx[i]) { bad = bad + 1; } }
        return bad;
    }
    @Kernel
    public static void wFromShared(KernelBuffer<float32> y, KernelBuffer<float32> x) {
        Shared<float32> sa = shared float32[256];
        uint32 t = KernelThread.x();
        for (uint32 i = t; i < 256; i = i + 64) { sa[(int64) i] = x[(int64) i]; }
        Barrier.workgroup();
        CooperativeMatrix<float32,16,16,2> acc;
        acc.load(sa, 0, 0, 16);
        acc.store(y, 0, 0, 16);
    }
    // -2 refused, else the cells of a tile loaded from Shared in a two-wave block that are wrong.
    public static int64 runFromShared() {
        float32[] hx = heap float32[256];
        float32[] hy = heap float32[256];
        for (int32 i = 0; i < 256; i = i + 1) { hx[i] = (float32) i * 0.25f - 3.0f; hy[i] = 1.0f; }
        KernelBuffer<float32> x = heap KernelBuffer<float32>(256);
        KernelBuffer<float32> y = heap KernelBuffer<float32>(256);
        x.upload(hx);
        y.upload(hy);
        KernelStream s #= KernelStream.current();
        try {
            wFromShared.launch(s, grid: [1], block: [64])(y, x);
            s.sync();
        } catch (XpuLaunchException e) {
            return -2;
        }
        y.download(hy);
        int64 bad = 0;
        for (int32 i = 0; i < 256; i = i + 1) { if (hy[i] != hx[i]) { bad = bad + 1; } }
        return bad;
    }
    public static int64 runStageOne() { return W.runStage(false); }
    public static int64 runStageTwo() { return W.runStage(true); }
    public static int32 stageVirtual() { return W.lastVirtual; }
    static int32 av(int32 i, int32 k) { return (i + 2 * k) % 7 - 3; }
    static int32 bv(int32 k, int32 j) { return (3 * k + j) % 5 - 2; }
    static int32 dot(int32 i, int32 j) {
        int32 s = 0;
        for (int32 k = 0; k < 16; k = k + 1) { s = s + W.av(i, k) * W.bv(k, j); }
        return s;
    }
    public static int64 run() {
        bfloat16[] ha = heap bfloat16[256];
        bfloat16[] hb = heap bfloat16[256];
        int8[] sa = heap int8[256];
        int8[] sb = heap int8[256];
        float32[] hx = heap float32[256];
        float32[] hf = heap float32[256];
        int32[] hi = heap int32[256];
        float32[] hr = heap float32[16];
        for (int32 i = 0; i < 16; i = i + 1) {
            hr[i] = 1.0f + (float32) i;
            for (int32 k = 0; k < 16; k = k + 1) {
                ha[i * 16 + k] = (bfloat16) (float32) W.av(i, k);
                hb[i * 16 + k] = (bfloat16) (float32) W.bv(i, k);
                sa[i * 16 + k] = (int8) W.av(i, k);
                sb[i * 16 + k] = (int8) W.bv(i, k);
                hx[i * 16 + k] = (float32) (i * 16 + k) * 0.5f - 7.0f;
            }
        }
        KernelBuffer<bfloat16> a16 = heap KernelBuffer<bfloat16>(256);
        KernelBuffer<bfloat16> b16 = heap KernelBuffer<bfloat16>(256);
        KernelBuffer<int8> a8 = heap KernelBuffer<int8>(256);
        KernelBuffer<int8> b8 = heap KernelBuffer<int8>(256);
        KernelBuffer<float32> x = heap KernelBuffer<float32>(256);
        KernelBuffer<float32> yf = heap KernelBuffer<float32>(256);
        KernelBuffer<int32> yi = heap KernelBuffer<int32>(256);
        KernelBuffer<float32> rv = heap KernelBuffer<float32>(16);
        a16.upload(ha);
        b16.upload(hb);
        a8.upload(sa);
        b8.upload(sb);
        x.upload(hx);
        rv.upload(hr);
        KernelStream s #= KernelStream.current();
        int64 mask = 0;
        for (int32 kern = 0; kern < 7; kern = kern + 1) {
            for (int32 z = 0; z < 256; z = z + 1) { hf[z] = 1.0f; hi[z] = -777; }
            yf.upload(hf);
            yi.upload(hi);
            boolean refused = false;
            try {
                if (kern == 0) { wBf16.launch(s, grid: [1], block: [32])(yf, a16, b16); }
                else if (kern == 1) { wS8.launch(s, grid: [1], block: [32])(yi, a8, b8); }
                else if (kern == 2) { wLs.launch(s, grid: [1], block: [32])(yf, x); }
                else if (kern == 3) { wEpi.launch(s, grid: [1], block: [32])(rv, rv, yf); }
                else if (kern == 4) { wRmw.launch(s, grid: [1], block: [32])(yf, x); }
                else if (kern == 5) { wOfLane.launch(s, grid: [1], block: [32])(rv, rv, yf); }
                else { wWords.launch(s, grid: [1], block: [32])(yi, a8); }
                s.sync();
            } catch (XpuLaunchException e) {
                refused = true;
            }
            if (refused) {
                mask = mask + (1L << (16 + kern));
            } else {
                yf.download(hf);
                yi.download(hi);
                int32 bad = 0;
                for (int32 r = 0; r < 16; r = r + 1) {
                    for (int32 c = 0; c < 16; c = c + 1) {
                        int32 at = r * 16 + c;
                        float32 rc = (1.0f + (float32) r) * (1.0f + (float32) c);
                        if (kern == 0 && hf[at] != (float32) W.dot(r, c)) { bad = bad + 1; }
                        if ((kern == 1 || kern == 6) && hi[at] != W.dot(r, c)) { bad = bad + 1; }
                        if (kern == 2 && hf[at] != hx[at]) { bad = bad + 1; }
                        if (kern == 3 && hf[at] != 2.0f * rc) { bad = bad + 1; }
                        if (kern == 4 && hf[at] != hx[at] + 1.0f) { bad = bad + 1; }
                        if (kern == 5 && hf[at] != rc) { bad = bad + 1; }
                    }
                }
                if (bad > 0) { mask = mask + (1L << kern); }
            }
        }
        return mask;
    }
}
)CJ";

constexpr int64_t kOfLane = 5, kWords = 6;

// Runs every kernel under the deny that sends tiles to "$pt"; the wrong and refused bits, with stderr in `err`.
int64_t runAll(std::string& err) {
    setenv("CAJETA_XPU_DENY", "coopmatrix", 1);
    cajeta_test::CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Spirv};
    testing::internal::CaptureStderr();
    int64_t got = -1;
    auto jit = cajeta_test::CajetaJit::compile(kSource, "test.W", o);
    if (jit) {
        auto run = jit->lookup<int64_t (*)()>("run");
        if (run) got = run();
    }
    err = testing::internal::GetCapturedStderr();
    unsetenv("CAJETA_XPU_DENY");
    return got;
}

int64_t refusedBit(int64_t k) { return int64_t(1) << (16 + k); }

// runStageOne or runStageTwo under the deny: -2 refused, else the cells read back wrong; the subgroup width the
// launch ran a virtual wave over (0 native) in `*virt`.
int64_t runStage(const char* entry, std::string& err, int32_t* virt = nullptr) {
    setenv("CAJETA_XPU_DENY", "coopmatrix", 1);
    cajeta_test::CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Spirv};
    testing::internal::CaptureStderr();
    int64_t got = -1;
    auto jit = cajeta_test::CajetaJit::compile(kSource, "test.W", o);
    if (jit) {
        auto run = jit->lookup<int64_t (*)()>(entry);
        if (run) got = run();
        auto v = jit->lookup<int32_t (*)()>("stageVirtual");
        if (virt && v) *virt = v();
    }
    err = testing::internal::GetCapturedStderr();
    unsetenv("CAJETA_XPU_DENY");
    return got;
}

void clearForces() {
    unsetenv("CAJETA_XPU_VK_PT_LAYOUT");
    unsetenv("CAJETA_XPU_VK_PT_SUBGROUP");
}

} // namespace

TEST(SpirvPortableTileWidthTests, thirtyTwoLanesRunEveryKernel) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    std::string err;
    EXPECT_EQ(runAll(err), 0) << err;
}

TEST(SpirvPortableTileWidthTests, sixteenLanesRunEveryKernel) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_VK_PT_LAYOUT", "16", 1);
    std::string err;
    const int64_t got = runAll(err);
    clearForces();
    EXPECT_EQ(got, 0) << err;
    EXPECT_NE(err.find("over 16 lanes"), std::string::npos) << err;
}

TEST(SpirvPortableTileWidthTests, eightLanesRefuseOnlyTheVerbsThatNeedSixteen) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_VK_PT_LAYOUT", "8", 1);
    std::string err;
    const int64_t got = runAll(err);
    clearForces();
    EXPECT_EQ(got, refusedBit(kOfLane) | refusedBit(kWords)) << err;
    EXPECT_NE(err.find("over 8 lanes"), std::string::npos) << err;
}

TEST(SpirvPortableTileWidthTests, aWideSubgroupRunsThirtyTwoLaneSegments) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_VK_PT_SUBGROUP", "64", 1);
    std::string err;
    const int64_t got = runAll(err);
    clearForces();
    if (err.find("cannot pin 64") != std::string::npos) GTEST_SKIP() << "this device cannot pin 64-lane subgroups";
    EXPECT_EQ(got, 0) << err;
    EXPECT_NE(err.find("over 32 lanes of 64-lane subgroups"), std::string::npos) << err;
}

TEST(SpirvPortableTileWidthTests, llvmpipeRunsItAtEightLanes) {
    const char* lvp = "/usr/share/vulkan/icd.d/lvp_icd.json";
    struct stat st;
    if (stat(lvp, &st) != 0) GTEST_SKIP() << "no llvmpipe ICD";
    setenv("VK_ICD_FILENAMES", lvp, 1);
    if (!cajeta::xpu::test::vulkanAvailable()) {
        unsetenv("VK_ICD_FILENAMES");
        GTEST_SKIP() << "llvmpipe did not open";
    }
    std::string err;
    const int64_t got = runAll(err);
    unsetenv("VK_ICD_FILENAMES");
    EXPECT_EQ(got, 0) << "kernels with a virtual-wave variant take \"$v8\"; the pure-coop ones take \"$pt\"\n" << err;
    EXPECT_NE(err.find("over 8 lanes"), std::string::npos) << err;
}

static bool openLlvmpipe() {
    const char* lvp = "/usr/share/vulkan/icd.d/lvp_icd.json";
    struct stat st;
    if (stat(lvp, &st) != 0) return false;
    setenv("VK_ICD_FILENAMES", lvp, 1);
    if (cajeta::xpu::test::vulkanAvailable()) return true;
    unsetenv("VK_ICD_FILENAMES");
    return false;
}

TEST(SpirvPortableTileWidthTests, aTileStagedThroughSharedMemoryRunsInAOneWaveBlockOnEightLaneSubgroups) {
    if (!openLlvmpipe()) GTEST_SKIP() << "no llvmpipe";
    std::string err;
    int32_t virt = -1;
    const int64_t got = runStage("runStageOne", err, &virt);
    unsetenv("VK_ICD_FILENAMES");
    EXPECT_EQ(got, 0) << err;
    EXPECT_EQ(virt, 0) << "a one-wave block keeps \"$pt\" over 8 lanes\n" << err;
    EXPECT_NE(err.find("over 8 lanes"), std::string::npos) << err;
}

// gpu-kernel-parity 9.2.6: a 64-thread block is two waves, and a barrier cannot order one wave's segments alone, so
// below 32 lanes the launch runs the kernel as a virtual wave of 32, each wave one subgroup, as on 32-lane hardware.
TEST(SpirvPortableTileWidthTests, aTileStagedThroughSharedMemoryInABiggerBlockRunsAsAVirtualWaveBelowThirtyTwoLanes) {
    if (!openLlvmpipe()) GTEST_SKIP() << "no llvmpipe";
    std::string err;
    int32_t virt = -1;
    const int64_t got = runStage("runStageTwo", err, &virt);
    unsetenv("VK_ICD_FILENAMES");
    EXPECT_EQ(got, 0) << "-2 refused, else the wrong cells\n" << err;
    EXPECT_EQ(virt, 8) << err;
    EXPECT_EQ(err.find("one 32-thread wave"), std::string::npos) << err;
}

TEST(SpirvPortableTileWidthTests, aTileStagedThroughSharedMemoryRunsAtEightLanesOnRadv) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    setenv("CAJETA_XPU_VK_PT_LAYOUT", "8", 1);
    std::string err;
    const int64_t got = runStage("runStageOne", err);
    clearForces();
    EXPECT_EQ(got, 0) << err;
}

TEST(SpirvPortableTileWidthTests, aTileStagedThroughSharedMemoryRunsAtThirtyTwoLanes) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    std::string err;
    EXPECT_EQ(runStage("runStageOne", err), 0) << err;
    EXPECT_EQ(runStage("runStageTwo", err), 0) << err;
}

TEST(SpirvPortableTileWidthTests, aTileLoadedFromSharedRunsInABiggerBlockOnEightLaneSubgroups) {
    if (!openLlvmpipe()) GTEST_SKIP() << "no llvmpipe";
    std::string err;
    const int64_t got = runStage("runFromShared", err);
    unsetenv("VK_ICD_FILENAMES");
    EXPECT_EQ(got, 0) << "a tile load from Shared needs no one-wave block; the kernel's own barrier orders it\n" << err;
}
