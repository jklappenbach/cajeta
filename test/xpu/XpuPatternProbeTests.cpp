// What the kernel pattern library needs from the language: a kernel templated over piece, view and
// contract marker; a wave width from a template argument; nested stage templates fused into one
// kernel (kernel-patterns 1.1.1 to 1.1.3).
#include "gtest/gtest.h"

#include "../jit/JitTestHelper.h"
#include "../PortableEnv.h"
#include "XpuDeviceTestUtil.h"
#include "KernelLoweringProbe.h"

#include "cajeta/compile/CajetaModule.h"
#include "cajeta/compile/Compiler.h"
#include "cajeta/error/Exception.h"
#include "cajeta/method/Method.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/xpu/XpuTarget.h"
#include "cajeta/xpu/core/KernelManifest.h"
#include "cajeta/xpu/cpu/CpuRegistration.h"

#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

using cajeta_test::CajetaJit;

namespace {

const char* kTripleSource = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
public final class Twice {
    @Device
    public static int32 apply(int32 v) { return v * 2; }
}
public final class Thrice {
    @Device
    public static int32 apply(int32 v) { return v * 3; }
}
public final class Rows {
    @Device
    public static int32 load(KernelBuffer<int32> x, int64 i) { return x[i]; }
}
public final class EveryOther {
    @Device
    public static int32 load(KernelBuffer<int32> x, int64 i) { return x[2L * i]; }
}
public final class Plus {
    @Device
    public static int32 kind() { return 0; }
}
public final class Flip {
    @Device
    public static int32 kind() { return 1; }
}
@Instantiate({Probe<Twice, Rows, Plus>, Probe<Thrice, EveryOther, Flip>})
public final class Probe<P, V, O> {
    public Probe() { return; }

    @Kernel
    public static void run(KernelBuffer<int32> y, KernelBuffer<int32> x, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) {
            int32 acc = 0;
            uint32 k = 0;
            while (k < 4) {
                int32 v = P.apply(V.load(x, (int64) (i * 4 + k)));
                if (O.kind() == 0) { acc = acc + v; } else { acc = acc ^ v; }
                k = k + 1;
            }
            y[(int64) i] = acc;
        }
    }

    public int32 at(int32 k) {
        int32[] xh = heap int32[1024L];
        int64 i = 0L;
        while (i < 1024L) { xh[i] = (int32) (i % 7L); i = i + 1L; }
        KernelBuffer<int32> x = heap KernelBuffer<int32>((uint64) 1024L);
        KernelBuffer<int32> y = heap KernelBuffer<int32>((uint64) 64L);
        x.upload(xh);
        KernelStream s #= KernelStream.current();
        run.launch(s, grid: [1], block: [64])(y, x, 64);
        s.sync();
        int32[] got = heap int32[64L];
        y.download(got);
        return got[k];
    }
}
public class M {
    public static int32 run() {
        Probe<Twice, Rows, Plus> a #= heap Probe<Twice, Rows, Plus>();
        Probe<Thrice, EveryOther, Flip> b #= heap Probe<Thrice, EveryOther, Flip>();
        return a.at(3) * 1000 + b.at(3);
    }
}
)CJ";

// Twice, Rows, Plus at 3: x[12..15] = 5,6,0,1, doubled and summed = 24.
// Thrice, EveryOther, Flip at 3: x[24,26,28,30] = 3,5,0,2, tripled 9,15,0,6, xor = 0.
constexpr int kTripleWant = 24 * 1000 + 0;

const char* kWidthSource = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Wave;
@Instantiate({Wv<32>, Wv<64>})
public final class Wv<uint32 W> {
    public Wv() { return; }

    @Kernel
    @Wave(width = W)
    public static void run(KernelBuffer<uint32> y, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        uint32 lanes = Wave.reduceSum(1);
        if (i < n) { y[(int64) i] = lanes * 1000 + Wave.width(); }
    }

    public int32 at(int32 k) {
        KernelBuffer<uint32> y = heap KernelBuffer<uint32>((uint64) 64L);
        KernelStream s #= KernelStream.current();
        run.launch(s, grid: [1], block: [64])(y, 64);
        s.sync();
        uint32[] got = heap uint32[64L];
        y.download(got);
        return (int32) got[k];
    }
}
public final class Lit {
    public Lit() { return; }

