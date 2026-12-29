//
// XpuKernelUnsignedCastTests — in a kernel, a cast to an unsigned type reads as unsigned, as on the host. Each
// expression is worked out by a kernel and by the same text on the host, and the two must agree.
//

#include "gtest/gtest.h"

#include "../jit/JitTestHelper.h"

#include <memory>

using cajeta_test::CajetaJit;

namespace {

const char* kCasts = R"CJ(package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
public class M {
    @Kernel public static void casts(KernelBuffer<int64> out, int32 v, uint32 d) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0) {
            out[0] = (int64) (((uint32) v) >> 4);
            out[1] = (int64) (((uint32) v) / d);
            out[2] = (int64) (((uint32) v) % d);
            out[3] = (int64) ((uint32) v);
            int64 above = 0;
            if ((uint32) v > d) { above = 1; }
            out[4] = above;
            out[5] = (int64) ((uint32) v * d + d);
            out[6] = (int64) ((uint8) v);
            out[7] = (int64) (((int32) d) >> 1);
        }
    }
    // A literal beside an unsigned value: the value's reading, not a signed one.
    @Kernel public static void literals(KernelBuffer<int64> out, uint32 u, uint32 v, uint32 z, int32 i) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0) {
            out[0] = (int64) ((u + 1) / 3);
            out[1] = (int64) ((u + 1) >> 4);
            out[2] = (int64) (u + 1);
            int64 under = 0;
            if (u + 1 < v) { under = 1; }
            out[3] = under;
            out[4] = (int64) ((u + 1) % 7);
            int64 small = 0;
            if (5 < u) { small = 1; }
            out[5] = small;
            out[6] = (int64) ((i + 1) / 2);
            int64 below = 0;
            if ((z - 1) < 0) { below = 1; }
            out[7] = below;
        }
    }
    static int64 literalsOnHost(int32 which, uint32 u, uint32 v, uint32 z, int32 i) {
        if (which == 0) { return (int64) ((u + 1) / 3); }
        if (which == 1) { return (int64) ((u + 1) >> 4); }
        if (which == 2) { return (int64) (u + 1); }
        if (which == 3) { if (u + 1 < v) { return 1; } return 0; }
        if (which == 4) { return (int64) ((u + 1) % 7); }
        if (which == 5) { if (5 < u) { return 1; } return 0; }
        if (which == 6) { return (int64) ((i + 1) / 2); }
        if ((z - 1) < 0) { return 1; }
        return 0;
    }
    /**
     * How many of the first seven a kernel and the host disagree on; 10 more if the kernel finds `(z - 1) < 0`
     * true, 100 more if the host finds it false.
     */
    public static int32 literalsDiffering(uint32 u, uint32 v, uint32 z, int32 i) {
        KernelBuffer<int64> out #= heap KernelBuffer<int64>((uint64) 8);
        KernelStream s #= KernelStream.current();
        literals.launch(s, grid: [1], block: [1])(out, u, v, z, i);
        s.sync();
        int64[] got = heap int64[8];
        out.download(got);
        int32 off = 0;
        for (int32 k = 0; k < 7; ++k) {
            if (got[k] != M.literalsOnHost(k, u, v, z, i)) {
                System.stderr.println("literal expression " + k + ": kernel " + got[k] + ", host " + M.literalsOnHost(k, u, v, z, i));
                off = off + 1;
            }
        }
        if (got[7] != 0) { off = off + 10; }
        if (M.literalsOnHost(7, u, v, z, i) != 1) { off = off + 100; }
        return off;
    }
    static int64 onHost(int32 which, int32 v, uint32 d) {
        if (which == 0) { return (int64) (((uint32) v) >> 4); }
        if (which == 1) { return (int64) (((uint32) v) / d); }
        if (which == 2) { return (int64) (((uint32) v) % d); }
        if (which == 3) { return (int64) ((uint32) v); }
        if (which == 4) { if ((uint32) v > d) { return 1; } return 0; }
        if (which == 5) { return (int64) ((uint32) v * d + d); }
        if (which == 6) { return (int64) ((uint8) v); }
        return (int64) (((int32) d) >> 1);
    }
    /** How many of the eight a kernel and the host disagree on, for `v` and `d`; 100 more if a value is not the one written here. */
    public static int32 differing(int32 v, uint32 d, int64 shifted) {
        KernelBuffer<int64> out #= heap KernelBuffer<int64>((uint64) 8);
        KernelStream s #= KernelStream.current();
        casts.launch(s, grid: [1], block: [1])(out, v, d);
        s.sync();
        int64[] got = heap int64[8];
        out.download(got);
        int32 off = 0;
        for (int32 k = 0; k < 8; ++k) {
            if (got[k] != M.onHost(k, v, d)) {
                System.stderr.println("expression " + k + ": kernel " + got[k] + ", host " + M.onHost(k, v, d));
                off = off + 1;
            }
        }
        if (got[0] != shifted) { off = off + 100; }
        return off;
    }
}
)CJ";

} // namespace

// -16 as a uint32 is 4294967280: shifted right by four with zeros it is 268435455.
TEST(XpuKernelUnsignedCast, aCastToAnUnsignedTypeReadsAsUnsignedAsOnTheHost) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    auto jit = CajetaJit::compile(kCasts, "test.M", o);
    ASSERT_NE(jit, nullptr);
    auto differing = jit->lookup<int32_t (*)(int32_t, uint32_t, int64_t)>("differing");
    EXPECT_EQ(differing(-16, 3, 268435455), 0);
    EXPECT_EQ(differing(40, 3, 2), 0);
}

// A literal takes the other operand's reading (open-defects D-32 (3)). 4000000000 + 1 is past 2^31: divided,
// shifted, widened and compared unsigned it agrees with the host. One case differs by decision: the host widens
// `z - 1` to 64 bits and finds it below zero, and a kernel, in 32 bits, reads it unsigned and does not.
TEST(XpuKernelUnsignedCast, aLiteralTakesTheOtherOperandsReading) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    auto jit = CajetaJit::compile(kCasts, "test.M", o);
    ASSERT_NE(jit, nullptr);
    auto differing = jit->lookup<int32_t (*)(uint32_t, uint32_t, uint32_t, int32_t)>("literalsDiffering");
    EXPECT_EQ(differing(4000000000u, 5, 0, -5), 0);
    EXPECT_EQ(differing(40, 5, 0, 7), 0);
}
