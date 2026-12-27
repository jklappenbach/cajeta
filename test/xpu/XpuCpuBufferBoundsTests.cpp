//
// XpuCpuBufferBoundsTests — a cpu kernel cannot read or write past a buffer (open-defects D-22). The access
// is not made: the launch raises XpuLaunchException naming the kernel, the argument, its bytes and the place,
// and the memory beside the buffer is as it was. With --bounds=off nothing is checked, shown where that is
// safe: through a slice, whose end is inside its parent.
//

#include <gtest/gtest.h>
#include "../jit/JitTestHelper.h"
#include "../DeathTestUtil.h"
#include "../PortableEnv.h"

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>

using cajeta_test::CajetaJit;

namespace {

const char* kProgram = R"CJ(package test;
import cajeta.lang.String;
import cajeta.error.RecoverableException;
import cajeta.xpu.Barrier;
import cajeta.xpu.Shared;
import cajeta.xpu.Kernel;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.XpuLaunchException;
public class B {
    @Kernel public static void fill(KernelBuffer<int32> out, uint32 off) {
        uint32 i = KernelThread.globalIdX();
        out[(int64) (i + off)] = 7;
    }
    @Kernel public static void take(KernelBuffer<int32> out, KernelBuffer<int32> in, uint32 off) {
        uint32 i = KernelThread.globalIdX();
        out[(int64) i] = in[(int64) (i + off)];
    }
    @Kernel public static void pick(KernelBuffer<int32> out, KernelBuffer<int32> in, KernelBuffer<int32> at) {
        uint32 i = KernelThread.globalIdX();
        out[(int64) i] = in[(int64) at[(int64) i]];
    }
    @Kernel public static void rows(KernelBuffer<int32> out, KernelBuffer<int32> in, int64 n) {
        uint32 i = KernelThread.globalIdX();
        int32 acc = 0;
        int64 k = 0;
        while (k < n) { acc = acc + in[(int64) i * n + k]; k = k + 1; }
        out[(int64) i] = acc;
    }
    @Kernel public static void wide(KernelBuffer<int32> out, KernelBuffer<int32> in, uint32 off) {
        uint32 i = KernelThread.globalIdX();
        Vector<int32,8> v = in.vload<8>((int64) (i * 8 + off));
        out[(int64) i] = v[0] + v[7];
    }
    @Kernel public static void scratch(KernelBuffer<int32> out, uint32 off) {
        Shared<int32> s = shared int32[16];
        uint32 t = KernelThread.x();
        s[(int64) (t + off)] = (int32) t + 1;
        Barrier.workgroup();
        out[(int64) t] = s[(int64) (t + off)];
    }
    @Kernel public static void table(KernelBuffer<int32> out, uint32 off) {
        int32[] t = [10, 20, 30, 40];
        uint32 i = KernelThread.globalIdX();
        out[(int64) i] = t[(int64) (i + off)];
    }

    /** 1, plus 2, 4 and 8 for each of the three texts the message holds. */
    static int32 said(XpuLaunchException e, String a, String b, String c) {
        String m = e.getMessage();
        System.stderr.println(m);
        int32 r = 1;
        if (m.contains(a)) { r = r + 2; }
        if (m.contains(b)) { r = r + 4; }
        if (m.contains(c)) { r = r + 8; }
        return r;
    }
    static #KernelBuffer<int32> of(int64 n, int32 first, int32 step) {
        int32[] h = heap int32[n];
        for (int64 j = 0; j < n; ++j) { h[j] = first + step * (int32) j; }
        KernelBuffer<int32> b = heap KernelBuffer<int32>((uint64) n);
        b.upload(h);
        return #b;
    }
    static int32 count(KernelBuffer<int32> b, int64 n, int64 from, int64 to, int32 what) {
        int32[] h = heap int32[n];
        b.download(h);
        int32 c = 0;
        for (int64 j = from; j < to; ++j) { if (h[j] == what) { c = c + 1; } }
        return c;
    }

