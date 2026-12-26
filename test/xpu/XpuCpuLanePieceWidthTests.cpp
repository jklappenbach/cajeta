// Lane partials kept in a wide vector and combined by a piece over `Vector<float32,4>` become wide
// arithmetic on the cpu (kernel-patterns 10.2.1.5.8.4).
#include "gtest/gtest.h"

#include "../PortableEnv.h"   // setenv/unsetenv on MinGW

#include "../jit/JitTestHelper.h"
#include "KernelLoweringProbe.h"

#include "cajeta/compile/CajetaModule.h"
#include "cajeta/compile/Compiler.h"
#include "cajeta/method/Method.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/xpu/XpuTarget.h"
#include "cajeta/xpu/core/KernelManifest.h"
#include "cajeta/xpu/cpu/CpuRegistration.h"

#include "llvm/ADT/StringMap.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"

#include <algorithm>
#include <string>
#include <vector>

using cajeta_test::CajetaJit;

namespace {

/** A row sum over sixteen lane partials, each step through a lift and a combine over a cell of four. */
std::string source() {
    std::string steps, same;
    for (int l = 0; l < 16; ++l) {
        const std::string n = std::to_string(l);
        const std::string sep = l ? ", " : "";
        steps += "            Vector<float32,4> j" + n + " = M.combine(M.cell(px[" + n + "], py[" + n + "]), M.lift(x, i + " + n + "));\n";
        same += sep + "0.0f";
    }
    auto part = [&](const std::string& q) {
        std::string out;
        for (int l = 0; l < 16; ++l) out += (l ? ", j" : "j") + std::to_string(l) + "." + q;
        return out;
    };
    std::string total;
    for (int l = 0; l < 16; ++l) total += (l ? " + px[" : "px[") + std::to_string(l) + "]";
    return R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Vector;
public class M {
    @Device
    static Vector<float32,4> cell(float32 a, float32 b) { return heap Vector<float32,4>(a, b, 0.0f, 0.0f); }
    @Device
    static Vector<float32,4> lift(KernelBuffer<float32> x, uint32 i) { return M.cell(x[i], 0.0f); }
    @Device
    static Vector<float32,4> combine(Vector<float32,4> a, Vector<float32,4> b) { return M.cell(a.x + b.x, 0.0f); }
    @Kernel(targets = {"cpu"})
    public static void sum(KernelBuffer<float32> y, KernelBuffer<float32> x, uint32 n) {
        Vector<float32,16> px = heap Vector<float32,16>()CJ" + same + R"CJ();
        Vector<float32,16> py = px;
        uint32 i = 0;
        while (i + 16 <= n) {
)CJ" + steps + "            px = heap Vector<float32,16>(" + part("x") + ");\n" +
           "            py = heap Vector<float32,16>(" + part("y") + ");\n" + R"CJ(
            i = i + 16;
        }
        y[0] = )CJ" + total + R"CJ(;
    }
    public static int32 run() {
        int64 n = 1024L;
        float32[] xh = heap float32[n];
        int64 i = 0L;
        while (i < n) { xh[i] = (float32) (i % 13L); i = i + 1L; }
        float32 want = 0.0f;
        i = 0L;
        while (i < n) { want = want + xh[i]; i = i + 1L; }
        KernelBuffer<float32> x = heap KernelBuffer<float32>((uint64) n);
        KernelBuffer<float32> y = heap KernelBuffer<float32>((uint64) 1L);
        x.upload(xh);
        KernelStream s #= KernelStream.current();
        sum.launch(s, grid: [1], block: [1])(y, x, (uint32) n);
        s.sync();
        float32[] got = heap float32[1];
        y.download(got);
        if (got[0L] != want) { return 1; }
        return 0;
    }
}
)CJ";
}

