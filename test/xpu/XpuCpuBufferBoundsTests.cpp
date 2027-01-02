//
// XpuCpuBufferBoundsTests — a cpu kernel cannot read or write past a buffer (open-defects D-22). The access
// is not made: the launch raises XpuLaunchException naming the kernel, the argument, its bytes and the place,
// and the memory beside the buffer is as it was. With --bounds=off nothing is checked, shown where that is
// safe: through a slice, whose end is inside its parent.
//

#include <gtest/gtest.h>
#include "../PortableEnv.h"
#include "../jit/JitTestHelper.h"
#include "../DeathTestUtil.h"

#include <cstdint>
#include <memory>
#include <string>

using cajeta_test::CajetaJit;

namespace {

const char* kProgram = R"CJ(package test;
import cajeta.lang.String;
import cajeta.error.RecoverableException;
import cajeta.xpu.Barrier;
import cajeta.xpu.Shared;
import cajeta.xpu.GroupOp;
import cajeta.xpu.Kernel;
import cajeta.xpu.Wave;
import cajeta.xpu.Workgroup;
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
    @Kernel @Occupancy(maxThreads = 16)
    public static void held(KernelBuffer<int32> out, uint32 off) {
        Shared<int32> s = shared int32[32];
        uint32 t = KernelThread.x();
        uint32 a = t * 2;
        s[(int64) a] = (int32) t + 1;
        s[(int64) (a + 1)] = (int32) t + 1;
        Barrier.workgroup();
        out[(int64) t] = s[(int64) (a + off)];
    }
    @Kernel @Occupancy(maxThreads = 16)
    public static void tight(KernelBuffer<int32> out) {
        Shared<int32> s = shared int32[31];
        uint32 t = KernelThread.x();
        uint32 a = t * 2;
        Barrier.workgroup();
        s[(int64) (a + 1)] = (int32) t + 1;
        Barrier.workgroup();
        out[(int64) t] = s[(int64) (a + 1)];
    }
    @Kernel @Occupancy(maxThreads = 256)
    public static void tiled(KernelBuffer<int32> out, uint32 k) {
        Shared<int32> sa = shared int32[1024];
        uint32 t = KernelThread.x();
        uint32 ar = t / 64;
        uint32 ak = t - ar * 64;
        uint32 k0 = 0;
        int32 acc = 0;
        while (k0 < k) {
            sa[ar * 64 + ak] = (int32) t;
            sa[(ar + 4) * 64 + ak] = 1;
            sa[(ar + 8) * 64 + ak] = 2;
            sa[(ar + 12) * 64 + ak] = 3;
            Barrier.workgroup();
            acc = acc + sa[ar * 64 + ak] + sa[(ar + 12) * 64 + ak];
            k0 = k0 + 64;
            Barrier.workgroup();
        }
        out[(int64) t] = acc;
    }
    @Kernel public static void wipe(KernelBuffer<int32> out, int64 n) {
        int64 k = 0;
        while (k < n) { out[k] = -1; k = k + 1; }
    }
    @Kernel public static void copy(KernelBuffer<int32> out, KernelBuffer<int32> in, int64 n) {
        int64 k = 0;
        while (k < n) { out[k] = in[k]; k = k + 1; }
    }
    @Kernel public static void wipeOwn(KernelBuffer<int32> out, int64 n) {
        Shared<int32> s = shared int32[16];
        int64 k = 0;
        while (k < n) { s[k] = -1; k = k + 1; }
        Barrier.workgroup();
        out[(int64) KernelThread.x()] = s[0] + 8;
    }
    @Kernel @Occupancy(maxThreads = 256)
    public static void skew(KernelBuffer<int32> out, uint32 off) {
        Shared<int32> sa = shared int32[1024];
        uint32 t = KernelThread.x();
        uint32 ar = t / 64;
        if (off > 1) { ar = ar + off; }
        uint32 ak = t - ar * (64 - off * 32);
        sa[(ar + 12) * 64 + ak] = (int32) t;
        Barrier.workgroup();
        out[(int64) t] = sa[(ar + 12) * 64 + ak];
    }
    @Kernel public static void split(KernelBuffer<int32> a, KernelBuffer<int32> b, KernelBuffer<int32> c, uint32 off) {
        uint32 i = KernelThread.globalIdX();
        uint32 w = i % 3;
        if (w == 0) { a[(int64) (i + off)] = 7; }
        else if (w == 1) { b[(int64) (i + off)] = 7; }
        else { c[(int64) (i + off)] = 7; }
    }
    @Kernel public static void chosen(KernelBuffer<int32> out, KernelBuffer<int32> a, KernelBuffer<int32> b, uint32 which, uint32 off) {
        uint32 i = KernelThread.globalIdX();
        KernelBuffer<int32> src = a;
        if (which == 1) { src = b; }
        out[(int64) i] = src[(int64) (i + off)];
    }
    @Kernel @Wave(width = 32)
    public static void bases(KernelBuffer<int32> counts, KernelBuffer<int64> lefts, uint32 blocks, uint32 off) {
        int32 carry = 0;
        uint32 k = 0;
        while (k < blocks) {
            uint32 b = k + KernelThread.x();
            int32 v = 0;
            if (b < blocks) { v = counts[b]; }
            int32 before = Workgroup.scan(GroupOp.Add, v);
            int32 total = Workgroup.reduce(GroupOp.Add, v);
            if (b < blocks) { counts[b] = carry + before; }
            carry = carry + total;
            k = k + Workgroup.dimX();
        }
        if (KernelThread.x() == 0) { lefts[Workgroup.x() + off] = (int64) carry; }
    }
    @Kernel @Wave(width = 32)
    public static void summed(KernelBuffer<int32> out, KernelBuffer<int32> in, uint32 off) {
        uint32 g = KernelThread.globalIdX();
        int32 v = in[g];
        out[g + off] = Workgroup.reduce(GroupOp.Add, v);
    }
    @Kernel public static void strided(KernelBuffer<float32> out, KernelBuffer<float32> x, uint32 p0, uint32 p1, int64 end) {
        uint32 b = KernelThread.globalIdX();
        int64 s = (int64) p0;
        int64 q = (int64) p1;
        int64 i = (int64) b * 64L;
        Vector<float32,16> a = heap Vector<float32,16>(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        while (i + 16L <= end) {
            a = a + heap Vector<float32,16>(
                x[q + (i + 0L) * s], x[q + (i + 1L) * s], x[q + (i + 2L) * s], x[q + (i + 3L) * s],
                x[q + (i + 4L) * s], x[q + (i + 5L) * s], x[q + (i + 6L) * s], x[q + (i + 7L) * s],
                x[q + (i + 8L) * s], x[q + (i + 9L) * s], x[q + (i + 10L) * s], x[q + (i + 11L) * s],
                x[q + (i + 12L) * s], x[q + (i + 13L) * s], x[q + (i + 14L) * s], x[q + (i + 15L) * s]);
            i = i + 16L;
        }
        out[(int64) b] = a[0] + a[5] + a[10] + a[15];
    }
    @Kernel public static void several(KernelBuffer<int32>[] bufs, KernelBuffer<int32> out, uint32 which, uint32 off) {
        uint32 i = KernelThread.globalIdX();
        out[(int64) i] = bufs[which][i + off];
    }
    @Kernel public static void table(KernelBuffer<int32> out, uint32 off) {
        int32[] t = [10, 20, 30, 40];
        uint32 i = KernelThread.globalIdX();
        out[(int64) i] = t[(int64) (i + off)];
    }
    @Kernel public static void flat(KernelBuffer<int32> out, uint32 off) {
        int32[] t = [7, 7, 7, 7, 7];
        uint32 i = KernelThread.globalIdX();
        out[(int64) i] = t[(int64) (i + off)];
    }
    @Kernel public static void table8(KernelBuffer<int32> out, uint32 off) {
        int32[] t = [10, 20, 30, 40, 50, 60, 70, 80];
        uint32 i = KernelThread.globalIdX();
        out[(int64) i] = t[(int64) (i + off)];
    }
    @Kernel public static void table16(KernelBuffer<int32> out, uint32 off) {
        int32[] t = [10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 160];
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
    /** 100 + what the last work item of a block of `n` read back, or what the refusal said. */
    public static int32 heldAt(uint32 off, uint32 n) {
        KernelBuffer<int32> out #= B.of(64, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            held.launch(s, grid: [1], block: [n])(out, off);
            s.sync();
            int32[] h = heap int32[64];
            out.download(h);
            return 100 + h[(int64) n - 1];
        } catch (XpuLaunchException e) {
            if (e.getMessage().contains("more than the kernel declares")) {
                int32[] h = heap int32[64];
                out.download(h);
                return 0 - (B.said(e, "17 work items", "nothing ran", "'held'") + 1000 * h[0]);
            }
            return B.said(e, "own shared or local arrays", "would pass its end", "'held'");
        }
    }
    public static int32 tightAt(uint32 n) {
        KernelBuffer<int32> out #= B.of(64, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            tight.launch(s, grid: [1], block: [n])(out);
            s.sync();
            int32[] h = heap int32[64];
            out.download(h);
            return 100 + h[(int64) n - 1];
        } catch (XpuLaunchException e) {
            return B.said(e, "own shared or local arrays", "would pass its end", "'tight'");
        }
    }
    /** 100 + what the last work item of a block of `n` summed over `k / 64` rounds, or what the refusal said. */
    public static int32 tiledAt(uint32 k, uint32 n) {
        KernelBuffer<int32> out #= B.of(256, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            tiled.launch(s, grid: [1], block: [n])(out, k);
            s.sync();
            int32[] h = heap int32[256];
            out.download(h);
            return 100 + h[(int64) n - 1];
        } catch (XpuLaunchException e) {
            return B.said(e, "own shared or local arrays", "would pass its end", "'tiled'");
        }
    }
    /** Through a slice of elements 16 to 32 of 64: 100 + the -1s inside it + 1000 for each outside. */
    public static int32 wipeOf(int64 n) {
        KernelBuffer<int32> whole #= B.of(64, 0, 0);
        KernelBuffer<int32> part #= whole.slice((uint64) 16, (uint64) 16);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        try {
            wipe.launch(s, grid: [1], block: [1])(part, n);
            s.sync();
        } catch (XpuLaunchException e) {
            r = B.said(e, "argument 0", "64 bytes", "'wipe'");
        }
        return r + B.count(whole, 64, 16, 32, 0 - 1) + 1000 * (B.count(whole, 64, 0, 16, 0 - 1) + B.count(whole, 64, 32, 64, 0 - 1));
    }
    /** The same with a copy of `n` fives out of a slice of 16 of them inside 64 nines. */
    public static int32 copyOf(int64 n) {
        KernelBuffer<int32> whole #= B.of(64, 0, 0);
        KernelBuffer<int32> part #= whole.slice((uint64) 16, (uint64) 16);
        KernelBuffer<int32> from #= B.of(64, 5, 0);
        KernelBuffer<int32> some #= from.slice((uint64) 16, (uint64) 16);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        try {
            copy.launch(s, grid: [1], block: [1])(part, some, n);
            s.sync();
        } catch (XpuLaunchException e) {
            r = B.said(e, "argument ", "64 bytes", "'copy'");
        }
        return r + B.count(whole, 64, 16, 32, 5) + 1000 * (B.count(whole, 64, 0, 16, 5) + B.count(whole, 64, 32, 64, 5));
    }
    public static int32 wipeOwnOf(int64 n) {
        KernelBuffer<int32> out #= B.of(4, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            wipeOwn.launch(s, grid: [1], block: [4])(out, n);
            s.sync();
            return 100 + B.count(out, 4, 0, 4, 7);
        } catch (XpuLaunchException e) {
            return B.said(e, "own shared or local arrays", "would pass its end", "'wipeOwn'");
        }
    }
    /** 100 + what the last work item of a block of `n` read back, or what the refusal said. */
    public static int32 skewAt(uint32 off, uint32 n) {
        KernelBuffer<int32> out #= B.of(256, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            skew.launch(s, grid: [1], block: [n])(out, off);
            s.sync();
            int32[] h = heap int32[256];
            out.download(h);
            return 100 + h[(int64) n - 1];
        } catch (XpuLaunchException e) {
            return B.said(e, "own shared or local arrays", "would pass its end", "'skew'");
        }
    }
    /** Three slices of 16 with 16 between them: 100 + the sevens inside them + 1000 for each between. */
    public static int32 splitAt(uint32 off) {
        KernelBuffer<int32> whole #= B.of(96, 0, 0);
        KernelBuffer<int32> a #= whole.slice((uint64) 0, (uint64) 16);
        KernelBuffer<int32> b #= whole.slice((uint64) 32, (uint64) 16);
        KernelBuffer<int32> c #= whole.slice((uint64) 64, (uint64) 16);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        try {
            split.launch(s, grid: [1], block: [16])(a, b, c, off);
            s.sync();
        } catch (XpuLaunchException e) {
            r = B.said(e, "argument ", "64 bytes", "'split'");
        }
        int32 inside = B.count(whole, 96, 0, 16, 7) + B.count(whole, 96, 32, 48, 7) + B.count(whole, 96, 64, 80, 7);
        return r + inside + 1000 * (B.count(whole, 96, 16, 32, 7) + B.count(whole, 96, 48, 64, 7) + B.count(whole, 96, 80, 96, 7));
    }
    /** `a` is elements 0 to 16 of 96 counted up and `b` 32 to 64: 100 + the last value read, or what the refusal said. */
    public static int32 chosenAt(uint32 which, uint32 off) {
        KernelBuffer<int32> whole #= B.of(96, 0, 1);
        KernelBuffer<int32> a #= whole.slice((uint64) 0, (uint64) 16);
        KernelBuffer<int32> b #= whole.slice((uint64) 32, (uint64) 32);
        KernelBuffer<int32> out #= B.of(16, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            chosen.launch(s, grid: [1], block: [16])(out, a, b, which, off);
            s.sync();
            int32[] h = heap int32[16];
            out.download(h);
            return 100 + h[15];
        } catch (XpuLaunchException e) {
            if (which == 1) { return B.said(e, "argument 2", "128 bytes", "'chosen'"); }
            return B.said(e, "argument 1", "64 bytes", "'chosen'");
        }
    }
    /** `lefts` is elements 4 to 8 of 16: 100 + the sums of 64 ones stored inside it + 1000 for each outside. */
    public static int32 basesAt(uint32 off) {
        KernelBuffer<int32> counts #= B.of(64, 1, 0);
        int64[] h = heap int64[16];
        KernelBuffer<int64> whole = heap KernelBuffer<int64>((uint64) 16);
        whole.upload(h);
        KernelBuffer<int64> lefts #= whole.slice((uint64) 4, (uint64) 4);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        try {
            bases.launch(s, grid: [1], block: [32])(counts, lefts, 64, off);
            s.sync();
        } catch (XpuLaunchException e) {
            r = B.said(e, "argument 1", "32 bytes", "'bases'");
        }
        whole.download(h);
        for (int64 j = 0; j < 16; ++j) {
            if (h[j] == 64) { if (j >= 4 && j < 8) { r = r + 1; } else { r = r + 1000; } }
        }
        return r;
    }
    /** Through a slice of elements 32 to 64 of 128: 100 + the sums of 32 ones inside it + 1000 for each outside. */
    public static int32 summedAt(uint32 off) {
        KernelBuffer<int32> whole #= B.of(128, 0, 0);
        KernelBuffer<int32> part #= whole.slice((uint64) 32, (uint64) 32);
        KernelBuffer<int32> in #= B.of(32, 1, 0);
        KernelStream s #= KernelStream.current();
        int32 r = 100;
        try {
            summed.launch(s, grid: [1], block: [32])(part, in, off);
            s.sync();
        } catch (XpuLaunchException e) {
            r = B.said(e, "argument 0", "128 bytes", "'summed'");
        }
        return r + B.count(whole, 128, 32, 64, 32) + 1000 * (B.count(whole, 128, 0, 32, 32) + B.count(whole, 128, 64, 128, 32));
    }
    /** Rounds of sixteen reads `p0` apart from element `p1` on, out of 128 threes: 100 + the sum of four lanes, or what the refusal said. */
    public static int32 stridedAt(uint32 p0, uint32 p1, int64 end) {
        KernelBuffer<float32> x #= heap KernelBuffer<float32>(128);
        float32[] h = heap float32[128];
        for (int64 j = 0; j < 128; ++j) { h[j] = 3.0f; }
        x.upload(h);
        KernelBuffer<float32> out #= heap KernelBuffer<float32>(1);
        KernelStream s #= KernelStream.current();
        try {
            strided.launch(s, grid: [1], block: [1])(out, x, p0, p1, end);
            s.sync();
            float32[] got = heap float32[1];
            out.download(got);
            return 100 + (int32) got[0];
        } catch (XpuLaunchException e) {
            return B.said(e, "argument 1", "512 bytes", "'strided'");
        }
    }
    /** Three buffers of 16, of tens, twenties and thirties: 100 + how many of `which`'s values came back. */
    public static int32 severalAt(uint32 which, uint32 off) {
        KernelBuffer<int32>[] bufs = heap KernelBuffer<int32>[3];
        for (uint32 b = 0; b < 3; b = b + 1) {
            int32[] h = heap int32[16];
            for (int64 j = 0; j < 16; ++j) { h[j] = (int32) (b + 1) * 10; }
            bufs[b] = heap KernelBuffer<int32>((uint64) 16);
            bufs[b].upload(h);
        }
        KernelBuffer<int32> out #= B.of(16, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            several.launch(s, grid: [1], block: [16])(bufs, out, which, off);
            s.sync();
            return 100 + B.count(out, 16, 0, 16, (int32) (which + 1) * 10);
        } catch (XpuLaunchException e) {
            return B.said(e, "argument 0", "would pass", "'several'");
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
    public static int32 flatAt(uint32 off) {
        KernelBuffer<int32> out #= B.of(3, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            flat.launch(s, grid: [1], block: [3])(out, off);
            s.sync();
            int32[] h = heap int32[3];
            out.download(h);
            return 100 + h[2];
        } catch (XpuLaunchException e) {
            return B.said(e, "own shared or local arrays", "would pass its end", "'flat'");
        }
    }
    /** What the refusal of a launch with an access tied to no buffer says, as {@link #said} counts it; 0 when it ran. */
    public static int32 untiedSaid() {
        KernelBuffer<int32> a #= B.of(16, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            fill.launch(s, grid: [1], block: [16])(a, 0);
            s.sync();
            return 0;
        } catch (XpuLaunchException e) {
            return B.said(e, "could not tie to a buffer", "it was not made", "'fill'");
        }
    }
    /** A table of `n` (8 or 16) read by a block of `n` items from `off`: 100 + the last element read, or the refusal. */
    public static int32 wideTableAt(uint32 n, uint32 off) {
        KernelBuffer<int32> out #= B.of((int64) n, 0, 0);
        KernelStream s #= KernelStream.current();
        try {
            if (n == 8) { table8.launch(s, grid: [1], block: [8])(out, off); }
            else { table16.launch(s, grid: [1], block: [16])(out, off); }
            s.sync();
            int32[] h = heap int32[n];
            out.download(h);
            return 100 + h[n - 1];
        } catch (XpuLaunchException e) {
            return B.said(e, "own shared or local arrays", "would pass its end", "'table");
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

// open-defects D-22 (8): on the cpu a kernel's shared array is in the block's frame.
TEST_F(XpuCpuBufferBounds, aSharedArrayIsCheckedAgainstItsDeclaredSize) {
    EXPECT_EQ(run("scratchAt", uint32_t(0)), 116);
    EXPECT_EQ(run("scratchAt", uint32_t(1)), kRefusedNamingAll);
    EXPECT_EQ(run("scratchAt", uint32_t(4000000000u)), kRefusedNamingAll);
    EXPECT_EQ(run("scratchAt", uint32_t(0)), 116);
}

// A kernel that declares its largest block has its own arrays' indexes worked out when it is built.
TEST_F(XpuCpuBufferBounds, aDeclaredBlockLimitDoesNotHideAnIndexPastTheEnd) {
    EXPECT_EQ(run("heldAt", uint32_t(0), uint32_t(16)), 116);
    EXPECT_EQ(run("heldAt", uint32_t(1), uint32_t(16)), 116);
    EXPECT_EQ(run("heldAt", uint32_t(2), uint32_t(16)), kRefusedNamingAll);
    // Fifteen blocks' worth of indexes fit thirty-one elements; the sixteenth work item's does not.
    EXPECT_EQ(run("tightAt", uint32_t(15)), 115);
    EXPECT_EQ(run("tightAt", uint32_t(16)), kRefusedNamingAll);
}

TEST_F(XpuCpuBufferBounds, aTileIndexedByRowAndColumnOfTheItemRunsRight) {
    EXPECT_EQ(run("tiledAt", uint32_t(64), uint32_t(256)), 100 + 255 + 3);
    EXPECT_EQ(run("tiledAt", uint32_t(128), uint32_t(256)), 100 + 2 * (255 + 3));
    EXPECT_EQ(run("tiledAt", uint32_t(64), uint32_t(100)), 100 + 99 + 3);
}

// A loop that fills or copies becomes one call to do it; the call's whole length is checked.
TEST_F(XpuCpuBufferBounds, aLoopMadeIntoOneFillOrCopyIsChecked) {
    EXPECT_EQ(run("wipeOf", int64_t(16)), 116);
    int32_t r = run("wipeOf", int64_t(24));
    EXPECT_GE(r, kRefusedNamingAll) << r;
    EXPECT_LE(r, kRefusedNamingAll + 16) << r;
    EXPECT_EQ(run("copyOf", int64_t(16)), 116);
    r = run("copyOf", int64_t(17));
    EXPECT_GE(r, kRefusedNamingAll) << r;
    EXPECT_LE(r, kRefusedNamingAll + 16) << r;
    EXPECT_EQ(run("wipeOwnOf", int64_t(16)), 104);
    EXPECT_EQ(run("wipeOwnOf", int64_t(17)), kRefusedNamingAll);
    EXPECT_EQ(run("wipeOwnOf", int64_t(4000)), kRefusedNamingAll);
}

// What looks like a row and a column of the item but is not one is still checked.
TEST_F(XpuCpuBufferBounds, anIndexThatIsNotARemainderIsStillChecked) {
    EXPECT_EQ(run("skewAt", uint32_t(0), uint32_t(256)), 100 + 255);
    // The column taken with half the row's width passes 64 from the 129th work item on.
    EXPECT_EQ(run("skewAt", uint32_t(1), uint32_t(64)), 100 + 63);
    EXPECT_EQ(run("skewAt", uint32_t(1), uint32_t(256)), kRefusedNamingAll);
    EXPECT_EQ(run("skewAt", uint32_t(5), uint32_t(64)), kRefusedNamingAll);
}

// Stores to one of several buffers are joined into one store after the branches; it is checked against the
// buffer its work item took.
TEST_F(XpuCpuBufferBounds, aStoreToOneOfSeveralBuffersIsCheckedAgainstTheOneTaken) {
    EXPECT_EQ(run("splitAt", uint32_t(0)), 116);
    const int32_t r = run("splitAt", uint32_t(8));
    EXPECT_GE(r, kRefusedNamingAll) << r;
    EXPECT_LE(r, kRefusedNamingAll + 8) << r;
}

// A buffer local that takes one of two parameters is read by one gather; it is checked against the one taken.
TEST_F(XpuCpuBufferBounds, aReadOfABufferChosenByAConditionIsCheckedAgainstTheOneTaken) {
    EXPECT_EQ(run("chosenAt", uint32_t(0), uint32_t(0)), 115);
    EXPECT_EQ(run("chosenAt", uint32_t(1), uint32_t(0)), 147);
    EXPECT_EQ(run("chosenAt", uint32_t(1), uint32_t(16)), 163);
    EXPECT_EQ(run("chosenAt", uint32_t(0), uint32_t(1)), kRefusedNamingAll);
    EXPECT_EQ(run("chosenAt", uint32_t(0), uint32_t(16)), kRefusedNamingAll);
    EXPECT_EQ(run("chosenAt", uint32_t(1), uint32_t(17)), kRefusedNamingAll);
    EXPECT_EQ(run("chosenAt", uint32_t(1), uint32_t(4000000000u)), kRefusedNamingAll);
}

// One work item stores a workgroup's total after a loop of barriers: a scatter through a join of two splats of
// the same element's address (cajeta-xgboost's levelBases).
TEST_F(XpuCpuBufferBounds, aStoreByOneItemAfterALoopOfBarriersIsChecked) {
    EXPECT_EQ(run("basesAt", uint32_t(0)), 101);
    EXPECT_EQ(run("basesAt", uint32_t(3)), 101);
    EXPECT_EQ(run("basesAt", uint32_t(4)), kRefusedNamingAll);
    EXPECT_EQ(run("basesAt", uint32_t(4000000000u)), kRefusedNamingAll);
}

// `out[i] = Workgroup.reduce(...)` works out the element's address before the barrier and stores after it.
TEST_F(XpuCpuBufferBounds, anAddressKeptAcrossABarrierIsChecked) {
    EXPECT_EQ(run("summedAt", uint32_t(0)), 132);
    const int32_t r = run("summedAt", uint32_t(16));
    EXPECT_GE(r, kRefusedNamingAll) << r;
    EXPECT_LE(r, kRefusedNamingAll + 16) << r;
}

// Sixteen strided elements a round are read with one gather.
TEST_F(XpuCpuBufferBounds, aStridedGatherIsChecked) {
    EXPECT_EQ(run("stridedAt", uint32_t(2), uint32_t(0), int64_t(64)), 100 + 4 * 12);
    EXPECT_EQ(run("stridedAt", uint32_t(2), uint32_t(1), int64_t(48)), 100 + 3 * 12);
    EXPECT_EQ(run("stridedAt", uint32_t(1), uint32_t(64), int64_t(64)), 100 + 4 * 12);
    EXPECT_EQ(run("stridedAt", uint32_t(2), uint32_t(1), int64_t(64)), 100 + 4 * 12);
    EXPECT_EQ(run("stridedAt", uint32_t(2), uint32_t(2), int64_t(64)), kRefusedNamingAll);
    EXPECT_EQ(run("stridedAt", uint32_t(1), uint32_t(65), int64_t(64)), kRefusedNamingAll);
    EXPECT_EQ(run("stridedAt", uint32_t(3), uint32_t(0), int64_t(64)), kRefusedNamingAll);
}

// An array of buffers: which buffer is held to the array's count, and an access to the buffer's own bytes.
TEST_F(XpuCpuBufferBounds, anArrayOfBuffersIsCheckedByItsCountAndEachBuffersBytes) {
    EXPECT_EQ(run("severalAt", uint32_t(0), uint32_t(0)), 116);
    EXPECT_EQ(run("severalAt", uint32_t(2), uint32_t(0)), 116);
    EXPECT_EQ(run("severalAt", uint32_t(3), uint32_t(0)), kRefusedNamingAll);
    EXPECT_EQ(run("severalAt", uint32_t(1), uint32_t(1)), kRefusedNamingAll);
    EXPECT_EQ(run("severalAt", uint32_t(1), uint32_t(0)), 116);
}

TEST_F(XpuCpuBufferBounds, aBlockOverTheDeclaredLimitRunsNothing) {
    EXPECT_EQ(run("heldAt", uint32_t(0), uint32_t(17)), -kRefusedNamingAll);
    EXPECT_EQ(run("heldAt", uint32_t(0), uint32_t(16)), 116);
}

TEST_F(XpuCpuBufferBounds, aLocalArrayIsCheckedAgainstItsElements) {
    EXPECT_EQ(run("tableAt", uint32_t(0)), 140);
    EXPECT_EQ(run("tableAt", uint32_t(1)), kRefusedNamingAll);
}

// A block as long as the table reads it with one vector load on some machine: 4, 8 or 16 lanes.
TEST_F(XpuCpuBufferBounds, aTableReadByOneVectorIsChecked) {
    EXPECT_EQ(run("flatAt", uint32_t(0)), 107);
    EXPECT_EQ(run("flatAt", uint32_t(100)), kRefusedNamingAll);
    EXPECT_EQ(run("wideTableAt", uint32_t(8), uint32_t(0)), 180);
    EXPECT_EQ(run("wideTableAt", uint32_t(8), uint32_t(1)), kRefusedNamingAll);
    EXPECT_EQ(run("wideTableAt", uint32_t(16), uint32_t(0)), 260);
    EXPECT_EQ(run("wideTableAt", uint32_t(16), uint32_t(1)), kRefusedNamingAll);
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

// A gather whose addresses the optimizer put together lane by lane is checked a lane at a time, each against
// its own buffer. The fault sends every gather that way.
TEST(XpuCpuBufferBoundsByLane, aGatherIsCheckedALaneAtATime) {
    setenv("CAJETA_XPU_FAULT", "bounds-by-lane", 1);
    auto jit = built();
    unsetenv("CAJETA_XPU_FAULT");
    ASSERT_NE(jit, nullptr);
    auto pickAt = jit->lookup<int32_t (*)(int32_t)>("pickAt");
    auto stridedAt = jit->lookup<int32_t (*)(uint32_t, uint32_t, int64_t)>("stridedAt");
    EXPECT_EQ(pickAt(1000), 115);
    EXPECT_EQ(pickAt(16), kRefusedNamingAll);
    EXPECT_EQ(pickAt(-1), kRefusedNamingAll);
    EXPECT_EQ(pickAt(1000), 115);
    EXPECT_EQ(stridedAt(2, 1, 64), 100 + 4 * 12);
    EXPECT_EQ(stridedAt(2, 2, 64), kRefusedNamingAll);
}

// An access the pass cannot tie to a buffer is not left unchecked: the launch that reaches it is refused.
// The fault makes every plain access one; the same launch runs in the tests above without it.
TEST(XpuCpuBufferBoundsUntied, anAccessTiedToNoBufferRefusesTheLaunch) {
    setenv("CAJETA_XPU_FAULT", "bounds-untied", 1);
    auto jit = built();
    unsetenv("CAJETA_XPU_FAULT");
    ASSERT_NE(jit, nullptr);
    auto fillAt = jit->lookup<int32_t (*)(uint32_t)>("fillAt");
    auto untiedSaid = jit->lookup<int32_t (*)()>("untiedSaid");
    // Refused inside the buffer too, naming the kernel; nothing is written, here or beside.
    EXPECT_EQ(fillAt(0), 1 + 8);
    EXPECT_EQ(fillAt(16), 1 + 8);
    EXPECT_EQ(untiedSaid(), 1 + 2 + 4 + 8);
}

TEST(XpuCpuBufferBoundsTrap, inTrapModeTheProgramStopsAtTheAccess) {
    auto jit = built(cajeta::BoundsCheck::Trap);
    ASSERT_NE(jit, nullptr);
    auto fillAt = jit->lookup<int32_t (*)(uint32_t)>("fillAt");
    EXPECT_EQ(fillAt(0), 116);
    EXPECT_EXIT(fillAt(16), CAJETA_DIED_BY_TRAP, "");
}