    @Kernel
    @Wave(width = 32)
    public static void run32(KernelBuffer<uint32> y, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        uint32 lanes = Wave.reduceSum(1);
        if (i < n) { y[(int64) i] = lanes * 1000 + Wave.width(); }
    }

    @Kernel
    @Wave(width = 64)
    public static void run64(KernelBuffer<uint32> y, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        uint32 lanes = Wave.reduceSum(1);
        if (i < n) { y[(int64) i] = lanes * 1000 + Wave.width(); }
    }

    public int32 at(int32 w, int32 k) {
        KernelBuffer<uint32> y = heap KernelBuffer<uint32>((uint64) 64L);
        KernelStream s #= KernelStream.current();
        if (w == 32) { run32.launch(s, grid: [1], block: [64])(y, 64); }
        else { run64.launch(s, grid: [1], block: [64])(y, 64); }
        s.sync();
        uint32[] got = heap uint32[64L];
        y.download(got);
        return (int32) got[k];
    }
}
public class M {
    public static int32 narrow() { Wv<32> a #= heap Wv<32>(); return a.at(40); }
    public static int32 wide() { Wv<64> b #= heap Wv<64>(); return b.at(40); }
    public static int32 lit32() { Lit l #= heap Lit(); return l.at(32, 40); }
    public static int32 lit64() { Lit l #= heap Lit(); return l.at(64, 40); }
}
)CJ";

const char* kChainSource = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
public final class Sq {
    @Device
    public static float32 apply(float32 v) { return v * v; }
}
public final class Add {
    @Device
    public static float32 combine(float32 a, float32 b) { return a + b; }
}
public final class MapStage<F> {
    @Device
    public static float32 at(KernelBuffer<float32> x, int64 i) { return F.apply(x[i]); }
}
public final class SumStage<R> {
    @Device
    public static float32 step(float32 acc, float32 v) { return R.combine(acc, v); }
}
@Instantiate({Chain<MapStage<Sq>, SumStage<Add>>})
public final class Chain<S, T> {
    public Chain() { return; }

    @Kernel
    public static void run(KernelBuffer<float32> y, KernelBuffer<float32> x, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) {
            float32 acc = 0.0f;
            uint32 k = 0;
            while (k < 4) { acc = T.step(acc, S.at(x, (int64) (i * 4 + k))); k = k + 1; }
            y[(int64) i] = acc;
        }
    }

    public int32 at(int32 k) {
        float32[] xh = heap float32[256L];
        int64 i = 0L;
        while (i < 256L) { xh[i] = (float32) (i % 5L); i = i + 1L; }
        KernelBuffer<float32> x = heap KernelBuffer<float32>((uint64) 256L);
        KernelBuffer<float32> y = heap KernelBuffer<float32>((uint64) 64L);
        x.upload(xh);
        KernelStream s #= KernelStream.current();
        run.launch(s, grid: [1], block: [64])(y, x, 64);
        s.sync();
        float32[] got = heap float32[64L];
        y.download(got);
        return (int32) got[k];
    }
}
public class M {
    public static int32 run() {
        Chain<MapStage<Sq>, SumStage<Add>> c #= heap Chain<MapStage<Sq>, SumStage<Add>>();
        return c.at(3);
    }
}
)CJ";

// At 3: x[12..15] = 2,3,4,0, squares 4,9,16,0, sum 29.
constexpr int kChainWant = 29;

int runSource(const char* source, const char* entry, cajeta::xpu::Backend backend) {
    CajetaJit::Options o;
    o.xpuBackends = {backend};
    auto jit = CajetaJit::compile(source, "test.M", o);
    if (!jit) return -2;
    auto fn = jit->lookup<int (*)()>(entry);
    return fn ? fn() : -2;
}

// A width from a template argument must behave as the same width written as a literal.
void expectTemplateWidthMatchesLiteral(cajeta::xpu::Backend backend) {
    CajetaJit::Options o;
    o.xpuBackends = {backend};
    auto jit = CajetaJit::compile(kWidthSource, "test.M", o);
    ASSERT_TRUE(jit);
    int got[4] = {0, 0, 0, 0};
    const char* names[4] = {"narrow", "wide", "lit32", "lit64"};
    for (int i = 0; i < 4; ++i) {
        auto fn = jit->lookup<int (*)()>(names[i]);
        ASSERT_NE(fn, nullptr) << names[i];
        got[i] = fn();
    }
    SCOPED_TRACE("narrow " + std::to_string(got[0]) + " wide " + std::to_string(got[1]) + " lit32 "
                 + std::to_string(got[2]) + " lit64 " + std::to_string(got[3]));
    std::fprintf(stderr, "WIDTHS narrow %d wide %d lit32 %d lit64 %d\n", got[0], got[1], got[2], got[3]);
    EXPECT_EQ(got[0], got[2]) << "template 32 against literal 32";
    EXPECT_EQ(got[1], got[3]) << "template 64 against literal 64";
    EXPECT_NE(got[2], got[3]) << "literal 32 and 64 report the same wave: " << got[2];
}

struct BlockFacts {
    int blocks = 0;
    int calls = 0;
    std::map<std::string, int> xors;
    std::string callees;
};

// The cpu block functions of every `run` kernel in classes whose name starts with `prefix`, without bounds
// checks, which are calls and blocks of their own.
BlockFacts cpuBlockFacts(const char* source, const std::string& prefix) {
    BlockFacts facts;
    cajeta::Compiler compiler;
    compiler.getMutableFlags().bounds = cajeta::BoundsCheck::Off;
    auto module = cajeta::xpu::probe::compileForInspection(compiler, source);
    if (!module) return facts;
    std::vector<cajeta::MethodPtr> kernels;
    for (auto& [canon, klass] : module->getStructures()) {
        if (canon.rfind(prefix, 0) != 0 || !klass) continue;
        for (auto& [k, m] : klass->getMethods())
            if (m && m->getName() == "run") kernels.push_back(m);
    }
    llvm::LLVMContext ctx;
    llvm::Module host("xpu_pattern_probe_host", ctx);
    std::vector<cajeta::xpu::KernelManifest> out;
    cajeta::xpu::cpu::emitKernelRegistration(kernels, host, "", &out);
    for (llvm::Function& f : host) {
        if (!f.getName().starts_with("__cajeta_xpu_cpu_block.")) continue;
        ++facts.blocks;
        int x = 0;
        for (llvm::BasicBlock& bb : f)
            for (llvm::Instruction& in : bb) {
                if (auto* b = llvm::dyn_cast<llvm::BinaryOperator>(&in))
                    if (b->getOpcode() == llvm::Instruction::Xor && b->getType()->isIntegerTy(32)) ++x;
                if (auto* c = llvm::dyn_cast<llvm::CallInst>(&in))
                    if (llvm::Function* callee = c->getCalledFunction())
                        if (!callee->isIntrinsic()) {
                            ++facts.calls;
                            facts.callees += callee->getName().str() + " ";
                        }
            }
        facts.xors[f.getName().str()] = x;
    }
    return facts;
}

std::string compileError(const char* source, const std::string& prefix) {
    cajeta::Compiler compiler;
    try {
        auto module = cajeta::xpu::probe::compileForInspection(compiler, source);
        if (!module) return "did not compile";
        std::vector<cajeta::MethodPtr> kernels;
        for (auto& [canon, klass] : module->getStructures()) {
            if (canon.rfind(prefix, 0) != 0 || !klass) continue;
            for (auto& [k, m] : klass->getMethods())
                if (m && m->getName() == "run") kernels.push_back(m);
        }
        llvm::LLVMContext ctx;
        llvm::Module host("xpu_pattern_probe_host", ctx);
        std::vector<cajeta::xpu::KernelManifest> out;
        testing::internal::CaptureStderr();
        cajeta::xpu::cpu::emitKernelRegistration(kernels, host, "", &out);
        return testing::internal::GetCapturedStderr();
    } catch (cajeta::Exception& e) {
        return e.getMessage();
    } catch (const char* e) {
        return e;
    } catch (std::exception& e) {
        return e.what();
    }
}

// An accumulate kernel templated over its combine class: each class names one atomic.
const char* kCombineSource = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelThread;
public final class AddInto {
    @Device
    public static void into<T>(KernelBuffer<T> out, int64 at, T v) { out.atomicAdd(at, v); }
}
public final class MinInto {
    @Device
    public static void into<T>(KernelBuffer<T> out, int64 at, T v) { out.atomicMin(at, v); }
}
public final class CasInto {
    @Device
    public static void into<T>(KernelBuffer<T> out, int64 at, T v) {
        T seen = out[at];
        boolean done = false;
        while (!done) {
            T was = out.atomicCompareExchange(at, seen, seen + v);
            if (was == seen) { done = true; } else { seen = was; }
        }
    }
}
@Instantiate({Acc<AddInto>, Acc<MinInto>, Acc<CasInto>})
public final class Acc<K> {
    public Acc() { return; }

