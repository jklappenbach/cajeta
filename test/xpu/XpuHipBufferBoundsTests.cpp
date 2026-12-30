//
// XpuHipBufferBoundsTests — a hip kernel cannot read or write past a buffer (open-defects D-22). The access is
// not made, and the next sync raises XpuLaunchException naming the kernel. Every
// overrun here is through a slice, so that what it would reach is inside a buffer the test owns. The device
// checks are asked for with CAJETA_XPU_GPU_CHECKS until they are the default.
//

#include <gtest/gtest.h>
#include "../PortableEnv.h"
#include "../jit/JitTestHelper.h"
#include "XpuDeviceTestUtil.h"

#include <cstdint>
#include <memory>
#include <optional>

using cajeta_test::CajetaJit;

namespace {

const char* kProgram = R"CJ(package test;
import cajeta.lang.String;
import cajeta.xpu.Barrier;
import cajeta.xpu.Shared;
import cajeta.xpu.Kernel;
import cajeta.xpu.Occupancy;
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
    // Four elements at a time from a 64-bit place made of a row and a column, as a tile reads packed weights.
    @Kernel public static void takeWide(KernelBuffer<int32> out, KernelBuffer<int32> in, int64 row, int64 rowLen, uint32 off) {
        uint32 i = KernelThread.globalIdX();
        if (i < 4) {
            int64 at = row * rowLen + (int64) (i * 4 + off);
            Vector<int32,4> v = in.vload<4>(at);
            out[i] = v.x + v.y + v.z + v.w;
        }
    }
    @Kernel public static void wipe(KernelBuffer<int32> out, int64 n) {
        int64 k = 0;
        while (k < n) { out[k] = -1; k = k + 1; }
    }
    @Kernel public static void scratch(KernelBuffer<int32> out, uint32 off) {
        Shared<int32> s = shared int32[16];
        Shared<int32> pad = shared int32[64];
        uint32 t = KernelThread.x();
        pad[(int64) t] = 0;
        s[(int64) (t + off)] = (int32) t + 1;
        Barrier.workgroup();
        out[(int64) t] = s[(int64) (t + off)] + pad[(int64) t];
    }
    // A shared array read in a loop at a place made of a row and a column, as a tile reads what it staged.
    @Kernel public static void staged(KernelBuffer<int32> out, uint32 row, uint32 n) {
        Shared<int32> s = shared int32[32];
        Shared<int32> pad = shared int32[64];
        uint32 t = KernelThread.x();
        s[(int64) t] = 1;
        s[(int64) (t + 16)] = 1;
        pad[(int64) t] = 1000;
        pad[(int64) (t + 16)] = 1000;
        pad[(int64) (t + 32)] = 1000;
        pad[(int64) (t + 48)] = 1000;
        Barrier.workgroup();
        int32 sum = 0;
        uint32 k = 0;
        while (k < n) { sum = sum + s[(int64) (row * 8 + k)]; k = k + 1; }
        out[(int64) t] = sum;
    }
    @Kernel public static void kept(KernelBuffer<int32> out, uint32 off) {
        Shared<int32> s = shared int32[16];
        Shared<int32> pad = shared int32[64];
        uint32 t = KernelThread.x();
        pad[(int64) t] = 0;
        s[(int64) t] = 100;
        Barrier.workgroup();
        s[(int64) (t + off)] = (int32) t + 1;
        Barrier.workgroup();
        out[(int64) t] = s[(int64) t] + pad[(int64) t];
    }
    @Kernel @Occupancy(maxThreads = 16)
    public static void ranked(KernelBuffer<int32> out) {
        Shared<int32> s = shared int32[16];
        uint32 t = KernelThread.x();
        s[(int64) t] = (int32) t + 1;
        Barrier.workgroup();
        out[(int64) t] = s[(int64) (15 - t % 16)];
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
            r = B.said(e, "would pass the end", "on backend 'hip'", "'fill'");
        }
        return r + B.count(whole, 64, 16, 32, 7) + 1000 * (B.count(whole, 64, 0, 16, 7) + B.count(whole, 64, 32, 64, 7));
    }
    /**
     * Four lanes read four elements each from row 1 of two rows of 8, through a slice of 16 nines with fives all
     * round it: 100 + a lane's sum when all four agree, or what the refusal said; 1000 more for each lane whose
     * sum holds a five, which is an element from outside the slice.
     */
    public static int32 sliceTakeWide(uint32 off) {
        int32[] h = heap int32[64];
        for (int64 j = 0; j < 64; ++j) { h[j] = 5; }
        for (int64 j = 16; j < 32; ++j) { h[j] = 9; }
        KernelBuffer<int32> whole #= heap KernelBuffer<int32>((uint64) 64);
        whole.upload(h);
        KernelBuffer<int32> part #= whole.slice((uint64) 16, (uint64) 16);
        KernelBuffer<int32> out #= B.of(16, 0, 0);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        boolean refused = false;
        try {
            takeWide.launch(s, grid: [1], block: [16])(out, part, 0L, 8L, off);
            s.sync();
        } catch (XpuLaunchException e) {
            r = B.said(e, "would pass the end", "it was not made", "'takeWide'");
            refused = true;
        }
        int32[] got = heap int32[16];
        out.download(got);
        int32 outside = 0;
        for (int64 j = 0; j < 4; ++j) { if (got[j] != 36) { outside = outside + 1; } }
        if (!refused) { r = r + got[0]; }
        return r + 1000 * outside;
    }
    /** Reads through a slice of 16 nines inside 64 of them: 100 + the nines read, or what the refusal said. */
    public static int32 sliceTake(uint32 off) {
        KernelBuffer<int32> whole #= B.of(64, 9, 0);
        KernelBuffer<int32> part #= whole.slice((uint64) 16, (uint64) 16);
        KernelBuffer<int32> out #= B.of(16, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            take.launch(s, grid: [1], block: [16])(out, part, off);
            s.sync();
            return 100 + B.count(out, 16, 0, 16, 9);
        } catch (XpuLaunchException e) {
            return B.said(e, "would pass the end", "it was not made", "'take'");
        }
    }
    /** A loop of `n` writes through a slice of 16: 100 + the -1s inside it + 1000 for each outside. */
    public static int32 sliceWipe(int64 n) {
        KernelBuffer<int32> whole #= B.of(64, 0, 0);
        KernelBuffer<int32> part #= whole.slice((uint64) 16, (uint64) 16);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        try {
            wipe.launch(s, grid: [1], block: [1])(part, n);
            s.sync();
        } catch (XpuLaunchException e) {
            r = B.said(e, "would pass the end", "it was not made", "'wipe'");
        }
        return r + B.count(whole, 64, 16, 32, 0 - 1) + 1000 * (B.count(whole, 64, 0, 16, 0 - 1) + B.count(whole, 64, 32, 64, 0 - 1));
    }
    /** What the refusal said, plus 1000 when the first element of the shared array is not the 100 it was given. */
    public static int32 keptAt(uint32 off) {
        KernelBuffer<int32> out #= B.of(16, 0, 0);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        try {
            kept.launch(s, grid: [1], block: [16])(out, off);
            s.sync();
        } catch (XpuLaunchException e) {
            r = B.said(e, "would pass the end", "it was not made", "'kept'");
        }
        int32[] h = heap int32[16];
        out.download(h);
        if (h[0] != 100) { r = r + 1000; }
        return r;
    }
    /**
     * `n` elements of row `row` of a 32-element shared array of ones beside one of thousands: 100 + their sum,
     * or what the refusal said, plus 1000 when a sum holds anything that is not one of the array's own.
     */
    public static int32 stagedSum(uint32 row, uint32 n) {
        KernelBuffer<int32> out #= B.of(16, 0, 0);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        boolean refused = false;
        try {
            staged.launch(s, grid: [1], block: [16])(out, row, n);
            s.sync();
        } catch (XpuLaunchException e) {
            r = B.said(e, "would pass the end", "it was not made", "'staged'");
            refused = true;
        }
        int32[] got = heap int32[16];
        out.download(got);
        int32 outside = 0;
        for (int64 j = 0; j < 16; ++j) { if (got[j] != (int32) n) { outside = outside + 1; } }
        if (!refused) { r = r + got[0]; }
        if (outside > 0) { r = r + 1000; }
        return r;
    }
    /** A block of `n` of a kernel that declares 16: 100 + what the first work item read, or what the refusal said. */
    public static int32 rankedOf(uint32 n) {
        KernelBuffer<int32> out #= B.of(64, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            ranked.launch(s, grid: [1], block: [n])(out);
            s.sync();
            int32[] h = heap int32[64];
            out.download(h);
            return 100 + h[0];
        } catch (XpuLaunchException e) {
            return B.said(e, "32 work items", "nothing ran", "'ranked'");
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
            return B.said(e, "would pass the end", "it was not made", "'scratch'");
        }
    }
}
)CJ";

