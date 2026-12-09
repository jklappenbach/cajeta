// vulkan-virtual-waves: a declared @Wave(width) runs on a Vulkan device whose subgroup cannot be
// pinned to it, and matches the cpu (the reference order at that width) bit for bit.
#include "gtest/gtest.h"
#include "../PortableEnv.h"
#include "../jit/JitTestHelper.h"
#include "cajeta/xpu/XpuTarget.h"
#include "cajeta/xpu/vulkan/VulkanDriver.h"
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <vector>

using cajeta_test::CajetaJit;

namespace {

const uint32_t kN = 768;

const char* kSource = R"CJ(
package test;
import cajeta.xpu.Device;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Wave;
public class V {
    static float32[] got32;
    static float32[] got64;
    static int32 virt64;
    @Kernel
    @Wave(width = 32)
    public static void vw32(KernelBuffer<float32> out, KernelBuffer<float32> in) {
        uint32 g = KernelThread.globalIdX();
        float32 v = in[g];
        uint32 lane = Wave.laneId();
        out[g * 4] = Wave.reduceSumF32(v);
        float32 s = -1.0f;
        if (lane < 16) {
            s = Wave.shuffleXorSyncF32(v, 3);
        }
        out[g * 4 + 1] = s;
        float32 t = -2.0f;
        if ((lane & 1) == 0) {
            t = Wave.shuffleXorSyncF32(v, 10);
        }
        out[g * 4 + 2] = t;
        out[g * 4 + 3] = (float32) lane;
    }
    @Kernel
    @Wave(width = 64)
    public static void vw64(KernelBuffer<float32> out, KernelBuffer<float32> in) {
        uint32 g = KernelThread.globalIdX();
        float32 v = in[g];
        uint32 lane = Wave.laneId();
        out[g * 4] = Wave.reduceSumF32(v);
        float32 s = -1.0f;
        if (lane < 40) {
            s = Wave.shuffleXorSyncF32(v, 33);
        }
        out[g * 4 + 1] = s;
        float32 t = -2.0f;
        if ((lane & 1) == 0) {
            t = Wave.shuffleXorSyncF32(v, 18);
        }
        out[g * 4 + 2] = t;
        out[g * 4 + 3] = (float32) lane;
    }
    public static int32 run() {
        uint32 n = 768;
        float32[] h = heap float32[n];
        for (uint32 i = 0; i < n; i = i + 1) {
            h[i] = (float32) i * 0.3701f - 19.3f;
        }
        KernelBuffer<float32> in = heap KernelBuffer<float32>(n);
        KernelBuffer<float32> out32 = heap KernelBuffer<float32>(n * 4);
        KernelBuffer<float32> out64 = heap KernelBuffer<float32>(n * 4);
        in.upload(h);
        KernelStream s #= KernelStream.current();
        vw32.launch(s, grid: [3], block: [256])(out32, in);
        s.sync();
        vw64.launch(s, grid: [3], block: [256])(out64, in);
        virt64 = Device.lastLaunchVirtualSubgroup();
        s.sync();
        got32 = heap float32[n * 4];
        got64 = heap float32[n * 4];
        out32.download(got32);
        out64.download(got64);
        return 1;
    }
    public static float32 a(uint32 i) { return got32[i]; }
    public static float32 b(uint32 i) { return got64[i]; }
    public static int32 v64() { return virt64; }
}
)CJ";

struct Outputs {
    std::vector<float> a, b;
    int32_t virt64 = -1;
    std::string stderrText, compileText;
    bool ran = false;
};

Outputs runOn(cajeta::xpu::Backend be) {
    Outputs o;
    CajetaJit::Options opts;
    opts.xpuBackends = {be};
    auto jit = CajetaJit::compile(kSource, "test.V", opts);
    EXPECT_NE(jit, nullptr);
    if (!jit) return o;
    auto fn = jit->lookup<int32_t (*)()>("run");
    auto aAt = jit->lookup<float (*)(uint32_t)>("a");
    auto bAt = jit->lookup<float (*)(uint32_t)>("b");
    auto vAt = jit->lookup<int32_t (*)()>("v64");
    EXPECT_TRUE(fn && aAt && bAt);
    if (!(fn && aAt && bAt)) return o;
    testing::internal::CaptureStderr();
    int32_t r = fn();
    o.stderrText = testing::internal::GetCapturedStderr();
    EXPECT_EQ(r, 1);
    for (uint32_t k = 0; k < kN * 4; ++k) {
        o.a.push_back(aAt(k));
        o.b.push_back(bAt(k));
    }
    if (vAt) o.virt64 = vAt();
    o.ran = true;
    return o;
}

uint32_t bits(float v) { uint32_t b; std::memcpy(&b, &v, 4); return b; }

void sameBits(const std::vector<float>& dev, const std::vector<float>& cpu, const char* what) {
    ASSERT_EQ(dev.size(), cpu.size());
    for (size_t k = 0; k < cpu.size(); ++k)
        ASSERT_EQ(bits(dev[k]), bits(cpu[k])) << what << "[" << k << "] (field " << k % 4
            << "): " << dev[k] << " vs cpu " << cpu[k];
}

}  // namespace

// 1.1.1, 1.1.2: on a device that cannot pin 32 or 64, both kernels run as virtual waves and
// match the cpu bit for bit: the float reduce, a shuffle under a slot-divergent branch, one
// under a lane-parity branch, and the logical lane id.
TEST(XpuVulkanVirtualWave, aWaveTheDeviceCannotPinRunsVirtuallyAndMatchesTheCpu) {
    if (cajeta::xpu::vulkan::VulkanDriver::canRunSubgroupWidth(32)
            && cajeta::xpu::vulkan::VulkanDriver::canRunSubgroupWidth(64))
        GTEST_SKIP() << "this Vulkan device pins 32 and 64, so nothing runs virtually";
    Outputs dev = runOn(cajeta::xpu::Backend::Spirv);
    ASSERT_TRUE(dev.ran);
    EXPECT_EQ(dev.stderrText.find("xpu-launch-refused"), std::string::npos) << dev.stderrText;
    EXPECT_EQ(dev.stderrText.find("[xpu-kernel-skipped]"), std::string::npos) << dev.stderrText;
    Outputs cpu = runOn(cajeta::xpu::Backend::Cpu);
    ASSERT_TRUE(cpu.ran);
    sameBits(dev.a, cpu.a, "vw32");
    sameBits(dev.b, cpu.b, "vw64");
}