    /** 100 + the sevens written; or what the refusal said, plus 1000 when the buffer beside it changed. */
    public static int32 fillAt(uint32 off) {
        KernelBuffer<int32> a #= B.of(16, 0, 0);
        KernelBuffer<int32> beside #= B.of(16, 5, 0);
        KernelStream s #= KernelStream.current();
        int32 r = 0;
        try {
            fill.launch(s, grid: [1], block: [16])(a, off);
            s.sync();
            r = 100 + B.count(a, 16, 0, 16, 7);
        } catch (XpuLaunchException e) {
            r = B.said(e, "argument 0", "64 bytes", "'fill'");
            if (off >= (uint32) 16 && B.count(a, 16, 0, 16, 7) != 0) { r = r + 2000; }
        }
        if (B.count(beside, 16, 0, 16, 5) != 16) { r = r + 1000; }
        return r;
    }
    /** As fillAt, over 16 blocks of 256 on the pool's workers. */
    public static int32 fillGrid(uint32 off) {
        KernelBuffer<int32> a #= B.of(4096, 0, 0);
        KernelBuffer<int32> beside #= B.of(64, 5, 0);
        KernelStream s #= KernelStream.current();
        int32 r = 0;
        try {
            fill.launch(s, grid: [16], block: [256])(a, off);
            s.sync();
            r = B.count(a, 4096, 0, 4096, 7);
        } catch (XpuLaunchException e) {
            r = 0 - B.said(e, "argument 0", "16384 bytes", "'fill'");
        }
        if (B.count(beside, 64, 0, 64, 5) != 64) { r = r + 100000; }
        return r;
    }
    public static int32 takeAt(uint32 off) {
        KernelBuffer<int32> in #= B.of(16, 0, 1);
        KernelBuffer<int32> out #= B.of(16, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            take.launch(s, grid: [1], block: [16])(out, in, off);
            s.sync();
            int32[] h = heap int32[16];
            out.download(h);
            return 100 + h[15];
        } catch (XpuLaunchException e) {
            return B.said(e, "argument 1", "64 bytes", "'take'");
        }
    }
    /** `bad` goes into the index buffer at 3; 1000 leaves it as it is. */
    public static int32 pickAt(int32 bad) {
        KernelBuffer<int32> in #= B.of(16, 0, 1);
        KernelBuffer<int32> out #= B.of(16, 0, 0);
        int32[] ih = heap int32[16];
        for (int64 j = 0; j < 16; ++j) { ih[j] = 15 - (int32) j; }
        if (bad != 1000) { ih[3] = bad; }
        KernelBuffer<int32> at = heap KernelBuffer<int32>((uint64) 16);
        at.upload(ih);
        KernelStream s #= KernelStream.current();
        try {
            pick.launch(s, grid: [1], block: [16])(out, in, at);
            s.sync();
            int32[] h = heap int32[16];
            out.download(h);
            return 100 + h[0];
        } catch (XpuLaunchException e) {
            return B.said(e, "argument 1", "64 bytes", "'pick'");
        }
    }
    public static int32 rowsOf(int64 n, int64 have) {
        KernelBuffer<int32> in #= B.of(have, 1, 0);
        KernelBuffer<int32> out #= B.of(4, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            rows.launch(s, grid: [1], block: [4])(out, in, n);
            s.sync();
            int32[] h = heap int32[4];
            out.download(h);
            return 100 + h[3];
        } catch (XpuLaunchException e) {
            return B.said(e, "argument 1", " bytes", "'rows'");
        }
    }
    public static int32 wideAt(uint32 off) {
        KernelBuffer<int32> in #= B.of(64, 0, 1);
        KernelBuffer<int32> out #= B.of(8, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            wide.launch(s, grid: [1], block: [8])(out, in, off);
            s.sync();
            int32[] h = heap int32[8];
            out.download(h);
            return 100 + h[7];
        } catch (XpuLaunchException e) {
            return B.said(e, "argument 1", "256 bytes", "'wide'");
        }
    }
    /** 100 + the last value read back through the kernel's shared array, or what the refusal said. */
    public static int32 scratchAt(uint32 off) {
        KernelBuffer<int32> out #= B.of(16, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            scratch.launch(s, grid: [1], block: [16])(out, off);
            s.sync();
            int32[] h = heap int32[16];
            out.download(h);
            return 100 + h[15];
        } catch (XpuLaunchException e) {
            return B.said(e, "own shared or local arrays", "would pass its end", "'scratch'");
        }
    }
    public static int32 tableAt(uint32 off) {
        KernelBuffer<int32> out #= B.of(4, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            table.launch(s, grid: [1], block: [4])(out, off);
            s.sync();
            int32[] h = heap int32[4];
            out.download(h);
            return 100 + h[3];
        } catch (XpuLaunchException e) {
            return B.said(e, "own shared or local arrays", "would pass its end", "'table'");
        }
    }
    /** Through a slice of elements 16 to 32 of 64: 100 + the sevens inside it + 1000 for each outside. */
    public static int32 sliceFill(uint32 off) {
        KernelBuffer<int32> whole #= B.of(64, 0, 0);
        KernelBuffer<int32> part #= whole.slice((uint64) 16, (uint64) 16);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        try {
            fill.launch(s, grid: [1], block: [16])(part, off);
            s.sync();
        } catch (XpuLaunchException e) {
            r = B.said(e, "argument 0", "64 bytes", "'fill'");
        }
        return r + B.count(whole, 64, 16, 32, 7) + 1000 * (B.count(whole, 64, 0, 16, 7) + B.count(whole, 64, 32, 64, 7));
    }
    /** 1 when a slice to the end is made and one element more is refused. */
    public static int32 slicePast() {
        KernelBuffer<int32> whole #= B.of(16, 0, 0);
        KernelBuffer<int32> fits #= whole.slice((uint64) 8, (uint64) 8);
        try {
            KernelBuffer<int32> past #= whole.slice((uint64) 8, (uint64) 9);
            return 0;
        } catch (RecoverableException e) {
            return 1;
        }
    }
}
)CJ";

