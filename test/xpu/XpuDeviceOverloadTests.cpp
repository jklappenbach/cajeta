// A @Device helper overloaded by a scalar parameter's type: a kernel's call takes the overload whose
// formals are the arguments' device types (kernel-patterns spec 16.6: one `Lanes.swap` for each
// accumulator a reduce carries). A single helper of a name is still taken by name and arity.
#include "gtest/gtest.h"

#include "../jit/JitTestHelper.h"
#include "cajeta/xpu/XpuTarget.h"

using cajeta_test::CajetaJit;

namespace {

const char* kOverloadSource = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
public final class Pick {
    @Device
    public static int64 tag(float32 v, uint32 m) { return 3200L + (int64) v + (int64) m; }
    @Device
    public static int64 tag(int64 v, uint32 m) { return 6400L + v + (int64) m; }
    @Device
    public static int64 only(int64 v) { return v * 2L; }
}
public final class Carry<A> {
    public Carry() { return; }

    @Kernel
    public static void run(KernelBuffer<int64> y, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) {
            A acc = (A) 5;
            uint32 k = 0;
            int64 sum = 0L;
            while (k < 2) { sum = sum + Pick.tag(acc, (uint32) 1); k = k + 1; }
            y[(int64) i] = sum + Pick.only(7);
        }
    }

    public int64 first() {
        KernelBuffer<int64> y = heap KernelBuffer<int64>((uint64) 8L);
        KernelStream s #= KernelStream.current();
        run.launch(s, grid: [1], block: [8])(y, (uint32) 8);
        s.sync();
        int64[] got = heap int64[8L];
        y.download(got);
        return got[3];
    }
}
public class M {
    public static int64 run() {
        Carry<float32> a #= heap Carry<float32>();
        Carry<int64> b #= heap Carry<int64>();
        return a.first() * 100000L + b.first();
    }
}
)CJ";

} // namespace

// float32: 2 * (3200 + 5 + 1) + 14 = 6426. int64: 2 * (6400 + 5 + 1) + 14 = 12826.
TEST(XpuDeviceOverload, aKernelTakesTheOverloadItsArgumentsTypeNamesOnCpu) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    auto jit = CajetaJit::compile(kOverloadSource, "test.M", o);
    ASSERT_TRUE(jit);
    auto fn = jit->lookup<int64_t (*)()>("run");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn(), 6426LL * 100000LL + 12826LL);
}