namespace {

const char* kLoopSource = R"CJ(
package test;
import cajeta.xpu.Barrier;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Wave;
public class L {
    static float32[] got;
    @Kernel
    @Wave(width = 32)
    public static void vary(KernelBuffer<float32> out, KernelBuffer<float32> in) {
        uint32 g = KernelThread.globalIdX();
        uint32 lane = Wave.laneId();
        float32 acc = 0.0f;
        uint32 j = lane;
        while (j < 70) {
            acc = acc + in[j];
            j = j + 32;
        }
        out[g * 3] = Wave.reduceSumF32(acc);
    }
    @Kernel
    @Wave(width = 32)
    public static void uniform(KernelBuffer<float32> out, KernelBuffer<float32> in) {
        uint32 g = KernelThread.globalIdX();
        float32 acc = 0.0f;
        uint32 j = 0;
        while (j < 3) {
            acc = acc + Wave.reduceSumF32(in[g] * (float32) (j + 1));
            j = j + 1;
        }
        out[g * 3 + 1] = acc;
    }
    @Kernel
    @Wave(width = 32)
    public static void barrier(KernelBuffer<float32> out, KernelBuffer<float32> in) {
        uint32 g = KernelThread.globalIdX();
        float32 r = Wave.reduceSumF32(in[g]);
        Barrier.workgroup();
        out[g * 3 + 2] = r + in[(g + 32) % 256];
    }
    public static int32 run() {
        uint32 n = 256;
        float32[] h = heap float32[n];
        for (uint32 i = 0; i < n; i = i + 1) {
            h[i] = (float32) i * 0.4219f - 31.7f;
        }
        KernelBuffer<float32> in = heap KernelBuffer<float32>(n);
        KernelBuffer<float32> out = heap KernelBuffer<float32>(n * 3);
        in.upload(h);
        KernelStream s #= KernelStream.current();
        vary.launch(s, grid: [2], block: [128])(out, in);
        s.sync();
        uniform.launch(s, grid: [2], block: [128])(out, in);
        s.sync();
        barrier.launch(s, grid: [2], block: [128])(out, in);
        s.sync();
        got = heap float32[n * 3];
        out.download(got);
        return 1;
    }
    public static float32 at(uint32 i) { return got[i]; }
}
)CJ";

Outputs runLoopsOn(cajeta::xpu::Backend be) {
    Outputs o;
    CajetaJit::Options opts;
    opts.xpuBackends = {be};
    testing::internal::CaptureStderr();
    auto jit = CajetaJit::compile(kLoopSource, "test.L", opts);
    o.compileText = testing::internal::GetCapturedStderr();
    EXPECT_NE(jit, nullptr);
    if (!jit) return o;
    auto fn = jit->lookup<int32_t (*)()>("run");
    auto at = jit->lookup<float (*)(uint32_t)>("at");
    EXPECT_TRUE(fn && at);
    if (!(fn && at)) return o;
    testing::internal::CaptureStderr();
    int32_t r = fn();
    o.stderrText = testing::internal::GetCapturedStderr();
    EXPECT_EQ(r, 1);
    for (uint32_t k = 0; k < 256 * 3; ++k) o.a.push_back(at(k));
    o.ran = true;
    return o;
}

}  // namespace

// 5.1.2: forced onto subgroups of 32 on a device that can pin them, a 64-lane kernel runs as
// two slots per invocation on real hardware and matches the cpu.
TEST(XpuVulkanVirtualWave, aWideVariantRunsOnHardwareAndMatchesTheCpu) {
    if (!cajeta::xpu::vulkan::VulkanDriver::canRunSubgroupWidth(32))
        GTEST_SKIP() << "this Vulkan device cannot pin subgroups of 32";
    setenv("CAJETA_XPU_VK_FORCE_SUBGROUP", "32", 1);
    Outputs dev = runOn(cajeta::xpu::Backend::Spirv);
    unsetenv("CAJETA_XPU_VK_FORCE_SUBGROUP");
    ASSERT_TRUE(dev.ran);
    EXPECT_EQ(dev.virt64, 32) << "the 64-lane launch did not take the wide variant";
    Outputs cpu = runOn(cajeta::xpu::Backend::Cpu);
    ASSERT_TRUE(cpu.ran);
    sameBits(dev.b, cpu.b, "vw64");
}

// 1.1.4: a lane-varying loop before a reduce, a reduce in a uniform loop, and a reduce
// before a workgroup barrier run virtually and match the cpu bit for bit.
TEST(XpuVulkanVirtualWave, loopsAndBarriersRunVirtuallyAndMatchTheCpu) {
    if (cajeta::xpu::vulkan::VulkanDriver::canRunSubgroupWidth(32))
        GTEST_SKIP() << "this Vulkan device pins 32, so nothing runs virtually";
    Outputs dev = runLoopsOn(cajeta::xpu::Backend::Spirv);
    ASSERT_TRUE(dev.ran);
    EXPECT_EQ(dev.compileText.find("skipped]"), std::string::npos) << dev.compileText;
    EXPECT_EQ(dev.stderrText.find("xpu-launch-refused"), std::string::npos) << dev.stderrText;
    Outputs cpu = runLoopsOn(cajeta::xpu::Backend::Cpu);
    ASSERT_TRUE(cpu.ran);
    sameBits(dev.a, cpu.a, "loops");
}