std::unique_ptr<CajetaJit> built(std::optional<cajeta::BoundsCheck> mode = std::nullopt) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    o.boundsCheckMode = mode;
    return CajetaJit::compile(kProgram, "test.B", o);
}

class XpuCpuBufferBounds : public ::testing::Test {
protected:
    static std::unique_ptr<CajetaJit> jit;
    static void SetUpTestSuite() { jit = built(); }
    static void TearDownTestSuite() { jit.reset(); }
    template <typename... A> static int32_t run(const char* name, A... a) {
        return jit->lookup<int32_t (*)(A...)>(name)(a...);
    }
    // The launches the JIT's own runtime ran with their buffers' lengths (0) and without (1).
    static int64_t launches(int32_t which) {
        auto* fn = reinterpret_cast<int64_t (*)(int32_t)>(jit->lookupRawSymbol("__cajeta_xpu_cpu_launches_checked"));
        return fn ? fn(which) : -1;
    }
};
std::unique_ptr<CajetaJit> XpuCpuBufferBounds::jit;

const int32_t kRefusedNamingAll = 1 + 2 + 4 + 8;

} // namespace

TEST_F(XpuCpuBufferBounds, aWriteInsideTheBufferRunsAndIsCounted) {
    const int64_t with = launches(0), without = launches(1);
    EXPECT_EQ(run("fillAt", uint32_t(0)), 116);
    EXPECT_EQ(launches(0), with + 1);
    EXPECT_EQ(launches(1), without);
}

TEST_F(XpuCpuBufferBounds, aWritePastTheEndIsNotMadeAndTheLaunchRaises) {
    EXPECT_EQ(run("fillAt", uint32_t(16)), kRefusedNamingAll);
    EXPECT_EQ(run("fillAt", uint32_t(1)), kRefusedNamingAll);
    EXPECT_EQ(run("fillAt", uint32_t(4000000000u)), kRefusedNamingAll);
    // The record is read after the launch: the next one that fits runs.
    EXPECT_EQ(run("fillAt", uint32_t(0)), 116);
}

TEST_F(XpuCpuBufferBounds, aBlockOnAPoolWorkerIsCheckedToo) {
    EXPECT_EQ(run("fillGrid", uint32_t(0)), 4096);
    EXPECT_EQ(run("fillGrid", uint32_t(1)), -kRefusedNamingAll);
    EXPECT_EQ(run("fillGrid", uint32_t(0)), 4096);
}