/** Dot products over whole vectors: lanes are read out to be broadcast or stored, never put back one by one. */
std::string wholeVectorSource() {
    std::string dots, tail;
    for (int c = 0; c < 4; ++c) {
        const std::string n = std::to_string(c);
        dots += "            Vector<int32,8> g" + n + " = x.vload<32>(xo + 64L * " + n + "L + 32L).asWords();\n"
                "            int32 z" + n + " = g" + n + "[1] * 128;\n"
                "            Vector<int32,1> w" + n + " = x.vload<4>(xo + 64L * " + n + "L).asWords();\n"
                "            int32 b" + n + " = w" + n + "[0];\n"
                "            Vector<int8,32> a" + n + " = heap Vector<int32,8>(" + [&] { std::string t; for (int l = 0; l < 8; ++l) t += (l ? ", b" : "b") + n; return t; }() + ").asBytes();\n"
                "            Vector<int32,8> d" + n + " = r.dotAccum(a" + n + ", zero) - heap Vector<int32,8>(" + [&] { std::string t; for (int l = 0; l < 8; ++l) t += (l ? ", z" : "z") + n; return t; }() + ");\n"
                "            acc" + n + " = acc" + n + " + d" + n + ".toF32();\n";
        for (int l = 0; l < 8; ++l) {
            const std::string at = std::to_string(c * 8 + l);
            tail += "        y[" + at + "] = y[" + at + "] + acc" + n + "[" + std::to_string(l) + "];\n";
        }
    }
    return R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Vector;
public class M {
    @Kernel(targets = {"cpu"})
    public static void sum(KernelBuffer<float32> y, KernelBuffer<int8> x, KernelBuffer<int8> w, uint32 n) {
        Vector<int32,8> zero = heap Vector<int32,8>(0, 0, 0, 0, 0, 0, 0, 0);
        Vector<float32,8> acc0 = zero.toF32();
        Vector<float32,8> acc1 = acc0;
        Vector<float32,8> acc2 = acc0;
        Vector<float32,8> acc3 = acc0;
        uint32 i = 0;
        while (i < n) {
            int64 xo = (int64) i * 256L;
            Vector<uint8,32> r = w.vload<32>((int64) i * 32L).asUnsigned();
)CJ" + dots + "            i = i + 1;\n        }\n" + tail + "    }\n}\n";
}

/** Sixteen neighbouring columns, each keeping its first element equal to a target: lanes that are compared and chosen between, never added. */
std::string carryingSource() {
    std::string made, next, zero;
    for (int l = 0; l < 16; ++l) {
        const std::string n = std::to_string(l), sep = l ? ", " : "";
        made += sep + "M.out(x[at + " + n + "L], t, M.cell(px[" + n + "]))";
        next += sep + "M.next(x[at + " + n + "L], t, M.cell(px[" + n + "]))";
        zero += sep + "0.0f";
    }
    return R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Vector;
public class M {
    @Device
    static Vector<float32,4> cell(float32 a) { return heap Vector<float32,4>(a, 0.0f, 0.0f, 0.0f); }
    @Device
    static float32 out(float32 v, float32 t, Vector<float32,4> c) {
        if (c.x == 0.0f && v == t) { return t; }
        return 0.0f;
    }
    @Device
    static Vector<float32,4> carry(float32 v, float32 t, Vector<float32,4> c) {
        if (v == t) { return M.cell(1.0f); }
        return c;
    }
    @Device
    static float32 next(float32 v, float32 t, Vector<float32,4> c) {
        Vector<float32,4> j = M.carry(v, t, c);
        return j.x;
    }
    @Kernel(targets = {"cpu"})
    public static void sum(KernelBuffer<float32> y, KernelBuffer<float32> x, uint32 n, float32 t) {
        Vector<float32,16> px = heap Vector<float32,16>()CJ" + zero + R"CJ();
        uint32 i = 0;
        while (i < n) {
            int64 at = (int64) i * 16L;
            Vector<float32,16> made = heap Vector<float32,16>()CJ" + made + ");\n"
           "            px = heap Vector<float32,16>(" + next + ");\n" + R"CJ(
            y.vstore(at, made);
            i = i + 1;
        }
    }
}
)CJ";
}

/** Whole-vector squares, then a scan of the lanes for the largest: lanes are compared, and one number is chosen. */
std::string scanSource() {
    std::string scan;
    for (int l = 0; l < 16; ++l) scan += "        if (acc[" + std::to_string(l) + "] > best) { best = acc[" + std::to_string(l) + "]; }\n";
    std::string zero, all;
    for (int l = 0; l < 16; ++l) { zero += l ? ", 0.0f" : "0.0f"; all += l ? ", best" : "best"; }
    return R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Vector;
public class M {
    @Kernel(targets = {"cpu"})
    public static void sum(KernelBuffer<float32> y, KernelBuffer<float32> x, uint32 n) {
        Vector<float32,16> acc = heap Vector<float32,16>()CJ" + zero + R"CJ();
        uint32 i = 0;
        while (i < n) {
            Vector<float32,16> v = x.vload<16>((int64) i * 16L);
            acc = acc + v * v;
            i = i + 1;
        }
        float32 best = 0.0f;
)CJ" + scan + "        Vector<float32,16> scale = heap Vector<float32,16>(" + all + R"CJ();
        i = 0;
        while (i < n) {
            y.vstore((int64) i * 16L, x.vload<16>((int64) i * 16L) * scale);
            i = i + 1;
        }
    }
}
)CJ";
}

/** Registers `sum` of `text` for the cpu in `host`; false when it did not register. */
bool registerSum(const std::string& text, llvm::Module& host) {
    cajeta::Compiler compiler;
    auto module = cajeta::xpu::probe::compileForInspection(compiler, text);
    cajeta::MethodPtr k;
    for (auto& [name, m] : module->getStructures()["test.M"]->getMethods())
        if (m && m->getName() == "sum") k = m;
    if (!k) return false;
    std::vector<cajeta::xpu::KernelManifest> out;
    cajeta::xpu::cpu::emitKernelRegistration({k}, host, "", &out);
    return out.size() == 1;
}