namespace {

const uint32_t kVN = 512;

const char* kVerbSource = R"CJ(
package test;
import cajeta.xpu.Device;
import cajeta.xpu.Group;
import cajeta.xpu.GroupOp;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Quad;
import cajeta.xpu.Wave;
import cajeta.xpu.Workgroup;
public class G {
    static uint32[] gotU;
    static float32[] gotF;
    static float32[] gotG;
    static int32[] gotW;
    static uint32[] gotD;
    static int32 virt;
    @Kernel
    @Wave(width = 32)
    public static void verbs(KernelBuffer<uint32> outU, KernelBuffer<float32> outF,
                             KernelBuffer<uint32> inU, KernelBuffer<float32> inF) {
        uint32 g = KernelThread.globalIdX();
        uint32 u = inU[g];
        float32 f = inF[g];
        uint32 lane = Wave.laneId();
        uint32 b = g * 20;
        outU[b] = Wave.shuffleSync(u, (lane * 7) % 32);
        outU[b + 1] = Wave.shuffleUpSync(u, 3);
        outU[b + 2] = Wave.shuffleDownSync(u, 5);
        outU[b + 3] = Wave.rotate(u, 9);
        uint64 bal = Wave.ballotSync((u & 1) == 1);
        uint64 balHi = bal >> 32;
        outU[b + 4] = (uint32) (bal - (balHi << 32));
        outU[b + 5] = (uint32) balHi;
        outU[b + 6] = Wave.reduceSum(u);
        outU[b + 7] = Wave.reduceMax(u);
        outU[b + 8] = Wave.reduceMin(u);
        outU[b + 9] = Wave.reduceAnd(u | 4096);
        outU[b + 10] = Wave.reduceOr(u);
        outU[b + 11] = Wave.reduceXor(u);
        outU[b + 12] = Wave.prefixSum(u);
        outU[b + 13] = Wave.prefixProduct((u & 1) + 1);
        outU[b + 14] = Quad.broadcast(u, 2);
        outU[b + 15] = Quad.swapDiagonal(u);
        uint32 q = 0;
        if (Quad.any((u & 3) == 0)) { q = 1; }
        if (Quad.all((u & 1) == 1)) { q = q + 2; }
        outU[b + 16] = q;
        outU[b + 18] = 0;
        uint32 d = 77;
        if (lane % 3 != 0) {
            d = Wave.reduceSum(u) + Wave.prefixSum(u);
            uint64 db = Wave.ballotSync((u & 2) == 2);
            uint64 dbHi = db >> 32;
            outU[b + 18] = (uint32) (db - (dbHi << 32));
        }
        outU[b + 17] = d;
        outU[b + 19] = Wave.width();
        uint32 c = g * 6;
        outF[c] = Wave.reduceSumF32(f);
        outF[c + 1] = Wave.reduceMaxF32(f);
        outF[c + 2] = Wave.reduceSumF32Segmented(f, 8);
        outF[c + 3] = Wave.reduceMaxF32Segmented(f, 4);
        outF[c + 4] = Wave.shuffleDownSyncF32(f, 1);
        float32 e = -5.0f;
        if (lane >= 9) {
            e = Wave.reduceSumF32(f);
        }
        outF[c + 5] = e;
    }
    @Kernel
    @Wave(width = 32)
    public static void grp(KernelBuffer<float32> out, KernelBuffer<float32> inF) {
        uint32 g = KernelThread.globalIdX();
        float32 f = inF[g];
        out[g * 4] = Group.reduce(GroupOp.Add, f);
        out[g * 4 + 1] = Group.reduce(GroupOp.Max, f);
        out[g * 4 + 2] = (float32) Group.laneId();
        out[g * 4 + 3] = (float32) Group.width();
    }
    @Kernel
    @Wave(width = 32)
    public static void wgr(KernelBuffer<int32> out, KernelBuffer<float32> outF,
                           KernelBuffer<float32> inF) {
        uint32 g = KernelThread.globalIdX();
        out[g] = Workgroup.reduce(GroupOp.Add, (int32) g - 300);
        outF[g] = Workgroup.reduce(GroupOp.Add, inF[g]);
    }
    @Kernel
    @Wave(width = 32)
    public static void dims(KernelBuffer<uint32> out, KernelBuffer<uint32> hits) {
        uint32 g = KernelThread.globalIdX();
        out[g * 3] = Workgroup.dimX();
        out[g * 3 + 1] = KernelThread.x();
        out[g * 3 + 2] = Wave.laneId();
        uint32 i = g;
        uint32 stride = Workgroup.dimX() * 2;
        while (i < 1000) {
            hits[i] = hits[i] + 1;
            i = i + stride;
        }
    }
    public static int32 run(boolean group) {
        uint32 n = 512;
        uint32[] hu = heap uint32[n];
        float32[] hf = heap float32[n];
        for (uint32 i = 0; i < n; i = i + 1) {
            hu[i] = (i * 7919) % 65521;
            hf[i] = (float32) i * 0.2917f - 41.3f;
        }
        KernelBuffer<uint32> inU = heap KernelBuffer<uint32>(n);
        KernelBuffer<float32> inF = heap KernelBuffer<float32>(n);
        KernelBuffer<uint32> outU = heap KernelBuffer<uint32>(n * 20);
        KernelBuffer<float32> outF = heap KernelBuffer<float32>(n * 6);
        KernelBuffer<int32> outW = heap KernelBuffer<int32>(n);
        KernelBuffer<float32> outWF = heap KernelBuffer<float32>(n);
        KernelBuffer<uint32> outD = heap KernelBuffer<uint32>(n * 3 + 1000);
        KernelBuffer<uint32> hits = heap KernelBuffer<uint32>(1000);
        inU.upload(hu);
        inF.upload(hf);
        uint32[] zeros = heap uint32[1000];
        for (uint32 i = 0; i < 1000; i = i + 1) { zeros[i] = 0; }
        hits.upload(zeros);
        KernelStream s #= KernelStream.current();
        verbs.launch(s, grid: [2], block: [256])(outU, outF, inU, inF);
        virt = Device.lastLaunchVirtualSubgroup();
        s.sync();
        wgr.launch(s, grid: [2], block: [256])(outW, outWF, inF);
        s.sync();
        dims.launch(s, grid: [2], block: [128])(outD, hits);
        s.sync();
        gotU = heap uint32[n * 20];
        gotF = heap float32[n * 6];
        gotW = heap int32[n];
        gotD = heap uint32[n * 3 + 1000];
        outU.download(gotU);
        outF.download(gotF);
        outW.download(gotW);
        uint32[] h = heap uint32[1000];
        hits.download(h);
        for (uint32 i = 0; i < 256 * 3; i = i + 1) { gotD[i] = 0; }
        uint32[] d = heap uint32[n * 3 + 1000];
        outD.download(d);
        for (uint32 i = 0; i < 256 * 3; i = i + 1) { gotD[i] = d[i]; }
        for (uint32 i = 0; i < 1000; i = i + 1) { gotD[n * 3 + i] = h[i]; }
        float32[] wf = heap float32[n];
        outWF.download(wf);
        gotG = heap float32[n * 5];
        for (uint32 i = 0; i < n; i = i + 1) { gotG[n * 4 + i] = wf[i]; }
        if (group) {
            KernelBuffer<float32> outG = heap KernelBuffer<float32>(n * 4);
            grp.launch(s, grid: [2], block: [256])(outG, inF);
            s.sync();
            float32[] gg = heap float32[n * 4];
            outG.download(gg);
            for (uint32 i = 0; i < n * 4; i = i + 1) { gotG[i] = gg[i]; }
        }
        return 1;
    }
    public static uint32 u(uint32 i) { return gotU[i]; }
    public static float32 f(uint32 i) { return gotF[i]; }
    public static float32 gr(uint32 i) { return gotG[i]; }
    public static int32 w(uint32 i) { return gotW[i]; }
    public static uint32 dd(uint32 i) { return gotD[i]; }
    public static int32 vs() { return virt; }
}
)CJ";

struct VerbOutputs {
    std::vector<uint32_t> u, d;
    std::vector<float> f, g;
    std::vector<int32_t> w;
    int32_t virt = -1;
    std::string compileText, runText;
    bool ran = false;
};