TEST_F(XpuCpuBufferBounds, aReadPastTheEndRaisesNamingItsArgument) {
    EXPECT_EQ(run("takeAt", uint32_t(0)), 115);
    EXPECT_EQ(run("takeAt", uint32_t(1)), kRefusedNamingAll);
}

TEST_F(XpuCpuBufferBounds, anIndexReadFromABufferIsChecked) {
    EXPECT_EQ(run("pickAt", int32_t(1000)), 115);
    EXPECT_EQ(run("pickAt", int32_t(16)), kRefusedNamingAll);
    EXPECT_EQ(run("pickAt", int32_t(-1)), kRefusedNamingAll);
}

TEST_F(XpuCpuBufferBounds, aLoopInsideAKernelIsChecked) {
    EXPECT_EQ(run("rowsOf", int64_t(8), int64_t(32)), 108);
    EXPECT_EQ(run("rowsOf", int64_t(8), int64_t(31)), kRefusedNamingAll);
    EXPECT_EQ(run("rowsOf", int64_t(0), int64_t(1)), 100);
    EXPECT_EQ(run("rowsOf", int64_t(4611686018427387904), int64_t(32)), kRefusedNamingAll);
}

TEST_F(XpuCpuBufferBounds, aVectorLoadIsCheckedOverItsWholeWidth) {
    EXPECT_EQ(run("wideAt", uint32_t(0)), 100 + 56 + 63);
    EXPECT_EQ(run("wideAt", uint32_t(1)), kRefusedNamingAll);
}

TEST_F(XpuCpuBufferBounds, aSliceIsCheckedAgainstItsOwnEnd) {
    EXPECT_EQ(run("sliceFill", uint32_t(0)), 116);
    // Half the writes would land past the slice, inside its parent: none of those is made.
    // The refusal's code, plus the sevens inside the slice (0 to 8), none outside it.
    const int32_t r = run("sliceFill", uint32_t(8));
    EXPECT_GE(r, kRefusedNamingAll) << r;
    EXPECT_LE(r, kRefusedNamingAll + 8) << r;
    EXPECT_EQ(run("slicePast"), 1);
}

// The check must be shown not to fire as well: with bounds off the same launch writes past the slice.
TEST(XpuCpuBufferBoundsOff, withBoundsOffNothingIsChecked) {
    auto jit = built(cajeta::BoundsCheck::Off);
    ASSERT_NE(jit, nullptr);
    auto sliceFill = jit->lookup<int32_t (*)(uint32_t)>("sliceFill");
    EXPECT_EQ(sliceFill(0), 116);
    EXPECT_EQ(sliceFill(8), 100 + 8 + 8000);
}

// open-defects D-22 (8): on the cpu a kernel's shared and local arrays are in the block's frame. Their check
// is behind CAJETA_XPU_CPU_OWN_CHECKS until it costs nothing.
TEST(XpuCpuBufferBoundsOwn, aKernelsOwnArraysAreCheckedWhenAsked) {
    setenv("CAJETA_XPU_CPU_OWN_CHECKS", "1", 1);
    auto jit = built();
    unsetenv("CAJETA_XPU_CPU_OWN_CHECKS");
    ASSERT_NE(jit, nullptr);
    auto scratchAt = jit->lookup<int32_t (*)(uint32_t)>("scratchAt");
    auto tableAt = jit->lookup<int32_t (*)(uint32_t)>("tableAt");
    EXPECT_EQ(scratchAt(0), 116);
    EXPECT_EQ(scratchAt(1), kRefusedNamingAll);
    EXPECT_EQ(scratchAt(4000000000u), kRefusedNamingAll);
    EXPECT_EQ(scratchAt(0), 116);
    EXPECT_EQ(tableAt(0), 140);
    EXPECT_EQ(tableAt(1), kRefusedNamingAll);
}

TEST(XpuCpuBufferBoundsTrap, inTrapModeTheProgramStopsAtTheAccess) {
    auto jit = built(cajeta::BoundsCheck::Trap);
    ASSERT_NE(jit, nullptr);
    auto fillAt = jit->lookup<int32_t (*)(uint32_t)>("fillAt");
    EXPECT_EQ(fillAt(0), 116);
    EXPECT_EXIT(fillAt(16), CAJETA_DIED_BY_TRAP, "");
}