    @Kernel
    public static void run(KernelBuffer<int32> out, KernelBuffer<int32> x, KernelBuffer<int32> at, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) { K.into<int32>(out, (int64) at[i], x[i]); }
    }
}
)CJ";

// For each cpu block function of a `run` kernel under `prefix`: the atomics it holds, as
// "add", "min", "max" and "cas" words.
std::map<std::string, std::string> cpuAtomics(const char* source, const std::string& prefix) {
    std::map<std::string, std::string> found;
    cajeta::Compiler compiler;
    auto module = cajeta::xpu::probe::compileForInspection(compiler, source);
    if (!module) return found;
    std::vector<cajeta::MethodPtr> kernels;
    for (auto& [canon, klass] : module->getStructures()) {
        if (canon.rfind(prefix, 0) != 0 || !klass) continue;
        for (auto& [k, m] : klass->getMethods())
            if (m && m->getName() == "run") kernels.push_back(m);
    }
    llvm::LLVMContext ctx;
    llvm::Module host("xpu_pattern_probe_host", ctx);
    std::vector<cajeta::xpu::KernelManifest> out;
    cajeta::xpu::cpu::emitKernelRegistration(kernels, host, "", &out);
    for (llvm::Function& f : host) {
        if (!f.getName().starts_with("__cajeta_xpu_cpu_block.")) continue;
        std::string& ops = found[f.getName().str()];
        for (llvm::BasicBlock& bb : f)
            for (llvm::Instruction& in : bb) {
                if (auto* a = llvm::dyn_cast<llvm::AtomicRMWInst>(&in)) {
                    auto op = a->getOperation();
                    if (op == llvm::AtomicRMWInst::Add) ops += "add ";
                    else if (op == llvm::AtomicRMWInst::Min || op == llvm::AtomicRMWInst::UMin) ops += "min ";
                    else if (op == llvm::AtomicRMWInst::Max || op == llvm::AtomicRMWInst::UMax) ops += "max ";
                    else ops += "other ";
                }
                if (llvm::isa<llvm::AtomicCmpXchgInst>(&in)) ops += "cas ";
            }
    }
    return found;
}

} // namespace