VerbOutputs runVerbsOn(cajeta::xpu::Backend be, bool group) {
    VerbOutputs o;
    CajetaJit::Options opts;
    opts.xpuBackends = {be};
    testing::internal::CaptureStderr();
    auto jit = CajetaJit::compile(kVerbSource, "test.G", opts);
    o.compileText = testing::internal::GetCapturedStderr();
    EXPECT_NE(jit, nullptr) << o.compileText;
    if (!jit) return o;
    auto fn = jit->lookup<int32_t (*)(bool)>("run");
    auto uAt = jit->lookup<uint32_t (*)(uint32_t)>("u");
    auto fAt = jit->lookup<float (*)(uint32_t)>("f");
    auto gAt = jit->lookup<float (*)(uint32_t)>("gr");
    auto wAt = jit->lookup<int32_t (*)(uint32_t)>("w");
    auto dAt = jit->lookup<uint32_t (*)(uint32_t)>("dd");
    auto vsAt = jit->lookup<int32_t (*)()>("vs");
    EXPECT_TRUE(fn && uAt && fAt && gAt && wAt && dAt);
    if (!(fn && uAt && fAt && gAt && wAt && dAt)) return o;
    testing::internal::CaptureStderr();
    int32_t r = fn(group);
    o.runText = testing::internal::GetCapturedStderr();
    EXPECT_EQ(r, 1) << o.runText;
    for (uint32_t k = 0; k < kVN * 20; ++k) o.u.push_back(uAt(k));
    for (uint32_t k = 0; k < kVN * 6; ++k) o.f.push_back(fAt(k));
    for (uint32_t k = 0; k < kVN * 5; ++k) o.g.push_back(gAt(k));
    for (uint32_t k = 0; k < kVN; ++k) o.w.push_back(wAt(k));
    for (uint32_t k = 0; k < kVN * 3 + 1000; ++k) o.d.push_back(dAt(k));
    if (vsAt) o.virt = vsAt();
    o.ran = true;
    return o;
}

}  // namespace

// 2.1.1 to 2.1.4: every wave verb, Group, Workgroup.reduce and the logical ids run virtually
// at W = 32 and match the cpu bit for bit, the Group verbs matching their Wave equivalents.
void expectVerbsMatchTheCpu(const VerbOutputs& dev) {
    ASSERT_TRUE(dev.ran);
    EXPECT_EQ(dev.compileText.find("skipped]"), std::string::npos) << dev.compileText;
    EXPECT_EQ(dev.runText.find("xpu-launch-refused"), std::string::npos) << dev.runText;
    VerbOutputs cpu = runVerbsOn(cajeta::xpu::Backend::Cpu, false);
    ASSERT_TRUE(cpu.ran);
    const char* uNames[] = {"shuffle", "shuffleUp", "shuffleDown", "rotate", "ballot.lo",
                            "ballot.hi", "reduceSum", "reduceMax", "reduceMin", "reduceAnd",
                            "reduceOr", "reduceXor", "prefixSum", "prefixProduct",
                            "Quad.broadcast", "Quad.swapDiagonal", "Quad.any/all",
                            "divergent reduce+scan", "divergent ballot", "width"};
    for (size_t k = 0; k < cpu.u.size(); ++k) {
        ASSERT_EQ(dev.u[k], cpu.u[k]) << uNames[k % 20] << " at work-item " << k / 20;
    }
    const char* fNames[] = {"reduceSumF32", "reduceMaxF32", "segmented sum 8",
                            "segmented max 4", "shuffleDownF32", "divergent reduceSumF32"};
    for (size_t k = 0; k < cpu.f.size(); ++k)
        ASSERT_EQ(bits(dev.f[k]), bits(cpu.f[k])) << fNames[k % 6] << " at work-item " << k / 6
            << ": " << dev.f[k] << " vs cpu " << cpu.f[k];
    for (size_t k = 0; k < cpu.w.size(); ++k)
        ASSERT_EQ(dev.w[k], cpu.w[k]) << "Workgroup.reduce int at " << k;
    for (size_t k = 0; k < kVN; ++k)
        ASSERT_EQ(bits(dev.g[kVN * 4 + k]), bits(cpu.g[kVN * 4 + k]))
            << "Workgroup.reduce float at " << k;
    for (size_t k = 0; k < cpu.d.size(); ++k)
        ASSERT_EQ(dev.d[k], cpu.d[k]) << (k < kVN * 3 ? "ids and dims" : "grid-stride hits")
            << " at " << k;
    for (uint32_t i = 0; i < kVN; ++i) {
        ASSERT_EQ(bits(dev.g[i * 4]), bits(cpu.f[i * 6])) << "Group.reduce Add at " << i;
        ASSERT_EQ(bits(dev.g[i * 4 + 1]), bits(cpu.f[i * 6 + 1])) << "Group.reduce Max at " << i;
        ASSERT_EQ(dev.g[i * 4 + 2], (float) (i % 32)) << "Group.laneId";
        ASSERT_EQ(dev.g[i * 4 + 3], 32.0f) << "Group.width";
    }
}

TEST(XpuVulkanVirtualWave, everyWaveVerbRunsVirtuallyAndMatchesTheCpu) {
    if (cajeta::xpu::vulkan::VulkanDriver::canRunSubgroupWidth(32))
        GTEST_SKIP() << "this Vulkan device pins 32, so nothing runs virtually";
    VerbOutputs dev = runVerbsOn(cajeta::xpu::Backend::Spirv, true);
    EXPECT_GT(dev.virt, 0) << "the launch did not take the virtual path";
    EXPECT_EQ(dev.runText.find("virtual"), std::string::npos) << dev.runText;
    expectVerbsMatchTheCpu(dev);
}

// 4.1.1: a device that can pin the declared width runs the native kernel, and the launch
// record says so.
TEST(XpuVulkanVirtualWave, aDeviceThatPinsTheWidthRunsNatively) {
    if (!cajeta::xpu::vulkan::VulkanDriver::canRunSubgroupWidth(32))
        GTEST_SKIP() << "this Vulkan device cannot pin 32";
    VerbOutputs dev = runVerbsOn(cajeta::xpu::Backend::Spirv, true);
    ASSERT_TRUE(dev.ran);
    EXPECT_EQ(dev.virt, 0);
    EXPECT_EQ(dev.runText.find("xpu-launch-refused"), std::string::npos) << dev.runText;
}

// 3.1.1 to 3.1.3: forced onto subgroups of 64 on a device that can pin them, a 32-lane kernel
// runs two logical waves per subgroup, each confined to its span, and matches the cpu.
TEST(XpuVulkanVirtualWave, aNarrowVariantKeepsEachWaveInItsSpanAndMatchesTheCpu) {
    if (!cajeta::xpu::vulkan::VulkanDriver::canRunSubgroupWidth(64))
        GTEST_SKIP() << "this Vulkan device cannot pin subgroups of 64";
    setenv("CAJETA_XPU_VK_FORCE_SUBGROUP", "64", 1);
    VerbOutputs dev = runVerbsOn(cajeta::xpu::Backend::Spirv, true);
    unsetenv("CAJETA_XPU_VK_FORCE_SUBGROUP");
    EXPECT_EQ(dev.virt, 64) << "the launch did not take the narrow variant";
    expectVerbsMatchTheCpu(dev);
}

