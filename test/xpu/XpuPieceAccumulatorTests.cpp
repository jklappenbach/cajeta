// kernel-patterns spec 16.7: a piece whose functions disagree on the accumulator type is refused,
// naming the piece, the function and both types.
#include "gtest/gtest.h"

#include <string>

#include "../jit/JitTestHelper.h"
#include "cajeta/xpu/XpuTarget.h"

using cajeta_test::CajetaJit;

namespace {

const char* kFoldPre = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
public final class Sum {
    @Device public static float32 identity() { return 0.0f; }
    @Device public static float32 lift(float32 v, int64 i) { return v; }
    @Device public static float32 combine(float32 a, float32 b) { return a + b; }
}
public final class Count {
    @Device public static int64 identity() { return 0L; }
    @Device public static int64 lift(float32 v, int64 i) { return 1L; }
    @Device public static int64 combine(int64 a, int64 b) { return a + b; }
}
public final class CombineTakesAnother {
    @Device public static int64 identity() { return 0L; }
    @Device public static int64 lift(float32 v, int64 i) { return 1L; }
    @Device public static float32 combine(float32 a, float32 b) { return a + b; }
}
public final class LiftGivesAnother {
    @Device public static float32 identity() { return 0.0f; }
    @Device public static int32 lift(float32 v, int64 i) { return 1; }
    @Device public static float32 combine(float32 a, float32 b) { return a + b; }
}
public final class CombineGivesAnother {
    @Device public static int64 identity() { return 0L; }
    @Device public static int64 lift(float32 v, int64 i) { return 1L; }
    @Device public static int32 combine(int64 a, int64 b) { return 1; }
}
public final class Fold<R, A> {
    public Fold() { return; }

    @Kernel
    public static void run(KernelBuffer<A> y, KernelBuffer<float32> x, uint32 n) {
        uint32 t = KernelThread.globalIdX();
        if (t == (uint32) 0) {
            A acc = R.identity();
            int64 i = 0L;
            while (i < (int64) n) {
                acc = R.combine(acc, R.lift(x[i], i));
                i = i + 1L;
            }
            y[0L] = acc;
        }
    }

    public int64 total() {
        KernelBuffer<float32> x = heap KernelBuffer<float32>((uint64) 4L);
        float32[] in = heap float32[4L];
        in[0] = 1.0f; in[1] = 2.0f; in[2] = 3.0f; in[3] = 4.0f;
        x.upload(in);
        KernelBuffer<A> y = heap KernelBuffer<A>((uint64) 1L);
        KernelStream s #= KernelStream.current();
        run.launch(s, grid: [1], block: [1])(y, x, (uint32) 4);
        s.sync();
        A[] got = heap A[1L];
        y.download(got);
        return (int64) got[0];
    }
}
)CJ";

// What the build prints for a fold over `piece` with accumulator `acc`, and its total (-1 when it did not build).
std::string buildLog(const std::string& piece, const std::string& acc, int64_t* total = nullptr) {
    const std::string fold = "Fold<" + piece + ", " + acc + ">";
    std::string src = std::string(kFoldPre)
        + "public class M {\n    public static int64 run() {\n        " + fold + " f #= heap " + fold
        + "();\n        return f.total();\n    }\n}\n";
    testing::internal::CaptureStderr();
    std::string thrown;
    if (total) *total = -1;
    try {
        CajetaJit::Options o;
        o.xpuBackends = {cajeta::xpu::Backend::Cpu};
        auto jit = CajetaJit::compile(src, "test.M", o);
        if (jit && total) {
            if (auto fn = jit->lookup<int64_t (*)()>("run")) *total = fn();
        }
    } catch (cajeta::Exception& e) {
        thrown = e.getErrorId() + ": " + e.getMessage();
    }
    return testing::internal::GetCapturedStderr() + thrown;
}

void refusedNaming(const std::string& piece, const std::string& function, const std::string& a,
                   const std::string& b) {
    std::string err = buildLog(piece, a);
    EXPECT_NE(err.find(piece), std::string::npos) << err;
    EXPECT_NE(err.find(function), std::string::npos) << err;
    EXPECT_NE(err.find(a), std::string::npos) << err;
    EXPECT_NE(err.find(b), std::string::npos) << err;
    EXPECT_NE(err.find("must agree on their types"), std::string::npos) << err;
}

} // namespace

TEST(XpuPieceAccumulator, piecesWhoseFunctionsAgreeBuildAndRun) {
    int64_t sum = 0, count = 0;
    std::string a = buildLog("Sum", "float32", &sum);
    std::string b = buildLog("Count", "int64", &count);
    EXPECT_EQ(sum, 10) << a;
    EXPECT_EQ(count, 4) << b;
    EXPECT_EQ(a.find("xpu-kernel-skipped"), std::string::npos) << a;
    EXPECT_EQ(b.find("xpu-kernel-skipped"), std::string::npos) << b;
}

TEST(XpuPieceAccumulator, combineTakingAnotherTypeIsRefused) {
    refusedNaming("CombineTakesAnother", "combine", "int64", "float32");
}

TEST(XpuPieceAccumulator, liftGivingAnotherTypeIsRefused) {
    refusedNaming("LiftGivesAnother", "combine", "float32", "int32");
}

TEST(XpuPieceAccumulator, combineGivingAnotherTypeIsRefused) {
    refusedNaming("CombineGivesAnother", "combine", "int64", "int32");
}