TEST(XpuPatternProbe, aKernelOverPieceViewAndMarkerRunsOnCpu) {
    EXPECT_EQ(runSource(kTripleSource, "run", cajeta::xpu::Backend::Cpu), kTripleWant);
}

TEST(XpuPatternProbe, aKernelOverPieceViewAndMarkerRunsOnAmdgpu) {
    CAJETA_SKIP_IF_NO_HIP();
    EXPECT_EQ(runSource(kTripleSource, "run", cajeta::xpu::Backend::Amdgpu), kTripleWant);
}

TEST(XpuPatternProbe, aKernelOverPieceViewAndMarkerRunsOnVulkan) {
    CAJETA_SKIP_IF_NO_VULKAN();
    EXPECT_EQ(runSource(kTripleSource, "run", cajeta::xpu::Backend::Spirv), kTripleWant);
}

TEST(XpuPatternProbe, aMarkerSelectsItsCodePathWithTheOtherPathGone) {
    BlockFacts facts = cpuBlockFacts(kTripleSource, "test.Probe<");
    ASSERT_EQ(facts.blocks, 2);
    EXPECT_EQ(facts.calls, 0) << facts.callees;
    int with = 0, without = 0;
    for (auto& [name, x] : facts.xors) (x > 0 ? with : without) += 1;
    EXPECT_EQ(with, 1);
    EXPECT_EQ(without, 1);
}