namespace {

const char* kLaneCountedSource = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Wave;
public class R {
    @Kernel
    @Wave(width = 32)
    public static void laneLoop(KernelBuffer<uint32> out, KernelBuffer<uint32> in) {
        uint32 g = KernelThread.globalIdX();
        uint32 lane = Wave.laneId();
        uint32 acc = 0;
        uint32 j = 0;
        while (j < lane) {
            acc = acc + Wave.shuffleSync(in[g], j);
            j = j + 1;
        }
        out[g] = acc;
    }
    @Kernel
    @Wave(width = 32)
    public static void uniformLoop(KernelBuffer<uint32> out, KernelBuffer<uint32> in) {
        uint32 g = KernelThread.globalIdX();
        uint32 acc = 0;
        uint32 j = 0;
        while (j < 5) {
            acc = acc + Wave.shuffleSync(in[g], j);
            j = j + 1;
        }
        out[g] = acc;
    }
}
)CJ";

}  // namespace

// gpu-kernel-parity 9.2.7: a wave verb in a loop whose trip count differs between lanes builds in lockstep, as does
// its twin in a uniform loop (2.1.5 refused the first on the slot loop).
TEST(XpuVulkanVirtualWave, aVerbInALaneCountedLoopAndItsUniformTwinBothLower) {
    CajetaJit::Options opts;
    opts.xpuBackends = {cajeta::xpu::Backend::Spirv};
    testing::internal::CaptureStderr();
    auto jit = CajetaJit::compile(kLaneCountedSource, "test.R", opts);
    std::string text = testing::internal::GetCapturedStderr();
    ASSERT_NE(jit, nullptr) << text;
    EXPECT_EQ(text.find("[xpu-virtual-skipped]"), std::string::npos) << text;
    EXPECT_EQ(text.find("[xpu-kernel-skipped]"), std::string::npos) << text;
}

namespace {

const char* kShapeSource = R"CJ(
package test;
import cajeta.xpu.Barrier;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.MemoryOrder;
import cajeta.xpu.Shared;
import cajeta.xpu.Wave;
import cajeta.xpu.Workgroup;
public class S {
    static float32[] got;
    static int32[] sel;
    @Device
    public static float32 widen(int32 h) {
        int32 e = (h >> 10) & 31;
        int32 man = h & 1023;
        int32 k = 0;
        if (e == 0) {
            if (man != 0) {
                k = 9;
                while ((man & (1 << k)) == 0) { k = k - 1; }
            }
        } else {
            k = e + 16;
        }
        return (float32) (k * 1024 + man) * 0.001f;
    }
    @Kernel
    @Wave(width = 32)
    public static void helperLoop(KernelBuffer<float32> out, KernelBuffer<float32> in,
            KernelBuffer<int32> hk) {
        Shared<float32> part = shared float32[8];
        uint32 tid = KernelThread.x();
        uint32 lane = tid % 32;
        uint32 row = KernelThread.globalIdX() / 32;
        float32 acc = 0.0f;
        if (row < 12) {
            uint32 j = lane;
            while (j < 200) {
                acc = acc + in[j] * S.widen(hk[(row * 7 + j) % 256]);
                j = j + 32;
            }
        }
        float32 tot = Wave.reduceSumF32(acc);
        if (lane == 0) { part[tid / 32] = tot; }
        Barrier.workgroup();
        out[KernelThread.globalIdX()] = part[(tid / 32 + 1) % 8] + tot;
    }
    @Kernel
    @Wave(width = 32)
    public static void lastBlockSelects(KernelBuffer<int32> picks, KernelBuffer<float32> logits,
            KernelBuffer<float32> in, KernelBuffer<int32> counter, uint32 experts, uint32 used) {
        Shared<float32> part = shared float32[256];
        Shared<int32> lastFlag = shared int32[1];
        uint32 lane = KernelThread.x();
        uint32 e = Workgroup.x();
        float32 acc = 0.0f;
        uint32 j = lane;
        while (j < 300) {
            acc = acc + in[(e * 37 + j) % 256] * (float32) ((j % 5) + 1);
            j = j + 256;
        }
        part[lane] = acc;
        Barrier.workgroup();
        uint32 sred = 128;
        while (sred > 0) {
            if (lane < sred) { part[lane] = part[lane] + part[lane + sred]; }
            Barrier.workgroup();
            sred = sred / 2;
        }
        if (lane == 0) {
            logits[e] = part[0];
            Barrier.deviceMemory(MemoryOrder.Release);
            int32 old = counter.atomicAdd(0L, 1, MemoryOrder.AcqRel);
            int32 fl = 0;
            if ((uint32) old == experts - 1) { fl = 1; }
            lastFlag[0] = fl;
        }
        Barrier.workgroup();
        if (lastFlag[0] == 0) { return; }
        if (lane >= 32) { return; }
        Barrier.deviceMemory(MemoryOrder.Acquire);
        float32 vLast = 3.0e38f;
        uint32 iLast = experts;
        uint32 k = 0;
        while (k < used) {
            float32 bv = 0.0f - 3.0e38f;
            uint32 ee = lane;
            while (ee < experts) {
                float32 p = logits[ee];
                boolean ok = p < vLast || (p == vLast && ee > iLast);
                if (ok && p > bv) { bv = p; }
                ee = ee + 32;
            }
            float32 vk = Wave.reduceMaxF32(bv);
            uint32 bi = experts;
            ee = lane;
            while (ee < experts) {
                float32 p = logits[ee];
                boolean ok = p < vLast || (p == vLast && ee > iLast);
                if (ok && p == vk && ee < bi) { bi = ee; }
                ee = ee + 32;
            }
            uint32 ik = Wave.reduceMin(bi);
            if (lane == 0) { picks[k] = (int32) ik; }
            vLast = vk;
            iLast = ik;
            k = k + 1;
        }
    }
    @Kernel
    @Wave(width = 32)
    public static void vectorLoads(KernelBuffer<float32> out, KernelBuffer<float32> in) {
        uint32 lane = KernelThread.x() % 32;
        uint32 g = KernelThread.globalIdX();
        float32 m = 0.0f;
        uint32 t = 0;
        while (t < 6) {
            Vector<float32,4> a = in.vload<4>((int64) (t * 128 + lane * 4));
            Vector<float32,4> b = in.vload<4>((int64) (t * 64 + lane * 4 + 512));
            Vector<float32,4> p = a * b + a;
            float32 u = Wave.reduceSumF32(p[0] + p[1] + p[2] + p[3]);
            m = m * 0.5f + u;
            t = t + 1;
        }
        out[g] = m;
    }
    public static int32 run() {
        float32[] h = heap float32[1024];
        for (uint32 i = 0; i < 1024; i = i + 1) {
            h[i] = (float32) ((i * 37) % 101) * 0.0173f - 0.81f;
        }
        int32[] hb = heap int32[256];
        for (uint32 i = 0; i < 256; i = i + 1) {
            int32 v = (int32) ((i * 2654435) % 65536);
            if (i % 3 == 0) { v = v & 1023; }
            hb[i] = v;
        }
        KernelBuffer<float32> in = heap KernelBuffer<float32>(1024);
        KernelBuffer<int32> hk = heap KernelBuffer<int32>(256);
        KernelBuffer<float32> out = heap KernelBuffer<float32>(512);
        KernelBuffer<float32> logits = heap KernelBuffer<float32>(8);
        KernelBuffer<int32> counter = heap KernelBuffer<int32>(1);
        KernelBuffer<int32> picks = heap KernelBuffer<int32>(4);
        int32[] zero = heap int32[4];
        in.upload(h);
        hk.upload(hb);
        counter.upload(zero);
        picks.upload(zero);
        KernelStream s #= KernelStream.current();
        helperLoop.launch(s, grid: [2], block: [256])(out, in, hk);
        s.sync();
        float32[] first = heap float32[512];
        out.download(first);
        lastBlockSelects.launch(s, grid: [8], block: [256])(picks, logits, in, counter, 8, 3);
        s.sync();
        vectorLoads.launch(s, grid: [2], block: [256])(out, in);
        s.sync();
        float32[] second = heap float32[512];
        out.download(second);
        float32[] lg = heap float32[8];
        logits.download(lg);
        sel = heap int32[4];
        picks.download(sel);
        got = heap float32[1032];
        for (uint32 i = 0; i < 512; i = i + 1) {
            got[i] = first[i];
            got[512 + i] = second[i];
        }
        for (uint32 i = 0; i < 8; i = i + 1) { got[1024 + i] = lg[i]; }
        return 1;
    }
    public static float32 at(uint32 i) { return got[i]; }
    public static int32 pick(uint32 i) { return sel[i]; }
}
)CJ";