// Built with the device checks asked for, which they are not by default yet.
std::unique_ptr<CajetaJit> built(std::optional<cajeta::BoundsCheck> mode = std::nullopt) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Amdgpu};
    o.boundsCheckMode = mode;
    setenv("CAJETA_XPU_GPU_CHECKS", "1", 1);
    auto jit = CajetaJit::compile(kProgram, "test.B", o);
    unsetenv("CAJETA_XPU_GPU_CHECKS");
    return jit;
}

const int32_t kRefusedNamingAll = 1 + 2 + 4 + 8;

} // namespace

TEST(XpuHipBufferBounds, theCheckedKernelsAssemble) {
    CAJETA_SKIP_IF_NO_HIP();
    EXPECT_NE(built(), nullptr);
}

TEST(XpuHipBufferBounds, aWriteThroughASliceIsCheckedAgainstTheSlicesEnd) {
    CAJETA_SKIP_IF_NO_HIP();
    auto jit = built();
    ASSERT_NE(jit, nullptr);
    auto sliceFill = jit->lookup<int32_t (*)(uint32_t)>("sliceFill");
    EXPECT_EQ(sliceFill(0), 116);
    // Half the writes would land past the slice, inside its parent: none of those is made.
    const int32_t r = sliceFill(8);
    EXPECT_GE(r, kRefusedNamingAll) << r;
    EXPECT_LE(r, kRefusedNamingAll + 8) << r;
    // The launch after a refused one runs as usual.
    EXPECT_EQ(sliceFill(0), 116);
}