TEST(XpuPatternProbe, aWaveWidthFromATemplateArgumentBuildsAtBothWidthsOnCpu) {
    expectTemplateWidthMatchesLiteral(cajeta::xpu::Backend::Cpu);
}

TEST(XpuPatternProbe, aWaveWidthFromATemplateArgumentBuildsAtBothWidthsOnVulkan) {
    CAJETA_SKIP_IF_NO_VULKAN();
    expectTemplateWidthMatchesLiteral(cajeta::xpu::Backend::Spirv);
}

TEST(XpuPatternProbe, aWaveWidthFromATemplateArgumentBuildsAtBothWidthsOnAmdgpu) {
    CAJETA_SKIP_IF_NO_HIP();
    expectTemplateWidthMatchesLiteral(cajeta::xpu::Backend::Amdgpu);
}

TEST(XpuPatternProbe, aWaveWidthThatIsNotAConstantIsRefused) {
    std::string source = kWidthSource;
    const std::string from = "@Wave(width = W)";
    source.replace(source.find(from), from.size(), "@Wave(width = Q)");
    const std::string why = compileError(source.c_str(), "test.Wv<");
    EXPECT_NE(why.find("@Wave(width = Q)"), std::string::npos) << why;
    EXPECT_NE(why.find("compile-time constant"), std::string::npos) << why;
}

TEST(XpuPatternProbe, nestedStageTemplatesRunAsOneKernelOnCpu) {
    EXPECT_EQ(runSource(kChainSource, "run", cajeta::xpu::Backend::Cpu), kChainWant);
}

TEST(XpuPatternProbe, nestedStageTemplatesRunAsOneKernelOnAmdgpu) {
    CAJETA_SKIP_IF_NO_HIP();
    EXPECT_EQ(runSource(kChainSource, "run", cajeta::xpu::Backend::Amdgpu), kChainWant);
}

TEST(XpuPatternProbe, nestedStageTemplatesRunAsOneKernelOnVulkan) {
    CAJETA_SKIP_IF_NO_VULKAN();
    EXPECT_EQ(runSource(kChainSource, "run", cajeta::xpu::Backend::Spirv), kChainWant);
}

TEST(XpuPatternProbe, nestedStagesAreInlinedIntoTheKernel) {
    BlockFacts facts = cpuBlockFacts(kChainSource, "test.Chain<");
    ASSERT_EQ(facts.blocks, 1);
    EXPECT_EQ(facts.calls, 0) << facts.callees;
}

// kernel-patterns 6.1.2: a kernel templated over its combine class holds that class's atomic
// and no other.
TEST(XpuPatternProbe, aCombineClassPutsItsOwnAtomicInTheKernel) {
    auto found = cpuAtomics(kCombineSource, "test.Acc<");
    ASSERT_EQ(found.size(), 3u);
    int add = 0, min = 0, cas = 0;
    for (auto& [name, ops] : found) {
        SCOPED_TRACE(name + ": " + ops);
        if (name.find("AddInto") != std::string::npos) { ++add; EXPECT_NE(ops.find("add"), std::string::npos); EXPECT_EQ(ops.find("cas"), std::string::npos); EXPECT_EQ(ops.find("min"), std::string::npos); }
        if (name.find("MinInto") != std::string::npos) { ++min; EXPECT_NE(ops.find("min"), std::string::npos); EXPECT_EQ(ops.find("cas"), std::string::npos); EXPECT_EQ(ops.find("add"), std::string::npos); }
        if (name.find("CasInto") != std::string::npos) { ++cas; EXPECT_NE(ops.find("cas"), std::string::npos); EXPECT_EQ(ops.find("add"), std::string::npos); EXPECT_EQ(ops.find("min"), std::string::npos); }
    }
    EXPECT_EQ(add, 1);
    EXPECT_EQ(min, 1);
    EXPECT_EQ(cas, 1);
}