struct ShapeOutputs {
    std::vector<float> a;
    std::vector<int32_t> picks;
    std::string compileText, stderrText;
    bool ran = false;
};

ShapeOutputs runShapesOn(cajeta::xpu::Backend be) {
    ShapeOutputs o;
    CajetaJit::Options opts;
    opts.xpuBackends = {be};
    testing::internal::CaptureStderr();
    auto jit = CajetaJit::compile(kShapeSource, "test.S", opts);
    o.compileText = testing::internal::GetCapturedStderr();
    EXPECT_NE(jit, nullptr) << o.compileText;
    if (!jit) return o;
    auto fn = jit->lookup<int32_t (*)()>("run");
    auto at = jit->lookup<float (*)(uint32_t)>("at");
    auto pick = jit->lookup<int32_t (*)(uint32_t)>("pick");
    EXPECT_TRUE(fn && at && pick);
    if (!(fn && at && pick)) return o;
    testing::internal::CaptureStderr();
    int32_t r = fn();
    o.stderrText = testing::internal::GetCapturedStderr();
    EXPECT_EQ(r, 1);
    for (uint32_t k = 0; k < 1032; ++k) o.a.push_back(at(k));
    for (uint32_t k = 0; k < 3; ++k) o.picks.push_back(pick(k));
    o.ran = true;
    return o;
}

}  // namespace

// vulkan-virtual-waves 7.2.2: three cajeta-llm kernel shapes the virtual path once refused (a
// helper with its own loop inside a lane-strided loop, a last-block tail behind early returns,
// vector loads in a uniform loop) lower at 8 and 16 lanes and match the cpu bit for bit.
TEST(XpuVulkanVirtualWave, llmKernelShapesRunVirtuallyAndMatchTheCpu) {
    if (cajeta::xpu::vulkan::VulkanDriver::canRunSubgroupWidth(32))
        GTEST_SKIP() << "this Vulkan device pins 32, so nothing runs virtually";
    ShapeOutputs dev = runShapesOn(cajeta::xpu::Backend::Spirv);
    ASSERT_TRUE(dev.ran);
    EXPECT_EQ(dev.compileText.find("skipped]"), std::string::npos) << dev.compileText;
    EXPECT_EQ(dev.stderrText.find("xpu-launch-refused"), std::string::npos) << dev.stderrText;
    ShapeOutputs cpu = runShapesOn(cajeta::xpu::Backend::Cpu);
    ASSERT_TRUE(cpu.ran);
    sameBits(dev.a, cpu.a, "shapes");
    EXPECT_EQ(dev.picks, cpu.picks);
}

namespace {

// llvmpipe as the Vulkan device (8-lane subgroups, so every declared wave runs virtually) with the lockstep
// build on; false, changing nothing, when llvmpipe is absent or pins 32.
bool lockstepOnLlvmpipe() {
    const char* lvp = "/usr/share/vulkan/icd.d/lvp_icd.json";
    struct stat st;
    if (stat(lvp, &st) != 0) return false;
    setenv("VK_ICD_FILENAMES", lvp, 1);
    if (cajeta::xpu::vulkan::VulkanDriver::canRunSubgroupWidth(32)) {
        unsetenv("VK_ICD_FILENAMES");
        return false;
    }
    setenv("CAJETA_XPU_VK_WFV_VERBOSE", "1", 1);
    return true;
}

void lockstepOff() {
    unsetenv("CAJETA_XPU_VK_WFV_VERBOSE");
    unsetenv("VK_ICD_FILENAMES");
}

}  // namespace

// gpu-kernel-parity 9.2.7: built in lockstep, the reduce, shuffles under slot- and parity-divergent branches and the
// logical lane id match the cpu bit for bit on llvmpipe.
TEST(XpuVulkanLockstep, lockstepRunsTheWaveKernelsAndMatchesTheCpu) {
    if (!lockstepOnLlvmpipe()) GTEST_SKIP() << "no llvmpipe with 8-lane subgroups";
    Outputs dev = runOn(cajeta::xpu::Backend::Spirv);
    lockstepOff();
    ASSERT_TRUE(dev.ran);
    EXPECT_EQ(dev.stderrText.find("xpu-launch-refused"), std::string::npos) << dev.stderrText;
    Outputs cpu = runOn(cajeta::xpu::Backend::Cpu);
    ASSERT_TRUE(cpu.ran);
    sameBits(dev.a, cpu.a, "vw32");
    sameBits(dev.b, cpu.b, "vw64");
}

// 9.2.7: a lane-varying loop before a reduce, a reduce in a uniform loop and a reduce before a barrier, built in
// lockstep (no fission) and matching the cpu.
TEST(XpuVulkanLockstep, lockstepRunsLoopsAndBarriersAndMatchesTheCpu) {
    if (!lockstepOnLlvmpipe()) GTEST_SKIP() << "no llvmpipe with 8-lane subgroups";
    Outputs dev = runLoopsOn(cajeta::xpu::Backend::Spirv);
    lockstepOff();
    ASSERT_TRUE(dev.ran);
    EXPECT_NE(dev.compileText.find(": lockstep"), std::string::npos) << dev.compileText;
    EXPECT_EQ(dev.stderrText.find("xpu-launch-refused"), std::string::npos) << dev.stderrText;
    Outputs cpu = runLoopsOn(cajeta::xpu::Backend::Cpu);
    ASSERT_TRUE(cpu.ran);
    sameBits(dev.a, cpu.a, "loops");
}

