// A piece as a kernel argument (kernel-patterns spec 16.23, 16.24): a final class of scalar fields is
// passed by value and its `@Device` instance methods read the fields; a class with no fields adds
// nothing, and a static function called on the argument is the call it always was.
#include "gtest/gtest.h"

#include <string>

#include "../jit/JitTestHelper.h"
#include "cajeta/xpu/XpuTarget.h"

using cajeta_test::CajetaJit;

namespace {

const char* kPieceSource = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
public final class Twice {
    public Twice() { return; }
    @Device
    public static float32 apply(float32 v) { return v * 2.0f; }
}
public final class Affine {
    public float32 scale;
    public float32 shift;
    public Affine(float32 s, float32 t) { this.scale = s; this.shift = t; }
    @Device
    public float32 apply(float32 v) { return v * this.scale + this.shift; }
}
public final class Wrap<P> {
    public P inner;
    public Wrap(P p) { this.inner #= p; }
    @Device
    public float32 apply(float32 v) { return this.inner.apply(v) + 1.0f; }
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
        Items<Twice> a #= heap Items<Twice>();
        Items<Affine> b #= heap Items<Affine>();
        Twice t #= heap Twice();
        Affine f #= heap Affine(3.0f, 1.0f);
        Affine g #= heap Affine(5.0f, 2.0f);
        float32 x = a.at(t, 3);
        float32 y = b.at(f, 3);
        float32 z = b.at(g, 3);
        return (int64) x * 10000L + (int64) y * 100L + (int64) z;
    }
}
)CJ";

const char* kNestedMain = R"CJ(
public class N {
    public static int64 run() {
        Items<Wrap<Twice>> a #= heap Items<Wrap<Twice>>();
        Items<Wrap<Affine>> b #= heap Items<Wrap<Affine>>();
        Wrap<Twice> t #= heap Wrap<Twice>(#heap Twice());
        Wrap<Affine> f #= heap Wrap<Affine>(#heap Affine(3.0f, 1.0f));
        float32 x = a.at(t, 3);
        float32 y = b.at(f, 3);
        return (int64) x * 100L + (int64) y;
    }
}
)CJ";

} // namespace

// Twice: 3 * 2 = 6. Affine(3, 1): 3 * 3 + 1 = 10. Affine(5, 2): 3 * 5 + 2 = 17, through the same kernel.
TEST(XpuPieceArgument, aKernelTakesItsPieceByValueOnCpu) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    auto jit = CajetaJit::compile(kPieceSource, "test.M", o);
    ASSERT_TRUE(jit);
    auto fn = jit->lookup<int64_t (*)()>("run");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn(), 6LL * 10000LL + 10LL * 100LL + 17LL);
}

// kernel-patterns plan 9a.2.2.4.7: a piece that holds a piece. Around Twice it adds nothing to the
// kernel (3 * 2 + 1 = 7); around Affine(3, 1) the inner fields go by value (3 * 3 + 1 + 1 = 11).
TEST(XpuPieceArgument, aPieceHoldsAPieceOnCpu) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    std::string src = std::string(kPieceSource) + kNestedMain;
    auto jit = CajetaJit::compile(src, "test.N", o);
    ASSERT_TRUE(jit);
    auto fn = jit->lookup<int64_t (*)()>("run");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn(), 7LL * 100LL + 11LL);
}