TEST(XpuHipBufferBounds, aReadPastTheSliceRaises) {
    CAJETA_SKIP_IF_NO_HIP();
    auto jit = built();
    ASSERT_NE(jit, nullptr);
    auto sliceTake = jit->lookup<int32_t (*)(uint32_t)>("sliceTake");
    EXPECT_EQ(sliceTake(0), 116);
    EXPECT_EQ(sliceTake(1), kRefusedNamingAll);
    EXPECT_EQ(sliceTake(0), 116);
}

// A wide read at a 64-bit place: past the slice it raises, and the lane reads the slice's own nines, not the
// fives beyond it.
TEST(XpuHipBufferBounds, aWideReadPastTheSliceRaisesAndReadsNothingOutside) {
    CAJETA_SKIP_IF_NO_HIP();
    auto jit = built();
    ASSERT_NE(jit, nullptr);
    auto sliceTakeWide = jit->lookup<int32_t (*)(uint32_t)>("sliceTakeWide");
    EXPECT_EQ(sliceTakeWide(0), 136);
    EXPECT_EQ(sliceTakeWide(4), kRefusedNamingAll);
    EXPECT_EQ(sliceTakeWide(0), 136);
}

TEST(XpuHipBufferBounds, aLoopInsideAKernelIsChecked) {
    CAJETA_SKIP_IF_NO_HIP();
    auto jit = built();
    ASSERT_NE(jit, nullptr);
    auto sliceWipe = jit->lookup<int32_t (*)(int64_t)>("sliceWipe");
    EXPECT_EQ(sliceWipe(16), 116);
    const int32_t r = sliceWipe(24);
    EXPECT_GE(r, kRefusedNamingAll) << r;
    EXPECT_LE(r, kRefusedNamingAll + 16) << r;
}

// The array is 64 bytes of a workgroup's 512: an index up to sixteen elements past it stays in the workgroup's own.
TEST(XpuHipBufferBounds, aSharedArrayIsCheckedAgainstItsDeclaredSize) {
    CAJETA_SKIP_IF_NO_HIP();
    auto jit = built();
    ASSERT_NE(jit, nullptr);
    auto scratchAt = jit->lookup<int32_t (*)(uint32_t)>("scratchAt");
    EXPECT_EQ(scratchAt(0), 116);
    EXPECT_EQ(scratchAt(1), kRefusedNamingAll);
    EXPECT_EQ(scratchAt(0), 116);
}

// A read past a shared array, at a place made in a loop, raises and reads the array's own elements.
TEST(XpuHipBufferBounds, aReadPastASharedArrayInALoopRaisesAndReadsNothingOutside) {
    CAJETA_SKIP_IF_NO_HIP();
    auto jit = built();
    ASSERT_NE(jit, nullptr);
    auto stagedSum = jit->lookup<int32_t (*)(uint32_t, uint32_t)>("stagedSum");
    EXPECT_EQ(stagedSum(3, 8), 108);
    EXPECT_EQ(stagedSum(3, 9), kRefusedNamingAll);
    EXPECT_EQ(stagedSum(3, 8), 108);
}

// A write past a shared array goes to spare bytes, not to the array's own start.
TEST(XpuHipBufferBounds, aWritePastASharedArrayDoesNotLandInIt) {
    CAJETA_SKIP_IF_NO_HIP();
    auto jit = built();
    ASSERT_NE(jit, nullptr);
    auto keptAt = jit->lookup<int32_t (*)(uint32_t)>("keptAt");
    EXPECT_EQ(keptAt(0), 100 + 1000);   // every element is written over, the first by the first work item
    EXPECT_EQ(keptAt(1), kRefusedNamingAll);
}

// What a kernel shows of its own arrays when it is built rests on its declared block, so a larger one is refused.
TEST(XpuHipBufferBounds, aBlockOverTheDeclaredLimitRunsNothing) {
    CAJETA_SKIP_IF_NO_HIP();
    auto jit = built();
    ASSERT_NE(jit, nullptr);
    auto rankedOf = jit->lookup<int32_t (*)(uint32_t)>("rankedOf");
    EXPECT_EQ(rankedOf(16), 116);
    EXPECT_EQ(rankedOf(32), kRefusedNamingAll);
    EXPECT_EQ(rankedOf(16), 116);
}

// The check must be shown not to fire as well: with bounds off the same launch writes past the slice.
TEST(XpuHipBufferBounds, withBoundsOffNothingIsChecked) {
    CAJETA_SKIP_IF_NO_HIP();
    auto jit = built(cajeta::BoundsCheck::Off);
    ASSERT_NE(jit, nullptr);
    auto sliceFill = jit->lookup<int32_t (*)(uint32_t)>("sliceFill");
    EXPECT_EQ(sliceFill(0), 116);
    EXPECT_EQ(sliceFill(8), 100 + 8 + 8000);
}