// 9.2.7: every wave verb, built in lockstep, matches the cpu.
TEST(XpuVulkanLockstep, lockstepRunsEveryWaveVerbAndMatchesTheCpu) {
    if (!lockstepOnLlvmpipe()) GTEST_SKIP() << "no llvmpipe with 8-lane subgroups";
    VerbOutputs dev = runVerbsOn(cajeta::xpu::Backend::Spirv, true);
    lockstepOff();
    EXPECT_GT(dev.virt, 0) << "the launch did not take the virtual path";
    expectVerbsMatchTheCpu(dev);
}

// 9.2.7: the three llm kernel shapes, built in lockstep where it can, match the cpu.
TEST(XpuVulkanLockstep, lockstepRunsTheLlmShapesAndMatchesTheCpu) {
    if (!lockstepOnLlvmpipe()) GTEST_SKIP() << "no llvmpipe with 8-lane subgroups";
    ShapeOutputs dev = runShapesOn(cajeta::xpu::Backend::Spirv);
    lockstepOff();
    ASSERT_TRUE(dev.ran);
    EXPECT_EQ(dev.stderrText.find("xpu-launch-refused"), std::string::npos) << dev.stderrText;
    ShapeOutputs cpu = runShapesOn(cajeta::xpu::Backend::Cpu);
    ASSERT_TRUE(cpu.ran);
    sameBits(dev.a, cpu.a, "shapes");
    EXPECT_EQ(dev.picks, cpu.picks);
}

namespace {

// A reduce under a branch on the wave index (the same for every slot) and under one on half a wave (not).
const char* kQuotientSource = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Wave;
public class Q {
    @Kernel
    @Wave(width = 32)
    public static void byWave(KernelBuffer<uint32> out) {
        uint32 t = KernelThread.x();
        uint32 r = 1000;
        if (t / 32 == 1) { r = Wave.reduceSum(t); }
        out[t] = r;
    }
    @Kernel
    @Wave(width = 32)
    public static void byHalf(KernelBuffer<uint32> out) {
        uint32 t = KernelThread.x();
        uint32 r = 1000;
        if ((t / 16) % 2 == 1) { r = Wave.reduceSum(t); }
        out[t] = r;
    }
    // 0 when both kernels give, for every thread of a 64-thread block, the sum over the lanes that took its arm.
    public static int32 run() {
        KernelBuffer<uint32> a = heap KernelBuffer<uint32>(64);
        KernelBuffer<uint32> b = heap KernelBuffer<uint32>(64);
        KernelStream s #= KernelStream.current();
        byWave.launch(s, grid: [1], block: [64])(a);
        byHalf.launch(s, grid: [1], block: [64])(b);
        s.sync();
        uint32[] ha = heap uint32[64];
        uint32[] hb = heap uint32[64];
        a.download(ha);
        b.download(hb);
        int32 bad = 0;
        for (uint32 t = 0; t < 64; t = t + 1) {
            uint32 wantA = 1000;
            if (t / 32 == 1) { wantA = 0; for (uint32 j = 32; j < 64; j = j + 1) { wantA = wantA + j; } }
            uint32 wantB = 1000;
            if ((t / 16) % 2 == 1) {
                uint32 base = (t / 32) * 32 + 16;
                wantB = 0;
                for (uint32 j = base; j < base + 16; j = j + 1) { wantB = wantB + j; }
            }
            if (ha[t] != wantA) { bad = bad + 1; }
            if (hb[t] != wantB) { bad = bad + 100; }
        }
        return bad;
    }
}
)CJ";

}  // namespace

// 9.2.7: a branch on `t / 32` is the same for every slot of an invocation and runs unmasked; one on `t / 16` splits
// a wave, runs under masks, and its reduce sums the lanes that took the arm.
TEST(XpuVulkanLockstep, aWaveIndexBranchIsUniformAndAHalfWaveBranchIsMasked) {
    if (!lockstepOnLlvmpipe()) GTEST_SKIP() << "no llvmpipe with 8-lane subgroups";
    CajetaJit::Options opts;
    opts.xpuBackends = {cajeta::xpu::Backend::Spirv};
    testing::internal::CaptureStderr();
    auto jit = CajetaJit::compile(kQuotientSource, "test.Q", opts);
    std::string compileText = testing::internal::GetCapturedStderr();
    ASSERT_NE(jit, nullptr) << compileText;
    auto run = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(run, nullptr);
    const int32_t got = run();
    lockstepOff();
    EXPECT_NE(compileText.find("byWave$v8: lockstep"), std::string::npos) << compileText;
    EXPECT_NE(compileText.find("byHalf$v8: lockstep"), std::string::npos) << compileText;
    EXPECT_EQ(got, 0) << "1 per wrong byWave cell, 100 per wrong byHalf cell\n" << compileText;
}

namespace {

const char* kLaneLoopSource = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Wave;
import cajeta.xpu.XpuLaunchException;
public class L {
    @Kernel
    @Wave(width = 32)
    public static void laneLoop(KernelBuffer<uint32> out, KernelBuffer<uint32> in) {
        uint32 g = KernelThread.globalIdX();
        uint32 lane = Wave.laneId();
        uint32 acc = 0;
        uint32 j = 0;
        while (j < lane) {
            acc = acc + Wave.shuffleSync(in[g] + j, 31 - j % 2);
            j = j + 1;
        }
        out[g] = acc;
    }
    // -2 refused, else the wrong cells of a 64-thread block; lanes 31 and 30, the ones read, stay in the loop.
    public static int32 run() {
        uint32[] h = heap uint32[64];
        for (uint32 i = 0; i < 64; i = i + 1) { h[i] = i * 3 + 1; }
        KernelBuffer<uint32> x = heap KernelBuffer<uint32>(64);
        KernelBuffer<uint32> y = heap KernelBuffer<uint32>(64);
        x.upload(h);
        KernelStream s #= KernelStream.current();
        try {
            laneLoop.launch(s, grid: [1], block: [64])(y, x);
            s.sync();
        } catch (XpuLaunchException ex) {
            return -2;
        }
        uint32[] r = heap uint32[64];
        y.download(r);
        int32 bad = 0;
        for (uint32 t = 0; t < 64; t = t + 1) {
            uint32 want = 0;
            for (uint32 j = 0; j < t % 32; j = j + 1) { want = want + h[(t / 32) * 32 + 31 - j % 2] + j; }
            if (r[t] != want) { bad = bad + 1; }
        }
        return bad;
    }
}
)CJ";

}  // namespace