/** The printed cpu code of `sum`; empty when it did not register. */
std::string codeOf(const std::string& text) {
    llvm::LLVMContext ctx;
    llvm::Module host("xpu_lane_piece", ctx);
    if (!registerSum(text, host)) return "";
    std::string printed;
    llvm::raw_string_ostream os(printed);
    host.print(os, nullptr);
    return printed;
}

/** The widest float add in the cpu wrapper of `sum`; 0 when it did not register. */
unsigned widestAdd() {
    llvm::LLVMContext ctx;
    llvm::Module host("xpu_lane_piece", ctx);
    if (!registerSum(source(), host)) return 0;
    unsigned widest = 0;
    for (auto& f : host)
        for (auto& in : llvm::instructions(f))
            if (in.getOpcode() == llvm::Instruction::FAdd) {
                unsigned w = 1;
                if (auto* v = llvm::dyn_cast<llvm::FixedVectorType>(in.getType())) w = v->getNumElements();
                widest = std::max(widest, w);
            }
    return widest;
}

/** The widest float compare in the cpu wrapper of `carryingSource`; 0 when it did not register. */
unsigned widestCompare() {
    llvm::LLVMContext ctx;
    llvm::Module host("xpu_lane_piece", ctx);
    if (!registerSum(carryingSource(), host)) return 0;
    unsigned widest = 0;
    for (auto& f : host)
        for (auto& in : llvm::instructions(f))
            if (auto* c = llvm::dyn_cast<llvm::FCmpInst>(&in)) {
                unsigned w = 1;
                if (auto* v = llvm::dyn_cast<llvm::FixedVectorType>(c->getOperand(0)->getType())) w = v->getNumElements();
                widest = std::max(widest, w);
            }
    return widest;
}

/** Float lanes in this host's widest vector register. */
unsigned hostLanes() {
    const auto feats = llvm::sys::getHostCPUFeatures();
    if (feats.lookup("avx512f")) return 16;
    if (feats.lookup("avx")) return 8;
    return 4;
}

} // namespace

TEST(XpuCpuLanePieceWidth, partialsCombinedByAPieceAddAsWideAsTheHost) {
    if (hostLanes() < 8) GTEST_SKIP() << "a cell of four is as wide as this host's vectors";
    EXPECT_GE(widestAdd(), 8u) << "sixteen lane partials added a cell at a time";
}

/** The control: without the fold the test above fails, so it still measures the fold. */
TEST(XpuCpuLanePieceWidth, withoutTheFoldTheAddsStayNarrow) {
    setenv("CAJETA_XPU_FAULT", "pack-before-folding", 1);
    const unsigned widest = widestAdd();
    unsetenv("CAJETA_XPU_FAULT");
    EXPECT_GE(widest, 1u);
    EXPECT_LT(widest, 8u);
}

/** Lanes compared and chosen between pack as lanes that are added do. */
TEST(XpuCpuLanePieceWidth, lanesComparedByAPieceCompareAsWideAsTheHost) {
    if (hostLanes() < 8) GTEST_SKIP() << "a cell of four is as wide as this host's vectors";
    EXPECT_GE(widestCompare(), 8u) << "sixteen lanes compared one at a time";
}

/** Folding a kernel with no lane arithmetic only reorders it, which cost an int8 matmul 3.5%. */
TEST(XpuCpuLanePieceWidth, aKernelOverWholeVectorsKeepsItsCode) {
    const std::string now = codeOf(wholeVectorSource());
    setenv("CAJETA_XPU_FAULT", "pack-before-folding", 1);
    const std::string before = codeOf(wholeVectorSource());
    unsetenv("CAJETA_XPU_FAULT");
    ASSERT_FALSE(now.empty());
    EXPECT_TRUE(now == before) << "the fold changed a kernel it has nothing to give";
}

/** A scan over a vector's lanes chooses one number, so its kernel keeps its code. */
TEST(XpuCpuLanePieceWidth, aScanForTheLargestLaneKeepsItsCode) {
    const std::string now = codeOf(scanSource());
    setenv("CAJETA_XPU_FAULT", "pack-before-folding", 1);
    const std::string before = codeOf(scanSource());
    unsetenv("CAJETA_XPU_FAULT");
    ASSERT_FALSE(now.empty());
    EXPECT_TRUE(now == before) << "the fold changed a kernel it has nothing to give";
}

TEST(XpuCpuLanePieceWidth, theSumIsRight) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    auto jit = CajetaJit::compile(source(), "test.M", o);
    ASSERT_TRUE(jit);
    auto fn = jit->lookup<int (*)()>("run");
    ASSERT_TRUE(fn);
    EXPECT_EQ(fn(), 0);
}