// 9.2.7: a loop whose header exit is lane-divergent and whose body holds a wave verb runs under masks in lockstep.
TEST(XpuVulkanLockstep, aLaneCountedLoopWithAVerbRunsMasked) {
    if (!lockstepOnLlvmpipe()) GTEST_SKIP() << "no llvmpipe with 8-lane subgroups";
    CajetaJit::Options opts;
    opts.xpuBackends = {cajeta::xpu::Backend::Spirv};
    testing::internal::CaptureStderr();
    auto jit = CajetaJit::compile(kLaneLoopSource, "test.L", opts);
    std::string compileText = testing::internal::GetCapturedStderr();
    ASSERT_NE(jit, nullptr) << compileText;
    auto run = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(run, nullptr);
    const int32_t got = run();
    lockstepOff();
    EXPECT_NE(compileText.find("laneLoop$v8: lockstep"), std::string::npos) << compileText;
    EXPECT_EQ(got, 0) << "-2 refused, else the wrong cells\n" << compileText;
}

namespace {

const char* kTileProbeSource = R"CJ(
package test;
import cajeta.xpu.CooperativeMatrix;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.XpuLaunchException;
public class T {
    @Kernel @Wave(width = 32) @Occupancy(maxThreads = 32)
    public static void vS8(KernelBuffer<int32> c, KernelBuffer<int8> a, KernelBuffer<int8> b) {
        CooperativeMatrix<int8,16,16,0> ma;
        CooperativeMatrix<int8,16,16,1> mb;
        CooperativeMatrix<int32,16,16,2> mc;
        ma.load(a, 0, 0, 16);
        mb.load(b, 0, 0, 16);
        mc.splat(0);
        mc.mma(ma, mb);
        mc.store(c, 0, 0, 16);
    }
    @Kernel @Wave(width = 32) @Occupancy(maxThreads = 32)
    public static void vLoop(KernelBuffer<int32> c, KernelBuffer<int8> a, KernelBuffer<int8> b, int32 steps) {
        CooperativeMatrix<int32,16,16,2> mc;
        mc.splat(0);
        int32 st = 0;
        while (st < steps) {
            CooperativeMatrix<int8,16,16,0> ma;
            CooperativeMatrix<int8,16,16,1> mb;
            ma.load(a, 0, 0, 16);
            mb.load(b, 0, 0, 16);
            mc.mma(ma, mb);
            st = st + 1;
        }
        mc.store(c, 0, 0, 16);
    }
    @Kernel @Wave(width = 32) @Occupancy(maxThreads = 32)
    public static void vIf(KernelBuffer<int32> c, KernelBuffer<int8> a, KernelBuffer<int8> b, uint32 lim) {
        uint32 lane = KernelThread.x();
        CooperativeMatrix<int32,16,16,2> mc;
        mc.splat(0);
        if (lane < lim) {
            CooperativeMatrix<int8,16,16,0> ma;
            CooperativeMatrix<int8,16,16,1> mb;
            ma.load(a, 0, 0, 16);
            mb.load(b, 0, 0, 16);
            mc.mma(ma, mb);
        }
        mc.store(c, 0, 0, 16);
    }
    static int32 av(int32 i, int32 k) { return (i + 2 * k) % 7 - 3; }
    static int32 bv(int32 k, int32 j) { return (3 * k + j) % 5 - 2; }
    // The cells of `c` that are not `times` x A B.
    static int32 wrong(KernelBuffer<int32> c, int32 times) {
        int32[] hc = heap int32[256];
        c.download(hc);
        int32 bad = 0;
        for (int32 i = 0; i < 16; i = i + 1) {
            for (int32 j = 0; j < 16; j = j + 1) {
                int32 want = 0;
                for (int32 k = 0; k < 16; k = k + 1) { want = want + T.av(i, k) * T.bv(k, j); }
                if (hc[i * 16 + j] != times * want) { bad = bad + 1; }
            }
        }
        return bad;
    }
    // -2 refused, else wrong cells: vS8, vLoop at 1 and 3 steps, vIf with every lane taking the branch.
    public static int32 run() {
        int8[] sa = heap int8[256];
        int8[] sb = heap int8[256];
        for (int32 i = 0; i < 16; i = i + 1) {
            for (int32 k = 0; k < 16; k = k + 1) { sa[i * 16 + k] = (int8) T.av(i, k); sb[i * 16 + k] = (int8) T.bv(i, k); }
        }
        KernelBuffer<int8> a = heap KernelBuffer<int8>(256);
        KernelBuffer<int8> b = heap KernelBuffer<int8>(256);
        KernelBuffer<int32> c1 = heap KernelBuffer<int32>(256);
        KernelBuffer<int32> c2 = heap KernelBuffer<int32>(256);
        KernelBuffer<int32> c3 = heap KernelBuffer<int32>(256);
        KernelBuffer<int32> c4 = heap KernelBuffer<int32>(256);
        a.upload(sa);
        b.upload(sb);
        KernelStream s #= KernelStream.current();
        try {
            vS8.launch(s, grid: [1], block: [32])(c1, a, b);
            vLoop.launch(s, grid: [1], block: [32])(c2, a, b, 1);
            vLoop.launch(s, grid: [1], block: [32])(c3, a, b, 3);
            vIf.launch(s, grid: [1], block: [32])(c4, a, b, 64);
            s.sync();
        } catch (XpuLaunchException e) {
            return -2;
        }
        return T.wrong(c1, 1) + T.wrong(c2, 1) + T.wrong(c3, 3) + T.wrong(c4, 1);
    }
}
)CJ";

}  // namespace

// 9.2.7.1: the cooperative-tile probes (straight-line, in a counted loop, under a branch every lane takes) run in
// lockstep on 8-lane subgroups and match the host product.
TEST(XpuVulkanLockstep, theTileProbesRunInLockstepAndMatchTheHost) {
    if (!lockstepOnLlvmpipe()) GTEST_SKIP() << "no llvmpipe with 8-lane subgroups";
    CajetaJit::Options opts;
    opts.xpuBackends = {cajeta::xpu::Backend::Spirv};
    testing::internal::CaptureStderr();
    auto jit = CajetaJit::compile(kTileProbeSource, "test.T", opts);
    std::string compileText = testing::internal::GetCapturedStderr();
    ASSERT_NE(jit, nullptr) << compileText;
    auto run = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(run, nullptr);
    const int32_t got = run();
    lockstepOff();
    for (const char* k : {"vS8$v8: lockstep", "vLoop$v8: lockstep", "vIf$v8: lockstep"})
        EXPECT_NE(compileText.find(k), std::string::npos) << k << "\n" << compileText;
    EXPECT_EQ(got, 0) << "-2 refused, else the wrong cells\n" << compileText;
}
